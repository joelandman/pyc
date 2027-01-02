# Float-fusion (c) — implementation design (2026-12-31)

**Status: LANDED (Stage B prototype, 2027-01-02, `d42964a`)** — implemented
as one prototype covering both stages; measured results, the +96B
root-cause investigation, the cache-vs-hoist decision, and the
published-table impact: `notes/float-fusion-stage-b-results.md`. The design
text below is the as-approved record. This is
the concrete build plan for staging item 2 of `notes/float-fusion-scope.md`,
validated against the current tree by a machinery map (line numbers below are
verified). Staging agreed with the user: **design → Stage A → Stage B.**

Goal (c): lower `sum(<float elt> for k in range(N))` to a native loop with a
**scalar-double accumulator** and **gated direct float reads**, bit-identical to
CPython's boxed `sum()`, with a boxed-drain fallback (I2). Target **(c) first**;
(d) (loop restructure) stays out of scope.

---

## Template + reuse map

The float fusion is a sibling of the landed i64 fusion. Reuse vs new:

| piece | status | reference |
|---|---|---|
| entry gate `try_lower_fused_genexp` | **reuse as-is** | lower.cpp:10557 |
| capture/`snap`/`capvals` machinery | **reuse as-is** | lower.cpp:11260-11432 |
| `RangeGuard` / `RangeNext` / `RangeBound` | **reuse as-is** | lower.cpp:10968/11090/11066 |
| boxed-drain skeleton (guard-fail + deopt arms) | **mirror** `build_i64_sumcomp` | lower.cpp:10906-11240 |
| element read: `emit_list_get` + `emit_unbox_val` + `branch_all_ok` | **reuse** (existing composition) | lower.cpp:583/5590/5361; template `try_aug_subscript_float` 6305-6387 |
| `Float64` accumulator: `F64Const` + `phi double` + `fadd` | **reuse** (no new mechanism — verified) | ir.hpp:201; codegen.cpp:1613/1809 |
| `%float.scratch` sentinel | **reuse** (insert sentinel in the synthetic fn) | lower.cpp:5594-5595; codegen.cpp:273 |
| **float element gate** `sum_range_float_elt` | **NEW** (lower.cpp) | sibling of `sum_range_i64_elt` 10870 |
| **`build_float_sumcomp`** | **NEW** (lower.cpp) | sibling of `build_i64_sumcomp` |
| **dispatch** `use_float` branch | **NEW** (lower.cpp:11565) | mirrors the i64 fast arm |
| **i64-keyed list-get** (Stage B) | **NEW** (support.cpp + ir.hpp + codegen.cpp) | see §Stage B |

Stage A touches **`lower.cpp` only**. Stage B adds `support.cpp/hpp`, `ir.hpp`,
`codegen.cpp`.

---

## Stage A — scalar-double accumulator, existing ops only

Boxes the i64 loop var `k` **once per iteration** and reuses it as the `ListGet`
key (probe variant **(e)**, ~2.2× modeled). No new IR op / runtime helper.
Validates the whole fusion skeleton + bit-identity + fallback before any new
machinery.

### A1. Gate — `sum_range_float_elt` (lower.cpp, sibling of :10870)

Same shape gate as i64: one generator, no `if`s, not async, target is a `Name`
not lambda-captured, iter is `range(...)` (1–3 args, no `Starred`). **Element**
predicate is **syntactic and conservative** (I1/I2: correctness comes from the
runtime check + fallback, not the gate):

- first cut: element is a `BinOp` (`Mult`/`Add`/`Sub`) whose leaves are
  `Subscript` | `Name` | float `Constant` (recursively). Covers the matmul elt
  `A[i][k] * B[k][j]` and simple arithmetic; rejects calls/comparisons/etc.
- returns the loop-var name; the builder re-derives the elt from `n.elt`.

Anything the gate rejects stays an ordinary call (never a wrong value). Risk 3:
keep it to this shape first; widen only with tests.

### A2. Builder — `build_float_sumcomp` (lower.cpp, mirror :10906)

Signature mirrors `build_i64_sumcomp`:
`(n, tvar, caps, capvals, cell_caps, rfn, rargs, ok)`.

Block/edge structure (mirrors the i64 builder 1:1; deltas noted):

1. params `.rf`, `.r0..`, caps; locals = params + `tvar` + `.acc` (boxed, for the
   drain) . Insert the **`.pyc.float.scratch` sentinel** into `float_locals`
   (:5594-5595) so codegen allocates `%float.scratch` for `FloatUnbox`.
2. `begin_function("<sumcomp>")`; `in_fused_loop_ = true`.
3. load `.rf`/`.r*`; emit `RangeGuard` → `g`; `CondBr native_b / boxed_b`.
4. **`boxed_b` arm (guard fail)** — identical to i64 :10987-11055:
   `CallObject(fn,args)` → `PyObject_GetIter` → boxed drain loop, `.acc` seeded
   **`PyLong 0`**, per-item `lower_expr(elt)` + `PyNumber_Add`. (Seeding `0` and
   `PyNumber_Add` reproduces CPython `sum(start=0)` bit-for-bit, incl. the
   `0 + f0 → 0.0 + f0` first step.)
