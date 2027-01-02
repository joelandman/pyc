# pyc — current state and MVP

**2026-12-23.** The table is the committed baselines. Every dated section
below is the log of the day it was written. A number inside a dated
section is that day's measurement.

| Check | Record |
|---|---|
| language + known-gaps + concurrency | `compiler/baseline-language.json`: **941/941** impactful, 939 byte-identical. `STDERR_DIFFERS` only on `case_208.py` and `case_209.py`. Recorded on this host at `-O0`, 32 jobs (2026-12-28 refresh — +`direct_call_traceback.py` and +`direct_call_tracer_arming.py`, the P2h route-C PoC probes: frameless `.direct` raise-edge reconstruction + mid-loop tracer arming). |
| corpus on disk | 919 language + 12 known-gaps + 10 concurrency = **941** files. The baseline matches that set. |
| `Lib/test` (I6) | `compiler/baseline-libtest.json`: **376/389 (96.66%)**, `-O0`, sysroot 3.14.7, `--stdlib`, measured 2026-12-25 (refresh — count unchanged from 2026-11-07). |
| i64 `sum` | `sum(i for i in range(...))` and an i64 constant element, no filter, `direct_native`. Once-called `-O2`, N=20_000_000: 0.63–0.66s versus CPython 1.19s. |
| other `sum` shapes | Boxed `<sumcomp>` forced on: 3.86s versus 1.21s. Unboxing only the matmul index was about 10× slower and was reverted. Tiles and an unboxed list layout are rejected. [FUSION_RUNTIME_FINDING.md](FUSION_RUNTIME_FINDING.md). |
| `@region` | Stripped before lowering. Filter: `compiler/tools/pyc_trace_filter.py`. [TRACING.md](TRACING.md). |

C1 (frames) and C2 (periodic GIL) are closed. Do not restart fusion
unboxing of a non-index element, a tile, or an unboxed list layout.
The numeric-loop handoff is [PERF_HANDOFF.md](PERF_HANDOFF.md).
CHARTER remains binding. §4 product rules were not changed.

**2026-12-23 (profiling).** The perf bands above were re-measured and
profiled: on all three workloads **the generated code never executes**
— the runs are CPython bytecode under a statically-linked libpython,
and the 1.33× band is a link-model artifact (TLS relaxation, PLT
elimination). The i64-sum row above is stale in the other direction:
current HEAD measures 0.071–0.074 s vs CPython 0.373–0.387 s
(~5.1–5.4×) at the same N. Evidence, reconciliation, and the
three-workstream plan (dispatch policy / native loop overhead /
measurement + re-baseline): [NATIVE_PATH_FINDING.md](NATIVE_PATH_FINDING.md),
[PERF_PLAN.md](PERF_PLAN.md). The re-baseline is P3 there; the table
above stays the committed baseline until it lands.

## 2027-01-02 — float-fusion Stage B + code-object cache landed; measure-canon reconciled; optimize-sweep table re-measured and republished (matmul 2.35×)

- **float-fusion Stage B prototype landed** (`d42964a`; `246f988` +
  `314c413`): native float `<sumcomp>` for `sum(<genexpr>)` over float lists
  (gated direct loads, boxed `PyNumber_Add` drain, int-0 seed — CPython's
  `sum` for every input, I2) plus the `ListGet2Float` nested exact-list
  element-read for the fused matmul shape. The +96B pin gap root cause:
  per-sum-call code-object rebuild (`build_linemap`/`append_varint`, 33.8%
  of the proto at N=1000) — closed by per-site memoization gated on
  `direct_native`. Pin: 911B → 603B vs baseline 815B (+11.8% → −26%); H2
  915B → 607B. Bit-identical; `verify fast` 919/919, full `verify verify`
  941/941. Investigation + cache-vs-hoist decision:
  [notes/float-fusion-stage-b-results.md](../notes/float-fusion-stage-b-results.md).
- **measure-canon reconciled** (`d5a7467`): the grok worktree's uncommitted
  oracle-pinning + volatility-canonicalization work was preserved
  (`55f1955`) and merged onto devel; `verify fast` 919/919; `thread_progress`
  now collapses 332 fast-loop cases. `ORACLE_VERSION=3.14.7` pin active,
  sysroot manifest check wired. Record:
  [notes/measure-canon-reconciliation.md](../notes/measure-canon-reconciliation.md).
- **Corrected record (the shadow, not drift)**: an initial probe reported the
  release sysroots as 3.14.5 — that was this shell's `LD_LIBRARY_PATH`
  pointing at a separate 3.14.5 install in `/home/joe/local/lib`, shadowing
  the sysroot's thin-launcher libpython. Both release sysroots and the debug
  sysroot are true 3.14.7 (the hazard NATIVE_PATH_FINDING §7 / P3 protocol
  item 2 already recorded). Harness runs were always shielded (`child_env()`
  strips it); the direct in-shell bit-identity checks were re-verified clean
  (MATCH at the pin). `ORACLE_VERSION` stays 3.14.7; nothing to fix.
- **optimize-sweep table re-measured and republished** (`11c27b2`; git
  `d5a7467`, hal9k, 3.9 h, 24/24 cells OK, `mismatch=false`, n=7/side):
  **matmul 1.12–1.18× → 1.58× (O0) / 2.32–2.35× (O1–O3)** — the fused shape;
  pidigits/spectralnorm/nqueens/ast_parse flat within noise; decimal_pi the
  1.00× C-bound floor. Shipped-compiler profile of the published workload:
  fused `pyf4__sumcomp_` 69.8%, element-read helpers 11.8%,
  `make_function` 0.05% — the fused path is live by default and the cache
  holds. Attribution caveat: the range also carries the P2g cut-1 revert
  (`66163eb`); the pin experiment isolates fusion's per-element win.
- **Open**: the b489689 fused-path trace non-reproducibility anomaly remains
  open ([notes/p1-h2-remeasure.md](../notes/p1-h2-remeasure.md) §3) —
  separate from today's default-policy profile (different binaries,
  different tracing setup).

## 2026-12-30 — P1/H2 engagement seam re-measured at HEAD: gates pass, blanket force-direct is a net loss on the published table

The engagement re-measure (`notes/p1-h2-remeasure.md`, base `9012d1a`,
hal9k, oracle 3.14.7). Question: P1's H2 policy (`PYC_P1_FORCE_DIRECT=1`,
arm the native trampoline at creation for every function) failed its I1
gate in the P1 era (913/914, silent wrong answer) and lost on nbody
(0.58×); both stated blockers have since been fixed (C20 frame-liveness,
P2e value-forwarding). Does it pass now, and what does it buy?

**Gates: yes.** `make -C verify fast` 919/919, `verify` 941/941 ("nothing
regressed" vs the committed baseline), the P1-era I1 cases
(`except_exc_collect`, both weakref liveness probes) pass, canaries 10/10
correct under both policies, all six perf workloads stdout-identical to
the oracle under H2. One new non-impactful stderr divergence decoded:
`float_pow.py` — pyc's native traceback printer emits the legacy caret
style where CPython 3.14 renders fine-grained error locations
(`~~^~` spans); stderr-only, a candidate work item for the printer, not
an H2 blocker. spec_diff under H2 shows only the documented
compile-time-adaptive-state shape.

**Performance: no — blanket force-direct regresses 38–72% on three of
six published workloads and gains on none.** Same-day control run
reproduces yesterday's published −O2 cells within ±0.03 (host clean);
H2 then measures pidigits 1.26×, matmul 0.69×, spectralnorm 0.42×,
nqueens 0.32×, ast_parse 1.07×, decimal_pi 1.00× (vs control
1.30/1.11/1.38/1.15/1.09/1.00). The canaries predicted the direction —
H2 wins accumulator shapes (s_int +87%, s_unused +40%, s_float +10%,
s_unpack +12%) and loses call-dense ones (s_call family −23…−25%, s_obj
−18%) — but not the magnitude: at workload scale, forfeiting ceval's
adaptive specialization while paying the trampoline tax per call costs
recursive/call-dense shapes 3–4×. None of the six published workloads
is an accumulator shape, so even a shape-conditional policy would not
move the table.

**Falsified expectation, recorded.** The P1-era record measured this
same seam at nqueens 12.7× and spectralnorm 1.43× (pre-P2e/P2g/P2h-ii
base); at HEAD it measures 0.32×/0.42×, while the s_float canary payoff
reproduces exactly (1.74× then, 1.739× now). The seam works; the
call-dense payoff inverted somewhere in the P1-base→HEAD window. Open
follow-up: bisect that window (candidates: P2e, P2g, P2h frameless
bodies, C18/C19/C20). Until then the nqueens-headroom hope is not
evidence for this seam.

Method note: the first H2 perf attempt wrote 49 GB of `--trace`
artifacts to tmpfs `/tmp` (pidigits 26 GB, spectralnorm 23 GB), which
contaminated its last timed cells and killed three compiles on disk
quota. Cleaned; re-measured `--no-artifacts` (the regression reproduced
— the contamination had not created it); attribution artifacts went to
`/nfs/pyc-perf-art-20261230/` (disk-backed, both policies): complete
for pidigits/ast_parse/decimal_pi (traces) and all 12 flamegraphs; the
matmul/spectralnorm/nqueens raw traces do not complete under per-step
tracing (300 s timeout), and the attempt-1 matmul trace preserved the
one complete run of the fused `<sumcomp>` path — which then did not
reproduce in six runs of the md5-identical binary (open follow-up,
`notes/p1-h2-remeasure.md` §3). Do not run artifacted full-table perf
on tmpfs again.

## 2026-12-30 — optimize-sweep table re-measured on hal9k and republished: ast_parse flips to a win

Re-measured the published optimize-sweep (`make -C verify perf-table`, the
numbers behind docs/performance.md and the site) and republished it. Docs
on `devel` (`1af557c`); the measured compiler is `9618e7b`. Run: 6 workloads
× `-O0..-O3`, 1 warmup + 7 timed runs per side, median; 4.1 h; host hal9k
(32 cores), oracle sysroot 3.14.7 (banner Oct 28 2026). Record:
`verify/perf-table.json` (gitignored, as designed) — no MISMATCH, no
DID_NOT_COMPILE; workload pins and harness unchanged since 7e4e9c8 (the
set's introduction). Attribution of the movement is unresolved (corrected
2026-12-30 after the engagement research; see the bullet below): the
December record's host was not preserved, and the workloads' hot paths are
ceval/C-internal, so pyc-codegen attribution is structurally weak.
Preflight: `make -C verify fast` 919/919 (100%) immediately before the run.

| workload | class | December table | this run |
|---|---|---|---|
| pidigits | numeric | 1.08–1.14× | **1.29–1.32×** |
| spectralnorm | numeric | 1.06–1.12× | **1.35–1.38×** |
| matmul | numeric | 1.11–1.15× | 1.12–1.18× |
| nqueens | pure-python | 1.10–1.16× | 1.11–1.18× |
| ast_parse | pure-python | 0.93–0.95× | **1.10–1.13×** |
| decimal_pi | c-bound | 1.00× | 1.00× |

- **The one sub-1× cell moved above 1.00× — attribution unresolved
  (corrected 2026-12-30).** ast_parse measured 0.93–0.95× in the December
  table and 1.10–1.13× in this run. The "call-dense; every AST node a
  constructor call" description this entry originally carried is measured
  false for 3.14 (the parse is C-internal: one `C:compile` slice holds
  99.1% of work-time; `ast.parse` fires 2 PY events), and the numeric rows
  are ceval/C-internal too — so the movements are NOT claimed as compiler
  wins here: the sweep is flat across -O, the December record's host was
  not preserved, and the measured L1i layout cliff (±14% wall at flat
  instructions) makes host/link-state the more likely cause. decimal_pi
  stays at the C-bound floor (1.00×), as it should. The published numbers
  stand as a fresh same-session hal9k measurement; the engagement
  re-measure quantifies where the time actually goes.
- **Absolute seconds are host-local, and the December record's host is not
  preserved** (its JSON is gitignored). CPython medians run 29–46 s here on
  the same pinned workloads the December table measured at 64–141 s. Per
  this file's comparability rule the published quantity is the side-by-side
  speedup ratio; the page footer now names host, git sha, and date so the
  next re-record has something to be compared against.
- **Docs follow the run (AGENTS.md).** The Sizing paragraph claimed a
  ~60–180 s band; on hal9k the same pins run 29–46 s. Corrected: the band
  is a property of the host, not the program. Spliced
  `verify/perf-table.md` into docs/performance.md and docs/index.md between
  the PERF_TABLE markers.
- **The §7 shadow stays scrubbed.** The host shell's default
  `LD_LIBRARY_PATH` (`/home/joe/local/lib`, libpython 3.14.5) is exactly
  the source of the 2026-12-25 defect; `child_env` strips it on both sides
  and the record's oracle banner confirms 3.14.7. The flag for manual runs
  stands.
- **Report-only, as ever.** The gate stays closed; `perf/baseline.json`
  (smoke set — a different set) is untouched. Pages deployed `1af557c` and
  the live page was verified to serve the new cells.

## 2026-12-28 — P2h-ii integrated: route B landed (float-arg frameless); the int-arg trade accepted (Option 1)

Integrated on `devel` (`3e0bd62`, merge from `p2h-ii`): **P2h-ii**
(PERF_PLAN §P2h-ii) — the atomic route-B landing. **LANDED (Option 1).**

- **The atomic change (WI2, `62b2982`).** A param used as a direct float
  operand (`/`, or `+ - *` with a const-float other operand) becomes a float
  candidate (scope.cpp `ForcedFloatParams` walker, run in `int_locals` before
  the fixpoint); `direct_params_of` emits `'d'` (retiring the P2b deferral);
  `emit_float_call` gains the load-eligible split (FloatLoad hit → direct
  machinery; miss → FULL boxed, never sitofp); codegen admits `Op::FloatLoad`
  (mirrors IntLoad) + a param-slot pre-check. One real bug fixed: LLVM
  domination (per-instance `owned_`/`held2` leaked into the next machinery's
  landing pad → per-instance `forget`).
- **WI1 (Gate-0 augassign) reverted (route C).** Implemented, measured a
  standalone net regression (+0.66-1.52% instr on the call canaries — float-slot
  overhead with no Gate-1 win), reverted. The augassign shape stays generic as
  today. Fail-closed per DONE WHEN (1).
- **WI3: the float-arg traceback PoC is byte-identical** to the oracle at -O0
  & -O2 (n_events 42, mid-loop tracer arming incl. `('exception',29)`).
  **frame.cpp UNCHANGED** — the existing `'d'` reconstruction is float-correct;
  no new fire_monitor replay need.
- **The trade (instructions PRIMARY, coordinator-reproduced).** One helper =
  one typing. Helper `'d'` (the float-arg win) intrinsically makes int-arg
  callers pay: v_assignfloat **−62%** / s_call **−10.63%** (wins) vs v_assignint
  **+170%** / s_callint **+7.62%** (losses); s_callmix −1.48%; s_float (BAR)
  +0.00%; nbody +0.00%.
- **The precedent this sets.** s_callint's +7.62% violates its "int-arg callers
  must not regress" contract and DONE WHEN-5. **User decision (Option 1): accept
  the trade.** The s_callint contract is consciously relaxed to "must not
  regress beyond the route-B trade" — the first time a committed control's
  contract has been traded against a measured win. Recorded explicitly so the
  precedent is not implicit.
- **Coordinator verification (seven gates green, independent):** changeset within
  locks; WI2 binary == committed source (md5 6f50eab); all six perf numbers
  reproduce within noise; corpus spot-check confirms no eligibility loss (every
  base `.direct` has a new counterpart; every change B1-intended i64→double,
  shape-driven); obs_* 5/5 byte-identical; mon_events stream IDENTICAL
  base-vs-new (total 40); verify fast 919/919.
- **Option 2 ("have both") DEFERRED with a pickup note**
  (`notes/p2h-iii-haveboth.md`): multiple `.direct` variants (recover v_assignint)
  + a framed-body int-arg fast path (recover s_callint; uncertain payoff). Not
  urgent — no published workload is affected.

## 2026-12-28 — P2h-i integrated: route-B premise falsified (5th correction); reconstruction tax measured

Integrated on `devel` (`eec1bd0`, merge from `p2h-i`): **P2h-i**
(PERF_PLAN §P2h-i) — the float-arg live-double `direct_arg` ticket.
**NOT LANDED (refuse, I1a):** the route-B mechanism is empirically
unreachable. Notes-only integration (`notes/p2h-i-findings.md`).

- **The falsification (A3, measured).** A corpus sweep of the
  instrumented `direct_params_of` (entire corpus): **20 body-ok
  functions, every param `int=1, float=0`** — zero float-candidate
  params anywhere. A direct-eligible body is one `return
  direct_expr` with no bindings, so every named param stays an int
  local (scope.cpp C11) and is erased from `float_locals`
  (scope.cpp:1215): "direct-eligible" and "float-candidate param"
  are mutually exclusive. Work items 1b/1c are dead code; the design
  note said the `'d'` spec is unreachable by design
  (p2h-design.md:102-108) — the ticket contradicted its own design.
  **Fifth premise correction in the chain** (P1 ×2, P2e ×2, P2f ×1,
  P2h Gate 0 ×1, P2h-i ×1).
- **The gate is a measured no-op (A7).** Full work-item 1(a)
  (FloatLoad in `direct_loud_ok` + `succs` + `tail` + emit), two
  distinct binaries (md5 verified): **1175/1175** corpus files
  byte-identical at `--emit-llvm -O0` (determinism-checked). The
  future FloatLoad admission is safe by construction.
- **Reconstruction tax measured (A5).** Int-arg PoC path (harness
  argv bug fixed), N-ladder, `perf stat -e instructions` min-of-3
  (PRIMARY): frameless **1091** vs dbail→reenter→framed **8380**
  instr/raiser-call — observation tax **~7289 (~7.7×)** (~424 ns
  secondary). The number any future frameless-raiser landing
  amortizes.
- **Coordinator verification:** worktree notes-only + clean;
  code-level mutual exclusion confirmed by reading (scope.cpp:1215,
  lower.cpp:3485-3495, lower.cpp:4227-4235); sweep raw data, gate
  log, and ladder inspected; `make -C verify fast` re-run on the
  clean tree: **919/919** (917 byte-identical; the +2 vs the 917-era
  runs = the two P2h corpus probes now in the fast set; the 2
  non-identical are the known case_208/209 STDERR_DIFFERS pair).
  Binary == base by construction (no compiler change).
- **Route decision (coordinator):** (A) — P2h-ii (scope.cpp float
  typing: the augassign rule + float-candidate params) is the
  enabler; route B lands after it. Route (B) (caller-side inline)
  stays rejected (design §5). Route (C) (re-scope; accept framed
  0.44×) is the pause alternative. **Launch is the user's call** —
  nqueens is closed and the remaining shapes are canaries, so the
  case for pausing is real. P2h-ii ticket drafted (PERF_PLAN §P2h-ii,
  DRAFT).

## 2026-12-28 — P2g integrated: call-boundary cut landed; the s_call regression is a proven L1i layout artifact

Integrated on `devel` (`477fc70`, merge from `p2g`): **P2g**
(PERF_PLAN §P2g) — the call-boundary decomposition and the first
runtime cut past the compiler-side gate.

- **Decomposition** (`notes/p2g-quantification.md`): every component
  of the 3751.2/iter boundary attributed and verdicted. The three
  pending symbols resolved — `_PyFrame_ClearExceptCode` is per-call
  frame teardown via `pyc_rt_interp_leave` (the earlier "ceval-only"
  read was a grep artifact), `GC_UnTrack` is `tuple_dealloc` of
  slot_take's 2-tuple, `GetGlobals` is the global-load chain.
  **Landed ~181/iter; report-side ~680/iter** (slot_take, boxed-`s`,
  arg-box, loc ABI, global-load — the compiler-side needs P2f
  named); **~1500/iter irreducible** without semantic change.
- **The cut** (`support.cpp` +82): warmup-dispatch early exit +
  trampoline fast path for the all-positional-bound shape.
  Observation-sound (general path byte-identical; same frame
  sequence, events, cleanups). s_callint ladder 3751.4 → 3570.2
  instr/iter (**−4.8%**); canary cycles **−8.4%**, icache misses
  down (478K→371K).
- **The L1i cliff (the finding that matters beyond this ticket).**
  The s_call canary regresses +15.9% cycles on the cut — but
  instructions −4.0%. Coordinator verification: the agent's pad
  binaries re-run show base 636M cycles / 392K misses, +16B pad
  benign (654M / 415K), **+112B pad fatal (727M / 5.80M misses,
  instructions flat)** — a pure layout shift on pristine source
  reproduces the exact regression signature. L1i is 32K/8-way/64-set
  (sysfs-verified) and the driver links `-flto=thin`, so lld
  re-places ALL functions on any support.o change; three cut
  formulations were tried, each sound, each tripping a different
  binary. **The "no canary regresses" gate is unsatisfiable by ANY
  support.cpp cut on this host.** The real cut re-verified
  independently (bin_cut, not a stale intermediate): s_callint_n6
  577.8M vs base 643.2M cycles (−10.2%), misses 353K vs 390K. On
  the layout-invariant metric the cut wins on ALL THREE call shapes
  (instructions −4.0 to −4.2%).
- **Decision: accept the cut, artifact documented.** Holding would
  park a real, sound win behind an open-ended layout study needed
  anyway. Gates: obs suite **6/6 identical**, mon_events 40v38
  unchanged (coordinator re-run with the cut runtime), s_float BAR
  1.70×, nbody −0.12%, nqueens +0.11% (flat — nqueens' calls are a
  small fraction of its placement work), verify fast 917/917.
- **Follow-ups:** (1) **measurement-protocol fix** (P3 domain):
  instruction count is the layout-invariant PRIMARY regression
  metric for compiler/runtime changes on this host; cycles/wall are
  secondary with the cliff caveat. (2) **layout-stability study**
  (`-ffunction-sections`/placement policy) before the next runtime
  ticket — P2h-i's frame.cpp edits shift the frame block directly
  and will hit the same cliff. (3) The report-side ~680/iter feeds
  P2h-i/P2h-ii scoping.

## 2026-12-28 — P2h integrated: lazy-frame PoC landed via the machinery-pre-existed branch; Gate 0 blocks the augassign canary

Integrated on `devel` (`4a087b3`, ff from `p2h`): **P2h** (PERF_PLAN
§P2h) — lazy frame reconstruction, the sound+fast inlining route.
Design + quantification + the route-C PoC record. **Zero compiler
changes on the branch** (notes only); the PoC landed via the
"machinery pre-existed" branch.

- **Route C (coordinator decision** among the three routes the agent
  offered — A: scope.cpp augassign rule; B: assign-form re-scope +
  live-double; C: PoC-only on the assign-form int-arg raiser**):**
  traceback reconstruction on the frameless `.direct` path via the
  existing `dbail` path. Both probes — raise-point frame
  (`co_name`/line/`f_locals` at the raise, the three things a wrong
  reconstruction gets silently wrong) and MID-LOOP tracer arming
  (quiet-check refusal + event stream + armed raise + post-disarm
  resume) — are **byte-identical to the oracle**, re-verified by the
  coordinator from a clean rebuild of the committed source. 42
  events observed; the armed call fires the raiser-frame events
  exactly as the oracle.
- **The reconstruction machinery pre-existed**: C12/C15's quiet-call
  path (`dbail` → `pyc_rt_float_reenter`) already reconstructs the
  frame on the raise edge, including the mid-loop-arming refusal. No
  new machinery was needed for this shape. The frameless steady
  state for the assign-form int-arg shape was already measured:
  **1.499×, IDENTICAL** (`v_assignint`).
- **Reconstruction cost: INCOMPLETE** — the measurement harness hit
  an argv bug; re-measurement folds into P2h-i.
- **Gate 0 (the agent's finding — the fourth correction in the
  premise chain):** the augassign canary (`s += helper(i)`) is
  blocked UPSTREAM of every gate the design named — scope.cpp's
  float-local set drops an augassign target whose RHS is a bare Call
  (`is_float`/`float_locals`, 1032-1058/1132/1194). The gated
  `can_aug_float` widening prototype never fired (`floatlocal=0`)
  and was reverted (dead code; ~30 lines re-land trivially once
  A/B is chosen).
- `make -C verify fast` 917/917 (zero compiler diff vs `82cffc0` —
  re-confirms the base). Gates hold by construction + re-run.
- **Session history:** the agent hit the output token limit three
  times; its milestone commits preserved the state, and the
  integration record (`notes/p2h-route-c.md`) was assembled by the
  coordinator from the committed notes + scratch artifacts + the
  independent re-verification above.
- **Follow-ups:** **P2h-i** — float-arg live-double `direct_arg`
  (lower.cpp:4227, in-lock) + the float-arg traceback PoC + the
  reconstruction-cost measurement (support.cpp fire_monitor replay
  only IF the float-arg path needs it — report, P2g's lock).
  **P2h-ii** — the scope.cpp augassign rule + Gate-1 re-land: its
  own ticket, because program-wide float typing gets its own corpus
  sweep + fail-closed verification + Lib/test gates (P2f measured
  that typing changes carry risk).
- **Probes promoted** to the corpus: `direct_call_traceback.py` +
  `direct_call_tracer_arming.py` (939 → 941 refresh, baseline
  updated in the companion commit).
- **nqueens unchanged:** recursion cannot be inlined (P2f); P2h's
  route serves non-recursive small callees. nqueens still waits on
  P2g's boundary cuts (running).

## 2026-12-27 — P2f integrated: s_call residual falsified as param typing; the call boundary IS the observation contract

Integrated on `devel` (`40e848f`, ff from `p2f-params`): **P2f**
(PERF_PLAN §P2f) — the s_call residual, the last compiler-side gate
on the parked nqueens 12.7× opportunity. **No compiler change
adopted** — the contract's "written falsification per hypothesis"
branch (the P1/P2e pattern). Notes-only: 5 `notes/p2f-*.md`, 704
insertions, 0 compiler lines.

- **The ticket's premise is contradicted (third correction in the
  chain).** "Callee param boxing — DOMINANT" is false. The s_call
  family differs only in the arg type to `helper`, so
  `s_call − s_callint` isolates the float-arg param penalty
  directly: **~183/iter, ~6% of the 3123.7/iter call overhead**
  (disclosed range 68–183 across increment pairs; ≤6% either way).
  The other **~94% (~2940/iter) is the call boundary + frame
  publish, paid even with int args**. The profile evidence the ticket
  relied on (`pyc_rt_slot_take`) is param-SEED overhead paid by every
  call — higher in s_callint (1.92%) than s_call (1.42%); the
  float-specific slice is `PyNumber_Multiply` (1.02%, absent in
  s_callint) + failing unboxes.
- **H1 (param typing) — falsified as the fix.** Variants (a)
  drop-from-int-candidacy and (b) FloatUnbox-in-.f64 are straight
  swaps that regress the fail-closed control (`s_callint`) ~5% —
  rejected by the ticket's own DONE WHEN 8 (the differential already
  measures both endpoints; no prototype needed). Variant (c), dual
  representation, is the only sound version — bounded by the same
  ~6%, cannot reach parity (1143/iter needs a 3.4× cut), and risks
  the slot state machine (I1 surface on every float-returning
  function): **not adopted** — charter priority, measured gain vs
  measured risk.
