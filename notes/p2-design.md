# P2 design notes — publish tax (work item 2)

## Diagnosis (measured)

`s_float` steady-state loop: `x` is a **param** → no unboxed slot
(scope.cpp:1184 erases params from float candidates). So every iteration
`x` round-trips boxed: `pyc_rt_load_local(slot0)` … `pyc_rt_store_local(slot0)`.

Both the generic `Op::LoadLocal` (codegen.cpp:1310) and `Op::StoreLocal`
(:1336) call `observe()` = `emit_publish_dirty(true)`, which boxes **every**
dirty int/float local into the frame. In this loop `i` (islot2) and `s`
(fslot1) are dirty every iteration (IntStore/FloatStore set `.d=1`), so the
first boxed-local access of each iteration re-boxes + re-mirrors both:

- `PyLong_FromLongLong(i)` + `store_local(slot2)`  → counter boxing
- `PyFloat_FromDouble(s)` + `store_local(slot1)`   → s re-box
- `pyc_rt_frame_local_set` ×2, plus decrefs

Confirmed in IR: the publish blocks sit immediately before the x load
(s_float.ll:8056–8079) and are the per-iteration tax. Flat profile shares:
frame_local_set 7.3%, PyFloat_FromDouble 6.2%, counter boxing 5.7%,
load/store_local 6.5%, decref 2.5%.

## Change (design (a): lazy `.d`, publish only at observation points)

Drop the `observe()` from the **boxed** `LoadLocal`/`StoreLocal` arms.
Boxed locals carry no unboxed state, so their own frame slot is never stale,
and `pyc_rt_load_local`/`pyc_rt_store_local` touch only that one slot (plus
that slot's `tls_frame_locals` dict entry — support.cpp:664). Neither reads
`i`/`s`. So the publish was serving no one at these sites.

`i`/`s` stay dirty (lazy) across the loop and publish at the real observation
points, which already call observe()/emit_publish_dirty:

| frame-observation path | publishes? |
|---|---|
| function return (Return/ReturnFloat/ReturnErr) | observe() :1586/:2855/:1607 |
| tracing / LINE / tracer redirect (loc slow path) | emit_publish_dirty :1119 before set_lasti |
| calls (Python / C API) | observe() at call sites |
| locals() / sys._getframe / f_locals / traceback | call/runtime paths observe() first |
| UnboundLocalError from a boxed load | **verify — see below** |

## Gate

13 shape/observation probes byte-identical to oracle + `make -C verify fast`
(TRACING corpus: loop_line_events, int_trace_locals, c_trace_contract,
42-event monitoring stream, 2003-vs-2007 LINE). Any failure ⇒ bisect.

## Raise-path soundness (resolved)

UnboundLocalError from a boxed `LoadLocal` while int/float locals are dirty:
`check()` (:888) only branches to `on_error`. Probed directly with
`obs_unbound.py` (boxed load of an unbound local at i==3, s/total/i written
this iteration, caught traceback's `f_locals` read). **PASS, byte-identical
to oracle** — the traceback route publishes via AddTraceback before `f_locals`
is read, so no error-edge publish is needed. All five observation routes
(obs_locals, obs_tracer, obs_getframe, obs_traceback, obs_unbound) PASS.

## Result (measured) — the bar is NOT met by this change alone

`s_float` ratio 0.8935× (base) → **0.887×** (this change); pyc 0.568→0.557 s
is inside the oracle's own run-to-run drift. Profile after: `frame_local_set`
7.3→6.4%, `load_local` 3.7→2.9%, but counter boxing (`_PyLong_FromMedium`
2.3%) and `PyFloat_FromDouble` (6.2%) are essentially unchanged, and
`set_lasti`/`maybe_line` are absent (the loc slow path is not hot).

So the 9 publish blocks removed (the boxed x load/store sites) were not the
per-iteration hot publish of `i`/`s`. The hot publish originates elsewhere on
the steady-state path — still to be localised (candidates: the range-iterator
store of `i`, or an observe() inside one of the three float-op loop copies).
The change is kept (sound, small real win) but is **not** sufficient for the
≥1.0× bar; the loc machinery (work item 3) and the remaining hot publish are.