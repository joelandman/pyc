# Numeric performance handoff

**Date:** 2026-12-23. **Git:** `04dbc28` on `origin/devel`.
**Host:** hal9k, AMD Ryzen AI MAX+ 395, 16 cores. Per core: 48 KiB L1
data, 1 MiB L2, 32 MiB L3 slice. AVX-512 (32 zmm registers, 256
doubles). **Oracle:** `$HOME/opt/py-sysroots/cp314-3.14.7-tier1`
(CPython 3.14.7). **Flags:** `-O2` for timings, `-O0` for the language
baseline. One warmup and 7 runs where a quartile is given. A single
run is marked as one.

A number without a run behind it is not a result. Ratios are
CPython / pyc on the same host. Do not compare these seconds with
`verify/perf/baseline.json`: that file is a 2026-11-28 marvin full-set
run. Do not replace it from hal9k.

Ticket text and probes live in [CORRECTNESS.md](CORRECTNESS.md). The
closed list-layout decision is [FUSION_RUNTIME_FINDING.md](FUSION_RUNTIME_FINDING.md).
The earlier int-unboxing argument is [UNBOXING.md](UNBOXING.md).

**2026-12-23 addendum (profiling).** These bands were re-measured and
profiled the same day: **the generated code does not execute on any of
the three workloads.** The hot loop is CPython's own eval loop; the
1.33× / 1.35× / 1.17× ratios are the static-link model (TLS
relaxation, PLT elimination), not codegen. The "what is still open,
and the ceiling" section below assumed native execution and its
estimates do not stand as ceilings. The "a different warmup" exclusion
was measured under that same assumption and is re-examined as P1.
Full evidence and the work plan: [NATIVE_PATH_FINDING.md](NATIVE_PATH_FINDING.md)
and [PERF_PLAN.md](PERF_PLAN.md).

## Where we are

The language baseline at `e4bdb8c` is 936/936 impactful, 934
byte-identical, at `-O0` with 32 jobs. `STDERR_DIFFERS` is still
`case_208.py` and `case_209.py`. The corpus is 914 language + 12
known-gaps + 10 concurrency.

The three numeric programs are in the same band they were in before
C6. Later slices changed the code the hot loop runs and did not move
the band.

| Program | pyc | CPython | ratio | Run |
|---|---|---|---|---|
| nbody, argv 500000 | 1.306s | 1.737s | 1.33× | 7 runs, after C16. p25–p75 1.289–1.313 vs 1.727–1.742 |
| spectralnorm, N=500 | 1.130s | 1.501s | 1.33× | 7 runs, after C17. p25–p75 1.120–1.132 vs 1.479–1.510 |
| nqueens, N=13 | 0.687s | 0.798s | 1.16× | 7 runs, after C15. p25–p75 0.681–0.694 vs 0.792–0.800 |

`spectralnorm` has no stored matrix. `N = 500`, and `mat(i, j)` is the
formula. The lists are length 500. One result vector is a 4056-byte
pointer array plus 500 distinct 24-byte floats, about 16 KiB. A packed
500-double vector is 4000 bytes and fits in L1. The vector does not
fit in the zmm file (256 doubles). A stored 500×500 double matrix
would be 2.0 MiB, larger than L1 and larger than this L2. The program
recomputes each entry. `u = [1.0] * 500` is one float object, 500
times.

`verify/perf/workloads/naive_mm.py` is a textbook `i, j, k` multiply
of seeded random matrices. It is not in the perf set. One run, multiply
only, compile excluded, checksums matched:

| N | CPython naive | pyc naive | CPython `sum` of a generator | pyc generator |
|---|---|---|---|---|
| 640 | 8.960s | 6.917s | 9.977s | 8.675s |
| 1000 | 44.488s | 33.967s | 45.198s | 39.635s |
| 1280 | 107.220s | 86.598s | 106.848s | 97.766s |

On CPython the generator form meets the triple loop at N=1280. On pyc
the generator stays slower, by 25% at 640 and 13% at 1280. The
generator is the `matmul.py` shape (`sum` of a genexp). That shape
stays on CPython `sum`; it is not the fused i64 `sum`.

