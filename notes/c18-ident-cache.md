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