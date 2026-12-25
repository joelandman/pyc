# P1 — Native dispatch policy: findings (WIP)

Branch `p1-dispatch`; base = integrated devel (C18/C19, P2b/c/d merged).
Runtime edits in `compiler/src/rt/support.cpp` (P1 lock), env-gated for
experiments. Oracle `$PYC_SYSROOT/bin/python3` (3.14.7), env scrubbed.

## Root cause — CONFIRMED (experiment 1)

- Mechanism (NATIVE_PATH_FINDING §2), measured: the native trampoline is
  installed LAZILY on the 3rd *native-dispatched* call (`kWarmupCalls=2`,
  `pyc_warmup_dispatch`); calls arriving from a ceval frame
  (`_PyFunction_Vectorcall`) advance adaptive state but are NOT counted.
  A once-called entry never goes native, and neither do its ceval-called
  callees.
- nqueens, current policy: `native_engage.py` = **0 native samples (0.0%)**,
  1407 ceval, engaged=False. Instrumented warmup counters: `solve warmup=1`
  (<2), direct=0 — solve is called once from the native module body, so the
  window never closes.
- NEW finding: nqueens `rec` (nested closure) is **UNBOUND**. It is created by
  ceval's MAKE_FUNCTION inside solve's ceval body, never via
  `pyc_rt_make_function`, so it has no `Bound` and no `g_code_bound` entry.
  No dispatch policy can make it native while solve runs in ceval. Under H2,
  solve goes native, its `Op::MakeFunction` calls `pyc_rt_make_function(rec)`,
  and rec becomes bound (measured `bound=1`, warmup=25).
- Control: i64sum (`direct_native`) engages on call 1 — 89% `pyf3__sumcomp_`.

## H2 (uniform direct_native) — workload measurements

Policy: `PYC_P1_FORCE_DIRECT=1` arms the trampoline at creation for every pyc
function (`pyc_rt_make_function`). 1 warmup + 7 runs, median, scrubbed env,
harness wall (`time.perf_counter` around subprocess). ratio = oracle/pyc.

| workload    | current | H2     | oracle | H2/current | H2/oracle | output |
|-------------|---------|--------|--------|-----------|-----------|--------|
| nqueens     | 0.764 s | 0.060 s| 0.899 s| **12.7×** | **15.0×** | identical |
| spectralnorm| 1.243 s | 1.159 s| 1.660 s| 1.07×     | 1.43×     | identical |
| nbody 500k  | 1.463 s | 5.63 s | 3.28 s | **0.26×** | 0.58×     | identical |
| s_float BAR | 0.307 s | 0.294 s| 0.512 s| ~1.0×     | 1.74×     | identical |

Engagement (`native_engage.py`): nqueens H2 = `pyf2_rec.i64` 56.2% (engaged);
nbody H2 = `pyf2_advance` 66.4% (engaged). s_float unchanged (gate met).

## The nbody regression (critical, contradicts ticket premise)

H2 makes nbody **3.8× slower** than the current policy (1.46 → 5.63 s) and
slower than the oracle. `advance` is tuple-unpack + list-index heavy — the
shape where native loses (shape_survey: s_unpack 0.41×). The current policy
keeps it in ceval (link-model win); H2 forces it native. This falsifies the
ticket premise "engaging native will NOT lower the published ratios" — true
for s_float/nqueens/spectralnorm, FALSE for nbody.

Caveat: oracle nbody measured 3.28 s here vs NATIVE_PATH_FINDING's 1.75 s
(different host/load/method). The H2-vs-current regression is same-session,
same-method, and engagement-confirmed regardless.

## Preliminary read

Uniform H2 is NOT universally beneficial: big win nqueens, small win
spectralnorm, neutral s_float, big regression nbody. A blanket flip would
lower nbody's published band. Policy choice pending I6, H1, state diff.

