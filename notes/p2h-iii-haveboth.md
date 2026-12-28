# P2h-iii (Option 2) — "have both": recover the int-arg win WITHOUT losing the float-arg win

**Status: DEFERRED (not started).** Written 2026-12-28 as a pickup note after
P2h-ii landed Option 1. A future agent (or the coordinator) can pick this up
without re-deriving the analysis. Base it on the P2h-ii merge on `devel`.

## Why this exists (the trade P2h-ii accepted)

P2h-ii work item 2 (WI2) landed the atomic route-B change: a param used as a
direct float operand (`/`, or `+ - *` with a const-float other operand) becomes
a float candidate, `direct_params_of` emits `'d'`, and the float-arg assign call
(`s = s + helper(x)`) is now frameless. Verified sound (corpus sweep: no function
lost direct eligibility; obs_* 5/5; mon_events not grown; verify fast 919/919).

**But one helper = one param typing.** Typing helper `'d'` (required for the
float-arg win) intrinsically makes int-arg callers pay through helper's framed
body. Measured (instructions PRIMARY, -O2, min-of-3, coordinator-reproduced):

| shape | base | WI2 | delta |
|---|---|---|---|
| v_assignfloat (`s = s + helper(x)`, FLOAT arg) | framed 0.44x | frameless | **-62%** (the win — KEEP) |
| s_call (augassign, FLOAT arg) | generic | generic, faster body | **-10.63%** (the win — KEEP) |
| v_assignint (`s = s + helper(i)`, INT arg) | frameless 1.499x | boxed | **+170%** (the loss — RECOVER) |
| s_callint (augassign, INT arg; P2f control) | generic | generic, slower body | **+7.62%** (the loss — RECOVER) |
| s_callmix | generic | generic | -1.48% |
| s_float (BAR) / nbody | — | — | +0.00% (hold) |

s_callint's +7.62% violates its "int-arg callers must not regress" contract and
P2h-ii DONE WHEN-5. The user accepted this trade (Option 1) to bank the verified
float-arg win. **This note is the path to undo the trade without losing the win.**

## The two mechanisms Option 2 needs

The int-arg regression has TWO distinct causes, needing TWO distinct fixes:

### Mechanism A — multiple `.direct` variants (recovers v_assignint)

v_assignint regresses because helper is `'d'` and `direct_arg 'd'` refuses an
int arg (B2: never sitofp — see soundness). The int-arg assign callsite therefore
falls to the boxed path.

**Fix:** emit BOTH an `'i'` and a `'d'` `.direct` body for a function, and let the
callsite dispatch on the argument it actually holds: int arg -> `.direct(i64)`
(frameless, as before WI2); float arg -> `.direct(double)` (frameless, the WI2
win). This makes v_assignint frameless again AND keeps v_assignfloat frameless.

- Where: `emit_direct_function` (codegen.cpp:3104) currently emits ONE `.direct`
  per `direct_params_of` spec. It would emit one per spec in the param's
  candidate set ({'i','d'} when a param is both an int local candidate and a
  forced-float param — the B1 boundary case). The callsite (`emit_float_call`
  load-eligible split, lower.cpp) picks the variant matching each arg's type.
- Emission policy: only emit the second variant when the function has BOTH an
  int-arg and a float-arg callsite in the module (else code bloat with no caller).
  This needs a cross-function callsite survey before emission — a real design point.
- The `'i'` variant's dbail reconstruction must box with `PyLong_FromLongLong`
  (preserve int-ness), the `'d'` variant with `PyFloat_FromDouble` (codegen.cpp:3411-3423
  already keys this off `direct_params[i]`). No change needed there — just emit both.

### Mechanism B — framed-body int-arg fast path (recovers s_callint; UNCERTAIN)

s_callint is the AUGASSIGN form (`s += helper(i)`). It stays GENERIC (route C:
Gate 1 blocks augassign from C12) and calls helper's FRAMED body. With helper's
param a float candidate, the framed body's FloatLoad state machine handles an int
arg via state-2 (boxed object) -> conversion + `pyc_rt_gil_ensure`, which costs
more than the old int-local handling. **Multiple `.direct` variants do NOT help
s_callint** — it never calls `.direct`; the cost is in the framed body.

**Fix (the uncertain part):** give the framed body's FloatLoad a cheap path for
"float-candidate slot holding a PyLong" — an inline int->double conversion with
the existing range check (deopt outside +/-2^53), instead of the state-2 boxed
path + gil_ensure. Precedent: `emit_num_operand` (lower.cpp:9827) already does
range-checked int->double for int exprs entering float ops.

