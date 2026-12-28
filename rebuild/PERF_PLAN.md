# PERF_PLAN — make native code execute, and make it worth executing

**Date:** 2026-12-23. **Base:** `3b2f79b` on `devel`. Premise:
[NATIVE_PATH_FINDING.md](NATIVE_PATH_FINDING.md) (read first — it is
the evidence for everything below).

Priority when this plan conflicts with anything: **correctness, then
completeness, then performance** (CHARTER). I2 (no semantic
divergence), I5 (oracle is the sysroot CPython; never hardcode
expected output), I6 (`Lib/test` pass rate may not regress), I9 (a
claim is measured or it is not made) bind every workstream below.

The finding in one paragraph: the three perf workloads execute as
CPython bytecode — their generated code never runs — because the
warmup gate installs the native trampoline only on the third
*native-dispatched* call, and every workload is rooted at a function
called once from the native module body, whose callees therefore only
ever receive ceval calls (which do not count). When native code does
run (probes), a float loop is 0.89× — slower than CPython — because
every store to an unboxed local mirrors into the frame slot through a
runtime call plus a re-box ("the publish tax"), and the per-instruction
position machinery prevents a tight loop. The fused i64 `sum`, which
has neither tax, runs 5.1–5.4×. So the two questions are: **why
doesn't native engage (P1)**, and **why does it lose when it does
(P2)**, with **measurement infrastructure (P3)** underneath both.

## Sequencing (read before picking a ticket)

- P1, P2, P3 develop **in parallel** in separate worktrees, on
  non-overlapping files (boundaries below are enforced; the coordinator
  resolves anything outside them).
- **Integration order: P2 first, then P1's policy flip, then a full
  workload re-measure by P3.** P1 alone engages native code that is
  currently slower than the ceval path it would replace (probe: 0.89×
  vs the ceval band), so flipping dispatch policy before P2's probe
  bar is met would *lower* the published ratios. P1's research,
  tooling, and policy implementation proceed in parallel; only the
  flip is gated.
- `support.cpp` is a lock file with one writer at a time: P1 owns it
  during P1. P2's runtime-side needs (forcing a publish inside
  `pyc_rt_load_local`) are **reported, not implemented**, and become a
  follow-up slice on `support.cpp` after P1 lands.
- Every ticket below is a layer contract in the
  [AGENT_DIRECTIVES.md](AGENT_DIRECTIVES.md) shape. Implement the
  contract, not a wishlist. Guessing is banned; hypothesise-and-test
  applies (two hypotheses that predict different observations, the
  smallest discriminating experiment, a control that must keep
  passing).

## P1 — Native dispatch policy

**Layer:** A2 (runtime). **Ticket owner:** SWE-runtime.
**May edit:** `compiler/src/rt/support.cpp` (lock), `compiler/src/rt/entry.cpp`.
**May not edit:** `lower.cpp`, `codegen.cpp`, `verify/**`, `frame.cpp`
(report needs instead).

**CONTRACT.** A dispatch policy under which hot functions actually
execute natively, with a written equivalence argument for every
observable state the old policy protected. The policy must answer:
when does a pyc-managed function's code object reach the adaptive
state CPython would put it in, and what does a caller's CALL cache do
when the vectorcall changes under it?

**The problem.** `kWarmupCalls = 2` + "count only native-dispatched
calls" (support.cpp:1375, 1396) means a function rooted at a
once-called entry never goes native, and neither do its callees
(NATIVE_PATH_FINDING §2). nqueens' `rec` is called 4.7 M times — all
from ceval frames — and stays bytecode forever.

**Hypotheses (must be tested, not adopted).** They predict different
observations:

- **H1 — count ceval-arrived calls.** If the window counted calls
  arriving from any dispatcher, nqueens `rec` / spectralnorm `mul`
  would go native within a few calls; nbody `advance` (called once)
  would still not. Test: a counting interposition (see experiments).
  Known cost to measure: any vectorcall that is not
  `_PyFunction_Vectorcall` keeps callers' CALL caches generic
  (`SPEC_FAIL_CALL_VECTORCALL`, Python/specialize.c — cited at
  support.cpp:1357–1366); measure what a generic CALL costs a ceval
  caller that calls a pyc function in a loop.
