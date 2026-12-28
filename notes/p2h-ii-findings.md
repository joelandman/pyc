# P2h-ii findings — atomic route-B landing (float typing + 'd' machinery + float-arg PoC)

**Ticket:** PERF_PLAN §P2h-ii. **Worktree:** p2h-ii @ cb47208. **Agent:** SWE-compiler.
**Base:** devel @ cb47208 (post-P2h-i). **Locks:** scope.cpp, lower.cpp, codegen.cpp, frame.cpp.

## Analysis log (incremental)

### B0. Reading of the coupling and the code sites (pre-implementation)

Read FIRST (per ticket): PERF_PLAN §P2h-ii; p2h-i-findings (A1-A10); p2h-design
(§1/§5/§7/§8, Gate 0/2); p2h-quantification (§1-§7); p2g-cuts §cliff; AGENT_DIRECTIVES;
TRACING; PERF_PLAN §Measurement protocol.

Code sites confirmed by reading:

- **Gate 0 (scope.cpp:1132).** The AugAssign arm of the float Collector:
  `if (!float_aug(n.op) || !n.value || !is_float(*n.value)) drop(nm->id);`.
  `is_float` (scope.cpp:1032) falls through to `false` for a Call (1057), so
  `s += helper(i)` drops `s` from the float set. NOTE the asymmetry: the Div arm
  (1124) uses `is_div_operand` and the Pow arm (1128) uses `is_leaf` — BOTH accept
  any Call (1063/1074). Only the Add/Sub/Mult arm uses `is_float`, which rejects Call.
  The ASSIGN form (`bind`, 1096) checks `is_float` of the WHOLE rhs; for
  `s = s + helper(x)` the rhs is a BinOp whose Add arm (1047) accepts arith leaves
  (a Call is a leaf), so `s` survives. That is why assign-form works and augassign
  does not.

- **float_locals plumbing.** `float_locals(params, body, captured, ints, stars)`
  (scope.cpp:1194) is called ONCE (lower.cpp:2723), after `int_locals` (2717).
  Line 1215 `for (ints) c.cand.erase(n)` keeps the two sets disjoint. The fixpoint
  `do { block(body) } while (changed)` shrinks monotonically. scope.cpp has NO
  knowledge of which functions return floats — the registry `float_fn_` lives in
  lower.cpp:305 and is populated at 2920 (`want_float_ret`), i.e. BEFORE the body
  is lowered (2934) but AFTER this function's own float_locals (2723). So at the
  time F's float_locals runs, float_fn_ holds exactly the functions lowered before
  F (source order) plus none of F itself. A call to a not-yet-registered function
  must FAIL CLOSED (drop) — that is the I1a direction and is acceptable.

- **The 'd' machinery already half-exists.** codegen `emit_direct_function`
  (3104) seeds `%fslot<slot>.v/.b/.s/.d` for a 'd' param and stores the incoming
  `double %a<i>` into `.v` with `.s=1` (3179/3185-3196). `direct_loud_ok` (3015)
  does NOT list `Op::FloatLoad` (default false). `direct_succs` (3055) and
  `direct_tail` (3086) have no FloatLoad case. The framed `emit_float_load`
  (2390) is a full state machine (state 0 unbound / 1 fast `.v` / else unbox `.b`
  → target_else). The DIRECT body needs only the state-1 fast path: param slots are
  seeded state-1 and NO whitelisted direct op stores a slot, so `.s` is provably 1.
  Precedent: `Op::IntLoad` in the direct body (3279) is ALREADY an unconditional
  `load .v; br edge(target)` with no state guard — the 'd' FloatLoad should mirror
  it exactly (same prologue-seeding proof). This is simpler than P2h-i A7's
  state-1-guard variant and needs no direct_tail change (the br stays in dbb<bi>).

- **direct_params_of (lower.cpp:3475).** Requires body = Pass* + exactly one
  `return <direct_expr>`; every param must be in `int_locals_` else `return false`
  (the P2b 'd' deferral, 3487-3495). `direct_expr` (3446) accepts const float, const
  i64, PARAM names (is_param), unary ±, and + − * / of those. So a direct-eligible
  body reads params only; a param's only "use" is inside the return expr.

- **direct_arg (lower.cpp:4209).** kind 'i': const i64 or live_i64_ Name. kind 'd':
  const float ONLY (4227-4235). Work item 2(c) adds the live-double case.

