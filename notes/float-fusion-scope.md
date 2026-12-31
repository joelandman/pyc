# Float-fusion wiring — scope (2026-12-31)

**Status: SCOPE / PROPOSAL. Nothing implemented.** This scopes the compiler
wiring that would turn the probe's measured headroom
(`notes/float-acc-probe-results.md`: (c) 10× , (d) 40× at the pin) into real
pyc codegen. Target **(c) first, then (d)** — they are different-sized changes
and (d) may not be worth it depending on what pyc realizes of (c).

The native matrix/array *type* is explicitly out of scope here — that is the
I2-breaking route recorded in `notes/future-matrix-datatype.md`. Everything
below stays **within I2**: the lists stay boxed; we change the *access
pattern* and the *accumulator*, with a boxed fallback that restores CPython
semantics.

## The template: the landed i64 fusion

The float work is a sibling of the i64 range-sum fusion
(`compiler/src/lower.cpp`). The existing pieces:

- `try_lower_fused_genexp` (lower.cpp:10557) — the entry gate. Single-clause
  non-async `sum(<genexpr>)`, callee name `sum`, not nested in an outer fused
  loop, no local/cell/class-body `sum`. Then a **runtime identity check**
  (`pyc_rt_is_builtin_sum`) branches `sum.fuse` (native) vs `sum.slow`
  (ordinary genexpr + call).
- `lower_genexp_sum` (lower.cpp:11251) — capture analysis (read-only captures
  `snap`'d to plain value locals; loop var gets a cell only if a nested lambda
  captures it), then dispatches on `sum_range_i64_elt`.
- `sum_range_i64_elt` (lower.cpp:10870) — the **shape gate**: one generator, no
  `if`s, target is a Name, iter is `range(...)` (1–3 args), and the element is
  **the loop name or an i64 constant**. The matmul element `A[i][k]*B[k][j]`
  (a product of subscripts) fails this gate — that is the gap.
- `build_i64_sumcomp` (lower.cpp:10906) — the native `<sumcomp>`: `RangeGuard`
  → native i64-accumulator loop, with a **boxed-drain fallback** (guard fail or
  overflow → `PyObject_GetIter` + `PyNumber_Add` from the next index). Sets
  `Function::direct_native` so a once-called function runs native on call 1.

The float fusion reuses the skeleton (gate → dispatch → synthetic `<sumcomp>`
→ fallback → `direct_native`) and replaces the i64-specific parts.

## Goal (c): scalar-double accumulator + direct float reads

**The change, by layer (all three are lock files — one writer each):**

### 1. `lower.cpp` — a float element gate + a float sumcomp builder

- **`sum_range_float_elt`** (sibling of `sum_range_i64_elt`): same single-
  clause / no-`if` / `range(...)` shape, but the element is an **arithmetic
  expression over subscripts** (first cut: a `BinOp` `*`/`+`/`-` whose leaves
  are `Subscript`s or float constants). The gate is **syntactic and
  conservative** — Python is dynamically typed, so the compiler cannot prove
  the operands are floats at lowering time. Correctness comes from the runtime
  checks + fallback below, not from the gate.
- **`build_float_sumcomp`** (sibling of `build_i64_sumcomp`): a synthetic
  `<sumcomp>` with a **scalar-double accumulator** (`.accf`), a per-element
  **fast float load** (below), and a **boxed fallback**: if any fast load fails
  its exact-type/bounds check, drain the rest via the ordinary boxed path
  (`PyNumber_Multiply`/`PyNumber_Add`), exactly as the i64 builder's guard-fail
  arm does. Reuse the capture/`snap` machinery from `lower_genexp_sum` (the
  matmul element captures `i`, `j`, `A`, `B`, `N`).
- **Dispatch** in `lower_genexp_sum`: `use_float = sum_range_float_elt(...)` →
  `build_float_sumcomp`, alongside the existing `use_i64` branch.
- **`direct_native`** on the float `<sumcomp>` and its builder, as i64 does.

### 2. `compiler/src/rt/support.cpp` — the fast-access primitive

A runtime helper (LTO-inlined into generated code, since the runtime is
LTO-inlined) doing the gated direct read, e.g.

```
bool pyc_rt_float_at(PyObject* obj, Py_ssize_t idx, double* out);
// exact-list check + bounds check + exact-float check on obj[idx];
// on success writes ((PyFloatObject*)item)->ob_fval to *out and returns true;
// on any failure returns false (caller takes the boxed fallback).
```

