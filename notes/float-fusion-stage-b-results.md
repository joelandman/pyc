# Float-fusion Stage B — results and the +96B root cause (2027-01-02)

**Status: LANDED.** Stage B prototype + the code-object cache landed on devel
as `d42964a` (commits `246f988` lower+rt, `314c413` rt). This note records the
investigation that closed the +96B instruction gap at the N=1000 matmul pin,
the cache-vs-hoist decision, the measured results, and the published-table
impact. Design: `notes/float-fusion-c-design.md`. Scope:
`notes/float-fusion-scope.md`. Probe evidence: `notes/float-acc-probe-results.md`,
`notes/float-key-boxing-cost.md`.

## What landed

1. **Native float `<sumcomp>`** (`build_float_sumcomp`, lower.cpp): `sum(<genexpr>)`
   over float lists lowers to a scalar-double accumulator; each element is read
   through a runtime-check-gated direct load (`ListGet` + `FloatUnbox`, or
   `ListGet2Float`/`ListGet2i_float` for the nested `A[i][k] * B[k][j]` matmul
   shape). A failed guard or a read miss drains the rest of the range with boxed
   `PyNumber_Add`; an empty range returns the int 0 that CPython's `sum()` seed
   is. The result is CPython's `sum` for every input (I2). Two `<sumcomp>`
   functions per sum site: the boxed drain fallback and the fused fast path.
   The i64 gate takes precedence; the float path is its sibling.
2. **Code-object cache** (`pyc_rt_make_function`, support.cpp): the per-call
   code-object rebuild is memoized per loop-invariant site, keyed by impl
   pointer. Gated on `direct_native` (arms `func_vectorcall` at creation, never
   consults the shared `Bound`'s `warmup_calls`) and on no pending
   `g_adopted_code`/`g_extra_consts` (those make the code object
   input-dependent). Fresh `PyFunction` per call; the cache holds a strong ref
   to the code object for the process lifetime.

## The +96B investigation

The fused prototype was *slower* than the unfused baseline at the N=1000 pin
(+96.19B: proto 911.21B vs base 815B) despite winning per-element. The
decomposition (perf, instructions):

| component | delta | share |
|---|---|---|
| fused loop, per element | −225B (590 vs ~815–837 instr/element) | win |
| `<sumcomp>` function-object creation, N² times | +273B | the gap |
| other per-call (guard/prologue/drain/row boxing) | +49B | |
| net | +97B ≈ +96B | |

Root cause: the synthetic `<sumcomp>` function object is rebuilt once per sum
call (N² times); each rebuild costs ~273–281K instructions through
`pyc_rt_make_function → make_func_code → build_linemap → append_varint`
(33.8% of the proto at N=1000; `append_varint` alone 26.6%, serializing 1815
location records). Per-creation cost is constant across N=250/500/1000 while
the total scales N² — the signature of one function object per sum call.
Clean N-scaling (structurally identical, function-wrapped programs
`mm250f.py`/`mm500f.py`): proto−base +17.53B / +54.87B / +96.19B; fit
proto ≈ 590·N³ + 322K·N², base ≈ 837/elt constant.

A structural confound was identified and resolved en route: an earlier "5×
per-element anomaly" was flat-module-level vs function-wrapped structure (a
code-path difference), not N. The baseline avoids the cost because devel had
no float fusion: base runs the inner sum as a plain genexpr under ceval
(75% `_PyEval_EvalFrameDefault`, zero `make_function` samples).

H2 asymmetry (`PYC_P1_FORCE_DIRECT=1`): at N=1000 proto 915B vs base 3553B
(3.9× proto win under H2) — the default-mode regression was purely the
creation bug, not the fused path.

## Cache vs hoist — the decision

Two fixes were scoped before choosing (the user asked for a benefits/safety/
risks table):

| | cache the code object | hoist the function object |
|---|---|---|
| benefit | recovers ~273B (85% of per-call overhead) | recovers the same ~273B |
| key measurement | — | `PyFunction_NewWithQualName` = **0.01%** of the profile: function-object creation is essentially free; hoisting adds ≈0 over caching |
| safety | code object built from static per-site data; GIL runtime; the only `co->co_flags` write is on a throwaway `PyCode_NewEmpty` in `pyc_rt_push_frame`, not this path | fused sumcomp has `nfree=0`, `closure=null`: the function object holds no captured state; captures flow in as positional params per call |
| risk | `g_code_bound` assumes 1:1 code↔Bound; cache must separate code-attach (once) from function→Bound registration (per call) | must be gated on `nfree==0`/no-cells; cell-bearing shapes (nested-lambda capture, walrus) need a live closure cell — hoisting those would stale it → wrong value |
| verdict | **chosen** — same payoff, no correctness gate, semantics untouched | safe for matmul only with extra machinery |

Parallelization concern (cache): not impeded. The target is a GIL build
(`sys._is_gil_enabled()` True, empty `abiflags`, `libpython3.14.so` not
`libpython3.14t.so`); code objects are immutable on this path; sharing them
is CPython's own model. The creation path *already* carries non-thread-local
global stashes (`g_code_bound`/`g_weakref_bound`/`g_func_bound` and the
make_function stash slot, support.cpp:715 "Not thread-local"), so caching
introduces no new concurrency hazard. Free-threading would need those stashes
thread-localized — a pre-existing constraint, not something caching creates.

