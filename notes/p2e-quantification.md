# P2e Quantification — call-heavy shapes (work item 1)

**Base:** `40ca852` on `p2e-shapes`. **Host:** AMD Ryzen AI MAX+ 395 (Zen 5),
32 cores, load ~5.0 during measurement. **Oracle:**
`$PYC_SYSROOT/bin/python3` (CPython 3.14.7). Env scrubbed
(`env -u LD_LIBRARY_PATH -u PYTHONPATH`); `perf_event_paranoid = -1`
(coordinator-lowered for the ticket, restored at integration).

Probes: `verify/perf/canary/{s_call,s_unpack,s_obj,s_float}.py`, each an
N-call variant series (N=1..6; calls 1–2 are the ceval warmup window,
calls 3…N run natively — the established call-count-scaling method,
`notes/quantification.md` §1). Raw sweep: `/tmp/opencode/p2e/instr_sweep.txt`
(`perf stat -e instructions`, one run per binary; instruction counts are
deterministic for a fixed binary — wall timing is what needs the 7-run
median). Per-shape increment = mean of the n2→n3, n3→n4, n4→n5, n5→n6
deltas divided by the loop trip count; the four increments agree within
0.15% per shape (below).

Before-measure (canary harness, 1 warmup + 7 runs, median, ratio =
oracle/pyc): s_float **1.641×**, s_obj **0.803×**, s_unpack **0.532×**,
s_call **0.571×**, s_i64 **6.088×**. All correct vs oracle; engagement
(native samples / total): s_float 763/1196, s_obj 95/356, s_unpack
1346/3414, s_call 150/533, s_i64 197/236 — all five engaged.

## 1. Instructions per iteration (native loop isolated by scaling)

| shape | trip/hot | pyc native | pyc ceval | oracle | native/oracle |
|---|---|---|---|---|---|
| s_call     | 200K   | **3934.9** | 957.2  | **1143.6** | **3.44×** |
| s_unpack   | 1M     | **4724.5** | 1278.9 | **1585.2** | **2.98×** |
| s_obj      | 200K   | **2328.8** | 929.8  | **1140.7** | **2.04×** |
| s_float    | 2M     | **811.7**  | 664.3  | **846.6**  | **0.96×** |

pyc ceval < oracle ceval on every shape (link-model win, P2 §1); the
native path is what loses, by 2.0–3.4× on instruction count. s_float
(post-P2b/c) is the one shape where native already wins instructions.

## 2. Discriminators (ticket work item 2 predictions, measured)

### H1 (s_call) — call-boundary tax. Control: same arithmetic, no call.

s_call's body is `s += helper(x); x = x * 0.9999999` with
`helper(v) = v * 1.0000001`. s_float is the identical arithmetic with the
call inlined (`s += x * 1.0000001`), at 2M trips:

| | pyc | oracle |
|---|---|---|
| s_call (call per iter) | 3934.9 | 1143.6 |
| s_float (call removed) | 811.7 | 846.6 |
| **call boundary** | **3123.2** | **297.0** |

pyc pays **3123 instr/iter** for one `helper(x)` call; the oracle pays
**297**. The tax is 10.5× the oracle's whole call. IR inspection (what
the 3123 is): the call site is **not** the `CallFloat`/`pyc_rt_float_quiet`
path at all — `s += helper(x)` lowers to boxed `pyc_rt_call` →
`trampoline` (full arg binding: defaults/kwdefaults/closure/vararg checks,
support.cpp:1057) → callee frame → `PyNumber_InPlaceAdd` → `store_local`.
Two independent causes:

1. **The gate.** `can_aug_float` (lower.cpp:5943) requires
   `is_float_expr(value)`; `is_float_expr` has no `Call` arm → false →
   the float-aug machinery (including `emit_float_call`, which exists and
   works) is never reached. scope.cpp's `FloatCandidates` AugAssign arm
   drops `s` for the same reason (`is_float(Call)` false), so `s` is not
   even a float local. Note the asymmetry: `s += helper(x) * 1.0` keeps
   `s` (Call sits inside a Mult, which the arith-leaf gate accepts), and
   `/=` and `**=` accept Call operands (`is_div_operand`/`is_leaf`, added
   after the original `+ − *` gate in 1bc4869). A bare Call as the value
   is the one rejected shape.