Mid-run bug found+fixed: `getenv(...)?1:0` treated `FORCE_DIRECT=0` as on.
Conclusions use default-off vs `=1`-on, which is unaffected.

---

# Session 2 (fresh) — H1 implemented + measured, H3 closed, policy chosen

All numbers below are SAME-SESSION (Dec 25, this worktree, binaries rebuilt
from the H1-edited support.cpp, one binary per workload, policy selected at
runtime by env). Method: `/tmp/opencode/p1/timeit.py` (1 warmup + 7 runs,
median, scrubbed env, harness wall), `-O2` (canonical perf flag, per
verify/perf/baseline.json). Outputs byte-identical to oracle everywhere
(not per-row). Engagement: P3's native_engage.py; state: P3's spec_diff.py.

## H1 implementation (PYC_P1_COUNT_CEVAL, support.cpp, env-gated)

- `p1_counting_vectorcall`: counting wrapper installed as the vectorcall of
  every bound, non-direct_native function AT CREATION (pyc_func_watch
  CREATE + MODIFY_CODE paths). Counts EVERY call (ceval or native-dispatched
  — both route through the vectorcall field); the call observing
  `done == kWarmupCalls` swaps in the trampoline and runs native (same
  off-by-one as pyc_warmup_dispatch). Warmup calls execute via
  `_PyFunction_Vectorcall` → adaptive state advances in ceval (parity kept).
- `pyc_warmup_dispatch` early-returns under H1 (wrapper counts everything;
  avoids double-count).
- Unbound functions (ceval MAKE_FUNCTION, e.g. nqueens rec) get NO wrapper:
  no Bound; the trampoline would refuse them.
- Default-off path is behaviorally identical to f5ce3b2 (gated branches).

## H1 structural analysis — why H1 cannot reach nqueens (confirmed)

- nqueens `solve` is called ONCE from the native module body (pyc_rt_main
  takes a native body pointer — the module body is not a PyFunction, never
  wrapped). H1 counts it once → solve stays ceval. No k≥2 window closes.
- nqueens `rec` is UNBOUND (created by ceval's MAKE_FUNCTION inside solve's
  ceval body): no Bound → no wrapper → no counting, ever. rec can only
  become bound if solve goes native (its Op::MakeFunction →
  pyc_rt_make_function) — which H1 cannot trigger for a 1-call function.
- Measured: nqueens H1 = 0 native samples, engaged=False, 0.6964 s
  (= current 0.6965 s). H1 does nothing for nqueens. Confirmed the
  ticket's open question: rec first needs solve native; H1 may not trigger
  it — measured: it does not.

## H1 measurements (same session, -O2, median of 7)

| workload      | oracle | current  | H1       | H2       | H1/cur |
|---------------|--------|----------|----------|----------|--------|
| nqueens       | 1.1411 | 0.6965   | 0.6964   | 0.0548   | 1.00×  |
| spectralnorm  | 1.4750 | 1.1116   | 1.1431   | 1.0325   | 0.97×  |
| nbody 500k    | 1.7569 | 1.3205   | 1.3081   | 5.2914   | 1.01×  |
| s_float (bar) | 0.4846 | 0.2900   | 0.2899   | 0.2702   | 1.00×  |
| s_cevalcall   | 0.1149 | 0.0753   | 0.2069   | 0.2621   | 0.36×  |

- s_float bar: H1 = 1.67× oracle (≥1.0× met). current 1.67×, H2 1.79×.
- nbody: H1 NO regression (advance counted once → ceval). H2 4.0×
  regression confirmed same-session (1.32 → 5.29 s).
- spectralnorm H1: engaged=True (mul/t/mat/at/inner native, 39.7% samples)
  but ~3% SLOWER than current — the native bodies lose at this shape
  (publish tax; NATIVE_PATH_FINDING §4), and main stays ceval. H2 (main
  native too) is 8% faster than current — the win needs main native, which
  H1 cannot give a 1-call function.
