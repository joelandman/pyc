# Float-accumulator probe — results (2026-12-31)

**Status:** measured finding. Concept probe only — no compiler change landed.
Instrument: `experiments/float-acc-probe/` (source + logs). This note is the
evidence record; the wiring scope is `notes/float-fusion-scope.md`.

## Question

How much headroom is there in replacing CPython's boxed `sum()` over a
list-of-lists-of-floats with (1) a scalar-double accumulator, (2) direct
`ob_fval` element reads ("the lightweight getter"), and (3) a cache-friendly
loop restructure? This is the lever behind the matmul H2 cell (0.69×) and the
"lightweight getter" design question.

## Design

A standalone C++ instrument (`experiments/float-acc-probe/probe.cpp`) that
embeds the sysroot CPython (shared libpython, PEP-587 `PyConfig` init — the
same sequence pyc's generated code uses), builds the **exact** `matmul.py`
matrices at the N=1000 pin, and times four implementations of the `C = A@B`
inner sum. Every variant is gated on **bit-identity** with the CPython
baseline (raw `double` bit comparison, element-wise).

| variant | implementation |
|---|---|
| (a) | CPython boxed `sum(A[i][k]*B[k][j] for k in range(N))` — the oracle shape |
| (b) | C++ scalar-double accumulator; borrowed list access (`PyList_GetItem`) + `PyFloat_AsDouble` |
| (c) | (b) + **direct `ob_fval`** reads after `PyList_CheckExact`/`PyFloat_CheckExact` gates |
| (d) | (c) + **loop restructure** to i-k-j (row-major B access; the accumulator row lives in L1) |

Method: min of 3 timed runs per variant (1 warmup discarded), sides
interleaved, `steady_clock`. Fingerprint of A (`sum(A) = 47999842`) confirms
the pinned matrices. The shared `build()` is timed once and used for the
full-workload projection.

## Results (N=1000, min of 3, this host)

Full record: `experiments/float-acc-probe/probe-n1000-v2.log`.

| variant | time | vs CPython | lever added |
|---|---|---|---|
| (a) CPython boxed `sum()` | 44.91 s | 1.0× | — |
| (b) scalar-acc + `PyFloat_AsDouble` | 18.36 s | **2.45×** | native loop + scalar accumulator |
| (c) + direct `ob_fval` | 4.29 s | **10.48×** | direct getter (**4.29×** over b) |
| (d) + restructure i-k-j | 1.13 s | **39.87×** | loop restructure (**3.81×** over c) |

**Bit-identity (a==b==c==d): PASS.**

Full-workload projection (shared build 0.18 s + C computation):
- oracle-shaped full = 45.09 s
- (c) full = 4.47 s → **10.1× oracle**
- (d) full = 1.31 s → **34.5× oracle**

N=200 sanity (min of 2): (d) 78× vs (a), bit-identical — the restructure gain
is larger when everything fits in cache.

## Decomposition

The three levers multiply: 2.45 × 4.29 × 3.81 ≈ 39.9.

1. **Scalar accumulator (a→b, 2.45×).** Kills the per-add boxing — CPython's
   `sum()` boxes the running total every iteration; a scalar `double` does not.
2. **Direct getter (b→c, 4.29×).** `PyFloat_AsDouble` is a *non-inlined call
   into libpython*; reading `ob_fval` directly after an exact-type check
   inlines. This is the largest single lever and it is exactly the "lightweight
   getter pointing directly at the value within the data structure" design.
   It ties to the sysroot finding: the sysroot's libpython is native (0/190
   members are LLVM bitcode), so LTO **cannot** inline those calls away — the
   direct read is the only way to remove the call overhead.
3. **Loop restructure (c→d, 3.81×).** The i-k-j order reads B row-major and
   keeps the accumulator row in L1, instead of the k-inner column-strided
   access. It held up at N=1000 despite the scattered-float traffic.

## Fidelity checks

- The baseline (a) at 44.91 s matches the measured oracle (~44.6 s), so the
  probe measures the real shape, not a strawman.
- The fingerprint (`sum(A) = 47999842`) confirms the pinned matrices.
- Bit-identity across all four variants confirms the design is I2-safe: a
  scalar-double accumulator over exact floats is bit-identical to CPython's
  boxed float ops (CPython floats *are* C doubles), and the restructure
  preserves each output's per-`j` summation order (k ascending).

## Caveat

This is a **hand-written C++ upper bound**. pyc's generated code adds guards,
type dispatch, and the trampoline, so the realized speedup will be lower. The
probe proves the *ceiling* is high (10× for (c), 40× for (d)), not that pyc
will hit it. The implementation must also carry a boxed fallback (I2), which
the probe's always-succeeding checks do not model.

## Reproduce

```sh
cd experiments/float-acc-probe
./build.sh
PROBE_RUNS=3 ./probe 1000   # ~4 min; writes the table + PASS/FAIL
./probe 200                 # quick sanity
```

## Cross-references

- Wiring scope: `notes/float-fusion-scope.md`.
- Native matrix/array type idea (the I2-breaking alternative):
  `notes/future-matrix-datatype.md`.
- The i64 fusion this extends, and the Closed section:
  `rebuild/FUSION_RUNTIME_FINDING.md`.
- The matmul H2 cell context: `notes/p1-h2-remeasure.md`,
  `notes/p2g-warmup-skip-rootcause.md`.