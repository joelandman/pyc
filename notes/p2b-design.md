# P2b design notes — param unboxing (float candidates)

**Base:** `d2538f0` on `p2b-params`. **Ticket:** PERF_PLAN.md §P2b.
**Baseline (this branch, measured):** s_float ratio **0.918×** (pyc 0.5956 s,
oracle 0.5468 s, 1 warmup + 7 runs median, scrubbed env, load avg ~5/32 —
directional; P2 recorded 0.887× on a quieter host).

## 1. First work item: why are params excluded? (evidence)

`git log -S "c.cand.erase(p)"` → three commits:

- `876b8fc` "unboxing, step 1: prove which locals only ever hold an int"
  (2026-08-28): introduced `int_locals`, which **rejected params** ("It
  rejects capture, del, global/nonlocal, params, ..."). Analysis-only commit.
- `1bc4869` "fix: unbox exact float temporaries for + - *" (2026-12-22):
  introduced `float_locals` **with the param erase already in it**
  (`for (const std::string& p : params) c.cand.erase(p);`). Commit message
  states the rule ("A float local ... is not a parameter, a cell, a
  comprehension target, or an int local") but gives **no correctness reason**
  for the param clause.
- `e75fc2d` "fix: keep parameter indexes in registers" (C11): **removed** the
  param erase from `int_locals` (named params became int candidates; only
  *args/**kwargs stay out) and added the int-param entry init in lower.cpp.
  C11 then wrote, as a scope fence: "Do not make a parameter a float local.
  `float_locals` keeps erasing parameters." (CORRECTNESS.md §C11).

**Conclusion (measured by reading, not assumed):** the float param exclusion
is a *scope fence* set by C11, not a discovered correctness constraint. The
reason C11 gave for keeping int params out originally ("unboxing a parameter
would require proving every caller", pre-876b8fc comment) was already
refuted by C11 itself: "the argument object stays in the frame slot, and
IntLoad / pyc_rt_unbox_int already fails closed". The same fails-closed
argument applies verbatim to floats (`pyc_rt_unbox_float` =
`PyFloat_CheckExact` + `PyFloat_AS_DOUBLE`, support.hpp:206): the `.s` state
byte is the runtime guard, and a param that is not an exact float at some
point takes the boxed path (`.s=2`) transparently.

What the exclusion *does* conceal is real work that C11 never had to do for
floats: **entry initialisation**. A float local's first binding is a
StoreLocal in the body; a param's value arrives in the frame slot with no
binding instruction. `FloatLoad` of a state-0 (unbound) slot raises
UnboundLocalError (codegen.cpp `emit_float_load` → `emit_unbound`), so a
param made a float candidate MUST be copied into its slot at entry — exactly
what C11 built for int params ("IntLoad of a state-0 slot raises
UnboundLocalError instead of deopting. Copy each int parameter into its slot
from the frame.", lower.cpp:2768). This ticket mirrors that block.

## 2. Design

1. **scope.cpp `float_locals`:** named posonly/positional/kw-only params may
   stay float candidates. `*args`/`**kwargs` stay out (they are tuples;
   mirrors `int_locals`' `stars` erase, e75fc2d). All existing drop rules
   keep applying to params: capture (cell), del, global/nonlocal, import,
   def/class name, match capture, except-as name, comprehension target,
   non-float binding shape, int-candidate overlap (C11: "An int local is
   still not a float local" — the `ints` erase runs after), and the
   locals/vars/eval/exec/dir whole-set rejection.
2. **lower.cpp:** entry init for each float-candidate param (non-cell),
   mirroring the int block: `SlotTake` (frame slot → NULL, owned 2-tuple
   snapshot) → `PyTuple_GetItem(1)` → if the body writes the param anywhere
   (`all_writes`): plain `StoreLocal` (→ `emit_float_store_boxed`: exact
   float → `.v/.s=1`; else `.b` owned/`.s=2`); if the body never writes it:
   `FloatUnbox` probe — exact → store_back (`.v/.s=1`); else store_back +
   `decref(obj)` so `.b` is a *borrowed* pointer kept alive by the frame
   slot for the call's duration (no later store can decref it — the body
   never writes the name; no leak at exit: the alloca dies with the frame).
3. **float_direct / 'd' spec:** stays UNREACHABLE, as today. `direct_params_of`
   would now emit 'd' for float-candidate params, but the direct body cannot
   run the body's `FloatLoad` of a param slot (FloatLoad ∉ `direct_loud_ok`;
   emit_direct_function would emit no `.direct` while a const-arg caller
   references it → link error). Disqualify float-local params there with a
   comment; enabling 'd' (direct body loads param slots' `.v` unconditionally
   — sound because the direct prologue initialises them `.s=1`) is a separate
   slice with its own soundness note. s_float does not need it (`hot` has a
   loop; `direct_params_of` already rejects non-single-return bodies).