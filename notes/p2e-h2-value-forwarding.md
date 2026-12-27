# P2e H2 — value forwarding for fixed-shape tuple unpacks (work items 2–3)

**Change:** `compiler/src/scope.cpp` (IntCandidates), `compiler/src/lower.cpp`
(lower_assign). One work item, one commit.

## What changed

1. **scope.cpp — `IntCandidates::bind`, Tuple arm.** A tuple-literal RHS of
   matching arity, bare-name targets, and no stars now types each element
   target from its counterpart element: `a, b = i, i + 1` binds `a` from
   `i`, `b` from `i + 1` (each kept only while `is_int` of its element).
   Stars, nested targets, non-Tuple values, and arity mismatch keep the
   old reject-outright behavior. The prediction is guarded at runtime by
   the i64 slot state bytes (IntStore/IntLoad deopt edges), so a wrong
   prediction costs speed, never correctness (I1).

2. **lower.cpp — `lower_assign`, value forwarding.** `a, b = e1, e2` with
   all-bare-name targets that are int locals, all elements `is_int_expr`
   (pure: int consts, int locals, `+ − *`, unary `+ −`), no star, and
   **no element reading a target name**, now lowers to the same IR as
   `a = e1; b = e2` (per-element `try_store_int`) — no tuple built, no
   `Op::Unpack`, no boxed round-trip. Every precheck runs before any
   emission; a precheck failure falls through to the untouched
   build+unpack path.

The aliasing check is load-bearing: `a, b = b, a` (swap) must keep tuple
simultaneity — sequential stores would compute `a=old_b, b=old_b`. With
the check, the swap keeps the tuple path (measured: `(2, 1)` ✓).

## Soundness note — frame-observation paths (P2 work-item-2 pattern)

- **Slot stores:** per-element `try_store_int` — the exact machinery a
  plain `a = e` assignment uses (typed i64 slot + state byte, `IntStore`,
  deopt edge to `redo_store_boxed` + `deopt_to_boxed_loop`). No new store
  path.
- **Frame mirror / `locals()`:** int locals publish boxed on observation
  points via the existing IntLoadBoxed path; forwarding does not touch
  publish. Functions reading `locals/vars/eval/exec/dir` get an empty
  int-candidate set upstream, so forwarding never applies there (CHARTER
  I1 guard intact).
- **Cells / freevars / comprehension targets:** excluded from
  `int_locals_` upstream; the forwarding precheck requires `int_locals_`,
  so cell targets, closure cells, and comp targets are never forwarded.
- **Observation points (TRACING.md):** the statement stays one statement
  — no new or removed line/monitor events. `obs_*` suite 5/5
  byte-identical; `mon_line` byte-identical; `mon_events` byte-identical
  to the BASE compiler (its 2-event C_RETURN diff vs the oracle is
  pre-existing at `40ca852` and unchanged by this work — reported).
- **Exception edges:** the fast path allocates no objects (IntLoad/
  IntAddOvf on i64s); the deopt path re-lowers pure expressions only
  (`redo_store_boxed`), so no double side effect and no owned value is
  held across the store sequence. Error behavior is the plain-assignment
  behavior.
- **`del` / `global` / `nonlocal`:** drop the name from int candidacy
  upstream → forwarding inapplicable.
- **Evaluation order:** CPython evaluates every RHS element before the
  first store. Forwarding stores sequentially, which is observationally
  identical because (a) int expressions are pure and (b) no element reads
  a target (aliasing check), so no store can feed a later element.

## Measurements (protocol: scrubbed env, -O2, oracle sysroot 3.14.7)

- **s_unpack native loop:** 4724.5 → **1451.2** instr/iter (call-count
  scaling, mean of four increments, spread 0.02%). Oracle 1585.2 →
  instruction ratio **1.09×** (pyc now wins). The residual 158/iter over
  the s_inl probe (1293.3) is the a/b slot round-trip (2 IntStore +
  2 IntLoad + publish checks) — inherent to the named targets.
- **Canary wall (1 warmup + 7 runs, median, ratio = oracle/pyc):**
  s_unpack **0.532× → 1.640×** (pyc 0.2639 s, oracle 0.4329 s),
  engaged 626/1064 native samples, stdout identical to oracle.
- **h2_sound probe** (`/tmp/opencode/p2e/variants/h2_sound.py`): 10/10
  byte-identical vs oracle — swap, star, nested target, float-value
  deopt (`(13.0, 3, 4)`), call-value elements, mixed rebind, for-target
  unpack, duplicate target, three-way, float arithmetic after unpack.
- **I6:** `make -C verify fast` 916/916, 100.00% pass rate, no new
  failures.
- **nbody 500k:** 1.30 s median-of-8 vs 1.32 s base — no regression
  (the P1 H2 4.0× regression was the `direct_native` policy, untouched;
  nbody's unpacks are for-targets, outside the forwarding shape).
- **Codegen isolation:** s_call n6 and s_i64 instruction counts are
  identical to base within run noise (3588.49M vs 3588.37M; 1818.651M
  vs 1818.648M) — the change touches only tuple-literal unpack assigns.

## Canary batch note

Post-H2 canary batch (8 probes): s_float 1.671× (BAR holds), s_int
2.31×, s_unused 2.243×, s_obj 0.772×, s_unpack 1.640×, s_call 0.517×,
s_i64 4.707×, i64_module 5.513×. s_i64's 6.088→4.707 wall move is
measurement noise (identical instruction count; the probe runs in 0.076 s
and the batch followed an nbody run on a loaded host); s_call likewise
(codegen identical). P3's record of +11% batch-to-batch canary movement
covers this. A quiet-host re-run is recorded in the final table.