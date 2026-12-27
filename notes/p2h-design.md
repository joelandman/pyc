# P2h design — lazy frame reconstruction: sound inlining

**Ticket:** `rebuild/PERF_PLAN.md` §P2h. **Layer:** A3/A4 + A2.
**Base:** `82cffc0` (devel, post-P2f). **Date:** 2026-12-27.
**Locks:** `compiler/src/rt/frame.cpp`, `compiler/src/lower.cpp`,
`compiler/src/codegen.cpp`. Report-only: `support.cpp` (P2g), `scope.cpp`.

This is a DESIGN document for work item 1. It is written against the code at
the base, and every claim about existing behaviour cites the file/line that
shows it. Claims marked **[measured]** were observed this session; claims
marked **[designed]** are not yet implemented and are not made as facts (I9).

---

## 0. Thesis (the scoping correction)

`notes/p2f-h3-inlining.md` scopes lazy frame reconstruction as "a large new
feature" and "the JIT-deopt pattern extended from slots to whole frames."
That is directionally right but understates what already exists:

**pyc already ships lazy frame reconstruction for a specialised class of
calls — the C12/C15 "quiet call" machinery.** It is not a proposal; it is
landed code on the base, and it is the correct foundation for P2h rather than
something to build beside.

The machinery, named precisely (all cited to support.cpp / codegen.cpp):

- A **frameless body** is emitted per callee: `@pyfN.direct` (C14, float
  return; codegen.cpp:3104 `emit_direct_function`, one unboxed arg per param,
  **no frame pointer**) and `@pyfN.i64` (C15, int return; codegen.cpp:4013
  `emit_int_direct_function`).
- At a qualifying call site the runtime is asked whether the call is
  **quiet**: `pyc_rt_float_quiet` / `pyc_rt_int_quiet`
  (support.cpp:1654, 1901). "Quiet" is `float_trace_armed()` inverted
  (support.cpp:1627): no `c_tracefunc`, no `c_profilefunc`, no in-progress
  trace (`ts->tracing`), and **every** `interp->monitors.tools[i]` byte clear.