- **Payoff is UNPROVEN.** Measure the framed-body int-arg cost (s_callint IR /
  instructions) before and after this change. If the gil_ensure / state-machine
  cost is not recoverable this way, s_callint stays regressed and Option 2 only
  recovers v_assignint (mechanism A) — still worth it, but scope it honestly.
- This is new code in the FloatLoad state machine (lower.cpp `emit_float_load_val`
  :5370 / codegen.cpp `emit_float_load` :2390) — the highest-risk surface in
  Option 2. It touches the observation-critical slot state machine; it MUST be
  fail-closed and range-checked (I1).

## Soundness constraints (non-negotiable — these are the I1 surfaces)

1. **B2 (reconstruction divergence):** an int arg must NEVER be sitofp'd into a
   `'d'` `.direct`. The dbail path boxes incoming direct args by spec
   (`'d'` -> PyFloat_FromDouble, `'i'` -> PyLong_FromLongLong, codegen.cpp:3411-3423);
   a float-boxed arg where CPython's frame holds an int diverges in `f_locals` /
   traceback repr. The `'i'` variant exists precisely so int args keep int-ness.
2. **Dispatch must be type-exact:** picking the wrong variant for an arg (e.g. a
   float into `.direct(i64)`) is a silent wrong answer. The dispatch keys off the
   arg's static type (int local vs float local) + the state byte at runtime; a
   runtime type miss must deopt to the boxed path, never guess.
3. **Framed-body fast path (mechanism B) must be range-checked:** int->double
   conversion outside +/-2^53 deopts (emit_num_operand precedent). Within range
   sitofp is exact and `float_add(sitofp a, sitofp b) == sitofp(a+b)` for
   |a|,|b| <= 2^53 (B1's value-preservation argument).
4. **Fail closed everywhere (I1a):** ambiguous typing / unimplementable dispatch
   -> keep the current (WI2) behavior, never diverge.
5. **No I3 violation:** the callsite variant dispatch is on the arg's TYPE (a
   static property), not a method-name dispatch chain. It extends the existing
   `direct_arg` kind dispatch, not a new mechanism.

## Baseline to build on

- P2h-ii merge on `devel` (WI2 commits 62b2982/6369e57/6467ab9 + the integration).
- Measured trade table above (coordinator-reproduced; `notes/p2h-ii-findings.md`
  B5-B8 for the full analysis + method).
- Corpus sweep baseline: 20 body-ok functions (P2h-i A3); WI2 changed 10 `.direct`
  sigs (all B1-intended i64->double). Re-sweep against THIS, not the pre-WI2 base.
- The B1 rule (scope.cpp `ForcedFloatParams` walker) decides which params are float
  candidates. Option 2 does NOT change the B1 rule — it adds the `'i'` variant
  alongside `'d'` for boundary params, and the framed-body fast path.
- Scratch probes: `/tmp/opencode/p2h-i/v_assign{int,float}.py`; canaries
  `verify/perf/canary/s_call{,int,mix}.py`, `s_float.py`.

## Gates (same as P2h-ii, plus the recovery targets)

- **s_callint must NOT regress** (the whole point — it is the control being
  recovered). Measure instructions base-vs-change; target: back to the pre-WI2
  level (within variance).
- **v_assignint restored to frameless** (~1.499x; measure instr back to ~1.4e9).
- **v_assignfloat / s_call KEEP their WI2 win** (do not regress the float-arg gain).
- Corpus sweep (no eligibility loss; every `.direct` change intended); verify fast
  919/919; obs_* byte-identical; mon_events not grown; BAR (s_float >= 1.0x);
  nbody no regression. Instructions PRIMARY (PERF_PLAN §Measurement protocol).

## When to pick this up

- When the int-arg regression becomes unacceptable (a real workload hits the
  int-arg assign/augassign shape, or the s_callint control violation is no longer
  tolerable), OR when the float-arg win is proven out and the trade is revisited.
- NOT urgent: no published workload is affected (nbody +0.00%; the shapes are
  canaries/scratch). Option 1 is a stable, verified place to stop.

## Effort / risk estimate

- Mechanism A (multiple variants): moderate. The `.direct` emission + dbail
  boxing already key off the spec; the new work is the callsite dispatch + the
  cross-function emission policy. Risk: dispatch correctness (I1) — gated by obs_*
  + corpus sweep.
- Mechanism B (framed-body fast path): higher risk. It touches the observation-
  critical slot state machine. Uncertain payoff (s_callint may not fully recover).
  Do A first (certain v_assignint recovery), then B (uncertain s_callint recovery),
  measuring B's payoff before committing to it.