- **H3 (inlining) — the only parity lever, and it collides with I2.**
  Recovery is already measured: `s_float` IS s_call with the helper
  inlined — 811.6 vs 3935.2 instr/iter, ratio ~1.41× (pyc wins),
  recovering the entire 3123.7. But CPython does not inline ordinary
  calls (oracle-verified 2026-12-27: calls create observable frames /
  tracebacks; PEP 709 inlines only comprehensions, which pyc
  matches), and the call overhead IS the observation contract —
  inlining deletes the frame that traceback / getframe / locals() /
  settrace / monitoring read. Sound routes: (a) prove-absent-
  observation — not viable (observation state is runtime-mutable;
  obs_tracer arms a tracer mid-loop by design); (b) **lazy frame
  reconstruction** (the JIT-deopt pattern, sound + fast, large —
  center of gravity in frame.cpp/support.cpp); (c) **cut
  call-boundary cost without inlining** (keeps parity, helps every
  call shape — but mostly support.cpp, and recursion cannot be
  inlined anyway, so nqueens's `rec` needs this route regardless);
  (d) opt-in divergence — not permissible under I2.
- **nqueens decision state:** do NOT flip dispatch on an H1-sized
  (6%) gain. The 12.7× requires native call-heavy shapes to WIN; the
  remaining levers are (b)/(c), both A2-runtime-layer (new locks:
  `support.cpp`/`frame.cpp`), neither scoped as a ticket yet.
- **Coordinator verification:** the raw sweep arithmetic was
  recomputed independently from `/tmp/opencode/p2f/instr_sweep.txt`
  (every increment reproduces; the s_callint n5→n6 outlier is real
  in the data — a per-binary effect, not noise); cross-session
  reproducibility s_call 3935.2 vs P2e's 3934.9 (0.1%); gates
  inherited from the `a9dd45b` build verified this session (corpus
  939/939, obs_* 5/5, nbody A/B) — the branch ships no compiler
  change. The agent's own gate runs are artifacted
  (`/tmp/opencode/p2f/`: verify_fast.log 917/917, obs suite, nbody
  1.304s, canary_base.json).
- **Open items:** `p2f_sound.py` (param-typing soundness probe,
  byte-identical; source in `notes/p2f-sound-probe.md`) — promote to
  the corpus only if param typing is revisited. The s_callint
  n5/n6 outlier re-measurement was left pending by the agent; the
  verdict is invariant across the disclosed range, so it does not
  gate anything.

## 2026-12-27 — P2e integrated: tuple value-forwarding lands; s_unpack 0.53× → 1.64×; H1/H3 falsified

Integrated on `devel` (`3c06c09`, ff from `p2e-shapes`): **P2e**
(PERF_PLAN §P2e) — the call-heavy shapes that gate the parked nqueens
12.7× opportunity. One hypothesis won; two were falsified by
measurement; the ticket's premises were corrected in both falsified
cases.

- **H2 (s_unpack) — landed.** `a, b = i, i + 1` (tuple-literal RHS of
  matching arity, bare-name int-local targets, pure int elements, no
  element reads a target) now forwards each store straight to its slot
  — the same IR as `a = e1; b = e2`, no tuple built and unpacked
  (`lower.cpp` +61, `scope.cpp` +26). The swap shape (`a, b = b, a`)
  stays on the tuple path (simultaneity is the semantics); stars,
  nested targets, and non-int elements keep build+unpack. The i64 slot
  state byte stays the runtime guard — fail-closed, I1. Call-count
  scaling: **4724.5 → 1451.2 instr/iter** (oracle 1585.2 —
  instruction ratio 1.09×, pyc now wins on the shape); canary
  **0.532× → 1.640×**.
- **H1 (s_call) — falsified as stated.** "Call-boundary dispatch
  dominates" is wrong: routing `s += helper(x)` through the float call
  path was instruction-neutral (3935 → 3919/iter, below ~1% variance)
  and wall-neutral — dispatch is reshaped, not reduced. The real
  per-iteration cost is **callee param boxing** + caller publish +
  frame setup. The gate change was reverted (measured-neutral). A fix
  needs callee param typing or function inlining — broad, outside the
  ticket's layer.
- **H3 (s_obj) — falsified as stated.** "Boxed-read tax" is wrong:
  boxing the loop var is parity-class (pyc 198.7/iter vs oracle
  175.2 — 2% of the gap). The gap is **per-iter method resolution**
  (pyc 1318.4 vs oracle 118.9 instr/iter, 11.1×):
  `_PyObject_GetMethod` + type lookup + bound-method alloc every
  iteration vs CPython's adaptive specialization. A fix needs
  bound-method caching in `support.cpp` (A2 report).

Coordinator verification, independent of the agent report: canary
re-measure (1 warmup + 7 runs, median, scrubbed, `--no-engage`, the
same protocol as the HEAD re-measure): s_unpack **1.628×** (before:
0.529×), s_float BAR **1.652×**, s_i64 **6.514×**, s_call/s_obj
unchanged (0.450×/0.779× — codegen-unchanged under H2; batch
variance). nbody 500k interleaved A/B (base vs H2 binaries, same
session, load ~5.4): medians 1.33s vs **1.31s** — no regression
(DONE WHEN 7). obs_* suite **5/5 byte-identical** (stdout+stderr).
`make -C verify fast`: **916/916, 100%**.

- **Report to the tracing-contract owner:** `mon_events` shows a
  2-event `C_RETURN` diff vs the oracle — pyc fires a spurious
  `C_RETURN` right after each compiled function's `PY_RETURN` (the
  return path crosses a C-level trampoline). Measured identical
  between base `40ca852` and H2: pre-existing, not introduced here.
- **Follow-ups (not blockers):** (1) s_call residual — callee param
  typing or inlining; this still gates the nqueens revisit (`rec` is
  the nested-call shape). (2) s_obj residual — bound-method caching
  (A2). (3) The `h2_sound.py` soundness probe (10/10 shapes) lives in
  agent scratch (`/tmp/opencode/p2e/variants/`) — corpus-promotion
  candidate. (4) The full-set perf baseline was not re-recorded
  post-P2e (last record 2026-12-26; the nbody A/B is within variance).

## 2026-12-26 — Perf full-set re-baseline on hal9k: committed baseline replaced

`make -C verify perf-full` re-measured the FULL set (12 workloads) on
the working host at `431dc9c` (post-C20): hal9k (32 cpus, load ~4.5),
oracle 3.14.7 (Oct 28 build, `cp314-3.14.7-tier1`), `-O2`, 1 warmup +
7 runs/side, median, pinned `child_env`, 439.5 s. Set pin
`e435d797022529f4` is identical to the old baseline's (workload files
unchanged since Nov) and the oracle version matches, so the records are
comparable at the record level. **The fresh record is adopted as
`verify/perf/baseline.json`**, superseding the 2026-12-25 coordinator
decision to leave it untouched (user instruction 2026-12-26; the P3
note's condition — "a re-record should name its host" — is met: the
record names hal9k).

Why replace: the marvin baseline's absolute times are ~2.5–4x this
host's on BOTH sides (nbody oracle 6.11 s vs 1.74 s, spectralnorm 5.94
vs 1.47) — the confound recorded in the C20 Phase-4 notes. Against it
every local run alerts on all 12 workloads' absolute deltas (today:
12/12 ALERT, warning-only). The hal9k record gives same-host speedup
references for future drift alerts.

New bands (oracle/pyc medians, speedup):