- **Quiet + warmup passed + shape matches** → run the frameless `.direct`
  body. Steady state pays **no callee frame** (exactly the ticket's target).
- **Not quiet (a tracer/monitoring tool armed, mid-run or before)** → the
  framed path: `pyc_rt_float_enter` / `pyc_rt_int_enter` build a REAL
  `_PyInterpreterFrame` (`pyc_rt_interp_enter`), fire `PY_START`
  (`pyc_rt_profile_enter`), run the framed body, fire `PY_RETURN`, pop
  (support.cpp:1731). This is **observation paying a one-time
  reconstruction** — the ticket's contract.
- **A direct call that must raise or deopt** reconstructs the frame
  retroactively: `pyc_rt_float_reenter` (support.cpp:1671) — "Frame for a
  direct call that must raise or deopt. The arguments are the values the
  direct entry already evaluated." This is **lazy reconstruction on the
  exception edge**, already built.

So the observation contract is already honoured for the shapes C12/C15 cover:
steady state is frameless, observation reconstructs. **P2h is the generalisation
of this pattern to small non-recursive callees, plus closing the observation
routes C12/C15 do not cover.** It is an extension of landed machinery, not a
greenfield feature. This reframes risk: the soundness argument already exists
for the covered shapes; P2h extends its surface.

## 1. Why the s_call target shape does NOT benefit today **[measured]**

The ticket's recovery target is the s_call shape
(`verify/perf/canary/s_call.py`): `helper(v): return v * 1.0000001`, called
`s += helper(x)` in a 200K loop. P2f measured it at 3935.2 instr/iter vs
s_float's 811.6 (the same loop with the call hand-inlined). If C12/C15 already
did lazy reconstruction, s_call should already be ~811. It is not. Two
independent gates block it, both located and confirmed this session:

### Gate 1 — `can_aug_float` rejects a Call RHS for `+=`/`-=`/`*=`

`lower.cpp:5943 can_aug_float`. For `Div` and `Pow` it accepts
`is_float_leaf(*n.value)` (lower.cpp:5951), and `is_float_leaf` accepts a
`Call` or `Subscript` (lower.cpp:5317). But for `Add`/`Sub`/`Mult` it requires
`is_float_expr(*n.value)` (lower.cpp:5956), and `is_float_expr`
(lower.cpp:5330) handles only Constant/Name/UnaryOp/BinOp — **it falls through
to `return false` for a Call** (lower.cpp:5357).

Consequence: `s += helper(x)` fails `can_aug_float`, so `lower_augassign`
(lower.cpp:6210) skips `try_aug_float` and falls to the generic
`PyNumber_InPlaceAdd` path (lower.cpp:6217), which lowers `helper(x)` through
`lower_call` → `Op::CallObject` → `pyc_rt_call` → trampoline → framed native
body. That is the 3935/iter.

**Discriminating experiment (this session).** `s_call.py` compiled
`--emit-llvm` contains **zero** `pyc_rt_float_quiet` / `pyc_rt_float_enter`
references and calls the helper only via `pyc_rt_call`. The same loop with the
call rewritten to a plain assignment `s = s + helper(x)` **does** emit
`pyc_rt_float_enter`/`pyc_rt_float_quiet` (4 references) — i.e. it reaches the
C12 machinery. The only difference is `+=` vs `=`. This isolates Gate 1 as the
augassign path, not the float-call machinery.

### Gate 2 — the frameless `.direct` body cannot take a float argument

Even when a float call reaches C12, the **frameless** sub-path
(`emit_call_float_direct`, codegen.cpp:3513) is only used when `use_direct`
holds, which needs every argument to pass `direct_arg` (lower.cpp:4209). For a
`'d'` (double) spec, `direct_arg` accepts only a **float constant**
(lower.cpp:4227-4235) — not a float local. The s_call argument `x` is a float
local, so `use_direct = false` and the call site uses the **framed**
`pyc_rt_float_enter` path (confirmed in IR: the plain-assign variant calls
`@pyf1_helper.f64` via `pyc_rt_float_enter`, and **zero** call sites invoke
`@pyf1_helper.direct`).

The `'d'` spec itself is unreachable by design: `direct_params_of`
(lower.cpp:3475) emits `'i'` only for int params and `return false` for any
non-int param, with the P2b comment (lower.cpp:3487): "a float-candidate
parameter would make the framed body FloatLoad its slot, and FloatLoad is not
direct-ok ... Keep the 'd' spec unreachable ... until the direct body can load
param slots." So the frameless body for a float-param callee does not exist
yet.

**Net.** To take s_call to ~811/iter, P2h must clear BOTH gates: make the
`+=` float shape reach the inline mechanism (Gate 1), and give the inlined
body a way to consume a float argument without a frame (Gate 2). Neither is a
one-liner; both are scoped below.

## 2. Reconstruction metadata format (work item 1, deliverable a)

What an inlined site must emit so a frame can be reconstructed on demand. The
existing C12 mechanism carries a subset of this implicitly (the callable stash
`pyc_float_direct_fn`, support.cpp:1664; the arg array). P2h generalises it
into an explicit per-site record. **[designed]**

An inlined call site of callee `C` with positional args `a[0..n)` emits, as
static (compile-time) data plus a runtime record:

| field | content | source |
|---|---|---|
| `code` | `C`'s `PyCodeObject*` (identity for the frame's `f_executable`) | the callee's bound code object |
| `func` | the `PyFunctionObject*` of `C` (for `f_funcobj`, globals, qualname) | the def-time function |
| `nargs`, `argnames` | arity + parameter names (slot order) | `Bound::argnames` (support.cpp:709) |
| `args` | the evaluated argument values (owned `PyObject*`), in slot order | the call site's arg expressions |
| `line_map` | per-instruction source line of `C`'s body (for the caret / `f_lineno`) | the callee's `SourceLoc` table |
| `raise_line` | the line of the raising instruction, when the body can raise | the callee body loc |
| `firstlineno` | `C`'s `co_firstlineno` (PyTrace_CALL reports the def line) | frame.cpp:161-166 invariant |

