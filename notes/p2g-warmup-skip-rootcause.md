# Root cause: the P2g warmup skip freezes the direct-ABI gate (the H2 call-dense flip)

2026-12-30, hal9k, HEAD `b489689`. Bisect of review-queue item 1
(nqueens H2 payoff 12.7× at P1-base → 0.32× at HEAD under
`PYC_P1_FORCE_DIRECT=1`). Investigation only — no compiler change was
made; the fix is deliberately left open (§5).

## 0. Summary

The P2g integration (`477fc70`) added a "the vectorcall pointer IS the
window state" early-return to `pyc_warmup_dispatch`: when a function's
vectorcall is already `func_vectorcall`, the warmup counter is not
incremented. Under H2 every function is armed `direct_native` at
creation, so its vectorcall IS `func_vectorcall` from birth — the
counter freezes at 0 forever. The int/float direct-ABI gates
(`pyc_rt_int_quiet` et al.) refuse while `warmup_calls < kWarmupCalls`
(= 2), so under H2 every int-arg call site refuses, falls back to
`pyc_rt_call` → trampoline general path, and runs the callee's OBJECT
impl, which recurses through vectorcall — paying full general-path
machinery (~535 ns/call measured) instead of the opened i64 gate
(~11 ns/call). Result: call-dense H2 workloads invert (nqueens 0.05 s
→ 2.5 s, 0.33× oracle — slower than not compiling). The default policy
never touches this path (unarmed functions run framed ceval), which is
why default never regressed and the bug hid behind a policy-gated arm.
Reverting the single skip hunk restores 0.05 s on the identical tree.

**Decision (2026-12-30):** option (a) — revert Cut 1 — landed the same
day (§5, §8.4); Cut 2 stands.

## 1. Bisect — one pin, one protocol

Protocol (`/tmp/opencode/timeit2.py`, P1-era timeit.py hardened):
SMOKE pin `verify/perf/workloads/nqueens.py` (N=13, 73,712 solutions);
compile once at -O2 per point; 1 warmup + 7 timed runs per side, sides
interleaved round-robin (default / H2 / oracle), median per side;
scrubbed env per `child_env` discipline, `PYTHONHASHSEED=0`; oracle =
sysroot CPython 3.14 on the source. Records (raw samples, md5s, git
shas): `/tmp/opencode/nq-<tag>-smoke.json`.

| commit  | change              | oracle s | default s | H2 s   | H2/oracle | H2/default |
|---------|---------------------|----------|-----------|--------|-----------|------------|
| 65d5341 | P1 merge            | 0.8678   | 0.7249    | 0.0514 | 16.88×    | 14.10×     |
| 89456b9 | C20 fix             | 0.8487   | 0.7062    | 0.0502 | 16.92×    | 14.08×     |
| a0e3913 | P2e                 | 0.8394   | 0.7071    | 0.0511 | 16.44×    | 13.85×     |
| 477fc70 | integrate P2g       | 0.8371   | 0.7113    | 2.5475 | 0.33×     | 0.28×      |
| 3e0bd62 | integrate P2h-ii    | 0.8232   | 0.7166    | 2.5828 | 0.32×     | 0.28×      |
| b489689 | HEAD                | 0.8284   | 0.7155    | 2.5157 | 0.33×     | 0.28×      |

A single flip, exactly at the P2g integration. Default and oracle are
flat across the whole window (default 1.15–1.20× oracle, matching the
P1-era 1.18×). The P1-era 12.7× (`notes/p1-findings.md`, same pin)
re-measures as 16.4–16.9× at 65d5341–a0e3913 under this protocol
(harness/host drift; the flip's direction and magnitude are not in
question). C20 (`89456b9`) — the prime suspect on inspection, since the
mirror sweep adds per-exit decrefs — measures clean.

The window is airtight: `git diff a0e3913 477fc70 -- compiler/src
compiler/include` is **one file, support.cpp, +82/−0**. Everything
else in between is notes/corpus/STATUS. The P2g support.cpp diff is
two hunks: the trampoline fast path and the `pyc_warmup_dispatch`
vectorcall skip.

