# C18 — float object identity across the box boundary

Ticket: float candidate slots must preserve CPython object identity when a
float local is read in object position (`is`, `is not`, `id()`), and the
compiler must warn when it sees `is`/`is not`/`id()` on a float candidate.

## The divergence (measured on 43728ec, 3-call native path)

A float candidate slot stores its value as a machine double (`.v`) for fast
arithmetic and materialises a `PyFloat` only in object position. The state
machine per slot (codegen.cpp `emit_entry_prelude`):

    .s = 0  unbound        (.v unread, .b null)
    .s = 1  machine double (.v valid; .b null or stale)
    .s = 2  boxed object   (.b is the value, incref'd, identity preserved)
    .d = 1  frame slot stale (`.v` changed since the last publish)

`emit_float_load_boxed` (object-position read):
  * state 1 -> `PyFloat_FromDouble(.v)`: a NEW object on EVERY read.
  * state 2 -> `Py_INCREF(.b)`: the same object every read.

`y = x` (both float locals) lowers through `try_store_float` ->
`emit_float_load_val` -> a DOUBLE copy: y gets x's value, not x's object.

Baseline matrix (`/tmp/opencode/c18/base_matrix.py`, oracle vs pyc):

    self_is     (x is x, x NOT a candidate)   True  / True   ok (object local)
    dbl         (y=x; z=x; x=x*1.0; y is z)   True  / False  DIVERGE
    pre_rebind  (y=x; y is x; x=x*1.0)        True  / False  DIVERGE
    copy_chain  (y=x; z=y; z is x, no cand)   True  / True   ok (object locals)
    arith_then  (y=x; x=x*1.0; y is x)        False / False  ok (coincidence)
    none_cmp    (x is None on candidate)      False / False  ok

So the two intra-invocation divergences are `dbl` and `pre_rebind`. Both need
`y = x` to bind y to x's OBJECT (CPython copies the reference, not the value),
and both need an object read of a state-1 slot to return a STABLE object.

## Design

Two coordinated changes; hot fadd/fsub/fmul on doubles is untouched.

### Part A — stable object read (codegen.cpp `emit_float_load_boxed`)

The frame slot (`localsplus[slot]`) is already the object position: publish
(`emit_publish_float_locals`) boxes a dirty `.v` into it at every observation
point, `.d` tracks its staleness, and CPython releases localsplus on frame exit
(verified: `leak_objlocal.py` delta 0 over 40k calls). So the state-1 object
read becomes: publish THIS slot if `.d`=1 (box `.v` -> frame slot, `.d`=0),
then `pyc_rt_load_local` the frame slot. The returned object is owned, exactly
like the old `PyFloat_FromDouble` result, so every caller's release is unchanged.

Invariant that makes this safe: state 1 + `.d`=0 implies a non-null frame slot.
Every path that reaches state 1 with `.d`=0 also writes the frame slot —
param init (`store_back` -> `emit_float_store_boxed`), `emit_float_store_boxed`
asf, and publish. A double store always sets `.d`=1, so a stale frame slot is
never read without publishing first. State 0 still raises UnboundLocalError
(`emit_unbound` already publishes before raising).

### Part B — object-copy assignment (lower.cpp `can_store_float`)

`y = x` with x a float local must copy the object. `can_store_float` returns
false for a bare float-local Name RHS, so the store falls through to the
generic object path: `lower_expr(x)` -> `Op::LoadLocal` (Part A read of x) ->
`store_name(y, obj)` -> `Op::StoreLocal` -> `emit_float_store_boxed`. y's frame
slot then holds x's object and `.d`=0, so a later `y is x` / `y is z` compares
the same object. ConstFloat RHS keeps the double store (const-literal identity
is a documented residual). Chained `y = z = x` already takes the generic path
and binds every target to the one object.

### Why not cache in `.b`

`.b` is the state-2 "current value" reference and is NOT released on frame exit
(P2b drops it by hand for never-restored params). Caching every float object
read in `.b` would leak one ref per read. The frame slot is refcounted AND
released by CPython's frame teardown, and it is the storage the GC already
traverses for the frame — so the cached box is refcounted and GC-safe without
a second entry in the slot.

## Soundness checks (measured)

* **No frame-slot leak.** `leak_objlocal.py`: 20k calls each storing/reassigning
  an object local, refcount delta 0 on oracle and pyc — `pyc_rt_frame_local_set`
  XCLOSEs the old slot and CPython releases localsplus on frame exit, so a
  published box is freed exactly like any object local.
* **Floats are not GC-tracked** (`gc.is_tracked(2.5)` is False), so a cached box
  cannot enter a cycle; refcounting is the load-bearing mechanism, and the frame
  slot supplies it.
* **Invariant** state 1 + `.d`=0 ⇒ non-null frame slot: every path into that
  state (param init `store_back`, `emit_float_store_boxed` asf, publish) writes
  the frame slot and clears `.d`; a double store always sets `.d`=1, so a stale
  slot is never read without publishing first. State 0 still raises
  UnboundLocalError (`emit_unbound` publishes before raising).

## Baseline and post-fix (3-call native, oracle = ground truth)

`/tmp/opencode/c18/base_matrix.py`, oracle vs pyc:

| shape | oracle (before) | pyc (before) | pyc (after) |
|---|---|---|---|
| `x is x` (x not candidate) | True | True | True |
| `dbl` y=x; z=x; x=x*1.0; y is z | True | **False** | True |
| `pre_rebind` y=x; y is x; x=x*1.0 | True | **False** | True |
| `copy_chain` (no candidate) | True | True | True |
| `arith_then` y=x; x=x*1.0; y is x | False | False | False |
| `x is None` on candidate | False | False | False |

`c18_ident.py` adds `self_is` (candidate), `copy_chain` (candidates),
`rebind_after_copy` (False — y keeps the old object), `loop_ident`, and the
cross-boundary residual `f(a) is a` (True; documented residual, unchanged).
All match the oracle.

## Gates (this branch, shared host, load ~5 noted with timings)

* obs_* suite: 5/5 byte-identical (obs_locals, obs_getframe, obs_unbound,
  obs_tracer, obs_traceback).
* `make -C verify fast`: 914/914 pass (912 byte-identical; 2 STDERR_DIFFERS
  flagged no-impactful by the harness).
* s_float bar, base vs c18 under one load window (4 runs): c18/base =
  0.9946, 0.9981, 1.0026, 0.9974 — centered ~0.998, i.e. no regression. The
  absolute pyc-vs-oracle ratio swings 1.66–1.74x with load (base itself hit
  1.74x); the published 1.675x bar was measured under the same shared load.
  The hot loop reads `.v` via `emit_float_load` and never reaches
  `emit_float_load_boxed`, so Part A is off the hot path.
* nbody -O2 compile: 48.84 s (gate <= 180 s; P2c was 49.5 s).
* P2d mon_line: 12018/12018 settrace and monitoring events, exact.
* TRACING mon_events: c18 output byte-identical to base (the 38-vs-40 oracle
  delta is pre-existing on base, not introduced here).

## Warning

`is` / `is not` / `id()` over a float candidate emits a Warning-severity
diagnostic (never an Error; compilation succeeds) naming the correctness and
performance implications, rendered to stderr on success and failure.
`is None` / `is not None` is the None-check idiom and never warns. Detection is
name-level: a bare Name in the float-candidate set, so a call/attribute/constant
operand is unseen (documented limitation).

Known noise source, resolved: the compiler lowers a `for`-loop body more than
once (loop specialization), so an `is` inside a `for` warned once per lowering.
This is a FIXED 3x, not size-dependent — `range(5)`, `range(1000)` and
`range(1000000)` each warned exactly 3x (`warn_scale.py`), so there is no
per-iteration explosion. The renderer now collapses identical
(file, line, col, message) warnings to one (`pyc_lower_main.cpp`), so a line
warns once however many times its body is lowered.

Corpus warning noise: **0 warnings across all 1160 corpus programs**
(`verify/corpus/{language,boundary,concurrency,programs}` = 1044, plus
`{realapp,stress,known-gaps}` = 116; counted by compiling each with
`--emit-llvm`). Float `is`/`id()` is essentially absent from the corpus
(`is None` is excluded by design), so the warning is silent on the suite and
the dedup changes no corpus output.

Warning/error interaction: the render loop in `lower_envelope` runs before
the `if (!ok)` early return, so warnings reach stderr on the failure path
too (parse failures return before lowering, where no C18 warning exists).
The two `STDERR_DIFFERS` in `make -C verify fast` are the pre-existing
volatile-text collapses (harness_tmpdir 12, heap_address 1), flagged
no-impactful by the harness -- not C18 warning output (corpus is 0-warning).