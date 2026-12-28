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
| _PyFrame_ClearExceptCode | 1.24 | 47 | **per-call frame teardown**: called by `pyc_rt_interp_leave` (frame.cpp; call site 0x57350b verified via nm). Same class as the oracle's FrameClearAndPop (2.94% of 1212.7 = 36/iter). NOT warmup-only: n2/n3/n100 shares all 1.2–2.2% (per-call, scales with calls). The earlier "callers all in ceval" read was a call-graph grep showing only top callers. | YES — irreducible (frame teardown, observation contract; frame.cpp = P2h) |
| tuple_dealloc | 1.19 | 45 | slot_take's 2-tuple dies | YES (follows slot_take) |
| pyc_rt_load_global_obj | 1.16 | 44 | `helper` global re-loaded EVERY iteration — no cache (support.cpp:294). With its dict chain (_Py_dict_lookup 41 + unicodekeys_lookup_unicode 36 + PyDict_GetItemRef 35 + PyEval_GetGlobals 22) the global-load component is ~178/iter (4.7% of the boundary). | YES — **cuttable candidate** (version-tagged cache); soundness needs 3.14 dk_version validation (value-rebind invalidation unverified) — follow-up, not landed |
| _Py_dict_lookup | 1.09 | 41 | global-load dict chain | YES |
| long_dealloc | 1.07 | 40 | int churn (i's boxes dying) | I2-ish (oracle 2.44%) |
| PyObject_Vectorcall | 1.05 | 39 | vectorcall dispatch into trampoline | YES |
| _Py_NewReference | 0.96 | 36 | alloc of new ints/floats | I2 |
| unicodekeys_lookup_unicode | 0.96 | 36 | global-load dict chain | YES |
| PyDict_GetItemRef | 0.94 | 35 | global-load dict chain | YES |
| PyTuple_New | 0.93 | 35 | slot_take tuple alloc | YES |
| binary_op1 | 0.88 | 33 | PyNumber_InPlaceAdd machinery — **boxed s** | YES (s_float: s unboxed fslot1) |
| PyLong_AsLongLongAndOverflow | 0.80 | 30 | unbox_int internals (callee v unbox) | YES |
| PyObject_GC_UnTrack | 0.70 | 26 | **caller identified: `tuple_dealloc`** (call site 0x321c2a) — the slot_take 2-tuple dying. Follows H4/tuple_alloc; the only GC-tracked hot dealloc (float/int are not GC-tracked). | YES — frame.cpp (slot_take machinery) |
| pyc_rt_load_local | 0.69 | 26 | **boxed s load** (runtime call, slot 1) | YES |
| float_dealloc | 0.66 | 25 | float churn | I2 |
| PyEval_GetGlobals | 0.60 | 22 | **caller identified: `pyc_rt_load_global_obj`** (0x561a0b) + the other global accessors — part of the per-iter global-load chain, not a separate component. | YES (folded into the global-load chain) |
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

## 5. Component verdicts

Reducibility verdicts for every named component. "Landed" = shipped in
`support.cpp` this ticket (see `notes/p2g-cuts.md`); "report" = needs a
lock this ticket does not hold (codegen/lower/frame) or a soundness
investigation that does not fit the ticket; "irreducible" = observation
contract (I2) or the object ABI.

| component | /iter | verdict | basis |
|---|---|---|---|
| C3a `pyc_warmup_dispatch` (map find + atomic per call, post-window) | ~35 | **LANDED (cut 1)** | counter dead post-window; early exit on `vectorcall == func_vectorcall`. Soundness in p2g-cuts.md. |
| T3 qualname→UTF8, T5 vector inits, T11 defaults scan, T2 field reads | ~140 (of cut 2's 181) | **LANDED (cut 2)** | fast shape: these sections cannot fire; fast path runs the identical frame sequence. |
| T1 `bound_from_func` (trampoline-side map find) | ~27 | report | 1-entry memo would save ~27/iter (0.7%); marginal, not landed. The warmup-side find is cut 1. |
| Global-load chain (load_global_obj + dict + GetGlobals) | ~178 | report | cuttable via version-tagged cache, but 3.14 `dk_version` value-rebind invalidation is unverified — a stale global is a wrong value (I1). Follow-up ticket. |
| C2/H8 arg re-box + param mirror (i boxed twice, v re-stored) | ~90 | report | codegen/typing (H1): pass the unboxed value when the callee param is typed. Not boundary machinery. |
| C7/C8 boxed `s` (load_local + PyNumber_InPlaceAdd + store_local) | ~130 | report | shape issue: `s` is not an unbox candidate (s_float keeps it unboxed — that IS the differential). H1 typing. |
| H4 `slot_take` (PyTuple_New(2) + clear + GC_UnTrack + tuple_dealloc) | ~133 | report | frame.cpp (P2h lock). PEP 709 slot-swap machinery; per-call tuple alloc/dealloc. Biggest single frame-side component. |
| T7/T16 `interp_enter`/`interp_leave` (incl. ClearExceptCode 47) | ~213 | irreducible | frame lifecycle = observation contract (P2f H3). frame.cpp. Oracle pays the same class (push 2.12% + pop/clear 2.94%). |
| T13/T15 `fire_monitor` PY_START/PY_RETURN | ~96 | irreducible | observation contract; already a no-tool fast path (pointer reads). |
| T12 `EnterRecursiveCall`/Leave | ~20 | irreducible | RecursionError parity is observable (I2). |
| C3c `profile_ccall`, C3d `PyObject_Vectorcall`, C3e | ~118 | irreducible | CALL-tool check must fire when armed; vectorcall is the dispatch. |
| H1/H2/H6 loc ABI + per-unit loc fast paths | ~150 | report | codegen-side per-call fixed cost. |
| H7 `unbox_int`, H10 `PyFloat_FromDouble` (result) | ~115 | irreducible | object ABI (boxed arg in / boxed result out). |
| C10/H11 value churn (dealloc, _Py_NewReference) | ~300 | irreducible | I2 — oracle pays the same class (11.87% + 5.49% + 6.80%). |
| C1 FOR_ITER + unbox, C4/C5/C6/C9 loop glue | ~350 | irreducible | loop machinery; shared with s_float's baseline. |

**Landed total: ~181/iter (4.8% of the 3751.2 boundary; 6.2% of the
2939.5 differential).** Measured: s_callint ladder 3751.4 → 3570.2
per call (min-of-3); s_callint canary cycles −8.4%, instructions −4.2%.

**Largest report-side components** (for the coordinator's next ticket):
slot_take ~133, boxed-s ~130, loc ABI ~150, global-load ~178, arg-box
~90. Together ~680/iter — more than the landed cut, but each needs a
lock or soundness work this ticket does not hold.

## 6. Data quality / caveats

- **§0 n99→n100 discrepancy: RESOLVED.** It is one-sided run noise on
  large binaries (§0a); min-of-3 on the small-binary ladder is the
  estimator. The n5→n6 "outlier" was noise (3750.5/iter, in band).
- **Wall-clock on this host is frequency-noisy** (load ~5.4, boost
  drifts within a session). One battery read s_i64 at −14.4% wall with
  FLAT cycles (277.9M vs 279.5M) — pure drift. **Cycles and instruction
  counts are the reliable metrics** (deterministic per binary, <0.1%
  run spread); wall is used only for same-session interleaved
  comparisons, and any wall claim is cross-checked against cycles.
- **L1i code-layout cliff (major finding, see p2g-cuts.md §cliff).**
  L1i is 32K/8-way/64-set. The s_call/s_callmix canary binaries sit on
  a set-conflict cliff: ANY support.o .text growth shifts the ThinLTO
  global layout and explodes L1-icache-load-misses ~15x (+10-15%
  cycles), reproduced with a DEAD-CODE probe at identical instruction
  counts. This constrains every future A2 runtime change on this host
  (P2h's frame.cpp edits shift the frame block directly). The canary
  gate "no canary regresses" is unsatisfiable by any support.cpp cut
  here; p2g-cuts.md documents the landed cut's gate status honestly.
- **mon_events 40v38 C_RETURN delta**: pre-existing, report-only,
  unchanged by this ticket (verified byte-identical delta shape).
- ThinLTO (`-flto=thin -fuse-ld=lld` at -O1+) makes function placement
  a global linker decision: adding any function reshuffles the whole
  binary. Per-binary layout sensitivity varies (s_callint improved,
  s_call regressed, under the same cut).