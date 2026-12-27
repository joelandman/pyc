# P2f deliverable — s_call residual: callee param typing (work item 4)

**Base:** `ef41a83` (compiler code == ticket base `a9dd45b`). **Outcome: no
compiler change adopted.** The ticket's contract is satisfied by the
"written falsification per hypothesis" branch: H1 is falsified as the dominant
fix (measured ~6% ceiling), H2 depends on H1 (not tested), H3 (inlining) is the
only parity lever but is scoped as a large feature that collides with the I2
observation contract. All gates are at baseline (verified this session).

This note is the integration record. Detailed analyses:
- `notes/p2f-quantification.md` — work item 1 (corrected decomposition).
- `notes/p2f-h1-param-typing.md` — H1 verdict + design/soundness.
- `notes/p2f-h3-inlining.md` — H3 scoping (the primary deliverable).

## 1. The finding in one paragraph

The s_call family differs only in the argument type to
`helper(v)=v*1.0000001`, so `s_call − s_callint` isolates the float-arg param
penalty directly: **~183/iter, ~6% of the 3123.7/iter call overhead**. The
other **~94% (~2940/iter) is the call boundary + frame publish, paid even with
int args**. The ticket's "callee param boxing — DOMINANT" premise is
contradicted (slot_take, its main evidence, is seed overhead paid by every
call — higher in s_callint than s_call). Param typing (H1) is bounded at ~6%;
a sound implementation (dual representation) satisfies the fail-closed control
but cannot reach parity or unlock nqueens and risks the slot state machine
(I1), so it is not adopted. The real target is the call boundary, which is
mostly support.cpp/frame.cpp (outside this ticket) — see the H3 scoping.

## 2. Canary table (this base; `--no-engage`, 1 warmup + 7 runs, median,
##    ratio = oracle/pyc, scrubbed env, oracle = sysroot 3.14.7)

**No compiler change is adopted, so "after" == "before".** This is the
baseline; the coordinator's independent re-measure should reproduce it within
run-variance. All 10 probes correct vs oracle (exit + stdout identical).

| probe | ratio | role | note |
|---|---|---|---|
| s_float     | 1.613× | **BAR** | ≥ 1.0× holds |
| s_int       | 2.301× | | |
| s_unused    | 2.199× | | |
| s_obj       | 0.767× | | |
| s_unpack    | 1.590× | P2e win | |
| **s_call**  | **0.512×** | **target** | falsification, not a fix |
| **s_callint** | **0.550×** | **fail-closed control** | unchanged |
| **s_callmix** | **0.440×** | **I1 hard-case control** | unchanged |
| s_i64       | 4.949× | fused control | |
| i64_module  | 6.380× | fused control | |

Batch-to-batch spread is real (coordinator's `--no-engage` reference: s_call
0.450×, s_float 1.652×, s_i64 6.514× at load ~5). Compare like-for-like,
same-session.

## 3. Gates status (each DONE WHEN item)

| # | item | status | evidence |
|---|---|---|---|
| 1 | re-quantification table exists | **DONE** | `notes/p2f-quantification.md` §1–§4 (instr/iter shares + differential + profile) |
| 2 | s_call improves OR written falsification per hypothesis | **DONE (falsification)** | H1 falsified (`p2f-h1-param-typing.md`, ~6% ceiling measured); H2 not tested (depends on H1); H3 scoped (`p2f-h3-inlining.md`) |
| 3 | BAR holds (s_float ≥ 1.0×), no canary regresses | **DONE** | s_float 1.613×; no change shipped, no canary moves |
| 4 | obs_* suite byte-identical | **DONE** | obs_getframe/locals/traceback/tracer/unbound + mon_line IDENTICAL; mon_events = known pre-existing 2-event C_RETURN delta (40 vs 38), NOT added to |
| 5 | TRACING probes pass | **DONE** | mon_line identical; mon_events known delta only |
| 6 | `make -C verify fast` passes, no new failures | **DONE** | 917/917 (100.00%), 915 byte-identical (`/tmp/opencode/p2f/verify_fast.log`) |
| 7 | nbody does not regress | **DONE** | 1.304s median (base record 1.33s), output identical, ratio 1.353× |
| 8 | int-arg caller control does not regress (fail-closed preserved or change rejected) | **DONE** | no change shipped; the change that WOULD regress it (naive H1) is rejected by the control; s_callint 0.550× baseline |

## 4. Param-typing soundness probes (ticket work item 2)

Built `/tmp/opencode/p2f/variants/p2f_sound.py` (h2_sound pattern): a
float-returning function called with int/float/mixed args at every position,
deopt in BOTH directions, observation points (`locals()`, `sys._getframe()`) on
the callee, multi-param positions, exception-in-callee traceback, and the
alternating-arg loop (s_callmix shape). **Byte-identical to the oracle (212 B)
at this base.** This is a ready regression tool for any future param-typing
change. It lives in /tmp (verify/** is not editable here) — coordination need
below to promote it if wanted.

## 5. Coordination needs (reports, not edits)

1. **support.cpp / frame.cpp (runtime, NOT editable here):** the call-boundary
   cost (2940/iter, ~94% of s_call overhead) lives here — trampoline dispatch,
   frame enter/leave, `fire_monitor`, frame setup. Any real s_call/nqueens win
   runs through this layer. This is the H3 option (c) "cut call-boundary cost"
   and the frame-reconstruction half of H3 option (b).
2. **verify/** (P3 owns):** promote `p2f_sound.py` (param-typing soundness
   probe) into the corpus/perf set if a param-typing change is ever revisited.
3. **nqueens decision (coordinator/Architect):** the parked 12.7× is gated on
   native call-heavy shapes WINNING. Measured: H1 (6%) does not get them there;
   only inlining (lazy-frame reconstruction) or a substantially cheaper call
   boundary does. Do not flip dispatch on an H1-sized gain.
4. **mon_events 2-event C_RETURN delta:** pre-existing, report-only (per
   ticket); unchanged by this ticket.

## 6. Contradictions of the ticket's premises (recorded per work item 4)

- **"callee param boxing — DOMINANT" is contradicted.** Measured float-arg
  param penalty ~183/iter (~6%); ~94% is the call boundary, paid with int args
  too. Evidence: `s_call − s_callint` differential + profile (PyNumber_Multiply
  1.02%, absent in s_callint; slot_take higher in s_callint). This is the third
  correction to the premise chain (P1 twice, P2e twice more).
- **"This affects EVERY float-returning function" is true but does not imply a
  win.** The mechanism is broad, but the measured benefit on the target shape
  (s_call) is bounded at ~6%, and the broad application multiplies the
  slot-machinery risk, not the payoff.
- **The fail-closed concern is confirmed, not speculative.** The naive H1
  (drop-from-int-candidacy / FloatUnbox-in-.f64) is a straight swap that
  regresses s_callint by ~183/iter (~5%, >> 1% variance). The control earns its
  place.