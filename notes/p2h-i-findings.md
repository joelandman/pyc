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

### A6. Verdict per work item

1. **Route-B core: NOT LANDED (refuse, I1a).** 1(a) `direct_loud_ok`+FloatLoad
   is a provable no-op (no direct body contains a FloatLoad — A3); 1(b)/1(c)
   are dead code (no float-candidate param exists — A3). Landing them would be
   shipping dead code that does not make the float-arg shape frameless. The
   route-B premise is false; a design decision is needed (A4).
2. **Float-arg traceback PoC: BLOCKED.** A float-arg raiser cannot have a
   frameless `.direct` body (its param is int; no double-param `.direct`
   exists). The int-arg route-C PoC already proves the reconstruction
   byte-identity (landed, corpus `direct_call_traceback.py`).
3. **Reconstruction cost: MEASURED** (int-arg path, A5). Steady-state float-arg
   gain: BLOCKED (A3/A4).
4. **Gates:** no compiler change lands → gates are the base state
   (devel @ dbe5020). Diag instrumentation reverted; worktree clean.