# P3 re-baseline protocol (prepared — GATED, not yet executed)

PERF_PLAN.md §P3 deliverable 3. Status: **protocol prepared; the final
re-baseline is gated** on the integration order (P2 → P1 policy flip →
P3 re-measure). The coordinator signals when P1's flip has landed; until
then no final re-baseline table is published, unilaterally or otherwise.

## What is already recorded (preliminary "before", NOT the final table)

- **Canary before-baseline at this base** (C19 integrated, `844c91b`):
  `verify/perf_canary.py` full suite, 8/8 correct, 8/8 engaged, load
  ~4.7, `-O2`, 1 warmup + 7 runs, median, ratio = oracle/pyc:
  s_float 1.590x, s_int 2.359x, s_unused 2.054x, s_obj 0.825x,
  s_unpack 0.549x, s_call 0.480x, s_i64 5.688x, i64_module 6.172x.
  Raw record: `/tmp/opencode/p3/canary_full.json` (ephemeral; numbers
  also in commit `844c91b`). This is the "before" for the P1 flip
  comparison on the native-path shapes.
- The published workload bands (`verify/perf/baseline.json`, 2026-11-09)
  are NOT re-measured here; they are stale by NATIVE_PATH_FINDING §1
  (the hot loops are ceval) and the re-baseline that replaces them is
  the gated deliverable.

## The protocol (for the gated re-measure)

Environment, every run:

1. `export PYC_SYSROOT=$HOME/opt/py-sysroots/cp314-3.14.7-tier1`.
2. ALWAYS `env -u LD_LIBRARY_PATH -u PYTHONPATH` around every manual
   invocation (NATIVE_PATH_FINDING §7: a stale LD_LIBRARY_PATH shadows
   the sysroot with CPython 3.14.5). Harness runs use `measure.py`
   `child_env`, which strips LD_LIBRARY_PATH and pins PYTHONHASHSEED=0.
3. Oracle: `$PYC_SYSROOT/bin/python3`. Never bare `python3`.
4. Compile: `./compiler/tools/pyc prog.py -o out -O2` (clang-22
   toolchain; `make -C compiler` first). Compiled binaries take their
   own argv (nbody takes `500000`, not the source path).
5. Timings: 1 warmup + 7 runs per side, alternated, median (the
   `verify/perf_run.py` protocol; wall clock around the whole process,
   symmetric on both sides).
6. Record `/proc/loadavg` with every timing batch and quote it with the
   numbers (this host is shared; the P1 agent runs on it).
7. `perf`: `kernel.perf_event_paranoid` is 1 for this work (coordinator
   restores at integration; do not restore mid-flight). Flat recording:
   `perf record -F 3997`.

Workload set for the re-baseline:

- the three NATIVE_PATH_FINDING workloads: nbody
  (`verify/corpus/programs/nbody.py`, argv `500000`), spectralnorm and
  nqueens (`verify/perf/workloads/`);
- the i64-sum probes (canary `s_i64`, `i64_module`);
- the full canary suite (`verify/perf_canary.py`), which re-measures
  every native shape and its engagement in one record.

## Anomaly reconciliation (required content of the re-baseline)

Per NATIVE_PATH_FINDING §8, the re-baseline must explain or record as
UNKNOWN, each with per-run data:

1. **Wall-vs-task-clock (§8.1).** Harness wall ratio 1.33x (pyc 1.311 s,
   oracle 1.750 s) vs task-clock ratio ~1.14x; `/usr/bin/time` on the
   oracle gives 1.50–1.57 s, matching its task clock, not the harness's
   1.750 s — the harness adds ~0.2 s of non-CPU wall to the oracle only.
   Method for the re-measure, per workload, per side: measure the same
   run three ways — (a) harness wall (perf_run protocol), (b)
   `/usr/bin/time` wall, (c) task clock (`/usr/bin/time -v` "User time +
   System time", or `perf stat` task-clock) — and publish all three with
   the per-run samples. Candidates to discriminate (§8.1): process-load
   attribution, page-cache interleaving, fork/exec, teardown. The
   smallest discriminating experiment: run the oracle side under
   `perf stat -e task-clock,cycles,instructions` interleaved with
   `/usr/bin/time`, alternating sides, and check whether the ~0.2 s
   tracks the harness's process handling (fork/exec/teardown) rather
   than the program. Quote ratios with the method that produced them.
2. **i64-sum baseline delta (§5).** Both sides moved since 2026-11-30
   (pyc: `28dc9d7`, `297b10b`; oracle-side delta unexplained).
   Re-measure the oracle side with per-run data at the re-baseline base;
   if it still disagrees with the recorded 1.19 s without a cause,
   record it as UNKNOWN in the published table.
3. **C14–C17 movements (§6).** nqueens ~0.02 s / spectralnorm ~0.05 s
   moved in slices that should not move a ceval workload. Re-measure
   with per-run data before any claim; candidates: run variance, or an
   effect on the (native) module-body call sites. Until measured:
   UNKNOWN.

## Publication rules

- The re-baseline table replaces the stale bands only with the
  coordinator's signal and a measured reason in the commit (the
  re-record rule of `verify/perf_compare.py`).
- `make -C verify accept` is never run by P3.
- Every number carries its method (harness wall / `/usr/bin/time` /
  task clock) and its load. Numbers without a run behind them are not
  results.