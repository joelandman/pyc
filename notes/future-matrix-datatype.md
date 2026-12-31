# Future investigation — a native array/matrix data type

**Status: FUTURE INVESTIGATION. Not approved, not scheduled, not specced.
Do not implement, prototype, or design without an explicit Architect decision
that acknowledges W1–W6 below.** This note records an idea and the reasons it
collides with the project's load-bearing invariants; it is not a proposal to
proceed.

**Date:** 2026-12-31
**Trigger:** the scalar-accumulator probe
(`experiments/float-acc-probe/`, 2026-12-31; results in
`notes/float-acc-probe-results.md`), which measured how much of matmul's cost
is boxed-list memory layout, and the November tiled/unboxed-layout discussion
it revived.
**Related:** `rebuild/FUSION_RUNTIME_FINDING.md` §"Closed" (the tiled /
unboxed-array directions it rejected on 2026-12-01).

## The idea

Introduce a new built-in **array/matrix type**: one object that owns the whole
matrix in contiguous storage (e.g. a flat buffer of C `double`s), with fast
internal access (direct index → element; no per-element `PyObject` boxing; no
list-of-lists pointer chase). Arithmetic would operate on the contiguous
buffer directly.

The motivation is the measured layout cost. The probe showed that reading
boxed list-of-lists floats — a pointer chase per element into *scattered* heap
float objects — is the dominant residual cost, and that a contiguous
representation removes it. A matrix type would make that representation
first-class and fast by construction. This is exactly what NumPy's `ndarray`
does, and why NumPy is fast.

## The honest case for it

- The probe quantifies the ceiling: contiguous/scalar access beats boxed-list
  traversal by a large margin. At the matmul pin (N=1000), the
  scalar-accumulator + direct-getter + loop-restructured form is **39.9×
  faster than CPython's boxed `sum()` on the C computation and 34.5× on the
  full-workload projection, bit-identical** (N=200 sanity: 78×). Probe:
  `experiments/float-acc-probe/`, log `probe-n1000-v2.log`.
- One object amortizes allocation and drops per-element refcounts.
- It is the *right* data structure for dense numeric linear algebra.

## Why it collides with the project's core decisions

This is the part that matters. The idea is not merely "risky" — it contradicts
several invariants and standing decisions. Each is cited to source.

### W1 — I2: no semantic divergence for performance (CHARTER §3)

> "No optimization may change an observable result. Unboxing must be guarded by
> a proof or a runtime check that restores the boxed path."

A new array/matrix type changes observable results: `type(x)` is the new type
(not `list`); `isinstance(x, list)` is False; equality, iteration, slicing,
`len`, and mutation semantics would all have to be defined, and any definition
that differs from CPython list semantics is a divergence. The fusion finding's
principle applies verbatim: *"A Python list has identity, and each element is
its own object. Storing the list as an unboxed tile changes `type` and element
identity (I2)."* A matrix type **is** an unboxed-array representation.

I2's second clause is the deeper problem: unboxing must "restore the boxed
path." A matrix type has **no boxed path to restore to** — it *is* the unboxed
representation, with no fallback to CPython list semantics. There is nothing to
restore, so the guard I2 requires cannot exist.

### W2 — I5: every test is differential against real CPython (CHARTER §3)

> "Each runs under both pyc and the pinned CPython binary, and the two are
> compared on stdout, stderr, and exit status."

The matrix type does not exist in the pinned CPython (the sysroot oracle). Any
workload or test using it **cannot run on the oracle side**, so it cannot be
differentially tested. The whole verification methodology — the 919-case gate,
the language corpus, the `Lib/test` metric (I6) — assumes the oracle is standard
CPython. A new type breaks that assumption for every case that touches it.

### W3 — I8: the compiler is version-parameterized; targets are data (CHARTER §3)

> "No CPython version is hardcoded anywhere in the compiler. A target is a
> resolved Python Target Description (version, ABI, sysroot, interpreter,
> generated AST schema) ... Supporting a new CPython release means adding a
> sysroot and regenerating a schema — **never editing the compiler**."

A target is *standard CPython*. A new built-in type requires one of two moves,
and both break this model:

- **Fork CPython** (add the type to the interpreter): the sysroot is no longer
  standard CPython; the I5 oracle is compromised; the target is no longer
  describable as a (version, ABI, sysroot, interpreter, schema) tuple.
- **Runtime injection** (register the type from the pyc runtime): the observable
  environment changes — `builtins` gains a type CPython does not have (I2).

Either way the target stops being "data" and becomes "data plus a pyc-specific
extension," which is precisely what I8 forbids.

### W4 — the Closed fusion decision (FUSION_RUNTIME_FINDING.md §"Closed")

The unboxed-array/tile direction was explicitly closed on 2026-12-01:

> "Do not pursue these for the matmul element, or for a similar numeric loop over
> Python lists: ... Represent a list-of-lists as an unboxed array, or as tiles
> of unboxed arrays. ... Do not reopen this section unless a new measurement was
> asked for."

A matrix type is that rejected direction reintroduced as a *new type* rather
than a list-layout change. The rejection reason (I2: `type`/identity) applies
equally. Reopening it requires the "new measurement" clause — which the probe
partially satisfies for the *access-pattern* route (below), not for the
*new-type* route.

### W5 — I7: deployment is a first-class feature; wheels (CHARTER §3)

Tier 1 exists so "C-extension wheels work" (NumPy, PyTorch). A pyc matrix type
would **not interoperate** with NumPy's `ndarray` (a different type). Numeric
code would face two incompatible matrix representations, and crossing between
them pays the exact boxing cost the type was meant to avoid.

### W6 — it makes pyc a dialect, not Python

The framing that prompted this note: *"this would extend python in an
incompatible and non-standard way."* That is the crux. pyc's value proposition
is "run **standard** Python at native speed, unchanged." A matrix type makes
pyc a **dialect**: code using it would not run on CPython, and CPython code
would not recognize the type. That is a different product with a different
correctness contract, and it would need its own charter.

## What the probe already shows — the within-I2 alternative

The scalar-accumulator probe (2026-12-31) demonstrates the *performance*
motivation is reachable **without a new type**: a scalar-double accumulator +
direct `ob_fval` reads + loop restructure, all on the existing boxed
list-of-lists, is **39.9× faster than CPython's boxed `sum()` on the C
computation at the matmul pin (N=1000) and 34.5× on the full-workload
projection, bit-identical** (I2 preserved; the boxed path is still there to
restore). The contiguous-layout win is real, but it does not *require* changing
the type — it requires changing the **access pattern**, which I2 permits.

A matrix type would only be necessary if one wanted to exceed what I2 allows —
to make the contiguous representation the *only* representation and accept the
divergence. That is a product decision, not a compiler optimization.

## Conditions for revisiting (not a plan)

Reconsider only if the project's identity changes — e.g., if pyc were re-scoped
as "a Python-derived dialect with its own runtime" rather than "standard Python
at native speed." Absent that, the within-I2 access-pattern route (the probe)
is the correct direction, and the matrix type stays closed alongside the
tiled/unboxed-layout rejection.

## Status

- Not approved. Not scheduled. Recorded for completeness.
- Do not implement, prototype, or spec without an explicit Architect decision
  acknowledging W1–W6.
- The within-I2 alternative (scalar accumulator + direct getter + restructure)
  is the sanctioned direction: `notes/float-acc-probe-results.md` (the
  measurement) and `notes/float-fusion-scope.md` (the compiler wiring).