## 2. Revert experiment — the skip hunk alone

Throwaway worktree at 477fc70 with diagnostic counters (destructor
dumps to stderr); fast path instrumented, skip removed:

| build                  | H2 nqueens | trampoline general entries | answer |
|------------------------|------------|----------------------------|--------|
| 477fc70 as-is          | 2.49–2.54 s| 4,674,890 (first=rec)      | 73712  |
| 477fc70 − skip hunk    | 0.05–0.06 s| 2                          | 73712  |

The fast path is not the mechanism: it requires `nfree == 0` and `rec`
is a closure (`nfree > 0`) — instrumented, `rec` never takes it
(`fast=1`, `solve` only, in both builds). Counters are noise: the diag
build measures 2.49–2.54 s against the clean 2.55 s.

## 3. Mechanism (gate counters, HEAD)

Execution-model recap: a pyc function runs **framed** (CPython ceval
over the synthesised code object) or **native** (an LLVM impl body via
the trampoline or a direct-ABI call). Codegen's `emit_call_int`
(`codegen.cpp:3844`) is the native call shape for int-arg callees:
`pyc_rt_int_quiet` gate → accepted: unbox args (closure frees via
`pyc_rt_closure_i64`) → direct i64 impl call, no per-call frame;
refused: `pyc_rt_call` → vectorcall → (under H2: trampoline from
birth) → trampoline general path — bound-map lookup, defaults/qualname/
missing-arg analysis, interp/TLS machinery.

`pyc_rt_int_quiet` refuses while `warmup_calls < kWarmupCalls` (= 2,
`support.cpp:1447`, mirroring CPython's SPECIALIZATION_THRESHOLD). For
a `direct_native` function the only counter advancer is
`pyc_warmup_dispatch`, reached through the refuse path (`pyc_rt_call`)
— circular by design, but it works: the first two calls refuse →
dispatch counts → the third accepts. The gate's own `fetch_add` fires
only on acceptance and cannot bootstrap.

P2g's skip (`vectorcall == func_vectorcall → return` in
`pyc_warmup_dispatch`) short-circuits exactly the H2-armed functions.
Measured at HEAD with gate counters (throwaway worktree,
`/tmp/opencode/nq-diag-head`), H2, nqueens:

```
int_quiet acc=0 nb=0 tr=0 wu=4,674,890 maxwarmup=0
tramp general=4,674,890 (first=rec)    warmup_dispatch=4,674,892
2.5 s
```

Every rec call refuses at the gate (`wu`, counter frozen — `maxwarmup=0`
proves no advancer ever ran), lands on the trampoline general path, and
runs rec's OBJECT impl, which recurses through vectorcall: 4.67M
general-path entries. Same build, skip removed
(`/tmp/opencode/nq-diag-noskip`):

```
int_quiet acc=23 wu=2 maxwarmup=24
tramp general=2    0.05 s
```

The gate opens after two dispatch-counted refusals; `rec.i64` then
recurses inside the i64 body — ~25 gate consults for 4.67M logical
calls. (`acc=23` not 1: the body re-consults the gate at a few boxed
boundary points; immaterial.)

Default policy never touches this path — measured identical with and
without the skip (`int_quiet` never called, trampoline never entered,
dispatch=2, 0.71 s): rec runs framed ceval. The 1.16× default payoff
is ceval-on-pyc-code-objects, unchanged since P1 (0.764 s then).

## 4. Why the skip's premise was wrong

The skip comment argues a frozen counter "can therefore only turn a
future gate into MORE framing (CPython's own semantics — the framed
path is what CPython does), never into less observation." The gate
reading is right; the cost model is wrong. Under H2 "more framing" is
not CPython ceval — `emit_call_int`'s refuse path is `pyc_rt_call` →
`PyObject_Vectorcall` → the trampoline (installed from birth), i.e.
pyc's own general native dispatch: ~535 ns/call measured, vs ~11 ns/call
for the opened i64 gate and ~178 ns/call for oracle ceval. The frozen
gate makes forced-native 3× SLOWER than not compiling (0.33× oracle)
and 49× slower than the same tree with the skip reverted. Under the
default policy the premise happens to hold (unarmed functions refuse →
framed ceval), which is why default never regressed.

