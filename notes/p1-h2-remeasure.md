# P1/H2 re-measure at HEAD — forced-native engagement (2026-12-30)

**Question.** P1's H2 policy (`PYC_P1_FORCE_DIRECT=1`: arm the native
trampoline at creation for EVERY pyc function, not just the
direct_native shape) failed its I1 gate in the P1 era (913/914, silent
wrong answer in `except_exc_collect.py`) and lost on nbody (0.58×).
Both stated blockers have since been fixed at HEAD:

- C20 frame-liveness (fixed 2026-12-26) — the `except_exc_collect` class.
- P2e value-forwarding — the nbody/s_unpack cause (s_unpack 0.53× →
  1.69×, `notes/p2e-canary-final.md`).

Does the policy now pass the gates, and what does it buy?

**Base:** `9012d1a` (devel), host hal9k, 2026-12-30. Oracle
`$PYC_SYSROOT/bin/python3` (3.14.7), env scrubbed via `child_env()`.
Seam: `compiler/src/rt/support.cpp` `p1_force_direct()` — in-tree,
env-gated, default off. `perf_event_paranoid` lowered to 1 for the
instructions-primary battery (restored to 4 after).

## 1. Correctness gates under `PYC_P1_FORCE_DIRECT=1`

| gate | result |
|---|---|
| `make -C verify fast` | **919/919 (100%)**, 916 byte-identical; 3 non-impactful STDERR_DIFFERS: case_208/209 (known volatile) + **float_pow.py — new under H2, decoded (below)** |
| `make -C verify verify` | **941/941 (100%)**; vs committed baseline: "OK — compared, nothing regressed" |
| P1-era I1 cases | `except_exc_collect.py` **passes**; both weakref liveness probes (`weakref_float_exit`, `weakref_frame_exit`) **pass** |
| canary suite | **10/10 correct** (exit 0, stdout identical) under BOTH policies; all engaged under both |

The C20 net holds: the I1 silent-wrong-answer that killed P1's H2 does
not reproduce at HEAD under the same policy.

### float_pow.py stderr divergence — decoded

The committed baseline records `float_pow.py` `flags: []` (clean); under
H2 it STDERR_DIFFERS (non-impactful per the gate). Manual reproduction
(one binary, two runtimes — `p1_force_direct()` is a runtime getenv):

- exit 1 and stdout byte-identical on all three sides (oracle, pyc
  default, pyc H2). The case deliberately raises `ZeroDivisionError:
  zero to a negative power` at line 83, inside `loop()`.
- pyc default stderr == oracle stderr, exactly.
- pyc H2 stderr differs on ONE line: the traceback operand-span for
  `s = (s * x) ** -1.5`. Oracle (CPython 3.14) renders the fine-grained
  error location (`~~~~~~~^^~~~~~`); pyc H2 renders the legacy bare
  `^`. The module-level frame (line 92) renders `~~~^^` correctly even
  under H2.

Reading: under the default policy `loop()` runs in ceval (never armed),
so CPython's own 3.14 traceback machinery formats the frame. Under H2
`loop()` is armed at creation and runs native, and **pyc's native
traceback printer does not implement CPython 3.14's fine-grained error
locations** — it emits the pre-3.14 caret style for native frames.
stderr-only and diagnostic-only (stdout/exit/exception type/message
identical), which is why the gate classes it non-impactful. It is a
real observable difference of the policy, though: any future corpus
case asserting traceback TEXT for a natively-executed frame would
diverge under H2. Candidate work item for the native traceback printer
(tracking 3.14 error locations), not an H2 blocker.

## 2. Canary A/B (default policy vs H2; -O2, 1 warmup + 7 runs median)

ratio = oracle/pyc (>1 ⇒ pyc faster). Instructions are the
layout-invariant primary metric; `perf_event_paranoid=1`.

