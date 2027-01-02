# measure-canon reconciliation — the grok worktree, and the LD_LIBRARY_PATH shadow (2027-01-02)

**Status: LANDED.** The grok worktree's uncommitted measurement work was
preserved (`55f1955`), reconciled onto devel (`0f50d24`), and integrated
(`d5a7467`). This note records the audit, the per-file decisions, the
verification, and the LD_LIBRARY_PATH shadow episode — including a corrected
record of a false finding made along the way.

## The audit

Question asked: do any of the remaining worktrees hold work that needs review
or merging with devel?

- **All 15 worktree branches** (`c18-ident-cache` … `p3-measure`, plus two
  detached HEADs): fully contained in devel — 0 commits ahead, 0 patches not
  patch-equivalent (`git cherry`). Nothing to merge.
- **Main worktree untracked files**: 5 `session-*.md` harness logs +
  `test_runpy.log` — not project work.
- **The grok worktree** (`/home/joe/.grok/worktrees/pc-pyc/pyc`, detached at
  `6e79997`, "docs: record the CI reliability repair (2026-11-03)", 204
  commits behind devel): **7 dirty files, +886/−51** — coherent, intentional
  measurement-infrastructure work, uncommitted and unlanded.

## Preservation

Committed as-is on a new branch before any reconciliation, so it could not be
lost: `grok-measure-canon` @ `55f1955` ("preserve: measure.py oracle-env prep
+ volatility canonicalization"), pushed to origin. The commit message records
the base, the contents, and that it was not reconciled or verified at that
point.

Contents: `verify/measure.py` (+686/−30: `prepare_oracle` / `OracleEnvError`
/ `ORACLE_VERSION = "3.14.7"` pin; canonicalization of OS-assigned volatility
— pids, temp paths, IMAP tags, thread-sleep durations, itimer resolution,
TLS/imap traces, log timestamps), `rebuild/CHARTER.md` (+42/−4: the expanded
"collapsed as a shape" policy), plus `verify/measure_run.py`,
`verify/longrunning.py` (`ORACLE_TIMEOUT`), `verify/README.md`,
`.github/workflows/metric.yml`, `rebuild/STATUS.md`.

Supersession check before preserving: none of the new symbols
(`prepare_oracle`, `OracleEnvError`, `_canonicalize_imap_trace`,
`_canonicalize_tls_trace`, `ORACLE_TIMEOUT`) exist anywhere in devel — the
work was genuinely unlanded, not superseded.

## Reconciliation (three-way merge onto devel, `0f50d24`)

| file | decision | basis |
|---|---|---|
| `verify/measure.py` | port | devel's only change since the base was the pycc→pyc comment rename (one line, disjoint); grok's work self-contained |
| `verify/measure_run.py` | port/merge | disjoint regions: grok = oracle pin + sysroot manifest check + `ORACLE_TIMEOUT` wiring; devel = find_pyc cwd-independence + `--pyc` resolve fixes |
| `rebuild/CHARTER.md` | port | devel's 1-line rename in a different paragraph |
| `verify/README.md` | hand-resolved | both conflict sides merged: devel's pyc naming + `--sysroot` preference rationale (VERSION_TARGETING.md) with grok's interpreter-fallback detail + version enforcement + PATH hygiene. devel's stale "or the running interpreter" **dropped**: no such fallback exists in the code (`resolve_sysroot_oracle(None)` → None; `measure_run` errors without `--oracle`/`--sysroot`). Docs follow the executable. |
| `verify/longrunning.py` | hand-resolved | both sides had added `test_signal.py`; kept devel's measured budget-artifact comment (2026-11-07, newer than grok's 2026-11-03 entry) plus grok's `ORACLE_TIMEOUT` dict |
| `.github/workflows/metric.yml` | re-derived | grok's 1-line comment fix ("The 11 files" → "The files"); the count was factually stale anyway — `longrunning.py` lists 12 |
| `rebuild/STATUS.md` | **dropped** | grok's two 2026-11-03 entries superseded: devel's republished STATUS already records both topics (`test_external_inspection`/`RemoteUnwinder` 5×, `test_signal` 6×), and `longrunning.py` carries the newer measurement |