| workload | class | cpython | pyc | speedup |
|---|---|---|---|---|
| nbody | numeric | 1.745 | 1.304 | 1.34x |
| spectralnorm | numeric | 1.467 | 1.095 | 1.34x |
| ast_parse | pure-python | 0.966 | 0.864 | 1.12x |
| xml_build | pure-python | 0.357 | 0.321 | 1.11x |
| decimal_pi | c-bound | 0.319 | 0.324 | 0.98x |
| nqueens | pure-python | 0.806 | 0.700 | 1.15x |
| pidigits | numeric | 0.368 | 0.280 | 1.31x |
| matmul | numeric | 0.991 | 0.877 | 1.13x |
| mail_parse | pure-python | 0.426 | 0.378 | 1.13x |
| mandelbrot | numeric | 1.539 | 1.278 | 1.20x |
| json_validate | real-app | 0.809 | 0.703 | 1.15x |
| host_encode | real-app | 0.362 | 0.332 | 1.09x |

All ≥ 1.0x except decimal_pi (c-bound; ~1.0 expected — the marvin
baseline also had it at 1.00x). Consistent with the C20 Phase-4 smoke
numbers on this host (nbody 1.33x, spectralnorm 1.32x, nqueens 1.15x)
and with the P3 re-baseline's "levels shifted, ratios did not".

Speedup deltas vs the marvin baseline range −8.9% (ast_parse) to +6.2%
(nbody), mixed by class (numeric up, pure-python/real-app down 3–9%).
These conflate host difference with the Nov→Dec compiler changes and
are NOT attributable to either without a side-by-side at the old commit
on this host; the P3 re-baseline already did that work for the smoke
set. The marvin record stays in git history.

Follow-up closed (same day): `verify/perf/variance.json` re-recorded on
hal9k/smoke (5 runs, git `0e64105`, threshold = max(0.02, 3×robust-CV),
the same parameters as the marvin record). The variance-gated
comparison (`perf_compare --variance`) is now same-host for this
machine: nbody 8.1%, nqueens 4.4%, xml_build 3.9%, decimal_pi 3.1%,
spectralnorm 3.0%, ast_parse 2.0% (floor) — looser than marvin's 2–3%
band because this host is busier (nbody robust-CV 2.7% vs marvin's
0.12%). The robust CV did its job: nqueens had one blip run (0.937 vs
mean 1.115; plain CV 8.9%, robust CV 1.5% — the blip does not set the
gate). Means match the full-set record above. Also fixed
`perf_variance.py --runs` mode, broken since creation (`5c42206`):
`_run_set` re-invoked perf_variance.py itself instead of the sibling
perf_run.py; the marvin model was necessarily pooled via `--records`.
CI only consumes the model (`--variance`), so it was never affected.

## 2026-12-26 — C20 follow-ups closed: float-machine leak measured live and probed; four-ABI audit closes the sweep-coverage question

Both C20 Phase-4 follow-ups (`CORRECTNESS.md` §C20 Phase 4) are closed
the same day:

- **Float-machine probe — the float asfb leak was LIVE, and it is now
  probed.** The earlier "empirical obstacle" (float candidacy conflicts
  with a non-exact runtime value; a param cannot seed float candidacy)
  is bypassed by a dead-code binding: `if False: o = o + 0.0` makes the
  param a float candidate (classification: `floatlocals f: o p`)
  without re-binding it at runtime, so `p = o` stores the caller's
  non-exact `MyFloat` into `p`'s fslot and the asfb mirror edge
  (`pyc_rt_unbox_float` requires `PyFloat_CheckExact`) executes.
  Measured with a pre-fix binary (HEAD~1 `codegen.cpp`/`lower.cpp`
  rebuilt): weakref target **ALIVE** at n=5 under shipped AND H2 — the
  float machine had the identical bug, live, not theoretical. With the
  Design-2 compiler: **collected** (shipped/H2 × -O0/-O2),
  byte-identical with the oracle. Added as corpus probe
  `verify/corpus/language/weakref_float_exit.py` (fails pre-fix,
  passes post-fix). Baseline refreshed 937→938; `make -C verify`
  **938/938**, `fast` **916/916** — nothing regressed.
- **Four-ABI audit — no sweep extension needed.** The direct-frame and
  i64 `ret` sites cannot host state-2 mirrors by construction (direct
  initialises every param slot to state 1 and its eligible-op gate
  admits no store op; i64 operates purely on SSA values and references
  no islot/fslot), and there is no "wrapper" emitter. Main + f64 entry
  are the only ABIs that emit mirror edges, and both route through the
  swept `emit_instr`. Full audit in `CORRECTNESS.md` §C20 Phase 4
  follow-ups.

## 2026-12-26 — C20 Phase 4: Design 2 (uniform ownership) implemented and verified; the leak is fixed

The user picked **Design 2** from the three Phase-3 candidates and
authorised lower.cpp. Every slot mirror is now uniformly **owned** and
released exactly once by a function-exit sweep:

- `compiler/src/lower.cpp`: the param seed's `emit_decref` removed
  from both paths (int seed old :2849, float seed old :2904). The seed
  mirror is no longer a borrowed cache; the sweep releases it.
- `compiler/src/codegen.cpp`: `emit_mirror_sweep()` — straight-line
  `load .b; store .b = null; store .s = 0; pyc_rt_decref(.b)` per
  islot/fslot at all 6 ret-emitting sites (same set as the Phase-3
  attempt). `.b` is non-null only in state 2 and `pyc_rt_decref` is
  `Py_XDECREF`, so the sweep is null-safe and idempotent.

Ledger: seed mirror +1/−1 → 0 (Phase 3's over-release is gone — the
seed no longer cancels its own ref, so the sweep's decref is the first
release); body mirror +1/−1 → 0 (the leak); re-stored params: no seed,
body +1/−1 → 0; overwrite edge: store releases old, sweep releases new.

Measured (Design-2 compiler, 2026-12-26):

- `r2_multi`: `collected` at every n — shipped -O0 n=1..5, -O2 n=1,3,5;
  H2 -O0 n=1..5, -O2 n=1,3,5; all exit 0 (pre-fix: ALIVE shipped 3+,
  H2 1+).
- `except_exc_collect.py`: `as True / bare True` under oracle, shipped
  AND H2 (pre-fix H2: `as False / bare False`) — the I1 divergence is
  closed under both policies.
- New corpus probe `verify/corpus/language/weakref_frame_exit.py`
  (n=5 hard-coded; the runner passes no argv): byte-identical with the
  oracle under shipped/H2 × -O0/-O2; pre-fix binary prints `ALIVE` —
  it catches the bug. Baseline refreshed 936→937.
- `make -C verify`: **937/937 (100.00%)**; `make -C verify fast`:
  **915/915 (100.00%)** — nothing regressed.
- Perf smoke (-O2): nbody 1.33x, spectralnorm 1.32x, nqueens 1.15x —
  all ≥ CPython. Drift ALERTs vs the committed baseline are confounded
  by a stale baseline (its CPython-side absolute times differ ~2.8x —
  oracle timing is compiler-independent); d_sp deltas mixed ±10%, nbody
  (densest mirror program, 385 edges) improved 1.26→1.33.
- I6 (`make -C verify metric`, full Lib/test): **375/389 (96.40%)** vs
  baseline 376/389; comparator "nothing regressed". The -1 is
  `test_logging.py` `oracle_varied: True` (CPython disagreed with itself
  — wall-clock line varies between idle runs, 23.223 s vs 22.598 s; pyc
  is absent from oracle runs). `test_runpy.py` TIMEOUT pre-existing. No
  compiler regression; libtest baseline left at 376/389 (dip is
  flakiness, not absorbed).

Follow-ups (recorded in `CORRECTNESS.md` §C20 Phase 4, not blocking):
a float-machine probe (the fslot asfb edge has the identical bug, is
sweep-covered, but is untraced/unprobed), and confirming the
direct-frame/i64/wrapper `ret` sites (codegen.cpp ~3341–3450, not
sweep-covered) cannot host state-2 mirrors.

## 2026-12-26 — C20 Phase 3: blanket exit sweep implemented, refuted by measurement, reverted; blast-radius strategy recorded

C20 (`CORRECTNESS.md`) — orphaned int/float mirror reference at native
function exit. The approved fix (blanket exit sweep: `decref(.b); .b =
null; .s = 0` for every `.s == 2` mirror before every `ret`) was
implemented in `compiler/src/codegen.cpp` (7 ret sites), compiled, and
the probe's leak was fixed — but the binary then **SIGSEGV'd
deterministically** on any run with 2+ native calls (shipped and H2,
-O0/-O2 alike). Watchpoint trace (33 hits,
`/tmp/opencode/c20-phase2/watch_rc2.log`): post-fix the object's
refcount hits **0 at `__pyc_main`'s decref during call 1** — freed
while main still holds it; call 2 is use-after-free. The sweep is the
only difference: it releases **2** mirror refs per call where the true
orphan is **1**.

- **Ledger resolved (Phase 3):** the param-seed mirror `.o.b` is a
  **borrowed cache (net 0)** — the seed's asb incref is cancelled by
  the seed's `emit_decref` (lower.cpp:2849), and the seed only runs
  for params the body never re-stores (lower.cpp:2830 `param_writes`
  check). The measured **+1** leak is entirely the **body-stored local
  mirror `.x.b`** (the `x = o` asb store). The earlier static +2
  prediction and the "emit_decref drops the snapshot ref" reading are
  both refuted — `PyTuple_GetItem` returns *borrowed*. The IR dump
  confirms: the body's asb (`.islot1.b`) is the only unpaired mirror
  incref, and the seed's net is 0 whether one or both of its asb arms
  execute (the second overwrites the first, releasing it).
- **Reverted** (`git checkout compiler/src/codegen.cpp`; tree clean).
  Baseline re-verified post-revert: sweep-free IR (0 markers),
  `r2_multi` shipped collected@1,2 / ALIVE@3,4,5, H2 ALIVE@1..5, all
  exit 0; `make -C verify fast` **914/914 (100.00%)**.
- **Blast-radius measurement strategy** (the plan C20 §Constraints
  points at here). The leak needs an int/float-candidate local
  (islot/fslot machinery) receiving a boxed value; the fix touches
  every ret path of functions that have such locals. Two-stage,
  re-runnable on any codebase — the corpus number is a lower bound;
  blast radius depends on the codebase examined:
  1. **Static screen:** compile each program `pyc --emit-llvm` and
     count state-2 mirror stores (`store i8 2, ptr %[if]slot`).
     Over-approximate (includes the balanced seed mirrors); programs
     with zero edges are unaffected by leak *and* fix. Scanner:
     `/tmp/opencode/c20/blast_scan.sh` (results in
     `/tmp/opencode/c20/blast_scan_results.tsv`).
     **Run 2026-12-26 (reverted compiler, pre-fix baseline): 371/1160
     corpus programs (32.0%) carry ≥1 edge; 789 unaffected; 0 compile
     failures.** Per tier: language 248/914, concurrency 9/10, stress
     47/85, programs 49/93, realapp 13/19, boundary 3/27, known-gaps
     2/12. Densest: `nbody_unroll.py` (385), `nbody_soa.py` (153),
     `int_stress.py` (147). Edges are an upper bound on exposure — an
     edge only leaks if the body-stored mirror executes with a boxed
     value at runtime *and* the function goes native; the dynamic probe
     below is the precise instrument.
  2. **Dynamic probe:** for programs with edges, measure per-call
     refcount delta vs the oracle — gdb refcnt-watchpoint harness
     (`/tmp/opencode/c20-phase2/watch_rc2.py`) or weakref-liveness
     (`r2_multi`-style). Pre-fix: +1 per native call (body-stored
     mirrors). Post-fix: must be 0 (collected) with no crashes.
- **Fix direction (revised):** blanket sweep refuted. The correct fix
  must release body-stored mirrors but not seed-balanced ones; codegen
  cannot tell them apart by op type (both lower to the same unbox-miss
  → asb pattern), so lowering/codegen coordination is required — three
  candidate designs in `CORRECTNESS.md` §C20 "Fix direction". lower.cpp
  is a lock file: designs touching it need user authorisation (the
  2026-12-26 authorisation covered codegen.cpp only).

## 2026-12-25 — I6 baseline refreshed: 376/389 confirmed stable across C18/C19/P1/P2/P3; test_frame cleans up

Item 2 of the post-P1 follow-ups. Ran a fresh `make -C verify metric`
on the current base (post-re-baseline — i.e. after C18/C19/P1/P2/P3
all landed) and refreshed `compiler/baseline-libtest.json` to that run
via `measure_compare.py --update`. (That is the libtest baseline's
refresh mechanism — note `make -C verify accept` updates the
*language*-corpus baseline, not this one; an earlier framing conflated
the two.)

- **Result: 376/389 (96.66%), comparator "OK — nothing regressed."**
  The count is identical to the committed baseline. The "~375/389
  staleness" that motivated the refresh was **load jitter**: P3's
  three runs (load 5.1–7.7) hit a `test_argparse` compile-timeout
  phantom (which passes on single-case re-run); this run
  `test_argparse` passes cleanly (`flags=[]`).
- **Case-level delta:** `test_frame.py` `STDERR_DIFFERS` → **clean**
  (a genuine cleanup; the `clean` count goes 375→376);
  `test_fork1.py` dropped its stderr diff (still `ORACLE_UNSTABLE`);
  `test_signal.py` gained `ORACLE_UNSTABLE` (still `STDOUT_DIFFERS`,
  itimer timing). The latter two are jitter-class, failing before and
  after — not regressions.
- **`test_xpickle` passes** (`flags=[]`) — C19 holds at the harness
  level, consistent with P3's 3-run repeatability check.
- **I6 stability is now confirmed across the whole recent arc:**
  376/389 before and after C18/C19/P1/P2/P3/re-baseline. P1 shipped
  default-off, so I6 is untouched by construction — this run measures
  that.
- Baseline updated in place (`passing` 376 unchanged; `clean`
  375→376; `ORACLE_UNSTABLE` 9→10, `STDERR_DIFFERS` 5→3 from the
  three cases above). Schema 4, jobs 32, sysroot 3.14.7 — unchanged,
  so future comparisons stay schema-compatible.

## 2026-12-25 — P3 re-baseline integrated; full workload re-measure; §8.1 anomaly closed as a measurement defect

Integrated on `devel` (`77a4805`, from `p3-measure`): P3 deliverable 3
(the gated full workload re-baseline) executed at base `67d0a76` — the
post-P1 state, with the dispatch policy **not** flipped. Full detail:
`verify/notes/p3-rebaseline-result.md`. Host hal9k, load 4.6–5.5,
`-O2`, 1 warmup + 7 runs/side, median; three timing methods cross-checked.

- **Headline ratios survive the re-measure:** nbody **1.33×**,
  spectralnorm **1.33×**, nqueens **1.17×** (ratio = oracle/pyc).
  Canonical `perf_run --set smoke` agrees within 0.03–0.04 s (nbody
  1.32×, spectralnorm 1.33×, nqueens 1.15×); no stdout MISMATCH on any
  workload. **Levels shifted, ratios did not.**
- **Anomaly §8.1 (wall-vs-task-clock) RECONCILED → closed.** The
  recorded oracle-side split was a **CPython version mismatch**: the
  manual oracle runs measured 3.14.5 through the §7 `LD_LIBRARY_PATH`
  shadow, the harness runs measured 3.14.7. Reproducing the manual runs
  under the shadow gives 33,486,194,636 instrs vs the recorded "33.5 G"
  (0.03 %). The "~0.2 s harness overhead on the oracle only" never
  existed. `NATIVE_PATH_FINDING.md` §8 item 1 marked resolved; on a
  clean 3.14.7 base all three clocks agree per-run.
- **Anomaly §5 (i64 oracle delta) and §6 (C14–C17 movements): UNKNOWN
  per protocol.** Oracle re-measured 0.374–0.403 s (matches the Dec-23
  record, not the Nov-30 1.19 s — cause not in the record); the C14–C17
  movements are at/below measured between-batch variance.
- **Canary suite: 8/8 correct, 8/8 engaged**, all ratios within
  run-variance of the C19 before-record (max move s_call +11%) — **no
  P1-seam effect**, as expected (seams env-gated, default-off).
- **Publication decision (coordinator): the stale bands are NOT
  replaced.** `verify/perf/baseline.json` (2026-11-28) was recorded on
  host **marvin** (nbody oracle 6.11 s vs 1.83 s here) — a different
  machine; its levels are not comparable to this hal9k re-measure, and
  its ratios already survive. A re-record should name its host; this
  note is the hal9k supplementary record. The STATUS top table and
  `baseline.json` are left untouched.
- **Environment:** `kernel.perf_event_paranoid` restored to **4** at
  integration (was 1 for the measurement batches). **Flag for the
  user:** the host shell still carries
  `LD_LIBRARY_PATH=/home/joe/local/lib:...` by default — the measured
  source of the §8.1 defect; any future manual oracle run that forgets
  to scrub it will silently measure 3.14.5 again. A profile fix or
  wrapper is a user decision, not a compiler change.

## 2026-12-25 — P1 integrated: dispatch policy investigated — NO policy passes; keep current (default-off)

Integrated on `devel` (`65d5341`): P1 (native dispatch policy,
PERF_PLAN §P1) tested all three hypotheses with controls and concluded
**no policy passes — the current (default-off) policy is kept.** Full
detail: `notes/p1-findings.md` + the PERF_PLAN.md §P1 result paragraph.

