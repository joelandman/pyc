# Per-element access / key-boxing cost — measurement (2026-12-31)

**Status:** measured finding. Probe-based — **no compiler change landed.** This
quantifies risk 2b of `notes/float64-accumulator-verify.md` (the per-element
key-boxing cost) and the residual list-access overhead, to decide whether the
i64-keyed list-get helper is worth building.

## Question

The Float64 verify found that `ListGet` requires a **boxed `PyLong` key** and
there is no i64-keyed list-get, so the float fusion's i64 loop variable `k`
would be `IntBox`ed (`PyLong_FromLongLong`) every iteration — ~N³ = 10⁹ times at
the pin — a cost the probe's raw-C-index (c) does not pay. How expensive is that
key-boxing, and how much list-access overhead remains even with an i64 key?

## Method

The float-acc probe (`experiments/float-acc-probe/`) is extended with two
variants that mirror **what pyc's fusion would emit per element**, on the *same*
i-j-k order + scalar accumulator as (c), so the delta isolates access overhead
and not the loop restructure:

- **(e) pyc-fusion access, boxed key** — per iteration: `IntBox(k)`
  (`PyLong_FromLongLong`), then `ListGet` for `A[i][k]`, `B[k]`, `B[k][j]`
  (each: `PyList_CheckExact` + `PyLong_CheckExact` + `PyLong_AsSsize_t` + bounds
  + `PyList_GET_ITEM` + `Py_INCREF`, mirroring `pyc_rt_list_get`), then
  `FloatUnbox` ×2 (`PyFloat_CheckExact` + `ob_fval`, mirroring
  `pyc_rt_unbox_float`), then the decrefs. `A[i]` hoisted per row; `j` boxed once
  per (i,j) (a captured value in pyc); only `k` boxed per iteration.
- **(f) pyc-fusion access, i64 key** — identical to (e) except the list access
  takes a raw `Py_ssize_t` index, exactly as the proposed `pyc_rt_list_get_i64`
  helper would. No `PyLong` boxing of the index.

Decomposition:
- **(e) − (f) = the key-boxing cost** — what the i64-key helper removes.
- **(f) − (c) = the residual** list-check + refcount overhead that remains even
  with an i64 key.
- **(c)** = the probe's raw `ob_item`/`ob_fval` ceiling (borrowed refs, hoisted
  row pointers, no per-element checks).

Bit-identity gate: **(a==b==c==d==e==f) PASS** (raw-bit, element-wise).

## Results

### N=300 (quick signal, min of 2, this host)

| variant | time (s) | vs CPython (a) |
|---|---|---|
| (a) CPython boxed `sum()` | 0.9601 | 1.0× |
| (c) raw access — **ceiling** | 0.0457 | **21.0×** |
| (e) pyc-fusion access, boxed key | 0.2804 | 3.42× |
| (f) pyc-fusion access, i64 key | 0.1101 | 8.72× |

- **(e) vs (c) — total access overhead: (e) is 6.14× slower than (c).**
- **(e) vs (f) — key-boxing cost: (e) is 2.55× slower than (f).**
- **(f) vs (c) — residual list+refcount: (f) is 2.41× slower than (c).**

The two components multiply: 2.55 × 2.41 ≈ 6.1 ✓. At N=300 the i64-key helper
would lift pyc-style access from 3.4× to 8.7× (recovering ~2.5× of the 6.1×
gap); the residual 2.4× (ListGet checks + refcounts) stays.

### N=1000 (the pin, headline, min of 2)

| variant | time (s) | vs CPython (a) |
|---|---|---|
| (a) CPython boxed `sum()` | 44.46 | 1.0× |
| (c) raw access — **ceiling** | 4.30 | **10.35×** |
| (e) pyc-fusion access, boxed key | 19.91 | 2.23× |
| (f) pyc-fusion access, i64 key | 8.65 | 5.14× |

- **(e) vs (c) — total access overhead: (e) is 4.63× slower than (c).**
- **(e) vs (f) — key-boxing cost: (e) is 2.30× slower than (f).**
- **(f) vs (c) — residual list+refcount: (f) is 2.01× slower than (c).**

The two components multiply: 2.30 × 2.01 ≈ 4.63 ✓. Bit-identity
(a==b==c==d==e==f): PASS. Baseline (a) 44.46 s and (c) 10.35× match the
published probe (44.91 s / 10.48×), so this run is consistent with the ceiling
record. At the pin the ratios compress vs N=300 (total 4.63× vs 6.14×): (c) is
memory-bound at 1000² while the access overhead is more compute-bound, so the
overhead is a smaller fraction of a slower (c).

## Implications

- **The i64-key helper is worth building.** It lifts pyc-style access from 2.23×
  to 5.14× at the pin — a 2.3× recovery of the access-overhead gap, and it is the
  single largest removable component (2.30× of the 4.63× total).
- **The residual is the ceiling on the fusion.** Even with i64 keys, pyc-style
  access stays 2.01× slower than the raw (c) ceiling (ListGet checks + refcounts
  that a raw-C lowering does not pay). So (c)'s 10.35× is an upper bound pyc will
  not reach; (f)'s 5.14× is a more honest pyc-realized target, and pyc's actual
  number will be lower still (guards/dispatch/trampoline/warmup, per Caveats).
- **Both (e) and (f) are far above the current matmul H2 cell.** The fusion is
  still a large win over today's boxed-sumcomp drain even at (f)'s 5.14×; the
  key-boxing helper is a refinement on top of a win, not the win itself.

## Caveats

- **(e)/(f) are estimates, not pyc-realized.** They mirror pyc's per-element
  access but do **not** model pyc's guards, dispatch, trampoline, or warmup
  arming — pyc's realized fusion will be **below** (e)/(f).
- **Hoisting assumption.** (e)/(f) hoist `A[i]` per row (loop-invariant). If
  pyc re-evaluates `ListGet(A, i)` every iteration (no hoist — plausible, since
  `pyc_rt_list_get` is an external call LLVM may not prove invariant), pyc pays
  one more ListGet + refcount per iteration and is **slower** than (e)/(f).
- **Refcounting is real for pyc.** `ListGet` returns a new reference that the
  fusion must decref; the probe's (c) uses borrowed refs. So the residual
  (f)−(c) overhead is a genuine pyc cost, not a probe artifact.

## Reproduce

(e)/(f) are now part of the committed probe (`experiments/float-acc-probe/`):

```sh
cd experiments/float-acc-probe && export PYC_SYSROOT=$HOME/opt/py-sysroots/cp314-3.14.7-tier1
./build.sh
PROBE_RUNS=2 ./probe 300    # quick signal
PROBE_RUNS=2 ./probe 1000   # the pin (min of 2; ~5 min — baseline ~45 s/run)
```

The pin log is committed as `probe-n1000-boxing.log`.

## Cross-references

- Risk 2b (the finding this quantifies): `notes/float64-accumulator-verify.md`.
- Scope + staging: `notes/float-fusion-scope.md`.
- The (a)-(d) ceiling probe: `notes/float-acc-probe-results.md`,
  `experiments/float-acc-probe/`.