## What worked

These stayed in because the behavior matches the sysroot. The speed
column is the measured move of the program that slice was aimed at.
"Same band" means the new quartile did not separate from the previous
one in the direction of a win.

| Slice | What the hot path does now | Speed |
|---|---|---|
| C6 `1bc4869` | Exact float `+` `-` `*` and unary minus stay in a double. No fast-math flags. | nbody and spectralnorm stayed ~1.33× |
| C7 `1d04d40` | Exact `/` is a zero check, then `fdiv`. Integers convert only in `[-2**53, 2**53]`. | Same band |
| C8 `55cd0dd` | A local that feeds those ops unboxes with `pyc_rt_unbox_float`. | Same band |
| C9 `012f357` | Exact float `**` is libm `pow` (`declare double @pow`), not `llvm.pow`. | nbody 1.289s vs 1.721s, same band as 1.294s vs 1.735s |
| C10 `e97047f` | Subscript `+=` / `-=` of an exact float is one get, `fadd`/`fsub`, one new float, one set. | nbody 1.310s vs 1.734s, same band |
| C11 | An int parameter stays a candidate. `nsw` only when the fit proof succeeds. | spectralnorm stayed 1.33×. The older 2.5–4× estimate is dead |
| C12 `5d9a9dd` | A float call used as a float may return the double. The callee still had its own frame. | No timing taken |
| C13 `9cbd98f` | Exact list, exact int index, in range: `pyc_rt_list_get` / `pyc_rt_list_set`. Miss falls back to `GetItem`/`SetItem`. | nbody 1.302s vs 1.733s, same band |
| C14–C16 `be241e7` | Quiet float call runs `@pyfN.direct` and builds the callee frame only when tracing or raising. Quiet int call passes raw i64s, including read-only free ints. Exact list or tuple unpack of a fixed width does not allocate a tuple. | spectralnorm 1.120s vs 1.508s, same band as 1.101s vs 1.482s. nqueens 0.687s vs 0.798s, from 0.706s vs 0.814s (pyc quartile down about 0.02s). nbody 1.306s vs 1.737s, same band as 1.295s vs 1.770s |
| C17 `d9e2343` | A quiet float success does not box the caller's dirty locals. A traced or raising call still publishes them. The caret store on the load of the callee remains. | spectralnorm 1.130s vs 1.501s. The run before it was 1.075s vs 1.455s. The pyc quartile moved up about 0.05s |

Older than this series, and the reason the int path was worth doing:
a global read no longer calls `PyImport_AddModule` first, refcount
traffic on a local int loop was inlined, and
`sum(i for i in range(...))` keeps an i64 accumulator. Once-called
`sum(i for i in range(20_000_000))` at `-O2` is 0.63–0.66s versus
CPython 1.19s. Forcing the boxed drain was 3.86s versus 1.21s. That
record is in [UNBOXING.md](UNBOXING.md) and
[FUSION_RUNTIME_FINDING.md](FUSION_RUNTIME_FINDING.md).

## What we tried and excluded

Each of these was a proposed way to get a new ratio. The measurement
or the identity rule closed it.

**Another slot helper on nbody.** C10, C13, and C16 each replaced a
piece of the pair loop (the update, the list slot, the unpack). pyc
stayed near 1.30s. A CPython-only slice of unpack-plus-updates was
0.91s of a 1.74s run. That time is not sitting in pyc as Python call
overhead anymore. Another helper on that section is a null.

**Writing the float that is already in the list, or a freelist that
reuses one.** `advance` allocates a new float on each of six velocity
stores and three position stores, 10 pairs, 500000 steps. CPython
does the same allocation, because the stored object is the value.
Writing `ob_fval` of an existing float aliases a value already held
by the list. A pre-sized pool that recycles a live object does too.
Both stay closed.