Shape is TBD: this could be a plain helper, or a new IR op with a
success/failure edge (mirroring `RangeGuard`'s native/boxed branch) so codegen
can emit the branch. **Open question:** whether to add an IR op or call the
helper — decide at implementation; the helper is the lower-risk first cut.

### 3. `compiler/src/codegen.cpp` — lower the float load + accumulator

Emit the fast-load op/helper call, the scalar-double accumulator arithmetic
(`add double`), and the fallback branch. **Open question:** confirm the IR has
a scalar-`double` (Float64) *local* type for `.accf` — P2h-ii added float-param
typing ('d' direct machinery), but a scalar-double accumulator local may need
to be added or confirmed. This is the main unknown; verify before estimating.

## Goal (d): loop restructure — a different, harder mechanism

(d) is **not** an extension of the genexp fusion. The probe's (d) reorders the
comprehension nest from `for i: for j: sum_k(...)` to
`for i: row=[0]*N; for k: for j: row[j] += A[i][k]*B[k][j]` — a
**multi-accumulator** fusion (N sums advanced together) that preserves each
output's per-`j` k-ascending summation order (hence bit-identical).

Realizing this in the compiler means recognizing the nested-comprehension +
inner-sum pattern and emitting a restructured nest — closer to a
"comprehension-nest optimizer" than to `try_lower_fused_genexp`. It is a
**separate, larger project** with its own risks (pattern recognition must be
conservative; general nested comprehensions; semantics preservation). Scope it
**after** (c) is measured, and only if (c)'s realized gain leaves the
restructure's 3.8× on the table worth chasing. Do not bundle (d) into (c).

## Correctness requirements (non-negotiable)

- **I2 / boxed fallback.** Every fast path must have a runtime-check-gated
  fallback that restores CPython semantics ("unboxing must be guarded by a
  proof or a runtime check that restores the boxed path"). The probe's
  always-succeeding checks do **not** model this; the real codegen must, and
  the fallback must be tested (non-float elements, subclassed list/float,
  mutation-during-iteration).
- **stdout identity** to the oracle on every workload (the 919-case gate and
  the corpus enforce this).
- **I1:** any shape the gate cannot prove is an ordinary call (never a wrong
  value). The gate stays conservative.
- **No regression** of the i64 fusion or the `sum_range_i64_elt` path.

## Measurement plan

- **Correctness gates:** `make -C verify fast` (919), language corpus (add I2
  cases: float/subclass/mutation fallbacks), canary stdout identity, H1/H2
  sanity.
- **Performance:** instruction counts (the layout-invariant primary metric) +
  wall on the **matmul** workload (oracle / default / H2) and the s_float /
  s_callint canaries. Compare against the pre-change matmul H2 cell (0.69×)
  and the probe ceiling ((c) 10×, (d) 40×).
- **Engagement:** test under both default (post-warmup arming) and H2
  (`direct_native` from birth); the inner sumcomp is called N² times, so the
  once-called `direct_native` shortcut is not the engagement path here —
  warmup arming is. Confirm which policy the win shows under.
- Record per the usual protocol (min-of-N, interleaved, `perf_event_paranoid`
  restored after).

## Risks / open questions

1. **Float64 accumulator local** — does the IR/codegen support a scalar-double
   local, or must it be added? (Main unknown; verify first.)
2. **Primitive shape** — runtime helper vs new IR op with a fallback edge.
3. **Gate conservatism** — the syntactic element gate must not fuse shapes
   whose fallback is untested; keep it to the matmul shape first.
4. **Policy engagement** — the win's size under default vs H2 (the inner sum
   is called many times, so warmup arming governs default).
5. **Realized-vs-ceiling gap** — pyc's guards/dispatch will eat into the
   probe's 10×/40×; measure early with a minimal (c) before investing in (d).

## Staging

1. Verify the Float64-local question (read codegen/IR; smallest possible
   experiment).
2. Land (c): gate + builder + primitive + fallback, gated on the full
   correctness battery, measured on matmul.
3. Measure realized gain; decide whether (d)'s 3.8× is worth a separate
   project.
4. (d), if greenlit, scoped and built on its own.

## Out of scope

- The native matrix/array type (`notes/future-matrix-datatype.md`) — violates
  I2/I5/I7/I8; do not pursue without an Architect decision.
- Unboxed list/tile layouts — closed in
  `rebuild/FUSION_RUNTIME_FINDING.md` §"Closed".