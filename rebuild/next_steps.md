# Next steps — performance (plan question A)

**Date:** 2026-11-23
**Status:** planning. No lock-file edits here. CHARTER §4 / I9 (a claim is
measured, or it is not made) governs every item.

The performance question from the roadmap was "what is next for
performance?" This file answers it as an ordered list, with the immediate
decision at the top. Correctness > completeness > performance
(STATUS.md priority): a faster pyc that disagrees with CPython is a wrong
program, and I2 (no semantic divergence for perf) is a hard floor on every
item below.

## Measured current state (2026-11-23)

- General unboxing is **done** — all 16 steps in `rebuild/UNBOXING.md`
  landed. `s += i*j` at `-O2`: 0.007s vs CPython 0.197s (C folds the O(1)
  form, so it is not the right bar for the local shape).
- The `sum(<single-clause genexpr>)` fusion is reached on a once-called
  function only for `sum(<the index or an i64 constant> for name in range(...))`
  with no filter. That body is an i64 accumulator and sets
  `direct_native`. Measured 2026-11-30, `-O2`, N=20_000_000: pyc
  0.63–0.66s, CPython 1.19s. The boxed drain (matmul's
  `A[i][k]*B[k][j]`, any filtered genexp) stays behind warmup: forcing
  that trampoline on was **3.86s vs CPython 1.21s**. A shadowed `sum`
  is not fused (`pyc_rt_is_builtin_sum`). Detail:
  `FUSION_RUNTIME_FINDING.md`.
- The loop-only sibling that takes the same captures as parameters and
  unboxes its `for k in range(N)` to a native int runs ~1.18×
  (STATUS.md 2026-11-18). That sibling is still the bar for item #1.
- Baseline `verify/perf/baseline.json` re-recorded as the **full set**
  (10 workloads, matmul included) on marvin — the first baseline that can
  show the fusion lever. Fusion-enabled record: `matmul` 1.14×, numeric
  1.26–1.33×, pure-python 1.16–1.21×, c-bound 1.00× (relative-to-oracle;
  the machine-invariant quantity). Prior `hal9k` record was smoke-only and
  predates fusion.

Full detail and the open question: `rebuild/STATUS.md`; the design for #1:
`rebuild/FUSION_UNBOXING.md`.

## 1. Fusion unboxing — index/constant shape landed; matmul element has not

**Landed (2026-11-30):** `sum(<name or i64 const> for name in range(...))`
with one clause and no filter. The index and the accumulator are i64.
Overflow continues the same sequence as a PyLong from the next index.
This shape sets `direct_native`. It does **not** call
`emit_for_range_loop` (that helper restarts the range on deopt).

**Still open, and the index-only slice lost (2026-11-30):** an element
that is not the index, including matmul's `A[i][k]*B[k][j]`. Three
forms of one N=40 matmul, checksum `135031160.000000` both sides, `-O2`:

- Once-called bytecode (the sum sits in the listcomp): pyc 0.0069–0.0072s,
  CPython 0.0065–0.0080s. Within the noise of a 7ms run.
- Native boxed `<sumcomp>` (named `dot`, timed on the call after warmup):
  pyc 0.0072–0.0075s, CPython 0.0069–0.0071s.
- Native `k` as i64, product and accumulator still boxed. Forty repetitions
  of the named `dot` matmul after two warmup calls: pyc 2.78–2.95s, CPython
  0.28–0.31s (repeated total `5401246400.000000` both sides). About 10×
  slower. The same lowering raised `UnboundLocalError` on `j` when the sum
  lived in `[… for j in range(N)]` and that function left warmup. It was
  reverted. `direct_native` stays off for this shape.

**Rejected (2026-12-01):** do not unbox a vector or a tile by looking at
loop indices and element side effects, and do not store list-of-lists as
unboxed arrays or tiles. The partial form (unbox `k`, rebox it for
`__getitem__`) was the 10× loss above. A new layout would also change list
and element identity. A scalar `double` accumulator was not measured and is
not a reason to build that machinery. The decision is written out in
`FUSION_UNBOXING.md` under "Rejected". The i64 index/constant sum stays.

