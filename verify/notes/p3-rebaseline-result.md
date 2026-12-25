# P3 re-baseline result — full workload re-measure (deliverable 3)

**Status: FINAL.** Batches A (perf_run smoke), B (three-way), C (nbody
discriminate), shadow-probe, D (canary suite), E (i64 per-run) done.
Anomalies: §8.1 RECONCILED (§2), §5 UNKNOWN per protocol (§3), §6
measured / attribution UNKNOWN (§4). Publication decision: §6/§7.
**Base:** `67d0a76` on `p3-measure` (devel + P1 conclusion: policy NOT
flipped, default-off kept — this is the state to re-baseline). Compiler
driver unchanged since 2026-12-24 build (`make -C compiler` reports up to
date; `src/rt/support.cpp` is compiled into USER binaries at pyc-invocation
time — driver.cpp:726 — so fresh workload compiles pick it up; all workload
binaries here were compiled fresh at this base with `-O2`).
**Host:** hal9k (AMD Ryzen AI MAX+ 395), shared; load 4.6–5.5 (1/5/15 min)
throughout every batch below, recorded per batch in the raw JSONs.
**Oracle:** `$PYC_SYSROOT/bin/python3` = CPython 3.14.7 tier-1 sysroot
(binaries unchanged since 2026-10-28; configure args show no PGO).
**Protocol:** `verify/notes/p3-rebaseline-protocol.md` in full. Every manual
invocation under `env -u LD_LIBRARY_PATH -u PYTHONPATH`; harness runs use
`verify/measure.py:child_env`. `kernel.perf_event_paranoid` = 1 (left as-is).
**Artefacts:** `/tmp/opencode/p3/rebaseline/{bin,raw,logs}/` (ephemeral;
this note carries the numbers).

## 1. Headline re-baseline table

Three-way protocol (1 warmup + 7 runs/side, alternated, median; wall =
perf_counter around the process; GNU = `/usr/bin/time` %e; task = %U+%S).
Batch B, `raw/threeway.json`, load 4.8–5.5. Ratio = oracle/pyc (>1 pyc
faster). stdout parity pyc==oracle on all six sides (deterministic programs).

| workload | pyc wall | pyc task | oracle wall | oracle task | ratio wall | ratio task |
|---|---|---|---|---|---|---|
| nbody (500000) | 1.360 | 1.350 | 1.807 | 1.800 | 1.328x | 1.333x |
| spectralnorm (N=500) | 1.150 | 1.140 | 1.529 | 1.520 | 1.330x | 1.333x |
| nqueens (N=13) | 0.720 | 0.710 | 0.843 | 0.830 | 1.171x | 1.169x |

GNU-wall medians agree with wall to <=0.01 s on every side (batch B; see
§2 for the per-run data). The published stale bands' ratios (1.33x /
1.35x / 1.17x) survive the re-measure: nbody 1.33x, spectralnorm 1.33x
(vs 1.35x), nqueens 1.17x. **Levels shifted, ratios did not** — see §2:
the oracle nbody level moved because the recorded "fast" oracle numbers
were a different CPython (3.14.5), not because this base changed.

Canonical harness record — `verify/perf_run.py --set smoke` (batch A,
`raw/perfrun_smoke.json`, generated 2026-12-25T18:07Z; perf_run does not
record loadavg itself — adjacent batches B/C carry 4.9–5.5):

| workload | oracle wall | pyc wall | speedup | pyc per-run wall (min–max) |
|---|---|---|---|---|
| nbody | 1.834 | 1.386 | 1.32x | 1.355–1.421 |
| spectralnorm | 1.550 | 1.163 | 1.33x | 1.153–1.189 |
| ast_parse | 1.163 | 1.049 | 1.11x | — |
| xml_build | 0.402 | 0.364 | 1.10x | — |
| decimal_pi | 0.328 | 0.328 | 1.00x | — |
| nqueens | 0.870 | 0.754 | 1.15x | 0.742–0.769 |

No MISMATCH on any workload (stdout/exit cross-checked pyc vs oracle).
Batch A agrees with batch B within 0.03–0.04 s on every side; the
wrapper-free harness wall is the same measurement as batch B's
`wall_a` (which includes ~5–8 ms of /usr/bin/time overhead).

