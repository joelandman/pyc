# Float-fusion wiring — scope (2026-12-31)

**Status: SCOPE / PROPOSAL — superseded by implementation.** Stage A+B
landed 2027-01-02 (`d42964a`): design `notes/float-fusion-c-design.md`,
results + the +96B root cause `notes/float-fusion-stage-b-results.md`. The
original scope text follows. This scopes the compiler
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

**Resolved by `notes/float64-accumulator-verify.md`: the value-read primitive
already exists — do NOT add `pyc_rt_float_at`.** The gated direct read is the
composition of two existing runtime helpers, which *are* the probe's (c) design:

- `pyc_rt_list_get` (support.cpp:2374): exact-list + bounds check → direct
  `PyList_GET_ITEM` (no protocol call); subclass/negative/out-of-range is a miss
  (rc=0) → codegen runs the `PyObject_GetItem` protocol.
- `pyc_rt_unbox_float` (support.cpp:2349): `PyFloat_CheckExact` → direct
  `PyFloat_AS_DOUBLE`; non-exact → 0 (deopt edge).

`ListGet` + `FloatUnbox` are IR ops with fast/deopt edges, so the I2-required
gated read + boxed fallback is expressible by composing them.

**The one new piece the verify surfaced — an i64-keyed list-get.** `ListGet`
takes a *boxed* key and `pyc_rt_list_get` requires `PyLong_CheckExact(key)`;
there is no i64-keyed variant. The fusion's loop variable `k` is an i64 SSA
value, so subscripting would `IntBox` it (a `PyLong_FromLongLong` allocation)
*every iteration* — ~N³ = 10⁹ times for the pin, a cost the probe's raw-C-index
(c) does not pay and which would pull realized (c) below its 10× ceiling. To
approach the ceiling, add a small helper, e.g.

```
int pyc_rt_list_get_i64(PyObject* obj, Py_ssize_t idx, PyObject** out);
// same exact-list + bounds check as pyc_rt_list_get, but takes the raw index
// (no PyLong key); returns 1 + *out on hit, 0 on miss (caller falls back).
```

squarely within I2 (the check + boxed-miss fallback are unchanged). Shape
(plain helper vs IR op with a fallback edge, mirroring `RangeGuard`) is a
implementation detail; the helper is the lower-risk first cut.

### 3. `compiler/src/codegen.cpp` — lower the float load + accumulator

Emit the fast-load op/helper call, the scalar-double accumulator arithmetic
(`fadd double`), and the fallback branch. **Resolved by
`notes/float64-accumulator-verify.md`: no codegen change is needed for the
accumulator.** `Float64` is a first-class IR type (`ir.hpp:29`); the accumulator
is an SSA value carried by the *same* type-generic `Phi` op the i64 fusion uses
(`codegen.cpp:1613` switches `Float64→"double"`), and `FloatAdd/Sub/Mul` already
emit `fadd/fsub/fmul` (`codegen.cpp:1809`). Measured on the current compiler:
the i64 fusion emits a loop-carried `phi i64` + `sadd.with.overflow` accumulator,
and a float program emits 27 `phi double` + `fadd/fmul/fdiv double` — so a
`Float64` loop accumulator emits `phi double` + `fadd double` with no new
mechanism. (codegen work remains only for the i64-keyed list-get, if added.)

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

1. ~~**Float64 accumulator local**~~ — **RESOLVED** by
   `notes/float64-accumulator-verify.md`: supported today (SSA value + the
   type-generic `Phi` op + `fadd`); no new mechanism. Not a blocker.
2. ~~**Primitive shape**~~ — **RESOLVED**: reuse `ListGet`+`FloatUnbox` for the
   value read (no `pyc_rt_float_at`); the new piece is an **i64-keyed
   list-get** (see risk 2b). Helper-vs-IR-op shape is an implementation detail.
2b. ~~**Per-element key boxing**~~ — **MEASURED 2026-12-31**:
   `notes/float-key-boxing-cost.md`. `ListGet` requires a boxed `PyLong` key;
   the i64 loop variable would be `IntBox`ed every iteration (~10⁹ PyLong allocs
   at the pin). Probe decomposition at N=1000: key-boxing costs **2.30×** (e vs
   f), the residual list+refcount **2.01×** (f vs c), total access overhead
   **4.63×** (e vs c). The i64-keyed list-get (scope §2) recovers the 2.30×;
   pyc-style access lands at ~5.14× (vs the 10.35× raw ceiling), so realized (c)
   sits between 2.23× (boxed key) and 5.14× (i64 key), below the 10× ceiling but
   far above today's matmul cell. Helper is worth building.
3. **Gate conservatism** — the syntactic element gate must not fuse shapes
   whose fallback is untested; keep it to the matmul shape first.
4. **Policy engagement** — the win's size under default vs H2 (the inner sum
   is called many times, so warmup arming governs default).
5. **Realized-vs-ceiling gap** — pyc's guards/dispatch (and now the key-boxing
   cost, risk 2b) will eat into the probe's 10×/40×; measure early with a
   minimal (c) before investing in (d).
6. **Lowering composition (the real remaining risk)** — the verify covered
   *expressibility*; the item-2 work is the gate + `build_float_sumcomp`
   lowering + boxed fallback + dominance/ownership of the new blocks. That is
   where bugs would live, not in IR/codegen capability.

## Staging

1. ~~Verify the Float64-local question~~ — **DONE 2026-12-31**:
   `notes/float64-accumulator-verify.md`. Answer: supported today, no new
   mechanism; surfaced the i64-keyed-list-get need (risk 2b). The main unknown
   gating the (c) estimate is cleared.
2. Land (c): gate + builder + i64-keyed list-get + fallback, gated on the full
   correctness battery, measured on matmul. *(Needs approval — not started.)*
3. Measure realized gain; decide whether (d)'s 3.8× is worth a separate
   project.
4. (d), if greenlit, scoped and built on its own.

## Out of scope

- The native matrix/array type (`notes/future-matrix-datatype.md`) — violates
  I2/I5/I7/I8; do not pursue without an Architect decision.
- Unboxed list/tile layouts — closed in
  `rebuild/FUSION_RUNTIME_FINDING.md` §"Closed".