- s_cevalcall (new probe: ceval main loops 2M calls into bound f):
  current 0.075 s (specialized CALL + ceval f) vs H1 0.207 s (generic CALL
  + native f) vs H2 0.262 s. H1 is 2.7× slower — the generic-CALL +
  native-boundary tax on a small hot function. This is the measured
  "what a generic CALL costs a ceval caller" answer (SPEC_FAIL_CALL_VECTORCALL
  story, support.cpp:1364-1373): on this shape the tax dominates.

## H1 state diff (spec_diff.py, P3 tool)

| program      | current   | H1                          | H2                          |
|--------------|-----------|-----------------------------|-----------------------------|
| s_float      | div=0     | div=0                       | div=1 (hot, 12 lines)       |
| s_cevalcall  | div=0     | div=1 (main, 1 line)        | div=2 (f 3 lines, main 10)  |
| nqueens      | div=0     | div=0                       | div=2 (solve 17, rec 15)    |

- H1's only divergence: main's `CALL` stays generic (pyc) vs
  `CALL_PY_EXACT_ARGS` (oracle) — exactly SPEC_FAIL_CALL_VECTORCALL: the
  wrapper is a non-standard vectorcall, so no caller CALL can specialize
  onto f, ever. Behaviorally equivalent (generic CALL computes the same
  value; specialization is a perf optimization), but OBSERVABLY divergent
  via dis(adaptive=True) — a real state-parity cost the old lazy-policy
  did not have (it kept callers specialized during warmup and deopted on
  the version clear at swap time).
- H2 diverges everywhere: 0 ceval runs → compile-time template state vs
  oracle's specialized stream. Confirms the ticket's H2 prediction.
- current: full parity on all three probes.

## H2 corpus I1 failure (disqualifying, reproduced same-session)

- `verify/corpus/language/except_exc_collect.py`: oracle `as True / bare
  True`; pyc current + H1 correct; **pyc H2 `as False / bare False`** —
  silent wrong answer (I1). The weakref target is kept alive: native
  execution holds a reference ceval would not.
- Localization probe (probes/exc3.py: inner called 3× → native under H1):
  H1 still CORRECT, H2 wrong. So the bug is not "ran native" per se — it
  requires H2's create-time-armed / 0-ceval-run profile. Latent for any
  policy that arms functions that never run ceval; flagged for the
  Architect (fix is native-frame/trampoline territory, outside P1 bounds).