| canary | default | H2 | Δ ratio | default instr | H2 instr | Δ instr |
|---|---|---|---|---|---|---|
| **s_int** | 2.347× | **4.395×** | **+87%** | 3.70 G | 2.26 G | **−39%** |
| **s_unused** | 2.281× | **3.186×** | **+40%** | 3.67 G | 3.25 G | −11% |
| s_unpack | 1.602× | 1.800× | +12% | 8.42 G | 8.76 G | +4% |
| s_float (BAR) | 1.584× | 1.739× | +10% | 9.21 G | 9.80 G | +6% |
| s_i64 (control) | 6.839× | 6.580× | −4% | 1.82 G | 1.82 G | −0% |
| i64_module (control) | 6.509× | 6.646× | +2% | 1.82 G | 1.82 G | +0% |
| s_obj | 0.850× | 0.699× | −18% | 2.30 G | 2.85 G | +24% |
| s_call | 0.627× | 0.480× | −23% | 3.08 G | 4.01 G | +30% |
| s_callint | 0.470× | 0.351× | −25% | 3.58 G | 4.72 G | +32% |
| s_callmix | 0.480× | 0.361× | −25% | 3.75 G | 4.87 G | +30% |

**Engagement breakdown** (perf samples; `engage` field of the canary
records):

| canary | default native/total | default ceval | H2 native/total | H2 ceval |
|---|---|---|---|---|
| s_float | 771/1232 | 184 | 1151/1188 | 1 |
| s_int | 160/481 | 66 | 229/271 | 3 |
| s_unused | 215/473 | 89 | 343/385 | 1 |
| s_obj | 109/346 | 24 | 172/451 | 3 |
| s_unpack | 647/1087 | 164 | 996/1036 | 3 |
| s_call | 109/455 | 40 | 158/562 | 0 |
| s_callint | 147/603 | 30 | 245/873 | 1 |
| s_callmix | 209/687 | 44 | 312/933 | 5 |
| s_i64 | 185/225 | 2 | 184/220 | 1 |
| i64_module | 231/272 | 1 | 189/225 | 1 |

H2 drives ceval samples to ~0 everywhere (the policy does what it
says); the default policy leaves 24–184 ceval samples per probe —
the functions called from ceval that never arm. The ratio movement
correlates with shape, not with engagement: H2 wins where the native
body beats ceval on that shape (s_int, s_unused, s_float, s_unpack)
and loses where the trampoline + generic-caller overhead exceeds the
saving (s_call family, s_obj) — the latter are call-dense shapes
whose every call pays the non-standard-vectorcall tax.

**Reading.**

- H2 is a large win on the int-accumulator shape (s_int +87%, and the
  instruction count confirms it: −39%) and a modest win on s_unused,
  s_unpack, s_float. The BAR (s_float ≥ 1.0×) holds and widens.
- H2 is a measured loss on the nested-call shapes (s_call/s_callint/
  s_callmix, −23…−25%, +30% instructions) and s_obj (−18%). This is
  the seam's documented cost, now re-measured at HEAD: the trampoline
  is `func_vectorcall` (non-standard), so `PyFunction_SetVectorcall`
  clears the function version, callers' CALL opcodes stay generic
  (SPEC_FAIL_CALL_VECTORCALL), and the code object never runs through
  ceval — its adaptive state stays at compile time — plus per-call
  trampoline overhead on every call.
- Controls (s_i64, i64_module) flat: already engaged under default.
- Everything correct, everything engaged, under both policies.

So the policy is no longer an I1 question — it is a **shape-conditional
question**: force-direct wins big on accumulator/i64 shapes and loses
on call-dense object shapes. A blanket policy ships the loss; the
P1-era open question (which shapes to arm, and when) is now a
performance question with measured endpoints at HEAD.

## 3. perf_table −O2 under H2 (all six workloads)

### First attempt (contaminated — kept for the record)

`--artifacts-dir` run, 2026-12-30 15:16–16:08. Results:

