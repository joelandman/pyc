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