Trace parity of the i64 sum's first call (one `<sumcomp>` frame) is left
as it is. No language-corpus test compares those events to CPython's
`<genexpr>` yields. An ownership checker was not added: `release` must
still decref a loaded accumulator that was never `mark_owned`, and the
heap-int lock is `sum(2**62 for _ in range(4))` plus the `any`/`all`
cases in `genexpr_fusion_builtin.py`.

**Checked:** `make -C verify fast` 871/871, no impactful difference
(869 byte-identical). `case_208.py` and `case_209.py` still
`STDERR_DIFFERS`, as before. Matmul was not re-timed; its element is
outside this shape. `make -C verify verify` was not re-run.

## 2. Fill the empty `real-app` perf class
**Status: DONE (2026-11-28).** `verify/perf.py` declares `REAL_APP`; two
workloads now use it:

- `json_validate` — runs the real, dependency-free third-party package
  `fastjsonschema` (vendored under `verify/corpus/realapp/`) to validate a
  deterministically generated dataset; the validator it generates at
  runtime also runs under pyc.
- `host_encode` — runs the real, dependency-free package `idna` (vendored
  beside it) to encode N host names to IDNA/punycode.

Both are pinned, deterministic, no clock/rand/network (perf.py docstring,
I9). The vendored source is folded into the set pin via the new
`Workload.pinned_files` field + `pin_hash` extension, so editing the
third-party code changes the set identity like an input edit would. They
were sized to ~1.5 s of work on the oracle and validated byte-identical
under pyc vs CPython.

This was the *only* named class the committed full-set baseline
(`verify/perf/baseline.json`, matmul included) did not exercise. It is
also where the fusion lever (#1) gets validated on genexpr-dense code,
since no named workload exercises that shape heavily. Once #1 proves the
native-range counter win, a genexpr-dense real-app workload is the direct
target to show it — so #2 and the genexpr-dense recheck in #4 are one
effort, expressed in two places.

## 3. Characterise perf variance → turn the nightly gate into a real gate
**Status: DONE (2026-11-28).**

The nightly `perf` (full set, `metric.yml`) was warning-only: drift beyond
±15% was a red warning, not a failure, "until run-to-run variance is
characterised". That is now done.

- `verify/perf_variance.py` characterises the per-workload and per-class
  run-to-run spread of the **speedup** (oracle/pyc median — the
  machine-invariant quantity; STATUS.md documents it moving ±5% across
  machines vs ±49% in absolute seconds). It gates on
  `max(absolute_floor, spread_multiple × robust_CV)`: `absolute_floor`
  (0.02) keeps trivially-stable c-bound workloads from gating at a
  sub-percent number, and the **robust** CV (1.4826 × MAD/median, not plain
  std) keeps one environmental blip from setting the gate. Both knobs are
  passed in and recorded in the file, so the number is auditable (I9).
- `verify/perf/variance.json` commits the current model (smoke set, 5 runs,
  marvin 64c). The gate (`perf_compare --variance`) fails a workload when
  its current speedup falls more than its threshold below the baseline.
  `perf_compare` still defaults to warning-only (exit 0) with no
  `--variance`; the gate is opt-in and CI-turns-on via the workflows.
- The model is **run-specific** — it is what it was measured on. CI's own
  quiet runner differs from this shared dev box, so re-characterise on CI
  (or in place) after any runner/flag change. The per-workload numbers
  transfer across host classes only because the gate compares speedups,
  never absolute time.

Depends on nothing; ran in parallel with #1.

## 4. Later slices (after the immediate work)

- Unbox the `<sumcomp>` accumulator — only after its elt's int arithmetic
  is itself routed through the unboxed path (not the matmul shape; a later
  slice, per FUSION_UNBOXING.md).
- Re-check whether the nightly set should add a genexpr-dense workload
  (see #2) so the fusion lever has a direct target.

## Ordering

Do **#1** (after the measure-first call) — the highest value and the
direct continuation of the unboxing work. **#3** is done; it was the
parallelisable work that turned the perf gate into a real gate (a variance
model committed at `verify/perf/variance.json`). **#2** needs the harness
+ a pinned corpus but is independent of #1/#3. None of #1–#4 is a quick
continue; #1 is a dedicated, correct-risky effort.