- **Root cause confirmed:** the lazy warmup gate (kWarmupCalls=2,
  counts only native-dispatched calls) means a once-called entry never
  goes native; nqueens runs 0% native and its `rec` is UNBOUND (created
  by ceval's MAKE_FUNCTION, so no wrapper ever counts it).
- **H1** (count ceval-arrived calls, `PYC_P1_COUNT_CEVAL`): engages
  nothing hot — nqueens structurally unreachable, spectralnorm ~3%
  slower — and costs caller-CALL specialization (a measured 2.7×
  generic-CALL tax on s_cevalcall + a `dis(adaptive=True)` divergence).
  Not adopted.
- **H2** (uniform `direct_native`, `PYC_P1_FORCE_DIRECT`): the nqueens
  12.7× / spectralnorm 1.08× wins are real, but nbody regresses 4.0×
  (tuple-unpack shape) AND the corpus shows an **I1 silent wrong
  answer** (`except_exc_collect` weakref liveness — reproduced +
  localized by the coordinator: oracle/current `as True`, H2 `as
  False`) AND full adaptive-state divergence. Not shippable.
- **H3** (`_Py_Specialize_*` pre-specialization): closed by
  measurement — adaptive state is run-type-sequence dependent and
  mutable; the entry points need runtime context only execution
  provides. Linkage is not the blocker.
- **Flip gate refined:** the s_float bar (≥1.0×, currently 1.67×) holds
  under every policy, but H2 violates the gate's intent on nbody. A
  uniform flip is not beneficial; the win is shape-specific.
- **Escalated to the Architect (coordination needs):** (1) the
  native-frame reference-liveness bug (I1; triggers only under
  0-ceval-run arming) blocks any future create-time arming —
  formalized as **C20** in `CORRECTNESS.md`; (2) the
  nqueens 12.7× opportunity is parked until that bug is fixed AND P2
  makes native bodies win at call-heavy shapes — shape-conditional
  arming would be I3 callsite dispatch, so it is escalated, not
  implemented.
- **Seams kept in-tree** for the Architect: `PYC_P1_COUNT_CEVAL`,
  `PYC_P1_FORCE_DIRECT`, `PYC_P1_WARMUP_DEBUG` are env-gated,
  default-off. `verify fast` on the edited source default-off: 914/914
  (baseline and H1 also 914/914; H2 913/914 — the I1 case).
- **nbody account:** the regression is H2-only; the chosen policy
  leaves nbody untouched (1.32 s, 1.33× oracle).

## 2026-12-25 — P3 integrated; measurement instruments + canaries landed; I6 repeatability confirmed; re-baseline gated on P1

Integrated on `devel` (`1cacbde`): P3 (A5 verification) delivered the
measurement infrastructure P1/P2 need. The full workload re-baseline is
gated on P1's policy flip (integration order: P2 → P1 flip → P3
re-measure), so **no final re-baseline table is published yet**.

- **Instruments** (permanent in `verify/`, runnable copies in
  `/tmp/opencode/p3/tools/`): `spec_diff.py` (specialization-state diff,
  pyc vs oracle, per code object — the instrument that decides P1's
  H2/H3), `native_engage.py` (engagement detector: static symbols +
  perf-sample attribution; `--fail-if-no-native` regression guard),
  `perf_canary.py` + `verify/perf/canary/` (8 oracle-compared canary
  probes, nothing stored — I5).
- **Canary before-record** (`verify/perf/canary_before_c19.json`, C19
  base): 8/8 correct, 8/8 engaged; s_float 1.590×, s_int 2.359×,
  s_i64 5.688×, i64_module 6.172×. It also captures the native-loser
  shapes (s_unpack 0.549×, s_call 0.480×, s_obj 0.825×) — these explain
  P1's nbody regression (advance is the tuple-unpack shape).
- **I6 repeatability** (`verify/notes/p3-i6-repeatability.md`): 3
  consecutive `make metric` runs → **375/375/374 of 389** (load 5–8,
  ~28 min/run). Harness clean; jitter is the documented oracle
  coin-flip class only. **`test_xpickle` passes all 3 runs — C19 holds
  at harness level.** `test_argparse` is the only "now fails" every run
  (compile timeout under load; single-case re-run passes byte-identical).
  Resolution for policy experiments: ±1 case loaded; deltas outside the
  coin-flip list are signal.
- **Re-baseline:** protocol prepared
  (`verify/notes/p3-rebaseline-protocol.md`) — clean env, -O2, 1+7
  median, scrubbed env, three-method timing for the §8.1 wall-vs-task
  reconciliation. Awaiting the coordinator's signal that P1's flip has
  landed before publishing.
- **Baseline refresh still pending a user decision:** the committed
  376/389 baseline is stale (current ~375/389); a refresh needs
  `accept` + a user decision. P3 did not accept.
  *(Resolved 2026-12-25 — see the I6 refresh section above: the fresh
  run came back 376/389, the "~375" was load jitter (test_argparse
  compile-timeout phantom, did not recur), and the baseline was
  refreshed via `measure_compare.py --update`. Note `accept` is the
  language-corpus mechanism, not the libtest one — an earlier framing
  conflated them.)*
- **Coordination needs (reported, not implemented):** optional
  compiler-side per-function call counters would make engagement
  deterministic (perf sampling is probabilistic). P1-relevant measured
  fact passed to the P1 agent: the 2-call warmup window already reaches
  oracle-level specialization for short functions (twocall control:
  `BINARY_OP_ADD_INT` both sides) — direct_native's risk is the
  0-ceval-run case, not the common short-call case.
- Control: `make -C verify fast` still 914/914 (912 byte-identical)
  with all P3 additions in place (P3 touched only isolated `verify/**`
  files — no compiler/corpus/`measure_run.py` change).

## 2026-12-24 — C19 integrated; test_xpickle fixed; P1 next

Integrated on `devel` (`c5eb30d`): C19 removes the `__pyc_eval__`
`builtins` pollution that broke `test_xpickle`. The registration was
**vestigial** — measured, not assumed: the eval stubs are LOAD_CONST-based
(`RESUME; LOAD_CONST 0; PUSH_NULL; CALL`; the function stub loads the helper
by identity from `co_consts[0]`), and the module-frame code object's bytecode
never executes (its `co_names` is only the `is_eval_stub` linetable marker).
Making `pyc_rt_install_helpers` a documented no-op broke nothing. Details:
CORRECTNESS.md C19, notes/c19-builtins.md.

- **test_xpickle:** exit 1 (12 `__pyc_eval__` errors) → exit 0, 0 errors,
  `Ran 232 tests ... OK (skipped=38)`, stdout byte-identical to the oracle
  (modulo timing). Coordinator re-verified on the integrated tree.
- **Gates re-verified on `c5eb30d`:** `make -C verify fast` 914/914, 100%,
  912 byte-identical (2 STDERR_DIFFERS are the pre-existing volatile
  collapses); obs_* 5/5; TRACING corpus 4/4; P2d mon probes exact parity
  (min_line 13/13, warm_line 78/78, both 39/39 + 49/49); eval/exec 8/8;
  builtins-clean (`hasattr` False, `dir` count 159 == oracle, no pyc names);
  nbody -O2 compile 49.31s.
- **I6 note:** this closes the `test_xpickle` delta flagged in the P2b+P2d
  entry below (the one reproducible non-pass at 375/389). A full I6
  re-measurement (`make -C verify metric`) is **not** claimed here — it is a
  P3 / baseline-refresh step, and the `accept` + user decision for the stale
  baseline still stands.
- **Optional follow-up (not blocking):** full removal of the now-no-op
  `pyc_rt_install_helpers` hook needs `support.hpp` (outside C19's file
  set); deferred. The no-op is provably identical to removal.
- **Next:** P1 (native dispatch policy, PERF_PLAN.md §P1). Its flip gate is
  met — the s_float native bar is 1.689× (≥ 1.0× oracle), so engaging native
  will not lower the published ratios. `support.cpp` is now free for P1.

## 2026-12-24 — P2b+P2d integrated; bar re-measured 1.482×; I6 375/389, attributable delta 0

Integrated on `devel` (`9ee43a4`): P2b (float params may be unboxed
candidates; `scope.cpp`/`lower.cpp`, entry init mirrors C11) and P2d
(`sys.monitoring` LINE events now fire from native code;
`rt/frame.cpp` only; firing rule in `notes/p2d-firing-rule.md`).

- **Bar (s_float native probe), re-measured on a quiet machine at the
  integrated tree: 1.482×** — pyc 0.3281s vs oracle 0.4862s, median
  of 7, scrubbed env, output byte-identical. The native loop is at
  ~912 instructions/iteration vs the oracle's specialized eval loop
  at 847 (P2b, call-scaling method). The P1 dispatch-flip gate is
  met. After the P2c integration (`42eea1e`) the same protocol
  re-measures **1.675×** (pyc 0.2929s vs oracle 0.4906s, shared
  host, load ~4.7); the native loop is at 818.7 instructions per
  iteration — below the oracle's 847.
- **I6 on the integrated tree: 375/389 (96.40%)** vs the recorded
  376/389. Both "now fails" are explained and the attributable delta
  of P2b+P2d is **0**: `test_argparse` = compile timeout under 32-job
  load (re-run single-case 2026-12-24: ok, byte-identical);
  `test_xpickle` = pre-existing at branch start (P2d proved it on
  `d2538f0`: `__pyc_eval__` builtins AttributeError; the baseline
  predates the P2-era mainline changes). `test_fork1` flipped
  ORACLE_UNSTABLE→pass (noise). The committed baseline is stale; a
  refresh needs `accept` + a user decision. The `test_xpickle`
  breakage is proposed as a follow-up correctness slice.
- P2b surfaced a **float object-identity divergence** (`readfirst(a)
  is a`: oracle True, pyc False) — a pre-existing class since C8's
  float unboxing; values are always correct; corpus and all
  observation routes green. Decision (2026-12-24): option 2 —
  box-once-and-cache — plus a compile warning on the identity-
  observable shape (`is`/`is not`/`id()` on a float candidate,
  excluding `is None`). Ticketed as C18; **integrated** (`e4e9e60`) —
  frame-slot box-once cache (stable object read + object-copy assignment)
  and a name-level `is`/`id()` warning. Intra-invocation and
  cross-boundary identity fixed; the ConstFloat-RHS residual is
  documented; `verify fast` 914/914, s_float 1.689x (no regression).
  Details: CORRECTNESS.md C18, notes/c18-ident-cache.md.
- **P2c (loc machinery) integrated** (`42eea1e`): the per-site loc
  fast path hoisted its two loop-invariant values — the frame-
  selection phi and the code base — into bb0 for function bodies;
  the three observation checks (unit cache, `tstate`, `c_tracefunc`)
  stay per-instruction for mid-loop tracer/monitoring soundness
  (`notes/p2c-loc-hoist.md`). s_float 911.7 → 818.7 instr/iter;
  ratio 1.46 → 1.68× paired same-load. Secondary shapes all
  improved, none regressed: s_i64 4.88 → 5.18×, s_obj 0.624 →
  0.842×, s_unpack 0.431 → 0.546×, s_call 0.396 → 0.490×. Gates
  green: obs_* 5/5, P2d parity (mon_line 12018/12018 et al.),
  mid-loop registration probes at exact oracle parity, TRACING
  corpus, `verify fast` 914/914, nbody -O2 compile 49.5s.

## 2026-11-18 — re-enabled the `sum` genexpr fusion; corrected, ~1.0x (1.18x needs unboxing)

The single-clause, non-async `sum(<genexpr>)` dispatch (`try_lower_fused_genexp`
→ `lower_genexp_sum`) is **enabled again** — that is the matmul fusion shape.
Enabling it required two correctness-preserving perf fixes that close most of
the gap left by the 2026-11-18 disable (both verified against the oracle):

1. **Read-capture deref snapshot.** `sum()` runs the geniterator to completion
   inside its own C stack, so the enclosing frame cannot rebind a free variable
   mid-drain (the one exception is a walrus write, which stays a cell so the
   enclosing frame still sees it). The read-only captures are now **deref'd once
   at `<sumcomp>` entry** into plain value locals and passed as extra params, so
   the inner loop reads them via `load.local` instead of one `cell.get` per
   element — the matmul fusion regression, 2026-11-18.
2. **Loop var `k` is a local, not a cell.** A genexpr loop var needs a closure
   cell only when a nested **lambda** inside the genexpr captures it (the
   closure shares that cell). A loop var read directly in the body needs none.
   A new `lambda_captured` walker collects names appearing inside nested-lambda
   bodies, and the loop-var cell registration is gated on it. Over-approx
   (sound): it never misses a real capture, so I2 is preserved. This drops the
   per-iteration `cell.set`/`cell.get` for `k` — the last cell cost.

**Correctness (I5):** matmul (`sum` inside `[… for j]` / `[… for i]`) compiles
and matches the oracle at N=40/200/300; the fusion corpus
(`genexpr_fusion_builtin` / `_scoping` / `_object_semantics`) and a targeted
edge suite (lambda-capture → `[2,2,2]`, walrus write, nested sum, `sum(...,
start)`, range with step) are byte-identical to the oracle. Multi-clause
`sum(...)` still falls back to the real generator (the dispatch gates on exactly
one clause); any/min/max/list/tuple/set/sorted stay on the real generator.

**Measured perf (I9 — median of 11, `-O2`, sysroot 3.14.7; relative
pyc-vs-oracle speedup is the valid metric; the comparator's absolute ALERTs vs
`baseline.json` are machine-load, not a compiler delta):**

| variant | pyc speedup vs oracle |
|---|---|
| `gen.py` (fusion ON, current) | ~1.00x |
| `gen.py` (2026-11-18 disable-era) | 0.967x |
| `gen.py` (fallback) | ~1.00x |
| `loop.py` (`_s` helper) | ~1.13–1.18x |

Fusion is correct and **no longer a regression vs the fallback** (0.967x → ~1.0x,
the two fixes together). But it is still **short of the ~1.18x loop-sibling
target**. The residual gap is that the sibling's `for k in range(N)` is
recognised as a **native-int loop** (`int.load`/`int.store` + phi via
`emit_for_range_loop` + `int_locals`), so `k` is a native int, whereas the
synthetic `<sumcomp>` iterator loop cannot unbox `k`. Closing it means porting
that native-range machinery into the synthetic elt-loop — the documented
"big lever" (plan question A): correct-risky and deliberately a **separate
effort**, not a quick continue. Fusion stays **enabled** (correct, not a
regression, and the capable path the unboxing effort builds on); the loop-var
cell rule and the walrus cell rule are the I2 guards.

Roles that produced this: Architect (`agents/architect.md`), PM
(`agents/pm.md`), SWE-compiler (`agents/swe-compiler.md`), SWE-runtime
(`agents/swe-runtime.md`).

## 2026-11-17 — genexpr fusion disabled (correctness > perf)

The native genexpr→draining-consumer fusion (`try_lower_fused_genexp` in
`compiler/src/lower.cpp`) was implemented, then found **unsafe**, so it is
now **disabled** — the dispatch falls back to the real CPython generator and
the implementation is kept in-tree, thoroughly commented, as a latent
capability. Three independent defects, all verified:

* `lower_genexp_sum` double-frees the synthetic `<sumcomp>` `.0` iterator
  (both the outer frame and the synthetic body release it): `sum(x for x in
  range(1000))` **segfaults** at runtime.
* `lower_genexp_collect` GetIter's the outermost iterable in the outer frame;
  when the genexpr is nested in a comprehension loop the iterator's release
  lands in unwind blocks that do not dominate its definition → the LLVM
  verifier **rejects the IR** (`Instruction does not dominate all uses`).
  `list(x …)`, `set(x …)` and `sum(…)` all fail to compile inside a loop
  (matmul is exactly this shape).
* `any`/`all` mask the same double-free on `range` iterators (immortal-ish),
  so they run "by luck" — latent for any other iterator shape.

**Measured perf impact of disabling (I9 — all measured today, `local/marvin`,
`-O2`, sysroot 3.14.7; the relative pyc-vs-oracle speedup is the valid metric;
the comparator's absolute-time ALERTs vs `baseline.json` are a machine-load
artifact, not a compiler delta):**

| workload | pyc | oracle | speedup | vs recorded baseline |
|---|---|---|---|---|
| pidigits | 1.120s | 1.502s | **1.34x** | matches pre-fusion (the `str.join` fallback keeps it) |
| matmul | 2.533s | 2.987s | **1.18x** | now compiles + runs (was `DID_NOT_COMPILE` with fusion) |
| nbody | 4.832s | 6.421s | 1.33x | +1.1% |
| spectralnorm | 4.510s | 6.241s | 1.38x | +2.5% |
| ast_parse | 1.932s | 2.379s | 1.23x | +10.9% |
| nqueens | 2.642s | 3.283s | 1.24x | +10.5% |

No named target shows a regression. matmul is compute-bound (fusion gives no
win even when it works) and pidigits' cost is the spigot bigint steps, so the
fusion provides **no measurable win on the named workloads** — and it was
broken. The fusion is disabled, not shipped.

**Corpus:** language + gaps + concurrency is **869/869 = 100%** impactful
(867 byte-identical; 2 non-impactful `STDERR_DIFFERS`), unchanged from the
pre-fusion gate. `genexpr_fusion_builtin.py` lost its `len()`-over-a-generator
line (invalid in CPython 3.14; it raises `TypeError` on both pyc and the
oracle) so every line of the case now executes and matches the oracle.

## 2026-11-18 — fusion enabled to measure matmul; proved a regression, re-disabled

The fusion above was **temporarily re-enabled** on the one perf target it can
reach — a top-level `sum(<single-clause genexpr>)` (`lower_genexp_sum`) — to
measure whether native fusion actually closes the codegen gap. It does not:
fusion is **correct but slower**, so the dispatch is **disabled again** and
matmul falls back to the real CPython generator.