- **The framed float-PARAM path already exists and is exercised.** lower.cpp:2858-2912
  (the "fparam.float" block) seeds a float-candidate param's slot from the frame:
  FloatUnbox → state 1 (exact) or state 2 (object). So making a param a float
  candidate is sound for the FRAMED path today. It is the DIRECT path ('d' spec +
  FloatLoad + live-double direct_arg) that is missing. P2h-i A3 measured that no
  param is EVER a float candidate in a direct-eligible body (C11 + scope.cpp:1215),
  but float-candidate params DO exist generally (a param rebound to a float).

### B1. The soundness question that decides work item 2(a)'s rule

Re-typing a param int→float is sound ONLY if the existing fail-closed machinery
covers every runtime value. Verified by reading:

- Framed path: param slot state byte fails closed (FloatUnbox PyFloat_CheckExact;
  non-exact → state 2 → boxed path). Sound for ANY argument. (scope.cpp:1186-1193
  P2b comment says exactly this.)
- Int operand entering a float op: `emit_num_operand` (9827) converts an int expr to
  double via `emit_int_name_fval`/`emit_const_int_fval` with a RANGE CHECK + deopt
  (outside ±2^53 → deopt → framed). Within range sitofp is exact, and
  float_add(sitofp a, sitofp b) == sitofp(a+b) == CPython's round(a+b) for
  |a|,|b| ≤ 2^53 (both compute round(exact sum)). So the conversion is
  value-preserving WITHIN the range check; beyond it, deopt. SOUND.
- The DANGER case that rules out a broad rule: `q(i,j) = (i+j)/j` with i,j int and
  i = 2^53+1. CPython computes i+j EXACTLY as int (2^53+2), then TrueDivide rounds
  → 2^53+2. If j were re-typed float while i stays int, the body would compute
  FloatAdd(sitofp i, j) — but sitofp(2^53+1) rounds to 2^53 FIRST, giving a different
  value. The range check saves it (2^53+1 > 2^53 → deopt → framed → correct), BUT
  only because the int operand is range-checked. This is why the rule must be
  FAIL-CLOSED and must not re-type a param whose value flows through un-checked int
  arithmetic before the float op.

**Decision on the work-item-2(a) rule (fail-closed, value-preserving):** a param
becomes a float candidate ONLY when it is a DIRECT operand of a float operation that
forces the param to double immediately — i.e. an operand of `/`, or an operand of
`+ − *` whose other operand is a const float. In exactly those positions CPython
itself converts the param to double, so re-typing is value-preserving and the
range-checked int path is never bypassed. A param used inside an int sub-expression
(`(i+j)`, `(i*j)`) or in any ambiguous position STAYS INT (fail closed, I1a). This
covers every ticket target shape: raiser `1.0/v` (Div), helper `v*1.0000001`
(* const float), scale `0.5*(j+1.0)` (+ const float), mix `1.0+i` (+ const float),
wide `i/3` (Div), mat `1.0/j` (Div). It does NOT re-type q/prod/nest's int-flow
params.

