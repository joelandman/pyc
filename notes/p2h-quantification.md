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
- [ ] Skeleton (route A) — see design §5/§7.
- [ ] PoC (traceback reconstruction).
- [ ] Reconstruction-cost measurement.