The record is **built lazily**: in the quiet steady state nothing is stored
beyond what the frameless body already keeps (the arg values live in registers
/ the direct body's locals). The record is materialised only on a reconstruction
trigger (§3), at which point the cost is paid once. This mirrors C12's
`pyc_rt_float_reenter`, which reconstructs from "the values the direct entry
already evaluated" (support.cpp:1668-1670).

**f_locals materialisation.** A reconstructed frame's `localsplus` is seeded
from `args` (slot order) exactly as `pyc_rt_float_enter` does
(support.cpp:1775-1776 `pyc_rt_store_local(fr, i, args[i])`). `f_locals` /
`locals()` then read through the normal frame path
(`snapshot_newlocals_into_fast`, frame.cpp:1234). No new layout: the
reconstructed frame is a real `_PyInterpreterFrame` on the datastack
(`pyc_rt_interp_enter`, frame.cpp:136), so every existing frame-observation
route works on it unchanged. **[This is the key soundness property: P2h does
not invent a frame representation — it reuses `pyc_rt_interp_enter`.]**

## 3. Trigger points and blast radius (work item 1, deliverable b)

Each observation route that can see an inlined callee, what it needs, and the
blast radius. The gate principle (I1a): **if reconstruction is not implemented
for a reachable route, the skeleton must REFUSE to inline that callee (fall
back to the real call), not diverge.**

### 3.1 Exception unwind / traceback  ← the PoC path

- **What breaks:** an exception raised in the inlined body unwinds in the
  caller's frame. `pyc_rt_traceback_here` (frame.cpp:1212) calls
  `PyTraceBack_Here` on `ts->current_frame` — the CALLER. The oracle's
  traceback shows the CALLEE frame + line (p2f-h3-inlining.md §3:
  `[('<module>', 11), ('raiser', 9)]`). Divergence.
- **What reconstruction does:** on the raise edge, build the callee frame
  (`pyc_rt_interp_enter` with `code`/`func`/`args` from §2), set its
  `instr_ptr` to the raising instruction's unit (so `tb_lasti`/caret resolve
  to the callee's line), `PyTraceBack_Here` it, then pop. This is exactly the
  existing `pyc_rt_float_reenter` pattern (support.cpp:1671) generalised.
- **Blast radius:** the inlined body's error edge (codegen); a new runtime
  entry in frame.cpp (P2h lock) for "reconstruct callee frame + traceback."
  `support.cpp` need: none if the entry lives in frame.cpp; **REPORT** if the
  existing `pyc_rt_profile_ccall`/`craise` replay must also fire (the C-boundary
  CALL/C_RAISE events for the reconstructed call — see §3.6).
- **Gate:** the PoC implements this route; a callee whose body can raise is
  inlineable ONLY because this route is implemented. A callee raising through a
  route P2h has not covered must be refused.

### 3.2 Tracer / monitoring arming, INCLUDING MID-LOOP

- **What breaks:** `sys.settrace` / `sys.monitoring` armed mid-run expect
  `PY_START`/`PY_RETURN`/LINE for the callee. An inlined call fires none.
- **What reconstruction does:** this is the case C12/C15 already solve with the
  **quiet check**. `float_trace_armed()` (support.cpp:1627) reads the live tool
  bytes at call time; if any tool is armed the call takes the framed path. The
  check is per-call, so MID-LOOP arming is caught on the next call: the first
  call after arming is not quiet → framed → events fire. This matches obs_tracer
  (arms mid-run by design). **[The per-call quiet check is the mid-loop
  soundness argument; it is already landed for C12.]**
- **Blast radius:** none new — the quiet check is the gate. The skeleton must
  route every inlined call through a quiet check equivalent to
  `float_trace_armed`. **A callee inlined WITHOUT a per-call quiet check is an
  I2 divergence** (mid-loop arming would miss it). This is a hard requirement,
  not an optimisation.
- **LINE events inside the callee:** a reconstructed/framed callee runs the
  framed body, which carries the normal loc machinery (frame.cpp `set_lasti`),
  so LINE fires as it does today. The frameless body fires no LINE — correct,
  because when it runs, no LINE tool is armed (quiet).

### 3.3 `sys._getframe` / `inspect`

- **What breaks:** the callee frame is absent from the `f_back` chain.
- **Analysis:** the only way to observe the callee's frame from OUTSIDE its
  execution is a callback into the caller during the callee's run — impossible
  for a pure-arithmetic callee (no calls, §4 predicate). `sys._getframe(0)` in
  the caller sees the caller; `sys._getframe(1)` sees the caller's caller —
  both correct, because the inlined callee does not push a frame and the oracle
  only has the callee frame DURING the callee's own execution (which cannot call
  back). So `_getframe` is safe for the first-cut predicate.