Note on the stale published bands: `verify/perf/baseline.json`
(2026-11-28) was recorded on host **marvin** (64 cpus; nbody oracle
6.11 s vs 1.83 s here) — a different machine. Its ratios (nbody 1.26x,
spectralnorm 1.31x, nqueens 1.21x) are not directly comparable to this
hal9k re-measure; publication should re-record on the host it names.

## 2. Anomaly 1 — wall-vs-task-clock (NATIVE_PATH_FINDING §8.1): RECONCILED

**Verdict: the recorded split was a version mismatch, not harness
overhead. The recorded manual oracle measurements (GNU 1.50–1.57 s,
task 1.52–1.56 s, cycles 7.30–7.45 G, instrs 33.5 G) were taken under
the §7 `LD_LIBRARY_PATH` shadow: they measured CPython 3.14.5 from
`/home/joe/local`, while the harness runs (child_env strips the shadow)
measured the real 3.14.7.**

Per-run data (nbody, this base):

| measurement | wall | task | cycles | instrs |
|---|---|---|---|---|
| clean 3.14.7, harness wall (batch B, 7 runs) | 1.807 | 1.800 | — | — |
| clean 3.14.7, /usr/bin/time (batch B) | 1.800 | 1.800 | — | — |
| clean 3.14.7, perf stat (batch C, 6 runs) | 1.820 | 1.798 (1.756–1.843) | 8.79 G | 35.68 G |
| **shadow 3.14.5, /usr/bin/time (3 runs)** | **1.480 (1.46–1.51)** | **1.480** | — | — |
| **shadow 3.14.5, perf stat (3 runs)** | — | **1.491 (1.480–1.513)** | **7.20 G (7.15–7.28)** | **33.486 G** |
| recorded §8.1 (2026-12-23) | harness 1.750; GNU 1.50–1.57 | 1.52–1.56 | 7.30–7.45 G | 33.5 G |

The shadow probe (`raw/shadow_probe.json`) is the discriminating
experiment: hypotheses were (H-harness) the harness adds ~0.2 s of
non-CPU wall to the oracle, vs (H-shadow) the manual runs measured
3.14.5 via the shadow. H-shadow predicts the manual numbers reproduce
under the shadow; H-harness predicts they do not. Result: instructions
**33,486,194,636 vs the recorded "33.5 G" — 0.03% agreement**; cycles
7.15–7.28 G vs recorded 7.30–7.45 G (1–2% below the band, load
4.9–5.4 at measurement); task 1.46–1.51 vs recorded 1.52–1.56. All
three recorded oracle-side figures land in the shadow's range. The
pyc side needed no explanation: the tier-1 binary is statically linked
and cannot be shadowed, and its recorded instrs (30.3 G) match this
base's fresh measurement (30.33 G, batch C) exactly.

Corollaries: (1) the "~0.2 s of non-CPU wall the harness adds to the
oracle only" never existed — it was 3.14.7-vs-3.14.5 program cost;
(2) every measurement in §8.1's oracle column must be re-read as a
3.14.5 measurement; (3) §7's side note ("3.14.5 runs nbody ~12%
faster") is consistent: 1.48/1.80 = 0.82 here (this session's loads
differ from §7's); (4) the shell environment on this host still carries
`LD_LIBRARY_PATH=/home/joe/local/lib:...` by default — any future manual
oracle invocation must scrub it (the protocol already says so; this is
the measured cost of not doing it).

Batch C also settles the method question for the re-baseline: on this
base all three clocks agree per-run on both sides (perf-stat task runs
0.02–0.05 s above GNU task — perf's own measurement overhead; harness
wall within 0.01–0.07 s of GNU wall). Quote ratios with the method;
they are interchangeable here.

## 3. Anomaly 2 — i64-sum baseline delta (§5): re-measured; oracle-side delta stays UNKNOWN per protocol

