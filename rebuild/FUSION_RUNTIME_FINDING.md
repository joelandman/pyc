# Fusion at runtime — measured finding

**Date:** 2026-11-29
**Status:** resolved 2026-11-30 for one shape. `sum(i for i in range(...))`
and `sum(<i64 const> for name in range(...))` with no filter run an i64
accumulator, and that function skips warmup. Once-called
`sum(i for i in range(20_000_000))` at `-O2` is 0.63–0.66s versus CPython
1.19s (result `199999990000000` on both). The boxed `<sumcomp>` is still
behind warmup: forcing it on was 3.86s versus 1.21s. Matmul's element is
a product of subscripts, so it is not this shape and still warms up.
Unboxing only `k` (the float product stayed boxed) was measured on
2026-11-30 and reverted: N=40, `-O2`, forty repetitions of a named `dot`
after warmup, checksum `135031160.000000`, pyc 2.78–2.95s versus CPython
0.28–0.31s. The listcomp form of that lowering also raised
`UnboundLocalError` on `j` once the enclosing function left warmup.
Vector or tile unboxing, and an unboxed layout for those lists, is
rejected (2026-12-01; the decision is the section "Closed" below). A
`sum` that is not the builtin is not fused.
**Rule:** I9 (a claim is measured, or it is not made). Every statement below is
measured. I2 (no divergence from CPython) is respected throughout — the
finding is a perf statement only.

## The question

Does the `sum(<single-clause genexpr>)` fusion (`try_lower_fused_genexp` →
`lower_genexp_sum`, `lower.cpp:6729`) actually run at runtime for the matmul
shape `sum(A[i][k] * B[k][j] for k in range(N))`? i.e. does the native
`<sumcomp>` accumulator loop ever execute, or does CPython's `sum` builtin
drain the genexpr?

## Measured answer

**The native `<sumcomp>` is compiled and linked in, but it is dead at
runtime.** Its creation site and call site in the compiled function are never
taken; the genexpr runs as a real CPython generator object and is drained by
the CPython `sum` builtin (`C:sum`). The fusion **does not fire at runtime.**

Three shapes were exercised: `sum(i for i in range(n))` (smallest), the
matmul-core inner sum, and `sum(sum(r) for r in C)` (checksum). All three
behave identically.

## Evidence (four independent methods)

1. **Native-sumcomp entry probe.** Instrumented `pyc_rt_call`
   (`support.cpp:1661`) to print the callable's type/qualname on every call,
   and `pyc_rt_make_function` to capture the address of the object it builds
   for `"<sumcomp>"`. For `sum(i for i in range(6))` exactly **two** calls go
   through `pyc_rt_call`:
   - `type=function qn=f` (the native outer function)
   - `type=builtin_function_or_method qn=? nargs=1` (the `C:sum` builtin)
   The `<sumcomp>` (a `function`/PyFunction, qualname `<sumcomp>`) is **never**
   passed to `pyc_rt_call`. The `[MAKESUMCOMP]` address-capture probe never
   fired.

