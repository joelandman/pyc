# P3 re-baseline result — full workload re-measure (deliverable 3)

**Status: IN PROGRESS** (batches B, C, shadow-probe done; perf_run smoke,
canary suite, i64 per-run pending).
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

Pending: perf_run smoke canonical record (batch A), canary suite (D),
i64 probes (E).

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
(b) every measurement in §8.1's oracle column must be re-read as a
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

## 3. Anomaly 2 — i64-sum baseline delta (§5): PENDING (batch E)

Per-run oracle-side re-measure of the §5 shapes (`s_i64` wrapped,
`i64_module` module-level, both `sum(i for i in range(20_000_000))`,
canary sources verbatim) is queued. Recorded: pyc 0.63–0.66 s vs CPython
1.19 s (2026-11-30); current HEAD measured 0.071–0.074 vs 0.373–0.387
(2026-12-23). Verdict to be filled from per-run data.

## 4. Anomaly 3 — C14–C17 movements (§6): measured; attribution UNKNOWN

Per-run data at this base (batch B, 7 runs/side, GNU wall, min–max):

| workload | side | min | median | max | spread |
|---|---|---|---|---|---|
| nqueens | pyc | 0.710 | 0.710 | 0.730 | 0.020 |
| nqueens | oracle | 0.830 | 0.840 | 0.860 | 0.030 |
| spectralnorm | pyc | 1.140 | 1.140 | 1.150 | 0.010 |
| spectralnorm | oracle | 1.510 | 1.520 | 1.560 | 0.050 |

The recorded movements (C14–C16: nqueens ~0.02 s; C17: spectralnorm
~0.05 s) are **at or below the per-run spread of a single batch at this
base** (nqueens 0.02–0.03 s, spectralnorm oracle 0.05 s), measured at
loads that differed between the historical sessions. Verdict: the
movements **cannot be distinguished from run-to-run variance at this
base's resolution**; no claim about them is supportable from this
re-measure. Attribution of the historical movements stays **UNKNOWN**
(settling it would require rebuilding the C13/C14/C16/C17 compiler
slices and re-measuring under matched load — a forensic task beyond
this deliverable, and load-confounded even then).

## 5. Canary suite + i64 probes: PENDING (batches D, E)

## 6. Publication

Bands in `verify/perf/baseline.json` and the STATUS.md perf table are
NOT replaced by this note. Publication is the coordinator's call with
a measured reason in the commit (protocol §Publication). What this
note supports: the stale bands' ratios survive (nbody 1.33x,
spectralnorm 1.33x, nqueens 1.17x at this base, load 4.8–5.5), and the
§8.1 anomaly is closed as a measurement-environment defect (3.14.5
shadow), not a compiler or harness property.