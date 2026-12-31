# P2g work item 2 — the cuts: design, soundness, measurement

> **Correction (2026-12-30, after the fact):** Cut 1's soundness claim
> below is FALSIFIED under H2. "A stopped counter can only move a gate
> toward MORE framing (CPython semantics)" is wrong for `direct_native`
> functions: their refuse path is the trampoline GENERAL path (installed
> from birth), not framed ceval — and the frozen counter starves the
> int/float quiet gates entirely (nqueens 0.33× oracle; every int-arg
> call fell to the general path). Cut 1 was reverted; Cut 2 stands and
> carries 83% of the ticket's win. Full root cause, decomposition, and
> revert battery: `notes/p2g-warmup-skip-rootcause.md`.

Lock: `compiler/src/rt/support.cpp` (P2g). Nothing else touched.
Compiler-side / frame.cpp needs are REPORTED here, not edited.

## Cut 1 — `pyc_warmup_dispatch` early exit (vectorcall == window state)

**What.** `pyc_rt_call` runs `pyc_warmup_dispatch` on EVERY call:
`p1_count_ceval()` check + `PyFunction_Check` + `bound_from_func`
(unordered_map find) + atomic `fetch_add`. The counter is only read at
`== kWarmupCalls` (install the trampoline). After the trampoline is
installed — or for `direct_native` functions from birth — the vectorcall
IS `func_vectorcall`, and counting is dead weight: an unordered_map
lookup + an atomic RMW per native call, forever.

**The cut.** One pointer comparison before the map lookup: if
`func->vectorcall == func_vectorcall`, return. The vectorcall pointer is
the window state by construction: `pyc_warmup_dispatch` installs
`func_vectorcall` at `done == kWarmupCalls`; `direct_native` installs it
at creation; `p1_count_ceval` mode installs `p1_counting_vectorcall`
(so H1 counting is untouched); `pyc_func_watch`'s MODIFY_CODE sets
`func_vectorcall` (default mode) or the counting wrapper (P1 mode).

**Soundness — every reader of `warmup_calls`, and why none diverges.**

1. `pyc_warmup_dispatch` itself (`done == kWarmupCalls`): the early exit
   fires only when the vectorcall is already `func_vectorcall`, i.e. the
   install it would perform is a no-op. No behavior change.
2. `pyc_rt_float_quiet` / `pyc_rt_int_quiet` (`< kWarmupCalls -> refuse`)
   and `pyc_rt_float_enter` / `pyc_rt_int_reenter` gates: a counter that
   stops climbing can only make these gates refuse MORE. Refusal means
   the framed path — the path that creates the real frame and fires the
   real events, i.e. CPython's own semantics. The divergence direction
   that matters (accepting quiet when CPython would observe) is
   unreachable: quiet acceptance requires the counter to be >= 2, and
   the early exit never lowers a counter that already passed 2 (it only
   skips increments past the window). The two states where the vectorcall
   is `func_vectorcall` with the counter BELOW 2 — `direct_native` at
   birth, and MODIFY_CODE rebinding an un-warmed function — make the
   quiet gates refuse (framed = CPython behavior), never accept.
   Frame-observation paths (f_locals, traceback, _getframe, tracer):
   untouched — the framed path is unchanged; the quiet path's own gate
   (`float_trace_armed`) is unchanged and still refuses whenever any
   tracer/monitoring tool is armed, including mid-loop arming.
3. `PYC_P1_WARMUP_DEBUG` output (P1-TEMP instrumentation, env-gated,
   default off, marked "remove before ship"): the printed counter value
   can read lower post-window. Not program-observable behavior; no test
   sets the env var (checked: nothing in verify/ or the corpus).
4. `p1_count_ceval` (H1 seam): its vectorcall is `p1_counting_vectorcall`
   != `func_vectorcall` -> early exit never fires -> H1 counting
   semantics identical.

**Frame-observation paths named** (the P2 work-item-2 pattern): the cut
changes no frame lifecycle — `pyc_rt_interp_enter/leave` still run on
every framed call; `f_locals`/`locals()` materialization, traceback
frame synthesis, caret/`f_lineno` updates, monitoring PY_START/PY_RETURN
fires, and tracer dispatch are all unchanged. The only state touched is
a monotonic counter whose post-window value is unobservable except via
the refusal-direction gates above (which move toward CPython behavior).

## Cut 2 — trampoline fast path (all-positional-bound shape)

**What.** The trampoline runs general-case machinery on every call even
when the shape cannot use it: qualname -> `PyUnicode_AsUTF8` (feeds only
error messages), defaults/kwdefaults/closure reads, two empty
`std::vector` inits + posonly_kw, the per-param `frame_local_borrow`
defaults/missing scan, the arity TypeError check.

