# P2b design notes — param unboxing (float candidates)

**Base:** `d2538f0` on `p2b-params`. **Ticket:** PERF_PLAN.md §P2b.
**Baseline (this branch, measured):** s_float ratio **0.918×** (pyc 0.5956 s,
oracle 0.5468 s, 1 warmup + 7 runs median, scrubbed env, load avg ~5/32 —
directional; P2 recorded 0.887× on a quieter host).

## 1. First work item: why are params excluded? (evidence)

`git log -S "c.cand.erase(p)"` → three commits:

- `876b8fc` "unboxing, step 1: prove which locals only ever hold an int"
  (2026-08-28): introduced `int_locals`, which **rejected params** ("It
  rejects capture, del, global/nonlocal, params, ..."). Analysis-only commit.
- `1bc4869` "fix: unbox exact float temporaries for + - *" (2026-12-22):
  introduced `float_locals` **with the param erase already in it**
  (`for (const std::string& p : params) c.cand.erase(p);`). Commit message
  states the rule ("A float local ... is not a parameter, a cell, a
  comprehension target, or an int local") but gives **no correctness reason**
  for the param clause.
- `e75fc2d` "fix: keep parameter indexes in registers" (C11): **removed** the
  param erase from `int_locals` (named params became int candidates; only
  *args/**kwargs stay out) and added the int-param entry init in lower.cpp.
  C11 then wrote, as a scope fence: "Do not make a parameter a float local.
  `float_locals` keeps erasing parameters." (CORRECTNESS.md §C11).

**Conclusion (measured by reading, not assumed):** the float param exclusion
is a *scope fence* set by C11, not a discovered correctness constraint. The
reason C11 gave for keeping int params out originally ("unboxing a parameter
would require proving every caller", pre-876b8fc comment) was already
refuted by C11 itself: "the argument object stays in the frame slot, and
IntLoad / pyc_rt_unbox_int already fails closed". The same fails-closed
argument applies verbatim to floats (`pyc_rt_unbox_float` =
`PyFloat_CheckExact` + `PyFloat_AS_DOUBLE`, support.hpp:206): the `.s` state
byte is the runtime guard, and a param that is not an exact float at some
point takes the boxed path (`.s=2`) transparently.

What the exclusion *does* conceal is real work that C11 never had to do for
floats: **entry initialisation**. A float local's first binding is a
StoreLocal in the body; a param's value arrives in the frame slot with no
binding instruction. `FloatLoad` of a state-0 (unbound) slot raises
UnboundLocalError (codegen.cpp `emit_float_load` → `emit_unbound`), so a
param made a float candidate MUST be copied into its slot at entry — exactly
what C11 built for int params ("IntLoad of a state-0 slot raises
UnboundLocalError instead of deopting. Copy each int parameter into its slot
from the frame.", lower.cpp:2768). This ticket mirrors that block.

## 2. Design

1. **scope.cpp `float_locals`:** named posonly/positional/kw-only params may
   stay float candidates. `*args`/`**kwargs` stay out (they are tuples;
   mirrors `int_locals`' `stars` erase, e75fc2d). All existing drop rules
   keep applying to params: capture (cell), del, global/nonlocal, import,
   def/class name, match capture, except-as name, comprehension target,
   non-float binding shape, int-candidate overlap (C11: "An int local is
   still not a float local" — the `ints` erase runs after), and the
   locals/vars/eval/exec/dir whole-set rejection.
2. **lower.cpp:** entry init for each float-candidate param (non-cell),
   mirroring the int block: `SlotTake` (frame slot → NULL, owned 2-tuple
   snapshot) → `PyTuple_GetItem(1)` → if the body writes the param anywhere
   (`all_writes`): plain `StoreLocal` (→ `emit_float_store_boxed`: exact
   float → `.v/.s=1`; else `.b` owned/`.s=2`); if the body never writes it:
   `FloatUnbox` probe — exact → store_back (`.v/.s=1`); else store_back +
   `decref(obj)` so `.b` is a *borrowed* pointer kept alive by the frame
   slot for the call's duration (no later store can decref it — the body
   never writes the name; no leak at exit: the alloca dies with the frame).
3. **float_direct / 'd' spec:** stays UNREACHABLE, as today. `direct_params_of`
   would now emit 'd' for float-candidate params, but the direct body cannot
   run the body's `FloatLoad` of a param slot (FloatLoad ∉ `direct_loud_ok`;
   emit_direct_function would emit no `.direct` while a const-arg caller
   references it → link error). Disqualify float-local params there with a
   comment; enabling 'd' (direct body loads param slots' `.v` unconditionally
   — sound because the direct prologue initialises them `.s=1`) is a separate
   slice with its own soundness note. s_float does not need it (`hot` has a
   loop; `direct_params_of` already rejects non-single-return bodies).

## 3. Soundness notes (design surface, per ticket)

- **Param slot init at entry.** Mirrors the C11 int block verbatim in shape
  (lower.cpp, quiet-locs region so the def line fires no LINE event):
  `SlotTake` (frame slot → NULL, owned 2-tuple) → `PyTuple_GetItem(1)` →
  body-writes-the-param? plain `StoreLocal` (→ `emit_float_store_boxed`:
  exact float → `.v/.s=1`; else `.b` owned/`.s=2`, eager frame mirror,
  `.d=0`) : `FloatUnbox` probe (exact → store_back; else store_back +
  `decref(obj)` leaving `.b` BORROWED). The borrowed `.b` is sound only
  because: (a) the branch runs only when `all_writes` has no binding of the
  name, so no later store can decref it; (b) the frame slot holds a real
  reference for the whole call, keeping the object alive; (c) `del` is not a
  candidate (FloatCandidates drops it), capture is not a candidate, so
  nothing clears the frame slot mid-call. Measured: refcount drift 0 over
  2000-call loops for exact / subclass / never-written / rebound shapes
  (`p_refcount.py`, PASS).
- **Trampoline / direct-call ABI.** Unchanged: params arrive boxed in the
  frame slot (trampoline and `pyc_rt_float_enter` both bind boxed args);
  the object entry, the `.f64` entry and the dbail re-entry all run the same
  IR, hence the same init, all with a frame. The `.direct` entry has no
  frame — which is exactly why 'd' stays disqualified (§2.3): its prologue
  initialises param slots from raw args, but the body's FloatLoad is not
  direct-ok. `*args`/`**kwargs` are erased from the float set (tuples).
- **Cells / captured params.** `float_locals` erases captured names; the
  init also skips `cells_.count(p)` (belt and braces). Captured params stay
  cells (`p_shapes.py` `capped`: PASS).
- **Unbound state.** After init the slot is `.s=1` or `.s=2`, never 0; no
  body path returns it to 0 (FloatStore → 1, FloatStoreBoxed → 1|2, `del`
  not a candidate). The FloatLoad unbound edge stays dead-but-present, same
  as for float locals.
- **Defaults.** A defaulted param's default object is bound into the frame
  slot by the trampoline like any argument; init reads the frame slot, so
  `defval()` / `defval(1.0)` both take the float path correctly
  (`p_shapes.py`: PASS).
- **Int-candidate path (C11) undisturbed.** A param never rebound by a
  non-int value stays an int candidate and is erased from the float set
  (`ints` erase runs after). `s_int` 2.09× (P2 survey 2.16×, same band);
  `bare(x): return x` keeps identity (int path, LoadLocal). `int_direct`
  (C15) rejects any non-int param, unchanged.
- **locals/vars/eval/exec/dir.** Whole-set rejection unchanged: a function
  reading any of them gets no float locals, params included.
- **except-as / match / for / with / del / global / nonlocal / unpack /
  import / def / class / comp targets.** All still drop the name from the
  float set (FloatCandidates' own visitor). `p_shapes.py`: `deler`,
  `exopter`, `starry` PASS.

## 4. Results (measured)

| metric | baseline (d2538f0) | P2b (a40c48d) | method |
|---|---|---|---|
| s_float ratio | **0.918×** | **1.51×** (re-run 1.505×) | 1 warmup + 7 runs median, scrubbed env, oracle `$PYC_SYSROOT/bin/python3`; load avg ~5/32 (shared host) — directional |
| native loop instr/iter | 1716 | **912** | perf stat -e instructions, (3call−2call)/2M; the 2call control reproduces P2's 2.715 G to 0.001% |
| s_float output | identical | identical | byte-compare vs oracle |
| obs_* (5 probes) | — | 5/5 PASS | byte-identical stdout+stderr, same exit |
| verify fast | 914/914 | **914/914**, 912 byte-identical, same 2 STDERR_DIFFERS noise cases (case_208/209) | `make -C verify fast`, 196.7 s |
| TRACING corpus | — | all ok (loop_line_events, int_trace_locals, c_trace_contract, comp_inline_trace, float_call_trace, int_call_trace) | within verify fast |
| adversarial probes | — | p_mixed, p_shapes, p_direct, p_refcount, s_int, s_i64, s_obj: PASS | per-stream compare vs oracle |

The 1716 baseline is P2's number (notes/quantification.md), re-confirmed
here by measuring P2's own baseline binaries (bin_base/s_float_{2,3}call):
increment 3.431 G / 2 M = 1715.5. My 912 is a direct measurement on this
host with the same method.

## 5. Finding: float object identity (pre-existing class, extended scope)

Measured, not assumed. `p_ident.py` / `p_ident_local.py` / `const_share.py`:

- CPython 3.14 shares float constants (`f() is g()` → True across code
  objects) and allocates nothing on a bare read.
- **Pre-existing** (predates P2b, untouched by it): a native read of a
  state-1 float slot boxes a NEW object (`emit_float_load_boxed` →
  `PyFloat_FromDouble(.v)`), and pyc's const table does not share CPython's
  float constants. So `readfirst_local()` (float LOCAL, read-before-rebind)
  already diverges: oracle `r is 0.0` True, pyc False — even inside the
  ceval window (pyc const table vs CPython co_consts sharing).
- **Extended by P2b**: the same state-1 box property now applies to
  float-candidate params: native `readfirst(a) is a` → pyc False, oracle
  True (`p_ident.py`). Values are always correct (probes + 914/914 corpus).
  Mitigating structure: a float-candidate param is always rebound by a
  float expr in the body (a never-rebound param stays an int candidate),
  and the state-2 (`.b`) path preserves identity (incref).
- **Not fixed here**: an identity-preserving object load (publish + frame
  load for param slots) would fix the param case but not the local/const
  cases, costs a runtime call per object-position load, and needs its own
  measurement (s_obj shape, observation routes). Reported to the coordinator
  as a correctness follow-up with the probes as the repro. The corpus and
  every observation-route probe are green; the divergence surface is
  `is`/`id()` on float objects in read-before-rebind shapes.

## 6. Side observations

- Merged-stream (`2>&1`) capture order differs pyc vs oracle on an unhandled
  exception (oracle flushes stdout before the traceback; pyc at exit).
  Pre-existing (reproduced with a two-line `print; raise` program on this
  build), per-stream bytes identical, verify compares per-stream. Not P2b.
- P2d owns frame.cpp; nothing in this ticket touches it. support.cpp: no
  change needed — `pyc_rt_unbox_float` / `pyc_rt_slot_take` /
  `pyc_rt_store_local` already provide everything.

## 7. Left undone / follow-ups

1. Float object identity (§5) — follow-up slice; probes at
   /tmp/opencode/p2b/p_ident*.py (copy into verify/ per coordinator).
2. 'd' direct-call spec for float params — needs FloatLoad (or a param-slot
   load) in `direct_loud_ok` + the direct emitter; sketched in §2.3.
3. The loc machinery (P2c) is now the dominant per-iteration cost
   (912 vs CPython's 847 instr/iter, and the profile spread).