Integrated as `d5a7467` ("integrate measure-canon-reconcile"), pushed.

## Verification

- Syntax clean (`py_compile` on all three Python files).
- `make -C verify fast` on the reconciled branch: **919/919, 100.00%**, exit
  0. The canonicalization is measurably active: `thread_progress` now
  collapses **332 fast-loop cases** (before the reconciliation the fast loop
  collapsed only `harness_tmpdir` 12 + `heap_address` 1).
- The oracle pin accepts both release sysroots and the debug sysroot (below).

## The LD_LIBRARY_PATH shadow episode (corrected record)

**The false finding.** An initial probe of the release sysroot
(`cp314-3.14.7-tier1`) reported **Python 3.14.5** from its binary while the
manifest declares 3.14.7 — flagged as sysroot drift, and written into the
reconcile commit's first draft.

**The truth.** This shell's `LD_LIBRARY_PATH` (`/home/joe/local/lib:...`)
points at a **separate 3.14.5 install** (`/home/joe/local/lib/libpython3.14.so.1.0`,
32 MB, built 2026-05-25). The sysroot's `python3.14` is a thin 17 KB launcher;
`ldd` shows it resolving `libpython3.14.so.1.0` to `/home/joe/local/lib`
*with* `LD_LIBRARY_PATH` set (reports 3.14.5) and to the sysroot's own lib
*without* it (reports **3.14.7**). Both release sysroots and the debug
sysroot (`cp314d-3.14.7-tier1`) are true 3.14.7. The sysroots were never
drifted; the probe was contaminated.

This is the hazard the project already recorded twice: NATIVE_PATH_FINDING
§7 and P3 re-baseline protocol item 2 ("ALWAYS `env -u LD_LIBRARY_PATH -u
PYTHONPATH` around every manual invocation"). The P3 re-baseline integration
(`77a4805`) had reconciled a wall-vs-task anomaly as the same "3.14.5
LD_LIBRARY_PATH shadow".

**Why the harness was never affected.** `measure.py`'s `child_env()` strips
`LD_LIBRARY_PATH` on both sides of every measured run (devel code, predates
the grok work), and grok's `_python_version`/`prepare_oracle` strip it too —
which is exactly why `prepare_oracle` accepted the sysroots the contaminated
probe had rejected. The pin does its job: it would have caught this shadow
had the harness not already handled it.

**What was affected.** Only direct shell probes run outside the harness:

- The bit-identity oracle checks run directly in-shell during the
  float-fusion verification used the shadowed 3.14.5 runtime. Re-verified in
  a clean env (`env -u LD_LIBRARY_PATH -u PYTHONPATH`): pyc output vs the
  true 3.14.7 oracle = **MATCH** at the N=1000 pin; and the shadowed vs
  clean oracle outputs are **identical** (patch-level drift does not change
  this workload's output).
- All harness runs (`verify fast`/`verify`, the perf-table sweep) were
  shielded by `child_env()` — their results stand as recorded.

**Resolution.** The reconcile commit message was amended (`0f50d24`) to
replace the false drift claim with this corrected record before landing.
`ORACLE_VERSION` stays at 3.14.7 (the project target per
`tools/build-python-sysroot.sh` `DEFAULT_VERSION` and VERSION_TARGETING.md);
nothing to fix in the repo.

**Environment note for future sessions.** `/home/joe/local/lib` on
`LD_LIBRARY_PATH` will keep shadowing sysroot interpreters for any direct
invocation outside the harness. Protocol item 2 above is the guard.

## Follow-ups

- The grok worktree can now be removed (its work is preserved on
  `grok-measure-canon`, merged via `d5a7467`).
- `ORACLE_TIMEOUT` is empty machinery (per-case oracle timeout override);
  it becomes load-bearing if a future case needs a longer CPython budget
  than the compiled run's.