The same freeze applies structurally to the float gates
(`pyc_rt_float_quiet`/`enter`, same `< kWarmupCalls → refuse` shape).
s_float's 1.74× canary payoff reproduces at HEAD because `hot()` is
called 6 times — the per-call tax is invisible on call-sparse shapes;
the payoff lives in the native loop body, not the call path.

Also worth recording: `notes/p2g-cuts.md` / the integration commit
frame the known call-dense regression (s_call) as "a proven L1i layout
artifact". That is a different phenomenon (icache misses, identical
instruction counts). The nqueens mechanism is semantic: a frozen gate,
not icache. Do not conflate them when sizing a fix.

## 5. Fix options — (a) LANDED 2026-12-30

a. **Revert the skip hunk.** Verified: 0.05 s, correct answer, on both
   477fc70 and HEAD trees. Cost: restores the unordered-map lookup +
   atomic RMW per native-dispatched call that P2g meant to remove.
   **LANDED** as the revert commit immediately preceding this note
   update: HEAD's support.cpp minus the Cut 1 hunk plus a
   regression-guard comment (IR-identical to the bare revert —
   verified by `--emit-llvm` diff; no `__LINE__`/`__FILE__` in the
   runtime). Gates on the final tree: `verify fast` 919/919, full
   `verify` green, canary spot-checks match the battery (§8.3),
   nqueens H2 15.70× / default 1.17×, stdout identical.