5. **`native_b` arm**:
   - `RangeBound "e"` → `stop`; `acc0 = emit_f64(0.0)` (the `F64Const` seed).
   - loop `head` (loop-carried `phi double` acc) / `body` / `okb` / `deopt` /
     `done`, exactly as i64 :11077-11127, with the accumulator phi typed
     `Float64` and `emit_backedge`/`owned_at_done` discipline copied verbatim
     (that code exists to dodge `Instruction does not dominate all uses`).
   - `RangeNext` → `k` (i64).
   - **element** (A3) → `FVal ev`; `branch_all_ok({ev.ok}, okb, deopt)`.
   - `okb`: `newacc = emit_f64_op(FloatAdd, {acc, ev.dbl})`; release `ev` refs
     (`fast_drop`); backedge → `head`; insert the `Float64` phi at `head`.
   - `done`: `FloatBox(acc)` → return (boxed result).
   - `deopt` (read miss): mirrors the i64 **overflow** arm :11133-11220 — box
     `acc` (`FloatBox`), re-lower the elt at the current `k` via `lower_expr`
     (boxed), `PyNumber_Add` into `.acc`, then drain `range(next, stop, step)`
     through a fresh boxed iterator. (On a read miss the element was never
     accumulated, so draining from the current `k` **inclusive** is correct.)
6. `direct_native = true`; `end_function`; `make_function_value`;
   `CallObject(fnv, rfn, rargs, capvals)`.

No overflow op for floats: `FloatAdd` is a plain IEEE op (not a terminator), so
the only deopt edge is the element-read miss (A3). (Float `inf` is the correct
CPython result, not a deopt.)

### A3. Element read — the key Stage A risk

Two candidate compositions; **validate A3-first with a minimal matmul program
before building the rest**, because this is where bugs live (scope risk 6):

- **Primary — reuse `emit_fval` (general).** Per iteration: `IntBox(k)` → `kb`,
  `store_target(target, kb)` so the elt can resolve `k`; then
  `emit_fval(*n.elt, &ev, loc)` lowers `A[i][k]*B[k][j]` through the existing
  float machinery (`fmul double` + deopt edges; `is_float_expr` is true for the
  matmul elt, Q1 of the map). `i`/`j`/`A`/`B` are boxed params → plain
  `LoadLocal` (no boxing). Boxes `k` once. Concerns to validate: `emit_fval`'s
  internal blocks inside a loop body, and `ev` refcounting on the `okb`/`deopt`
  edges (`fast_drop(ev)` vs re-lowering in the drain).
- **Fallback — manual composition (matmul shape).** If `emit_fval` does not
  compose cleanly in the loop: hoist `rowA = emit_list_get(A, i)` and `jb =
  lower_expr(j)` once; per `k` box `kb` once, then
  `a=emit_list_get(rowA,kb)`, `bk=emit_list_get(B,kb)`, `b=emit_list_get(bk,jb)`,
  `emit_unbox_val` each, `branch_all_ok({a.ok,b.ok}, okb, deopt)`, `okb` =
  `FloatMul`+`FloatAdd`, explicit decrefs. More code, matmul-specific, but every
  ref is explicit.

Both box `k` once per iteration (probe (e)). The **residual** (ListGet checks +
refcounts, probe (f)−(c) ≈ 2.0×) is inherent to Stage A and is what Stage B
trims.

### A4. Dispatch (lower.cpp:11565)

Compute `use_float = sum_range_float_elt(...)` beside `use_i64` (:11347). Hook
the fast arm at **:11565** (between the boxed-drain `CallObject` and
`if (!use_i64) return out;`), mirroring the i64 arm :11569-11614: reload caps
(`fast_caps`), `build_float_sumcomp`, `direct_native`, join `phi {out, fast}` at
`i64_join_b`. The `RangeGuard`/`CondBr` skeleton at :11357-11396 is shape-
identical for float (the guard is on `range` bounds, not the elt) — share it.

### A5. Boxed fallback (I2, non-negotiable)

Every fast path has a runtime-check-gated fallback that restores CPython
semantics: guard-fail arm (A2.4), element-read-miss drain (A2.5), and
`ListGet`'s own internal `PyObject_GetItem` miss (subclass/negative key). The
fusion must be **tested** on the fallback shapes (§Test plan), not assumed.

---

## Stage B — i64-keyed list-get (the measured 2.3×)

Removes the per-iteration `IntBox(k)` (probe (e)→(f), `notes/float-key-boxing-
cost.md`: key-boxing = 2.30×). Adds one runtime helper + one terminator IR op +
one codegen arm, mirroring the existing `ListGet`/`FloatUnbox` split.

### B1. Runtime helper (support.cpp, next to `pyc_rt_list_get` :2374)

```
int pyc_rt_list_get_i64(PyObject* obj, Py_ssize_t idx, PyObject** out);
// exact-list + bounds check (pyc_exact_list_index shape, raw idx, NO PyLong
// key); *out = item (incref'd) and return 1 on hit; 0 on miss (no exception).
```

