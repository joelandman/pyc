# P2 Quantification — native loop overhead (work item 1)

**Base:** `7953316` on `p2-native-loop`. **Host:** AMD Ryzen AI MAX+ 395 (Zen 5).
**Oracle:** `$PYC_SYSROOT/bin/python3` (CPython 3.14.7). Env scrubbed
(`env -u LD_LIBRARY_PATH -u PYTHONPATH`). Probe: `s_float.py` (= native_probe,
float accumulator, `hot()` called 6× so the trampoline engages at call 3).

## 1. Headline: per-iteration instruction count

Measured by controlled call-count scaling (`perf stat -e instructions`), which
isolates the native loop exactly. `hot()` called N times: calls 1–2 are the
ceval warmup window, calls 3…N run natively. Each extra native call adds one
2M-iteration native loop.

| binary | calls | native iters | instructions |
|---|---|---|---|
| s_float_2call | 2 (all ceval) | 0 | 2.715 G |
| s_float_3call | 3 | 2 M | 6.147 G |
| s_float_4call | 4 | 4 M | 9.578 G |
| s_float_5call | 5 | 6 M | 13.010 G |
| s_float (6call) | 6 | 8 M | 16.441 G |

Per-native-call increment (one 2M-iteration native loop):

| increment | instructions | per iteration |
|---|---|---|
| 3call − 2call | 3.4322 G | **1716** |
| 4call − 3call | 3.4310 G | **1715** |
| 5call − 4call | 3.4319 G | **1716** |
| 6call − 5call | 3.4310 G | **1715** |

**The native loop body executes ≈ 1716 machine instructions per iteration.**
(The 2→3 increment equals the others, confirming call 3 itself runs native.)

Comparison points (marginal, instruction-scaling within each side):

| path | instr / iteration | note |
|---|---|---|
| pyc native loop | **1716** | this work |
| pyc ceval (warmup calls) | 664 | static-libpython link model |
| oracle ceval (specialized) | 847 | FOR_ITER_RANGE + BINARY_OP_*_FLOAT |

- **pyc native runs 2.03× the instructions of CPython's specialized eval
  loop.** Zen 5's width (IPC ≈ 6 measured process-wide) keeps the wall ratio
  at 0.89× despite the 2× instruction count; the margin is thin, which is
  exactly why the bar is reachable by removing instructions.
- pyc ceval (664) < oracle ceval (847): the 1.28× link-model win of
  NATIVE_PATH_FINDING §3, re-measured here.

## 2. Where the time goes (steady state, `perf record -F 3997`, flat)

`s_float` whole-process profile (`s_float_base.data`). `_PyEval_EvalFrameDefault`
(7.68%) is the ceval warmup, not the native loop; the rest is the native path.

| symbol | share | what it is | class |
|---|---|---|---|
| `pyf1_hot` (self) | 52.0% | loop body: ops + loc machinery + inline publish checks | mixed |
| `_Py_Dealloc` + `float_dealloc` + `_PyFloat_ExactDealloc` | 10.7% | float value alloc/dealloc churn | **I2 — not pyc-only** (CPython allocates the same float per store) |
| `pyc_rt_frame_local_set` (via `pyc_rt_store_local`) | 7.3% | frame-slot mirror writes | **bookkeeping — publish tax** |
| `PyFloat_FromDouble` + `_ConsumeInputs` | 6.2% | re-box for the frame mirror | **bookkeeping — publish tax** |
| `pyc_rt_load_local` | 3.7% | frame-local read via runtime | observation-serving (frame introspection) |
| `pyc_rt_store_local` | 2.8% | frame-local write via runtime | bookkeeping (mirror entry) |
| `pyc_rt_decref` | 2.5% | refcount traffic | bookkeeping (memory mgmt) |
| `_PyLong_FromMedium` + `long_dealloc` + `_Py_NewReference` | 5.1% | loop-counter boxing for the mirror | **bookkeeping — dead counter boxing** |
| `PyLong_FromLongLong` | 0.6% | counter box (mirror) | bookkeeping |

Classification summary:
- **Observation-serving** (correct; fire at observation points): `pyc_rt_load_local`,
  `pyc_rt_set_lasti` (caret / LINE), `maybe_line_trace`. These are the frame
  introspection / tracing paths and must keep working.
- **Bookkeeping — publish tax** (the target): eager frame-slot mirroring on the
  store path — `pyc_rt_frame_local_set` + `PyFloat_FromDouble` re-box + the
  `PyLong_FromLongLong` counter box. These run on every store even when nothing
  ever observes the frame. Design (a) moves them to observation points.
- **Not pyc-only (I2, do not touch)**: the float alloc/dealloc churn and the
  counter int allocation. CPython allocates the same objects per store; that
  section is closed by I2 (PERF_HANDOFF "What we tried and excluded").

## 3. The loc machinery — no tight loop survives (measured)

`perf annotate` on `pyf1_hot` (0x53f3c0, size 0x1b299 = **111 KB**, 26 668
sampled instructions):

- Samples are spread across ≈ 15 KB of the function. The hottest 128-byte
  window is **4.69%**; the top 15 windows are all < 5%. No hot instruction pair.
- Static back-edges span up to **104 KB** (`0x55a4e3 → 0x540dfc`): the "loop"
  is not a compact body — the per-instruction position machinery is interleaved
  through the whole function.
- Per-instruction loc fast path (`emit_loc_fast_store`, codegen.cpp:922) is
  ≈ 30 machine instructions (GEP/load the unit, mask `f_executable`, compute
  `instr_ptr`, store it, load `frame_obj`, store `f_lineno`). There are several
  loc sites per loop iteration (one per source position), so the loc machinery
  alone is a large fraction of the 1716.

This is the structural cause of the scattered profile: every instruction carries
a position update, so the loop body is dozens of blocks and I-cache/hostile to
the branch predictor. Work item 3 targets this without breaking TRACING.md
(caret `instr_ptr`/`f_lineno`, tracer redirect, LINE events).

## 4. Artefacts

- `/tmp/opencode/p2/s_float_base.data` — perf record (flat, -F 3997).
- `/tmp/opencode/p2/annotate_s_float_base.txt` — perf annotate (all symbols).
- `/tmp/opencode/p2/hot_disasm_fresh.txt` — pyf1_hot disassembly (objdump).
- `/tmp/opencode/p2/s_float.ll` — emitted IR (--emit-llvm, 31 675 lines).
- `/tmp/opencode/p2/survey_base.txt` — shape-survey baseline timings.
- Binaries: `/tmp/opencode/p2/bin_base/` (all probes + the call-count variants).