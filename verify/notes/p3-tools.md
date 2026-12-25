# P3 instruments — handoff for P1 (and anyone measuring native engagement)

Permanent copies: `verify/spec_diff.py`, `verify/native_engage.py`,
`verify/perf_canary.py` + `verify/perf/canary/`. Runnable copies for the
P1 agent: `/tmp/opencode/p3/tools/` (same files; refresh from verify/ if
they drift).

All three: `export PYC_SYSROOT=$HOME/opt/py-sysroots/cp314-3.14.7-tier1`
and run under `env -u LD_LIBRARY_PATH -u PYTHONPATH`. Oracle is always
`$PYC_SYSROOT/bin/python3`.

Env note (measured on this host): the tools run their children under
`verify/measure.py:child_env`, which STRIPS `LD_LIBRARY_PATH` (the §7
shadow trap) and pins PYTHONHASHSEED. `PYTHONPATH` is not stripped by
`child_env` (it is not, and this host does not set one — checked
2026-12-25); the invoking shell's `env -u PYTHONPATH` covers it, as the
ticket protocol prescribes. Do not change `child_env` from P3: the
existing gates are measured under it.

## 1. spec_diff.py — specialization-state diff (decides H2/H3)

    ./verify/spec_diff.py prog.py [--argv ...] [--pyc-flag=-O0] [--out DIR]

Runs the program under pyc and the oracle with the same dump trailer,
walks every code object reachable from module globals (functions,
classes, co_consts recursively), and diffs `co_code` + `dis(adaptive=True)`
per matched code object. One-sided objects (e.g. a fused body with no
oracle counterpart) are reported, never failed. Divergences are the
measure; explaining them is P1's job.

Measured facts while building it (3.14.7, this host):

- **The 2-call warmup window already reaches oracle-level specialization
  for short functions.** Control `twocall.py` (`f` called exactly 2x,
  body `return x + 1`): both sides show `BINARY_OP_ADD_INT` — two ceval
  runs suffice. `ad_hoc.py` / `smallbody.py` (20 calls): matched,
  diverged=0. Implication for H2: the warmup window is NOT where
  short-function specialization is lost; direct_native's risk is the
  0-ceval-run case and per-call-type-sequence differences, not the
  common short-call case.
- **Fused i64 sum shows the real divergence class.** `i64sum.py`:
  oracle `<genexpr>` specialized (`FOR_ITER_RANGE`, `RESUME_CHECK`,
  `JUMP_BACKWARD_NO_JIT`); pyc's identical code object never executed
  through ceval (fusion bypasses it) → generic `FOR_ITER` / `RESUME`.
  The fused `<sumcomp>` body does not appear in the diff at all
  (pyc_only=0): measured — it is a native text symbol (`pyf2__sumcomp_`,
  `pyf3__sumcomp_` in `nm`), not a runtime code object, so there is no
  code object for the diff to walk.
- I5a collapsing is diff-time only (heap addresses, embedded tool paths
  → shapes); raw dumps preserved in `pyc.json` / `oracle.json`.

For H3 (`_Py_Specialize_*` pre-specialization): the tool is the
equivalence proof instrument — drive the state, then diff against the
oracle. It compares state, not intent.

## 2. native_engage.py — did the policy engage? (regression guard)

    ./verify/native_engage.py BINARY [--argv ...] [--freq 3997]
        [--json OUT] [--fail-if-no-native]

Static half: `nm` lists `pyf*` / `__pyc_main` symbols (capability).
Dynamic half: `perf record -F 3997` + sample attribution — samples in
native pyc symbols vs `_PyEval_EvalFrameDefault*` vs other.
`--fail-if-no-native`: measured zero native samples → exit 1 (the
silent-ceval-fallback case becomes visible); perf unavailable → UNKNOWN,
exit 2 under a guard, never guessed.

Measured controls (this host): native_probe `-O0` build → `pyf1_hot`
~76-77% of samples, engaged=True; once-called-entry control →
`pyf1_main` present statically, 0 dynamic samples, engaged=False,
guard rc=1.

For P1: after a policy change, run this on each workload. A workload
whose `pyf*` sample share drops to zero has silently fallen back to
ceval — that is the regression the guard exists for.

## 3. perf_canary.py — native-path canaries (the flip gate)

    ./verify/perf_canary.py [--only s_float] [--pyc-flag=-O2] [--runs 7]
        [--no-engage] [--json OUT]

Eight probes (`verify/perf/canary/`, the P2 shape survey verbatim + the
module-level i64 sum). Per probe: correctness (exit+stdout vs the oracle
at runtime — nothing stored, I5), timing (1 warmup + 7 runs, median,
ratio = oracle/pyc), engagement (instrument 2). Before-record at C19:
`verify/perf/canary_before_c19.json` (s_float 1.590x, s_i64 5.688x,
8/8 correct + engaged, load ~4.7).

The P1 flip gate is `--only s_float` (bar: >= 1.0x, i.e. ratio >= 1.0
under this harness's convention). Compare before/after with the same
flags, runs, and a recorded load.

## Coordination needs (reported, not implemented)

- An instrumented build with per-function call counters would make
  engagement deterministic (perf sampling is probabilistic; a function
  that runs briefly can sample zero). Compiler-side hook — P1/A2's
  call. The perf-based detector is sufficient for the current question
  (did the policy engage at all) and for the regression guard.
- `kernel.perf_event_paranoid` is 1 for this work; the coordinator
  restores it at integration. Instrument 2 needs it (or root) for the
  dynamic half.