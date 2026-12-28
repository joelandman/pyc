# P2h-i findings — float-arg live-double direct_arg

**Ticket:** PERF_PLAN §P2h-i. **Worktree:** p2h-i @ dbe5020. **Agent:** SWE-compiler.

## Analysis log (incremental)

### A1. The float-arg assign shape's callee has an INT param (measured)

Compiled the scratch assign-form shapes (`/tmp/opencode/p2h-i/`):

- `v_assignfloat.py` (`s = s + helper(x)`, x float local): `pyc_rt_float_quiet`
  refs = 0, `pyc_rt_float_enter` = 4 → **framed only** (matches 0.44×).
  Callee `helper(v): return v*1.0000001` → `@pyf1_helper.direct(i64 %a0)`.
  `PYC_DUMP_INTLOCALS`: `floatlocals helper:` **empty**; `floatlocals hot: s x`.
- `v_assignint.py` (`s = s + helper(i)`, i live i64): `float_quiet` = 2,
  `.direct` call present → **frameless** (matches 1.499×). Same callee,
  `.direct(i64)`.

So in BOTH shapes the callee param `v` is an **int local** (spec `'i'`,
`.direct(i64)`). The difference is the CALL-SITE arg: live i64 (`i`, accepted
by `direct_arg` kind `'i'`) vs float local (`x`, rejected → framed).

### A2. Premise concern: is the `'d'` spec reachable at all?

`direct_params_of` (lower.cpp:3475) is the ONLY setter of `float_direct`.
It requires: body = Passes + exactly one `return <direct_expr>`, and every
param `int_locals_.count(p)` (else `return false`, the P2b `'d'` deferral).

scope.cpp (locked, read-only): `int_locals` KEEPS every named param
(C11/e75fc2d "named params became int candidates"); `float_locals` ERASES
the int set (scope.cpp:1215). A param escapes int_locals only by being bound
to a non-int (or captured/star/comp/locals-read) — but a binding is not a
`return direct_expr` body, and captured/star/comp/locals-read all disqualify
the function anyway.

**Reasoned conclusion:** in a direct-eligible function the body has no
bindings, so every param stays an int local ⇒ no param is ever a float
candidate ⇒ the `'d'` branch (work item 1b) and the live-double `direct_arg`
(1c, keyed on spec `'d'`) are **dead code**, and the float-arg assign shape
(callee param int) cannot be made frameless via the `'d'` machinery.

Float-candidate params DO exist in general (measured: `hot`'s param `x` is a
float candidate because `x = x * 0.9999999` rebinds it to a float) — but such
a function is never direct-eligible.

**This contradicts the ticket's premise chain** (the 5th correction, if it
holds). MUST VERIFY EMPIRICALLY before claiming (I9). Instrumenting
`direct_params_of` to dump per-param int/float status over the corpus.

### A3. CORPUS SWEEP — decisive (measured, 2026-12-28)

Instrumented `direct_params_of` (env `PYC_P2H_PARAMS`, read-only fprintf in
the param loop — fires for EVERY function whose body reaches it, i.e. every
`return <direct_expr>` function) and compiled the ENTIRE corpus
(919 language + 93 programs + 10 canaries + boundary/stress/concurrency/
realapp/known-gaps, `find verify/corpus verify/perf/canary -name '*.py'`).

Result (`/tmp/opencode/p2h-i/p2hp_corpus.txt`): **20 body-ok functions**,
every param `int=1, float=0`. Specs: `i`/`ii` only.

- params with `int=0` in a body-ok function: **NONE**
- params with `float=1`: **NONE**

Sample: `raiser v(int=1,float=0) spec=i` (both route-C corpus probes),
`mat i,j(int=1,float=0) spec=ii`, `helper v(int=1,float=0) spec=i`
(s_call/s_callint/s_callmix).

**VERDICT: the `'d'` spec is unreachable.** In a direct-eligible function the
body is one `return direct_expr` (+ Pass) — no bindings, no nested scopes — so
every param stays an int local (scope.cpp C11) and is erased from
`float_locals` (scope.cpp:1215). No param is ever a float candidate, so:

- work item **1(b)** (`direct_params_of` emits `'d'`) is **dead code**;
- work item **1(c)** (live-double `direct_arg`, keyed on spec `'d'`) is
  **dead code**;
- the float-arg assign shape's callee (`helper(v)`, int param, `.direct(i64)`)
  **cannot** be made frameless via the `'d'` machinery. The call-site float arg
  `x` cannot feed an `i64` `.direct` param without a lossy float→int conversion
  (wrong value, I1), and there is no double-param `.direct` to feed it.

Float-candidate params DO exist in general (measured: `hot`'s param `x` is a
float candidate — `x = x * 0.9999999` rebinds it to a float) — but such a
function has a binding, so it is never direct-eligible. The two conditions are
mutually exclusive.

