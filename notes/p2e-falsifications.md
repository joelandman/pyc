# P2e — H1 (s_call) and H3 (s_obj): falsifications (work items 2 & 4)

**Base:** `40ca852` + H2 commit `a0e3913`. Protocol: scrubbed env, -O2,
oracle `$PYC_SYSROOT/bin/python3` (3.14.7), `perf_event_paranoid = -1`.
Instruction counts by call-count scaling (mean of four n→n+1 increments,
`/tmp/opencode/p2e/instr_sweep.txt`); wall by 1 warmup + 7 runs median,
ratio = oracle/pyc. Run-to-run instruction variance on this host is ~1%
(measured: s_call n6 three runs = 3611M / 3576M / 3576M), so anything
below ~1% is noise.

These two hypotheses were tested and **falsified as stated**. The residual
cost is real but lives outside this ticket's editable layer; each carries a
runtime/typing need report below. s_unpack (H2) is the win — see
`notes/p2e-h2-value-forwarding.md`.

---

## H1 (s_call) — call-boundary tax. FALSIFIED as stated.

**Hypothesis (ticket):** the per-iteration `pyc_rt_call`/trampoline path +
arg/return boxing dominates; a direct native→native call path (or
small-helper inlining) recovers it.

**Test 1 — route the call through the float call path (gate widening).**
`s += helper(x)` was fully boxed because `can_aug_float` (lower.cpp) gates
`+ − *` on `is_float_expr(value)`, which has no `Call` arm, and scope.cpp's
`FloatCandidates` AugAssign arm drops `s` for the same reason — so the
existing `CallFloat`/`emit_float_call` machinery was never reached, even
though `pyf1_helper.f64` and `pyf1_helper.direct(i64)` both exist
(`want_float_ret` passes) and `s += helper(x) * 1.0` already lowers through
the float path. I widened both gates to the power-leaf predicate
(`is_float_leaf` / `is_leaf`, exactly what the `**` arm already uses; a
non-float result still takes the guarded boxed `PyNumber_InPlace*` path, so
I1 holds — verify fast 916/916, obs_* byte-identical). The call then routed
through `pyc_rt_float_enter` → `pyf1_helper.f64` → `pyc_rt_float_leave`
(IR-confirmed; `trampoline` and `pyc_rt_call` disappear from the profile).

**Result — neutral, within noise:**

| s_call (200K/hot) | instr/iter | wall ratio |
|---|---|---|
| base (boxed `pyc_rt_call`) | 3934.9 | 0.571× / 0.517× |
| gate widened (float call path) | 3918.9 (spread 3873–3950) | 0.54–0.62× |

The ~16-instr delta is below the 1% run variance; wall overlaps. The
dispatch function was **reshaped, not reduced**: `trampoline` (5.6%) +
`pyc_rt_call` (2.2%) are replaced by `pyc_rt_float_enter` (4.5%) +
`pyc_rt_float_leave` (1.4%) + `pyc_rt_interp_enter` (2.4%) +
`pyc_rt_interp_leave` (2.0%) — every native call path pays frame setup +
observation regardless of which dispatcher it uses. **The gate change was
reverted** (measured-neutral; "measured or not made"); it is recorded here
as the experiment that falsifies the dispatch mechanism.

**Where the 3123 instr/iter call overhead actually goes** (post-gate
profile, `rec_s_call_h1.data`): the discriminator (s_call 3935 vs s_float
812, same arithmetic minus the call; oracle 1143 vs 847) puts pyc's call
overhead at 3123/iter vs the oracle's 297 — a 10.5× gap. It decomposes into:

1. **Callee param boxing (the dominant term).** `helper(v): return v *
   1.0000001` — `v` is an int candidate (named params are int candidates by
   design, failing closed at IntLoad). Called with float `x`, the `.f64`
   entry does `pyc_rt_slot_take` (4.3%) + `pyc_rt_unbox_int` (fails) +
   `PyNumber_Multiply` (1.2%) + `PyFloat_FromDouble`. `pyf1_helper.f64`
   self is 11.5%.
2. **Caller publish.** `pyc_rt_frame_local_set` (6.0%) +
   `pyc_rt_store_local` (2.6%) + `PyFloat_FromDouble` (2.3%) — the I2
   frame-mirror writes for the float accumulator `s`. Inherent to the
   observation contract, not pyc-only (CPython mirrors too).
3. **Frame setup + observation.** `float_enter/leave` + `interp_enter/leave`
   + `fire_monitor` (1.5%) — paid by every call path.

**What a real fix would need (report, not implemented — blast radius):**
- *Callee param typing:* make a float-return function's float-context
  params unbox as floats (FloatUnbox in the `.f64` entry, or drop them from
  int candidacy when used only in float contexts). This is a scope.cpp
  IntCandidates / codegen param-typing change affecting **every**
  float-returning function, and it can regress int-arg callers (the
  fail-closed default exists for that reason). Out of scope for a gate
  ticket.
