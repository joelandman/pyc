# pyc

Native, self-contained **Tier-1** Python binaries — compiled from Python,
matching CPython at runtime. No `libpython` to ship, no runtime to bundle.

<a class="md-button md-button--primary" href="#what-it-does">How it works</a>
<a class="md-button" href="https://github.com/joelandman/pyc/blob/devel/USAGE.md">Quick start</a>
<a class="md-button" href="https://github.com/joelandman/pyc">On GitHub</a>

---

## What it does

`pyc` takes a Python program and lowers it to native code that links against a
**static `libpython`** plus a **dynamic `libc`**, built with `-rdynamic`. At
runtime the compiled binary resolves `libpython` symbols out of the executable
itself, so it carries **no `libpython` dependency**:

```text
pyc prog.py --python=3.14 --python-sysroot=…/cp314-3.14.7-tier1 -o prog
ldd prog        # no libpython
./prog            # runs, matching CPython
```

<div class="md-grid">
  <div class="md-cards">
    <md-card>
      <md-card-content>
        <h3>Self-contained</h3>
        <p>A single Tier-1 binary. No `libpython` in `ldd`, `dlopen` works, and
        C-extension wheels (NumPy, PyTorch) load from the sysroot.</p>
      </md-card-content>
    </md-card>
    <md-card>
      <md-card-content>
        <h3>CPython-correct</h3>
        <p>Correctness is differential against the CPython oracle, never a
        hardcoded expectation. Completeness is measured and published, never
        gamed.</p>
      </md-card-content>
    </md-card>
    <md-card>
      <md-card-content>
        <h3>Measured completeness</h3>
        <p>CPython's own <code>Lib/test</code> pass rate is the north-star
        metric (I6). It is tracked for regressions, not chased to an
        unmeasurable 100%.</p>
      </md-card-content>
    </md-card>
  </div>
</div>

## How completeness is measured

Progress is reported as a pass rate over CPython's own `Lib/test`:

- **Differential oracle** — each case is run under `pyc` and under the sysroot
  CPython; outputs are compared. No expected output is stored by the project.
- **No regression** — a published baseline gates the project. The nightly
  metric compares against it; a drop must be explained, not absorbed.
- **Honest ceiling** — the residual (cases that diverge by design, or that the
  oracle itself does not deterministically define) is documented as the ceiling,
  not masked. See [`STATUS.md`](https://github.com/joelandman/pyc/blob/devel/rebuild/STATUS.md)
  for the current accounting.

## How pyc performs

| workload | class | CPython (s) | O0 | O1 | O2 | O3 |
| --- | --- | --- | --- | --- | --- | --- |
| **pidigits** | numeric | 41 | 32s · 1.28× | 32s · 1.25× | 31s · 1.33× | 31s · 1.33× |
| **matmul** | numeric | 44 | 28s · 1.58× | 19s · 2.32× | 19s · 2.35× | 19s · 2.32× |
| **spectralnorm** | numeric | 41 | 30s · 1.38× | 30s · 1.37× | 30s · 1.37× | 29s · 1.36× |
| **nqueens** | pure-python | 29 | 25s · 1.17× | 25s · 1.16× | 26s · 1.11× | 24s · 1.19× |
| **ast_parse** | pure-python | 45 | 41s · 1.09× | 41s · 1.09× | 42s · 1.08× | 41s · 1.11× |
| **decimal_pi** | c-bound | 42 | 42s · 1.00× | 42s · 1.00× | 42s · 1.00× | 42s · 1.00× |

[PERF_TABLE:END]

The full picture — how every number is measured, the workloads, and the
compile/run options — is at [Performance](performance.md).

## MVP gates

Release readiness is six measurable gates, all green:

| Gate | Bar |
|---|---|
| M1 | No regression vs the language baseline |
| M2 | `--fail-on-silent-wrong` holds |
| M3 | No `libpython` in the binary (`ldd`) |
| M4 | A NumPy wheel imports and runs in the binary |
| M5 | `Lib/test` pass rate matches the published baseline |
| M6 | Refusals name construct, line, and reason — not invalid IR |

## Get involved

- **Docs:** [Usage](https://github.com/joelandman/pyc/blob/devel/USAGE.md) &middot; [CHARTER](https://github.com/joelandman/pyc/blob/devel/rebuild/CHARTER.md) &middot; [STATUS.md](https://github.com/joelandman/pyc/blob/devel/rebuild/STATUS.md)
- **Code:** [Repository](https://github.com/joelandman/pyc) &middot; [Issues](https://github.com/joelandman/pyc/issues)
