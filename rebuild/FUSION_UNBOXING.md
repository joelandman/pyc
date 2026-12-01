# Fusion unboxing — design (plan question A)

> **2026-11-30:** the pure index (and i64-constant) shape is implemented
> and is faster than CPython. Once-called `sum(i for i in range(2e7))`
> at `-O2` is 0.63–0.66s versus 1.19s, and that function skips warmup.
> The matmul element is `A[i][k]*B[k][j]`, which is not an i64 expression,
> so that `<sumcomp>` stays boxed and stays behind warmup. The boxed body
> was 3.86s versus 1.21s. Unboxing only the index, with the product still
> boxed, was slower still (N=40, forty repetitions, pyc 2.78–2.95s versus
> CPython 0.28–0.31s) and was reverted. See `FUSION_RUNTIME_FINDING.md`.

**Status:** design only. Not implemented. Touching `lower.cpp` here is a
correct-risky, separate effort (STATUS.md 2026-11-18); the architect drafts,
the SWE-compiler implements, and every claim is measured before it is stated.

## The measured gap

`sum(<single-clause genexpr>)` (the matmul shape `sum(A[i][k] * B[k][j]
for k in range(N))`) is natively fused by
`try_lower_fused_genexp` -> `lower_genexp_sum` (`lower.cpp:6729`). Fusion was
re-enabled 2026-11-18 after a disable-era regression; two fixes (read-capture
deref snapshot at `<sumcomp>` entry, loop var `k` a plain local unless a
nested lambda captures it) brought it from a 0.967x regression to ~1.0x.

Current number on marvin (64c, fusion **enabled**, `-O2`, from the
2026-11-22 full-set baseline): `matmul` **1.14x**. The loop-only sibling that
takes the same captures as parameters and unboxes its `for k in range(N)` to a
native int runs **~1.18x** (STATUS.md). The residual 0.04-0.18x is that the
synthetic `<sumcomp>` iterator loop **cannot unbox `k`**: it drains via
`PyObject_GetIter` + boxed `IterNext` and binds `k` with boxed `store_target`,
so every step allocates a `PyLong` for `k` and the accumulator does a boxed
`PyNumber_Add`.

Hypothesis to test before coding: the per-step `PyLong` allocation for `k`
(and the boxed add) is the dominant residual cost. If the flamegraph/trace
cannot isolate it (the trace is blind to native hot loops, STATUS.md), the
hypothesis stands only as a hypothesis and the speedup delta is the only
evidence. Tested 2026-11-30 and rejected: the `PyLong` for `k` was not the
residual. See "Rejected" below.

## The change

When `lower_genexp_sum` can *see* that the genexpr iterates a builtin
`range(...)` whose bounds fit i64, drive the synthetic loop's iteration through
the **native range path** instead of the generic `IterNext` drain, reusing
`is_native_range_for` / `lower_for_range` / `emit_for_range_loop` rather than
writing a second loop shape:

1. At the point `lower_genexp_sum` currently does
   `lower_expr(*g.iter)`, ask `is_native_range_for`-style: is `g.iter` a
   `range(...)` Call with 1-3 non-star int args, target typed by `int_locals`?
   If no, take the existing boxed `IterNext` path (unchanged) — the fallback
   must stay correct for `range` rebound, non-int bounds, multi-arg ranges that
   overflow, and every non-range iterable.
2. Emit the `RangeGuard` + native/boxed cond-branch + native counter that
   `lower_for_range` already emits, then reuse `emit_for_range_loop` for the
   shared head/body/done structure. The synthetic `k` becomes the loop's i64
   target (or a tagged slot), which is the measured win.
3. The accumulator `.acc` stays boxed for now (its elt comes from a boxed
   subscript chain); unboxing it is a later slice, not this one.

## I2 guards (must not be silently skipped)

- **Range guard.** Whether `range` is the builtin is not statically decidable
  (the name can be rebound, including between two runs of the same loop). A
  `RangeGuard` that fails routes the loop to the boxed path. An unguarded
  native lowering of this is exactly the silent wrong answer CHARTER I1 forbids
  (UNBOXING.md "the `range` obligation").
- **Overflow deopt.** `range` bounds that do not fit i64 deopt to the boxed
  clone and continue the **same** iterator (restarting `range()` is a silent
  extra trip). `i64` increments stay `sadd.with.overflow` unless `c+1` fits is
  proven — do not `nsw` without a fit proof (UB / silent wrap for large `n`).
- **Borrowed iterator.** `.0` is BORROWED, owned by the outer frame
  (defect-1 fix). The native head must not claim ownership or `emit_decref` it
  on the done path — that was the `sum(x for x in range(1000))` segfault.
- **Nested `sum`.** `in_fused_loop_` still forces the real-generator fallback
  for a `sum` nested inside an outer fused-sum loop (a synthetic function
  cannot be created inside the outer loop's unwind pads without a dominator
  violation).

## Correctness net (DONE WHEN)

- `verify/corpus/language/int_stress.py` still byte-identical (the unboxing
  net any int work must keep passing).
- `verify/corpus/language/` fusion corpus (`genexpr_fusion_builtin` /
  `_scoping` / `_object_semantics`) byte-identical.
- `matmul` matches the oracle at N=40/200/300 (and the `sum(...,start)` /
  step / nested-sum edge suite the current dispatch already gates on).
- `sum(x for x in range(1000))` and `range(0, 2**63)` do not segfault or wrap
  (the two borrow/overflow crashers).
- `make verify fast` still green (`--fail-on-silent-wrong`) — this is the gate
  that would catch a silent regression.

## Rejected (2026-12-01): tiles, vector unboxing, unboxed array layout

Do not pursue these for the matmul element, or for a similar numeric loop
over Python lists:

- Unbox a vector or a tile at a time by inspecting loop indices and the side
  effects of the element computation.
- Represent a list-of-lists (or any other 2D Python array) as an unboxed
  array, or as tiles of unboxed arrays.

That work is larger than the gap, and the partial version that was built was
slower and wrong. The old recommendation in this file — a native counter for
`k`, accumulator stays boxed — is that partial version. Do not implement it.

Measured, `-O2`, checksum `135031160.000000` both sides. Once-called bytecode
and the native boxed `<sumcomp>` each sat within the noise of CPython on one
N=40 matmul (~7ms). Unboxing only `k`, then boxing it again for
`__getitem__`, with the float product still boxed: forty repetitions, pyc
2.78–2.95s, CPython 0.28–0.31s. The listcomp form of that lowering raised
`UnboundLocalError` on `j` once the enclosing function left warmup. Reverted.

What the numbers support:

- A value that never becomes an object can win. That is the landed i64
  `sum(i for i in range(...))`: 0.63–0.66s versus CPython 1.19s at
  N=20_000_000. It is not a tile, and it does not apply to a subscript product.
- Unboxing a value only to hand it to an operation that still requires a
  `PyObject` adds work. The 10× result above is that case.
- A Python list has identity, and each element is its own object. Storing the
  list as an unboxed tile changes `type` and element identity (I2).
- A sound tile still needs a guard (exact `list`, exact `float`, no aliased
  store into the tile, left-to-right `sum`) and a boxed fallback. A vector
  reduction that reassociates the sum changes the last bits of a float sum.

A scalar `double` accumulator over a list of exact floats was not measured.
It is not a reason to build the tile or the layout. Do not start it, or
reopen this section, unless a new measurement was asked for. Detail:
`next_steps.md`, `FUSION_RUNTIME_FINDING.md`.