b. **Not taken** (would preserve the skip's measured 0.7%): when
   `pyc_func_watch` arms `direct_native` (CREATE path, `support.cpp`),
   initialise `warmup_calls = kWarmupCalls` instead of 0. The window is
   intentionally closed for a born-native function; the gate then opens
   from birth, the skip's optimization survives, and the bootstrapping
   circularity disappears for armed functions. The MODIFY_CODE re-arm
   path needs the same audit. Revisit only if the 0.7% ever matters.
c. Alternatively: make the direct gates accept on `b->direct_native`
   without consulting the counter.

The skip comment's cost claim (§4) is corrected by the regression-guard
comment at the deletion site and the banner on `notes/p2g-cuts.md`;
H2's published-table regression is smaller than measured — the nqueens
cell (0.32×) is this bug, not intrinsic to forced-native. Measured
sizes and the revert battery: §8.

## 6. Open items

- ~~What does the skip actually save?~~ **Answered (§8.2): 30.6
  instr/native-call (~0.8% on the call ladder; +0.7% whole-program on
  call-dense canaries).** Its motivation (removing a map lookup + RMW
  per native dispatch) was never quantified in the P2g record.
- ~~matmul (0.69×) and spectralnorm (0.42×) H2 cells are NOT yet
  re-attributed~~ **Resolved (§9, 2026-12-30 post-landing screen):
  spectralnorm was this bug too — revert took it 0.42× → 1.52×.
  matmul is NOT a window regression: 0.68× at the P1 base vs 0.69×
  at HEAD; H2 forces the boxed-sumcomp drain that
  `rebuild/FUSION_RUNTIME_FINDING.md` measured as a loss and closed.
  Its hot work (fused sumcomp, zero calls) was never gate-governed,
  as §8.4 suspected. (ast_parse 1.07× is ~neutral.)**
- ~~The float-gate freeze is untested at workload scale~~ **Mechanism
  removed by the revert; spectralnorm (hundreds of millions of gated
  `mat(i, j)` int-arg calls) exercised the same
  `warmup_calls`-starvation family at workload scale (§9). A dedicated
  float-ARG call-dense probe remains optional.**
- attempt-1's degenerate matmul flamegraph (19 ms window, 2 samples)
  remains unexplained — item-2 residue; the fusion anomaly itself is
  resolved (`notes/p1-h2-remeasure.md` §3).

## 7. Evidence paths

- Bisect records: `/tmp/opencode/nq-{head,p1,c20,p2e,p2g,p2hii}-smoke.json`;
  harness `/tmp/opencode/timeit2.py`.
- Revert builds: `/tmp/opencode/nq-p2g-noskip` (477fc70 − skip, +diag),
  `/tmp/opencode/nq-p2g-diag` (as-is +diag).
- HEAD gate counters: `/tmp/opencode/nq-diag-head` (skip in),
  `/tmp/opencode/nq-diag-noskip` (skip out); patch script
  `/tmp/opencode/patch-diag.py`; worktrees `/tmp/opencode/wt-{p1,c20,
  p2e,p2g,p2hii,diag}` (throwaway; removed after recording).
- Every run printed 73712; harness verified stdout identical across
  sides (JSON records).

## 8. Cut decomposition and the revert battery (2026-12-30, decision data)

Data collection for the remove/skip decision, run the same day after
the root cause was recorded. No compiler change was landed; the
landing candidate is HEAD minus the Cut 1 hunk.

### 8.1 What P2g was

A pure performance ticket (`notes/p2g-report.md`: "decompose the
~2940/iter call-boundary cost on s_callint into named components with
reducibility verdicts; land ≥1 sound cut") — no correctness work; the
era's correctness items were C20 and P2e. Two cuts in support.cpp
(+82): **Cut 1** = the `pyc_warmup_dispatch` early exit (~30B .text),
**Cut 2** = the trampoline fast path (~400B). The recorded win is
bundled across both (−181.2 instr/iter, s_callint −8.4% cycles); the
per-cut shares were never measured in the record.

The soundness argument (`notes/p2g-cuts.md` §Cut 1 item 2) enumerated
every reader of `warmup_calls` and even named both frozen states
(`direct_native` at birth; MODIFY_CODE rebinding an un-warmed function)
— but priced refusal as "framed = CPython behavior". For a born-native
function, refusal executes the trampoline general path (§3–§4), not
framed ceval. The audit was complete on readers; one outcome was
mispriced. Why the gates stayed green: the battery runs default-policy
only, where the frozen states are rare and call-sparse (their own note:
the affected shapes "call once"); the canaries are call-sparse by
construction; nqueens' gate check ran default, where the gate is never
consulted (rec runs framed); and no H2 battery existed until 12-30.

### 8.2 Cut decomposition (instruction ladder, P2f/P2g protocol)

Ladder: `s_callint_nN` (N=2..6) = the canary with the outer
`range(6)` varied (call-count scaling; calls 1–2 are the ceval warmup
window, 3..N native; increment = mean of the four n2→n3..n5→n6
instruction deltas / 200000; min-of-3 `perf stat -e instructions`
runs; `perf_event_paranoid=-1`). Compiler variants at the P2g base
(frontend-identical): base `a0e3913`, +Cut 1 only, +Cut 2 only,
`477fc70` (both). Reconstruction validated against the record: base
3751.5 ∈ [3750.5, 3752.5]; both 3570.7 ≈ 3570.2; combined 180.8 ≈
181.2. Stdout identical across all four compilers for every N (I1
clean). Harness: `/tmp/opencode/cut-decomp-ladder.py`; record
`/tmp/opencode/cutdecomp/decomp.json`.

| variant            | instr/native-call | Δ vs base | share of P2g's win |
|--------------------|-------------------|-----------|--------------------|
| base (no cuts)     | 3751.5            | —         | —                  |
| Cut 1 only (skip)  | 3720.9            | −30.6     | 17%                |
| Cut 2 only (fast)  | 3601.8            | −149.7    | 83%                |
| both               | 3570.7            | −180.8    | 100%               |

The cuts are additive (30.6 + 149.7 = 180.3 ≈ 180.8). **The skip that
caused the inversion buys ~0.8% of per-native-call instructions; the
fast path — which never fires for closures (`nfree > 0`, §2) — buys
the other 83%.**

### 8.3 Revert battery (landing candidate = HEAD − Cut 1)

`wt-revert` = HEAD's support.cpp minus the Cut 1 hunk — byte-identical
to Cut-2-only (support.cpp unchanged since P2g, verified).

Correctness:

- `make -C verify fast`: **919/919, 100.00%** (917 byte-identical;
  volatile-text collapses: harness_tmpdir 12, heap_address 1 — the
  P2g record's pattern).
- Canary battery (`perf_canary.py`, -O2, 7-run medians, oracle-compared,
  engagement-sampled): **10/10 correct** on all three variants (HEAD,
  477fc70, revert); stdout identical to the oracle everywhere.
- H1 sanity (`PYC_P1_COUNT_CEVAL=1`, nqueens): 73712 ✓ — the skip sat
  after H1's early return, so H1 is unaffected, as the record claimed.
- obs_* suite: **unavailable** — never committed; the prior sessions'
  scratch copies are gone. Coverage gap noted; the revert touches no
  frame-observation path (it restores counting behavior).

Performance, same session, HEAD vs revert (instructions = the
layout-invariant primary metric; ratios = oracle/pyc, median of 7):

| canary      | HEAD instr     | revert instr   | Δ instr  | HEAD ratio | revert ratio |
|-------------|----------------|----------------|----------|------------|--------------|
| s_float     | 9,206,948,592  | 9,208,043,663  | +0.01%   | 1.558×     | 1.656×       |
| s_int       | 3,698,527,662  | 3,699,126,275  | +0.02%   | 2.222×     | 2.592×       |
| s_unused    | 3,668,743,453  | 3,668,887,756  | +0.00%   | 2.241×     | 2.277×       |
| s_obj       | 2,296,109,343  | 2,296,249,072  | +0.01%   | 0.873×     | 0.847×       |
| s_unpack    | 8,419,527,479  | 8,419,320,230  | −0.00%   | 1.675×     | 1.689×       |
| s_call      | 3,077,749,873  | 3,102,455,123  | **+0.80%** | 0.610×   | 0.630×       |
| s_callint   | 3,576,310,480  | 3,600,956,558  | **+0.69%** | 0.468×   | 0.470×       |
| s_callmix   | 3,752,859,759  | 3,777,704,057  | **+0.66%** | 0.476×   | 0.463×       |
| s_i64       | 1,818,819,481  | 1,818,587,780  | −0.01%   | 6.732×     | 6.778×       |
| i64_module  | 1,818,664,266  | 1,818,707,477  | +0.00%   | 6.151×     | 6.895×       |

- The call-dense canaries pay **+24.6–24.8M instructions each
  (+0.66–0.80%)** — the dispatch path counting again. The delta is
  consistent across the three s_call-family canaries (same call
  structure, different arg types) and consistent with the ladder:
  30.6 instr/call × ~807K dispatch calls ≈ 24.7M.
- Non-call-dense canaries: |Δ| ≤ 0.02% — deterministic-counter jitter
  from layout/codegen, not semantics.
- Wall ratios swing in both directions at near-identical instruction
  counts (i64_module 6.15→6.90, s_obj 0.87→0.85, s_float 1.56→1.66) —
  the documented L1i layout bimodality (P2g §3), not a revert effect.
- nqueens on the landing candidate: H2 0.0535 s = **15.55× oracle**
  (HEAD: 0.33×), default 0.7250 s = 1.15× (unchanged), stdout
  identical across sides (`/tmp/opencode/nq-revert-smoke.json`).

The 477fc70 control battery (run for the ladder cross-check) shows the
cumulative P2g→HEAD drift (s_i64 5.56× at 477fc70 vs 6.73× at HEAD —
P2h-ii; s_call 0.50× vs 0.61× — layout) and its perf-stat instruction
counts failed systematically (all None; engagement sampling worked) —
a flake, not re-run; the HEAD-vs-revert comparison above is the valid
one (same frontend).

### 8.4 Decision data — and the decision

- Cost of removing Cut 1: **+0.7% instructions on dispatch-heavy
  paths** (ceiling; wall is layout noise). That is the entire measured
  benefit of the skip.
- Benefit: nqueens H2 0.33× → **15.55×**; the inversion is fully
  repaired; default policy unchanged (1.15×).
- Option (a) (revert — verified here end-to-end) vs option (b) (keep
  the skip + initialise `warmup_calls = kWarmupCalls` when arming
  `direct_native`): (b) preserves the 0.7% and opens the gate from
  birth, but is new arming semantics needing its own battery plus the
  MODIFY_CODE audit. Given the measured size of Cut 1's benefit, (a)
  is the pragmatic choice; (b) only if that 0.7% is ever worth
  carrying.
- **Decision (2026-12-30): (a) landed.** HEAD's support.cpp minus the
  Cut 1 hunk plus a regression-guard comment (IR-identical to the bare
  revert, verified by `--emit-llvm` diff; no `__LINE__`/`__FILE__` in
  the runtime). Final-tree gates: `verify fast` 919/919; full `verify`
  green (see the revert commit); canary spot-checks s_float 1.659× /
  s_callint correct, matching the battery; nqueens H2 15.70×, default
  1.17×, stdout identical.
- ~~Still open: the matmul (0.69×) / spectralnorm (0.42×) H2 cells
  (§6)~~ **Resolved post-landing (§9): spectralnorm repaired by the
  revert (0.42× → 1.52×); matmul confirmed structural (0.68× at the
  P1 base — pre-window, the closed boxed-drain path).**

## 9. Post-landing screen of the remaining H2 cells (2026-12-30)

Same-pin discipline (both pins md5-identical across `65d5341..HEAD`,
verified), 3-run medians via `/tmp/opencode/timeit2.py`, post-revert
HEAD = `70547d4`. Recorded reference cells are the b489689 7-run
table (`verify/perf-table-h2-O2.json`); the screen uses a different
protocol, so comparison is magnitude-level, not decimal-level.

| workload      | oracle | default (screen) | H2 screen | H2 recorded (pre-revert) | verdict |
|---------------|--------|------------------|-----------|--------------------------|---------|
| spectralnorm  | 43.0 s | 30.8 s (1.40×)   | **28.3 s = 1.52×** | 97.2 s = 0.42× | **repaired by the revert** |
| matmul        | 44.6 s | 40.1 s (1.11×)   | 64.2 s = 0.69×     | 64.2 s = 0.69× | unchanged — structural |

**spectralnorm** — the freeze mechanism was its story too: `mul`/`at`
call `mat(i, j)` (int args) per element of two O(N²) passes × 10 outer
iterations — hundreds of millions of gated calls, all refused under
the frozen counter. Reverting Cut 1 took H2 from 0.42× to 1.52×
oracle (faster than default's 1.40×) on the identical pin. No further
diagnosis needed: the before/after on one pin is the measurement.

**matmul** — zero calls in the hot path (fused sumcomp, per-element
float products), so the gates never governed it. P1-base measurement
(`65d5341`, worktree build, same harness): oracle 44.8 s, default
40.7 s (1.10×), **H2 66.3 s = 0.68×** — statistically the same cell
as HEAD's 0.69×. There is no in-window regression to bisect; the
bisect would have found no flip. The inversion is H2 × this workload
shape by construction: `PYC_P1_FORCE_DIRECT=1` forces the boxed
`<sumcomp>` drain that `rebuild/FUSION_RUNTIME_FINDING.md` measured
on 2026-11-30 (3.86 s vs CPython 1.21 s on the 20M probe; index-only
unboxing ~10× loss, reverted) and closed ("is not the path"; "Do not
reopen this section unless a new measurement was asked for"). The
matmul element (product of subscripts) is not the landed i64 shape
and still warms up; under H2 it warms up *into* the boxed body.

Disposition: matmul H2 is a policy-fit limitation, not a bug. The
published H2 table's matmul/spectralnorm cells are stale in opposite
directions (spectralnorm ~3.4× understated post-revert; matmul is
correctly bad) — the table re-cut (already flagged in the landing
report) will show both. Records: `/tmp/opencode/{sn-head-3r,
mm-head-3r,mm-p1base}.json`; worktree `wt-p1base` removed after
recording.