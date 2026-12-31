# Float64 accumulator — verification (staging item 1, 2026-12-31)

**Status:** verified finding. Investigation only — no compiler change landed.
This resolves staging item 1 / open question #1 of `notes/float-fusion-scope.md`
and refines open question #2. The (c) implementation itself is staging item 2
(not started; needs approval).

**Question.** Does the IR/codegen support a scalar-`double` accumulator for the
float fusion's `.accf` — i.e. the loop-carried accumulator the probe's (c)/(d)
variants use — or does a new local type / IR op / codegen mechanism have to be
added? (Flagged as "the main unknown gating the (c) estimate.")

## Answer

**Supported today. No new IR op, codegen arm, runtime helper, or local-slot
mechanism is needed for the accumulator.** A `Float64` accumulator is a plain
SSA value carried by the *same* `Phi` op the landed i64 fusion already uses for
its accumulator; codegen's Phi emitter is type-generic and prints
`phi double` for a `Float64` result, and `FloatAdd`/`FloatMul` already emit
`fadd`/`fmul`. The element-load building blocks (`ListGet` + `FloatUnbox`) and
their runtime primitives also already exist and are exactly the probe's (c)
design. One *new* cost surfaced that the probe does not model (key boxing,
below) — a (c) design consideration, not an accumulator blocker.

## Evidence

### Read (deterministic code facts)

- **`Float64` is a first-class IR type.** `ir::Type::Kind` = `{Top, Boxed,
  Int64, Float64, Bool, ExactType, Bottom}` (`compiler/include/pyc/ir/ir.hpp:29`).
- **The accumulator is SSA + Phi, not a slot.** In `build_i64_sumcomp`
  (`compiler/src/lower.cpp:10906`) the native accumulator is `acc0 = I64Const`
  merged by `Op::Phi{acc0, sumv}` at the loop head (`:11112`); the `.acc` *slot*
  exists only for the boxed-drain fallback (`:11007`). The float accumulator is
  the same shape with a `Float64`-typed value.
- **Codegen's Phi emitter is type-generic.** `compiler/src/codegen.cpp:1613`
  switches on `result->type.kind`: `Int64→i64`, `Float64→double`, `Bool→i32`,
  default `ptr`. There is no loop-specific or boxed-only special-casing, so a
  loop-carried `Float64` phi prints `phi double [...]` exactly like the i64 one
  prints `phi i64 [...]`.
- **Float64 phis are already emitted.** `emit_kind_phi` (`lower.cpp:5348`) is
  generic over `Kind` and is called with `Kind::Float64` at ~12 sites (the
  float-unbox ok/dbl/obj triples, e.g. `lower.cpp:4449/4549/5582/...`).
- **Float arithmetic ops exist and emit IEEE double ops.** `FloatAdd/Sub/Mul`
  → `emit_float_arith(in,"fadd"/"fsub"/"fmul")` (`codegen.cpp:1809-1817`),
  `FloatNeg` → `fneg` (`:1824`), `FloatFromI64` → `sitofp` (`:1828`),
  `FloatBox` → `PyFloat_FromDouble` (`:2382`). `FloatAdd/Sub/Mul/Neg` are *not*
  terminators (`ir.hpp:199`), so they compose in a loop body without extra edges.