| workload | cpython | pyc | ratio | mismatch |
|---|---|---|---|---|
| pidigits | 41.95 s | 31.74 s | 1.32× | none |
| matmul | 45.83 s | 64.16 s | 0.71× | none |
| spectralnorm | 40.62 s | 101.15 s | 0.40× | none |
| nqueens / ast_parse / decimal_pi | — | — | DID_NOT_COMPILE | — |

Two problems, one correctness signal:

- **Correctness signal (valid):** all three workloads that ran have
  `mismatch: false` — pyc stdout byte-identical to the oracle under H2.
- **Contamination:** the per-workload `--trace` artifacts are enormous
  on these workloads (pidigits trace 26 GB, spectralnorm 23 GB, matmul
  0.5 GB) and `/tmp` is a 62 GB **tmpfs** — the traces consumed RAM
  (machine hit 709 MiB free / 46 GiB shared tmpfs) and the disk quota
  killed the last three compiles (`Disk quota exceeded` on
  `/tmp/pyc-driver.*/entry.o`). matmul and spectralnorm were timed
  while 26 GB of tmpfs trace was resident; their pyc sides are 1.6–2.5×
  slower than yesterday's −O2 cells while their oracle sides match
  yesterday (the sides alternate, so a system-wide stall would move
  both) — which is consistent with either a real H2 regression on these
  shapes or residual pressure effects. Not resolvable from this record;
  cleaned (49 GB removed), re-measured without artifacts below.
- pidigits 1.32× matches yesterday's −O2 cell exactly, and pidigits was
  timed before its own trace existed — the one cell from this attempt
  that is probably clean.

Traces kept: `/tmp/opencode/perf-h2-art/matmul/` (0.5 GB ndjson).
The 26/23 GB traces were deleted (tmpfs RAM); artifacted perf runs on
the full table are not viable on this host without a non-tmpfs
artifacts dir.

### Clean re-measure (2026-12-30, `--no-artifacts`, default control + H2)

Same-day default-policy control first (host-drift check), then H2.
Identical protocol (1 warmup + 7 timed, alternated, median). Oracle
side matches yesterday within noise on every workload; control matches
yesterday's published −O2 cells within ±0.03 everywhere — the host is
clean and yesterday's record reproduces. Records (gitignored, as with
the published run): `verify/perf-table-ctrl-default-O2.json`,
`verify/perf-table-h2-O2.json`; canaries:
`verify/perf-table-canary-{default,h2}.json`.

| workload | control (today) | **H2 (today)** | yesterday −O2 | H2 pyc median | verdict |
|---|---|---|---|---|---|
| pidigits | 1.30× | 1.26× | 1.32× | 32.20 s | small loss |
| matmul | 1.11× | **0.69×** | 1.14× | 64.19 s | **−38% vs control** |
| spectralnorm | 1.38× | **0.42×** | 1.36× | 97.15 s | **−70% vs control** |
| nqueens | 1.15× | **0.32×** | 1.18× | 89.36 s | **−72% vs control** |
| ast_parse | 1.09× | 1.07× | 1.12× | 41.62 s | flat (C-bound) |
| decimal_pi | 1.00× | 1.00× | 1.00× | 42.39 s | floor (C-bound) |

All six: `mismatch: false`, status OK — stdout byte-identical to the
oracle under H2. The first attempt's odd cells (matmul 0.71×,
spectralnorm 0.40×) **reproduce on the clean host** (0.69×, 0.42×):
they were a real policy effect, not tmpfs pressure. The clean re-run
still mattered: it produced the nqueens/ast_parse/decimal_pi cells the
first attempt never reached, and it bounds host drift.

**Verdict: blanket force-direct is a large net loss on the published
table.** Three workloads regress 38–72%, none gains. The canary suite
predicted the direction (call-dense shapes lose: s_call family −23…−25%,
s_obj −18%) but not the magnitude — at workload scale the loss is far
worse than the canaries suggest. The shape-conditional reading stands:
H2 wins on accumulator shapes (s_int +87%, s_unused +40%, s_float +10%,
s_unpack +12%) and loses badly on call-dense/recursive shapes. But none
of the six published workloads is an accumulator shape, so even a
shape-conditional policy would not move the published table.

