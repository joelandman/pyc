# C20 — orphaned islot mirror reference at native-function exit (Phase 1 + Phase 2 measurement)

Measurement note for [CORRECTNESS.md](../rebuild/CORRECTNESS.md)
**C20** (native reference leak / weakref target pinned forever). This
note persists the probes beyond `/tmp` and records the Phase-1 and
Phase-2 results. Phase 2 (gdb watchpoint + two source audits)
superseded this note's original Phase-1 conclusion — both are kept,
with the correction marked.

**Bug (summary).** Under create-time arming (P1's H2,
`PYC_P1_FORCE_DIRECT=1`), `verify/corpus/language/except_exc_collect.py`
prints `as False / bare False` instead of `as True / bare True` — a
silent wrong answer: the weakref target is kept alive by a reference
that ceval would release. **Not latent** (corrects the original
framing): the same defect is **live under the shipped policy** for any
function called 3+ times whose int/float-candidate local receives a
boxed value (call-count sweep in `rebuild/CORRECTNESS.md` §C20: shipped
flips to ALIVE at exactly 3 calls, `-O0` and `-O2` alike). It blocks
any future create-time-arming policy and the parked nqueens 12.7×
opportunity.

## Phase-1 result (2026-12-25, deterministic 3/3 runs)

Each probe was compiled with `compiler/tools/pyc <probe>.py -o <probe>_bin
-O0` and run four ways under `env -u LD_LIBRARY_PATH -u PYTHONPATH`:
oracle (`$PYC_SYSROOT/bin/python3`), shipped (default env), H1
(`PYC_P1_COUNT_CEVAL=1`), H2 (`PYC_P1_FORCE_DIRECT=1`).

| probe | oracle | shipped | H1 | H2 |
|---|---|---|---|---|
| p_ref (instrumented repro) | collected, rc 2 | collected, rc 2 | collected, rc 2 | **ALIVE, rc 3**, referrers = 1 (module `__dict__` = the query var only) |
| R0 `def f(o): pass` | collected | collected | collected | collected |
| R2 `def f(o): x = o` | collected | collected | collected | **ALIVE** |
| R4 repro w/o `gc.collect()` | collected | collected | collected | **ALIVE** |

**Verdicts.**

- A reference **is** held (H2 `rc_after_except` 3 vs 2 elsewhere) → the
  "no hold / flake" model (hypothesis D) is refuted.
- `gc.get_referrers` under H2 shows only the probe's own `live` variable;
  the `E` instance is *not* a referrer (the exception was released) and no
  Python frame is → the holder is a **C-level** native-frame slot,
  invisible to gc's object-graph walk.
- R0 (unused param) is clean; R2 (a local `x = o`, **no exception**) leaks;
  R4 (no `gc.collect()`) leaks → the trigger is a **local-variable
  assignment in a create-time-armed native function**. Hypothesis B
  (frame-local hold) confirmed at C level; hypothesis A (exception state)
  demoted to incidental; hypothesis C (trampoline/argument hold) refuted.

**Phase-1 localised statement (SUPERSEDED by Phase 2 — kept for the
record).** ~~Under create-time arming, when a native function that
assigned a local returns, that local's C-level slot is not released —
the object is held indefinitely. It is a native-frame local-slot
cleanup failure on the create-time-armed teardown path.~~ Phase 2
showed the *frame* slots ARE released correctly; the orphan is the
generated body's int/float-unboxing mirror alloca (`.b`), a C-stack
slot that is not a frame slot. The Phase-1 *observations* (table above)
all stand; only this interpretation was wrong.

## Phase-2 result (2026-12-25/26: gdb watchpoint + two source audits, converged)

Agents: dynamic (gdb 17 watchpoint on the target's `ob_refcnt`, 17-hit
trace vs 6-hit shipped trace; scratch `/tmp/opencode/c20-phase2/`),
static source-read (`/tmp/opencode/c20-src/`), and a third audit
briefed to resolve the gdb agent's open question
(`/tmp/opencode/c20-src2/`). All ephemeral; key content folded into
`rebuild/CORRECTNESS.md` §C20.

**The mechanism.**

1. **Frame teardown is balanced.** `pyc_rt_interp_leave →
   _PyFrame_ClearExceptCode → _PyFrame_ClearLocals` releases every
   frame-slot ref on return (gdb hits 12–13: both `localsplus` slots
   closed). The stale object pointers visible in a post-return frame
   dump (+0x50/+0x58 = `localsplus[0]/[1]`) are released-but-not-NULLed
   remnants — harmless, gc-invisible, *not* the holder.
2. **The orphan is the state-2 object mirror in the int-unboxing state
   machine.** `emit_int_store_boxed`'s asb edge (codegen.cpp:2206-2211)
   does `incref(source); islot.b = source; islot.s = 2` when an
   int-candidate local receives a non-int value. `.b` refs are released
   only on mirror-**overwrite** (codegen.cpp:2201-2203/2207-2211/1911-1914).
   A local stored once and never re-stored gets no overwrite.