- **The element-load primitives are the probe's (c) design.**
  - `pyc_rt_list_get` (`compiler/src/rt/support.cpp:2374`): exact-list + exact-int
    key + bounds check → **direct `PyList_GET_ITEM`** (array index, no protocol
    call); a subclass / negative / out-of-range is a miss (rc=0) and codegen runs
    the `PyObject_GetItem` protocol. (`pyc_exact_list_index`, `:2360`.)
  - `pyc_rt_unbox_float` (`support.cpp:2349`): `PyFloat_CheckExact` →
    **`PyFloat_AS_DOUBLE`** (direct `ob_fval`); non-exact → 0 (deopt edge).
  - `ListGet`/`FloatUnbox` are IR ops with fast/deopt edges (`ir.hpp:203,232`),
    so the gated direct read + boxed fallback I2 requires is expressible by
    composing them — **no new `pyc_rt_float_at` primitive is needed** (this
    refines scope open question #2).

### Measured (current HEAD compiler, `--emit-llvm`)

Two anchors, both from the tree as it stands (binary up to date with HEAD):

1. **The fusion accumulator pattern (i64), the template the float version
   mirrors.** `sum(i for i in range(n))` compiled with `--emit-llvm`
   (`/tmp/opencode/f64-anchor/i64_fusion.ll`):
   - loop-carried accumulator phi:
     `%v15 = phi i64 [ %v14, %cont292 ], [ %v18, %cont1674 ]` (`:2610`)
     — entry + back-edge predecessors, i.e. the loop-carried accumulator;
   - the accumulation on it:
     `%t1655 = call {i64,i1} @llvm.sadd.with.overflow.i64(i64 %v15, i64 %v17)`
     (`:2809`) — `IntAddOvf` on the phi;
   - range machinery: `call i32 @pyc_rt_range_native(...)` (`:200`).
   The float accumulator is this identical structure with `phi double` +
   `fadd double` in place of `phi i64` + `sadd.with.overflow`.

2. **Float64 phi + IEEE float arithmetic are emitted today.** A float-local
   probe (`def hot(n): s=0.0; t=1.5; for i in range(n): s=s+t*1.0000001;
   t=t/1.0000001; return s`) compiled with `--emit-llvm`
   (`/tmp/opencode/f64-anchor/f64_probe.ll`, 54965 lines): **27 `phi double`**,
   **3 `fadd double`**, **3 `fmul double`**, **3 `fdiv double`**. Samples:
   `%v101 = phi double [ %t3263, %ffast3232 ], [ %t3292, %ffrom3234 ]` (`:5978`),
   `%v44 = fmul double %v41, %v43` (`:9369`), `%v57 = fadd double %v32, %v55`
   (`:11847`), `%v84 = fdiv double %v81, %v83` (`:17692`). The `phi double`
   join is the float-load state machine merging the fast `.v` load with the
   unboxed `.b` (`codegen.cpp:2430`).

**Composition.** Anchor 1 proves the loop-carried accumulator + back-edge
pattern works in the fusion builder; anchor 2 proves `phi double` + `fadd/fmul`
are emitted by the current compiler; the read proves the Phi op is type-generic
and `FloatAdd→fadd`. Therefore a `Float64` loop accumulator emits
`phi double` + `fadd double` with no new mechanism. The residual risk is in the
*lowering* (gate, element-load composition, fallback, dominance/ownership),
which is staging item 2, not in IR/codegen expressibility.

## New finding — per-element key boxing (costs the probe does not model)

`ListGet` takes a **boxed** key (`emit_list_get`, `lower.cpp:587`; args are
`PyObject*`), and `pyc_rt_list_get` requires `PyLong_CheckExact(key)`
(`support.cpp:2361`). There is **no i64-keyed list-get** in the runtime (only
`PyList_GET_ITEM` behind boxed-key helpers or raw C loops). The fusion's loop
variable `k` arrives from `RangeNext` as an **i64 SSA value**, so subscripting
`A[i][k]` / `B[k][j]` requires boxing `k` every iteration — `IntBox` →
`PyLong_FromLongLong` (`codegen.cpp:2374`). For `k` beyond CPython's small-int
cache (−5..256; the pin is N=1000) that is a **PyLong allocation per iteration**,
on the order of N³ = 10⁹ times for the full matmul.

The probe's (c) reads with a raw C `Py_ssize_t` index (`PyList_GET_ITEM(list,k)`)
and pays no boxing. So pyc's realized (c) will be **below** the probe's 10×
ceiling by however much the per-iteration key boxing costs — magnitude not
estimated here (it needs the item-2 prototype to measure).

**Design implication for (c).** To approach the ceiling, (c) should add an
**i64-keyed list-get primitive** (e.g. `pyc_rt_list_get_i64(obj, Py_ssize_t,
PyObject** out)` — same exact-list/bounds check, raw index, no PyLong), or teach
`ListGet` to accept an i64 key. This is a small runtime helper, squarely within
I2 (the check + boxed-miss fallback are unchanged). This refines scope open
question #2: reuse `ListGet`+`FloatUnbox` for the *value* read, but the *index*
path wants an i64-keyed variant to avoid per-element boxing.

## Scope of this verification

- **Covered:** IR/codegen/runtime *expressibility* of a `Float64` accumulator +
  gated direct element load (staging item 1). Answer: yes, today.
- **Not covered (staging item 2):** the float element gate
  (`sum_range_float_elt`), the `build_float_sumcomp` lowering, the boxed
  fallback's correctness, dominance/ownership of the new blocks, and the
  *realized* speedup (guards/dispatch/trampoline + the key-boxing cost above).
- The probe (`experiments/float-acc-probe/`) remains the hand-written C++
  *upper bound*; this verification removes the "maybe the compiler can't even
  express it" unknown from the (c) estimate.

## Reproduce

Self-contained (the two anchor probes are trivial; written here so the note does
not depend on ephemeral paths):

```sh
export PYC_SYSROOT=$HOME/opt/py-sysroots/cp314-3.14.7-tier1
mkdir -p /tmp/f64-anchor && cd /tmp/f64-anchor

# Anchor 1 — the i64 FUSION accumulator (the template the float version mirrors).
cat > i64_fusion_probe.py <<'EOF'
def f(n):
    return sum(i for i in range(n))
print(f(1000))
EOF
/home/joe/work/pc/pyc/compiler/tools/pyc i64_fusion_probe.py --emit-llvm -o i64.ll
grep -nE 'phi i64|sadd.with.overflow|pyc_rt_range_native' i64.ll
#   -> %v15 = phi i64 [ %v14, %cont292 ], [ %v18, %cont1674 ]      (loop-carried acc)
#   -> %t1655 = call {i64,i1} @llvm.sadd.with.overflow.i64(i64 %v15, i64 %v17)

# Anchor 2 — Float64 phi + IEEE float arithmetic emitted by the current compiler.
cat > f64_probe.py <<'EOF'
def hot(n):
    s = 0.0
    t = 1.5
    for i in range(n):
        s = s + t * 1.0000001
        t = t / 1.0000001
    return s
print(hot(5))
EOF
/home/joe/work/pc/pyc/compiler/tools/pyc f64_probe.py --emit-llvm -o f64.ll
grep -c 'phi double' f64.ll                                  # -> 27
grep -nE 'fadd double|fmul double|fdiv double' f64.ll        # -> fadd/fmul/fdiv present
```

## Cross-references

- Scope + staging: `notes/float-fusion-scope.md` (open questions #1/#2 resolved
  here; key-boxing added as a risk).
- Probe + ceiling: `notes/float-acc-probe-results.md`,
  `experiments/float-acc-probe/`.
- The i64 fusion being mirrored: `rebuild/FUSION_RUNTIME_FINDING.md`,
  `compiler/src/lower.cpp` `build_i64_sumcomp`.