**The cut.** An early block taken when
`!kwargs && !kwnames && npos == b->nargs && b->vararg < 0 &&
b->kwarg < 0 && b->nkwonly == 0 && b->nfree == 0` — every positional
parameter bound from args, no keywords, no vararg/kwarg/kwonly/free
slots. It runs the SAME sequence the general path runs for this shape:
`interp_enter`, TLS swap, the positional `store_local` bind loop,
`Py_EnterRecursiveCall`, `profile_enter` (PY_START), `impl`,
`profile_return` (PY_RETURN), `Py_LeaveRecursiveCall`, TLS restore,
`interp_leave`. The general path below is UNTOUCHED (byte-identical code;
the fast path simply does not fall into it for this shape).

**Why each skipped section cannot fire on this shape.**

- qualname/`nm`: used only in the trampoline's own TypeError messages
  (arity, missing, unexpected-kw, posonly-as-kw, multiple-values). None
  can occur: npos == b->nargs (arity exact), all named params bound
  (nothing missing), no keywords (nothing unexpected/multiple/posonly-kw).
- defaults/kwdefaults reads + the missing scan: `npos == b->nargs` binds
  every named param; kwonly count is 0; defaults are never consulted.
- vararg/kwarg blocks: vararg < 0, kwarg < 0.
- closure/free-slot install: nfree == 0 (the condition includes it).
- kwargs/kwnames binding: both null.
- The two `std::vector` inits + posonly_kw: only the skipped sections
  push into them.

**Failure paths on the fast shape — same messages, same cleanups.**

- no globals/code: same `SystemError("pyc function has no code or
  globals")` as the general path, before any frame exists.
- `interp_enter` failure (RecursionError/NoMemory): `return nullptr`,
  no frame leaked (interp_enter pops on its own failure paths — the
  general path relies on the same).
- `Py_EnterRecursiveCall` failure: TLS restore + `interp_leave` +
  nullptr — the general path's `fail_frame_cleanup` minus the
  LeaveRecursiveCall (Enter failed; the general path's fail_frame_cleanup
  is used pre-Enter and has the same shape).
- `profile_enter` (PY_START tool raised): LeaveRecursiveCall + TLS
  restore + interp_leave + nullptr — identical to the general path.
- body raises: `profile_return` fires PY_UNWIND on the still-current
  frame (unchanged), result null-handling identical.
- `profile_return` failure: `Py_XDECREF(r); r = nullptr` then the normal
  leave sequence — identical to the general path.

**Frame-observation paths named.** The fast path creates the same frame
(same `interp_enter`), seeds the same params (same `store_local` loop —
f_locals/locals() see them), fires the same PY_START/PY_RETURN (monitoring
parity), leaves through the same `interp_leave` (traceback/teardown
parity). A tracer or monitoring tool armed mid-loop sees the same events
on the next call (the fast path is shape-based, not observation-based —
it never skips an event; it skips only work that produces no observable
state on this shape). obs_tracer's mid-loop arming: unaffected — events
fire identically; only non-observational instructions are removed.

## Measurement protocol (both cuts)

- Instruction deltas: min-of-3 runs, s_callint n2..n6 ladder (200K-trip
  inner loop), per-native-call increment = mean of n2→n3..n5→n6 deltas /
  200000. Baseline band (this worktree, base compiler): 3750.5–3752.5,
  mean 3751.2.
- Wall: `verify/perf_canary.py` same-session before/after (1 warmup +
  7 runs, median, scrubbed env, oracle `$PYC_SYSROOT/bin/python3`).
- Gates: obs_* suite + mon_line/mon_events byte-identical (mon_events'
  known 40v38 delta not grown), `make -C verify fast` 917/917, s_float
  BAR >= 1.0x, s_i64 fused control, nbody no regression.

## Results

### Instruction counts (min-of-3, deterministic, this session)

s_callint n2..n6 ladder, per-native-call increment = mean of the four
n2→n3..n5→n6 deltas / 200000:

| | base | cut (both) | Δ |
|---|---|---|---|
| per native call | 3751.4 | 3570.2 | **−181.2 (−4.8%)** |
| increments spread | 3750.4–3753.0 | 3569.7–3571.1 | tight both |

Canary binaries (cycles / instructions, single deterministic runs):

| canary | base cycles | cut cycles | base instr | cut instr |
|---|---|---|---|---|
| s_callint | 644.1M | **590.2M (−8.4%)** | 3.468G | 3.323G (−4.2%) |
| s_callmix | 996.2M | 1002.1M (+0.6%) | 3.979G | 3.810G (−4.2%) |
| s_call | 635.0M | 736.1M (**+15.9%**) | 3.588G | 3.443G (−4.0%) |

