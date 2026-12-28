# P2h quantification — gate diagnosis and cost landscape

**Base:** `82cffc0`. **Host:** AMD Ryzen AI MAX+ 395 (Zen 5). **Oracle:**
`$PYC_SYSROOT/bin/python3` (3.14.7). Env scrubbed
(`env -u LD_LIBRARY_PATH -u PYTHONPATH`). Wall: 1 warmup + 7 runs, median,
harness wall (`time.perf_counter` around subprocess), `-O2`. Ratio = oracle/pyc
(>1 ⇒ pyc faster). Same-session, same-method.

All numbers this session unless noted.

## 1. The two gates, confirmed at IR level **[measured]**

Compiled `--emit-llvm -O0` at the base and counted the runtime references:

| source | shape | `float_quiet`/`int_quiet`/`float_enter` refs | `pyc_rt_call` refs | reaches C12? |
|---|---|---|---|---|
| `verify/perf/canary/s_call.py` | `s += helper(x)` (float arg) | **0** | 7 | **no** |
| `verify/perf/canary/s_callint.py` | `s += helper(i)` (int arg) | **0** | 7 | **no** |
| `/tmp/opencode/v_assign.py` (this session) | `s = s + helper(x)` | **4** | 7 | **yes (framed)** |

The ONLY difference between s_call and v_assign is `+=` vs `=`. The `+=` form
has zero C12 references; the `=` form has them. This isolates the blocker to
the augassign path, specifically `can_aug_float` (lower.cpp:5943), which for
Add/Sub/Mult requires `is_float_expr` (lower.cpp:5956) and `is_float_expr`
falls through to `false` for a Call (lower.cpp:5357). Only Div/Pow accept a
Call RHS (via `is_float_leaf`, lower.cpp:5951/5317).

## 2. Cost landscape — Gate 1 alone is NOT a win **[measured]**

Wall ratios this session (oracle/pyc; >1 pyc wins):

| shape | iters | oracle | pyc | ratio | note |
|---|---|---|---|---|---|
| s_call (`+= helper(x)`) | 200K | 0.0731–0.0740 s | 0.1438–0.1470 s | **0.50** | generic pyc_rt_call → trampoline → framed body |
| v_assign (`s = s + helper(x)`) | 200K | 0.0734 s | 0.1675 s | **0.44** | reaches C12, but the **framed** pyc_rt_float_enter path |
| s_float (`+= x * 1.0000001`, no call) | 2M | 0.5165 s | 0.3200 s | **1.61** | the frameless reference (BAR) |

**Reading.** v_assign reaches the C12 machinery (Gate 1 cleared) but is
SLOWER than s_call (0.44 vs 0.50), because C12's non-direct path is the
FRAMED `pyc_rt_float_enter` — it still builds a real callee frame and runs
the quiet/monitoring checks. Reaching C12 alone buys nothing. The gain lives
entirely in the **frameless** `.direct` body (s_float's 1.61 is what a
frameless inlined body looks like).

This corrects a possible misreading of the design: **clearing Gate 1
(`can_aug_float`) is necessary but not sufficient, and on its own is a
regression.** The skeleton must produce a FRAMELESS inlined body (clear Gate 2),
not merely route the call into C12's framed path.

## 3. Consequence for the skeleton (design §5 refinement)

The frameless path for a float argument requires one of:

