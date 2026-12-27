# P2f H1 — callee param typing: verdict + design/soundness analysis

**Verdict: FALSIFIED as the dominant fix. Ceiling ~183/iter (~6% of the s_call
call overhead), measured. The sound implementation is not adopted (risk/reward);
the naive implementation is rejected by the fail-closed control.** This is a
written falsification per hypothesis (ticket work item 4), backed by the
differential in `notes/p2f-quantification.md` §2.

## 1. The hypothesis (ticket)

> H1 (param typing) — the dominant term. A float-context param of a
> float-returning function unboxes as a float ... This affects EVERY
> float-returning function.

The ticket's decomposition called callee param boxing the **DOMINANT** term of
the 3123/iter s_call call overhead.

## 2. The discriminating measurement (falsification)

The s_call family differs ONLY in the argument type to
`helper(v): return v * 1.0000001`. So the differential isolates the float-arg
param penalty exactly (`notes/p2f-quantification.md` §2):

| | pyc instr/iter |
|---|---|
| s_call (float arg) | 3935.2 |
| s_callint (int arg) | 3752.1 |
| **float-arg param penalty (s_call − s_callint)** | **183.1 (~6% of 3123.7)** |
| call overhead paid EVEN WITH INT ARGS (s_callint − s_float) | 2940.5 (~94%) |

Profile confirmation (`perf record -F 3997`, §3 of the quantification notes):
`PyNumber_Multiply` (the boxed float mul) is **1.02% and absent in s_callint**;
`pyc_rt_slot_take` — which the ticket attributed to param boxing — is part of
the param SEED, paid by EVERY call (s_callint pays MORE: 1.92% vs 1.42%).

**The ticket's "DOMINANT" premise is contradicted.** ~94% of the call overhead
is the call boundary + frame publish, paid regardless of arg type. Param typing
cannot touch it.

## 3. Why the param is an int candidate at all

`helper(v)`: `v` is a named parameter, never rebound, used only in a float
context (`v * 1.0000001`). `int_locals` (scope.cpp:715) keeps named params by
design ("A named parameter stays ... IntLoad fails closed when that object is
not an exact i64", scope.cpp:931). `float_locals` then erases it (scope.cpp:1215:
`for (const std::string& n : ints) c.cand.erase(n)`) — int candidacy wins, so
`v` is int-only. Called with a float, the int-slot seed's `IntUnbox` fails
(state 2), and the float-context load (`emit_int_name_fval`, lower.cpp:5670)
does `IntLoad` → fail → `load_bad` → `LoadLocal` → boxed `PyNumber_Multiply`.
That chain is the 183/iter.

(Control contrast: `hot`'s `x` is REBOUND to a float — `x = x * 0.9999999` — so
IntCandidates drops it and it is already float-typed; `x` pays no penalty. Only
`v`, never rebound, is the int-candidate-float-arg case. So 183/iter is the
entire H1 headroom for s_call, not a part of it.)

## 4. The three H1 variants, each tested against the fail-closed control

The hard constraint (ticket): "keep int-arg callers sound AND non-regressed."
The control is `s_callint` (baseline 0.550×, 3752/iter) and `s_callmix`
(0.440×).

### (a) "Drop from int candidacy when used only in float contexts" (scope.cpp)
`v` becomes float-typed. **Predicted and the reason it is rejected:**
- s_call (float arg): `FloatUnbox(x)` succeeds → unboxed fmul. **Improves
  toward 3752/iter** (recovers the ~183).
- s_callint (int arg): `FloatUnbox(i)` FAILS → state 2 → boxed
  `PyNumber_Multiply`. **Regresses toward 3935/iter** (loses the ~183).

A straight swap: the control `s_callint` regresses by ~183/iter (~5%, well
beyond the ~1% run variance). **The fail-closed contract rejects it.** This is
exactly why "the fail-closed int-candidacy default exists" (ticket).