2. **The callee.** `helper`'s `v` is an int candidate (parameter, never
   rebound — IntCandidates keeps named params by design, failing closed
   at IntLoad). Called with float `x`, the int-slot load fails →
   `PyNumber_Multiply` boxed path inside `pyf1_helper` even on the
   `.f64` entry (measured: `pyc_rt_unbox_int` fail + `PyNumber_Multiply`
   in `pyf1_helper`/`pyf1_helper.f64`). `pyf1_helper.f64` and
   `pyf1_helper.direct(i64)` both exist (want_float_ret passes), but the
   framed path still pays frame enter/leave and the boxed multiply.

### H2 (s_unpack) — tuple build→unpack allocation. Control: inlined arithmetic.

`s_inl` = s_unpack's arithmetic with `a, b = i, i+1` inlined
(`s += i * 1.0000001 + (i + 1) * 0.0000001`), 1M trips:

| | pyc | oracle |
|---|---|---|
| s_unpack (tuple per iter) | 4724.5 | 1585.2 |
| s_inl (tuple removed) | 1293.3 | 1526.8 |
| **tuple build+unpack+a/b** | **3431.2** | **58.3** |

pyc pays **3431 instr/iter** for the tuple round-trip; the oracle pays
**58** (59×). With the tuple gone, pyc native beats oracle on the same
arithmetic (1293 vs 1527, 0.85×) — the loss is entirely the tuple.
IR: `lower_sequence` builds a real tuple (`PyTuple_New` + `PyTuple_SetItem`
×2 + `pyc_rt_tuple_maybe_untrack`), boxing `i` and `i+1`
(`PyLong_FromLongLong`/`_PyLong_FromMedium`); `unpack_into` →
`Op::Unpack` → `emit_unpack` → `pyc_rt_unpack_exact` + `pyc_rt_unpack_seq`
+ per-element `PyObject_GetItem`; `a`/`b` land in object slots (tuple
unpack targets are dropped from int candidacy — "unpacking yields
elements this cannot type", scope.cpp:790), so `a * 1.0000001` fails
FloatUnbox (a holds an int) → boxed `PyNumber_Multiply` ×2 per iter.

### H3 (s_obj) — boxed-read tax. Control: append a constant.

`s_obj_c0` = s_obj with `keep.append(0)` (constant arg, no boxing of `i`):

| | pyc | oracle |
|---|---|---|
| s_obj (append i) | 2328.8 | 1140.7 |
| s_obj_c0 (append 0) | 2130.1 | 965.5 |
| **boxing `i` (IntLoadBoxed)** | **198.7** | **175.2** |
| s_float-shaped arithmetic | 811.7 | 846.6 |
| **append machinery** | **1318.4** | **118.9** |

H3 as stated is **falsified**: boxing `i` costs pyc 199 instr/iter —
the oracle pays a comparable 175 for its side of the same append — so
the box is not the gap (and is partly inherent: a list holds boxed
ints; CPython allocates too). The gap is the **method-call machinery**:
pyc 1318 vs oracle 119 per iteration (11.1×) — per-iter attribute
lookup (`_PyObject_GetMethod` + `_PyType_LookupRef` + bound-method
alloc), `vectorcall_prepend`, and dispatch. CPython wins here via
adaptive specialization (cached method resolution), which is a runtime
mechanism (support.cpp — not editable in this ticket; reported below).
Caveat: the append-machinery row compares a 200K-trip probe against
the 2M-trip s_float number, per-iteration normalized; the one-shot
`keep = []`/`len(keep)` are excluded from the increment. The unexplained
oracle-side 175 delta (append i vs append 0) does not affect the
pyc-side attribution.

## 3. Steady-state runtime-call classification (`perf record -F 3997`, flat)

Records: `/tmp/opencode/p2e/rec_{s_call,s_unpack,s_obj}_n6.data` (pyc),
`rec_scall_orc.data` (oracle). Classes: **value churn** = alloc/dealloc
CPython pays too (I2 parity); **bookkeeping** = pyc-only frame/slot
mechanism; **observation** = TRACING/monitor path (must stay); **call
boundary** = dispatch/arg-binding for the nested call.

### s_call (pyc n6)

| symbol | share | class |
|---|---|---|
| pyf2_hot (self) | 15.5% | loop body — boxed `s += helper(x)`: PyNumber_InPlaceAdd, store_local |
| pyf1_helper (self) | 14.4% | callee body — IntLoad fail → PyNumber_Multiply |
| _Py_Dealloc | 7.1% | value churn (I2) |
| _PyEval_EvalFrameDefault | 5.7% | ceval warmup (calls 1–2), not the native loop |
| trampoline | 5.6% | **call boundary** — arg binding per call |
| pyc_rt_frame_local_set | 4.8% | bookkeeping — frame mirror (publish) |
| pyc_rt_interp_enter | 3.2% | bookkeeping — per-call interpreter enter |
| pyc_rt_decref | 3.1% | bookkeeping |
| PyFloat_FromDouble | 3.0% | value churn — re-box for frame mirror |
| pyc_rt_call | 2.2% | **call boundary** — dispatch |
| fire_monitor | 2.2% | **observation** (TRACING contract — keep) |
| _Py_NewReference / PyThreadState_Get | 3.2% | bookkeeping |
| pyc_rt_slot_take / store_local / load_local | 3.3% | bookkeeping — slot mirror |
| _PyLong_FromMedium / long_dealloc | 2.1% | value churn — int boxing in helper |

### s_unpack (pyc n6)

| symbol | share | class |
|---|---|---|
| pyf1_hot (self) | 36.1% | loop body — tuple build + unpack + GetItem + boxed a/b math |
| _Py_Dealloc + pyc_rt_decref | 22.8% | value churn — tuple/int/float per iter (I2-ish but pyc-only volume) |
| _PyEval_EvalFrameDefault | 4.4% | ceval warmup |
| PyFloat_FromDouble | 3.5% | value churn — publish/re-box |
| pyc_rt_frame_local_set | 3.0% | bookkeeping — publish |
| _PyLong_FromMedium | 2.2% | value churn — boxing i, i+1 into the tuple |
| _PyFloat_ExactDealloc + float_dealloc + tuple_dealloc + long_dealloc | 6.8% | value churn |
| pyc_rt_tuple_maybe_untrack | 1.8% | bookkeeping — tuple build |
| PyNumber_Multiply + float_mul | 2.5% | boxed a/b math (FloatUnbox fail on ints) |
| pyc_rt_load_local | 1.1% | bookkeeping |

### s_obj (pyc n6)

| symbol | share | class |
|---|---|---|
| pyf1_hot (self) | 33.0% | loop body |
| _Py_Dealloc | 9.0% | value churn (I2) |
| _PyEval_EvalFrameDefault | 8.5% | ceval warmup |
| pyc_rt_frame_local_set | 5.7% | bookkeeping — publish |
| pyc_rt_decref | 4.6% | bookkeeping |
| vectorcall_prepend | 3.5% | **call boundary** — arg copy for the method call |
| _PyObject_GetMethod | 2.9% | **call boundary** — per-iter method resolution |
| _PyObject_Malloc + _PyObject_Free | 5.0% | value churn — bound-method alloc |
| PyFloat_FromDouble | 2.6% | value churn — publish |
| _PyLong_FromMedium | 2.3% | value churn — boxing i (the H3 target: 199 instr/iter) |
| pyc_rt_store_local | 2.0% | bookkeeping |
| pyc_rt_lookup_method + _PyType_LookupRef | 2.6% | **call boundary** — method lookup |

## 4. Attribution summary

| shape | loss vs oracle (instr/iter) | dominant term | hypothesis verdict |
|---|---|---|---|
| s_call | +2791 | call boundary 3123 (gate never reaches CallFloat; callee boxed) | H1 supported — fixable at the gates + callee param strategy |
| s_unpack | +3139 | tuple round-trip 3431 (oracle: 58) | H2 supported — value forwarding + int-candidate targets |
| s_obj | +1188 | method machinery 1318 (oracle: 119); boxing 199 ≈ oracle's 175 | H3 falsified as stated; residual is runtime method caching (support.cpp — report) |

Implications for work item 3, in lever order:
1. **s_unpack** is the largest single term with a lower.cpp/scope.cpp-only
   fix: forward tuple-unpack values (no tuple) and let unpack targets of
   provably-int elements stay int candidates. Ceiling ≈ s_inl (1293) →
   ratio ≈ 1585/1293 ≈ 1.23×.
2. **s_call**: widen the `+ − *` aug gate to Call leaves (scope.cpp +
   lower.cpp, mirroring the `/` `**` precedent) so `s += helper(x)`
   reaches `emit_float_call`; the callee's int-candidate param still
   boxes the multiply — a second lever (f64-entry param strategy) may be
   needed to clear the oracle.
3. **s_obj**: falsification + runtime-needs report (method cache);
   boxing is parity-class and partly inherent.