Batch E (`raw/i64_runs.json`, load 4.9–5.2): both §5 shapes verbatim
(`s_i64` wrapped `f(20_000_000)`, `i64_module` module-level), 1 warmup +
7 runs/side alternated, stdout parity pyc==oracle on every run (both
print the oracle's value; nothing stored, I5).

| shape | side | wall min–max (med) | task min–max | ratio (wall) |
|---|---|---|---|---|
| s_i64 | pyc | 0.0572–0.0676 (0.0580) | 0.050–0.060 | 6.69x |
| s_i64 | oracle | 0.3742–0.5533 (0.3878) | 0.370–0.550 | |
| i64_module | pyc | 0.0570–0.0585 (0.0576) | 0.050–0.050 | 6.82x |
| i64_module | oracle | 0.3857–0.4026 (0.3927) | 0.380–0.390 | |

(one s_i64 oracle run hit 0.5533 s — a load outlier; the median is
robust to it and the other 6 runs are 0.374–0.403.)

Verdicts:

- **Oracle side: still disagrees with the recorded 1.19 s; recorded
  UNKNOWN per protocol.** Current oracle 0.374–0.403 s (median
  0.388–0.393) — consistent with the 2026-12-23 record (0.373–0.387,
  NATIVE_PATH_FINDING §5), inconsistent with the 2026-11-30 record
  (1.186–1.199 s, FUSION_RUNTIME_FINDING.md "i64 range sum"). The
  cause of the Nov-30 → Dec-23 oracle-side move is NOT established by
  the record: FUSION_RUNTIME_FINDING.md names no host and no sysroot
  build for the 1.19 s numbers. Two candidate explanations, both
  consistent with the data, neither verifiable from what is recorded:
  (i) host — baseline.json shows marvin ~3.4x slower than hal9k on
  nbody (6.11 s vs 1.83 s), and 1.19/0.38 = 3.1x; (ii) sysroot build —
  baseline.json's oracle banner (Sep 10 2026) differs from the current
  hal9k sysroot's (Oct 28 2026), so the Nov-30 "sysroot CPython" may
  have been a different build. Recorded as UNKNOWN in the published
  table, per protocol §Anomaly 2.
- **pyc side: consistent with the record's explained cause.** Current
  0.050–0.068 s vs the 2026-11-30 0.63–0.66 s; NATIVE_PATH_FINDING §5
  attributes the move to `28dc9d7` (i64 range sums on first call) +
  `297b10b` (fused body, no untraced set_lasti) — both predate this
  base. The Dec-23 record (0.071–0.074) is within this batch's
  per-run spread plus harness differences (batch D's canary harness
  gives the wrapper-free number for the like-for-like comparison).

## 4. Anomaly 3 — C14–C17 movements (§6): measured; attribution UNKNOWN

Per-run data at this base (batch B, 7 runs/side, GNU wall, min–max):

| workload | side | min | median | max | spread |
|---|---|---|---|---|---|
| nqueens | pyc | 0.710 | 0.710 | 0.730 | 0.020 |
| nqueens | oracle | 0.830 | 0.840 | 0.860 | 0.030 |
| spectralnorm | pyc | 1.140 | 1.140 | 1.150 | 0.010 |
| spectralnorm | oracle | 1.510 | 1.520 | 1.560 | 0.050 |

The recorded movements (C14–C16: nqueens pyc quartile ~0.02 s down;
C17: spectralnorm pyc quartile ~0.05 s up — PERF_HANDOFF.md's slice
table) are **at or below the run-to-run variance measured at this
base**: within this single session, batch A (perf_run) and batch B
(three_way) put nqueens pyc at 0.754 vs 0.720 — a 0.034 s between-batch
move on an unchanged base, larger than the recorded C14–C16 movement;
spectralnorm pyc moved 1.163 vs 1.150 (0.013 s) and its oracle spread
is 0.05 s per-run. Loads also differed between the historical sessions.
Verdict: the movements **cannot be distinguished from run-to-run /
between-batch variance at this base's resolution**; no claim about them
is supportable from this re-measure. Attribution of the historical
movements stays **UNKNOWN** (settling it would require rebuilding the
C13/C14/C16/C17 compiler slices and re-measuring under matched load —
a forensic task beyond this deliverable, and load-confounded even
then).

## 5. Canary suite (batch D) + i64 probes — 8/8 correct, 8/8 engaged

`verify/perf_canary.py` full suite at this base (`raw/canary_full.json`,
-O2, 1 warmup + 7 runs/side, median, ratio = oracle/pyc; load ~5 from
adjacent batches — perf_canary does not record loadavg itself). Correct
= exit+stdout vs the oracle at runtime (I5). Engaged = native samples in
`pyf*`/`__pyc_main` (perf record -F 3997, paranoid=1).

| probe | pyc | oracle | ratio | engaged (native/total) | C19 before | delta |
|---|---|---|---|---|---|---|
| s_float | 0.3073 | 0.4932 | 1.605x | 767/1233 | 1.590x | +1% |
| s_int | 0.1290 | 0.3104 | 2.405x | 157/458 | 2.359x | +2% |
| s_unused | 0.1355 | 0.2778 | 2.050x | 253/489 | 2.054x | ~0 |
| s_obj | 0.0936 | 0.0757 | 0.809x | 90/325 | 0.825x | -2% |
| s_unpack | 0.8090 | 0.4445 | 0.549x | 1157/3189 | 0.549x | 0 |
| s_call | 0.1436 | 0.0764 | 0.532x | 167/529 | 0.480x | +11% |
| s_i64 | 0.0622 | 0.3785 | 6.081x | 186/235 | 5.688x | +7% |
| i64_module | 0.0664 | 0.3905 | 5.877x | 184/219 | 6.172x | -5% |

All eight within run-variance of the C19 before-record (load ~4.7 then,
~5 now): largest moves s_call +11%, s_i64 +7%, i64_module -5%. **No
sign of a P1-seam effect on any native-path shape** — expected, the
seams are env-gated and default-off, and the policy was not flipped.
The canary suite is the standing evidence that this base's native path
is unchanged from C19 within variance.

Cross-checks: s_i64 oracle 0.3785 matches batch E (0.3878 wall med) and
the Dec-23 record (0.373-0.387); s_i64 pyc 0.0622 (wrapper-free, same
harness as the Dec-23 record's 0.071-0.074) is consistent within
variance for a 60 ms run. s_float 1.605x clears the P1 flip-gate bar
(>= 1.0x) on this base — recorded as a measurement, the gate's
decision was P1's and P1 concluded no policy passes.

## 6. Publication

Bands in `verify/perf/baseline.json` and the STATUS.md perf table are
NOT replaced by this note. Publication is the coordinator's call with
a measured reason in the commit (protocol §Publication). What this
note supports: the stale bands' ratios survive (nbody 1.33x,
spectralnorm 1.33x, nqueens 1.17x at this base, load 4.8–5.5), and the
§8.1 anomaly is closed as a measurement-environment defect (3.14.5
shadow), not a compiler or harness property. Two publication caveats
measured here: (1) baseline.json was recorded on host **marvin** — a
re-record should name its host and this note's hal9k numbers should not
be compared to marvin's levels; (2) the §8.1 resolution means
NATIVE_PATH_FINDING §8 item 1 should be closed as a measurement defect
(that doc is outside this agent's file boundary — coordinator/Architect
edit).

## 7. Coordination needs (reported, not implemented)

- **Publication decision** (coordinator): whether to re-record
  `verify/perf/baseline.json` bands from this hal9k re-measure. This
  note is the table; `make -C verify accept` was NOT run; bands and
  STATUS table untouched.
- **NATIVE_PATH_FINDING §8 item 1** can be closed: the wall-vs-task
  split was the §7 LD_LIBRARY_PATH shadow (3.14.5) on the manual oracle
  runs — evidence in §2. Doc edit is outside verify/** (not mine).
- **The shadow is still live in the default shell environment**
  (`LD_LIBRARY_PATH=/home/joe/local/lib:...` on this host). Every
  protocol-compliant run scrubs it; any future manual oracle run that
  forgets will silently measure 3.14.5 again. Worth a shell-profile fix
  or a wrapper — user/coordinator decision, not a compiler change.
- **`kernel.perf_event_paranoid` = 1** left as-is per protocol
  (coordinator restores at integration).
- **No compiler-side change is needed or implied by this measurement
  pass.** The P1 I1 frame-liveness bug and the nqueens 12.7x
  opportunity were escalated by P1 to the Architect; this re-baseline
  neither confirms nor denies them (the workloads run as ceval here).
- test_runpy.log: untouched (no harness/corpus runs in this session
  beyond the measurement batches above).