- **Gate:** the conservative predicate (§4) must EXCLUDE any callee body that
  contains a call, `inspect`, `_getframe`, or anything that could re-enter the
  caller. If excluded, no divergence.

### 3.4 `locals()` / `f_locals` in the callee

- **What breaks:** no callee frame to read.
- **Analysis:** only the callee body itself can call `locals()` on its own
  frame. The first-cut predicate excludes any body containing a call (hence no
  `locals()`). Reconstructed frames (§2) seed `localsplus` from args, so even a
  future route that reads `f_locals` on a reconstructed frame works.
- **Gate:** predicate excludes call-containing bodies. **[designed]**

### 3.5 Debugger step-into

- **What breaks:** cannot step into an inlined call.
- **Analysis:** step-into requires a tracer (settrace), which arms → quiet
  check fails → framed path → real frame → step-into works. Same gate as §3.2.
- **Gate:** the quiet check covers it. No separate mechanism.

### 3.6 Monitoring event replay for the reconstructed call (support.cpp NEED)

- **What is needed:** when a call is reconstructed (framed path, §3.2) or the
  traceback is synthesised (§3.1), CPython's event stream for that call
  (`PY_START`/`PY_RETURN`/`PY_UNWIND`, and the C-boundary `CALL`/`C_RETURN`/
  `C_RAISE`) must fire exactly as the oracle's. The existing framed path fires
  these via `pyc_rt_profile_enter`/`return` and `pyc_rt_profile_ccall`/`craise`
  (support.cpp:1328-1343, 1688-1702).
- **REPORT (P2g owns support.cpp):** if P2h's reconstruction needs a NEW
  replay entry (e.g. firing `CALL`/`C_RETURN` for a call that was inlined and
  is now being observed retroactively, outside the existing float_enter path),
  that entry belongs in support.cpp and P2g must add it. P2h does NOT edit
  support.cpp. The design keeps reconstruction in frame.cpp where possible;
  the one anticipated support.cpp need is **fire_monitor replay for a
  reconstructed call** — reported here, not implemented.
- **mon_events caveat:** the known pre-existing 2-event C_RETURN delta (40v38)
  must not grow. Any reconstruction path that adds a C_RETURN would grow it —
  so reconstruction must not add C events beyond what the oracle has.

## 4. The conservative inline predicate (first cut) **[designed]**

A callee is inlineable by the skeleton ONLY IF all hold (I1a: else refuse, keep
the real call):

1. **Non-recursive** (a recursive callee needs the frame anyway — P2g/nqueens
   route; p2f-h3-inlining.md §4). Static check: the callee's body does not
   reference the callee name.
2. **No closure / freevars / cells** (`Bound::nfree == 0`; first cut).
3. **No `yield` / async** (generator bodies run in the eval loop, TRACING.md
   §1.4 — not inlinable).