**An unboxed list, a tile, a packed SIMD buffer, or Arrow as the
storage of a Python list.** Arrow's contiguous typed buffer is the
same layout under another name. A Python list is an array of
pointers, and each element is its own object. `u[0] is u[1]` is true
for `[1.0] * 500`. Storing the list as raw doubles changes `type` and
element identity. The partial form, unboxing only an index and boxing
again for the load, was about 10× slower and was reverted
(2026-11-30). The layout itself was closed 2026-12-01. See
[FUSION_RUNTIME_FINDING.md](FUSION_RUNTIME_FINDING.md). Arrow helps a
program written against Arrow arrays. It does not speed `nbody` or
`spectralnorm` while those programs stay Python lists. Transparent
Arrow that re-boxes on every `a[j]` puts the allocation back on the
hot edge.

**Keeping the whole spectralnorm vector in SIMD registers.** 500
doubles do not fit in 256 zmm slots. An 8-wide strip would, and only
if the values were contiguous. They are boxed.

**Fast-math, and `nsw` without a fit proof.** Exact float ops are
plain `fadd` / `fsub` / `fmul` / `fdiv`. `nsw` is emitted only when
`expr_i64_bounds` succeeds.

**A wider GIL-free region, or a different warmup.** `kWarmupCalls`
stays 2. Call and subscript keep a loop on the GIL. Dropping the GIL
around a single-threaded numeric loop does not move these programs;
the residue that was measured on the int loop was the overflow check.

**The old large estimates.** Int indexes in registers were ranked
2.5–4× on spectralnorm and came back at 1.33×. A raw `rec` was ranked
3–6× on nqueens and moved pyc by about 0.02s. Skipping `mat`'s frame,
then skipping the caller publish, left spectralnorm at 1.33× and then
0.05s slower. Treat a new multiple on these three programs as unpaid
until a quartile separates.

## What is still open, and the ceiling

One legal cut is still described, and it is small. In `mul` and `at`,
`pyc_rt_float_quiet` still runs on every `mat` call, the direct call
still round-trips a thread-local status, and the load of `mat` still
stores the caller's instruction pointer. CPython's 12.5 million `mat`
evaluations were 1.22s as calls and 1.10s with the expression inlined
and still boxed, so the call itself is about 0.12s. pyc's whole
program is 1.13s after the frame and the publish were already
removed. A plain `call double` after one check per loop entry, or
inlining `mat`, is the same section. The ceiling is about 0.1–0.2s of
that 1.13s. The 0.22s CPython list-load slice sits on the same loop
and is not added on top.

The same shape on nqueens is a plain `call i64` for `rec` after the
activation is quiet. The frame removal was the 0.02s. What remains is
a few hundredths of a second, and 0.1s would be the high end. N=13
has 73712 solutions and about 4.67 million recursive calls.

`nbody`'s remaining cost is the new float per store. There is no
legal cut of that section with a measured gap.

## How to remeasure

```bash
export PYC_SYSROOT=$HOME/opt/py-sysroots/cp314-3.14.7-tier1
unset LD_LIBRARY_PATH PYTHONPATH
make -C compiler
make -C verify fast
make -C verify verify
```

Perf smoke is one workload, 1 warmup and 7 runs, `-O2`, oracle from
the sysroot. Insert the repo on `sys.path`, set `verify.perf.SETS` to
a filtered copy of `SMOKE`, and pass `--no-artifacts`. Do not edit
the committed `SETS`. nbody's program is
`verify/corpus/programs/nbody.py` with argv `500000` (the correctness
probe uses `200`). spectralnorm and nqueens are under
`verify/perf/workloads/`. Pins: nbody `91bd8123431e6b5f`, spectralnorm
`b5285660a99dcc6a`, nqueens `9572161e060dce10`.

`--emit-llvm` writes the IR to `-o`. The first two `pyc_rt_call`s of
a function are still the warmup. The third is the first native call.

Leave `test_runpy.log` untracked. A baseline refresh is
`make -C verify accept` after `make -C verify verify`, and it needs
its own commit. Adding cases without accept prints `BASELINE IS
BEHIND` and exits 0.
