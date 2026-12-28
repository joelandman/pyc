# P2g final report — call-boundary decomposition + landed cut

**Ticket:** decompose the ~2940/iter call-boundary cost on s_callint into
named components with reducibility verdicts; land ≥1 sound cut in
`compiler/src/rt/support.cpp`; measure nqueens before/after; I2 gates.
**Base:** `82cffc0` (branch `p2g`, not pushed). **Host:** Ryzen AI MAX+ 395,
load ~5.4. Oracle: sysroot CPython 3.14.7. All numbers scrubbed-env,
same-session; cycles/instructions are the reliable metrics (wall is
frequency-noisy here — one battery read a flat-cycle binary at −14% wall).

## 1. Decomposition (notes/p2g-quantification.md)

Per native call: **pyc 3751.2 / oracle 1212.7**; s_float 811.7 / 851.3 →
**boundary differential 2939.5 (pyc) vs 361.4 (oracle)**. Method: min-of-3
instruction ladder (resolves P2f §5's n5→n6 "outlier" as one-sided run
noise) + clean n100 perf profiles + IR/disasm static path counts. Every
component attributed (caller C1-C10, trampoline T1-T16, callee H1-H11,
return path) with profile shares cross-checked against static counts.
Three "pending" symbols resolved: ClearExceptCode = per-call frame
teardown via `pyc_rt_interp_leave` (not ceval-only); GC_UnTrack =
`tuple_dealloc` (slot_take's 2-tuple); GetGlobals = the global-load chain.

**Verdicts:** landed ~181/iter; report-side (other locks / soundness work)
~680/iter — slot_take ~133 (frame.cpp), boxed-`s` ~130 + arg-box ~90
(H1 typing/codegen), loc ABI ~150 (codegen), global-load chain ~178
(cuttable, needs 3.14 dk_version value-rebind validation); irreducible
~1500/iter (frame lifecycle, monitors, recursion, object ABI, value
churn — oracle pays the same classes).

## 2. Landed cut (notes/p2g-cuts.md, support.cpp +82 lines)

- **Cut 1** — `pyc_warmup_dispatch` early exit: when
  `func->vectorcall == func_vectorcall` the window is closed; skip the
  unordered_map find + atomic fetch_add. Soundness: the counter's only
  other readers are the quiet/enter gates (`< kWarmupCalls → refuse`) and
  debug output; a stopped counter can only move a gate toward MORE
  framing (CPython semantics), never less. H1 counting mode unaffected
  (its vectorcall differs). direct_native/MODIFY_CODE edge states keep
  the counter low → gates refuse → framed path (safe direction; measured
  no s_i64/i64_module impact — those shapes call once).
- **Cut 2** — trampoline fast path for the all-positional-bound shape
  (no kwargs/kwnames, npos == nargs, no vararg/kwarg/kwonly/free): runs
  the identical frame sequence (interp_enter, TLS swap, store_local bind,
  EnterRecursiveCall, PY_START, impl, PY_RETURN, interp_leave) with the
  same failure cleanups; skips only sections that cannot fire on the
  shape (qualname→UTF8, defaults/missing scan, vector inits). General
  path byte-identical.

**Measured:** s_callint ladder 3751.4 → 3570.2/iter (−181.2, −4.8%);
s_callint canary **cycles −8.4%**, instructions −4.2%, icache misses
478K→371K. s_callmix cycles flat. s_call instructions −4.0% but cycles
+15.9% — see §3.

## 3. The L1i layout cliff (major finding; gate conflict)

**Any support.o .text growth trips an L1i set-conflict cliff on the
s_call/s_callmix canaries.** L1i = 32K/8-way/64-set; the hot working set
sits near the conflict boundary. Proof: a 165-byte DEAD-CODE function on
pristine source reproduces s_call's regression exactly (icache misses
368K→5.95M, cycles 637M→720M, at identical instruction counts). ThinLTO
re-places all functions on any change, so per-binary sensitivity varies:
the same cut improves s_callint and regresses s_call. Three formulations
tried (inline / guarded sections / custom `.text.p2gfp` section) — all
sound, all instruction-reducing, each trips a different binary; no
support.cpp formulation keeps s_call green.

**Consequence:** "no canary regresses beyond run variance" is
unsatisfiable by any support.cpp cut on this host. This also constrains
P2h (frame.cpp edits shift the frame block directly). Recommend a
layout-stability study before the next runtime ticket.

## 4. Gates

| gate | status |
|---|---|
| obs_* suite (getframe/locals/traceback/tracer/unbound) | PASS — byte-identical |
| mon_line / mon_events | PASS — identical; known 40v38 delta unchanged |
| `make -C verify fast` 917/917 | **PASS — 917/917, 100.00%** (915 byte-identical; 2 volatile-text collapses identical both sides) |
| s_float BAR ≥ 1.0× | PASS — 1.70× (base 1.69×) |
| nbody 500000 no regression | PASS — −0.12% |
| nqueens before/after | DONE — base 743.0ms, cut 743.8ms (flat; baseline.json pyc 0.6999s) |
| no canary regresses | **FAIL on s_call** (+15.9% cycles — layout cliff §3); s_callmix flat; other 8 canaries pass/improve |

## 5. Decision needed

The cut is committed on `p2g` (not pushed): it is observation-sound, the
only formulation with a large real win on the ticket's target shape
(s_callint −8.4% cycles), and the s_call regression is a demonstrated
host-level layout artifact, not a semantic one. Coordinator to decide:
accept the documented s_call artifact, or hold the cut pending a
layout-stability follow-up. frame.cpp-side needs (slot_take tuple ~133/
iter, interp_enter) are reported in p2g-quantification.md §5 for P2h.