- H2 fast corpus: 913/914 (prior session's fast_h2.log) — this failure.
  H1 fast corpus: **914/914 (100%)**, RC=0 (fast_h1.log). Baseline
  (current, pre-edit): 914/914 (fast_baseline.log). Default-off on the
  edited source: pending (fast_default_edited.log).

## H3 — CLOSED with measurement

- Symbols: `_Py_Specialize_*` are LOCAL (`t`) in libpython3.14.so (nm -D:
  0 exported) but GLOBAL (`T`) in the static archive libpython3.14.a that
  pyc links — linkage is NOT the blocker.
- The blocker is semantic, measured (probes/h3_poly.py + oracle inline):
  the adaptive state of the SAME source (`a + b`) is a function of the
  RUNTIME call sequence and is MUTABLE: mono (int,int) → BINARY_OP_ADD_INT;
  poly (int, then float) → BINARY_OP_ADD_FLOAT (final state reflects the
  LAST call's type). Each `_Py_Specialize_*` consumes runtime context
  (operand values, globals dict, frame/stack state) that only exists by
  RUNNING the body or from profile data of a run. Without execution there
  is no feedback to drive specialization; any guessed type yields a state
  that can diverge from the oracle (observable via dis(adaptive=True) —
  what spec_diff measures), violating "equivalence proven by diff".
- Note: P3's twocall control (coordinator handoff) shows the 2-call window
  already reaches oracle-level specialization for short functions — the
  window is NOT where specialization is lost; the 0-ceval-run case (H2)
  is, and pre-specialization cannot fix it without a run.
- Exact C signatures of each `_Py_Specialize_*` in this build: UNKNOWN
  (not verified; the closure argument does not depend on them).

## I6 / gates

- Controls under H1: native_probe engaged (pyf1_hot 65.7% samples),
  i64sum engaged (pyf3__sumcomp_) — the direct_native / 6-call shapes
  behave identically under H1.
- fast (current baseline, pre-edit): 914/914, 100% (fast_baseline.log).
- fast under H1: 914/914, 100%, RC=0 (fast_h1.log) — no new failures.
- fast under H2 (prior session): 913/914 — except_exc_collect I1 failure.
- fast default-off on edited source: **914/914, 100%, RC=0**
  (fast_default_edited.log) — the default path of the edited support.cpp
  is confirmed clean; the H1/H2 seams change nothing when off.
- s_float bar: current 1.67×, H1 1.67×, H2 1.79× oracle — all ≥1.0×.
- Full `verify metric` (Lib/test) NOT run: the chosen policy is default-off
  (behaviorally identical to f5ce3b2, whose metric is devel's published
  number), so the delta is zero by construction; H1/H2 are not adopted.
  Documented subset instead: the fast corpus above.

## FINAL POLICY CHOICE — no policy passes; KEEP CURRENT (default-off)

- H1: implemented, measured, NOT adopted. Engages nothing hot
  (nqueens structurally unreachable; spectralnorm callees engage but the
  workload is ~3% SLOWER), costs caller-CALL specialization (measured 1-line
  state divergence + 2.7× on s_cevalcall), regresses nothing. No upside to
  ship. Kept env-gated for the Architect.
- H2: NOT shippable. nbody 4.0× regression + corpus I1 silent wrong answer
  + full adaptive-state divergence. Its wins (nqueens 12.7×, spectralnorm
  1.08×, s_float 1.07×) are real but inseparable from those costs under
  create-time arming.
- H3: closed (measurement above).
- Combination: H2 subsumes H1; no combination escapes H2's I1 failure.
  Shape-conditional arming (arm nqueens-solve but not nbody-advance) would
  be callsite/shape dispatch — I3 violation — escalate to Architect.
- Current policy: no regressions (nbody 1.32 s, 1.33×), 100% corpus, full
  state parity on all probes. nqueens stays 0% native — its published band
  is the link model (NATIVE_PATH_FINDING §1-3); the 12.7× nqueens win is
  parked as a known-until-P2 opportunity (native bodies must first stop
  losing at call-heavy shapes; then revisit create-time arming WITH the
  I1 frame-liveness bug fixed).

### Equivalence argument for the chosen (current) policy

- Caller CALL caches: UNCHANGED from f5ce3b2 — lazy trampoline, standard
  vectorcall during warmup (callers specialize), version clear at swap
  (callers deopt to generic CALL → dispatch to trampoline). Default-off
  code path is behaviorally identical (gated branches only).
- Adaptive-state parity: UNCHANGED — warmup window untouched; spec_diff
  div=0 on s_float/s_cevalcall/nqueens (measured).
- nbody: UNCHANGED (1.32 s same-session; H1 also neutral — the regression
  is H2-only).
- I6: fast 914/914 baseline; default-off-on-edited 914/914 (confirmed).

## Coordination needs

1. Architect: native-frame reference-liveness bug (except_exc_collect under
   H2 profile; H1-native variant correct — needs 0-ceval-run arming to
   trigger). Blocks any future create-time-arming policy.
2. Architect: the nqueens 12.7× opportunity is real but gated on (1) and
   on P2 making native bodies win at call-heavy shapes. Do not flip
   dispatch before then.
3. support.cpp lock: H1 seam (PYC_P1_COUNT_CEVAL) + H2 seam
   (PYC_P1_FORCE_DIRECT) + instrumentation (PYC_P1_WARMUP_DEBUG) are all
   env-gated, default-off, committed on p1-dispatch (not merged).