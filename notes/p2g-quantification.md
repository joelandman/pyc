# P2g Quantification — the ~2940/iter call boundary, decomposed (work item 1)

**Base:** `82cffc0` on `p2g` (= devel `55f7734` + ticket docs; compiler code
identical to P2f's base `a9dd45b` — verified `git diff a9dd45b 55f7734 --
compiler/` touches only `baseline-language.json`). **Host:** AMD Ryzen AI
MAX+ 395 (Zen 5), load ~5.4. **Oracle:** `$PYC_SYSROOT/bin/python3`
(3.14.7). Env scrubbed; `perf_event_paranoid = -1` (user-set, unchanged).

**Method:** call-count scaling (`notes/quantification.md`), instruction
counts via `perf stat -e instructions` (deterministic per binary), symbol
shares via `perf record -F 3997`, static path counts via objdump on the
emitted binary. Artefacts: `/tmp/opencode/p2g/`.

## 0. Method corrections found on the way (both resolve open P2f caveats)

**(a) Instruction counts carry one-sided run noise; min-of-3 is the
estimator.** Re-running P2f's own binaries and fresh n99/n100 binaries
(`logs/noise.txt`): clean runs repeat to <0.01% (p2f_n5 spread 0.005%
across 3 runs; p2g_n99 runs 1–2 agree to 0.0006%), but occasional runs
pick up +0.3–0.8% one-sided extra work (kernel/page-fault noise — counts
never come out below the deterministic user-space count). Consequences:

- **P2f §5's s_callint n5→n6 "outlier" (3868.3/iter) is resolved: it is
  this noise, not a per-binary effect.** With min-of-3 on both binaries the
  n5→n6 delta is 3750.5/iter — dead in the band with the other increments
  (§1). The "re-measurement pending" item in P2f §8 is closed.
- Deltas of LARGE binaries are noise-dominated (±0.4% of ~73G = ±300M vs a
  750M true delta — this is why a naive n99→n100 pair read 2287.8/iter).
  All per-iter numbers below therefore use P2f's small-binary ladder
  (n2..n6, 200K-trip inner loop) with **min of 3 runs** per binary.
- The n99/n100 binaries are kept for PROFILING only (perf record shares are
  relative and robust to additive noise); their instruction deltas are
  discarded as noise.

**(b) Binary equivalence verified.** The worktree compiler (`82cffc0`)
rebuilds the sweep binaries reproducing P2f's recorded counts to ≤0.03%
(n2 466,347,655 vs 466,269,856; n3 −0.003%; n4 −0.004%; n5 −0.012%; n6
−0.68% = noise on P2f's n6 run). The decomposition below is measured on
binaries this worktree built.

## 1. The per-iteration totals (measured, min-of-3, this worktree's binaries)

| shape | side | per native call, /iter | spread across increments | P2f record |
|---|---|---|---|---|
| s_callint | pyc | **3751.2** | 3750.5–3752.5 (n2→n6, 4 increments) | 3752.1 ✓ |
| s_callint | oracle | **1212.7** | 1211.5–1213.2 (sweep2 n99→n100: 1213.0) | 1212.4 ✓ |
| s_float | pyc | **811.7** | single increment n2→n3 | 811.6 ✓ |
| s_float | oracle | **851.3** | single increment (sweep2) | 846.4 ✓ |

Raw: `logs/min_deltas.txt` (min-of-3), `logs/sweep2.txt` (oracle). The
s_callint pyc increments are now TIGHT across all four pairs — the P2f §5
outlier was run noise (§0a). s_call/s_callmix are not re-measured here;
they carry the float-arg penalty P2f bounded at ~183/iter and are not the
decomposition target (the ticket names s_callint).

## 2. The boundary differential (the ticket's target)

`s_callint − s_float` = the marginal cost of one nested call per iteration
with int args (the PURE boundary probe):

| | pyc | oracle |
|---|---|---|
| s_callint | 3751.2 | 1212.7 |
| s_float | 811.7 | 851.3 |
| **boundary differential** | **2939.5** | **361.4** |

(oracle s_float 851.3 is this session's; P2f's 846.4 gives 366.0 — the
ticket's ~2940/366 stands either way.)

## 3. Code-level decomposition (what the boundary actually runs)

From the emitted IR (`s_callint_n2.ll`, --emit-llvm) + disassembly. One
iteration of the steady-state native path, in order:

### Caller side (pyf2_hot)
| # | component | site | notes |
|---|---|---|---|
| C1 | FOR_ITER + unbox i → islot2.v, .d=1 | loop head | i is an int candidate |
| C2 | **arg re-box**: PyLong_FromLongLong(islot2.v) → arg array | cont862 | the int counter is re-boxed once per call for the argument (the mirror publish box is a SEPARATE box — different SSA values) |
| C3 | `pyc_rt_call(helper, [arg], 1)` | support.cpp:2495 | see C3 detail below |
| C4 | result check (null → exception path) | | |
| C5 | loc machinery per unit (fast path: inline instr_ptr + lineno store) | | ~12–15 instr/unit; several units/iter |
| C6 | lazy publish checks (islot2.d, fslot0.d) + box+store when dirty | | publish happens on the slow path AND at cont-blocks; steady state: i and x are dirty every iter |
| C7 | `s += result`: **PyNumber_InPlaceAdd(boxed s, boxed result)** → new float | cont9051 | s (slot 1) is NOT an unboxed candidate — boxed add per iter |
| C8 | store s (boxed) to frame slot | | |
| C9 | `x = x * 0.9999999`: fslot0.v fmul, .d=1 | | unboxed |
| C10 | old-s float dealloc (value churn) | | CPython pays the same |

### C3 detail — `pyc_rt_call` (support.cpp:2495), per call
| # | component | verdict seed |
|---|---|---|
| C3a | `pyc_warmup_dispatch`: p1_count_ceval() check + PyFunction_Check + **bound_from_func (unordered_map find)** + **atomic fetch_add** — every call, forever, even after the trampoline is installed (the counter is only read at ==kWarmupCalls) | CANDIDATE CUT (dead weight post-window) |
| C3b | `profile_call_target`: method expansion checks | cheap |
| C3c | `pyc_rt_profile_ccall` (frame.cpp): CALL-tool check — `ts->tracing`, `current_frame`, `tools[CALL]` pointer reads | minimal fast path; irreducible (must fire when armed) |
| C3d | `PyObject_Vectorcall` → func->vectorcall → `trampoline` | dispatch |
| C3e | `finish_profiled_call`: skip_cret=1 for PyFunction → no-op | cheap |

### Trampoline (support.cpp:1057), per call
| # | component | verdict seed |
|---|---|---|
| T1 | `bound_from_func(func)` — **unordered_map find** | CANDIDATE (cacheable / avoidable) |
| T2 | PyFunction_GET_DEFAULTS/KW_DEFAULTS/CLOSURE — 3 field reads | cheap, but only needed on general paths |
| T3 | **qualname → PyUnicode_AsUTF8** (`func_qualname` read + check + convert) — error-message-only | CANDIDATE CUT (defer to error paths) |
| T4 | arity check (npos > nargs && vararg < 0) | cheap |
| T5 | 2 × empty std::vector construction (missing/missing_kwonly) | no alloc when empty; cheap |
| T6 | PyFunction_GET_GLOBALS/CODE reads | needed |
| T7 | `pyc_rt_interp_enter` (frame.cpp): PushFrame + field init + **localsplus zeroing loop** + f_funcobj | frame setup — observation contract (P2f H3): IRREDUCIBLE without semantic change; frame.cpp is P2h's lock |
| T8 | TLS save (3 thread_local) + set (locals=nullptr, names, nnames) | needed for bind semantics |
| T9 | positional bind loop: `pyc_rt_store_local(fr, i, args[i])` per param | param seed — needed (f_locals visibility); 1 call/param |
| T10 | vararg/kwarg/closure-free slots | skipped for the s_callint shape (vararg=-1, kwarg=-1, nfree=0) |
| T11 | defaults loop: `pyc_rt_frame_local_borrow(fr, i)` per param + missing analysis | CANDIDATE CUT on the fast path (all-positional-bound ⇒ no missing possible) |
| T12 | `Py_EnterRecursiveCall("")` / Leave | needed — RecursionError parity is observable (I2) |
| T13 | `pyc_rt_profile_enter` → fire_monitor PY_START | minimal fast path (no tool: pointer read); irreducible |
| T14 | `b->impl(fr)` — the callee object entry | see below |
| T15 | `pyc_rt_profile_return` → fire_monitor PY_RETURN | minimal fast path; irreducible |
| T16 | TLS restore + `pyc_rt_interp_leave` (frame.cpp) | frame teardown — observation contract; frame.cpp |

### Callee side (pyf1_helper object entry), per call
| # | component | verdict seed |
|---|---|---|
| H1 | **loc ABI entry**: 9 offset loads from `pyc_rt_loc_abi` + GEPs | codegen-side; per-call fixed cost |
| H2 | per-unit loc fast path (inline instr_ptr + lineno) | codegen-side |
| H3 | publish check islot0.d (not dirty → skip) | cheap |
| H4 | **`pyc_rt_slot_take(frame, 0)`** (frame.cpp): borrow slot + **PyTuple_New(2)** + flag + 2×INCREF/SET_ITEM + store_local(nullptr)→frame_local_set | param seed — PEP 709 slot-swap machinery; frame.cpp lock; per-call tuple alloc+dealloc |
| H5 | `PyTuple_GetItem(v1, 1)` — extract v from the tuple | follows H4 |
| H6 | more loc units (set_lasti_q fast-path checks) | codegen-side |
| H7 | `pyc_rt_unbox_int(v2, scratch)` — succeeds (int arg) | needed |
| H8 | **re-store v to slot 0**: `store_local(frame, 0, v2)` + islot0 state seed (.s=1, .v, .d=0) | param mirror — f_locals visibility |
| H9 | sitofp + fmul 1.0000001 | the actual work |
| H10 | `PyFloat_FromDouble` — box the result | needed (object return ABI) |
| H11 | tuple v1 decref (H4's tuple dies) | follows H4 |

### Return path
| # | component | notes |
|---|---|---|
| R1 | trampoline: profile_return, interp_leave, TLS restore | T15/T16 |
| R2 | caller: boxed float result → PyNumber_InPlaceAdd (C7) | |

## 4. Profile (perf record -F 3997, n100 binaries: 98/100 hot calls native)

`perf/rec_s_callint_n100_pyc.data` (10K samples, 0 lost) vs
`perf/rec_s_callint_n100_orc.data` (4K samples). instr/iter = self% ×
3751.2 (the per-native-call total, §1). s_float pyc profile: 97.53%
`pyf1_hot` self — the whole loop body is one function, no runtime calls
(the differential's shared baseline).

### 4.1 pyc symbol shares → instr/iter

| symbol | self% | instr/iter | component (IR-verified) | in differential? |
|---|---|---|---|---|
| pyf2_hot | 18.22 | 683 | caller loop body: loc fast paths, publish checks, slot-state transitions, FOR_ITER glue | shared w/ s_float (its pyf1_hot = 811.7 covers the same machinery + x mul) |
| pyf1_helper | 13.31 | 499 | callee object-entry body (below, §4.3) | YES |
| trampoline | 8.53 | 320 | call-boundary dispatch + binding (§4.2) | YES |
| pyc_rt_frame_local_set | 7.37 | 276 | every frame-slot write: param seed (trampoline), slot_take clear + v re-store, publish (i, x, s) | mixed |
| _Py_Dealloc | 6.11 | 229 | value churn (float/int dealloc) | I2 — oracle pays 11.87% same class |
| pyc_rt_decref | 3.09 | 116 | refcount wrapper (publish boxes, churn) | mixed |
| fire_monitor | 2.57 | 96 | PY_START + PY_RETURN no-tool fast path (2 fires/call) | YES |
| pyc_rt_interp_enter | 2.54 | 95 | frame setup (PushFrame + init + localsplus zeroing) | YES |
| pyc_rt_store_local | 2.43 | 91 | frame-local write wrapper (TLS check + frame_local_set) | mixed |
| PyFloat_FromDouble | 2.27 | 85 | publish re-box (x) + result/monitor box | mostly shared (s_float re-boxes x too) |
| pyc_rt_call | 2.10 | 79 | caller wrapper: warmup_dispatch + profile_ccall + Vectorcall | YES |
| pyc_rt_interp_leave | 1.90 | 71 | frame teardown | YES |
| pyc_rt_slot_take | 1.78 | 67 | param seed: borrow + **PyTuple_New(2)** + clear | YES |
| _PyLong_FromMedium | 1.57 | 59 | PyLong_FromLongLong internals — i's TWO boxes/iter (publish + call arg) | YES (arg box; publish box shared) |
| bound_from_func | 1.44 | 54 | unordered_map find ×2/call (pyc_rt_call + trampoline) | YES — **cuttable** |
| _PyFloat_ExactDealloc | 1.37 | 51 | float churn | I2 |
| PyThreadState_Get | 1.28 | 48 | called by profile_ccall/interp_enter/fire_monitor/gil paths | mixed (mostly differential callers) |
| _PyFrame_ClearExceptCode | 1.24 | 47 | frame-clear machinery — callers all in _PyEval_EvalFrameDefault (ceval); n2/n3 share comparison pending (§6) | pending |
| tuple_dealloc | 1.19 | 45 | slot_take's 2-tuple dies | YES (follows slot_take) |
| pyc_rt_load_global_obj | 1.16 | 44 | `helper` global re-loaded EVERY iteration — no cache (support.cpp:294) | YES — **cuttable candidate** |
| _Py_dict_lookup | 1.09 | 41 | global-load dict chain | YES |
| long_dealloc | 1.07 | 40 | int churn (i's boxes dying) | I2-ish (oracle 2.44%) |
| PyObject_Vectorcall | 1.05 | 39 | vectorcall dispatch into trampoline | YES |
| _Py_NewReference | 0.96 | 36 | alloc of new ints/floats | I2 |
| unicodekeys_lookup_unicode | 0.96 | 36 | global-load dict chain | YES |
| PyDict_GetItemRef | 0.94 | 35 | global-load dict chain | YES |
| PyTuple_New | 0.93 | 35 | slot_take tuple alloc | YES |
| binary_op1 | 0.88 | 33 | PyNumber_InPlaceAdd machinery — **boxed s** | YES (s_float: s unboxed fslot1) |
| PyLong_AsLongLongAndOverflow | 0.80 | 30 | unbox_int internals (callee v unbox) | YES |
| PyObject_GC_UnTrack | 0.70 | 26 | pending caller ID | pending |
| pyc_rt_load_local | 0.69 | 26 | **boxed s load** (runtime call, slot 1) | YES |
| float_dealloc | 0.66 | 25 | float churn | I2 |
| PyEval_GetGlobals | 0.60 | 22 | pending caller ID | pending |
| tuple_alloc | 0.57 | 21 | slot_take tuple | YES |
| float_add | 0.53 | 20 | boxed s add | YES |
| PyNumber_InPlaceAdd | 0.51 | 19 | boxed s add | YES |

### 4.2 The per-iteration sequence (IR + disasm verified, hot copy = 0x5414xx–0x543cxx)

Caller (pyf2_hot), one iteration:
1. `PyIter_Next` (range iterator) → boxed int; `pyc_rt_unbox_int` → islot2.v, .s=1, .d=1
2. publish check islot2.d → `PyLong_FromLongLong` + `store_local(slot 2)` + decref — **mirror box #1 of i**
3. publish check fslot0.d → `PyFloat_FromDouble` + `store_local(slot 0)` + decref — x mirror
4. loc unit fast path (inline instr_ptr + lineno; no runtime call in steady state)
5. `pyc_rt_load_local(frame, 1, "s")` — **boxed s read** (runtime call)
6. `pyc_rt_load_global_obj("helper")` — **global re-load** (runtime call + dict chain)
7. arg state check islot2.s → `PyLong_FromLongLong(islot2.v)` — **mirror box #2 of i (call arg)**
8. `pyc_rt_call(helper, [arg], 1)`:
   - `pyc_warmup_dispatch`: p1_count_ceval check + PyFunction_Check + **bound_from_func hash** + **atomic fetch_add** (dead weight post-window)
   - `profile_call_target` + `pyc_rt_profile_ccall` (CALL-tool check — no tool: pointer reads)
   - `PyObject_Vectorcall` → `trampoline`:
     - **bound_from_func hash** (again)
     - defaults/kwdefaults/closure field reads; **qualname → PyUnicode_AsUTF8** (error-message-only)
     - arity check; 2 empty-vector inits
     - `pyc_rt_interp_enter` (frame.cpp): PushFrame + field init + localsplus zeroing + f_funcobj
     - TLS save/set; positional bind: `pyc_rt_store_local(fr, 0, arg)` (param seed)
     - defaults loop: `frame_local_borrow` per param (all bound → no-op but runs)
     - `Py_EnterRecursiveCall` / Leave
     - `pyc_rt_profile_enter` → fire_monitor PY_START (no tool: fast path)
     - `pyf1_helper` body (§4.3)
     - `pyc_rt_profile_return` → fire_monitor PY_RETURN
     - TLS restore + `pyc_rt_interp_leave`
9. `PyNumber_InPlaceAdd(s, result)` → new float (**boxed s add**: binary_op1 → float_add → PyFloat_AsDouble internally)
10. `pyc_rt_store_local(frame, 1, new_s)` + decref — **boxed s store**
11. loc units, `x = x * 0.9999999` (fmul, .d=1), back-edge

### 4.3 Callee (pyf1_helper object entry), one call

1. loc ABI entry: 9 offset loads from `pyc_rt_loc_abi` + GEPs
2. per-unit loc fast paths (inline)
3. publish check islot0.d (not dirty → skip)
4. `pyc_rt_slot_take(frame, 0)` (frame.cpp): borrow + **PyTuple_New(2)** + flag + 2×INCREF/SET_ITEM + `store_local(slot, nullptr)` (clear)
5. `PyTuple_GetItem(tup, 1)` — extract v
6. more loc units
7. `pyc_rt_unbox_int(v, scratch)` — succeeds → islot0 state seed (.s=1, .v)
8. `pyc_rt_store_local(frame, 0, v)` — **v re-store** (param mirror)
9. sitofp + fmul 1.0000001
10. `PyFloat_FromDouble` — box result (object return ABI)
11. tuple decref (H4's tuple dies: tuple_dealloc)

### 4.4 Oracle comparison (rec_s_callint_n100_orc.data)

| symbol | oracle self% | note |
|---|---|---|
| _PyEval_EvalFrameDefault | 38.87 | everything is ceval (specialized) |
| _Py_Dealloc | 11.87 | value churn — same class as pyc |
| __tls_get_addr (+plt) | 9.68 | TLS in dynamic libpython (pyc: static TLS, ~0) |
| PyFloat_FromDouble + ConsumeInputs | 10.94 | float boxing churn — same class |
| _PyFloat_ExactDealloc + float_dealloc | 6.80 | churn |
| _PyLong_FromMedium + long_dealloc | 5.49 | i boxing churn — same class |
| _PyFrame_PushUnchecked | 2.12 | **call machinery: frame push** |
| PyFloat_AsDouble | 1.96 | unbox result for s += |
| _PyFrame_ClearExceptCode + FrameClearAndPop | 2.94 | **call machinery: frame pop/clear** |
| compactlong_float_multiply + guard | 2.41 | specialized int×float (helper body) |

The oracle's per-call machinery (push + pop/clear + specialize-dispatch)
lives INSIDE _PyEval_EvalFrameDefault's 38.87% + the two frame symbols;
its 361.4/iter boundary cost is that specialized machinery. pyc's boundary
(trampoline 320 + interp_enter 95 + interp_leave 71 + fire_monitor 96 +
pyc_rt_call 79 + slot_take 67 + tuple 66 + param-seed store_local share +
bound_from_func 54 + Vectorcall 39 + callee body 499 + ...) is a different
machinery with a different cost structure — the decomposition below verdicts
each piece.

## 5. Component verdicts (to be filled after §4 + delta-curve resolution)

## 6. Data quality / caveats

- §0 s_callint n99→n100 discrepancy — under investigation (delta curve).