Mechanistic reading (interpretation, anchored to the seam's documented
cost): under H2 the code object never runs through ceval, so its
adaptive state stays at compile time, and every call pays the
non-standard-vectorcall trampoline. For accumulator shapes the native
body wins even unspecialized; for call-dense recursive shapes,
ceval's adaptive specialization (which H2 forfeits) beats
trampoline-native by a wide margin. nqueens' recursive `solve`/`rec`
and spectralnorm's 12.5 M `mat` calls are exactly that class.

**Open follow-up (falsified expectation).** The P1-era record measured
this same seam at nqueens **12.7× vs current / 15.0× vs oracle** and
spectralnorm 1.43× (pre-P2e/P2g/P2h-ii base). At HEAD the seam measures
0.32× / 0.42×. The s_float canary payoff reproduces exactly across the
eras (1.74× then, 1.739× now), so the seam still works — the
call-dense-workload payoff inverted somewhere in the P1-base→HEAD
window (candidates: P2e value-forwarding, P2g cuts, P2h frameless
bodies, C18 ident cache, C19 builtins, C20 frame-liveness overhead on
native frames). A bisect over that window would answer it; until then,
the P1-era nqueens-headroom hope is **not** evidence for this seam at
HEAD.

  *(Resolved 2026-12-30, later same day: the bisect found a single
  flip — P2g's `pyc_warmup_dispatch` skip, `477fc70`; root cause and
  revert in `notes/p2g-warmup-skip-rootcause.md`. The spectralnorm
  cell was the same bug and is repaired post-revert — §7 postscript
  update; §6.)*

### Artifacts (final state)

`/nfs/pyc-perf-art-20261230/{default,h2}/` (disk-backed; the tmpfs
run that contaminated §3's first attempt is gone except the matmul
trace). Complete: **pidigits** (26.9 GB trace ×2), **ast_parse**
(0.39 GB ×2), **decimal_pi** (0.4 MB ×2) traces, and all 12
flamegraphs. Missing: **matmul/spectralnorm/nqueens raw traces, both
policies** — under the shipped policy their traced runs record the hot
loop per step (10⁹-scale genexpr events for matmul) and do not finish
inside the 300 s workload timeout (35–75 GB partials, deleted). The
flamegraphs for those three are complete and valid (40 s sampling
windows).

**Anomaly — the fused path did not reproduce (open follow-up).** The
first attempt's H2 matmul trace (`h2/matmul-trace-complete-attempt1.ndjson`,
531 MB) is a complete 66.6 s run of the FUSED `<sumcomp>` path:
2,000,002 sumcomp events (= 1 M fused drains × B/E, exactly the cell
count), 2 M C:float (build), zero genexpr events. Six later traced
runs of the md5-identical binary (`56d5ccea…`, four independent
compiles incl. both harness flag orders hash the same) ran UNFUSED:
per-step `<genexpr>` events, 35–75 GB in 300 s, never completing —
under both policies, and under `PYTHONHASHSEED=0` (ruled out: rc=124,
36 GB, genexpr events). The attempt-1 matmul flamegraph is also
degenerate (19 ms window, 2 samples, "all: 0 samples") where the
artifact-pass flamegraphs sampled full windows. Untested residual
differences: cwd, exact `child_env` extras, trace destination fs.
Either runtime fusion is not reproducible across identical binaries
(an I9-relevant finding) or the discriminator is one of the residual
factors. The attempt-1 trace is the only record of the fused matmul
path and is preserved. `default/matmul.flame.svg` (genexpr frames,
2655 samples) is the shipped-policy attribution: the hot loop runs
unfused.