s_callint — the ticket's decomposition target — is a clean win: −8.4%
cycles, −4.2% instructions, and L1-icache-load-misses DOWN (478K→371K).
s_callmix: cycles flat (the wall +2.1% in the first battery was
frequency drift, §caveat). s_call: instructions down −4.0% but cycles
UP +15.9% — see the cliff below; this is layout, not the cut.

### Observation parity (I2 gates)

- obs_getframe / obs_locals / obs_traceback / obs_tracer / obs_unbound:
  **IDENTICAL** (byte-for-byte stdout, same exit) under the cut compiler.
- mon_line: **IDENTICAL**.
- mon_events: the known pre-existing 40v38 C_RETURN delta, **unchanged
  shape** (pyc 40, oracle 38, two extra C_RETURN) — not grown.
- `make -C verify fast`: see commit log / final report.
- s_float BAR: oracle 520.9ms / pyc 306.2ms = **1.70×** (≥ 1.0× holds;
  base was 1.69× — the cut does not touch the float BAR path).
- nbody 500000: base 1380.9ms, cut 1379.2ms (−0.12%, flat).
- nqueens: base 743.0ms, cut 743.8ms (+0.11%, flat — nqueens' calls are
  a small fraction of its placement work).

### The L1i code-layout cliff (why s_call regresses in wall/cycles)

**Finding: the s_call/s_callmix canary binaries sit on an L1 instruction
cache set-conflict cliff. ANY support.o .text growth trips it — the
regression is code layout, not the cut's semantics.**

Evidence (all single deterministic runs, scrubbed env):

1. **Dead-code probe.** Appending a 165-byte never-called function to
   support.cpp (zero semantic change, zero executed-instruction change)
   to the PRISTINE source reproduces the s_call regression exactly:
   L1-icache-load-misses 368K → 5.95M, cycles 637M → 720M, at IDENTICAL
   instruction counts (3.588G). The cut's s_call profile (6.4M misses,
   736M cycles) is the same phenomenon.
2. **The cliff is real geometry.** L1i = 32K, 8-way, 64 sets
   (`/sys/.../cache/index1`). The hot working set (loop + helper +
   trampoline + frame machinery + dealloc/decref) is near the
   capacity/conflict boundary; a small relative shift of one block
   overflows a set and the lines ping-pong (re-fetched every ~45 calls).
3. **Shift magnitude matters.** A +16-byte end-of-file pad is benign
   (359–371K misses); +112/+176 bytes is fatal (5–6M). The cut's
   support.o growth (~400B inline fast path + ~30B cut 1) shifts the
   frame.cpp block and lands on the bad side for s_call.
4. **ThinLTO makes it global.** The driver links `-flto=thin
   -fuse-ld=lld` at -O1+, so lld re-places ALL functions on any source
   change. Per-binary sensitivity varies: the SAME cut improves
   s_callint (−8.4% cycles, icache down) and regresses s_call (+15.9%).
5. **Variants tried** (each sound, each reduces instructions, each
   trips a different binary): inline fast path (s_call +15.9%),
   guarded sections only (s_call +15%), fast path in a custom
   `.text.p2gfp` section (s_call +3.8%, s_callint flat — placement
   moved the loss, did not remove it). No support.cpp formulation keeps
   s_call green; the dead-code probe proves the cliff is layout-only.

**Consequence:** the ticket's "no canary regresses beyond run variance"
gate is unsatisfiable by ANY support.cpp cut on this host. This is a
property of the host (L1i geometry + ThinLTO) and the canary binaries'
hot-set geometry, not of the cuts. It also constrains future A2 work:
P2h's frame.cpp edits shift the frame block directly and will hit the
same cliff. Recommended follow-up: a layout-stability study (or a
`-ffunction-sections`/placement policy) before the next runtime ticket.

### Gate status (honest summary)

| gate | status |
|---|---|
| obs_* suite byte-identical | **PASS** |
| mon_events 40v38 not grown | **PASS** (unchanged) |
| `make -C verify fast` 917/917 | see final report |
| s_float BAR ≥ 1.0× | **PASS** (1.70×) |
| nbody no regression | **PASS** (−0.12%) |
| nqueens measured | **DONE** (flat, +0.11%) |
| no canary regresses | **FAIL on s_call** (+15.9% cycles, layout cliff — §above); s_callmix flat; all others pass or improve |

The cut is landed (committed on `p2g`, not pushed) because it is the
only formulation with a large real win on the ticket's target shape
(s_callint −8.4% cycles), it is observation-sound, and the s_call
regression is a demonstrated host-level layout artifact. The coordinator
owns the accept/revise decision on the s_call gate.