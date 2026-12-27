# P2f H3 — small-helper inlining: written scoping (the documented alternative)

**Status: scoping deliverable (implementation not required by the ticket).**
H1 (param typing) is falsified as the dominant fix and bounded at ~6%
(`notes/p2f-h1-param-typing.md`); H2 (direct float-call ABI) depends on H1 and
is therefore not tested (ticket: "test only if H1 lands"). H3 is the only
remaining lever that can reach the ticket's contract (native parity at the
nested-call shape) — and this scoping explains why it is NOT a quick win.

## 1. The hypothesis (ticket)

> pyc has NO inlining mechanism; inlining `helper` into `hot` reduces s_call to
> the s_float shape (812/iter — beats the oracle). This is a large new compiler
> feature ... a written scoping of inlining (blast radius, interaction with the
> observation contract, expected recovery) is a VALID deliverable.

## 2. Expected recovery — MEASURED, not estimated

`s_float.py` is **exactly s_call with `helper(x)` replaced by `x * 1.0000001`**
(the helper inlined by hand), same `hot(2.0)` entry, per-iter normalized
(2M trips vs s_call's 200K). So the recovery is already measured:

| shape | pyc instr/iter | oracle instr/iter | ratio (orc/pyc) |
|---|---|---|---|
| s_call (call per iter) | 3935.2 | 1143.3 | 0.29× |
| **s_float (= s_call inlined)** | **811.6** | 846.4 | 1.04× |
| s_inl (other inlined arithmetic) | 646.4 | 763.7 | 1.18× |

Inlining `helper` would take s_call from 3935.2 toward **811.6/iter** — it
recovers the **entire 3123.7/iter call overhead**, and pyc would then BEAT the
oracle's s_call (1143.3): ratio 1143.3 / 811.6 ≈ **1.41×**. This is the only
lever that clears the ticket's parity contract; H1's ceiling (6%) cannot.

## 3. The crux — inlining collides with the observation contract (I2)

**CPython does not inline ordinary function calls.** It inlines comprehensions
only (PEP 709, 3.12+), and that inlining is itself observable (no `<listcomp>`
frame) — pyc already matches it (TRACING.md §4: "Comprehensions produce no
`<listcomp>` slices — CPython 3.12+ inlines them (PEP 709); the oracle
agrees"). Ordinary calls always create a real frame in CPython. Verified on the
oracle (2026-12-27, sysroot 3.14.7, scrubbed env):

```
def helper(v): return sys._getframe().f_lineno   # -> reads ITS OWN frame: 3
traceback of a raise inside a callee shows the callee frame:
  [('<module>', 11), ('raiser', 9)]
```

pyc matches this: every call creates a real `_PyInterpreterFrame`, and the
obs_* suite (obs_getframe / obs_locals / obs_traceback / obs_tracer /
obs_unbound) plus the monitoring probes (mon_line / mon_events) pin it — all
byte-identical to the oracle at this base (verified this session; mon_events
carries only the known pre-existing 2-event C_RETURN delta, 40 vs 38).

**The call overhead IS the observation contract.** The 3123.7/iter is frame
setup + per-call publish + per-call monitoring events (PY_START/PY_RETURN) +
trampoline dispatch (quantification notes §3). Inlining removes the callee
frame — and with it:

| observation route | what inlining breaks | gated by |
|---|---|---|
| tracebacks | an exception in the inlined callee loses its frame/line | obs_traceback |
| `sys._getframe` / `inspect` | the callee frame is absent from the stack | obs_getframe |
| `locals()` / `f_locals` in the callee | no callee frame to read | obs_locals |
| `sys.settrace` call/line events | the inlined call fires no call/line events | obs_tracer, mon_line |
| `sys.monitoring` PY_START/PY_RETURN | no per-call events for the inlined call | mon_events |
| debugger step-into | cannot step into an inlined call | (TRACING contract) |

You cannot have both full observable-state parity (I2) and an inlined call:
the frame you would delete is the thing observation reads. Any inlining that
does not reconstruct this is a silent-wrong-answer surface (I1) at the
observation layer — exactly what the obs_* suite exists to catch.

## 4. Sound design options (and why each is hard)

**(a) Inline only when observation is provably absent.** Decide at compile
time that no tracer/monitoring/traceback can observe the call. **Not viable:**
observation state is runtime-mutable — a `sys.settrace`/`sys.monitoring` tool
can be armed mid-run (obs_tracer installs one MID-LOOP by design), and an
exception can observe the frame at any point. There is no static proof, and a
runtime check per call costs most of what inlining saves.

**(b) Lazy frame reconstruction (the JIT-deopt pattern).** Inline the body for
speed, but emit metadata sufficient to RECONSTRUCT the callee frame on demand —
at an exception, when a tracer is armed, on `getframe`. Steady state pays no
frame; observation pays a one-time reconstruction. **Sound, but a large new
feature:** it is the "lazy publish" idea (P2 work-item-2) extended from slots to
whole frames, plus deopt-style reconstruction of f_locals/traceback/monitoring
state. Blast radius: lowering (inline the callee body at the call site — args,
closures, recursion, early returns), the frame runtime (reconstruction), and
every obs_* route. This is the only route that is both sound and fast.

**(c) Cut the call-boundary cost WITHOUT inlining.** Keep the frame (parity),
make it cheaper: lazy publish (partially landed in P2), cheaper frame setup,
cheaper dispatch, fewer per-call monitoring fires. Helps EVERY call shape
(s_call, s_callint, s_callmix, and the nqueens `rec` shape) with no divergence.
Much of the machinery (trampoline, `pyc_rt_call`, frame enter/leave,
`fire_monitor`) lives in **support.cpp — not editable in this ticket** (report
as a runtime need). This is the lower-risk path but its ceiling is bounded by
how much of the 2940/iter boundary cost is reducible without deleting the
frame.

**(d) Opt-in divergence** (a decorator/flag that inlines and accepts the
observability loss). Changes observable behavior; not permissible under I2
unless the user explicitly opts in and accepts a program that diverges from
CPython under tracing. Out of scope for a parity-gated compiler.

## 5. Blast radius if (b) is pursued (the "large new compiler feature")

- **Lowering (lower.cpp):** inline the callee body at the call site; handle
  argument passing, closures/freevars, recursion (a recursive call cannot be
  inlined — the `rec` shape needs the frame anyway), early returns, and the
  existing boxed/float/direct call paths. The call-site machinery
  (`emit_float_call`, `direct_call_filler`, `trampoline` emission) all assume a
  real callee.
- **Frame runtime (frame.cpp / support.cpp — NOT editable here):** frame
  reconstruction on deopt/observation; f_locals materialization; traceback
  frame synthesis; monitoring event replay for the reconstructed call.
- **Observation contract:** every obs_* route and the TRACING.md contract
  (LINE events, caret `instr_ptr`/`f_lineno`, tracer redirect, monitoring
  parity) must be preserved through reconstruction. This is the bulk of the
  work and the bulk of the risk.
- **Verification:** the obs_* suite, mon_* probes, and the 917-case corpus must
  stay byte-identical; `dis(adaptive=True)` state parity (spec_diff) must hold.

## 6. Recommendation

- **H3 is real but is not a quick win.** It is the only lever that clears the
  parity contract (recovery to ~812/iter, ratio ~1.41×, measured), but sound
  inlining requires lazy-frame reconstruction (option b) — a large feature whose
  center of gravity is the frame runtime (support.cpp/frame.cpp, outside this
  ticket's layer).
- **The nqueens gate is really about call-boundary cost, not param typing.**
  The parked 12.7× needs native call-heavy shapes (`rec`) to WIN. A 6% H1 gain
  does not get them there; neither does anything short of deleting the frame
  (inlining) or making the frame substantially cheaper (option c). Both routes
  run substantially through support.cpp/frame.cpp.
- **Recommended sequencing for the coordinator:**
  1. Do NOT adopt H1 (6% ceiling, falsified premise, slot-machinery risk).
  2. Treat the call-boundary cost (2940/iter, ~94%) as the real target. Split
     it: the compiler-side reducible part (lazy publish completion) vs the
     runtime-side part (trampoline/dispatch/frame setup/monitoring — support.cpp
     needs report).
  3. If inlining is wanted for nqueens, scope it as option (b) (lazy frame
     reconstruction) as its own multi-ticket feature, owned jointly with the
     frame runtime — not as a P2f-sized change.

## 7. What was measured vs designed

- **Measured:** the recovery (s_float 811.6 = s_call inlined; s_call 3935.2;
  oracle 1143.3); the call-overhead decomposition (quantification notes);
  CPython function calls create observable frames (oracle probe, this session);
  the obs_* suite is byte-identical at base (this session).
- **Designed (not implemented, not measured):** options (a)–(d), the blast
  radius, and the sequencing. These are design analysis, labeled as such per
  I9. No inlining code was written.