## Cache safety argument (why the shared Bound is sound)

- `warmup_calls` lives **in the `Bound`**; a shared Bound across N² fresh
  function objects would share one counter. Excluded by gating on
  `direct_native`: those arm `func_vectorcall` at *creation*
  (`arm_direct_native_impl`) and never consult `warmup_calls`.
- `Bound` is freed **only via the weakref callback when its code object
  dies** (`pyc_bound_wr_cleanup` → `pyc_bound_free`). The cache holds a
  strong ref to the code object for the process lifetime → the callback
  never fires → the Bound stays alive and is attached exactly once (no N²
  weakref pile-up, no double-free).
- `g_float_impl` is a one-slot stash consumed by the next `make_function`;
  the cache gate excludes the adopted-code/extra-consts cases that would
  make the code object input-dependent, and the stash consumption is
  unchanged on the miss path.

## Measured results (perf stat -e instructions, N=1000 pin)

| | before | after |
|---|---|---|
| proto (default) | 911.2B | **603.1B** (−308B, the whole make_function chain) |
| vs baseline (815B) | +96B (+11.8%) | **−212B (−26%)** |
| proto (H2) | 915B | **606.8B** (vs H2 base 3553B → ~5.9×) |

- stdout bit-identical to the sysroot CPython oracle (re-verified in a clean
  env after the LD_LIBRARY_PATH episode — see
  `notes/measure-canon-reconciliation.md`).
- `verify fast` 919/919 (100.00%); full `verify verify` 941/941 (100.00%,
  nothing regressed; the 2 stderr-diff cases are the pre-existing
  `case_208`/`case_209` SyntaxWarning, not cache-related).
- Jitter 0.006% across runs. Profile confirms the mechanism:
  `pyc_rt_make_function` 33.8% → 0.03%; `append_varint`/`build_linemap` gone.

## Published-table impact (2027-01-02 re-measure, git d5a7467, hal9k)

`make -C verify perf-table`: 6 workloads × -O0..-O3, 1 warmup + 7 timed
runs/side, median, 3.9 h, all 24 cells OK (`mismatch=false`, n=7 both sides).
Record: `verify/perf-table.json`; published in `docs/performance.md` +
`docs/index.md` (commit `11c27b2`).

| workload | before (12-30) | after (01-02) |
|---|---|---|
| **matmul** | 1.12–1.18× | **1.58× (O0) · 2.32–2.35× (O1–O3)** |
| pidigits | 1.29–1.32× | 1.25–1.33× (flat) |
| spectralnorm | 1.35–1.38× | 1.36–1.38× (flat) |
| nqueens | 1.11–1.18× | 1.11–1.19× (flat) |
| ast_parse | 1.08–1.13× | 1.08–1.11× (flat) |
| decimal_pi | 1.00× | 1.00× (C-bound floor) |

Profile of the published matmul workload under the shipped compiler
(default policy, -O2): fused `pyf4__sumcomp_` **69.81%**, both element-read
helpers hot (`pyc_rt_list_get2_float` 5.91% + `pyc_rt_list_get2i_float`
5.88%), `pyc_rt_make_function` **0.05%** — the fused path is live by default
and the cache holds.

**Attribution caveat**: the measurement range (9618e7b..d5a7467) also carries
the P2g cut-1 revert (`66163eb`), so the table delta is not provably 100%
fusion from the table alone. The pin experiment (proto vs base, single
variable) isolates fusion's per-element win; the profile confirms the
mechanism executes. The -O0 cell (1.58×) sits below -O1..-O3 (~2.3×) —
reported as measured, not explained.

## The "float vector performance" question (2027-01-02)

Does the landed work help float *vector* performance? Three readings, three
answers:

1. **`sum(<genexpr>)` over float lists** — yes, measured (above): matmul
   1.14× → 2.35×; any program with the shape gets the per-element win; the
   gate is syntactic + runtime-checked with the boxed fallback.
2. **Float loops that are not `sum(genexpr)`** — no impact; the gate does not
   fire. spectralnorm.py has zero `sum(` (its inner loop is `s += mat(i,j) *
   a[j]` in plain nested `for`s): flat on the table, as expected. The s_float
   canary is a plain accumulator loop; its ~1.59× comes from the P2-era
   native dispatch, not fusion.
3. **SIMD-style vectorization** — no, by design. FUSION_RUNTIME_FINDING
   (Closed, 2026-12-01): no unboxing a vector or tile of a Python list;
   unboxing only the matmul index was a measured loss. What landed is scalar
   double accumulation + per-element boxing elimination. True array/vector
   performance is the native matrix/array data-type idea
   (`notes/future-matrix-datatype.md`, recorded in `9caa4ed` with its cited
   invariant violations I2/I5/I7/I8) — future investigation, not this commit.

## Open follow-ups

- The b489689 fused-path trace anomaly (attempt-1 trace ran the fused path;
  six runs of the md5-identical binary ran unfused) remains open and is
  separate from today's default-policy profile (different binaries, different
  tracing setup). `notes/p1-h2-remeasure.md` §3.
- The cache is keyed by impl pointer and gated on `direct_native`; a future
  generalization (non-direct_native sites, or codegen-emits-once instead of a
  runtime cache to avoid the `g_code_bound` 1:1 assumption) was scoped but
  not built.