2. **`make_function` name probe.** With the same instrumentation,
   `pyc_rt_make_function` was called **exactly once** for the whole program,
   for `name=f` only. `make_function("<sumcomp>")` never executes at runtime.
   The genexpr is therefore a **real CPython genobject** (created by
   CPython's generator machinery, not by `pyc_rt_make_function`).

3. **Trace (trace.cpp).** Zero `<sumcomp>` frames ever appear. `C:sum` is one
   long ccall whose temporal span encloses **every** `<genexpr>` `NEXT` slice
   (e.g. smallsum: `C:sum` dur 17.37 at ts 102–119 wraps all five `<genexpr>`
   `NEXT`s at ts 105–116). That is the signature of CPython's builtin running
   the geniterator inside its own C stack — not a native `<sumcomp>` loop.

4. **Perf: fusion enabled vs disabled is identical.** Disabled the fusion gate
   (`try_lower_fused_genexp` returns `{}`, verified zero `<sumcomp>` in the
   IR) and re-measured. `sum(int genexpr)` at N=80M: 4.26s both ways.
   matmul.py: enabled median ≈2.55–2.57s, disabled median ≈2.55s — within noise
   across interleaved runs. If the native `<sumcomp>` were doing the sum,
   disabling it would cost a measurable amount (the 2026-11-18 disable showed
   a 0.967x regression). It does not. The native loop has zero measurable
   effect.

## Reconciliation (IR vs. runtime)

The LLVM IR of `f` (`pyc --emit-llvm`) is straight-line. It loads `range`,
calls it, `PyObject_GetIter`, `pyc_rt_make_function(<sumcomp>)`, and
`pyc_rt_call`. There is no guard inside that body that skips the call.

What runs on the first call is not that body. `f` adopts CPython's code
object, and `pyc_rt_make_function` leaves the standard vectorcall in place
for `kWarmupCalls` (2). `pyc_warmup_dispatch` (`support.cpp`) installs the
native trampoline only on the call that observes the counter already at 2,
and only when the call arrives through `pyc_rt_call`. A function invoked
once from native module code therefore executes its bytecode in ceval for
that entire call: `LOAD_GLOBAL sum`, a real `<genexpr>`, `C:sum`. The
native `make_function` site sits in a function the process never enters.
Every perf workload is a fresh process whose `main()` is called once, so
the timed run is that ceval path. Disabling fusion cannot change its time.

Confirmed with a `sys.monitoring` probe (`sum(i for i in range(4))` inside
`f`): calls 1 and 2 are `f.<locals>.<genexpr>` plus builtin `sum`; calls 3
and 4 are `<sumcomp>` then `__pyc_eval__` (the eval stub enters the native
loop). Output matches the oracle on both paths only when `sum` is the
builtin.

## What forcing the native path does

Installing the trampoline at creation makes call 1 take `<sumcomp>`.
Measured `-O2`, `sum(i for i in range(20_000_000))` called once:

| side | time |
|---|---|
| pyc, native `<sumcomp>` | 3.86s |
| sysroot CPython | 1.21s |

The accumulator still boxes every index (`IterNext` + `PyNumber_Add`).
That is slower than CPython's own genexp, so that boxed body does not
skip warmup.

## i64 range sum (2026-11-30)

`sum_range_i64_elt` takes only a one-clause, unfiltered `range` of 1–3
arguments whose element is the loop name or an i64 constant. The
accumulator is an i64 phi. `IntAddOvf` does not use `nsw`. On overflow
the total so far is boxed and `range(next, stop, step)` finishes with
`PyNumber_Add`, so the sum does not wrap and does not restart. A range
that does not fit, or a zero step, calls `range` in the enclosing frame.

`Function::direct_native` is set on that `<sumcomp>` and on the function
that builds it. `pyc_rt_make_function` then installs the trampoline at
creation. Other functions keep `kWarmupCalls`.

Measured `-O2`, N=20_000_000, three runs, result `199999990000000`:

| side | time |
|---|---|
| pyc, once-called, i64 body | 0.634s, 0.658s, 0.635s |
| pyc, third call, same body | 0.635s, 0.630s, 0.630s |
| sysroot CPython, same program | 1.186s–1.199s |

`verify/corpus/language/genexpr_fusion_guard.py` covers the third call,
a negative step, an empty range, a zero step (type and message, raised
in the caller), `range(2**62, 2**62+3)` (overflow deopt), a non-fitting
stop, and `sum(2**62 for _ in range(4))` (boxed element, not the i64
shape). The boxed element path was double-freeing the non-interned
power result; `store_name` already releases an owned value.

## Shadowed `sum` (I1, fixed with the guard)

The old gate fused on the name `sum`. After warmup the native body ignored
a local or a rebound global:

```
def sum(xs): return 99
def f(n): return sum(i for i in range(n))
```

Calls 1–2 returned 99; calls 3–4 returned 6. CPython returns 99 every
time. `try_lower_fused_genexp` now leaves a local, a cell, or a class-body
`sum` on the ordinary call, and a global `sum` is fused only when
`pyc_rt_is_builtin_sum` sees the current builtin. The iterable is evaluated
on the taken arm only. `verify/corpus/language/genexpr_fusion_guard.py`.

## What the matmul speedup was

The measured matmul speedup is the generic genexpr plus `C:sum` beating
CPython. It is present with fusion disabled, so it is not the fusion
lever. A plan that treated "the `<sumcomp>` loop cannot unbox `k`" as
the residual cost was describing a loop the matmul shape does not run.

## Closed

The i64 index and i64-constant shape landed. It does not call
`emit_for_range_loop`. Overflow boxes and continues the range from the
next index. `direct_native` is set only for that shape. Forcing the
boxed drain onto the trampoline was 3.86s versus CPython 1.21s and is
not the path.

Do not pursue these for the matmul element, or for a similar numeric
loop over Python lists:

- Unbox a vector or a tile by inspecting loop indices and the side
  effects of the element computation.
- Represent a list-of-lists as an unboxed array, or as tiles of unboxed
  arrays.
- Unbox only the index of a subscript product and box it again for
  `__getitem__`. That partial form was the ~10× loss above, and the
  listcomp form raised `UnboundLocalError` on `j` once the enclosing
  function left warmup. It was reverted.

A Python list has identity, and each element is its own object. Storing
the list as an unboxed tile changes `type` and element identity (I2).
A scalar `double` accumulator over a list of exact floats was not
measured. It is not a reason to build the tile or the layout. Do not
reopen this section unless a new measurement was asked for.
