# P2c quantification — per-iteration breakdown of the s_float native loop

**Base:** `9ee43a4` on `p2c-loc` (integrated devel + P2b + P2d). Host hal9k
(AMD Ryzen AI MAX+ 395, Zen 5). Oracle `$PYC_SYSROOT/bin/python3` (3.14.7).
Env scrubbed. Method: controlled call-count scaling (`perf stat -e
instructions`), the P2/P2b method. `hot()` called N times: calls 1–2 are the
ceval warmup window, calls 3…N run natively; each extra native call adds one
2M-iteration native loop. Increment per native call / 2M = instr/iter.

## 1. Headline

| binary | calls | instructions (median of 3) |
|---|---|---|
| s_float_2call | 2 (all ceval) | 2.7144 G |
| s_float_3call | 3 | 4.5378 G |
| s_float_4call | 4 | 6.3609 G |
| s_float_5call | 5 | 8.1842 G |
| s_float (6call) | 6 | 10.0074 G |

Per-native-call increment is 1.823 G over every pair ⇒ **911.7 instr/iter**
(the 2→3 increment equals the rest, confirming call 3 runs native; the 2call
control reproduces P2's 2.715 G to 0.02%). Matches the coordinator's 912.

Oracle specialized eval loop: **847 instr/iter** (P2 quantification.md). Gap
to close: **65**.

## 2. Ablation decomposition (compiler env knobs, measurement builds only)

Added `PYC_XLOC=0` (skip every `emit_loc_update`) and `PYC_XPUB=0` (skip the
dirty-local publish blocks) to codegen.cpp. Both default ON; neither is
shippable (they break TRACING/observation) — they exist only to attribute
instructions. Each variant rebuilt and re-measured by the same call-scaling.

| variant | instr/iter | attributable cost |
|---|---|---|
| base | 911.7 | — |
| both off (no loc, no publish) | **41.2** | ops + range + counter floor |
| noloc (publish on) | 47.4 | publish ≈ 47.4 − 41.2 = **6.2** |
| nopub (loc on) | 885.6 | loc ≈ 885.6 − 41.2 = **844.4** |
| base − noloc | | loc ≈ **864.3** |

(The loc figure is 844–864 depending on whether publish is present — the loc
slow path calls `emit_publish_dirty`, so the two interact by ~20. Either way:)

**The loc machinery is ~93–95% of the 912 instructions/iteration.** Publish is
~6–26. The actual work (float ops, range iterator, counter, periodic) is only
**~41 instr/iter**. Removing the loc machinery collapses the loop to 47/iter
with output byte-identical to the oracle (10876156.394729 on all variants).

## 3. Why loc is so expensive: structural, not per-site arithmetic

- `pyf1_hot` emitted IR: **7 944 blocks**, 327 unit-table GEPs (loc sites),
  1537 loud + 771 quiet `set_lasti` calls, 2 back edges.
- The steady-state loop region is **~102 basic blocks** for a 3-line source
  loop (looplocs.py). Each loc site's fast path (`emit_loc_fast_store`,
  codegen.cpp:922) is ~7 blocks: the `%frame`-null phi, the `frame_obj`-null
  check, the instr_ptr computation (load `f_executable.bits`, mask, inttoptr,
  GEP code, sub/zext/mul, store), and the f_lineno store — each split into its
  own block by a `br`.
- `perf record -F 3997` + annotate: samples spread over **95 distinct 128-byte
  windows** of the 155 KB function; the hottest window is only 3.3%. No hot
  instruction pair. 693 backward jumps, loop spans up to 122 KB. **No tight
  loop survives** — the per-instruction loc CFG is the barrier. LLVM cannot
  schedule, hoist, or keep values in registers across the branch chain, so the
  ~41-instruction body executes as ~912.

Reading: the fix is to make the loc fast path a compact, few-block sequence so
LLVM can form a tight loop — not to remove the checks. The three per-site
checks (`unit != 0`, `tstate != NULL`, `c_tracefunc == NULL`) are each
load-bearing (lazy slot cache; P2d's hold-fast-path-off trigger; mid-loop
tracer registration) and must stay per-instruction. The instr_ptr computation
re-derives the loop-invariant code base every site.

## 4. Artefacts

- `/tmp/opencode/p2c/stat_*.txt`, `abl_stat_*.txt` — perf stat runs.
- `/tmp/opencode/p2c/s_float.ll` — emitted IR (45 873 lines).
- `/tmp/opencode/p2c/s_float.data`, `annotate_hot.txt` — perf record/annotate.
- `/tmp/opencode/p2c/hot_disasm.txt` — pyf1_hot disassembly (37 781 instrs).
- `/tmp/opencode/p2c/bin/`, `bin_abl/` — binaries (base + ablation variants).
- Scripts: `analyze_ir.py`, `looplocs.py`, `hotwin.py`, `catprof.py`,
  `looptop.py`, `compile_set.sh`, `compile_abl.sh`, `run_stat.sh`, `run_abl.sh`.