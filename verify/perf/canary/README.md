# Native-path canary probes (PERF_PLAN P3 deliverable 4)

Ten oracle-compared probes. They are the native-path canaries: each
engages the pyc native path, so if native codegen regresses, a canary
shows it even while the published workloads stay ceval
(NATIVE_PATH_FINDING.md §1).

Measured with `verify/perf_canary.py` (correctness + timing + engagement
in one record). Expected outputs come from the oracle at runtime, never
from a string (I5).

| probe | shape | engages native how |
|---|---|---|
| `s_float.py` | float accumulator loop (the BAR / `native_probe` shape) | call 3 of 6 (warmup window = 2) |
| `s_int.py` | int accumulator loop (overflow deopt path) | call 3 of 6 |
| `s_unused.py` | loop var unused | call 3 of 6 |
| `s_obj.py` | loop var read as object | call 3 of 6 |
| `s_unpack.py` | tuple unpack in loop | call 3 of 6 |
| `s_call.py` | nested call in loop (quiet-call path) | call 3 of 6 |
| `s_callint.py` | nested call in loop, INT args (P2f control) | call 3 of 6 |
| `s_callmix.py` | nested call in loop, MIXED int/float args (P2f control) | call 3 of 6 |
| `s_i64.py` | fused i64 sum in a function (CONTROL) | `direct_native`, call 1 |
| `i64_module.py` | module-level fused i64 sum | `direct_native`, call 1 |

Provenance: `s_*.py` are the P2 shape-survey probes
(`/tmp/opencode/p2/probes/`, surveyed in `notes/shape_survey.md`, base
`7953316`), committed here verbatim. `s_callint.py` / `s_callmix.py`
are P2f controls (coordinator-added 2026-12-27): the s_call shape with
int and mixed int/float args — the fail-closed contract for callee
param typing (PERF_PLAN §P2f). `s_float.py` is the same program as
`native_probe.py` in PERF_PLAN.md §"Probe sources" and NATIVE_PATH_FINDING.md §8.
`i64_module.py` is the PERF_PLAN.md `i64_module.py` shape.

Ratio convention (matches `notes/shape_survey.md` and the P2 bar):
**ratio = oracle / pyc**; > 1 means pyc faster.

## Regression metric: instructions are primary (2026-12-28)

Wall/cycle ratios on these binaries are bimodal in code layout: they
sit on an L1i set-conflict cliff (32K/8-way/64 sets), and the
ThinLTO link re-places all functions on any runtime-source change —
a pure layout shift (+112-byte pad on pristine source) reproduces a
+14% cycles "regression" at flat instruction counts
(`notes/p2g-cuts.md` §cliff; PERF_PLAN §Measurement protocol). Each
record therefore carries `pyc_instructions` (one extra run under
`perf stat -e instructions`; `null` when perf is unavailable). For
runtime/codegen changes that shift layout, `pyc_instructions` is the
layout-invariant PRIMARY regression metric; a cycles/wall regression
beyond run variance needs a layout control (pad or dead-code probe)
before it is attributed to the change.

Reading a canary result:

- `MISMATCH` — pyc and the oracle disagree on exit or stdout. That is a
  correctness measurement (I1 class), reported not retried.
- ratio down from its recorded band — native-path regression candidate;
  check the `engaged` field before attributing: a probe that silently
  stopped engaging native would show a ceval-band ratio instead.
- `engaged=false` with the probe still correct — the native path fell
  back to ceval; visible here, which is the point of the field.

The P1 flip gate ("native path >= 1.0x oracle ceval on the float-loop
probe") is measured by:

    ./verify/perf_canary.py --only s_float