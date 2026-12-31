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

## 5. Fix options (not applied — investigation-only)

a. **Revert the skip hunk.** Verified: 0.05 s, correct answer, on both
   477fc70 and HEAD trees. Cost: restores the unordered-map lookup +
   atomic RMW per native-dispatched call that P2g meant to remove.
b. **Recommended candidate:** when `pyc_func_watch` arms
   `direct_native` (CREATE path, `support.cpp`), initialise
   `warmup_calls = kWarmupCalls` instead of 0. The window is
   intentionally closed for a born-native function; the gate then opens
   from birth, the skip's optimization survives, and the bootstrapping
   circularity disappears for armed functions. The MODIFY_CODE re-arm
   path needs the same audit.
c. Alternatively: make the direct gates accept on `b->direct_native`
   without consulting the counter.

Whichever lands: correct the skip comment's cost claim (§4), and note
that H2's published-table regression is smaller than measured — the
nqueens cell (0.32×) is this bug, not intrinsic to forced-native.

## 6. Open items

- What does the skip actually save? Its motivation (removing a map
  lookup + RMW per native dispatch) was never quantified in the P2g
  record. Measure before choosing (a) vs (b).
- spectralnorm (0.69×) and ast_parse (1.07×) H2 cells are NOT yet
  re-attributed; only nqueens is proven. The same gate-counter check
  (`int_quiet`/`float_quiet` accept/refuse) applies to each.
- The float-gate freeze is untested at workload scale (no float-arg
  call-dense workload in the published set).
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