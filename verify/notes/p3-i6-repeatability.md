# I6 harness repeatability check (PERF_PLAN P3 deliverable 5)

Base: C19 integrated (`7e4fbc3` + P3 commits). Host: shared, load
5.1–7.7 during the runs (P1 agent active). Protocol: `make -C verify
metric` (the CI line: `-O0`, 32 jobs, `--stdlib`, oracle = sysroot
3.14.7), three consecutive runs, 2026-12-25 03:20–04:45 UTC. Raw
records: `/tmp/opencode/p3/i6_run{1,2,3}.{json,log}` (ephemeral).

## Result

| run | pass | vs baseline 376/389 | ORACLE_UNSTABLE count |
|---|---|---|---|
| 1 | 375/389 (96.40%) | -1 | 10 |
| 2 | 375/389 (96.40%) | -1 | 10 |
| 3 | 374/389 (96.14%) | -2 | 11 |

The harness runs cleanly: no harness errors, the case set is the
documented 389, ~28 min per run, and the non-pass set is stable apart
from the jitter below.

## Case-level story (all three runs)

- **"now fails" vs baseline, every run: `test_argparse` —
  `DID_NOT_COMPILE` ("compiler timed out").** Attribution measured, not
  assumed: the single-case re-run at load 4.9 passes byte-identical
  (100%, 1/1, elapsed collapsed). It is the documented compile-timeout
  under parallel load (STATUS 2026-12-24 recorded the same), not a
  semantic failure. Under a quiet machine / bigger compile budget it
  should pass; the metric's 120 s compile limit is the binding
  constraint on a loaded box.
- **`test_runpy`: oracle-side TIMEOUT in all 3 runs** ("CPython did not
  finish within 600s") — the documented pre-existing oracle-side
  timeout, unchanged.
- **Jitter, the documented coin-flip class:**
  - `test_logging`: ORACLE_UNSTABLE in run 3 only (375 → 374). The
    oracle disagreed with itself; the comparator labels it "not a
    compiler regression".
  - `test_signal`: ORACLE_UNSTABLE in all 3 runs; its flag composition
    moved (STDOUT_DIFFERS+ORACLE_UNSTABLE → ORACLE_UNSTABLE) — the
    measurement-line shape varies run to run.
- **`test_xpickle` passes in all 3 runs.** The C19 fix holds at the
  harness level (it was the one reproducible non-pass at the 375/389
  measurement of 2026-12-24).

## What this means for P1's policy experiments

- The I6 gate is repeatable to ±1 case (374–375) on a loaded box; the
  jitter is oracle coin-flips, not compiler noise. A policy delta
  smaller than ~1 case is below this harness's resolution on a loaded
  machine; a delta that moves a case the coin-flip list does not name
  (test_argparse/test_runpy/test_logging/test_signal excluded) is
  signal.
- `test_argparse`'s compile timeout is load-sensitive: run policy
  experiments when the box is quiet, or raise `--compile-timeout`, or
  the number will carry a phantom -1.
- The committed baseline (376/389) is stale and the refresh still
  needs `accept` + a user decision — P3 does not accept.