### A4. Consequence — the route-B premise is false; design decision needed

The ticket's route B ("make the existing `.direct` body take a float arg")
presupposes a float-candidate param. There is none in any direct-eligible
callee, anywhere. The realistic routes to a frameless float-arg assign call
are BOTH outside this ticket's specified mechanism + locks:

- **Route A (caller-side arithmetic inline).** Substitute the pure-arithmetic
  callee body at the call site (`helper(x)` → `x * 1.0000001`), consuming the
  caller's double `x` directly — no `'d'` spec, no type mismatch. Needs the
  per-call quiet check + framed fallback re-emitted at the site (design §5
  rejected this as duplicating `emit_call_float_direct`, but route B is now
  shown unreachable). NOT specified in the ticket.
- **scope.cpp float-param typing** (let a direct-eligible callee's param be a
  float candidate). scope.cpp is LOCKED (P2h-ii) and is a program-wide
  float-typing change needing its own corpus/fail-closed/Lib-test gates.

**Asking the coordinator** which route (or re-scope) — not guessing.

### A5. Reconstruction-cost measurement (work item 3, int-arg PoC path)

The float-arg PoC (work item 2) is blocked by A3/A4, but the reconstruction
mechanism (`dbail` → `pyc_rt_float_reenter`) is identical for int- and
float-arg callees, and the existing route-C PoC + the P2h measurement probes
(`/tmp/opencode/p2h/meas/p2h_meas_{noraise,raise}.py`) exercise it on the
INT-arg raiser. Measured there (harness argv bug FIXED — N passed as argv[1],
not the probe path; the old run fell back to default N, killing the ladder).

Method: N-ladder, `perf stat -e instructions` min-of-3 (PRIMARY,
layout-invariant); wall = 1 warmup + 7 runs median `perf_counter` around
subprocess (secondary — L1i-cliff caveat, `notes/p2g-cuts.md` §cliff); env
scrubbed; probe = 6 `hot()` calls × N raiser calls, so
per-raiser-call = Δinstr/(6·ΔN) (amortized cross-check: noraise N=1e6
6.605G/6M ≈ 1091 ✓). pyc == oracle output on both probes.

| probe | shape | per-raiser-call (instr) | wall/raiser |
|---|---|---|---|
| noraise | frameless `.direct` (raiser(i)) | **1091** | ~42 ns |
| raise | dbail→reenter→framed re-run→raise→catch (raiser(0)) | **8380** | ~466 ns |
| **observation tax** | | **~7289 instr/call** | ~424 ns |

Raw ladder (per-N-unit Δ, dN=200K noraise / 50K raise; ÷6 = per raiser call):
noraise 6547.4 mean; raise 50278.3 mean. (`/tmp/opencode/p2h-i/measure_out.txt`)

Reading: the one-time frame reconstruction + framed re-run + exception path
costs ~7.7× the frameless call. This is the tax observation pays; it is the
number a future float-arg landing would have to amortize. **The steady-state
gain on the float-arg assign shape (target s_float 811.6 instr/iter) is NOT
measurable — that shape cannot be made frameless (A3/A4).**

### A7. GATE SWEEP — measured, 1175/1175 byte-identical (2026-12-28)

The ticket requires the sweep be run with the gate ON ("re-run the corpus with
the gate on and confirm no existing int-direct body changes — VERIFY, do not
assume"). Implemented the full work-item 1(a) — `Op::FloatLoad` admitted in
`direct_loud_ok` (codegen.cpp:3015), a `FloatLoad` case in `direct_succs`
(fast edge → target, slow edge → dbail), `direct_tail` (`fload<bi>`), and the
`emit_direct_function` switch (state-1 guard load of `.v`, slow edge → `dbail`,
I1: never guess). Built the gate-on compiler, stashed it, reverted the source,
rebuilt base. (First sweep attempt failed on a harness bug: the `/tmp` binary
copies could not resolve `pyc_parse`, which driver.cpp:584-587 finds
exe-relative; fixed with a `pyc_parse` symlink next to the stashed binaries.
The "determinism FAIL" was that compile failure, not real nondeterminism —
both binaries verified deterministic after the fix.)

Swept the ENTIRE corpus (1175 files: `find verify/corpus verify/perf/canary
-name '*.py'`) with BOTH compilers at `--emit-llvm -O0`, diffed every
(status, .ll) pair:

    SWEEP DONE: total=1175 diffs=0 (status=0)

**VERDICT: the gate is a measured no-op.** No existing int-direct body changes
— exactly the design's prediction (p2h-design.md:388-389 "predict: none …
verify, do not assume"). This confirms A3 from the codegen side: no direct body
contains a FloatLoad, so admitting it perturbs nothing.

The gate change was REVERTED (not landed): with 1(b)/1(c) unreachable (A3), 1(a)
alone is dead machinery that enables nothing. `git status` clean; the shipped
binary is byte-identical to base (`compiler/tools/pyc` md5 == stashed `pyc_base`).

### A8. Design context — the design already knows the `'d'` spec is unreachable

p2h-design.md is explicit (Gate 2, lines 102-108): "The `'d'` spec itself is
unreachable by design: `direct_params_of` … `return false` for any non-int
param … So the frameless body for a float-param callee does not exist yet."
And §8's UPDATE (lines 370-379) documents the **Gate 0 cross-lock**: scope.cpp's
`float_locals()` drops an augassign target whose RHS is not `is_float`, so Gate 1
cannot fire until scope.cpp changes; the follow-up "assumes option (A) (a
scope.cpp change) or (B) (re-scope to the assign form)."