### (b) "FloatUnbox in the .f64 entry"
The `.f64` entry is the second entry of a float-return function, used by the
float-call path. In s_call the call `s += helper(x)` is **boxed** at base
(`can_aug_float`/`is_float_expr` has no `Call` arm — P2e H1), so the OBJECT
entry runs, not `.f64`. FloatUnbox in `.f64` alone does not reach s_call.
Reaching it requires widening the call gate (P2e measured dispatch-neutral),
and the gate is syntactic — it routes `s += helper(x)` AND `s += helper(i)`
alike — so `.f64` param typing faces the **same** fail-closed swap as (a). Not
a separate sound design.

### (c) Dual representation (the only sound version) — NOT adopted
Give a float-context param of a float-returning function BOTH an int slot and
a float slot (or extend the int slot with a "state 3 = unboxed float" + a `.f`
field). Seed: `IntUnbox` → int-state-1; on fail `FloatUnbox` → float-state-1;
on fail → boxed-state-2. Float-context load reads the float rep; int-context
load reads the int rep.
- s_call (float arg): float-state-1 → unboxed fmul. **Improves ~183/iter.**
- s_callint (int arg): int-state-1 → sitofp+fmul. **No regression** (current
  fast path preserved).
- s_callmix: int iters → int rep, float iters → float rep; no state thrash.
  (Possibly improves the 0.440× control — a bonus, not a requirement.)

This satisfies the fail-closed contract. **But it is not adopted**, for:
1. **Ceiling ~183/iter (~6%)** — the same bound as (a)'s s_call gain. It
   cannot reach oracle parity (1143/iter needs a 3.4× cut) and cannot unlock
   the nqueens opportunity (which needs native call-heavy shapes to WIN, not
   6% better).
2. **Risk to a core invariant.** It changes the slot state machine
   (emit_entry_prelude islot/fslot layout, the int param seed lower.cpp:2810,
   emit_int_load codegen.cpp:1881, the float-context load
   emit_int_name_fval lower.cpp:5670, publish + mirror sweep). The ticket's own
   constraint: "the slot state bytes stay the runtime guard." A wrong state
   transition is a silent-wrong-answer (I1) surface affecting EVERY
   float-returning function.
3. **The premise is falsified.** Shipping a complex core-invariant change for
   a measured 6% — when the ticket believed it was the dominant term — does not
   pay for the risk. Charter priority: correctness > completeness >
   performance; "a faster program that disagrees with CPython is a wrong
   program."

A prototype was NOT built: the differential already measures both endpoints
(s_call 3935 = the boxed path; s_callint 3752 = the unboxed path), so a
prototype could only confirm "yes, ~183/iter is recoverable" — which the
differential establishes more directly, without putting the slot machinery at
risk. This is recorded as a deliberate, measured refusal, not an untested one.

## 5. Soundness note (for the record — every frame-observation path)

Had (c) been implemented, the frame-observation paths it must preserve (the
P2 work-item-2 pattern):
- **locals()/vars()/f_locals**: the param's boxed mirror must stay correct. The
  float rep (state 3 / fslot) must still publish a boxed float into the frame
  slot on observation (the existing publish path keys off `.d` dirty + the
  mirror sweep). A new state must not omit the param from locals().
- **getframe / traceback**: f_locals of the callee frame must show `v` as the
  original arg object (int or float) — the mirror, not the unboxed rep.
- **sys.settrace / sys.monitoring LINE + PY_START/PY_RETURN**: unchanged (the
  call still creates a real frame; only the param's internal rep changes).
- **deopt both directions**: int→float and float→int arg mixes (s_callmix) must
  take the boxed path transparently when the rep does not match (I1). The
  state byte is the guard; a value that is not the expected type at some point
  must never read the wrong rep.
- **obs_* suite** (obs_getframe, obs_locals, obs_traceback, obs_tracer,
  obs_unbound) must stay byte-identical to the oracle.

None of these were exercised, because the change was not made.

## 6. Contradiction of the ticket premise (recorded)

The ticket's §"The problem" states callee param boxing is "DOMINANT" and
attributes `pyc_rt_slot_take` (4.3%) to it. Measured: slot_take is seed
overhead paid by every call (higher in s_callint than s_call), and the
float-specific terms total ~183/iter (~6%). This is the third correction to the
premise chain (P1 corrected twice, P2e corrected it twice more per the ticket);
it is recorded here per work item 4 ("anything that contradicts the ticket's
premises — say so").