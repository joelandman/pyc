# float-acc-probe — scalar-accumulator / direct-getter concept probe

A standalone measurement instrument (not part of the compiler or the verify
suite). It answers one question: **how much headroom is there in replacing
CPython's boxed `sum()` over a list-of-lists-of-floats with a scalar-double
accumulator that reads elements directly?** This is the lever behind the
matmul H2 cell and the "lightweight getter" design.

## What it measures

The probe embeds the sysroot CPython (shared libpython, PEP-587 init — the
same sequence pyc's generated code uses), builds the **exact** `matmul.py`
matrices (`N=1000` pin, fingerprint `sum(A)=47999842`) as real `PyObject`
lists, and times four implementations of the `C = A@B` inner sum, gated on
**bit-identity** with the CPython baseline:

| variant | what it is |
|---|---|
| (a) | CPython boxed `sum()` — the oracle shape (baseline) |
| (b) | C++ scalar-double accumulator, borrowed list access + `PyFloat_AsDouble` |
| (c) | (b) + **direct `ob_fval` reads** after exact-type checks (the "lightweight getter") |
| (d) | (c) + **loop restructure** to i-k-j order (row-major B access, accumulator row in L1) |
| (e) | **pyc-fusion access, boxed key** — mirrors pyc's per-element `IntBox(k)` + `ListGet` + `FloatUnbox` + decrefs on (c)'s i-j-k order (isolates pyc's access overhead) |
| (f) | (e) with an **i64-keyed list-get** (raw `Py_ssize_t`, no `PyLong`) — isolates the key-boxing cost the proposed helper removes |

## Build & run

```sh
./build.sh          # clang++-22 + sysroot shared libpython
./probe 1000        # the matmul pin (min of 3; ~4 min — the baseline is ~45 s/run)
./probe 200         # quick sanity (~10 s)
```

Env: `PYC_SYSROOT`, `PYC_CXX`, `PROBE_RUNS` (default 3).

## Results (2026-12-31, min of 3, this host)

N=1000 (the pin) — full record in `probe-n1000-v2.log`:

| variant | time | vs CPython | lever added |
|---|---|---|---|
| (a) CPython boxed | 44.91 s | 1.0× | — |
| (b) scalar-acc + AsDouble | 18.36 s | 2.45× | native loop + scalar accumulator |
| (c) + direct fval | 4.29 s | 10.48× | direct getter (4.29× over b) |
| (d) + restructure | 1.13 s | **39.87×** | loop restructure (3.81× over c) |

Bit-identity (a==b==c==d): **PASS**. Full-workload projection (shared build +
C computation): (c) → 10.1× oracle, (d) → 34.5× oracle. N=200 sanity: (d)
78×, bit-identical.

The three levers multiply (2.45 × 4.29 × 3.81 ≈ 39.9). The baseline (a)
matches the oracle (~44.6 s), so the probe measures the real shape.

## (e)/(f) — pyc-fusion access overhead (2026-12-31)

Added to quantify what pyc's fusion actually pays per element vs the raw (c)
ceiling. N=1000 (min of 2, `probe-n1000-boxing.log`): (e) boxed-key access
**2.23×**, (f) i64-key access **5.14×** vs CPython. Key-boxing cost (e vs f)
**2.30×**; residual list+refcount (f vs c) **2.01×**; total (e vs c) **4.63×**.
Bit-identity (a==b==c==d==e==f): PASS. Full decomposition + implications in
`notes/float-key-boxing-cost.md`.

## Caveat

This is a **hand-written C++ upper bound**. pyc's generated code adds guards,
type dispatch, and the trampoline, so the realized speedup will be lower. The
probe proves the *ceiling* is high, not that pyc will hit it.

## Related records

- `notes/float-acc-probe-results.md` — the formal evidence record.
- `notes/float-fusion-scope.md` — scoping the compiler wiring (target (c)
  first, then (d)).
- `notes/future-matrix-datatype.md` — the native matrix/array type idea
  (future investigation; the within-I2 alternative is this probe's route).
- `rebuild/FUSION_RUNTIME_FINDING.md` — the i64 fusion this extends, and the
  Closed section it relates to.