**Resolved (2026-12-30) — the anomaly was a policy-env bug, not
nondeterminism.** The six "unfused H2" runs were never H2:
`/tmp/opencode/artifact-pass.py` builds the H2 env dict (`pol_env`)
but never merges it into the child env (`env = scrub({envvar: str(out)})`),
so every "h2" artifact run ran the DEFAULT policy — and its log shows
`matmul/spectralnorm/nqueens h2 trace: TIMEOUT`, exactly the default
behavior (a genuine H2 matmul trace completes in ~67 s fused). The
`PYTHONHASHSEED=0` retest likewise did not set the H2 var, so it ruled
out hash-seed but said nothing about policy. Attempt-1, by contrast,
was launched with `PYC_P1_FORCE_DIRECT=1` exported inline (child_env
inherits os.environ), so its trace was genuinely H2. Decisive test:
the md5-identical binary (`/tmp/opencode/mm-A`, `56d5ccea…`) re-run
under a REAL H2 env + `PYC_TRACE` reproduced the fused path exactly —
2,000,002 `<sumcomp>`, 0 `<genexpr>`, 2,000,000 `C:float`, 1000
`C:sum`; 531,455,278 B vs attempt-1's 531,455,289 B (event
composition and counts identical; the first byte-level divergence is
the pid field, and the 11-byte size delta sits in run-specific
serialized timestamps/durations). Preserved as
`/nfs/pyc-perf-art-20261230/h2/matmul-trace-fusion-check.ndjson`
(md5 `a9dd9890…`). Fusion is policy-gated and reproducible across
identical binaries, exactly as `rebuild/FUSION_RUNTIME_FINDING.md`
predicts (a fused `<sumcomp>` executes only when the enclosing
function goes native). The residual factors listed above (cwd, child_env
extras, trace fs) are moot — the discriminator was the policy env. No
I9 exposure. The "under both policies" claim in this paragraph was
wrong about what the runs executed; the runs themselves were valid
default-policy records.

## 4. Phase-0 attribution artifacts (where the time goes)

Pre-existing from this morning's research session (all under
`/tmp/opencode/`):

- `lines_matmul.txt` 27,451,512 / `xx_matmul.txt` 27,451,506 — line
  repetition proxies (PYC_TRACE_LINES-style), matmul.
- `lines_pidigits.txt` 2,000,007 / `xx_pidigits.txt` 2,000,005.
- `lines_spectralnorm.txt` 25,040,415 / `xx_spectralnorm.txt` 40,211 —
  the two counters disagree by 3 orders of magnitude; do not use
  without re-deriving which counter means what.
- `ast_probe.py` — sys.monitoring probe: `ast.parse` fires exactly 2
  PY events (the C-internal-parse finding behind the doc correction).
- `ltocheck/ceval.o` — extracted from `libpython.a`: plain ELF, no
  bitcode (the thin-LTO lever is untested, not half-done).

The full trace/flamegraph attribution set (both policies, all six
workloads) is at `/nfs/pyc-perf-art-20261230/` — see §3 "Artifacts"
for what completed, what is missing, and the fusion anomaly.
Yesterday's published run was not artifacted (`verify/perf-table.json`
`artifacts_dir: null`).

## 5. spec_diff under H2 (s_float probe)

`PYC_P1_FORCE_DIRECT=1 verify/spec_diff.py verify/perf/canary/s_float.py`:
matched=1, diverged=1 — `hot@2` diverges in `dis_adaptive` only, and the
shape is exactly the documented H2 cost: the oracle side specializes
(`FOR_ITER_RANGE`, `BINARY_OP_MULTIPLY_FLOAT`, `BINARY_OP_ADD_FLOAT`);
the pyc side stays at compile-time state (`FOR_ITER`, generic
`BINARY_OP`) because the trampoline keeps the code object out of ceval,
so adaptive specialization never runs on that side. Nothing new; the
divergence is unobservable at runtime under H2 (the native body is the
only executor of those code objects).

## 6. Status