Declared in `support.hpp` beside `pyc_rt_list_get` (:213). Link visibility is
automatic (driver links `src/rt/*.cpp` every link; no export list / CAPI table
needed for an op-lowered helper).

### B2. IR op + codegen

- **ir.hpp**: new terminator `Op::ListGetI64` (args: `obj` Boxed, `idx` Int64;
  `target` = hit, `target_else` = miss) added to the op list + `is_terminator`
  (:266). Mirrors `FloatUnbox` (terminator, `target`/`target_else`).
- **codegen.cpp**: arm mirroring `emit_float_unbox` (:2436-2453) /
  `emit_list_get` (:2794-2837): `need("declare i32 @pyc_rt_list_get_i64(ptr,
  i64, ptr)")`, call with `(obj, idx, out_slot)`, `icmp eq 1`, `br take/miss`,
  `emit_publish_dirty(false)` on the miss edge. The `PyObject** out` needs an
  address-taken slot — add a `%list.scratch = alloca ptr` beside `%float.scratch`
  (codegen.cpp:273), allocated when a new `list_scratch` flag is set (mirrors the
  `.pyc.float.scratch` sentinel). **This scratch is the one genuinely new
  codegen mechanism Stage B introduces** — flagged as its main risk.
- Lowering wrapper: sibling of `emit_unbox_val` — a `ListGetI64` state machine
  producing an FVal-shaped `{ok, obj}` (boxed item + ok bit), so the element read
  composes with the existing `FloatUnbox` exactly as Stage A does.

### B3. Builder integration

In `build_float_sumcomp`, swap the boxed-key `emit_list_get(rowA, kb)` /
`emit_list_get(B, kb)` for `ListGetI64(rowA, k)` / `ListGetI64(B, k)` (raw i64
`k`, no `IntBox`). `j` is a boxed capture: `IntUnbox(j)` **once** (hoisted,
guarded — a non-int `j` takes the drain) so `Bk[j]` is also i64-keyed. Result:
all per-element reads are i64-keyed (probe (f), ~5.1× modeled). Re-measure the
(e)→(f) delta on matmul to confirm the realized 2.3×.

---

## Test plan (correctness gates)

- **Bit-identity** vs sysroot CPython on the matmul shape at several N (incl. the
  N=1000 pin checksum) — stdout identity is the gate (I5).
- **I2 fallback corpus cases** (new, mirroring `boundary/int64_overflow.py` and
  `language/genexpr_fusion_scoping.py`): non-float elements (int/mixed lists);
  subclassed `list` / subclassed `float`; mutation during iteration; empty range
  (`sum` → `0`); `inf`/`nan`/`-0.0` elements; a `bool` element (int subclass).
- **Scoping**: late-bound free vars, no loop-var leak, laziness, eager outer
  iterable (the `genexpr_fusion_scoping.py` list) must still hold.
- **No i64-fusion regression**: `sum_range_i64_elt` path + `int64_overflow.py`
  stay green.
- `make -C verify fast` (919) then `make -C verify verify` (PR gate) before
  proposing to land.

## Measurement plan

- **Instruction counts** (layout-invariant primary) + wall on **matmul**
  (oracle / default / H2); compare vs the pre-change matmul H2 cell (0.69×) and
  the probe ceiling ((c) 10.35×, (f) 5.14×). s_float / s_callint canaries.
- **Engagement**: default (warmup arming — the inner sumcomp is called N² times,
  so `direct_native`-from-birth is not the path) vs H2. Report which the win
  shows under.
- min-of-N, interleaved, `perf_event_paranoid` restored after. Stage A and B
  measured **separately** to attribute the key-boxing delta.

## Risks / open questions

1. **Element-read composition (A3)** — the real risk. `emit_fval`-in-a-loop
   (block structure + refcount on the okb/deopt edges) vs manual composition.
   Resolve with a minimal matmul program first.
2. **`k`-as-local** — `emit_fval` needs `k` resolvable; `IntBox(k)`+`store_target`
   per iteration boxes once but its ownership semantics must match the boxed
   drain's `store_target` use (:11026).
3. **Stage B `%list.scratch`** — the one new codegen mechanism; must not shift
   frame layout / `co_varnames` (the `.pyc.float.scratch` sentinel precedent,
   :5591-5595, says a non-slot name is safe).
4. **`IntUnbox(j)` guard** — a non-int capture must take the drain, not misread.
5. **Dominance/ownership** — the i64 builder's `owned_at_done` / phi-dominance
   dance (:11118-11132) is inherited; expect to debug it.
6. **Realized < probe** — guards/dispatch/trampoline/warmup + refcounts mean pyc
   lands below (e)/(f); measure, do not assume (I9).

## Staging & approval

- **Stage A** (lower.cpp only): build → bit-identity → `verify fast` → measure.
- **Stage B** (+ support/ir/codegen): same gates, then attribute the (e)→(f) delta.
- Land on `devel` only after the full battery + measurement, per the lock-file
  and approval rules. Nothing lands without a green `verify` + a recorded number.