3. **No function-exit sweep exists.** `Op::Return` (codegen.cpp:1660-1689)
   emits a bare `ret`; the islot/fslot allocas are C-stack allocas, not
   frame slots, so `ClearLocals` cannot reach them. A non-NULL `.b` at
   return is orphaned — the alloca dies with the C frame and the ref is
   lost forever (post-return pointer scan of C stack + datastack +
   heap: no live owner).
4. **Ledger.** Executed path: 3 `pyc_rt_incref`s (0x914e5, 0x92041,
   0x92296) vs 2 `pyc_rt_decref`s (0x916ca, 0x924bb) → net +1. The
   pair-less incref is **0x92296 = the asb mirror store
   (codegen.cpp:2206)**; 0x92041 (mirror-read, codegen.cpp:2173-2174)
   is balanced by lowering's `release(v)` (lower.cpp:9915/4893). The
   `pyc_rt_slot_take` snapshot tuple is refcount-clean (red herring);
   frame republish (`store_local`, codegen.cpp:2214) takes its own
   frame ref.
5. **The float state machine has the identical bug**
   (`emit_float_store_boxed`, codegen.cpp:2497-2533; source-audited,
   not gdb-traced).
6. **Param-seed bad path** (lower.cpp:2843-2848): the comment admits
   ".b holds one new reference ... would outlive the frame. Drop it"
   but `emit_decref(obj)` drops the snapshot ref, not the `.b` ref.
   Open ledger detail: static reasoning predicts up to +2/call, the
   measured probe is exactly +1, and the gdb ledger marks the
   param-seed block net-balanced for it. Does not affect the fix.
7. **P1's "H1-native still CORRECT" was vacuous.** Under H1 the native
   impl never ran for the corpus probes: `inner` raises, so it is
   called <3×/phase; gdb shows `warmup=2` and impl breakpoints never
   fire. The adopted code object carries real CPython bytecode
   (disassembly-verified), so ceval runs the body during warmup.
8. **Not H2-specific.** Shipped arms the trampoline after
   `kWarmupCalls` (=2) warmup calls → the 3rd call runs the impl and
   leaks. H2 only moves the first native call from call-3 to call-1.

**Fix (approved; in progress).** Function-exit mirror sweep before
every `ret` (normal + cold): for each islot/fslot with `.s == 2`,
`decref(.b); .b = null; .s = 0`, idempotent with the param-seed
`emit_decref`s (lower.cpp:2849/2904). Lowering unchanged. Plus a
corpus liveness regression probe (3+ calls, boxed value into an
int-candidate local, weakref must die).

## Probes

To reproduce: `mkdir -p /tmp/opencode/c20 && cd /tmp/opencode/c20`, save
the four files below, compile each with the driver above, and run the four
ways. (`PYC_SYSROOT=$HOME/opt/py-sysroots/cp314-3.14.7-tier1`.)

### p_ref.py — instrumented repro (refcount + referrers)

```python
import gc, sys, weakref

class Obj:
    pass

class E(Exception):
    def __init__(self, obj):
        self.obj = obj

def inner(obj):
    local_ref = obj
    raise E(obj)

obj = Obj()
wr = weakref.ref(obj)
print("rc_create", sys.getrefcount(obj))
try:
    inner(obj)
except E as e:
    pass
print("rc_after_except", sys.getrefcount(obj))
obj = None
gc.collect()
live = wr()
if live is None:
    print("RESULT collected")
else:
    print("RESULT alive")
    print("rc_alive", sys.getrefcount(live))
    refs = gc.get_referrers(live)
    print("n_referrers", len(refs))
    for i, r in enumerate(refs):
        print("referrer[%d]" % i, type(r).__name__, repr(r)[:90])
```

### r0_arg.py — argument hold, no exception (tests hypothesis C)

```python
import gc, weakref

class Obj:
    pass

def f(o):
    pass

obj = Obj()
wr = weakref.ref(obj)
f(obj)
obj = None
gc.collect()
print("R0_arg", "collected" if wr() is None else "ALIVE")
```

### r2_local.py — local hold, no exception (tests hypothesis B)

```python
import gc, weakref

class Obj:
    pass

def f(o):
    x = o
    return 1

obj = Obj()
wr = weakref.ref(obj)
f(obj)
obj = None
gc.collect()
print("R2_local", "collected" if wr() is None else "ALIVE")
```

### r4_nogc.py — repro without gc.collect() (tests gc dependence)

```python
import gc, weakref

class Obj:
    pass

class E(Exception):
    def __init__(self, obj):
        self.obj = obj

def inner(obj):
    local_ref = obj
    raise E(obj)

obj = Obj()
wr = weakref.ref(obj)
try:
    inner(obj)
except E as e:
    pass
obj = None
print("R4_nogc", "collected" if wr() is None else "ALIVE")
```