- [x] gates under H2 (fast, verify, corpus I1 cases)
- [x] canary A/B
- [x] float_pow.py stderr divergence decoded (native traceback printer
      lags CPython 3.14 fine-grained error locations; stderr-only)
- [x] spec_diff under H2 (documented compile-time-state shape confirmed)
- [x] perf_table −O2 clean re-measure (default control + H2; first H2
      attempt contaminated by 49 GB of tmpfs trace artifacts — §3;
      clean run reproduces the regression and adds the missing cells)
- [x] restore `perf_event_paranoid=4`
- [x] /nfs artifact pass (complete; 3 of 6 raw traces missing under
      per-step tracing — §3; fusion anomaly logged as follow-up)
- [x] ~~open follow-up: bisect the P1-base→HEAD window for the inverted
      call-dense payoff (nqueens 12.7× → 0.32× under the same seam)~~
      → root-caused 2026-12-30: the P2g `pyc_warmup_dispatch`
      vectorcall skip freezes the direct-ABI warmup gate under H2;
      single-hunk revert restores 16× — `notes/p2g-warmup-skip-rootcause.md`
- [x] ~~open follow-up: the fused-`<sumcomp>` matmul path reproduced
      once (attempt-1 trace) and not in six runs of the md5-identical
      binary (§3 "Anomaly") — reproducibility question~~ → resolved
      2026-12-30: the "unfused H2" runs were default-policy runs
      (artifact-pass.py never applied its H2 env); genuine H2
      reproduces the fused trace exactly (§3 "Resolved")

## 7. Bottom line

The engagement question is now measured at HEAD, and the answer for
the blanket form is no: `PYC_P1_FORCE_DIRECT=1` passes every
correctness gate (the P1-era I1 blocker is dead — C20 holds) but is a
38–72% net regression on the published table, because the workloads
are call-dense/recursive/C-bound and H2 forfeits ceval's adaptive
specialization while paying the trampoline tax on every call. It wins
only on accumulator shapes (canaries: s_int +87%, s_unused +40%), none
of which is in the published set. The P1-era hope that forced-native
engagement unlocks nqueens' 12.7× is falsified for this seam at HEAD;
if that headroom is real it lives in a different mechanism, and the
bisect in §3's follow-up is where to look. The engagement policy
decision (P1's actual open question) therefore narrows to: arm
accumulator/i64 shapes only, or keep the status quo — the published
table is unmoved either way until the workloads' hot paths engage some
native body, which is a compiler-policy question, not a flag.

**Postscript (2026-12-30, same day).** The nqueens H2 cell above
(0.32×) is not a measurement of forced-native engagement — it is the
P2g warmup-skip bug: the direct-ABI warmup gate freezes under H2 and
every int-arg call falls to the trampoline general path (see
`notes/p2g-warmup-skip-rootcause.md`; a single-hunk revert restores
~16× on the identical tree). The "38–72% net regression" therefore
overstates H2's true cost on call-dense workloads, and "the P1-era
hope ... is falsified for this seam at HEAD" holds only for the buggy
HEAD build — the P1-era headroom (nqueens ~13–17×) is real and
reproduces at the P1/P2e commits. ~~spectralnorm (0.69×) and ast_parse
(1.07×) are not yet re-attributed~~ **Update (post-landing screen,
`notes/p2g-warmup-skip-rootcause.md` §9): the revert landed
(`66163eb`); spectralnorm — the 0.42× cell — was the same freeze
(its 12.5 M `mat` calls, as §3's mechanistic reading predicted) and
now measures 1.52× oracle; matmul (0.69×) is NOT a window regression
(0.68× at the P1 base) — H2 forces the boxed-sumcomp drain that
`rebuild/FUSION_RUNTIME_FINDING.md` measured and closed; ast_parse
(1.07×) remains ~neutral. The engagement-policy question stands, and
the H2 table re-cut is now unblocked (spectralnorm's cell is ~3.4×
stale; matmul's is correctly bad).**