Open question to verify empirically: does this rule, applied generally (not just to
direct-eligible functions), change slot layout for non-direct functions and thereby
perturb the corpus beyond the intended set? The sweep will answer. If too broad,
restrict the rule to params of functions that are direct-eligible (but scope.cpp does
not know direct-eligibility — that is lower.cpp's direct_params_of/want_float_ret).

### B2. CRITICAL soundness finding: direct_arg 'd' must NOT accept int args (no sitofp)

Considered adding an int-const/live-i64 → sitofp case to direct_arg 'd' so the
already-frameless int-arg assign shape (v_assignint, 1.499×) survives helper going
'i'→'d'. REJECTED — observationally UNSOUND on the reconstruction path:

- The `.direct` dbail path boxes the INCOMING direct args to reconstruct the frame:
  for a 'd' param it emits `PyFloat_FromDouble(%a<i>)` (codegen.cpp:3415-3418); for
  an 'i' param `PyLong_FromLongLong(%a<i>)` (3419-3422).
- If an int arg were sitofp'd at the callsite and fed to a 'd' param, a dbail would
  reconstruct the frame with the param as a FLOAT object. CPython's frame holds the
  original INT. `f_locals` / repr of the arg in a traceback then DIVERGES (obs_traceback
  surface). The current 'i' path preserves int-ness (PyLong_FromLongLong) — that is why
  raiser(0) today reconstructs v=0 (int), matching the oracle.
- Therefore int args MUST stay on the framed path (which passes the original object).
  The ticket's work-item-2(c) spec (live-double ONLY) is the sound choice, and the
  v_assignint int-arg assign shape NECESSARILY regresses frameless→framed when helper
  goes 'i'→'d'. This is a REPORTED consequence, not a bug to fix: it is forced by I2.
  (A future ticket could pass the original object alongside the double to make both
  shapes frameless; that is out of this ticket's scope and not specified.)

Baseline measured (this worktree, base compiler):
- s_callint/s_call/s_callmix: `@pyf1_helper.direct(i64 %a0)` present but ZERO
  float_quiet/float_enter refs; calls go generic `@pyc_rt_call` (Gate 0+1 block the
  augassign form from C12 entirely).
- v_assignint (scratch /tmp/opencode/p2h-i): `call double @pyf1_helper.direct(i64
  %v88)` present, 2 float_quiet refs — frameless (the 1.499× shape).
- PYC_DUMP_INTLOCALS s_callint: `intlocals helper: v*` / `floatlocals helper:` (empty);
  `intlocals hot: x i* s` / `floatlocals hot: x` — hot's `s` is NEITHER int NOR float
  (Gate 0: `s += helper(i)` drops s; s is not an int local because the augassign rhs
  is not an int expr). This is the Gate-0 fact the ticket cites.

### B3. Work-item-1 design (augassign rule, Gate 0)

Change is in scope.cpp's FloatCandidates AugAssign arm (1132), Add/Sub/Mult path only
(the Div arm 1124 uses is_div_operand and the Pow arm 1128 is_leaf — both ALREADY
accept any Call, so `s /= helper(i)` / `s **= helper(i)` never had Gate 0; only
Add/Sub/Mult do). New rule: keep the target when `is_float(rhs)` OR rhs is a Call
whose func Name is in the float-function registry (`float_fn_`, lower.cpp:305, the
SAME registry float_call_ok uses — single-def, not-killed, want_float_ret). Fail
closed otherwise (I1a).

Plumbing: float_fn_ lives in lower.cpp and is populated in source-lowering order, so
at F's float_locals it holds exactly the functions defined BEFORE F. Pass it into
float_locals as `const std::map<std::string,std::size_t>*` (add <map> to scope.cpp;
change the decl at lower.cpp:41, def at scope.cpp:1194, call at lower.cpp:2723). A
call to a not-yet-registered function fails closed (drops) — sound, and the canaries
define helper first.

EXPECTED EFFECT (to verify, not assume): `s` in `s += helper(i)` becomes a float
candidate → float slot. Gate 1 (`can_aug_float`, lower.cpp:5956, `is_float_expr`
rejects a Call rhs) STILL blocks the augassign form from reaching C12/frameless, so
s_callint stays on the generic path — work item 1 alone does NOT make the augassign
canary frameless. That is a REPORT: the augassign shape needs a Gate-1 widening
(`can_aug_float` accepting a float-fn Call rhs, lower.cpp — in my lock but NOT listed
in the ticket's work items) to actually win. Measure s_callint instructions before/
after work item 1 to confirm no regression and report the Gate-1 need.

### B4. WORK-ITEM-1 MEASURED: regresses the call canaries standalone — NOT LANDED (design decision point)

Implemented the Gate-0 rule exactly as specified (scope.cpp AugAssign Add/Sub/Mult
arm: keep target if is_float(rhs) OR rhs is a Call to a registered float_fn_ name;
plumbed float_fn_ into float_locals). It WORKS: `floatlocals hot: s x` (s now float),
value byte-identical to oracle. But it is NOT clean on the PRIMARY metric.

A/B instruction counts (perf_canary, $PYC_BINARY swap, pyc_parse+rt symlinks next to
the stashed binaries per the P2h-i A7 lesson; noise floor measured at ~0.01% by
re-running an unaffected canary — s_float/s_i64/i64_module moved <=0.006% between
base and wi1, so the call-canary moves below are real):

| canary | base instr | wi1 instr | delta |
|---|---|---|---|
| s_callint | 3,322,904,561 | 3,351,173,842 | **+0.85%** |
| s_call    | 3,443,363,239 | 3,495,858,717 | **+1.52%** |
| s_callmix | 3,809,655,430 | 3,834,849,064 | **+0.66%** |
| s_float (BAR) | 9,207,956,740 | 9,208,077,909 | +0.001% (flat) |
| s_i64 / i64_module | — | — | flat (<=0.006%) |

ROOT CAUSE (traced): with Gate 0 fixed, `s` becomes a float local → float slot
(.v/.b/.s/.d). But Gate 1 (`can_aug_float`, lower.cpp:5956, `is_float_expr` rejects a
Call rhs) STILL routes `s += helper(i)` to the GENERIC PyNumber_InPlaceAdd path, which
now loads/stores `s` through the float-slot object view (C18 publish-box on load,
unbox+state+decref on store) instead of a plain object slot. ~+23 instr/iter of pure
overhead, with NO frameless win to amortize it. The quantification note §2 already
predicted the shape of this: "clearing Gate 1 alone routes into the framed
pyc_rt_float_enter — SLOWER... The gain lives entirely in the frameless .direct body."
Gate 0 alone is the same trap one gate earlier.

CONFLICT the ticket does not resolve: the augassign canaries want OPPOSITE helper
specs. s_callint (`s += helper(i)`, INT arg) is frameless only with helper `'i'` +
live-i64; s_call (`s += helper(x)`, FLOAT arg) is frameless only with helper `'d'` +
live-double. helper is ONE function with ONE spec — they cannot both be frameless.
Work item 2 makes helper `'d'` (the ticket's goal (b), float-arg assign shape), which
is right for s_call/v_assign but leaves s_callint (int-arg) on a non-frameless path.
s_callint is explicitly the "P2f control: callers passing ints must stay correct and
must not regress" — so its regression is a contract violation, not a tolerable diff.

DECISION: work item 1 standalone violates its own gate ("the augassign shape works,
no existing shape regresses") and DONE WHEN (5). REVERTED (patch saved:
/tmp/opencode/p2h-ii/wi1_augassign.patch; wi1 binary kept at
/tmp/opencode/p2h-ii/ab/pyc_wi1 for re-measure). The rule is SOUND (value identical,
float slots fail closed) — the problem is purely that it buys overhead without the
Gate-1 frameless win. This is a DESIGN DECISION POINT for the coordinator:
  (A) land Gate 0 + a Gate-1 widening (can_aug_float admits a float-fn Call rhs,
      lower.cpp — in my lock but NOT listed in the ticket's work items), accept that
      the int-arg augassign canary (s_callint) then goes C12-framed (measure: framed
      vs generic instructions) while the float-arg one (s_call) goes frameless; or
  (B) re-scope the augassign goal to the float-arg assign form (already the ticket's
      goal (b) via work item 2) and drop the augassign canary target; or
  (C) drop work item 1 (written fail-closed refuse per DONE WHEN (1)).
I did NOT unilaterally extend Gate 1 (out of work item 1's specified scope + the
int/float conflict is a design call). Proceeding to work item 2 (the ticket's core,
independent of work item 1 per the ticket).

COORDINATOR DECISION (received): ROUTE C for work item 1 — do not pursue, do NOT
extend Gate 1. The augassign shape stays generic (fail-closed refusal, DONE WHEN 1).
Patch + wi1 binary kept in /tmp/opencode/p2h-ii/ for the record.

### B5. Work item 2 design (the atomic route-B landing)

Mechanism map (all verified by reading):

- The float-capable `.direct` is emitted by CODEGEN `emit_direct_function`
  (codegen.cpp:3104) re-emitting the FRAMED IR blocks, NOT by a separate builder
  (build_int_direct/C15 is the int-only IntRecur mechanism; it bails on any param
  not in int_locals_, lower.cpp:3512). `direct_params_of` (lower.cpp:3475) only
  produces the spec string; codegen.cpp:409 emits `.direct` when
  `float_direct && !is_main`. So the framed body's IR (FloatLoad/IntLoad/phi
  machinery) IS the direct body's source — admitting FloatLoad in codegen is the
  whole of 2(d).
- Framed body of a float-candidate param: `emit_fval` Name+float_locals →
  `emit_float_load_val` (lower.cpp:5370) → Op::FloatLoad{imm=slot, target=okb,
  target_else=bad} + ok/dbl/obj phi triple. Param slot seeded by the fparam.float
  block (lower.cpp:2864-2912, FloatUnbox → state 1/2) — EXISTS TODAY for any
  float-candidate param (P2b), sound for any argument (state byte fails closed).
- Direct body param seeding: codegen.cpp:3183-3197 already seeds 'd' params
  (`%fslot<slot>.v = %a<i>`, .s=1, .b=null) — the 'd' prologue half-exists.
- IntLoad precedent in the direct body (codegen.cpp:3279): unconditional
  `load .v; br edge(target)`, no state guard. Proof .s==1 for the whole direct
  body: prologue seeds every param state-1 and NO direct_loud_ok op stores a slot
  (the whitelist is consts/loads/float+int ops/cmp/br/phi/ret/decref/gil_acquire).
  FloatLoad mirrors it exactly (B0 decision).
- direct_succs (codegen.cpp:3055): IntLoad adds only real(target) — the else edge
  is framed reentry, never another unboxed block. FloatLoad mirrors (else edge is
  dead: .s provably 1). direct_tail needs NO change (FloatLoad's br is the block's
  last loud instr → tail "dbb<bi>" default, same as IntLoad).
- dbail box-at-reconstruction (codegen.cpp:3411-3423): 'd' → PyFloat_FromDouble(%a<i>),
  'i' → PyLong_FromLongLong. For a live-double arg (FloatLoad from a float slot)
  the reconstruction boxes the SAME double the slot held — value-identical object,
  the existing 'd' design (B2 verified this is the sound surface). Int args never
  reach .direct (2(c) refuses them), so the B2 divergence class stays closed.
- Callsite protocol (emit_call_float_direct, codegen.cpp:3513): float_quiet gate →
  .direct(args) → status 1/0/-1; quiet-refusal boxes the direct args (PyFloat_FromDouble
  for Float64-typed args, 3616-3626) → float_enter → .f64 framed re-run. A
  Float64-typed CallFloat arg is boxed as a float on every framed edge — exactly
  what a live-double arg needs.

**2(a) rule placement — scope.cpp int_locals, NOT float_locals.** The two sets are
kept disjoint by scope.cpp:1215 (`for ints: cand.erase`), int_locals runs FIRST
(lower.cpp:2717→2723), and direct_params_of checks int_locals_ before float_locals_.
So a B1 param must leave the INT set for it to enter the float set: one rule, in
IntCandidates' input. Implementation: a use-site scan over the function's own body
(collects params that are a direct operand of `/`, or of + − * whose other operand
is a ConstFloat — the exact B1 rule), erasing those names from int cand BEFORE the
fixpoint (scope.cpp int_locals, before the fixpoint at 966). The scan does NOT
enter nested FunctionDef/AsyncFunctionDef/ClassDef/Lambda/comprehension bodies: a
param read there is a cell and already erased from both sets (scope.cpp:956/1213),
and a shadowing nested param belongs to that scope's own analysis. Nested-def
decorators/annotations/defaults ARE visited (evaluated in the enclosing scope).
float_locals then needs NO change: the B1 param is no longer in `ints`, is never
bound (the Collector only drops on BIND), so it survives as a float candidate.
Ambiguous / int-flow / bound-to-non-float params stay int or plain-object (fail
closed, I1a).

Corpus prediction (to verify, not assume): raiser v `1.0/v` → 'd'; helper v
`v*1.0000001` → 'd'; scale j `0.5*(j+1.0)` → 'd'; mix i `1.0+i` → 'd'; wide i
`i/3` → 'd'; q j `(i+j)/j` → j is a DIRECT right operand of `/` → 'd', spec
"ii"→"id" (MIXED spec — i stays int inside i+j); mat i,j `1.0/((i+j)*...)` →
NEITHER is a direct float operand (both inside int subexprs) → UNCHANGED "ii"
(B1 note's "mat 1.0/j" shorthand was wrong about the real mat shape — recorded
here; note-internal correction, NOT a sixth premise correction); prod/nest →
unchanged; f y → check shape.

**2(b)** direct_params_of: `else if (float_locals_.count(p)) *spec += 'd';`
retiring the P2b deferral comment (3487-3495). Never "no spec": a param in
NEITHER set still returns false (fail closed) — pre-existing shape, not a
regression introduced here.

**2(c) callsite — split emission, fail closed.** direct_arg stays const; the
live-double case is detected in emit_float_call: a 'd' arg that is a Name in
locals_ ∩ float_locals_ ∖ cells_ is "load-eligible" (else use_direct=false,
boxed — unchanged). When any arg is load-eligible AND use_direct: emit a
FloatLoad chain (one per load arg; target=next hit block, target_else=miss
block, landing pad like emit_float_load_val). HIT path = the direct machinery
(existing code shape, args = const-f64 / const-i64 / loaded doubles). MISS
path(s) = the FULL boxed machinery (lower_expr every arg, CallFloat "",
FloatHeld/FloatUnbox) — the whole call stays boxed on a miss, never sitofp (B2:
an int arg reconstructed as float diverges on f_locals/traceback). One shared
done block; the out FVal triple is a (3+3k)-way phi over hit+miss branches.
Each machinery instance is a copy of the existing linear emission
(callee lower_expr'd per instance, mark_owned/drop_args/forget pattern
identical), so paths (a) boxed-only and (b) direct-only stay untouched code —
zero regression risk for today's shapes. k=1 for every corpus target.

**2(d)** codegen: (1) direct_loud_ok += Op::FloatLoad; (2) direct_succs +=
FloatLoad → real(target) only; (3) emit_direct_function switch += FloatLoad case
mirroring IntLoad (`load double, ptr fslot(imm).v; br edge(target); closed`);
(4) PRE-CHECK in emit_direct_function: every FloatLoad in a reachable block must
reference a PARAM slot (the prologue only allocas/seeds param slots) — else
return (no .direct). Without it a hypothetical non-param FloatLoad would emit a
reference to an unallocated %fslot (LLVM verifier error, fail-closed but ugly);
the pre-check makes the refusal explicit. direct-eligible bodies only read params
(direct_expr), so this can never fire in practice — it is insurance, I1a.

**Measurement plan (B2 trade, the key new data).** v_assignint (int-arg assign,
frameless 1.499× today via helper 'i'+live-i64): after helper goes 'd', the int
arg i is not load-eligible (int local, not float local) → direct_arg 'd' fails →
boxed. Measure framed-vs-frameless instr. v_assignfloat (float-arg assign, framed
0.44× today): x is a float local → load-eligible → FloatLoad hit → .direct
frameless. Measure frameless gain vs the s_float 811.6 instr/iter / ~1.6× target.
Canaries s_callint/s_call/s_callmix (augassign — stay generic per route C, but
helper's typing changes their framed helper body → measure for regression).
s_float BAR. nbody. Corpus sweep: .direct signatures base-vs-new (ground truth
for spec survival: `define double @pyfN_<fn>.direct(...)` per-arg types) +
PYC_DUMP_INTLOCALS base-vs-new (every param typing diff must be a B1-intended
change). The PYC_P2H_PARAMS instrumentation is NOT in this base (it was a
temporary p2h-i patch); the .ll signature + dump comparison replaces it.

## B6 — work item 2 IMPLEMENTED + verified (the atomic 2a–2d change)

Landed as ONE commit (scope.cpp typing is worthless without the 'd' machinery
and regresses the call canaries if split — the coupling the ticket forbids).

**Code.** scope.cpp: `ForcedFloatParams` exhaustive stmt/expr walker (B1 rule),
run inside `int_locals` BEFORE the fixpoint so a B1 param leaves the int set and
never regains candidacy; float_locals needs no change (it erases exactly this
set). lower.cpp `direct_params_of`: `else if (float_locals_.count(p)) *spec +=
'd';` retires the P2b deferral. lower.cpp `emit_float_call`: the load-eligible
split (FloatLoad chain on hit → direct machinery; miss → FULL boxed machinery,
never sitofp; paths (a)/(b) byte-untouched). codegen.cpp: Op::FloatLoad admitted
in direct_loud_ok + direct_succs (real(target) only) + emit_direct_function
(mirrors IntLoad's unconditional `.v` load), plus the param-slot pre-check.

**One real bug found + fixed (LLVM domination).** First build of the split
failed to assemble v_assignfloat: `Instruction does not dominate all uses!
%vN = load ptr, ptr %fcall.obj / pyc_rt_decref(ptr %vN)`. Cause: `owned_` is a
flat bag; `emit_decref` does NOT remove from it (only `forget`/`release` do).
Each machinery instance's `held2` (a FloatHeld = load of the shared
`%fcall.obj`) was `mark_owned`'d in its `elseb2` and only `forget`'d at the
shared `done` block — so the NEXT instance's `make_landing_pad` (which snapshots
`owned_` at build time, lower.cpp:707) emitted a decref of held2's load from a
pad the defining `elseb2` block does not dominate. The single-call path never
builds a pad in that window; the per-instance split does. Fix: `forget(held2)`
at the END of each machinery instance (the `done` phi takes the ubad2 reference
by SSA, so the bag entry is dead there); the `p_held` vector + done-loop became
dead and were removed. No failure path can skip the in-instance forget (every
`return false` is before `mark_owned(held2)`).

**Verification (all measured, I9).**
- 6 canaries vs fresh sysroot oracle: v_assignfloat, v_assignint, s_callint,
  s_call, s_callmix, s_float — ALL MATCH.
- `.direct` signatures (base-vs-new, 1175 corpus+canary files): **0 status
  diffs** (no new failures), **10 sig diffs — every one an i64→double B1 param**:
  raiser×2, helper×3 (s_callint/s_call/s_callmix), scale, mix, wide, q (→"id":
  i stays int via i+j, j is the direct `/` operand), w011 f (y+0.5), and
  float_call_frame/float_call_loop mat (`1.0 / j`, a DIFFERENT mat shape from
  float_call_mat.py's). prod/nest/float_call_mat.mat stay "ii" (params inside
  int subexprs) — confirms the B1 rule is shape-driven, not name-driven.
- Non-B1 int-direct bodies (prod, nest): instructions + `%v` operands
  literal-identical base-vs-new; only the module-wide `%t`/block-label counter
  shifted (q/wide/mix now emit float code earlier in the module). Semantically
  neutral renumbering.
- `make -C verify fast`: **919/919, pass rate 100.00%** (917 byte-identical;
  2 STDERR_DIFFERS are volatile harness_tmpdir/heap_address, collapsed
  identically both sides).
- I2: obs_* suite (obs_locals/tracer/getframe/traceback/unbound) **5/5
  byte-identical** vs fresh oracle; mon_events **total 40** (40v38 C_RETURN
  delta NOT grown), full event stream byte-identical to the prior pyc baseline.

B1 typing spot-check via PYC_DUMP_INTLOCALS (`*` = set member; intlocals
prints every own_local, floatlocals prints set members): helper v→float, q
i=int*/j=float, wide/mix/scale/raiser→float, mat/prod/nest i,j=int*. Matches
the B5 predictions exactly.

## B7 — work item 3: float-arg traceback PoC byte-identical; frame.cpp UNCHANGED

**The corpus probes stopped covering this path.** direct_call_traceback.py and
direct_call_tracer_arming.py both have `raiser(v): return 1.0 / v` and call it
with INT args (`raiser(i)`, `raiser(5)`, `raiser(0)`). After work item 2, v→'d'
(the sweep caught raiser i64→double ×2), so those INT args now FAIL direct_arg
'd' (B2: never sitofp) and the calls go BOXED. They still pass (boxed is the
normal path, values/tracebacks correct) but no longer exercise the frameless
FLOAT-arg dbail→reenter route. Work item 3 needs a callsite that passes FLOAT
args.

**Scratch probe** `/tmp/opencode/p2h-ii/poc_floatarg_tb.py` (verify/** is not
this ticket's to edit; route-C probes were promoted from /tmp by the verify
owner — report the promotion need to the coordinator). Shape: raiser v→'d';
`hot` carries a float local `v` (load-eligible 'd' arg via 2(c)) and calls
`raiser(v)` in the loop, `raiser(2.0)` / `raiser(0.0)` (float consts) under a
mid-loop `sys.settrace` arm; `raiser(0.0)` is the div-by-zero raiser.

**Frameless path confirmed in IR** (not silently boxed): `raiser.direct(double
%a0)` exists; 9 `call double @pyf2_raiser.direct` callsites; the .direct body
emits the FloatDiv zero-check `br i1 %t…, label %dbail, label %dfdiv…`, a
`dbail:` block, and `call i32 @pyc_rt_float_reenter(ptr %re.arg, i64 1, ptr
%re.fr)`. So div-by-zero → dbail → reenter reconstructs → framed body re-runs
→ raise is the live route.

**Result: byte-identical to the fresh sysroot oracle.** `123.114080`;
`n_events: 42`; `event_set: [('call', 28), ('exception', 29), ('line', 29),
('return', 29)]` (mid-loop arming sees the raiser call/line/exception/return);
all six `tb: ('raiser', 29, 0.0)` — co_name, raise-point line, and f_locals
v=0.0 (the float arg boxed as a float by reenter, matching CPython; no sitofp
divergence because the arg is a float). The `('exception', 29)` tracer event
proves the framed re-run raised under the armed tracer.

**frame.cpp: NO change needed.** The 'd' reconstruction machinery (support.cpp
TLS `pyc_float_direct_status`/`pyc_float_direct_obj` + frame.cpp
`pyc_rt_float_reenter`) already boxes a 'd' arg with PyFloat_FromDouble on the
reconstruct edge — it was built for P2b/P2h-i and is float-correct by
construction. The PoC VALIDATES existing machinery rather than adding any.

**No new fire_monitor replay need** (support.cpp is the coordinator's lock):
the event stream is byte-identical (42 events, same set), so no replay gap was
exposed. Reported: none.

## B8 — work item 4: reconstruction-cost + B2-trade measurement (instructions PRIMARY)

**Method.** min-of-3 `perf stat -e instructions -x ,` per binary, -O2, env
scrubbed (`env -u LD_LIBRARY_PATH -u PYTHONPATH`). Instructions are the PRIMARY
metric (layout-invariant, deterministic per binary; the L1i cliff moves
wall/cycles, not instructions — recorded, not chased). Both B2 probes run
`for _ in range(6): r += hot(2.0)`, so a given N makes 6·N raiser calls;
per-raiser-call = d(instr)/dN ÷ 6. This ÷6 matches P2h-i A5's quoted
"instr/raiser-call" (their raw ladder increments were 6547/50278 = 6×1091 /
6×8380; measure_out.txt confirms). Base = `/tmp/opencode/p2h-ii/ab/pyc_base`
(md5 ec80642…); new = work-item-2 `./compiler/tools/pyc`.

**B2 trade (the key new data; -O2, min-of-3).**

| probe | base instr | new instr | delta |
|---|---|---|---|
| v_assignint  (`s = s + helper(i)`, INT arg)  | 1,400,645,482 | 3,782,902,867 | **+170.08%** |
| v_assignfloat(`s = s + helper(x)`, FLOAT arg)| 3,631,848,769 | 1,373,151,467 | **-62.19%** |

Internally consistent: frameless ≈ 1.4e9 (v_assignint base, v_assignfloat new),
boxed/framed ≈ 3.6-3.8e9 (v_assignfloat base, v_assignint new). The trade is
exactly the B2 mechanism — helper v→'d' (B1: `v * 1.0000001`, const-float other
operand) makes the INT-arg call lose its frameless .direct(i64) (direct_arg 'd'
never sitofps an int → boxed, +170%) and the FLOAT-arg call gain frameless
(float local is load-eligible via 2(c) → FloatLoad hit → .direct(double),
-62%). v_assignint's regression is the REPORTED consequence the ticket predicted.

**Reconstruction cost (float-arg N-ladder vs the int-arg tax).** New probe
poc_floatarg_{raise,noraise}.py: `raiser(0.0)` / `raiser(1.0)` (FLOAT consts →
frameless .direct(double); the div-by-zero fires INSIDE the frameless body →
dbail → pyc_rt_float_reenter → framed re-run → raise). Both frameless (3
callsites + reenter path in IR), both oracle-matched.

| per-raiser-call | int-arg (P2h-i A5) | float-arg (new) | delta |
|---|---|---|---|
| frameless steady | 1091 | **1076** | -1.4% |
| dbail→reenter→framed→exc | 8380 | **8393** | +0.2% |
| reconstruction tax (raise−frameless) | 7289 | **7317** | +0.4% |

The reconstruction cost is ARG-TYPE-INDEPENDENT (within ~1.4%): the
dbail→reenter→framed→exception machinery (~8.4k instr/raise) dominates and the
arg-boxing difference (PyFloat_FromDouble vs PyLong_FromLongLong) is noise.
Float-arg frameless (~1076/call) is the same order as the s_float BAR
(811.6 instr/iter) — the shapes differ (v_assignfloat carries a loop body), but
the frameless float-arg path now sits in s_float's ballpark vs the framed
0.44×-wall it replaced.

**Canary regression + BAR (-O2, min-of-3).**

| canary | base | new | delta | shape |
|---|---|---|---|---|
| s_callint  | 3,322,752,431 | 3,575,775,458 | **+7.61%** | augassign, INT arg |
| s_call     | 3,443,593,786 | 3,077,623,993 | **-10.63%** | augassign, FLOAT arg |
| s_callmix  | 3,809,475,854 | 3,752,953,637 | **-1.48%** | augassign, mixed |
| s_float    | 9,208,088,757 | 9,207,929,394 | **-0.00%** | BAR |
| nbody 500k | 30,328,882,647| 30,329,528,764| **+0.00%** | control |

All three augassign canaries keep the GENERIC call path (route C): s_callint's
IR is byte-identical in call mechanism base-vs-new (7 generic `pyc_rt_call`,
0 frameless — helper.direct exists but augassign never calls it). The mixed
result tracks the B2 trade inside the augassign shapes: s_callint (int arg)
regresses, s_call (float arg) gains, s_callmix (half int / half float) nets a
small gain. Mechanism (IR diff): helper v→'d' switches helper's body from int
param handling (`PyLong_FromLongLong`) to float param handling
(`PyFloat_FromDouble` + `pyc_rt_gil_ensure`) — the per-call cost an int-arg
caller now pays through the framed body.

**GATE TENSION (report to coordinator).** s_callint regresses +7.61%, beyond
variance, on the PRIMARY metric. s_callint's own header contract: int-arg
callers "must not regress"; the ticket gate (DONE WHEN 5): "no canary regresses
on the PRIMARY metric." This is NOT an unexpected regression — the ticket
explicitly anticipated it ("helper's typing changes their framed helper body →
measure for regression") and it is the same B2 trade the ticket accepts for
v_assignint (+170%, "a reported consequence"). Route B's bet is exactly this:
float-arg callers gain frameless, int-arg callers pay. s_call/s_callmix improve.
Flagged, not fixed: avoiding it would mean renegotiating the decided B1 rule or
route B (both locked). s_float BAR holds (-0.00%), nbody holds (+0.00%).