P2h-i took option (B) (the assign form). But the assign form STILL needs route B
to clear Gate 2, and route B's work item 1b ("emit `'d'` for a float-candidate
param") presupposes a float-candidate param exists. **It does not** (A3): a
direct-eligible body is one `return direct_expr` with no bindings, so every
named param stays an int local (scope.cpp C11) and is erased from `float_locals`
(scope.cpp:1215). The two conditions — direct-eligible and float-candidate param
— are mutually exclusive under the current scope.cpp. The design's route-B
skeleton is therefore unreachable *as scoped*, independent of the locks.

`direct_arg` (lower.cpp:4209-4238) confirms the rejection mechanism precisely:
for the callee's actual `'i'` spec it accepts an int-const or a **live i64**
(`live_i64_`); the float-local arg `x` is not a live i64 → `use_direct=false` →
framed. The `'d'` branch accepts only a float CONSTANT (no live-double case —
that is work item 1c, which is itself gated on a `'d'` spec that never occurs).

### A9. Verdict per work item (final)

1. **Route-B core: NOT LANDED (refuse, I1a).** 1(a) is a MEASURED no-op
   (1175/1175 identical, A7); 1(b)/1(c) are unreachable (no float-candidate
   param exists — A3/A8). Landing them ships dead code that does not make the
   float-arg shape frameless, and lands reconstruction-unimplemented machinery
   (BANNED: "Diverging when reconstruction is unimplemented — refuse, I1a").
   The route-B premise is false; a design decision is needed (A4/A8).
2. **Float-arg traceback PoC: BLOCKED.** A float-arg raiser cannot have a
   frameless `.direct` body (its param is int; no double-param `.direct`
   exists, A3/A8). The int-arg route-C PoC already proves the reconstruction
   byte-identity (landed, corpus `direct_call_traceback.py`).
3. **Reconstruction cost: MEASURED** (int-arg path, A5). Steady-state float-arg
   gain: BLOCKED (A3/A4) — the shape cannot be made frameless without a
   scope.cpp change.
4. **Gates:** no compiler change lands → gates are the base state
   (devel @ dbe5020). `make -C verify fast` re-run on the clean tree:
   **919/919 pass** (917 byte-identical, 2 volatile-text collapsed), 205s.
   Diag + gate instrumentation reverted; worktree clean; binary == base.

### A10. The decision this hands to the coordinator

A frameless float-arg assign call (`s = s + helper(x)`, x float local) needs the
callee `.direct` body to consume a double. Three routes, all outside what this
ticket can land as scoped:

- **(A) scope.cpp float-param typing (P2h-ii's domain, LOCKED).** Let a
  direct-eligible callee's param be a float candidate → `'d'` spec becomes
  reachable → route B (1a/1b/1c) lands and the PoC becomes testable. This is a
  program-wide float-typing change needing its own corpus/fail-closed/Lib-test
  gates. It is the cleanest enabler but is explicitly NOT this ticket's lock.
- **(B) Route A (caller-side substitution inline).** Inline the pure-arithmetic
  callee body at the call site (`helper(x)` → `x * 1.0000001`), consuming the
  caller's double directly — no `'d'` spec, no scope.cpp change, reaches the
  s_float shape (the 1.6× target). The design rejected it (p2h-design.md:283-289)
  because it must RE-EMIT the per-call quiet check + framed fallback, "duplicat[ing]
  `emit_call_float_direct` almost exactly." That is a real cost but not an
  impossibility; it is unspeced in this ticket.
- **(C) Re-scope.** Accept the framed 0.44× for the float-arg assign shape and
  close P2h-i as "premise corrected; the win path requires (A) or (B)."

I am NOT guessing between these. The measurable facts (A3/A5/A7/A8) are landed
in this note; the route choice is a cross-lock / design decision.