- **H2 — `direct_native` for every function** (trampoline at creation,
  as the i64-sum shape already does). Engages native everywhere
  including once-called entries. Predicted cost: code objects never
  run through ceval, so adaptive state stays generic — observable via
  `dis(adaptive=True)` and whatever `Lib/test` checks. Test: flip the
  policy in `pyc_func_watch`, measure the I6 pass-rate delta and the
  specialization-state diff (P3's tool).
- **H3 — pre-specialize without executing.** `libpython.a` exports
  `_Py_Specialize_BinaryOp`, `_Py_Specialize_Call`,
  `_Py_Specialize_ForIter`, … (verified present in the sysroot). If a
  code object can be driven to the post-warmup adaptive state without
  running its body, `direct_native` becomes state-equivalent. These
  are ceval-internal; equivalence must be **proven by diff** (P3's
  tool against the oracle), never assumed. Research spike first; if
  they cannot be driven to equivalence, close H3 with the measurement
  that shows why.

**Experiments (each with a control).**

1. Root-cause confirmation: show nbody `main` / nqueens `solve` run in
   ceval (warmup counter stays < 2; or trace the dispatch path).
   Control: the i64-sum path engages on call 1.
2. Build (with P3) the specialization-state diff tool; use it to
   compare pyc vs oracle adaptive state under each policy.
3. Implement H1 and H2 behind the existing `direct_native` seam where
   possible; measure each on: the three workloads, the probe suite
   (§Probe sources), the I6 pass rate, and the state diff.
4. H3 spike: can `_Py_Specialize_*` be driven safely? Write down the
   call context each one requires before answering.

**INVARIANTS.** I2 (observable state parity is part of the old
policy's job — do not trade it away silently), I5, I6 (pass rate may
not regress; a policy that regresses it is reported, not shipped),
I9. The GIL exclusion from PERF_HANDOFF.md stands (do not widen
GIL-free regions as a side effect).

**BANNED.** Flipping the policy without the measurements above. A
policy chosen by taste. Editing `lower.cpp`/`codegen.cpp`. Changing
`kWarmupCalls` semantics without the discriminating experiment.

**DONE WHEN.** A policy is chosen with measured numbers (I6 pass
rate, workload ratios, probe ratios, state diff), **or** a written
"no policy passes" report with the falsifying measurement per
hypothesis. The flip itself is gated on P2's bar (below) and on the
coordinator's integration order.

**NOT YOURS.** Changing what the warmup window is *for* (adaptive
state parity) — that is a CHARTER-level question; escalate. The
publish tax (P2). List unboxing (closed).

**The bar for the flip:** P2's probe suite shows the native path at
≥ 1.0× oracle ceval on the float-loop probe (or the coordinator
accepts a documented exception), so engaging native does not lower
the published band.

**P1 result (2026-12-25, commits `f5ce3b2` `52ed862` `42f390d`,
merged to `devel` at `65d5341`): NO policy passes — the current
(default-off) policy is kept.** All three hypotheses were
implemented/tested with controls; full detail in `notes/p1-findings.md`:

- **H1** (count ceval-arrived calls, `PYC_P1_COUNT_CEVAL`): engages
  nothing hot. nqueens is structurally unreachable — `solve` is
  called once and `rec` is UNBOUND (created by ceval's MAKE_FUNCTION,
  so no wrapper ever counts it); spectralnorm's callees engage but the
  workload is ~3% slower (native bodies lose at that shape); a new
  `s_cevalcall` probe measures the generic-CALL tax at 2.7×; and it
  costs caller-CALL specialization (SPEC_FAIL_CALL_VECTORCALL, a real
  `dis(adaptive=True)` divergence). Not adopted.
- **H2** (`direct_native` everywhere, `PYC_P1_FORCE_DIRECT`): the
  nqueens 12.7× / spectralnorm 1.08× / s_float 1.07× wins are real,
  but nbody regresses 4.0× (the tuple-unpack `advance` shape) AND the
  corpus shows an **I1 silent wrong answer** (`except_exc_collect`
  weakref liveness; reproduced + localized — it needs the 0-ceval-run
  arming profile) AND full adaptive-state divergence. Not shippable.
  The I1 bug (native-frame reference liveness) is escalated to the
  Architect — formalized as **C20** in `CORRECTNESS.md`; it blocks any
  future create-time arming.
- **H3** (`_Py_Specialize_*` pre-specialization): closed by
  measurement — adaptive state is run-type-sequence dependent and
  mutable (mono→ADD_INT, poly→ADD_FLOAT); the entry points need
  runtime context only execution provides. Linkage is not the blocker
  (the symbols are global in the static .a).
- **The flip gate is refined, not just met:** the s_float bar (≥1.0×)
  holds under every policy, but the gate's intent ("engaging native
  does not lower the published band") is violated by H2 on nbody. A
  uniform flip is not beneficial; the win is shape-specific.
- The **nqueens 12.7× opportunity is parked** until (1) the I1
  frame-liveness bug is fixed and (2) P2 makes native bodies win at
  call-heavy shapes. Shape-conditional arming would be I3 callsite
  dispatch — escalated to the Architect, not implemented.
- Gates: `verify fast` 914/914 on baseline / H1 / default-off-on-edited
  source; H2 913/914 (the I1 case). s_float ≥1.67× under all policies.
  `spec_diff`: current policy div=0 on every probe. The H1/H2/
  instrumentation seams are env-gated, default-off, and kept in-tree
  for the Architect.

## P2 — Native loop overhead (the publish tax and the loc machinery)

**Layer:** A3/A4. **Ticket owner:** SWE-compiler.
**May edit:** `compiler/src/lower.cpp` (lock), `compiler/src/codegen.cpp`
(lock). This ticket owns both lock files for its duration.
**May not edit:** `support.cpp`, `verify/**`, `frame.cpp` (report
needs instead).

**CONTRACT.** A generated function body whose steady-state loop costs
no more per iteration than CPython's specialized eval loop, while
preserving the TRACING.md contract exactly (LINE events, caret
`instr_ptr`/`f_lineno`, tracer redirect, monitoring parity — the §2
probes of TRACING.md must still pass: byte-identical 42-event
monitoring stream, 2003-vs-2007 LINE events) and I2 (frame
introspection sees correct values at every observation point).

**The problem.** Measured: the native float loop is 0.89× (probe).
Per-iteration costs beyond CPython's (NATIVE_PATH_FINDING §4): the
frame-slot mirror (`emit_frame_store_boxed` → `pyc_rt_store_local`
unconditional at codegen.cpp:2138/2436, plus re-box on publish), the
per-instruction loc machinery ("dozens of blocks per instruction",
codegen.cpp:1069–1074; 111 KB function, no tight loop survives
optimization), and dead loop-counter boxing for the mirror.

**Work items (each measured on the probe suite before/after).**

1. **Quantify.** Per-iteration instruction count of the native loop
   body (static disassembly + dynamic `perf annotate` on the probe);
   classify every runtime call in the steady state: which serve an
   observation path, which are bookkeeping. Publish the table.
2. **Publish tax.** Move frame-slot mirroring off the store path.
   Candidate designs — choose by measurement, and each needs a
   soundness argument naming every frame-observation path:
   (a) route stores to unboxed locals through the existing lazy `.d`
   mechanism and force a publish at every observation point;
   (b) inline the frame-slot store (emit the `PyStackRef` sequence
   directly; the offsets are already known via the `%loc.*`
   machinery) — removes the call, keeps eager mirroring;
   (c) hybrid. **Soundness risk to probe explicitly:** a `sys.settrace`
   tracer or `sys.monitoring` LINE callback installed *mid-loop* that
   reads `frame.f_locals` must see current values — check what the
   loc fast path (`c_tracefunc` check, codegen.cpp:1104–1112) and the
   monitoring path actually gate, and write a probe for each
   observation route (`locals()` in-loop, `f_locals` from a tracer,
   `sys._getframe()` in a callee, traceback mid-loop). Forcing a
   publish inside `pyc_rt_load_local` is `support.cpp` work: report
   it, do not implement it.
3. **Loc machinery.** Reduce the per-instruction block count without
   breaking TRACING.md. Constraints: nbody `-O2` compile time stays
   inside the 180 s clang budget (codegen.cpp:1071 note); the caret
   and redirect semantics are contractual, not optional.
4. **Shape survey (feeds P3 and the unboxing follow-up).** For each
   shape below, write a probe, measure pyc vs oracle at current
   codegen, and record which taxes apply: float accumulator loop
   (the native_probe shape), int accumulator loop (overflow deopt
   path), loop var unused, loop var read as object, tuple unpack in
   loop, nested function call in loop (quiet-call path), fused i64
   sum (the winner, as control). Deliverable: a table of
   shape × ratio × applicable taxes.

**INVARIANTS.** I2 (a publish that is too late is a correctness bug;
the observation-route probes above are the gate), TRACING.md contract,
I5, I1 (an unfixable construct gets a named diagnostic, never a wrong
value), I9. The PERF_HANDOFF.md exclusions stand: no fast-math, no
`nsw` without a fit proof, no list unboxing / tiles / packed buffers
(FUSION_RUNTIME_FINDING.md is closed).

**BANNED.** Dispatch chains on method/type names (I3). Special-casing
a builtin. Touching `support.cpp`. "Optimizing" by changing what a
program observes.

**DONE WHEN.** (1) The quantification table exists; (2) the probe
suite improves — bar: native float-loop probe ≥ 1.0× oracle (the P1
flip gate), with every probe output byte-identical to the oracle;
(3) TRACING.md probes still pass; (4) `make -C verify fast` passes
with no new failures; (5) the shape-survey table is delivered.

**NOT YOURS.** Dispatch policy (P1). The runtime side of publish
forcing (report it). `verify/**` (P3 owns; ask the coordinator for a
probe slot if you need one committed).

**P2 result (2026-12-23, commits `3ca4949` `32a41b6` `ec61b48`,
merged to `devel`):** bar NOT met — `s_float` 0.887× (baseline
0.8935×). Quantification: the native loop executes ~1716
instructions/iteration vs 847 oracle ceval (2.03×); the publish-tax
fix (dropping eager `observe()` from boxed LoadLocal/StoreLocal) was
sound — 5/5 observation-route probes byte-identical, `verify fast`
914/914 — but the per-iteration hot source is elsewhere: boxed param
round-trips (P2b below) and the loc machinery (P2c, not attempted in
budget). Notes: `notes/quantification.md`, `notes/p2-design.md`,
`notes/shape_survey.md`. Side findings: `scope.cpp:1184` erases params
from float candidates; `sys.monitoring` LINE events do not fire in
pyc (P2d below).

## P2b — Param unboxing (float candidates)

**Layer:** A3/A4 with A2 entry coordination. **Ticket owner:**
SWE-compiler. **Base:** `devel` at/after `ec61b48` (includes P2).
**May edit:** `compiler/src/scope.cpp`, `compiler/src/lower.cpp`,
`compiler/src/codegen.cpp`, `compiler/src/rt/entry.cpp`.
**May not edit:** `support.cpp`, `frame.cpp`, `verify/**`,
`rebuild/**` (report needs instead).

**CONTRACT.** A function parameter may live in an unboxed float slot
when the slot machinery can represent it soundly, so a float parameter
read and rebound in a loop stops round-tripping through
`PyFloat_FromDouble` + `pyc_rt_load/store_local` every iteration.

**The problem.** `scope.cpp:1184` erases every param from the float
candidate set unconditionally ("Params stay leaves even though they
are erased from cand below"). The bar probe's `x` — a float parameter
rebound each iteration — therefore boxes on store and unboxes on load,
per iteration. P2 rates this the highest-leverage `s_float` follow-up.

**First work item: understand the exclusion before touching it.**
`git log -S` / blame the line, read the commit message and the tests
around it. The exclusion may be concealing a correctness constraint
(param slot state at entry, the direct/quiet-call ABI from C12/C16
that passes raw doubles, captured/cell params, defaults, `*args`).
If a constraint exists, design around it; if not, write down why
removing it is safe. A refusal-or-removal without this investigation
is banned (CHARTER I1a).

**Design surface (each needs a soundness note):** param slot
initialization at entry from the boxed argument (`.s` state via
`pyc_rt_unbox_float`); the trampoline/direct-call ABI in `entry.cpp`
(raw-double params vs boxed); params that are cells/captured (stay
cells); unbound state; defaults; interaction with the int-candidate
path (C11 keeps int params as candidates — do not disturb).

**INVARIANTS.** I2 (param slots must be visible correctly to
`locals()`/`f_locals`/tracebacks — the `obs_*` probe suite in
`/tmp/opencode/p2/probes/` must stay byte-identical), I1 (no wrong
value; the `.s` state byte is the guard — a param that is not a float
at some point takes the boxed path, transparently), I5, TRACING.md
contract, I9.

**BANNED.** Removing the exclusion without the investigation above.
Assuming a param's type without the slot machinery's runtime guard.
Dispatch chains on type names. Fast-math.

**DONE WHEN.** (1) `s_float` improves — number + method (1 warmup +
7 runs, median, scrubbed env, oracle `$PYC_SYSROOT/bin/python3`);
(2) output byte-identical; (3) `obs_*` suite byte-identical;
(4) TRACING.md probes pass; (5) `make -C verify fast` no new
failures; (6) written rationale for the exclusion change. The bar
re-check (≥ 1.0×) is the coordinator's job after integration.

**NOT YOURS.** The loc machinery (P2c). Dispatch policy (P1).
`frame.cpp`/`support.cpp` (report).

## P2d — `sys.monitoring` LINE events do not fire

**Layer:** A2 (runtime). **Ticket owner:** SWE-runtime.
**Base:** `devel`. **May edit:** `compiler/src/rt/frame.cpp`.
**May not edit:** `support.cpp` (report needs), `lower.cpp`,
`codegen.cpp`, `entry.cpp`, `verify/**`, `rebuild/**`.

**CONTRACT.** A compiled binary fires `sys.monitoring` LINE events
exactly when the pinned CPython would: same events, same counts, same
gating rules, for tools registered through `sys.monitoring` — not
only for `sys.settrace`.

**The problem (pre-existing; found by P2, not caused by it).** P2's
`mon_line` probe (`/tmp/opencode/p2/probes/mon_line.py`, binaries and
oracle output in `/tmp/opencode/p2/`): pyc B_monitoring=**0** vs
oracle **12018** for the same program. The LINE-fire decision in
`set_lasti_impl` / `maybe_line_trace` gates on `ts->c_tracefunc`
(settrace) plus the `PY_MONITORING_SYS_TRACE_ID` special case
(frame.cpp:420–457, 883, 1045); a generic `sys.monitoring` tool with
LINE registered appears never to fire from native code.

**Also resolve:** the tension with TRACING.md §2.2 ("2003 vs 2007
LINE events, 99.8%") — which mechanism did that measurement use,
settrace or monitoring? If settrace, monitoring LINE has never been
verified, and TRACING.md should say which is which (report it; do not
edit the doc yourself).

**Work.** (1) Reproduce the divergence at the current base.
(2) Determine CPython 3.14's exact firing rule from the target's
eval loop (the `INSTRUMENTED_LINE` mechanism: which tools/events gate
it, the no-LINE-while-exception-set invariant — frame.cpp:422 already
cites it — and the interaction with settrace). (3) Implement the gate
in frame.cpp's location-update path, preserving caret/redirect
semantics, the 42-event monitoring-stream parity (TRACING.md §2.1),
and unchanged `c_tracefunc` behavior. (4) Measure: `mon_line` must
match the oracle — exact count preferred; any delta root-caused and
recorded, not waved at. (5) Run the `Lib/test` monitoring-related
tests (find them; e.g. anything under `Lib/test` exercising
`sys.monitoring`) and report; check whether any of the 13 currently
failing baseline cases flip.

**INVARIANTS.** I2 (monitoring is observable behavior; over-firing is
as wrong as under-firing), TRACING.md contract, I5, I9.

**BANNED.** Firing LINE when CPython would not. Touching
`support.cpp`. Changing settrace semantics. Editing `verify/**` or
docs.

**DONE WHEN.** `mon_line` matches the oracle (exact, or a
root-caused bounded delta with the mechanism written down); TRACING
probes pass; the monitoring Lib/test subset shows no new failures;
the firing rule is documented (what CPython gates on, what pyc now
does).

**NOT YOURS.** `support.cpp` changes (report). Compiler-side changes.
Dispatch policy (P1). Param unboxing (P2b).

## P2e — Call-heavy shapes: make native win at s_call / s_unpack / s_obj

**Layer:** A3/A4. **Ticket owner:** SWE-compiler.
**Base:** `devel` @ `8eba300` (post-C20). **Date:** 2026-12-26.
**May edit:** `compiler/src/scope.cpp`, `compiler/src/lower.cpp`
(lock), `compiler/src/codegen.cpp` (lock). This ticket owns both lock
files for its duration.
**May not edit:** `support.cpp` (report needs instead), `frame.cpp`,
`verify/**`, `rebuild/**`.

**CONTRACT.** The native path stops losing at the call-heavy shapes
the survey identified — a nested call per iteration (s_call), a tuple
build+unpack per iteration (s_unpack), a boxed read per iteration
(s_obj) — each at parity with (or better than) oracle ceval, or a
written falsification per hypothesis. The BAR (s_float ≥ 1.0×,
currently 1.60×) and every other canary hold; I2/TRACING/observation
parity is preserved exactly. This is the gate on the parked nqueens
12.7× opportunity (P1 result): native bodies must stop losing at
call-heavy shapes before create-time arming is revisited.

**The problem (measured).** Canary ratios, ratio = oracle/pyc
(>1 ⇒ pyc faster), -O2, 1 warmup + 7 runs, median, scrubbed env.
P3 record = `verify/notes/p3-rebaseline-result.md` §5 (2026-12-25,
base `67d0a76`); HEAD re-measure = same protocol, `8eba300`,
2026-12-26 (`/tmp/opencode/c20/canary_p2e.json`; load ~4.9, as the
P3 batch):

| shape | P3 record | HEAD re-measure | taxes (shape_survey) |
|---|---|---|---|
| s_call (nested call in loop) | 0.532× | 0.509× | call, loc |
| s_unpack (tuple unpack in loop) | 0.549× | 0.529× | tuple, box, loc |
| s_obj (loop var read as object) | 0.809× | 0.827× | box, publish, loc |
| s_float (BAR, control) | 1.605× | 1.600× | — (post-P2b/c) |
| s_i64 (fused control) | 6.081× | 6.163× | — |

(loc was hoisted by P2c; publish fixed by P2 — the residuals are the
call boundary, tuple allocation, and boxed reads. The shape survey's
follow-up signal named param unboxing — done, P2b — and tuple
unpacking as the two highest-leverage targets.)

s_call and s_unpack are the dispatch-gate shapes: nqueens `rec` is
call-heavy (the 12.7× opportunity) and nbody `advance` — the shape
that regressed 4.0× under H2 — is tuple-unpack + list-index heavy.
s_obj is best-effort (closest to parity; its box tax is partly
inherent — a list holds boxed ints, and CPython pays the alloc too).

Code regions (pointers, not conclusions):

- The float call path: `emit_call_float` / `emit_call_float_direct`
  (codegen.cpp:3513, 3725) — "enter 0 falls through to `pyc_rt_call`
  (warmup)": the per-iteration call boundary.
- Direct-frame eligibility: `direct_loud_ok` / `direct_call_filler`
  (codegen.cpp:840, 3015) — a function that calls a Python function
  per iteration is not direct-eligible; the main emitter's call
  machinery applies.
- Tuple unpack: `unpack_into` (lower.cpp:4578) — fixed unpacks have
  an `Op::Unpack`/`UnpackLoad` fast path, but `a, b = i, i + 1`
  still BUILDS a tuple before unpacking it.
- Boxed reads: the asb edge / `emit_int_store_boxed` (codegen.cpp;
  C20's audit localized the store at :2206) — s_obj's per-iteration
  boxing.

**Work items (each measured on the canary suite before/after).**

1. **Quantify.** The call-count-scaling method
   (notes/quantification.md: `perf stat -e instructions`, N-call
   variants, per-native-call increment) on s_call, s_unpack, s_obj:
   instructions/iteration native vs oracle; classify every
   steady-state runtime call (observation path vs bookkeeping).
   Publish `notes/p2e-quantification.md`. Engagement +
   `perf_event_paranoid` state recorded (coordinator lowers paranoid
   at ticket start and restores at integration — the established
   convention, PERF_PLAN §Measurement protocol).
2. **Hypotheses (test, not adopt).** They predict different
   observations:
   - **H1 (s_call) — call-boundary tax.** The per-iteration
     `pyc_rt_call`/trampoline path + arg/return boxing dominates; a
     direct native→native call path (or small-helper inlining)
     recovers it. Discriminator: instructions/iter with the call
     removed (s_float shape + the same arithmetic) vs with it; IR
     inspection of the emitted call sequence.
   - **H2 (s_unpack) — tuple build→unpack allocation.** Value-
     forwarding the unpack target (`a, b = i, i+1` → direct values,
     no tuple) recovers it. Discriminator: IR of the build+unpack
     sequence; a no-tuple probe with identical arithmetic.
   - **H3 (s_obj) — boxed-read tax.** `IntLoadBoxed` → PyLong alloc
     via a runtime call per iteration; a cheaper boxing path
     recovers part of the gap. Discriminator: instructions/iter
     with the append removed.
   Each carries the controls that must keep passing: s_float BAR,
   the obs_* suite, s_i64 fused control.
3. **Design + implement the winner(s)** — soundness note naming
   every frame-observation path (the P2 work-item-2 pattern).
   Constraints: no list unboxing / tiles / packed buffers
   (FUSION_RUNTIME_FINDING.md is closed); no fast-math; I3 (no
   dispatch chains on type/method names); the slot state bytes stay
   the runtime guard — a value that is not the expected type takes
   the boxed path transparently (I1).
4. **Deliverable:** updated canary table + written analysis. If a
   shape cannot be made to win, the falsifying measurement per
   hypothesis (the P1 pattern) — "no fix passes" is a valid result,
   and the nqueens opportunity stays parked with a stronger record.

**INVARIANTS.** I2 (obs_* suite byte-identical), TRACING.md contract,
I1 (no wrong value; a refusal is a hypothesis, not a place to stop),
I5 (oracle at runtime, never a string), I9, I6 (`make -C verify fast`
916/916, no new failures; no adopted change regresses Lib/test).

**BANNED.** List unboxing / tiles / unboxed list layouts. Fast-math /
`nsw` without a fit proof. Touching `support.cpp` (report runtime
needs instead). Flipping the dispatch policy — the nqueens revisit is
a coordinator/Architect decision AFTER this ticket lands, gated on
its numbers. `verify/**` (ask the coordinator for a probe slot).

**DONE WHEN.** (1) The quantification table exists (instr/iter,
runtime-call classification); (2) at least one of s_call/s_unpack/
s_obj improves — number + method (1 warmup + 7 runs, median, scrubbed
env, oracle `$PYC_SYSROOT/bin/python3`), output byte-identical to the
oracle; or a written falsification per hypothesis; (3) the BAR holds
(s_float ≥ 1.0×) and no canary regresses beyond run-variance (record
the spread; P3's canary batch moved up to +11% batch-to-batch on
s_call); (4) obs_* suite byte-identical; (5) TRACING probes pass;
(6) `make -C verify fast` passes, no new failures; (7) nbody does not
regress — the H2 4.0× regression was the tuple-unpack `advance`
shape; this ticket must not reintroduce it.

**NOT YOURS.** Dispatch policy (P1, closed — the env-gated seams stay
as they are). The runtime side of call-boundary changes (report —
`support.cpp` lock). `verify/**` (P3 owns). The nqueens dispatch
revisit (post-ticket, coordinator).

## P2f — s_call residual: callee param typing at the call boundary

**Layer:** A3/A4 with A2 entry coordination (the P2b pattern).
**Ticket owner:** SWE-compiler.
**Base:** `devel` @ `a9dd45b` (post-P2e). **Date:** 2026-12-27.
**May edit:** `compiler/src/scope.cpp`, `compiler/src/lower.cpp`
(lock), `compiler/src/codegen.cpp` (lock), `compiler/src/rt/entry.cpp`
(A2 entry coordination, as P2b had). This ticket owns the two lock
files for its duration.
**May not edit:** `support.cpp` (report needs instead), `frame.cpp`,
`verify/**`, `rebuild/**`.

**CONTRACT.** The native path reaches parity with (or better than)
oracle ceval at the nested-call shape (s_call), or a written
falsification per hypothesis. This is the LAST gate on the parked
nqueens 12.7× opportunity (P1 result; P2e closed s_unpack, the
nbody `advance` shape — s_call, the `rec` shape, is what remains).
The BAR (s_float ≥ 1.0×, currently 1.65×) and every other canary
hold; I2/TRACING/observation parity preserved exactly.

**The problem (measured).** P2e H1 falsification
(`notes/p2e-falsifications.md`, base `40ca852`+H2, 2026-12-26/27):

- s_call stands at 0.45–0.57× (coordinator canary re-measure
  2026-12-27, `--no-engage`: 0.450×; P3 record 0.532×).
- The dispatch mechanism is FALSIFIED: routing the call through the
  float call path was instruction-neutral (3935 → 3919/iter, below
  ~1% variance) — `trampoline`+`pyc_rt_call` are replaced by
  `float_enter/leave` + `interp_enter/leave`; every native call path
  pays frame setup + observation regardless of dispatcher.
- The call overhead is **3123 instr/iter (pyc) vs 297 (oracle)** —
  a 10.5× gap (discriminator: s_call 3935 vs s_float 812 for the
  same arithmetic minus the call; oracle 1143 vs 847). It
  decomposes into: (1) DOMINANT — **callee param boxing**: `helper`'s
  `v` is an int candidate (named params are int candidates by design,
  failing closed at IntLoad); called with a float `x`, the `.f64`
  entry pays `pyc_rt_slot_take` (4.3%) + a FAILING `pyc_rt_unbox_int`
  + `PyNumber_Multiply` (1.2%) + `PyFloat_FromDouble`; the callee
  body itself is 11.5%. (2) Caller publish for the float accumulator
  (I2 frame mirror): `pyc_rt_frame_local_set` 6.0% +
  `pyc_rt_store_local` 2.6% + `PyFloat_FromDouble` 2.3% — inherent,
  CPython mirrors too. (3) Frame setup + observation:
  enter/leave + `fire_monitor` (1.5%).

Caveat: P2e's decomposition was measured on the (reverted) gate-
experiment build; work item 1 re-quantifies at this ticket's base.
The fail-closed int-candidacy default exists because a float-typed
param can regress int-arg callers — the controls below exist for
exactly that reason.

Code regions (pointers, not conclusions):

- The `.f64` entry param path: `pyc_rt_slot_take` / `pyc_rt_unbox_int`
  failure / `PyNumber_Multiply` fallback (entry.cpp + codegen param
  typing — P2b's landed machinery is the starting point, not the
  answer: P2b unboxed params that were float CANDIDATES; `helper`'s
  `v` is an int candidate used in a float context).
- `IntCandidates` (scope.cpp) — param candidacy rules; the P2e H2
  commit (`a0e3913`) just touched this file.
- `direct_arg` / the direct-call ABI (codegen.cpp, `direct_loud_ok` /
  `direct_call_filler` ~:840/:3015) — H2's dependency.
- s_call probe: `verify/perf/canary/s_call.py` — `helper(v): return
  v * 1.0000001`, called once per iteration from a native loop with a
  float arg.

**Work items (each measured on the canary suite before/after).**

1. **Re-quantify at base.** The 3123/iter decomposition above,
   re-measured at `a9dd45b` with the call-count-scaling method
   (notes/quantification.md): slot_take / failing unbox_int /
   PyNumber_Multiply / FromDouble / publish / frame-setup shares.
   Publish `notes/p2f-quantification.md`. perf stat + perf record
   available (`perf_event_paranoid = -1`, user-set; reverts on
   reboot — do not change it).
2. **Hypotheses (test, not adopt).** They predict different
   observations:
   - **H1 (param typing) — the dominant term.** A float-context param
     of a float-returning function unboxes as a float: FloatUnbox in
     the `.f64` entry, or drop it from int candidacy when used ONLY in
     float contexts (scope.cpp + codegen param typing). This affects
     EVERY float-returning function. Discriminator: instr/iter on
     s_call before/after; the IR of the entry's param path. Controls
     that must keep passing: an INT-arg caller probe (new: a
     float-returning function called with int args — the fail-closed
     contract), s_i64 fused control, nbody.
   - **H2 (direct float call ABI).** Extend `direct_arg` to accept a
     live double and generate a `.direct(double)` entry — requires
     H1's typing and touches the call ABI. Discriminator: IR +
     instr/iter. Test only if H1 lands.
   - **H3 (documented alternative) — small-helper inlining.** pyc has
     NO inlining mechanism; inlining `helper` into `hot` reduces
     s_call to the s_float shape (812/iter — beats the oracle). This
     is a large new compiler feature: if H1/H2 do not recover enough,
     a written scoping of inlining (blast radius, interaction with
     the observation contract, expected recovery) is a VALID
     deliverable — implementation is not required.
3. **Design + implement the winner(s)** — soundness note naming every
   frame-observation path (the P2 work-item-2 pattern). Constraints:
   no list unboxing / tiles / packed buffers (FUSION_RUNTIME_FINDING.md
   closed); no fast-math; I3; the slot state bytes stay the runtime
   guard; a param that is not the expected type at some point takes
   the boxed path transparently (I1) — int↔float arg mixes in both
   directions must be sound.
4. **Deliverable:** updated canary table + written analysis;
   per-hypothesis verdict (fixed, or falsified with the measurement).
   "No fix passes" is a valid result (the P1/P2e pattern).

**INVARIANTS.** I2 (obs_* suite byte-identical), TRACING.md contract,
I1 (no wrong value; a refusal is a hypothesis, not a place to stop),
I5 (oracle at runtime, never a string), I9, I6 (`make -C verify fast`
passes, no new failures; no adopted change regresses Lib/test).

**BANNED.** List unboxing / tiles / unboxed list layouts. Fast-math /
`nsw` without a fit proof. Touching `support.cpp` (report runtime
needs instead). Changing the fail-closed int-candidacy default
without the int-arg control proving the callers stay sound. Flipping
the dispatch policy. `verify/**` (ask the coordinator for a probe
slot).

**DONE WHEN.** (1) The re-quantification table exists (instr/iter
shares); (2) s_call improves — number + method (1 warmup + 7 runs,
median, scrubbed env, oracle `$PYC_SYSROOT/bin/python3`), output
byte-identical — or a written falsification per hypothesis; (3) the
BAR holds (s_float ≥ 1.0×) and no canary regresses beyond
run-variance (record the spread; P3's batch moved up to +11% on
s_call); (4) obs_* suite byte-identical; (5) TRACING probes pass;
(6) `make -C verify fast` passes, no new failures; (7) nbody does not
regress; (8) the int-arg caller control does not regress — the
fail-closed contract is preserved or the change is rejected.

**NOT YOURS.** s_obj method-resolution caching (`support.cpp`, A2 —
a separate ticket; P2e H3 localized the gap at 11.1× per-iter method
machinery). Dispatch policy (P1, closed). The nqueens revisit itself
(post-ticket coordinator/Architect decision, gated on these numbers).
`verify/**` (P3 owns).

## P2g — Call-boundary cost: decompose the ~2940/iter and cut what cuts

**Layer:** A2 (object model & runtime binding). **Ticket owner:**
SWE-runtime. **Base:** `devel` @ `55f7734` (post-P2f). **Date:**
2026-12-27. **May edit:** `compiler/src/rt/support.cpp` (lock —
P2g owns it for the ticket's duration).
**May not edit:** `compiler/src/rt/frame.cpp` (report needs —
P2h owns it in parallel), `compiler/src/lower.cpp`,
`compiler/src/codegen.cpp`, `compiler/src/scope.cpp` (report —
compiler-side is out of this ticket), `verify/**`, `rebuild/**`.

**CONTRACT.** The ~2940/iter call-boundary cost (P2f's
`s_callint − s_float` differential) is decomposed into named
components, each with a reducibility verdict (cuttable without
semantic change / irreducible — with the reason), and at least one
cut lands with a measurement — or a written falsification ("the
boundary is irreducible without semantic change" is a valid result
if the decomposition shows why). Every call shape benefits
(s_call, s_callint, s_callmix, and the nqueens `rec` shape); I2
observable-state parity is preserved EXACTLY — the call boundary
exists because CPython's observation contract requires it
(P2f H3: "the call overhead IS the observation contract").

**The problem (measured).** P2f (`notes/p2f-quantification.md`,
base `ef41a83`): the float-arg param penalty is ~183/iter (~6%);
the call boundary + frame publish is **~2940/iter (pyc) vs 366.0
(oracle)** — an 8× gap on the boundary alone, paid even with int
args. Wall ratios: s_call 0.44–0.57×, s_callint 0.55×, s_callmix
0.44× (same-session batches vary; compare like-for-like). Profile
symbols on the boundary (P2e + P2f, n6 binaries): `trampoline`
6.5%, `pyc_rt_frame_local_set` 4.75%, `PyFloat_FromDouble` 2.7%,
`pyc_rt_store_local` 2.7%, `pyc_rt_interp_enter` 2.4%,
`pyc_rt_slot_take` 1.4–1.9%, `fire_monitor` ~1.5%,
`pyc_rt_decref` 2.8–3.3%, `pyc_rt_call` 2.2%.

**Work items (each measured before/after).**

1. **Decompose.** On the s_callint shape (the PURE boundary probe —
   int args, no float tax): perf record + call-count scaling
   (`notes/quantification.md`) + runtime-call classification —
   instructions/iter per component: trampoline dispatch, interp
   enter/leave, frame setup/teardown, slot seed, caller publish
   (frame_local_set/store_local/FromDouble), monitoring fires,
   refcount bookkeeping. For each: is it reducible without semantic
   change? (A component is reducible if cutting it keeps every
   observation route byte-identical — obs_* suite + TRACING probes
   are the definition.) Publish `notes/p2g-quantification.md`
   incrementally; commit as a milestone.
2. **Cut.** For each reducible component: implement in
   `support.cpp` with a soundness note naming every frame-observation
   path (the P2 work-item-2 pattern). Frame.cpp-side needs →
   REPORT to the coordinator (P2h owns frame.cpp in parallel; the
   coordinator arbitrates cross-lock changes — do not edit it).
3. **nqueens.** The `rec` shape is the target workload
   (`verify/perf/workloads/nqueens.py`, argv per the perf harness):
   compile + measure before/after with the perf protocol
   (`make -C verify perf` machinery or `verify/perf_run.py`).
   nqueens `rec` is RECURSIVE — inlining can never help it (P2f
   H3); boundary cuts are the only compiler-side route, which is
   why this ticket exists.

**INVARIANTS.** I2 (obs_* suite byte-identical; mon_events' known
pre-existing 2-event C_RETURN delta must not GROW — it is
report-only), TRACING.md contract (per-call PY_START/PY_RETURN,
LINE events, caret, tracer redirect — including MID-LOOP arming:
obs_tracer installs a tracer mid-run by design), I1, I5, I6
(`make -C verify fast` 917/917; no adopted change regresses
Lib/test), I9.

**BANNED.** Removing or deferring per-call observation (monitoring
fires, frame materialization, publish) — that is I2 divergence, not
a cut (P2's lazy publish is landed and sound; anything beyond it
diverges). Fast-math. Touching frame.cpp / lower.cpp / codegen.cpp /
scope.cpp (report). Flipping the dispatch policy. `verify/**`
(report probe needs to the coordinator).

**DONE WHEN.** (1) The decomposition table exists (instr/iter per
component + reducibility verdict + reason); (2) at least one cut
lands — number + method (1 warmup + 7 runs, median, scrubbed env,
oracle `$PYC_SYSROOT/bin/python3`) — or a written falsification per
component; (3) the BAR holds (s_float ≥ 1.0×) and no canary
regresses beyond run-variance (same-session; record the spread);
(4) obs_* byte-identical, mon_events delta not grown; (5) TRACING
probes pass; (6) `make -C verify fast` 917/917; (7) nbody does not
regress; (8) nqueens measured before/after (perf protocol, both
sides) — improvement or recorded variance.

**NOT YOURS.** Inlining / lazy frame reconstruction (P2h, parallel).
Compiler-side typing (P2f, closed). The nqueens dispatch revisit
(post-ticket coordinator/Architect decision). `verify/**` (P3).

## P2h — Lazy frame reconstruction: sound inlining (design + skeleton + one-path PoC)

**Layer:** A3/A4 + A2. **Ticket owner:** SWE-compiler.
**Base:** `devel` @ `55f7734` (post-P2f). **Date:** 2026-12-27.
**May edit:** `compiler/src/rt/frame.cpp` (lock — P2h owns it for
the ticket's duration), `compiler/src/lower.cpp` (lock),
`compiler/src/codegen.cpp` (lock).
**May not edit:** `compiler/src/rt/support.cpp` (P2g owns it in
parallel — report needs to the coordinator),
`compiler/src/scope.cpp` (report), `verify/**`, `rebuild/**`.

**CONTRACT.** A sound design for I2-preserving inlining — lazy frame
reconstruction, the JIT-deopt pattern extended from slots to whole
frames — plus a gated skeleton and a proof-of-concept on ONE
observation path with measurements. Full landing is a FOLLOW-UP
ticket; this ticket's deliverable is design + skeleton + PoC +
measurement, milestone-committed. Steady state pays no callee frame;
observation pays a one-time reconstruction. The DEFAULT build must
be unchanged (the skeleton is gated — no canary/corpus movement;
use an existing env-gated seam if appropriate, P1 record).

**The problem (measured + scoped).** P2f H3
(`notes/p2f-h3-inlining.md` — read FIRST, it is the design
starting point): inlining recovers the ENTIRE 3123.7/iter call
overhead — `s_float` IS s_call with the helper inlined: 811.6 vs
3935.2 instr/iter, ratio ~1.41× (pyc WINS). But CPython does not
inline ordinary calls (oracle-verified 2026-12-27: calls create
observable frames/tracebacks; PEP 709 inlines only comprehensions,
which pyc matches) — the call overhead IS the observation contract.
Sound routes: prove-absent-observation (not viable — observation
state is runtime-mutable); **lazy frame reconstruction (this
ticket)**; boundary cuts without inlining (P2g, parallel); opt-in
divergence (BANNED — I2). Recursion caveat: a recursive callee
cannot be inlined (nqueens `rec` needs the frame anyway — P2g's
route); scope is SMALL NON-RECURSIVE callees.

**Work items (milestones, each committed).**

1. **Design doc** (`notes/p2h-design.md`): the reconstruction
   metadata format (what an inlined site emits: arg values, frame
   layout, line map, code object identity), the trigger points —
   exception unwind, tracer/monitoring arming INCLUDING MID-LOOP
   (obs_tracer arms mid-run by design), `sys._getframe`/`inspect`,
   `locals()`/`f_locals`, debugger step-into — f_locals
   materialization, traceback frame synthesis, monitoring event
   replay for the reconstructed call. Blast radius per trigger.
   support.cpp needs (fire_monitor replay) → REPORT to the
   coordinator (P2g's lock); do not edit support.cpp.
2. **Skeleton** (gated, default build unchanged): inline a small
   non-recursive callee body at the call site — lowering: args,
   early returns, the existing call paths stay for everything else
   (no closures/freevars/recursion in the first cut); emit
   reconstruction metadata; steady state runs the inlined body with
   no callee frame.
3. **PoC on ONE observation path** — traceback reconstruction is
   the recommended first path (the H3 scoping's table ranks the
   routes): an exception in an inlined callee must synthesize the
   callee frame so the traceback is byte-identical to the oracle.
   Mid-loop tracer arming on the PoC path must fire the right
   events (report support.cpp needs rather than diverging).
4. **Measure:** steady-state gain on the inlined shape (an s_call-
   shaped variant with the call inlined by the skeleton —
   instr/iter + wall, method quoted) and the reconstruction cost on
   the PoC path (one-time, per observation).

**INVARIANTS.** I1 (a wrong reconstruction is a silent-wrong-answer
surface — the PoC path must be byte-identical on every reachable
observation), I2 (obs_* suite byte-identical; the DEFAULT build is
bit-for-bit the base compiler's output), TRACING.md, I5, I6
(`make -C verify fast` 917/917), I9.

**BANNED.** Opt-in divergence (a flag that accepts observability
loss). Inlining recursive callees. Inlining when reconstruction is
not implemented for a reachable observation route (the gated
skeleton must refuse — I1a — not diverge). Fast-math. Touching
support.cpp / scope.cpp (report). `verify/**` (report probe needs).

**DONE WHEN.** (1) The design doc exists (metadata format, trigger
points, blast radius, support.cpp needs reported); (2) the skeleton
compiles and the default build is unchanged (canary + corpus
byte-identical to base); (3) the PoC path is byte-identical to the
oracle, including mid-loop arming; (4) steady-state gain measured on
the inlined shape (number + method); (5) reconstruction cost
measured on the PoC path; (6) `make -C verify fast` 917/917;
(7) a follow-up ticket scope for full landing (the remaining
observation routes, closures, the dispatch interaction).

**NOT YOURS.** support.cpp changes (P2g's lock — report). Boundary
cuts without inlining (P2g). Recursive shapes (P2g/nqueens via
boundary). Compiler-side param typing (P2f, closed). The nqueens
dispatch revisit (post-ticket coordinator/Architect decision).
`verify/**` (P3).

## P2h-i — Float-arg live-double `direct_arg` + float-arg traceback PoC + reconstruction cost

**Layer:** A3/A4 + A2. **Ticket owner:** SWE-compiler.
**Base:** `devel` @ `ff9cc9a` (post-P2g + protocol fix). **Date:**
2026-12-28. **May edit:** `compiler/src/lower.cpp` (lock),
`compiler/src/codegen.cpp` (lock), `compiler/src/rt/frame.cpp`
(lock) — P2h's locks, now free.
**May not edit:** `compiler/src/rt/support.cpp` (report — P2g's
needs were landed; a new fire_monitor replay need goes to the
coordinator as a report), `compiler/src/scope.cpp` (P2h-ii's
domain — the augassign rule), `verify/**`, `rebuild/**`.

**CONTRACT.** The route-B core of P2h's design (`notes/p2h-design.md`
§5/§7/§8 — read FIRST): make the ASSIGN-form FLOAT-arg call frameless
by completing the `.direct` machinery P2b deferred, prove the
traceback reconstruction on a float-arg raiser, and measure the
reconstruction cost. This is the remaining inlining win path: P2h
measured the assign-form INT-arg shape already frameless (1.499×) and
the FLOAT-arg shape framed at 0.44× — the live-double `direct_arg`
is the gap. Full landing (augassign shape, closures, the dispatch
interaction) is NOT this ticket (P2h-ii + a later ticket).

**The problem (measured, P2h).** `notes/p2h-quantification.md` +
`notes/p2h-design.md`: the assign-form float-arg call
(`s = s + helper(x)`) is framed at 0.44×; the frameless `.direct`
shape (s_float, 811.6 instr/iter, ~1.6×) is the target. The blocker
(localized in the design): codegen ALREADY supports a `'d'` (double)
`.direct` param (`emit_direct_function` seeds `%fslot` state-1,
codegen.cpp:3179/3185-3196); only LOWERING declines to ask —
`direct_params_of` keeps `'d'` unreachable (lower.cpp:3475/3487, the
P2b deferral) and `direct_loud_ok` excludes `Op::FloatLoad`
(codegen.cpp:3034), so a float-param body block is not direct-ok and
`emit_direct_function` bails (codegen.cpp:3122). The `dbail` path is
a SAFE fallback (boxes args, calls `pyc_rt_float_reenter` to
reconstruct the frame). `direct_arg`'s live-double case (a float-local
arg, lower.cpp:4227) carries a FloatLoad deopt that must route to the
framed edge — "real work, not a one-liner" (the design).

**Work items.**

1. **Route-B core (default-on IF the sweep is clean, else gated —
   refuse, I1a):**
   - `direct_loud_ok`: admit `Op::FloatLoad` (codegen.cpp:3034).
     GATE + SWEEP FIRST: it is a global predicate every direct body
     consults — re-run the corpus with the gate on and confirm no
     existing int-direct body changes (the design predicts none,
     because no current direct body contains a FloatLoad block that
     survives `direct_block_ok`; VERIFY, do not assume). If any
     existing body changes, GATE the admission (default-off) and
     report — do not ship a behavior change.
   - `direct_params_of`: emit `'d'` for a float-candidate param
     (lower.cpp:3475/3487), retiring the P2b deferral.
   - `direct_arg`: add the live-double case (lower.cpp:4227) —
     FloatLoad the arg slot as a double, deopt to the framed edge on
     a miss.
   - The predicate gates which callees qualify; everything else
     keeps the existing call path (I1a refuse-not-diverge).
2. **Float-arg traceback PoC (frame.cpp):** extend the route-C PoC
   (`verify/corpus/language/direct_call_traceback.py` shape) to a
   FLOAT-arg raiser: div-by-zero inside the frameless `.direct`
   body → `dbail` → `pyc_rt_float_reenter` reconstructs the frame →
   the framed body re-runs and raises. The raise-point frame
   (`co_name`/line/`f_locals` at the raise) + mid-loop tracer arming
   must be byte-identical to the oracle. Report any NEW
   fire_monitor replay need (support.cpp — coordinator's lock).
3. **Reconstruction-cost measurement:** fix the harness argv bug
   (the P2h measurement passed the probe path as `N` — scratch
   `d2.txt`) and measure the one-time reconstruction cost on the
   PoC path (instr + wall, method quoted) + the steady-state gain on
   the float-arg assign shape (target: approach s_float's 811.6
   instr/iter / ~1.6× wall).
4. **Gates per the NEW protocol** (PERF_PLAN §Measurement protocol,
   2026-12-28): instruction counts (`pyc_instructions` from
   `perf_canary.py`) are the PRIMARY regression metric — a
   cycles/wall regression beyond variance needs a layout control
   (pad/dead-code probe, `notes/p2g-cuts.md` §cliff) before
   attribution. The L1i cliff WILL move wall/cycles on any
   support/runtime change; do not chase it — record instructions.

**INVARIANTS.** I1 (a wrong reconstruction or a bad deopt is a
silent-wrong-answer surface — the PoC path byte-identical on every
reachable observation; the dbail fallback is sound by construction),
I2 (obs_* suite byte-identical; mon_events 40v38 not grown), I5, I6
(`make -C verify fast` 917/917), I9, TRACING.md (mid-loop arming).

**BANNED.** Opt-in divergence. Inlining recursive callees. Diverging
when reconstruction is unimplemented (refuse — I1a). Fast-math.
Touching support.cpp/scope.cpp (report). `verify/**` (report probe
needs). Chasing the L1i cliff in wall/cycles (record instructions).

**DONE WHEN.** (1) The route-B core lands (default-on if the sweep is
clean, else gated with a written refuse); (2) the corpus sweep result
is recorded (no existing int-direct body changes, or the gate + the
report); (3) the float-arg traceback PoC is byte-identical to the
oracle, including mid-loop arming; (4) the reconstruction cost + the
steady-state gain are measured (method quoted, instructions primary);
(5) the BAR holds (s_float ≥ 1.0×) and no canary regresses on the
PRIMARY (instruction) metric beyond variance; (6) obs_* byte-identical;
(7) `make -C verify fast` 917/917; (8) nbody does not regress;
(9) a follow-up scope for the augassign shape (P2h-ii) + closures.

**NOT YOURS.** The scope.cpp augassign rule (P2h-ii). support.cpp
changes (report). Recursive shapes (P2g/nqueens via boundary). The
nqueens dispatch revisit (post-ticket coordinator decision).
`verify/**` (P3).

### P2h-i closure (2026-12-28): premise falsified — route B unreachable as scoped; fifth premise correction

**Verdict: NOT LANDED (refuse, I1a).** Full record:
`notes/p2h-i-findings.md` (agent) + coordinator verification. The
route-B mechanism presupposes a float-candidate param in a
direct-eligible callee. Measured: there are none. A direct-eligible
body is one `return direct_expr` with no bindings, so every named
param stays an int local (scope.cpp C11) and is erased from
`float_locals` (scope.cpp:1215) — the two conditions are mutually
exclusive. Work item 1b (`direct_params_of` emits `'d'`) and 1c
(live-double `direct_arg`) are dead code; 1a (FloatLoad in
`direct_loud_ok`) is a measured no-op. The design note said as much
from the start (p2h-design.md:102-108: "the `'d'` spec itself is
unreachable by design") — the ticket contradicted its own design.
Fifth premise correction in the chain (P1 ×2, P2e ×2, P2f ×1, P2h
Gate 0 ×1, P2h-i ×1); each is in the record.

**The measured facts (all coordinator-verified against raw data):**

- Corpus sweep (A3, instrumented `direct_params_of`, entire corpus):
  **20 body-ok functions, every param `int=1, float=0`**, specs
  `i`/`ii` only. Zero float-candidate params anywhere.
- Gate sweep (A7, full 1(a) implemented, two distinct binaries, md5
  verified): **1175/1175** corpus files byte-identical
  (`--emit-llvm -O0`, determinism-checked). Measured no-op — the
  future FloatLoad admission is safe by construction.
- Reconstruction cost (A5, int-arg PoC path; harness argv bug fixed;
  N-ladder; `perf stat -e instructions` min-of-3 = PRIMARY): frameless
  **1091** vs dbail→reenter→framed **8380** instr/raiser-call —
  observation tax **~7289 (~7.7×)** (~424 ns/call secondary). The
  one-time cost any future frameless-raiser landing amortizes.
- A1: the float-arg assign shape's callee param is INT
  (`.direct(i64)`); the call is framed (0.44×) because a live float
  arg cannot feed an i64 `.direct` param without a lossy float→int
  conversion (I1). The int-arg shape is frameless (1.499×) because a
  live i64 arg feeds it directly.

**Route decision (coordinator):** (A) — P2h-ii (scope.cpp float
typing) is the enabler: a float-candidate param in a direct-eligible
callee makes the `'d'` spec reachable, and route B (1a/1b/1c + the
float-arg traceback PoC) lands after it. Route (B) (caller-side
substitution inline) stays rejected (p2h-design.md:283-289: it must
re-emit `emit_call_float_direct`'s quiet-check/framed fallback).
Route (C) (re-scope; accept framed 0.44×) is the pause alternative.
**Launch of P2h-ii is the user's call** — nqueens is closed and the
remaining shapes are canaries, so the case for pausing is real.

**What survived:** the reconstruction mechanism + byte-identity are
proven on the int-arg path (route-C PoC, corpus); the observation tax
is now measured; the gate is proven a no-op; the `'d'`-unreachability
is localized to exactly one scope.cpp rule (the P2h-ii enabler).

## P2h-ii — Atomic route-B landing: scope.cpp float typing + the `'d'` machinery + the float-arg PoC

**Layer:** A3 (scope) + A3/A4 (lower/codegen) + A2 (frame PoC).
**Ticket owner:** SWE-compiler. **Base:** `devel` @ `ad8721f`
(post-P2h-i). **Date:** 2026-12-28.
**May edit:** `compiler/src/scope.cpp` (lock),
`compiler/src/lower.cpp` (lock), `compiler/src/codegen.cpp` (lock),
`compiler/src/rt/frame.cpp` (lock) — plus your own
`notes/p2h-ii-*.md`.
**May not edit:** `compiler/src/rt/support.cpp` (report — a new
fire_monitor replay need goes to the coordinator), `verify/**`,
`rebuild/**` (report probe needs).

**CONTRACT.** Complete the inlining story. Land the ATOMIC change that
(a) unlocks the augassign canary shape (`s += helper(i)`, Gate 0) and
(b) makes the float-arg assign call (`s = s + helper(x)`) frameless,
retiring the P2b `'d'` deferral. This is the resolution of P2h-i's
falsification: route B is unreachable without a scope.cpp typing
change, and that change alone regresses direct eligibility — so the
typing and the machinery must land together. Read FIRST:
`notes/p2h-i-findings.md` (the falsification + the measured baseline),
`notes/p2h-design.md` (§5/§7/§8 route-B skeleton; §Gate 0/§Gate 2),
`notes/p2h-quantification.md` (the measured landscape).

**CRITICAL — the coupling (why this is atomic; do NOT land scope.cpp
alone).** `direct_params_of` (lower.cpp:3485-3495) requires every
param in `int_locals_` and `return false` otherwise. If scope.cpp
makes a direct-eligible callee's param a float candidate (erasing it
from `int_locals`, scope.cpp:1215) WITHOUT `direct_params_of` learning
to emit `'d'`, that function LOSES direct eligibility — a regression
on s_callint/s_call/s_callmix (all use `helper`, which would regress).
The scope.cpp float-param typing and the lower.cpp/codegen.cpp `'d'
machinery (P2h-i work items 1a/1b/1c) are ONE atomic change. Verify
this coupling empirically before landing (compile the canaries at each
milestone; the spec must go `'i'` → `'d'`, never to "no spec").

**Work items (land incrementally; milestone-commit each).**

1. **The augassign rule (scope.cpp; localized; Gate 0 unlock).**
   `float_locals` drops an augassign target whose RHS is not
   `is_float`, blocking `s += helper(i)` upstream of every design
   gate (P2h Gate 0). Treat a call to a registered float function as
   float in the augassign rule; fail closed otherwise (I1a). This rule
   is independent of the float-param typing — land + sweep it first if
   clean. Unlocks the augassign canary shape (report a canary-probe
   need to the coordinator; do NOT add to verify/**).
2. **Float-param typing (scope.cpp) + the `'d'` machinery
   (lower.cpp/codegen.cpp) — ATOMIC.**
   - scope.cpp: a param USED as float in the body becomes a float
     candidate (not forced int by C11). Fail closed (ambiguous → keep
     int, I1a).
   - lower.cpp `direct_params_of`: emit `'d'` for a float-candidate
     param (retire the P2b deferral, lower.cpp:3487-3495).
   - lower.cpp `direct_arg`: add the live-double case (lower.cpp:4227
     `'d'` branch) — FloatLoad the arg slot as a double, deopt to the
     framed edge on a miss (never guess, I1).
   - codegen.cpp: admit `Op::FloatLoad` in `direct_loud_ok`
     (:3034) + `direct_succs` + `direct_tail` + the
     `emit_direct_function` switch — the gate P2h-i A7 proved a
     no-op on the OLD corpus (1175/1175); it becomes load-bearing once
     params are float candidates. The `'d'` param support already
     exists (codegen.cpp:3179/3185-3196 seeds `%fslot` state-1).
   - The predicate gates which callees qualify; everything else keeps
     the existing call path (I1a refuse-not-diverge).
3. **Float-arg traceback PoC (frame.cpp + a scratch probe).** Extend
   the route-C probe shape (`verify/corpus/language/
   direct_call_traceback.py`) to a FLOAT-arg raiser: div-by-zero
   inside the frameless `.direct` body → dbail →
   `pyc_rt_float_reenter` reconstructs → the framed body re-runs and
   raises. The raise-point frame (`co_name`/line/`f_locals`) +
   mid-loop tracer arming byte-identical to the oracle. Report any NEW
   fire_monitor replay need (support.cpp — coordinator's lock).
4. **Reconstruction-cost measurement (float-arg path).** Now that the
   float-arg path can be frameless, measure the one-time
   reconstruction cost + the steady-state gain (target: approach
   s_float's 811.6 instr/iter / ~1.6× wall). Compare against the
   int-arg tax P2h-i A5 measured (frameless 1091 vs framed 8380
   instr/raiser-call, ~7.7×). Method quoted; instructions PRIMARY.

**Gates (per PERF_PLAN §Measurement protocol, instruction-count-PRIMARY).**

- **Corpus sweep (the big one).** Baseline (P2h-i A3): 20 body-ok
  functions, every param `int=1, float=0`. After the typing change,
  re-run the sweep (instrument `direct_params_of`, env-gated) and
  verify EVERY body that gains a float candidate is INTENDED and
  sound — a wrong typing is a silent-wrong-answer surface (I1). The
  spec must go `'i'`→`'d'` for intended bodies, never to "no spec"
  (the coupling). Any UNINTENDED change: fail closed + report.
- The augassign-rule sweep (work item 1) separately: the augassign
  shape works, no existing shape regresses.
- `make -C verify fast` 919/919 (I6; Lib/test not regressed).
- obs_* suite byte-identical; mon_events 40v38 not grown (I2).
- BAR holds (s_float ≥ 1.0×) and no canary regresses on the PRIMARY
  (instruction) metric beyond variance. The L1i cliff WILL move
  wall/cycles on any runtime change — record `pyc_instructions`, do
  not chase the cliff.
- nbody does not regress.

**INVARIANTS.** I1 (a wrong typing or reconstruction is a
silent-wrong-answer surface; fail closed; the dbail fallback is sound
by construction), I2 (obs_* byte-identical; mon_events not grown), I3
(no dispatch chains on type/method names), I5 (oracle at runtime,
never a string), I6, I9 (an unmeasured claim is never valid),
TRACING.md (mid-loop arming).

**BANNED.** Opt-in divergence. Inlining RECURSIVE callees. Diverging
when reconstruction is unimplemented (refuse — I1a). Fast-math. `nsw`
without a fit proof. Landing scope.cpp float-param typing WITHOUT the
`'d'` machinery (the coupling — a regression). Touching
support.cpp/verify/** (report). Chasing the L1i cliff in wall/cycles
(record instructions).

**DONE WHEN.** (1) The augassign rule lands + sweeps clean (or a
written fail-closed refuse); (2) the float-param typing + `'d'
machinery land atomically + the corpus sweep shows every change
intended (specs `'i'`→`'d'`, no function loses direct eligibility);
(3) the float-arg traceback PoC is byte-identical to the oracle
including mid-loop arming; (4) the reconstruction cost + steady-state
gain are measured (method quoted, instructions primary) vs the int-arg
tax; (5) the BAR holds + no canary regresses on the PRIMARY metric;
(6) obs_* byte-identical; (7) `make -C verify fast` 919/919; (8) nbody
no regression; (9) the `'d'` spec is demonstrably reachable (a
direct-eligible callee with a float-candidate param compiles to a
frameless `.direct(d)` call).

**NOT YOURS.** Recursive shapes (P2g/nqueens via boundary). The
nqueens dispatch revisit. support.cpp changes (report). `verify/**`
(P3 — report probe needs). Lowering or renegotiating any bar.

**Status:** LANDED (Option 1 — the int-arg trade accepted; see closure below).

### P2h-ii closure (2026-12-28): route B landed; the int-arg trade accepted (Option 1)

**Verdict: LANDED** (merge `3e0bd62`). Work item 2 — the atomic route-B change
(float-param typing + the `'d'` machinery) — landed with the float-arg traceback
PoC byte-identical. Work item 1 (Gate-0 augassign) was implemented, measured a
standalone net regression (+0.66-1.52% instr on the call canaries — float-slot
overhead with no Gate-1 win), and **reverted** (route C, fail-closed). Full
record: `notes/p2h-ii-findings.md` (B0-B8) + coordinator verification.

**The trade (instructions PRIMARY, -O2, min-of-3, coordinator-reproduced to
within noise).** One helper = one param typing. Typing helper `'d'` (required
for the float-arg win) intrinsically makes int-arg callers pay through the framed
body:

| shape | delta | verdict |
|---|---|---|
| v_assignfloat (FLOAT-arg assign) | **-62%** framed→frameless | the win — kept |
| s_call (augassign FLOAT-arg) | **-10.63%** | the win — kept |
| s_callmix | -1.48% | small gain |
| v_assignint (INT-arg assign) | **+170%** frameless→boxed | the loss |
| s_callint (INT-arg augassign; P2f control) | **+7.62%** | the loss — contract relaxed |
| s_float (BAR) / nbody | +0.00% | hold |

**The gate tension (reported, consciously accepted).** s_callint's +7.62%
violates its "int-arg callers must not regress" header contract and DONE WHEN-5.
It is the intrinsic B2 trade the ticket anticipated ("helper's typing changes
their framed helper body → measure for regression"). **User decision (Option 1):
accept the trade, land.** The s_callint contract is relaxed to "must not regress
beyond the route-B trade." This is the first time a committed control's contract
has been consciously traded against a measured win — recorded here so the
precedent is explicit, not implicit.

**Coordinator verification (all seven gates green, independent):** changeset
within locks (scope.cpp/lower.cpp/codegen.cpp + notes; support.cpp/verify/
frame.cpp/rebuild untouched); WI2 binary == committed source (make up-to-date,
md5 6f50eab); all six perf numbers reproduce; corpus spot-check confirms the
coupling (every base `.direct` has a new counterpart — no eligibility loss; every
change a B1-intended i64→double, shape-driven); obs_* 5/5 byte-identical;
mon_events stream IDENTICAL base-vs-new (not grown, total 40); verify fast
919/919.

**Option 2 ("have both") DEFERRED, not abandoned.** Recovering the int-arg win
without losing the float-arg win needs TWO mechanisms: (A) multiple `.direct`
variants (`'i'`+`'d'`, callsite dispatch on arg type) to recover v_assignint;
(B) a framed-body int-arg fast path to recover s_callint (UNCERTAIN payoff —
s_callint is generic and never calls `.direct`; the cost is in the framed body).
Full pickup note: **`notes/p2h-iii-haveboth.md`**. Not urgent — no published
workload is affected (the shapes are canaries/scratch); Option 1 is a stable,
verified place to stop.

## P3 — Measurement infrastructure and re-baseline

**Layer:** A5 (verify). **Ticket owner:** verification agent per
AGENT_DIRECTIVES.md A5 — reports to the user, does not fix the
compiler, does not negotiate the bar down.
**May edit:** `verify/**` only. **May not edit:** any `compiler/**`
file.

**CONTRACT.** The instruments P1 and P2 need, plus an honest
re-baseline of the published numbers at current HEAD.

**Deliverables.**

1. **Specialization-state diff tool** (serves P1): run the same
   program under pyc and under the oracle; dump `dis(adaptive=True)`
   for every code object plus any monitoring-visible state; diff;
   report divergences per program. Handle code objects that exist on
   only one side (fused `<sumcomp>`) and warmup-count differences.
   This is the instrument that decides H2/H3 in P1.
2. **Native-engagement detector**: for a compiled binary + workload,
   report whether and which `pyf*` functions executed (perf-sample
   based, or an instrumented build with call counters). Serves P1
   ("did the policy engage?") and must become a regression guard: a
   workload silently falling back to ceval has to be visible.
3. **Re-baseline** the three workloads + the i64-sum probes at
   `3b2f79b`, documented protocol (clean env, `-O2`, 1 warmup + 7
   runs, median, scrubbed `LD_LIBRARY_PATH`/`PYTHONPATH`), published
   as a table. **Include the wall-vs-task-clock reconciliation**
   (NATIVE_PATH_FINDING §8.1: harness oracle 1.750 s vs
   `/usr/bin/time` oracle 1.50–1.57 s vs task clock ~1.54 s — the
   harness adds ~0.2 s of non-CPU wall to the oracle only; determine
   which number is right and why, with per-run data). Also explain or
   record-as-unknown the oracle-side half of the i64-sum baseline
   delta (§5) and the C14–C17 movements (§6).
4. **Canary probes committed** under `verify/perf/` (oracle-
   compared, no hardcoded expected values — I5): the native_probe
   shape (float loop, native engages at ≥ 3 calls), the i64 sum, and
   P2's shape-survey probes as they land. These are the native-path
   canaries: if native regresses, a canary shows it even while the
   workloads stay ceval.
5. **I6 harness check**: confirm the `Lib/test` pass-rate measurement
   (baseline 376/389) runs cleanly and repeatedly for P1's policy
   experiments.

**INVARIANTS.** I5/I5a (shapes-only collapsing, symmetric, recorded
per case), I6, I9. The instrument measures; it does not infer. No
severity ranking. Nothing dropped from the denominator.

**BANNED.** Fixing the compiler. Storing an expected string. Editing
`compiler/**`.

**DONE WHEN.** Tools exist in `verify/` and are used by P1/P2 (ask
the coordinator for the handoff); the re-baseline table is published
with the anomaly reconciliation; canaries are committed; the I6 check
is repeatable.

**NOT YOURS.** Compiler fixes. The bar.

## Probe sources

Recreate under `/tmp/opencode/pyc-prof/` (or a worktree-local
`probes/`); expected outputs come from the oracle at runtime, never
from a string (I5).

`native_probe.py` — the float-loop probe. Module body is native;
`hot()` is called 6×, so calls 3–6 dispatch natively and the trampoline
engages. At current codegen this measures ~0.89× (the publish tax).
This is P2's primary bar-measuring probe:

```python
def hot(x):
    s = 0.0
    for i in range(2000000):
        s += x * 1.0000001
        x = x * 0.9999999
    return s

r = 0.0
for _ in range(6):
    r += hot(2.0)
print("%.6f" % r)
```

`i64sum_probe.py` — the fused-shape control (5.1–5.4× today):

```python
def f(n):
    return sum(i for i in range(n))

print(f(20000000))
```

`i64_module.py` — the module-level fused shape (the documented
FUSION_RUNTIME_FINDING shape):

```python
print(sum(i for i in range(20000000)))
```

## Measurement protocol (all tickets)

```bash
export PYC_SYSROOT=$HOME/opt/py-sysroots/cp314-3.14.7-tier1
# ALWAYS scrub: a stale LD_LIBRARY_PATH on this host shadows the
# sysroot with CPython 3.14.5 (NATIVE_PATH_FINDING §7).
env -u LD_LIBRARY_PATH -u PYTHONPATH ...
make -C compiler                          # builds compiler/tools/pyc
./compiler/tools/pyc prog.py -o out -O2   # ~60 s per binary
```

- Oracle: `$PYC_SYSROOT/bin/python3`. Never a bare `python3`.
- Timings: 1 warmup + 7 runs, median (`verify/perf_run.py` protocol).
- `perf`: `kernel.perf_event_paranoid` is user-set on this host
  (currently **-1**; reverts to the default on reboot — do not change
  it, and the pre-2026-12-26 lower/restore-per-ticket convention is
  retired). Record flat: `perf record -F 3997`; `perf stat -e
  instructions` is available.
- **Instruction counts are the PRIMARY regression metric on this
  host** (added 2026-12-28, P2g — `notes/p2g-cuts.md` §cliff). The
  canary and workload binaries sit on an L1i set-conflict cliff
  (L1i = 32K/8-way/64 sets, sysfs-verified; the driver links
  `-flto=thin`, so lld re-places ALL functions on any runtime-source
  change). A pure layout shift — a +112-byte pad on pristine source —
  reproduces a full canary regression signature: cycles +14%,
  icache misses 15×, instructions FLAT. Therefore:
  * For runtime (`support.cpp`/`frame.cpp`/`entry.cpp`) or codegen
    changes that shift layout, wall/cycles are bimodal in binary
    layout — a "regression" or an "improvement" may be layout, not
    the change.
  * Instruction counts (`perf stat -e instructions`; `perf_canary.py`
    captures them per probe as `pyc_instructions`) are deterministic
    per binary and layout-invariant: they are the PRIMARY regression
    metric for such changes.
  * A cycles/wall regression beyond run variance must carry a layout
    control (pad or dead-code probe, per `notes/p2g-cuts.md`) before
    it is attributed to the change. "No canary regresses beyond
    variance" applies to instruction counts as primary.
  * Recorded incident: P2g's s_call +15.9% cycles was accepted as a
    layout artifact (instructions −4.0%) after the pad reproduction;
    the cut itself won on all three call shapes instruction-wise.
- Compiled binaries take their own argv (nbody takes `500000`, not
  the source path).
- Quote ratios with the method that produced them (harness wall vs
  `/usr/bin/time` vs task clock — they disagree; §8.1).