4. **Body is pure arithmetic over params**: only constants, params, and
   `+ - * / ** unary` BinOps/UnaryOps. **No Call, Subscript, Attribute,
   comprehension, `locals`, `_getframe`, `inspect`, comparison chains that
   could re-enter.** This is what makes §3.3/§3.4 safe and keeps the frameless
   body a straight-line double/i64 computation.
5. **Small**: a bounded statement count (the ticket's "SMALL" scope).
6. **Arity matches** the call site (no `*args`/`**kwargs`, no starred/keyword
   args at the site — mirrors `float_call_ok`, lower.cpp:4188).

The predicate is a NAMED conservative predicate (not a dispatch chain on type
or method names — I3): it classifies the callee's BODY SHAPE, which is a
property of the lowered IR, not a runtime type test.

## 5. The two gates to clear (skeleton scope) **[designed]**

From §1, the skeleton must clear:

- **Gate 1 (can_aug_float):** make the `+=`/`-=`/`*=` float shape reach the
  inline mechanism when the RHS is a qualifying inlineable call. Two candidate
  routes, to be chosen by experiment:
  - (1a) Widen `can_aug_float`'s Add/Sub/Mult RHS test from `is_float_expr` to
    `is_float_leaf` **when the gate flag is on**, so `s += helper(x)` reaches
    `try_aug_float` → `emit_fval(Call)` → `emit_float_call`. Risk: changes a
    default lowering decision; must be gated and must not move the corpus.
  - (1b) Inline at the call site BEFORE the augassign test, rewriting the
    qualifying call to its arithmetic form so the existing `is_float_expr`
    accepts it. More surgical but touches ordering.
- **Gate 2 (frameless float arg):** give the inlined body a frameless path that
  consumes a float argument. Candidate: extend the direct body to load a float
  param slot (the P2b-blocked 'd' spec), OR inline the arithmetic caller-side
  (the arg is already a double in the caller's float fast path) so no callee
  param slot is needed at all. The caller-side route avoids Gate 2's hard part
  and is the preferred first cut. **[to be decided by experiment, §7]**

## 6. Blast radius summary (per trigger)

| trigger | route | new code | support.cpp need |
|---|---|---|---|
| exception / traceback (§3.1) | reconstruct callee frame + `PyTraceBack_Here` | frame.cpp entry + inlined-body error edge | maybe fire_monitor replay — REPORT |
| tracer/monitoring arm (§3.2) | per-call quiet check → framed path | none (reuse `float_trace_armed` shape) | none |
| `_getframe`/`inspect` (§3.3) | predicate excludes re-entrant bodies | predicate only | none |
| `locals`/`f_locals` (§3.4) | predicate excludes; reconstructed frame seeds slots | predicate + §2 seeding | none |
| debugger step-into (§3.5) | quiet check (armed → framed) | none | none |
| monitoring replay (§3.6) | framed path fires existing events | none if framed | **fire_monitor replay for reconstructed call — REPORT** |

## 7. Open experiments (before skeleton code)

Per "never guess — hypothesise and test," these are discriminated before the
skeleton is written:

- **E1.** Confirm Gate 1 is the only augassign blocker: does widening
  `can_aug_float` (gated) make s_call reach `emit_float_call`? (Predicted: yes,
  from the `=` vs `+=` experiment.) Control: the plain-assign variant already
  reaches C12.
- **E2.** Which Gate-2 route gives the frameless path for a float arg:
  caller-side arithmetic inline vs direct-body float-slot load? Predicted:
  caller-side is smaller and avoids the P2b FloatLoad-not-direct-ok problem.
  Discriminator: instruction count of the inlined shape vs s_float's 811.6.
- **E3.** Does the reconstructed-callee traceback match the oracle byte-for-
  byte on a raising inlineable callee? (The PoC; predicted yes if the
  reconstructed frame's `instr_ptr` lands on the raising unit.)

Findings land in `notes/p2h-quantification.md` as they are measured.