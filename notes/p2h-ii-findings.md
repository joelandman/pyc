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