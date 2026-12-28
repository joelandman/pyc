# P2h route C record — PoC landed by the "machinery pre-existed" branch

**Assembled by the coordinator** from the agent's committed notes
(`bd96087`), its scratch artifacts, and an independent re-verification
with a clean rebuild from the committed source. The agent session hit
the output token limit three times; its milestone commits preserved
the state. This record is the integration input.

## Route C (the coordinator's decision)

Of the three routes the agent offered (A: scope.cpp augassign rule +
Gate-1 widening; B: assign-form re-scope + live-double `direct_arg` +
PoC; C: PoC-only on the assign-form int-arg raiser via the existing
dbail path), the coordinator chose **C** — smallest, in-lock, and it
lands the ticket's core deliverable (the soundness proof on a real
observation path) while the steady-state evidence was already
measured. A and B are deferred to scoped follow-ups (P2h-i/P2h-ii
below): A is a program-wide float-typing change that gets its own
ticket and gates (P2f measured that typing changes carry risk), and
B's live-double work is "real work, not a one-liner" against a
session context that had already truncated twice.

## The PoC (agent-authored probes, coordinator-verified)

Two probes on the assign-form int-arg raiser — `raiser(v): return
1.0 / v`, a small non-recursive float-returning callee with an INT
param, so it gets a `.direct` body; the assign-form call site
`s = s + raiser(i)` runs frameless after warmup (kWarmupCalls=2):

1. **`p2h_poc_tb.py` — traceback reconstruction.** `raiser(0)` divides
   by zero INSIDE the `.direct` body → FloatDiv zero-check → `dbail`
   → `pyc_rt_float_reenter` reconstructs the callee frame → the framed
   `.f64` body re-runs and raises. The probe checks the raise-point
   frame: callee `co_name`, its line, and `f_locals.get("v")` at the
   raise — the three things a wrong reconstruction gets silently wrong.
2. **`p2h_poc_tr.py` — MID-LOOP tracer arming.** A `sys.settrace`
   tracer is installed at i==10; the per-call quiet check (which
   consults `float_trace_armed`) must refuse the frameless path from
   that point, so the tracer sees the raiser's call/line events
   exactly as the oracle's real calls do; an armed raise must produce
   the oracle traceback; after disarm, frameless resumes. Output is
   the observed event stream + traceback (deterministic sorted sets).

## Results

| check | result |
|---|---|
| `p2h_poc_tb` pyc vs oracle (stdout+stderr) | **IDENTICAL** |
| `p2h_poc_tr` pyc vs oracle (stdout+stderr) | **IDENTICAL** — 42 events; event_set `{call@18, line@19, exception@19, return@19}` — the armed call fires the raiser-frame events exactly as the oracle |
| verification binary | clean rebuild from the committed source (the agent's earlier binary carried reverted-prototype `[P2HDBG]` instrumentation — dead code, Gate 0 holds, but re-verified from clean source: compile stderr empty, both probes still IDENTICAL) |
| `make -C verify fast` | **917/917, 100%**, 915 byte-identical (agent-run; the branch has ZERO compiler diff vs `82cffc0`, so this re-confirms the base) |
| steady state (already measured, `p2h-quantification.md`) | `v_assignint` (`s = s + helper(i)`) **1.499×, IDENTICAL, frameless** (`.direct` + quiet present) |
| reconstruction cost | **INCOMPLETE** — the measurement harness hit an argv bug (scratch `d2.txt`: the probe path was passed as `N`); re-measurement folds into P2h-i |

**Verdict: the reconstruction machinery pre-existed.** The
dbail → `pyc_rt_float_reenter` path (C12/C15 quiet-call machinery —
the design's "foundation" finding) already reconstructs the frame on
the raise edge correctly, including the mid-loop-arming refusal. No
new machinery was needed for this shape; the PoC's deliverable is the
byte-identity proof + the cost-measurement gap it exposed. The
support.cpp fire_monitor replay need (design §8) is NOT triggered by
this PoC — the existing quiet check covers mid-loop arming; revisit
only if P2h-i's float-arg path needs it (report, not edit).

## Gate 0 (the agent's finding, recorded in `bd96087`)

The augassign canary shape (`s += helper(i)`) is blocked UPSTREAM of
every gate the design named: `can_aug_float` requires the target to
already be a float local, and scope.cpp's float-local set
(`is_float`/`float_locals`, lines 1032-1058/1132/1194) drops an
augassign target whose RHS is a bare Call. The gated `can_aug_float`
widening + `float_call_frameless_ok` prototype was built, instrumented
(`floatlocal=0` — it never fired), and REVERTED (dead code while Gate
0 holds; ~30 lines, re-lands trivially once A or B is chosen). This
contradicts the design's gate list — the fourth correction in the
premise chain (P1 ×2, P2e ×2, P2f ×1, this one).

## Follow-ups (scopes in `p2h-design.md` §8 / `p2h-quantification.md` §7, updated by this record)

- **P2h-i** — float-arg live-double `direct_arg` (lower.cpp:4227,
  in-lock) + the traceback PoC on an assign-form FLOAT-arg raiser +
  the reconstruction-cost measurement (fix the harness argv bug).
  Cross-lock: support.cpp fire_monitor replay IF the float-arg path
  needs it (report — P2g's lock).
- **P2h-ii** — the scope.cpp augassign rule (treat a call to a
  registered `float_fn_` function as float in the augassign rule) +
  the Gate-1 widening re-land. Its own ticket: program-wide float
  typing → corpus sweep + fail-closed verification + Lib/test
  regression surface get their own gates.
- Probe promotion: both PoC probes → the language corpus
  (`direct_call_traceback.py`, `direct_call_tracer_arming.py`),
  baseline 939 → 941.