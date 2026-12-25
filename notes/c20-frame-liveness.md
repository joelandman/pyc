# C20 — native-frame local-slot liveness (Phase 1 measurement)

Phase-1 measurement note for [CORRECTNESS.md](../rebuild/CORRECTNESS.md)
**C20** (native-frame reference liveness / weakref target kept alive).
This note persists the probes beyond `/tmp` and records the Phase-1
result. C20 is filed for the Architect; this note localises the mechanism
far enough to point the fix.

**Bug (summary).** Under create-time arming (P1's H2,
`PYC_P1_FORCE_DIRECT=1`), `verify/corpus/language/except_exc_collect.py`
prints `as False / bare False` instead of `as True / bare True` — a
silent wrong answer. The weakref target is kept alive by a reference
that ceval would release. **Latent** under the shipped default-off policy
(the PR gate never triggers it); it blocks any future create-time-arming
policy and the parked nqueens 12.7× opportunity.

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

**Localised statement.** Under create-time arming, when a native function
that assigned a local returns, that local's C-level slot is not released —
the object is held indefinitely. It is a native-frame local-slot cleanup
failure on the create-time-armed teardown path (ceval releases these on
frame teardown). Consistent with P1's localization: the ceval-warmed →
native path (H1) is correct; the defect is specific to the
create-time-armed / 0-ceval-run frame setup.

**Still unknown → Phase 2 (Architect).** The exact slot/struct holding the
reference, and *why* create-time arming diverges from the ceval-warmed
path, need a gdb watchpoint on the target's `ob_refcnt` (`-O0 -g` build)
or temporary runtime instrumentation — A2-runtime / frame territory.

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