- **(A) caller-side arithmetic inline.** Replace the qualifying call with its
  arithmetic body in the caller (the arg is already a double in the caller's
  float fast path). Truly frameless; approaches s_float. Avoids the P2b
  "direct body cannot load a float param slot" problem entirely (no callee
  param slot is needed — the arithmetic runs on the caller's double).
- **(B) extend the `.direct` body to load a float param slot** (the P2b-blocked
  'd' spec). Larger; touches `emit_direct_function` + `direct_params_of`.

**(A) is the preferred first cut** (smaller, sound for pure-arithmetic bodies,
no frame). It is what turns `s += helper(x)` into `s += x * 1.0000001` — i.e.
into s_float — which §2 shows is the 1.61 / 811-instr shape.

## 4. Status

- [x] Gate 1 located + IR-confirmed (§1).
- [x] Gate 2 located (direct_params_of 'd' unreachable, lower.cpp:3487;
      direct_arg float = const-only, lower.cpp:4227).
- [x] Cost landscape: Gate 1 alone is a regression; frameless is the win (§2).
- [x] **Gate 0 discovered (§5): the augassign canary is blocked in locked
      scope.cpp, upstream of Gate 1.** This re-scopes the skeleton.
- [ ] Skeleton — blocked for the augassign canary (§5); see options below.
- [ ] PoC (traceback reconstruction).
- [ ] Reconstruction-cost measurement.

## 5. Gate 0 — the augassign blocker lives in LOCKED scope.cpp **[measured]**

The design (§1) named `can_aug_float` (Gate 1) as the augassign blocker. That
is incomplete. `can_aug_float` first requires the TARGET to be a float local
(`float_locals_.count(nm->id)`, lower.cpp:5997). The float-local SET is not
computed in lower.cpp — it is produced by scope.cpp's `float_locals()` analysis
(lower.cpp:2734 calls it; the result lands in `float_locals_` at 2735).

**The measured fact (debug-instrumented build, this session).** Compiling the
canaries with a `float_locals_.count(target)` probe at `can_aug_float` entry:

| source | shape | target | `float_locals_.count` |
|---|---|---|---|
| `s_float.py` | `s += x * 1.0000001` | `s` | **1** |
| `s_callint.py` | `s += helper(i)` | `s` | **0** |

So in the augassign canary the target `s` is NEVER a float local, and
`can_aug_float` returns false at the float-local test — before Gate 1 is ever
reached. Widening Gate 1 alone cannot fire: the predicate's own precondition
fails.

**Why (source, scope.cpp — LOCKED, report-only).** The float-local analysis
drops an augassign target whose RHS is not `is_float`:

- scope.cpp:1132 — `if (!float_aug(n.op) || !n.value || !is_float(*n.value))
  drop(nm->id);`
- scope.cpp:1032-1058 — `is_float` handles ConstFloat / float-candidate Name /
  unary ± / BinOp; a bare **Call falls through to `return false`** (1057).
  (Contrast `is_div_operand` 1062 and `is_leaf` 1073, which DO accept Call —
  but the augassign drop uses `is_float`, not those.)

Hence `s += helper(i)` drops `s` from the float set: a call to a float-returning
function is not `is_float`, so the augassign target is disqualified. This is
scope.cpp's conservative typing decision, and scope.cpp is report-only for this
ticket. **The augassign skeleton cannot be landed within the allowed locks.**

Note the asymmetry this exposes: the ASSIGN form is NOT blocked.
`s = s + helper(x)` keeps `s` a float local (the BinOp `s + helper(x)` has a
float operand), which is why v_assign reaches C12 (§2) while the augassign canary
never does.

## 6. What already works frameless, and what does not **[measured]**

IR + wall this session (base compiler, gate-less; ratio = oracle/pyc):

| shape | form | arg | IR | wall ratio | verdict |
|---|---|---|---|---|---|
| `s_float.py` | augassign | — (no call) | frameless | **1.61** | reference BAR |
| v_assignint (`s = s + helper(i)`) | **assign** | int | `@pyf1_helper.direct` call present, `pyc_rt_float_quiet` x2 | **1.499**, IDENTICAL | **already frameless** (C12/C15) |
| v_assign (`s = s + helper(x)`) | assign | float | framed only (`float_enter` x4, 0 direct) | 0.44 | framed; needs live-double arg |
| `s_callint.py` | **augassign** | int | generic `pyc_rt_call` | ~0.50 | blocked by Gate 0 (§5) |
| `s_call.py` | augassign | float | generic `pyc_rt_call` | 0.50 | blocked by Gate 0 (§5) |

**The frameless inline already works for the assign-form int-arg call** — no new
skeleton is needed there; C12/C15's `.direct` body + `direct_arg`'s `live_i64_`
case cover it (v_assignint: 1.499, byte-identical). The remaining gaps:

1. **Augassign canary (s_call/s_callint):** blocked by scope.cpp Gate 0 (§5).
   Cross-lock. Needs a scope.cpp change (make the augassign float-local drop
   accept a call to a `float_fn_` function, i.e. extend `is_float`/1132) — that
   is P2g/coordinator territory, not this ticket's locks.
2. **Float-arg call (either form):** the `.direct` body needs a `'d'` spec
   (`direct_params_of`, lower.cpp:3487 P2b deferral), `FloatLoad` direct-ok
   (`direct_loud_ok`, codegen.cpp:3034), and a **live-double `direct_arg`**
   (lower.cpp:4227). The live-double case is the hard part: a float-local arg
   reads via `FloatLoad` with a deopt edge (emit_float_load_val, lower.cpp:5370,
   yields an FVal `ok` flag), and `direct_arg` is a side-effect-free query —
   feeding a deopt-carrying load into the direct-call arg list needs the
   emit_float_call arg path restructured to route a load miss to the boxed
   fallback. This is in-lock (lower.cpp/codegen.cpp) but is real work, not a
   one-liner.

## 7. Options for the coordinator (the augassign skeleton is cross-lock blocked)

- **(A) scope.cpp change (recommended for the canary).** Extend the augassign
  float-local rule so a call to a registered `float_fn_` function counts as
  float (scope.cpp `is_float`/1132). Then the already-designed Gate 1 widening
  (`can_aug_float` + an int-arg `float_call_frameless_ok` predicate — prototyped
  and reverted this session) makes s_callint reach the frameless `.direct` body.
  Float-arg canaries then still need gap 2 below.
- **(B) Re-scope the skeleton to the assign form.** The assign-form int-arg
  inline already works (1.499). Land gap 2 (float-arg live-double) to make
  v_assign frameless, and do the traceback PoC on an assign-form raising callee
  (`def raiser(v): return 1.0 / v`, div-by-zero → `dbail` → `pyc_rt_float_reenter`
  reconstructs the frame → framed body raises with the callee traceback). All
  in-lock. This changes the demo shape away from the augassign canary.
- **(C) PoC only.** Demonstrate traceback reconstruction on the already-frameless
  assign-form int-arg raiser (existing `dbail` path), independent of the
  augassign blocker. In-lock, smallest.

The gated `can_aug_float` widening + `float_call_frameless_ok` prototype was
reverted (it is dead code while Gate 0 holds — `can_aug_float`'s float-local
precondition never passes for a call-RHS augassign). It is ~30 lines and
re-lands trivially once (A) or (B) is chosen.