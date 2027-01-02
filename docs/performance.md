# Performance

Native binaries, CPython-matching: the question this page answers is *how
much faster*. The table below is the answer, measured side by side — pyc
against the same program under sysroot CPython, run on the same machine.

There is one honesty clause in how the number is produced, and it is the whole
point. **The oracle is CPython.** Every cell is a wall-clock measurement taken
just now, not a prediction, and not a comparison against a stored baseline or a
hand-written expectation (`CHARTER I5`, `I9`). A cell that reads slower than
CPython is a slower cell, reported as one — the optimize sweep measures where
`pyc` wins, where it is flat, and where it loses, and all three are shown.

---

### Optimize sweep — CPython vs pyc across `-O0`..`-O3`

This is the table. Rows are workloads; the **CPython (s)** column is the
reference (the oracle is the *same* program each level, so its median is the
number the ratio divides by); each `-O<n>` column shows pyc's median wall-clock
and its speedup over CPython on that level.

| workload | class | CPython (s) | O0 | O1 | O2 | O3 |
| --- | --- | --- | --- | --- | --- | --- |
| **pidigits** | numeric | 41 | 32s · 1.28× | 32s · 1.25× | 31s · 1.33× | 31s · 1.33× |
| **matmul** | numeric | 44 | 28s · 1.58× | 19s · 2.32× | 19s · 2.35× | 19s · 2.32× |
| **spectralnorm** | numeric | 41 | 30s · 1.38× | 30s · 1.37× | 30s · 1.37× | 29s · 1.36× |
| **nqueens** | pure-python | 29 | 25s · 1.17× | 25s · 1.16× | 26s · 1.11× | 24s · 1.19× |
| **ast_parse** | pure-python | 45 | 41s · 1.09× | 41s · 1.09× | 42s · 1.08× | 41s · 1.11× |
| **decimal_pi** | c-bound | 42 | 42s · 1.00× | 42s · 1.00× | 42s · 1.00× | 42s · 1.00× |

[PERF_TABLE:END]

---

### How the table is measured

Every number in the table is the **median of 7 timed runs** (odd, so the median
is a real sample, not an average of two) per side, with one warm-up run
discarded. Each side is a whole-process wall clock — startup included, on
**both** sides, so it is a fair apples-to-apples. pyc is compiled once per
optimization level; the level's flags enter the measurement, so the `-O0`
column really was built with `-O0` and the `-O3` column with `-O3`.

Three things make the column-to-column comparison sound:

1. **Same machine, both sides.** pyc and CPython run on the same box, back to
   back, alternating runs. A machine-invariant quantity — the speedup ratio —
   is what the table publishes, not an absolute time that depends on which
   CPU happened to be warm.
2. **Same interpreter, both sides.** The oracle is the *sysroot* CPython that
   `pyc` actually embeds (`--sysroot`), never whatever `python3` happens to be
   on `PATH`. Compiling against one Python and comparing to another measures
   two different installations.
3. **Same program, both sides.** No expected output is stored. The two sides
   are also cross-checked against each other: if pyc's stdout or exit status
   diverges from CPython's on a workload, it is flagged `MISMATCH`, because a
   timing comparison over a *wrong* program is a coin flip (`CHARTER I9`). A
   speedup over a wrong answer is not a speedup.

The record (JSON) for the whole run — pyc binary, oracle version, host, git
revision, and every per-level stat — is written alongside the table; the table
is the human-readable slice of that record.

### The workloads

Six deterministic programs, one per performance class the sweep distinguishes:

| Workload | Class | What it exercises |
|---|---|---|
| `pidigits` | numeric | Big-integer arithmetic, growing operands (the spigot produces one more digit per step). Not an unboxing target: the operands exceed i64 early, and the int slots deopt on overflow by design |
| `matmul` | numeric | Type-stable float triple loop; the cost-dominating inner loop where narrowing pays |
| `spectralnorm` | numeric | Repeated `O(N²)` float passes; the call/float loop |
| `nqueens` | pure-python | Bitmask backtracking; call depth and combinatorial branching |
| `ast_parse` | pure-python | `ast.parse` of generated source. Measured on 3.14: the parse is C-internal — one `C:compile` slice holds 99.1% of the work-time and `ast.parse` fires 2 PY events — so the Python-level work here is source construction, not node construction |
| `decimal_pi` | c-bound | `decimal` (C `_decimal`) Chudnovsky series; the honest floor pyc is compared against the C runtime |

A workload is a real program with a **pinned, deterministic input** — fixed
constants in the source, or input built in memory from fixed patterns. No
workload reads the clock, uses unseeded randomness, or touches the network: a
nondeterministic program is a coin flip in a trend line, and a coin flip is how
a compiler earns a wrong reputation (`CHARTER I5`, `I9`).

### Sizing

Each workload is sized so that **a single CPython run takes tens of seconds,
not one or two** — large enough that process startup is a small fraction of
the measurement, and the per-level difference between pyc and CPython is well
above the run-to-run noise floor. (The set was originally sized against a
~60–180 s band; the band is a property of the host, not the program — the
same pinned workloads run 29–46 s under CPython on this machine.) They are a
separate set from the fast smoke/full perf sets — kept out of their baselines
and variance model, which were characterised at one-to-two seconds.

### Options and links

| What | Where |
|---|---|
| Benchmark runner (per-level sweep + table emitter) | [`verify/perf_run.py`](https://github.com/joelandman/pyc/blob/devel/verify/perf_run.py) |
| Workload set registry | [`verify/perf.py`](https://github.com/joelandman/pyc/blob/devel/verify/perf.py) |
| Run/load/compare perf records | [`verify/perf_compare.py`](https://github.com/joelandman/pyc/blob/devel/verify/perf_compare.py) |
| Perf workloads (this table) | [`verify/perf/table/`](https://github.com/joelandman/pyc/blob/devel/verify/perf/table/) |
| Makefile target | `make -C verify perf-table` (see [`verify/Makefile`](https://github.com/joelandman/pyc/blob/devel/verify/Makefile)) |

**Compile options.** The sweep sweeps pyc's optimization level, `-O0`..`-O3`
(the four the compiler supports). The level is passed to `pyc` as its own flag
(`-O0`, …, `-O3`), exactly as a user would invoke the compiler; the column is
the build that flag produced.

**Run options.** `make -C verify perf-table` passes `--levels "-O0 -O1 -O2
-O3" --runs 7` to `verify/perf_run.py`, with `--json` for the record and
`--emit-table` for the Markdown above. It is report-only (like `make metric`):
it never gates on the table, because the alerts are warnings until run-to-run
variance is characterised. The per-workload compile/run timeouts, the oracle,
and the artifacts directory are all explicit flags on that command.

<sub>Measured against CPython 3.14.7 on host `hal9k` (git `d5a7467`,
2027-01-02). Re-run `make -C verify perf-table` for the current numbers — the
table here is spliced from that command's output.</sub>