- *Direct float call:* extend `direct_arg` to accept a live double and
  generate a `.direct(double)` entry — requires the callee param to be
  float-typed (same dependency as above) and touches the call ABI.
- *Small-helper inlining:* pyc has **no** function-inlining mechanism (only
  comprehension inlining, `collect_inlined_targets`). Inlining `helper`
  into `hot` would reduce s_call to the s_float shape (812/iter, beats the
  oracle) — but that is a large new compiler feature, explicitly the kind
  of change this ticket does not own.

**Verdict:** H1's stated mechanism (dispatch path) is falsified by direct
measurement. The arg/return-boxing half is real but is callee param typing,
not the call boundary; recovering it needs a param-typing or inlining
change outside this ticket's layer. s_call stays at ~0.52–0.57×.

---

## H3 (s_obj) — boxed-read tax. FALSIFIED as stated.

**Hypothesis (ticket):** `IntLoadBoxed` → PyLong alloc via a runtime call
per iteration; a cheaper boxing path recovers part of the gap.

**Test — append a constant (no boxing of `i`).** `s_obj_c0` replaces
`keep.append(i)` with `keep.append(0)`:

| s_obj (200K/hot) | instr/iter |
|---|---|
| s_obj (append `i`) | 2328.8 |
| s_obj_c0 (append `0`) | 2130.1 |
| s_float-shaped arithmetic | 811.7 |
| **boxing `i`** (s_obj − s_obj_c0) | **198.7** |
| **append machinery** (s_obj_c0 − arithmetic) | **1318.4** |

Oracle side (same probes): s_obj 1140.7, s_obj_c0 965.5, arithmetic 846.6
→ boxing `i` 175.2, append machinery 118.9.

**Gap decomposition (pyc − oracle = 1188.1/iter):**

| component | pyc | oracle | delta | share of gap |
|---|---|---|---|---|
| arithmetic | 811.7 | 846.6 | −34.9 | −3% |
| **boxing `i`** | 198.7 | 175.2 | **+23.5** | **+2%** |
| **append machinery** | 1318.4 | 118.9 | **+1199.5** | **+101%** |

The box tax is **parity-class**: pyc pays 198.7/iter to box `i`, the oracle
pays 175.2 for its side of the same append — a 23.5/iter delta, 2% of the
gap. A "cheaper boxing path" would recover at most that 23.5/iter, not the
1188/iter gap. **H3 as stated is falsified.** (The box is also partly
inherent, as the ticket anticipated: a list holds boxed ints and CPython
allocates too.)

**Where the gap actually is:** the per-iteration **method-call machinery**
— 1318.4/iter (pyc) vs 118.9/iter (oracle), 11.1×. The profile
(`rec_s_obj_n6.data`) localizes it: `_PyObject_GetMethod` (2.9%) +
`_PyType_LookupRef` (1.2%) + `pyc_rt_lookup_method` (1.4%) +
`vectorcall_prepend` (3.5%) + bound-method `_PyObject_Malloc`/`Free` (5.0%).
pyc redoes the full attribute→bound-method resolution **every iteration**;
CPython wins via adaptive specialization (a cached `LOAD_ATTR_METHOD` +
direct vectorcall to `list.append`'s C function, no per-iter lookup).

**What a real fix would need (report, not implemented — runtime layer):**
method-resolution caching / adaptive specialization for bound-method calls
(`obj.meth` hoisted or cached with invalidation on rebinding of `obj`).
The resolution machinery lives in `support.cpp` (`pyc_rt_call`,
`pyc_rt_lookup_method`, `trampoline`) — **not editable in this ticket**
(report-only per the ticket's "May not edit" list). A compiler-side
loop-invariant bound-method cache is possible in principle but needs
rebinding-invalidation tracking and is well beyond a gate fix; the ticket
itself marks s_obj best-effort.

**Verdict:** H3's stated mechanism (boxed-read tax) is falsified by direct
measurement — the box is parity-class (2% of the gap). The residual is
per-iter method resolution, a runtime specialization need reported above.
s_obj stays at ~0.77–0.80×.

---

## Summary against DONE WHEN

- (2) **s_unpack improves** (H2 win: 0.532× → 1.640×, committed `a0e3913`)
  — satisfies "at least one improves"; H1 and H3 carry written falsifications.
- (1) Quantification table: `notes/p2e-quantification.md`.
- s_call / s_obj do not win; the falsifying measurements and the runtime /
  typing needs that a real fix would require are recorded above rather than
  guessed at, per the P1 falsification pattern.