* **Correctness fixes are KEPT, not reverted.** Enabling it required two real
  fixes that a later effort needs: (1) the `<sumcomp>` `.0` iterator is now
  **BORROWED** (`lower_genexp_sum` no longer marks `.0` owned or
  `emit_decref`'s it on the done path) — the outer frame is the sole owner, so
  `sum(x for x in range(1000))` no longer segfaults; (2) a latent
  `std::move(saved)` bug at the CallObject site — `saved` (the copy the
  release loop reads) was moved instead of `args`, so the CallObject args were
  never decref'd on the success path, and matmul **failed to compile** with
  `Instruction does not dominate all uses`. Both verified: the flat corpus is
  100% byte-identical to the oracle, and matmul (`sum` inside `[… for j]`/
  `[… for i]`) compiles and matches the oracle at both nesting depths.

* **The regression is measured, not guessed (I9).** Median of 7, `-O2`,
  sysroot 3.14.7:

  | variant | pyc | speedup vs oracle |
  |---|---|---|
  | `gen.py` (fusion ENABLED) | 2666 ms | **0.967x** |
  | `gen.py` (fallback) | 2569 ms | 1.010x |
  | `loop.py` | 2063 ms | 1.175x |
  | `listcomp.py` | 2157 ms | 1.172x |

  Fusion (0.967x) is slower than BOTH loop/listcomp siblings (1.18–1.17x) and
  slower than the real genexpr baseline (1.01–1.03x). Disabling restores the
  fallback to the baseline; no named target regresses.

* **The cause is measured, not guessed (I9).** Dumped `<sumcomp>` IR shows it
  is a **nested** function, so every captured variable (A, B, i, j) is read via
  `cell.get` — a runtime cell dereference per access — and the accumulator uses
  `PyNumber_Add`. The loop-only sibling `_s` takes the same variables as
  **parameters** and reads them via direct `load.local` + `PyNumber_InPlaceAdd`,
  which is what makes it win. pyc's boxed `cell.get` CAPI is slower than
  CPython's internal genexpr cell access, so fusion loses on both counts.

* **Restoring fusion is a perf study, not a bug fix.** The per-access cell
  dereference must be eliminated — e.g. snapshot the captured values into fast
  locals at `<sumcomp>` entry (correct only when the enclosing scope does not
  rebound them mid-genexpr), or inline the accumulator loop into the enclosing
  frame instead of emitting a nested function. Until then the fallback is
  correct (correctness > perf, per the A3 contract), and the retained
  correctness fixes mean a later effort can enable this safely.

**Corpus:** language + gaps + concurrency is **869/869 = 100%** impactful
(867 byte-identical; 2 non-impactful `STDERR_DIFFERS`), unchanged from the
pre-fusion gate. `genexpr_fusion_builtin.py` lost its `len()`-over-a-generator
line (invalid in CPython 3.14; it raises `TypeError` on both pyc and the
oracle) so every line of the case now executes and matches the oracle.

## Verdict

The rebuild is on the CHARTER architecture: generated AST, `PyObject*` via
libpython, C-API protocols, I1 refusals, I5 differential harness, published
I6. The language gate and the `Lib/test` row are the table at the top of
this file. C1 (frames) and C2 (periodic GIL) are closed. A proved
heap-free loop drops the GIL only when another thread requests it
([GIL.md](GIL.md)). All remaining `EXIT_DIFFERS` are root-caused and
decided (static-libpython inspection deltas, 2026-11-07), refusals are
named and the contract is gated in CI (M6), and the nightly is green
(2026-11-07). The residual non-passes are 9 oracle-unstable coin-flips,
1 oracle-side timeout, and 1 measurement-value line — none a compiler
defect (see the 2026-11-07 entry).
Ordinary functions carry CPython's code object when the local layout
matches (`df32461`); the native body still runs. The eval stub remains
for the module frame, class bodies, comprehensions, and any function
whose locals do not match.

## Recorded checks

The language gate is the table at the top. Each row below names the day
it was measured.

| Check | Result |
|---|---|
| language + gaps + concurrency | see the table at the top (the 887/887 figure is the 2026-11-07 log) |
| `Lib/test` (I6) | 376/389 (96.66%), measured 2026-11-07 |
| I6 composition | 375 clean + 1 `STDERR_DIFFERS`-only = 376 pass |
| `DID_NOT_COMPILE` | 0 |
| `EXIT_DIFFERS` | 2 (both decided: `test_sys`, `test_external_inspection`) |
| `STDOUT_DIFFERS` | 9 (8 `ORACLE_UNSTABLE` coin-flips + `test_signal` measurement line) |
| timeout | 1 (`test_runpy`, oracle side) |
| `ORACLE_UNSTABLE` | 9 |
| A1 round-trip | 3.14.7 and 3.13.15 TOTAL (`compiler/README.md`) |
| Tier-1 / NumPy | CI wheel smoke + local wheel smoke via the numpy sysroot copy (2026-11-07); `ldd` has no libpython `DT_NEEDED` |
| C1b / C2 | closed; probes in `language/` |
| `--trace` / `--flamegraph` | gated in verify.yml (dormancy byte-identical, well-formedness); overhead ≈0% dormant and ≈0% active flamegraph (99 Hz); active trace ≈10× function-dense — TRACING.md §6, 2026-11-08 |
| real-world perf (smoke, `-O2`) | baseline 2026-11-09: numeric **1.31–1.35×**, pure-python **1.10–1.12×**, c-bound **0.98×** vs CPython 3.14.7 — "Real-world performance" section below |
| sysroot relocatability | launcher RUNPATH `[&lt;build-prefix&gt;/lib : $ORIGIN/../lib]`; moved-tree bare run reports the tree's own 3.14.7 on a box carrying two OTHER libpythons (2026-11-10, hal9k) |

I6 is file-as-script vs sysroot 3.14.7 with `--stdlib` (unittest can
import `test.support`). Do not treat unittest MATCH on a single file as
the I6 row. The 2026-08-27 snapshot (246/389, 24 DNC) is replaced:
`--stdlib` was missing locally, so many files imported and exited 0
without running tests. Net +26 (67 newly passing, 41 now fail).

2026-11-01: `test_tracemalloc` now passes (51/51) after the closure-cell
fix (`pyc_rt_cell_new`, cell allocated while the frame reads as incomplete
so tracemalloc attributes it to the caller).

2026-11-01: I6 re-recorded to **367/389 (94.34%)**. The previous record
(369) was no longer reproducible in this environment: `test_xpickle`'s
backwards-compat worker now resolves a CPython 3.11 that is on PATH
(uv-managed, plain CPython), which lacks the pyc-only `__pyc_eval__`
builtin, so the 12 `test_builtin_functions` subtests fail deterministically.
That delta is pre-existing, not a regression from recent work: the
compiler at the previous record's own commit fails the same way here, and
CI (no such worker on PATH) still measures 369. `test_logging` was
`ORACLE_UNSTABLE` in the recording run (CPython disagreed with itself; not
a pyc fault) -- on a run where it is stable the row is 368/389 in this
environment. `test_fork1` (chronically flaky) was stable in this run.

2026-11-02: I6 re-recorded to **375/389 (96.40%)** (`f3ff9e6`); the header
row above predates it. test_bdb, test_call, test_dis, test_opcache,
test_peepholer, test_sys_settrace, test_type_cache, test_xpickle now pass.

2026-11-03: CI reliability restored. Every push since 2026-10-11 and every
scheduled run since 2026-10-30 had been red for reasons stacked on each
other, so red no longer signalled anything:
1. `lower.cpp:2780` narrowed an `int` slot into `Instr`'s `uint32_t`
   (added 10-30 in `e1ee480`) -- a hard error for clang++-22 (CI), and
   every workflow died in "Set up pyc" before verifying anything.
2. `compiler/Makefile`'s `CXX ?= clang++` was dead: make's builtin
   `CXX = g++` is already defined, so local builds silently used g++,
   which demotes the same construct to a warning. Local green / CI red,
   unforecastable. The Makefile now assigns CXX for real (clang++-22 when
   present). A push must be built with the CI toolchain locally before it
   leaves the machine.
3. `check_ir_wellformed.py` had drifted from the IR format: the new
   `; loc_err -> bbN` tail on `decref`/`ret` made normal-path releases
   invisible (false "leaks on the normal path" on nearly every
   module-level class), and a phi's hand-off was not recorded as a
   release site (the and/or join read as a leak). The Oct-11/29
   `boolop_once` finding was a real leak in the OLD class machinery,
   superseded by the 11-02 class-body rework; the corpus is now
   1035/1035 well-formed. The checker also runs the parse oracle with
   `LD_LIBRARY_PATH` stripped (a 3.14.5 libpython on the path had
   silently swapped the 3.14.7 parse oracle; classdict_comp.py parsed
   on CI and "failed to parse" locally).
4. The apt.llvm.org fetch is retried: one network blip (11-03 14:34 UTC)
   red both scheduled workflows with the code green.
 Measured, not assumed: after the fixes the full verify pipeline was
 reproduced locally (clang++-22 build, static checks, smoke, 887-case
 differential + gate, all green), and the pushed run is green on GitHub:
 static `well-formed 1035 malformed 0`, differential **887/887**, verdict
 "GATE RAN — no regression" (`206606b`).

## Real-world performance

CHARTER §4's bar — "measurable speedup over CPython on a typed numeric
benchmark" — measured the way this project measures everything else: real
programs, pinned deterministic inputs, the sysroot CPython as oracle
(I5), a published record. This section is the published home for it (A0
decision, 2026-11-08: no separate PERF.md).

**Harness** — `verify/perf_run.py` (record schema `pyc-perf/1`), a sibling
of the differential harness, which deliberately discards timing. Per
workload: one pyc build at the pinned flags (default `-O2`), 1 warmup +
7 timed runs per side, alternated, median with p25–p75, wall clock
around the whole process (startup included, symmetric on both sides).
Both sides run under the same pinned `child_env`; the oracle is the
sysroot CPython the binary embeds. The harness cross-checks pyc against
the oracle per workload (exit + stdout): a workload that disagrees is
flagged MISMATCH, because its timing is a coin flip (I9). Every workload
also ships one `--trace` and one `--flamegraph` artifact (TRACING.md),
from a separate instrumented build that is not in the timed set.

**Workloads** — `verify/perf.py` (registry) plus `verify/perf/workloads/`
and three corpus programs (nbody, mandelbrot). Four classes: `numeric`
(type-stable float/int — where unboxing is expected to pay),
`pure-python` (call/combinatorial density — where native dispatch should
win), `c-bound` (C work dominates — the honest floor), and `real-app`
(unmodified third-party pure-Python code — the class this section
was missing). Every input is a pinned constant or an in-memory
construction from fixed patterns. The pin covers name, path, argv, and
the workload FILE's content, so an edit to a pinned constant (N=500 → 600)
changes the pin and the comparison is refused until the baseline is
re-recorded with a reason. A real-app workload additionally pins its
vendored third-party source (`Workload.pinned_files`, folded into the set
pin by `perf.pin_hash`) — editing the real-world code changes the pin
exactly like an input edit would, so the class can never silently start
measuring a different program. Measured on this box
(32 cores): smoke set 2–3 min including the artifact builds; the full
set adds ~1 min of work. The 2-core CI runner runs both about twice as
slow.

**Comparability** — two-level key (`verify/perf_compare.py`). Record
level: oracle version and pyc flags must agree. Workload level: every
name in the intersection must be pin-identical (path, argv, file
content) — so the nightly full set compares against the smoke baseline,
and the intersection is the comparison. Anything else is refused (exit
2) rather than compared, because the comparison would measure two
different things. The host is deliberately not in the key: a speedup
measured side-by-side on one machine is the machine-invariant quantity,
and the two recorded runs agree on it within ±5% while their absolute
seconds diverge up to 49% (below). The baseline is
`verify/perf/baseline.json`; it is re-recorded only with a measured
reason in the commit, like the correctness baselines.

**Policy** — PR: the smoke set runs on every push, gated. Nightly:
the full set in `metric.yml` (one build class with the PR smoke: pgo off,
`-O2`). Run-to-run variance is now characterised
(`verify/perf/variance.json`), so `perf_compare --variance` is a real
regression gate: a workload regressing beyond its own characterised spread
fails the job (exit 1). Drift beyond ±15% that is *not* a regression is a
red warning, not a failure. Harness errors are still hard failures in both:
a workload that does not compile, mismatches the oracle, or times out
entirely, and a record that is not comparable, both fail the job.

**First record** (baseline pin `8227920d1e85c6af`, 2026-11-09, local box
`hal9k`, sysroot 3.14.7, pyc `-O2`, 1 warmup + 7 runs; re-recorded
2026-11-09 because the pin was extended to cover workload file
content — see the 2026-11-09 entry):

| Workload | Class | CPython (s) | pyc (s) | Speedup |
|---|---|---:|---:|---:|
| nbody (500000) | numeric | 1.772 | 1.349 | **1.31×** |
| spectralnorm (N=500) | numeric | 1.516 | 1.123 | **1.35×** |
| ast_parse (400 classes) | pure-python | 0.981 | 0.883 | 1.11× |
| xml_build (200k rows) | pure-python | 0.351 | 0.319 | 1.10× |
| decimal_pi (10000 digits) | c-bound | 0.321 | 0.327 | 0.98× |
| nqueens (N=13) | pure-python | 0.806 | 0.716 | 1.12× |

The class picture is the shape the 2026-10-02 speed section predicted:
type-stable numeric is where the native body wins (1.33–1.34×),
call-dense pure Python wins smaller (1.10–1.15×), and C-bound is the
floor (0.98× — the four C-bound `Lib/test` files of 2026-10-02 are the
same class measured at per-line granularity, where the overhead a
dedicated workload amortises shows as 1.9–2.4×). The direction of CHARTER
§4 is confirmed in measurement; the attribution is not yet proven —
whether the numeric win is unboxing or simply the absent eval loop is
what the per-workload flamegraph artifacts exist to answer (plan
question A, "where do the cycles live").

**Measured variance** (two smoke runs, same machine, minutes apart,
2026-11-08): absolute medians moved up to +49% between runs (machine
load); the speedups moved within ±5% (1.33→1.31, 1.34→1.34,
1.10→1.08, 1.11→1.06, 0.98→0.97, 1.15→1.15). The speedup is the quantity
a trend line can be built on; the absolute seconds are machine-local,
which is why cross-host comparisons in `perf_compare.py` alert on
speedups only.

**Variance model (committed 2026-11-28).** `verify/perf_variance.py`
characterises the per-workload and per-class spread of the speedup and
writes `verify/perf/variance.json` (schema `pyc-perf-variance/1`), which
`perf_compare --variance` consumes as the gate. Threshold is
`max(absolute_floor, spread_multiple × robust_CV)`: the `absolute_floor`
(0.02) keeps trivially-stable c-bound workloads from gating below 2%, and
the **robust** CV (1.4826 × MAD/median, not plain std) keeps a single
environmental blip from setting the gate. The latter is deliberate: on this
shared dev box the smoke set shows one ast_parse run at 1.06 against ~1.22
elsewhere — plain std would gate ast_parse at ~18% and hide a real ~15%
regression; robust CV gives 3%, which is what the workload's genuine spread
is. Both knobs are CLI args and are recorded in the file (I9). The model is
run-specific: CI re-characterises after any runner/flag change. The smoke
set's six workloads are a pinned subset of the nightly full set, so their
per-workload thresholds gate the full set directly and the four
full-only workloads fall back to their class threshold.

## Major remaining issues

Ranked by Architect and SWE-compiler. As of 2026-11-07 every remaining
`EXIT_DIFFERS` is root-caused and decided (see the 2026-11-07 entry); the
open items below are the eval-stub residuals, the honest refusals, and
process items. Dump artefacts before adding syntax — that remains the rule
for any NEW difference.

### P0 — correctness of what we already accept

**Closed 2026-09-10** (measured on HEAD vs sysroot 3.14.7; `baseline-libtest.json`
is stale, 2026-08-27).

1. **Malformed IR.** `test_super.py`, `test_tokenize.py`, `test__interpreters.py`
   all compile on HEAD (`llvm-as-22` / `opt-22 -passes=verify` clean). SSA
   fixes after the baseline (`a979c32`, `185304e`, …) closed this. Remaining
   `test_super` diffs are unittest failures, not invalid IR.
2. **`test_unpack` exit 0 vs 1.** Both sides now exit 1. The old subject-0
   was `DocTestSuite()` never running.
3. **Subject exit 5.** Not SIGTRAP. unittest's "NO TESTS RAN" is exit 5.
   Cause: `sys._getframemodulename` returned None (`f_funcobj` was
   `PyStackRef_None`; doctest does not fall back to `f_globals['__name__']`)
   and `__main__.__doc__` was unset, so module doctests were empty.
   After the frame-func + module-doc fixes, exit matches CPython on
   `test_unpack`, `test_unpack_ex`, `test_extcall`, `test_genexps`,
   `test_pep646_syntax`, `test_descrtut`, `test_metaclass`.

Probes: `verify/corpus/language/getframemodulename.py`,
`getframemodulename_rebind.py`, `doctest_suite.py`, `module_doc.py`.

### P1 — completeness without silent wrong answers

4. **`EXIT_DIFFERS`.** **Closed 2026-11-07.** Every file named below passes
   in the 376/389 baseline, and the two surviving `EXIT_DIFFERS` files
   (`test_sys`, `test_external_inspection`) are decided design deltas —
   see the 2026-11-07 entry. The paragraph is kept as the measured record
   of how the cluster closed. `test_super` **40/40** (3 skipped);
   `test_copy` **81/81**; `test_funcattrs` **35/35**; `test_genericclass`
   **22/22**; `test_bytes` **319/319** (8 skip); `test_dict` **121/121**;
    `test_complex` **37/37**; `test_format` **18/18**; `test_dynamic` **11/11**;
    `test_decorators` **16/16**; `test_builtin` **147/147** (6 skip);
    `test_functools` **325/325**; `test_scope` **41/41**; `test_binop` **12/12**;
    `test_named_expressions` **74/74**. `f(*args)` keeps the tuple identity
     for `tp_call`; `global __x` mangles like CPython. `test_call` 185/186
    (3 skip): `_testinternalcapi` loads via `--whole-archive`; `test_super_deep`
    still overflows 8MB C stack at ~17k -O0 frames. Yield/async marshal MATCH:
    `test_generators` 59/59, `test_asyncgen` 85/85, `test_yield_from` 43/43,
    `test_genexps` 1/1, `test_generator_stop` 2/2; genexp `__qualname__` repaired.
    `test_coroutines` **99/99**. Dumped EXIT_DIFFERS
    Former I6 `DID_NOT_COMPILE` (24 files) all **compile on HEAD** (t-strings,
    `except*`, type aliases, kw-only lambdas, genexp/genfunc marshal).
    leftovers at the time — all since closed: `test_super_deep` now skips
    on both sides via CPython's own `@skip_if_huge_c_stack(90_000)`
    (test_call passes in full); `test_compile` and `test_dis` closed with
    the code-object work behind `f3ff9e6` (see the 2026-11-07 entry).
    `test_raise` **37/37**; `test_gc` get_objects/heap_size;
    `test_str` nomemory vs `with`
    GetAttr. `test_unpack`/`extcall` exit 1 both sides as `__main__`.
    MATCH: `test_iter` 57; `test_with` 54; `test_listcomps` 66;
    `test_dictcomps` 10; `test_setcomps` 2; `test_tuple` 38;
    `test_exception_group` 52; `test_property` subclass `__doc__`.
 5. **Honest I1 refusals** still in `lower.cpp` (if they reach native
    lowering): `star-unpacking` (parser SyntaxError for star-as-expr;
    call/list/set unpack runs), `starred assignment` (sole `*a =` is
    CPython SyntaxError; `a, *b, c =` is implemented), `yield` / `await` /
    `async for` / `async with` (backstops: function-level yield/async marshals,
    so these arms do not fire on valid 3.14). Comprehension `for` targets now
    include Name/tuple/list and attribute/subscript. Star-as-annotation is
    `typing.Unpack`; `__annotate__(format>2)` is NotImplementedError. Async
    comprehensions in `async def` marshal; in a sync function they are a
    parse SyntaxError.
6. **Compiled callables are `PyFunction`.** `PyFunction_New` +
   `PyFunction_SetVectorcall` onto the native trampoline. `PyFunction_Check`,
   `inspect.signature`, `__closure__`, `__annotate__`, `__name__`/`__qualname__`
   all MATCH. `type(f)(f.__code__, ns)` reuses the trampoline via a function
   watcher. Empty cellvar is UnboundLocalError; empty freevar is NameError.
   `exec(f.__code__, closure=...)` runs the native body through the
   `__pyc_eval__` stub-bytecode helper installed into builtins. When the
   local layout matches, the function's own CPython code object is
   installed instead of that stub (`df32461`); `exec` of a replaced
   closure still finds the native body by the code-object tail.
   `pyc_rt_set_lasti` stores the code unit for the current source span
   so traceback carets read `tb_lasti` back through `co_positions`
   (`17270a0`, `adc0c4e`). LoadGlobal
   uses the current frame's globals (and mapping `__getitem__`), so
   FORWARDREF annotate reconstruction works. Nested `__annotate__` code objects from
   CPython's compile sit in the outer `co_consts`. Unexpected keywords
   offer a "Did you mean" suggestion.
7. **I8 CLI — done (S1 + S5).** `pyc` finds the sysroot interpreter
   (manifest or `bin/python3`), `--python-sysroot` aliases `--sysroot`,
   `--python`/`-std`/`--python-abi`/`--list-python-targets` work,
   `--fetch-sysroot` installs the published tarball, and `install-pyc.sh`
   lays out the prefix (`bin/pyc`, `lib/pyc/`, `sysroots/<abi>-<ver>-tier1/`).
   `-std` is `--feature-version`. One CPython artifact is enough; a missing
   version is an exit-2 error, not a fallback. See workstream S below.
8. **Lock-file scale.** `lower.cpp` 8155 lines (2026-11-07). Unboxing has
   landed (`UNBOXING.md`, all 16 staged steps).
 9. **Sync comprehensions run in the enclosing frame (PEP 709).** The native
    impl inlines the loop when every cleared name is already a fast local.
    CPython 3.14 does not leave the last iteration value in the slot:
    `LOAD_FAST_AND_CLEAR` saves the previous binding (often NULL), the loop
    stores into that slot, and both the success path and the exception-table
    cleanup put the snapshot back. A name bound only by the comp loads as a
    global afterwards (`NameError`), not as an unbound local. A nested lambda
    or generator expression that reads the target closes over a fresh cell; a
    plain element stores a bare value. The cleanup fires one line event per
    comp, at the comp's line, while the slots still hold the iteration values.
    Module scope, class bodies, and drained generator expressions stay
    synthetic frames. Probe: `verify/corpus/language/comp_inline_trace.py`.

### P2 — product / process

10. **I6 republished 2026-11-07.** `compiler/baseline-libtest.json` is
    376/389 vs sysroot 3.14.7, `-O0`, recorded under CI's interpreter set
    (see the 2026-11-07 entry). `DID_NOT_COMPILE` is 0. The 2026-09-26
    355/389 and 2026-11-01/02 records are superseded history.
11. **Developer sysroot — done (workstream S, S0–S5).** No local CPython
    *build* is required: `sysroot.yml` publishes the Tier-1 tarball,
    `pyc --fetch-sysroot` / `PYC_FETCH=1` install it beside the prefix, and
    `install-pyc.sh` lays out `bin/pyc`, `lib/pyc/`, `sysroots/<abi>-<ver>-tier1/`.
    A developer changing A2 headers still rebuilds the sysroot.
12. **Output home.** `PyConfig.home` is set from `PYTHONHOME`, then
     `lib/pythonX.Y` next to (or above) the executable, then the compile-time
     sysroot. Prefix is no longer implicit-only.
13. **A2 leak bar.** Measured nightly (2026-10-28): the `leak` job in
    `metric.yml` builds a cp314d (`Py_REF_DEBUG`) sysroot and runs
    `make -C compiler refcount-probe`; the workloads are flat per
    iteration and the negative-control `leak` workload leaks exactly
    +1/iter, which proves the harness can fail. A release sysroot exits
    2 with a diagnostic instead of passing silently.

### Closed — do not re-open

C1b frames, C2 `_Py_HandlePending`, comprehension cells, nested-class
closures, alloca hoist, I3 (no method-name chains), I4 generated AST +
generic-arm lint, I5/I5a, I7 NumPy in CI. Unboxing stays behind proofs.

## MVP

CHARTER product: native, deployable, CPython-correct, approaching real
Python. Completeness before speed. CHARTER §4 is **v1**, not MVP.

**MVP means:** a real program compiles to one Tier-1 binary that matches
CPython on what it accepts, is easy to copy (`ldd`: no libpython, `dlopen`
works), and completeness is measured and not gamed. Not: C speed, two
`--python=` targets, Tier 2, native generators, unittest-driven `Lib/test`.

| # | Check | Bar |
|---|---|---|
| M1 | `make -C verify verify` | no regression against `compiler/baseline-language.json` |
| M2 | `make -C verify fast` | `--fail-on-silent-wrong` |
| M3 | CI `ldd` smoke | no `libpython` `DT_NEEDED` |
| M4 | CI wheel step | NumPy import+run in that binary |
| M5 | I6 vs README | **376/389 (96.66%)**, no regress |
| M6 | remaining compile fails | construct + line + reason — **not** invalid LLVM IR |

**Not MVP gates:** unittest metric; `--python=3.13`; ELF `-static`; unboxing
vs C.

## Next steps

The bullets below are the work log. They are not a queue. Performance
follow-ups this log still calls open (unbox the matmul element, tile the
lists) are closed in [FUSION_RUNTIME_FINDING.md](FUSION_RUNTIME_FINDING.md).

**Now**

- 2026-11-10:
  (1) **First survey pass: where the cycles live (plan question A),
  measured over the 10-workload perf set** (`verify/perf_analyze.py`,
  new; parses the trace windows + flamegraph frames side by side so a
  disagreement between the two independent measurements is visible).
  Findings, all measured today:
  a. **Generator expressions are the measured codegen gap.** matmul's
     flamegraph: `main.<locals>.<genexpr>` is **94.7% of all self
     samples**; pidigits' trace: the genexpr's self time is **74.0%** of
     the run (1016 ms of 1373 ms; the actual bigint work is the `spigot`
     steps at 20.3%). Both workloads trail their loop-only siblings
     (matmul 1.14× vs nbody/spectralnorm 1.34–1.35×) precisely because
     the inner loop is a lazy genexpr running as CPython bytecode — 3.14
     inlined list comprehensions but not genexprs. Compiling a
     genexpr-plus-known-consumer (`sum`/`join`/`for`/`any`/`all`) as one
     native loop is the top codegen target; it is also the most common
     real-world idiom.
  b. **The native-loop win is real and near the floor already**: nbody
     `advance` 100% self (1.35×), spectralnorm mul/at/mat ~90% (1.34×),
     mandelbrot main 98.8% (1.20×); decimal_pi 1.00× with 8% in
     `C:sqrt` is the c-bound floor behaving as predicted (2026-10-02
     section, confirmed).
  c. **Event traces are infeasible on generator-dense workloads**: one X
     event per generator step → matmul 3.6 GB / mandelbrot 2.8 GB /
     spectralnorm 2.3 GB / nqueens+mail_parse ~1 GB for ~1 s runs.
     Flamegraph is the observation there; event traces stay right for
     the call-dense class (ast_parse 6 MB, xml_build 51 MB). Recorded in
     TRACING.md §6.
  d. **The trace is blind to native hot loops**: nbody's 500k-iteration
     loop produced zero CALL events (11 B/E events for the whole run);
     ast_parse's `ast.parse` call from native code produced no frame, so
     its 222.9 ms lands in "main self". Whether that is a deliberate
     direct-call fast path in codegen is open — plausibly the same
     mechanism that makes the loops fast; investigate before touching
     the trace.
  e. C: attribution on the call-dense class (the target list below):
     ast_parse is **66.2% in `C:compile`** (the C compiler is the
     program), xml_build 27.3% `C:feed` (expat) + 18.5% `C:sum`,
     decimal_pi 8.0% `C:sqrt`.
  Survey of *real programs in use*: still not done — the perf set is ten
  hand-picked benchmark shapes, and the `real-app` class in `perf.py`
  is declared but empty. Proposal on the table: two pinned third-party
  workloads (`black --check` / `mypy --fast` on a pinned corpus, both
  pure-Python, installed into a sysroot copy per the numpy-copy
  precedent), run through the same harness + analyzer.
  (2) **`install.sh`: one-command installer for the compiler + sysroot
  prefix, with `--dryrun` and `--uninstall`** (repo root; composes
  `tools/install-pyc.sh` + `tools/install-sysroot.sh`, then a differential
  smoke that compiles with `$PREFIX/bin/pyc` and NO `PYC_SYSROOT` — the
  prefix's own `sysroots/` must resolve — and compares the output with the
  sysroot's own CPython). Uninstall is marker-guarded
  (`lib/pyc/pyc-prefix.json`), removes only pyc-owned paths, and never
  follows the sysroot symlink. Verified end to end locally: symlink-sysroot
  install + reinstall-over + uninstall (target left intact, empty dirs
  pruned), all dry-run plans.
  Measured while testing the download path: **the published sysroot is not
  ELF-relocatable.** Its `bin/python3.14` carries an absolute RUNPATH to
  the CI build path (`/home/runner/opt/py-sysroots/cp314-3.14.7-tier1/lib`);
  the asset is self-consistent (launcher + its own lib report 3.14.7,
  matching the manifest), but on a machine without that path the loader
  falls back to a system `libpython3.14.so.1.0` (hal9k has 3.14.4 in
  /usr/lib) — so the interpreter silently runs on a DIFFERENT CPython than
  the one the binary links (I5 exposure), and `install-sysroot.sh`'s
  identity check was fooled by the fallback (it refused a good asset:
  "manifest claims 3.14.7, interpreter is 3.14.4"). The driver's parse
  subprocess (LD_LIBRARY_PATH stripped, RUNPATH broken) has the same
  exposure on such machines.
  (3) **Sysroot relocatability fixed — the three steps, measured.**
   1. `build-python-sysroot.sh` now appends
      `LDFLAGS += -Wl,-rpath,'$$ORIGIN/../lib'` to the generated Makefile
      after configure. It cannot ride configure's `LDFLAGS` or a make
      command-line variable: the token must survive script shell → make
      input → recipe shell, and every other route measured today failed
      (env LDFLAGS → RUNPATH `/../lib`; make cmdline `$$ORIGIN` → `/../lib`
      because make re-expands command-line values once; `$$$$ORIGIN` →
      `/&lt;pid&gt;/../lib` because the recipe shell reads `$$` as its PID).
      In the Makefile, make's `$$`→`$` plus single quotes is one auditable
      layer. The launcher now carries BOTH the absolute `$PREFIX/lib` entry
      (build machine) and `$ORIGIN/../lib` (any machine).
   2. `install-sysroot.sh` verify runs the interpreter with
      `LD_LIBRARY_PATH` scrubbed AND pinned to the tree's own `lib/`
      (scrub alone was the hole), checks the manifest's `libpython_shared`
      actually sits inside the tree, and WARNS (not dies) when the bare
      launcher cannot run on this machine (pre-2026-11-10 tree).
   3. `driver.cpp` pins `LD_LIBRARY_PATH=&lt;sysroot&gt;/lib` for ALL oracle
      subprocesses (the `oracle_env` helper: xy/abi probes, parse,
      `python3-config --includes`, the two sysconfig lookups) — not just
      parse. Pinning, not scrubbing, is what keeps a hostile or merely
      loaded host environment (conda, `/home/.../local` carrying its own
      libpython3.14) from swapping the oracle; measured today, hal9k's
      ambient `LD_LIBRARY_PATH` shadows even a perfectly healthy tree.
   Measured proof on hal9k (2026-11-10): a `--no-pgo` local build → tree
   moved to a new path → bare run (host env stripped) reports **3.14.7**
   (pre-fix the same exercise reported the host's 3.14.4/3.14.5),
   `factorial(25)` correct, `ssl`/`sqlite3` dynload extensions resolve
   libpython through the executable's `$ORIGIN` RUNPATH; RUNPATH is
   `[&lt;build-prefix&gt;/lib:$ORIGIN/../lib]`. Full `install.sh` flow green
   for both sysroot modes (copy + symlink) with the smoke comparing against
   the pinned oracle; `--uninstall` re-verified for both.
   Latent bugs the new checks caught and fixed: (a) `build-python-sysroot.sh`
   `fetch_source`'s "tree already present" shortcut skipped the
   `patchlevel.h` version check (only ran after fresh extract) — a mislabeled
   tree would compile for minutes and fail only at the manifest stamp; (b)
   `install.sh`'s local `rewrite_manifest` swallowed the path separator
   (`…/prefix` + `lib/…` → `…/prefixlib/…`) and left the `sysroot` field
   stale; (c) `install.sh` named the `--sysroot DIR` destination after the
   directory's basename instead of the manifest's `archive_name`, so the
   driver's `sysroots/` auto-search (pattern `cp*-tier*`) would never have
   found it — the smoke would have tested nothing; (d) the smoke's own
   oracle was scrubbed but not pinned (subject and oracle could diverge on
   pre-fix trees).
   Outstanding: the PUBLISHED asset is still the pre-fix tree until the next
   sysroot nightly republishes it; after that, re-run `./install.sh --prefix
   &lt;tmp&gt;` (download path) to confirm the identity check passes end to end.
  `build-python-sysroot.sh` (+ verify against the tree's own lib).
- 2026-11-09:
  (1) **First nightly perf run: the comparison contract had a hole; fixed
  and the baseline re-recorded.** The 06:00 metric run measured the full
  set correctly (10/10 workloads OK, artifacts produced, 329 s) but
  `perf_compare` refused the comparison: the pin hash was per-SET, and
  the baseline is a smoke record while the nightly runs full — so the
  cross-set comparison could never match (the local tests only ever
  compared smoke against smoke). The hole was worse than that: the pin
  covered name+path+argv, not the workload file, so editing a pinned
  constant (N=500 → 600) would have kept the key and silently compared
  different amounts of work. Fixed: the pin now includes the file
  content per workload (`content_sha`), and comparability is two-level —
  record level (oracle version, pyc flags) plus per-workload pin identity
  over the intersection, which is what makes full-vs-smoke-baseline
  legal (verified locally: exit 0, the 4 full-only workloads listed as
  "no baseline"). Baseline re-recorded under the new key (pin
  `8227920d1e85c6af`; reason in the commit, per the re-record rule).
  Second defect in the same run: `upload-artifact@v4` only takes
  workspace-relative paths, so the absolute `$RUNNER_TEMP` artifact dir
  was dropped with a warning and the shipped artifact held the record but
  not a single trace — the artifact dirs now live in the workspace.
  Runner numbers for the record (4-core, first full-set run): numeric
  1.26–1.35×, pure-python 1.08–1.18×, c-bound 1.00× — within ±5% of the
  local box on every shared workload, which is the speedup-stability
  claim holding across machines for the first time.
  (2) **I6 at 368/389 (94.60%) in the same nightly — not a regression.**
  Case-level against the 376 baseline: 10 cases newly non-pass, ALL
  `ORACLE_UNSTABLE` (CPython disagreed with itself that run: 5
  `test_codecmaps_*`, `test_hashlib`, `test_logging`, `test_ucn`,
  `test_unicodedata`, `test_zipfile64` — coin flips, no ground truth, the
  documented jitter of 2026-11-01), and 2 cases fixed (`test_signal`'s
  measurement line now clean, `test_fork1`'s flake gone). The gate ran
  and passed: no reproducible difference appeared. The published
  baseline stays at 376; re-recording to a coin-flip number is exactly
  what the re-record rule forbids.
- 2026-11-08:
  (1) **`coverage.py` retired.** The local tool that measured "what fraction
  of the corpus lowers" was removed (`git rm compiler/tools/coverage.py`).
  Its one output had become a constant: its own parse+lower logic reports
  **887/887 (100.0%), zero blockers** on the gated corpus set (language +
  known-gaps + concurrency), and no CI step, Makefile target, or doc
  referenced it. Its self-check is structurally incompatible with the
  project's goal — it proves it can detect a gap by finding one, so a gap
  must exist (its hardcoded probe construct had gone stale seven times
  before; at 100% coverage it fails permanently, which is the guard working,
  not a bug). The measurement discipline it embodied ("prove you can produce
  both answers before reporting") survives in `selfcheck.py`, which the
  CI-gated `check_ir_wellformed.py` uses on every push. The `pyc --lower`
  door it used is kept: `check_ir_wellformed.py` still drives it
  (INTERFACES v1.4, no contract change).
  (2) **`--trace` / `--flamegraph` implemented (A0 request, 2026-11-08).**
  Full design + measurements in `rebuild/TRACING.md`; INTERFACES v1.5 adds
  the two flags. The load-bearing facts were measured before the first line
  was written: (a) a `sys.monitoring` tool under `PROFILER_ID` receives a
  **byte-identical event stream under pyc vs the sysroot oracle** for
  PY_START/PY_RETURN/CALL on compiled functions (42 events, same qualnames
  and lines) — the runtime's existing `fire_monitor` sites are the tracer's
  event source, so **no codegen or lowering changes**; (b) generator bodies
  are real CPython bytecode (`lower.cpp`), so their events fire natively —
  a 13-event probe is byte-identical to the oracle, closing the design's
  one open gap; (c) the flamegraph walker needs only public C API
  (`_PyThread_CurrentFrames` / `PyFrame_GetBack` / `f_code`).
  Implementation findings, all measured: five 3.14 API divergences from the
  C header / 3.13 docs (event numbering, tool-as-name, one-event
  callbacks, non-importable `sys.monitoring`, opaque GILState handle);
  two concurrency bugs found on the reproducer and fixed — accumulated
  sleep deadlines (→ GIL ping-pong, >100× slowdown) and join-with-GIL
  deadlock (~1 in 3 runs hung; 10/10 after the fix). Result: dormancy is
  byte-identical and now a verify.yml gate; overhead measured at ≈0% for
  both flags dormant and for the active flamegraph (99 Hz), ≈10× for the
  active trace on a function-dense workload (≈0% on arithmetic-dense —
  event-based, per TRACING.md §6). A0 signed off 99 Hz, default `C:`
  slices, and the env names.
  (3) **Real-world performance harness (Phase 0 of the measurement plan;
  A0 decisions: workload set as proposed; PR timing smoke ON for trend
  tracking; the published home is this file — no separate PERF.md).**
  `verify/perf.py` (registry: 6 smoke + 4 nightly workloads, three classes,
  pin hash) + `verify/perf/workloads/` (7 new deterministic programs) +
  `verify/perf_run.py` (1 warmup + 7 timed runs per side, median/p25–p75,
  wall clock around the whole process, same pinned env both sides, I5
  oracle, per-workload trace + flamegraph artifacts, MISMATCH cross-check)
  + `verify/perf_compare.py` (comparability keyed on pin hash + oracle
  version + flags; drift beyond ±15% is a warning, not a gate, until
  variance is characterised — now done: `--variance` gates on a
  per-workload regression (see the 2026-11-28 variance entry). First record committed as
  `verify/perf/baseline.json` (2026-11-08, local box, sysroot 3.14.7,
  `-O2`): numeric 1.33–1.34×, pure-python 1.10–1.15×, c-bound 0.98× — the
  class shape the 2026-10-02 speed section predicted. Two-run variance
  measured the same day: absolute seconds up to +49%, speedups within
  ±5% — the speedup is the trend quantity. CI: verify.yml runs the smoke
  set on every push after the gate (hard-fails only on harness errors:
  workload failure or incomparable records); metric.yml gets a nightly
  `perf` job (full set, same build class: pgo off, `-O2`). One bug found
  and fixed on the first `make perf` run: an argparse `append` list
  default silently doubled `-O2`, which the comparability key correctly
  refused — the harness working as designed.
- 2026-11-07: pre-MVP blocker pass (B1–B6), all measured:
  (1) **B1 decided — `test_external_inspection.py` accepted as a design
  delta.** Root cause: its `test_self_trace` runs `RemoteUnwinder(os.getpid())`,
  which scans `/proc/<pid>/maps` for a `PyRuntime` section; a Tier-1 binary
  statically links libpython, so the section does not exist (reproduced
  locally: `RuntimeError: Failed to find the PyRuntime section`, exit 1 vs
  0, other 8 tests pass). Same defect class as the already-accepted
  `test_sys` `remote_exec`-on-self delta (2026-10-31). No code change.
  (2) **B2 decided — `test_runpy.py` accepted and documented.** It is the
  *oracle* that does not finish within the 600s longrunning budget on the
  4-core runner (baseline record: `oracle_timed_out`, subject exit 0).
  I5a: a statement about the limit, never a pyc fault; still counted against
  the rate.
  (3) **B3 — `test_signal.py` added to the longrunning group**
  (`verify/longrunning.py`). Its ITIMER/signal tests are wall-clock bound:
  ~67s under CPython and ~66s under pyc on this 32-core box (measured
  2026-11-07, both exit 0, `OK (skipped=4)`), which straddles the 30s + 60s
  budget on the 4-core runner. Not a hang.
  (4) **B4 — the I6 ceiling is now stated.** Of the 14 non-clean files
  (13 that fail the pass rate, plus `test_frame` which passes the rate but
  is non-clean on a `STDERR_DIFFERS`-only diff): 2 are the accepted
  static-libpython inspection deltas (above, plus `test_sys`, both
  `EXIT_DIFFERS`); 1 is an oracle-side timeout (test_runpy — the *oracle*
  does not finish within the 600 s longrunning budget while the subject
  exits 0); 1 is a measurement-line `STDOUT_DIFFERS` that is the one
  possible real divergence (test_signal, wall-clock bound, added to the
  longrunning group in (3)); and 9 are `ORACLE_UNSTABLE` programs that
  print a coin flip — pids, ports, unseeded `random`, temp paths, thread
  order (`test_fork1`, `test_imaplib`, `test_pty`, `test_socketserver`,
  `test_sort`, `test_ssl`, `test_thread`, `test_threading`,
  `test_zipimport_support`). I5a counts those against the rate on purpose;
  they cannot be compiler-fixed without violating the contract, so the
  published number has a ceiling below 100%.
  (5) **B5 verified — release publishing is healthy.** `pack-pyc` and
  `metric` nightlies green four consecutive days (2026-11-04…07) and both
  assets re-uploaded 2026-11-07 (`pyc-linux-x86_64.tar.xz` 626 KB,
  `cp314-3.14.7-tier1-x86_64.tar.xz` 84 MB). The S5 "publish step failing"
  note is closed.
  (6) **B6 — the M4 wheel milestone is provable locally.** A numpy-carrying
  copy of the sysroot now lives at
  `$HOME/opt/py-sysroots/cp314-3.14.7-tier1-numpy` (numpy 2.5.4; the primary
  sysroot stays pristine; the copy's `pyc-sysroot.json` paths are rewritten
  and the copied interpreter resolves its own prefix). Measured:
  `numpy.arange(10).sum()` compiles against that sysroot, the Tier-1 binary
  prints 45 = oracle, `ldd` shows no libpython dependency. Note for future
  readers: run the sysroot's python with a scrubbed `LD_LIBRARY_PATH` —
  this shell's 3.14.5 libpython on the path outranks the sysroot's RUNPATH,
  and even the *primary* sysroot fails `import array` under it (the harness
  `child_env()` already strips it; the gates were never affected).
  (7) **M6 contract gated:** `check_diagnostics.py` now runs in
  `verify.yml` static checks (DIAGNOSED on HEAD before wiring): a refused
  compile must name file:line:col and the kind, and the checker proves it
  can fail.
  (8) **`compiler/Makefile` no longer reads a directory as "up to date":**
  `/tmp/pyc_lower` was a stale empty directory, `make` reported "Nothing to
  be done", and a gate would have run on a no-op build. A directory at
  `$(OUT)` is removed and the binary rebuilt when missing or stale.
  (9) **Local I6 re-records must match CI's interpreter set.** The first
  2026-11-07 metric run scored `test_xpickle` `EXIT_DIFFERS`: its
  backwards-compat workers resolve every versioned CPython on PATH, and
  this box carries a uv-managed 3.11 that lacks the pyc-only
  `__pyc_eval__` builtin — the same pre-existing delta recorded 2026-11-01,
  which `metric.yml` removes with its "Match the baseline's interpreter set"
  step so the nightly scores the suite the baseline saw. A baseline
  recorded under a polluted PATH would make CI report noise every morning.
  The re-record therefore ran under a shadow PATH with versioned pythons
  hidden (CI rule: keep `python3`, `python3.14`, drop the rest). Follow-up
  (not done here, A5 contract change on its own review): pin the same
  interpreter set inside `child_env()` so every local run is CI-comparable
  without a workflow step.
  (10) **`test_signal.py` re-classified: a measurement-value line, not a
  silent wrong answer.** Under the 600s budget it finishes (both sides,
  `OK (skipped=4)`), but in script mode `support.verbose` defaults to 1
  (`test/support/__init__.py:189` — regrtest sets it to 0), so the test
  always prints `detected median itimer() resolution: %.6f s.` — a runtime
  JITTER MEASUREMENT (20 samples of a 1 µs `setitimer`, median of gaps),
  not a computed answer. In the 2026-11-07 metric run the two oracle
  samples happened to agree (0.000013 s) while the subject, run at a
  different load point, printed 0.000016 s — so the per-run I5a "earned"
  rule did not fire and the mechanical I1 rule (exit 0 + `STDOUT_DIFFERS`)
  flagged it as a new silent wrong answer. Discriminating experiment
  (I9): an exact replica of `measure_itimer_resolution` run 10× per side
  sequentially and 32× per side at 8-way concurrency — CPython and pyc
  produced indistinguishable distributions on every pass (seq: 8×0.000012
  + 2×0.000013 each; 8-way: 31×0.000013 + 1×0.000014 each). No systematic
  pyc offset. The value has no stable ground truth (same family as the
  other coin-flips); whether a run reports it as `ORACLE_UNSTABLE` or
  `STDOUT_DIFFERS` depends on whether the oracle's two samples straddle a
  load shift. It is recorded in the re-baseline as a known case: the
  comparator's I1 rule exempts cases already baselined as exit 0 +
  `STDOUT_DIFFERS` ("a recorded defect, not a regression"), so future
  runs are stable under either flag shape.
  (11) **Driver renamed `pycc` → `pyc` (A0 sign-off, the project owner,
  2026-11-07).** Not a contract change: INTERFACES.md §5 has always
  specified `pyc <source.py> [-o OUT]` — the implementation had drifted to
  `pycc`. The in-tree driver is `compiler/tools/pyc`, the installed name is
  `bin/pyc`; error prefixes, tool flags (`--pyc`), and every doc/CI/script
  reference now use the contract name. INTERFACES bumped to v1.2 to record
  the sign-off (changelog: no contract changed). Measured after the rename:
  `make -C verify fast` 865/865, `make -C verify verify` 887/887 gate OK,
  `install-pyc.sh` prefix runs `bin/pyc` with no env. `find_pyc()` in
  `measure_run.py` now also resolves the driver relative to the repo root,
  so `make -C verify fast` no longer depends on the caller's cwd.
  (12) **Driver and backend consolidated into ONE C++ binary (A0-directed,
  2026-11-07).** The former bash `compiler/tools/pyc` script plus the separate
  `pyc_lower` binary are now a single `pyc` executable (`compiler/src/driver.cpp`
  links the lowering core, called in-process via `pyc::lower_envelope` — it is
  no longer a process the driver must find and launch). Only the parse (target
  interpreter, VERSION_TARGETING (b)) and the final clang link (CHARTER toolchain
  pin) remain subprocesses; the lowering was the part that was a second binary
  for no architectural reason. `make -C compiler` builds
  `compiler/tools/pyc` (where the script lived); `install-pyc.sh` now installs a
  single `bin/pyc` (no `bin/pyc_lower`); `PYC_LOWER` is gone. The binary keeps an
  internal `pyc --lower [ENVELOPE|-]` door (the old `pyc_lower` CLI) so the
  IR-level checks drive the lowering directly. §5 CLI unchanged; INTERFACES
  v1.3. Measured on this tree: `make -C verify fast` 865/865, `make -C verify
  verify` 887/887 gate OK, `check_ir_wellformed` 77 well-formed / 0 malformed,
  `install-pyc.sh` prefix runs `bin/pyc` with no env. (Separate, pre-existing:
  `coverage.py`'s self-check now finds none of its 7 hardcoded probe constructs
  refused — the compiler covers all of them — so it cannot build a probe; it is
  a local dev tool, not a CI gate. Needs a new still-refused candidate or
  retirement.)
  I6 re-recorded with (3) and (9) in effect: **376/389 (96.66%)**,
  `compiler/baseline-libtest.json` updated (see the header row).
- 2026-11-02: inline sync-comprehension loop vars into the enclosing
  function's locals (MVP item 1B). CPython 3.12+ inlines sync
  comprehensions (PEP 709): the loop target is a fast local of the
  enclosing function (it shows in co_varnames but is not name-bound, so a
  later `i` is a NameError and the slot is left NULL -- which is what makes
  the debugger's unbound-locals warning count it). pyc lowered the comp as a
  separate function, so the enclosing function's local set was missing the
  loop var; the lowered layout diverged from the parse-oracle code object's
  co_varnames, layout_ok failed, and the function fell back to the eval stub
  (a synthetic code object) instead of adopting the real one. Bind the sync
  comp's loop target in the enclosing scope during scope collection (the
  walrus walk already descends into comps; generator expressions are left
  alone -- they are their own frame). Now a comp-bearing function's layout
  matches the oracle and it adopts the real inlined code object. Measured:
  the comp functions' code objects now match the oracle byte-for-byte (list/
  dict/set comp 46/50/48 units vs the old 220/254-unit stubs); test_trace
  27/27 (was failing test_trace_list_comprehension) and JumpTestCase 99/99
  (was failing test_jump_backward_over_listcomp_v2); full test_sys_settrace
  448/448. Comp values differential-identical across list/dict/set/multi-gen/
  nested/free-var/tuple-target forms. fast 865/865, verify 887/887.
- 2026-11-02: debugger line jumps in eval-stub frames (MVP item 2). A
  function that carries location slots is a pyc stub; the 3.14 `f_lineno`
  setter validates a jump with `mark_stacks`, which does not propagate
  reachability past `RETURN_VALUE`. The old stub put `RETURN_VALUE` at unit 7,
  before the location slots (8+slot), so every slot was statically
  unreachable and every debugger line jump failed with "can't jump from
  unreachable code". Two changes:
  (1) The slot-bearing stub (`kEvalCodeSlots`) is now an 11-unit header
  (`kStubHeaderUnits`, support.hpp) ending in `LOAD_CONST <falsy>` ;
  `POP_JUMP_IF_TRUE` over the slots ; `RETURN_VALUE`. The constant is `None`
  (falsy), so at runtime the jump is never taken and ceval falls straight
  through to the return without executing the slots -- the stub fires no line
  events of its own (a precise line-counting tracer sees only the impl's).
  But `mark_stacks` follows the jump EDGE, so the slots stay reachable and the
  setter accepts the jump. The parking convention moves from 8+slot to
  `kStubHeaderUnits`+slot (frame.cpp), and the linetable splits the 11-unit
  header into two entries (8+3) to stay inside the 3-bit length field.
  (2) codegen: a block reached only through an error edge is an exception pad;
  landing a jump there raises and early-returns. Straight-line code is one
  block, so a statement's line sat mid-block and could only be "claimed" by
  its own pad, which stole the line. Exclude pads from jump-target candidacy.
  Measured: `JumpTestCase` 96/99 -> 98/99 (fixes `test_jump_forward_over_
  listcomp` 2->3 and `test_jump_backward_over_listcomp` 3->1); full
  `test_sys_settrace` 445/448 -> 447/448 (oracle 448/448). The one remaining,
  `test_jump_backward_over_listcomp_v2` (8->2), needs 1B: CPython inlines the
  sync listcomp so its loop var is an enclosing local (NULL at the jump -> the
  "assigning None to N unbound locals" warning) and the jump has real bytecode
  to redirect onto; pyc models the comp as a separate frame, so neither holds.
  fast 865/865, verify 887/887.
- 2026-11-01: `test_sys_settrace` loop/finally/break tail worked to
  completion. Unique failing cases 228 -> 118, each group root-caused and
  oracle-differenced:
  (1) Post-unwind completion and finally bookkeeping branched and built
  pending-value `ConstNull`s stamped at the `try:`/`finally:` header line,
  so the header re-fired after the guarded region completed (an extra LINE
  after an `else` body; the implicit return reporting the header line).
  Line-0 bookkeeping locations: no location update, `lasti` stays where the
  real code left it.
  (2) After a `break` out of a NESTED loop, `rejoin_outer_live` re-`IntLoad`s
  the live i64s in the loop's after-exit block, stamped at the loop header
  line -- the header re-fired after the break (CPython's break jumps past
  the condition and never re-fires it). Line-0 location; the real line stays
  on the unbound-error pad.
  (3) CPython fires the `except:` line while INSPECTING each handler (the
  clause's `LOAD_GLOBAL` + `CHECK_EXC_MATCH` sit on the except line), for
  every handler it inspects -- matched or not. pyc ran the dispatch on the
  try line and fired the except line only in a matched handler's body, so an
  inner non-matching handler's line was missing when the exception unwound
  outward. Fire it at the start of each handler's dispatch; the match logic,
  body-entry bookkeeping and the branch run on the except line.
  (4) When an exception unwinds into a `with`'s `__exit__`, CPython takes the
  exception out of the raised state and fires the `with` line before the
  `__exit__` call. pyc called `__exit__` with the exception still in flight,
  and a LINE event never fires while an exception is set (the CPython
  invariant that keeps the user trace function from running with the
  program's exception set). `pyc_rt_exit_exc` now takes the with line, takes
  the exception out, fires the line (new `pyc_rt_fire_line`: a line event
  resolved from the source coordinates alone, no compiler-assigned slot) and
  calls `__exit__`; a raising line-event callback routes through the same
  error path as a raising `__exit__`.
  The remaining 118 are all outside the tail's scope: `TraceOpcodesTestCase`
  56 (opcode events need the synthetic code object to expose real opcodes),
  `JumpTestCase` 50 (debugger line jumps across desugared constructs), and
  12 class-creation cases -- pyc lowers the class body inline in the
  enclosing function, so there is no class-body frame and no class-body
  call/line/return events (the same fundamental gap as the first two).
- 2026-10-31: `test_sys_settrace` event-stream gaps, two sub-fixes.
  (1) The legacy `'exception'` trace event: CPython fires it once per frame
  in the propagation chain (a fresh `raise`, a failing op, or the moment one
  arrives from a callee) and NOT on a bare re-raise (RERAISE has no legacy
  mapping) or the for-loop's normal StopIteration. The firing rule collapses
  onto the pad's `add_tb` flag — a pad adds a traceback entry iff an
  exception is thrown in this frame, which is exactly where the event fires.
  New `FireException` IR op at the entry of every throwing pad; runtime
  `pyc_rt_trace_exception` reports the in-flight `(type, value, tb)`.
  (2) The `try:` header LINE event: CPython emits a NOP at the header so the
  header line fires in order before the body; pyc lowered the body directly,
  so the header line fired late and out of order. New `SetLine` op (a
  standalone location update = CPython's NOP) emitted at the try header.
  Oracle-verified across nested propagation, same-frame catch, re-raise,
  `raise X from Y`, generator StopIteration, and failing subscript/attr/binary/
  name. `test_sys_settrace` 113 -> 107 unique failing, zero new; fast gate
  865/865, verify 887/887. File-level `Lib/test` neutral (the settrace row was
  already failing), so I6 stays **369/389**.
- 2026-11-01: (c) `test_tracemalloc.test_no_incomplete_frames` **fixed**
  (was a known delta). Root cause: CPython's `MAKE_CELL` sits BEFORE `RESUME`
  (frame "incomplete", `instr_ptr < firsttraceable`), so tracemalloc's
  `_PyFrame_GetFirstComplete` skips it; pyc's synthetic code object has RESUME
  at offset 0 (`_co_firsttraceable == 0`), so a pyc frame is never incomplete
  and tracemalloc recorded an extra frame (the def line). Fix: `pyc_rt_cell_new`
  allocates the cell while the current frame's `owner` is
  `FRAME_OWNED_BY_INTERPRETER` (the first branch of `_PyFrame_IsIncomplete`),
  restored immediately. `test_tracemalloc` 50/51 -> 51/51.
- 2026-10-31 known delta, root-caused and decided (not a regression):
  (d) `test_sys`
  `test_remote_exec_with_self_process` — `sys.remote_exec` on the *self*
  process needs a `*python*` section in `/proc/pid/maps`; pyc statically links
  libpython (deliberate Tier-1 self-contained binary) so there is none.
  Decision: accept the delta; linking shared libpython would break the
  self-contained design for one niche remote-debugging test. Child-process
  `remote_exec` tests pass (the child is the sysroot CPython).
- 2026-10-31: debugger line-jump redirects (a trace callback sets
  `frame.f_lineno`). A per-function jump table lands on the reported
  line's block; target selection is the exact all-or-nothing test (a use
  kills every candidate iff the reverse natural reach from its use block,
  with its def block removed, holds a target) — test_io lower 245s -> 0.9s.
  The location update gets its own `loc_err` edge (separate from
  `on_error`), and the runtime stays silent while an exception is in
  flight. `test_traceback` passes, so I6 moves 368 -> 369/389. The jump
  checks and `loc_err` pads make the generated module ~4.6x larger; `pyc`
  now skips LTO at `-O0` (nothing to inline when unoptimised), taking the
  test_io final link 108s -> 9s and clearing the metric gate's compile
  timeouts (`DID_NOT_COMPILE` back to 0).
- 2026-10-28 blocker pass (B1–B8), all measured: B1 mangled
  kwonly-default keys (`TypeError` on a defaulted kwarg fixed, probe
  `mangled_kwonly_defaults.py`); B2 build/pack/install now refuse a
  sysroot whose interpreter does not match its manifest (the published
  3.14.5-in-a-3.14.7-manifest release); B3 `LD_LIBRARY_PATH` scrubbed
  from every oracle spawn (the gate now measures the right CPython
  from a polluted shell); B4 deploy: stdlib search is verified per
  candidate and a miss names what it searched; B5 C-trace contract
  (`c_traceobj` argument, callee `co_firstlineno` on CALL, quiet line
  updates) — `test_sys_settrace` no longer segfaults; B7 the line-event
  stream for desugared loops (runtime fire rule, back-edge force-fire on
  same-line jumps, for/while re-stamping, quiet cell prologue) —
  `loop_line_events.py` is byte-identical to the oracle and `test_trace.py`
  passes; B6 the
  Tier-1 verify probe pins `PYTHONHOME` (it used to measure the host's
  stdlib on hosts that ship python3.14); B8 nightly leak bar (cp314d
  sysroot, workloads flat, negative control leaks +1/iter). Gates on
  this tree: 887/887 language, 368/389 `Lib/test`, no regressions.
- The location-slot commit is `adc0c4e`. The language-only
  fast gate on that tree was 860/860 impactful, 858 byte-identical,
  547s. The two stderr-only rows were `case_208.py` and `case_209.py`.
- M5 was held at **355/389** until `make -C verify metric`; that ran
  2026-10-29 and the row is now 368/389. Do not edit
  `compiler/baseline-libtest.json` by hand. A local 389-file run on
  intermediate commit `17270a0` printed 358/389 and was never this row:
  it predates the slot cache, and it was not adopted. Script runs
  named in [CORRECTNESS.md](CORRECTNESS.md) are not this row either.
- `pack-pyc.yml` and `metric.yml` were adjusted in `249eb81`, which is
  on `origin/devel`. Whether a scheduled run has since finished is not
  claimed here.
- `sysroot.yml` has been succeeding. `verify.yml` is the push gate.

**Next (MVP completeness)**

1. I6 re-run 2026-10-29: **368/389 (94.60%)**, adopted as
   `compiler/baseline-libtest.json`; the 2026-09-26 355/389 record is
   superseded. The unpublished `17270a0` run was never a substitute for
   this. **B2 done 2026-11-01.** The stale asset on the
   `sysroot-cp314-linux-x86_64` release was a **3.14.4** in a 3.14.7 box
   (84MB, uploaded 2026-10-31). It was deleted and replaced with a fresh
   pack of the genuine 3.14.7 sysroot (39.6MB, engine banner
   `3.14.7 (main, Oct 28 2026, 10:24:26)`), re-verified by downloading the
   published asset and running its launcher under `env -i`. Release notes
   corrected to `glibc 2.43`. Gotcha that masked the truth locally: this
   shell exports `LD_LIBRARY_PATH=/home/joe/local/lib` (a 3.14.5
   `libpython3.14.so.1.0`); the prefix launcher uses `RUNPATH`, which the
   loader ranks *below* `LD_LIBRARY_PATH`, so any direct `python3.14 -VV`
   in that shell reports 3.14.5. The gates are unaffected — `child_env()`
   strips `LD_LIBRARY_PATH` — so every measurement here has been against
   the real 3.14.7. The B2 pack guard (refuse a sysroot whose interpreter
   does not match its manifest) will not let the mismatch happen again.
2. ~~Dump the remaining `EXIT_DIFFERS` before adding syntax.~~
   **Done (2026-11-07).** The named cluster (stub `co_code` / `co_consts` /
   linetable — `test_dis`, `test_compile`, `test_peepholer`,
   `test_opcache` — plus `test_sys_settrace`) is closed: all pass in the
   375/389 baseline (`f3ff9e6`). The two remaining `EXIT_DIFFERS` files
   are root-caused and decided, not open: `test_sys` (accepted 2026-10-31)
   and `test_external_inspection` (accepted 2026-11-07, same class).
   The `test_dis` sub-item below is closed history.

    - `test_dis` dis-rendering gap — **closed** (passes in the 375/389
      baseline; see the 2026-11-07 entry above). It was 16
      failures on `be1b7f3` (sysroot 3.14.7, 2026-10-05). The co_firstline
      stub fix `3c03bff` (in `lower.cpp`) resolves the 6
      `disassemble_*` stub cases (`test_disassemble_class`/`_method`/
      `_static_method` × `DisTests`+`DisWithFileTests`) and leaves **10**.
      All 10 are `dis` *output* — runtime bytes MATCH CPython; none is a
      wrong value. Three rendering groups: (a) `tricky` in
      `test_info`/`test_code_info`/`test_show_code` — pyc emits
      `NESTED`/`0x1000000` on the `Flags` line and lists cells per-name
      where CPython groups them `[abedfxyz]`; (b) quickened/specialized
      opcodes in the ×2 `test_loop_quicken`, ×2
      `test_loop_with_conditional_at_end_is_quickened`, ×2
      `test_super_instructions` — pyc's baseline bytecode prints `RESUME`
      where CPython quickened bytecode prints `RESUME_CHECK` (and
      `FOR_ITER` vs `FOR_ITER_RANGE`, `JUMP_BACKWARD_NO_JIT`,
      `LOAD_GLOBAL` vs `LOAD_GLOBAL_MODULE`, `CALL` vs `CALL_PY_GENERAL`,
      `LOAD_CONST` vs `LOAD_CONST_MORTAL`); (c) `test_nested` differs only
      in the embedded code-object pointer (cross-process address, not an
      opcode). These are `dis`/`disasm` rendering gaps, not silent wrong
      answers (I1). Bound the count with an I6 run before/after.
3. M6: a refusal names the construct, the line, and the reason.
   **Gated 2026-11-07** — `check_diagnostics.py` runs in `verify.yml`
   static checks and fails the PR gate on a bare `exit 1` (it proved
   DIAGNOSED on HEAD before wiring).

**Speed, measured 2026-10-02** (`adc0c4e`, sysroot 3.14.7, all exit 0).
`-O2` is the generated IR only; the runtime is already `-O2`.

| Test | CPython | `-O0` | `-O2` |
|---|---:|---:|---:|
| `test_buffer.py` | 6.61s | 14.81s | 14.23s |
| `test_decimal.py` | 8.91s | 18.42s | 17.96s |
| `test_long.py` | 2.32s | 2.65s | 2.68s |
| `test_unicodedata.py` | 25.28s | 40.37s | 38.62s |

`-O2` saved a few percent. The cycles are in libpython calls the native
body makes, plus work the eval loop does not do as its own call.
`pyc_rt_set_lasti` is still the hottest symbol on `test_unicodedata.py`
(9.3%): each source line stores `instr_ptr`, and the slot array only
removed the hash. The interpreter is still 6–12% (stubs). Attribute
load is `PyObject_GetAttr`, so a method call allocates a temporary and
then vectorcalls it. On these four files the C work (Unicode, buffer,
decimal, long arithmetic) is the program. Removing the eval loop
entirely would beat CPython by a small factor. A 5–10× figure needs
different programs: pure Python, values kept in SSA between calls, and
method calls that do not allocate.

**Later (v1 / CHARTER §4)**

I8 two targets from one binary; unittest-driven metric; native
generators; Tier 2; unboxing remainder. Column carets for an adopted
code object come from `pyc_rt_set_lasti`. Star-as-annotation,
`PyFunction`, and `__annotate__` have landed (see P1 above).

## Workstream S — stop requiring a local CPython *build*

Two different things. Do not mix them.

**(a) Output binaries link static libpython (Tier 1).** Settled (CHARTER §2,
I7). Wheels need it. **Do not drop.**

**(b) Developers/CI must compile a purpose-built 3.14.7 sysroot**
(`tools/build-python-sysroot.sh`, default
`$HOME/opt/py-sysroots/cp314-3.14.7-tier1`). This is **not** implied by (a).
It is onboarding and CI friction.

Four Pythons are conflated today:

| | Role | Need Python headers in `pyc`? |
|---|---|---|
| A | Host: run `pyc_parse` (subprocess) | **No.** `pyc` is plain clang++ (links no libpython). |
| B | Target: headers + `libpython.a` to **link the user's program** | Yes, including `internal/pycore_*.h` for C1b (`frame.cpp`). |
| C | Oracle: I5 differential tests | Same interpreter as B. |
| D | Purpose-built Tier-1 vs stock distro | Distro 3.12 cannot do B/C/I7. |

Parse already uses the target interpreter (VERSION_TARGETING option (b)).
S1: `pyc` reads `pyc-sysroot.json` when present and does not hardcode
`python3.14`. `--python=X.Y` as a second artifact is S5.

**What cannot be removed:** libpython in every output; internal headers for
C1b; same CPython for parse + link + I5 when claiming correctness; wheel
ABI = sysroot ABI; stdlib next to that libpython at run time.

**Rejected:** stock distro `libpython` for linking; parse-3.12 / link-3.14;
an independent runtime.

| Phase | What | Unlocks |
|---|---|---|
| S0 done | Document (a)≠(b). | Honest onboarding |
| S1 done | `pyc` reads `pyc-sysroot.json`; `--python-sysroot`; no hardcoded `python3.14` | I8 locally |
| S2 done | `sysroot.yml` publishes `sysroot-cp314-linux-x86_64`. `build-python-sysroot.sh` remains the producer. The nightly has been succeeding. | Developers do not compile CPython |
| S3 done | `pyc` searches beside itself (`sysroot/`, `../sysroot`). `setup-machine.sh --beside`. `PyConfig.home` is set from the prefix. | Download ≠ `$HOME/opt/...` |
| S4 done | `pyc --fetch-sysroot` / `PYC_FETCH=1`. A missing sysroot is exit 2. Verify still requires `--sysroot` / `--oracle`. | No local CPython install to compile a program |
| S5 done | `install-pyc.sh` prefix: `bin/pyc`, `lib/pyc/`, `sysroots/<abi>-<ver>-tier1/`. `--python=X.Y` selects a tree; a missing version is exit 2. One 3.14 artifact is enough. `pack-pyc.sh` writes the compiler tarball. The nightly publish step is green — verified 2026-11-07: four consecutive successful runs and both release assets re-uploaded (the earlier "failing after a successful pack" note is closed). | VERSION_TARGETING as shipped |

S2 is what removes “build this specific Python on your machine,” and
the sysroot release is the one that has been publishing. S4 is when the
compiler user no longer needs a local copy. S5 is the prefix. A
contributor changing A2 still rebuilds the sysroot when headers change.

## Doc debt (do not confuse with compiler bugs)

Still historical, not a description of the current tree:
`compiler/README.md` totality figures are the 2026-08-22
round-trip and its "still refused" list is the 2026-08-23 state (both now
carry correction notes; the live numbers are in this file's "Measured
now" table). Trust `pyc` and `verify/` over those sentences. CHARTER
product rules still need explicit sign-off; a factual correction is not
a rule change.

Cleared 2026-11-07: the INTERFACES.md naming debt is resolved — the driver
was renamed `pycc` → `pyc` (A0 sign-off given 2026-11-07; INTERFACES v1.2,
no contract change: §5 has always specified `pyc`, the implementation had
drifted). VERSION_TARGETING.md already names the live Tier-1
sysroot (the `/home/joe/local` reference is dated 2026-08-22); the
STATUS "Next (MVP completeness)" EXIT_DIFFERS/test_dis items are marked
done/closed; compiler/README's refusal list is corrected; UNBOXING.md's
"Steps 1–3 landed" header now reads all sixteen. The language-gate
figure those notes cite is the baseline file named at the top of this
file. `NOTES.md`, `next_steps.md`, `FUSION_UNBOXING.md`,
`REGION_FOCUS_DRAFT.md`, and `PIP_AND_ENVIRONMENT.md` were removed
2026-12-03: each one still described work the tree had already landed
or rejected. The decisions that still bind are in
`FUSION_RUNTIME_FINDING.md` and `TRACING.md`.
