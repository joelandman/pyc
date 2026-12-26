# C20 — orphaned islot mirror reference at native-function exit (Phase 1–3 measurement)

Measurement note for [CORRECTNESS.md](../rebuild/CORRECTNESS.md)
**C20** (native reference leak / weakref target pinned forever). This
note persists the probes beyond `/tmp` and records the Phase-1
through Phase-4 results. Phase 2 (gdb watchpoint + two source audits)
superseded this note's original Phase-1 conclusion; Phase 3 (the
refuted blanket-sweep fix attempt) resolved the ledger detail Phase 2
left open; Phase 4 (Design 2, uniform ownership) fixed the leak — all
are kept, with corrections marked.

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
   ".b holds one new reference ... would outlive the frame. Drop it".
   The Phase-2 reading ("`emit_decref(obj)` drops the snapshot ref,
   not the `.b` ref") was a **misreading — resolved by Phase 3**:
   `PyTuple_GetItem` returns *borrowed* (its incref never fires a
   refcnt watchpoint), so there is no snapshot ref to drop. The seed's
   asb incref into `.o.b` is cancelled by the seed's `emit_decref`
   (net 0 whether one or both of the seed's asb arms execute — the
   second overwrites the first and releases it), leaving `.o.b` a
   **borrowed cache**. The static +2/call prediction is refuted; the
   measured **+1** is entirely the **body-stored local mirror `.x.b`**.
7. **P1's "H1-native still CORRECT" was vacuous.** Under H1 the native
   impl never ran for the corpus probes: `inner` raises, so it is
   called <3×/phase; gdb shows `warmup=2` and impl breakpoints never
   fire. The adopted code object carries real CPython bytecode
   (disassembly-verified), so ceval runs the body during warmup.
8. **Not H2-specific.** Shipped arms the trampoline after
   `kWarmupCalls` (=2) warmup calls → the 3rd call runs the impl and
   leaks. H2 only moves the first native call from call-3 to call-1.

**Fix attempt 1 (approved 2026-12-26; implemented; REFUTED — see
Phase 3).** Function-exit mirror sweep before every `ret` (normal +
cold): for each islot/fslot with `.s == 2`, `decref(.b); .b = null;
.s = 0`, idempotent with the param-seed `emit_decref`s
(lower.cpp:2849/2904). Lowering unchanged.

## Phase-3 result (2026-12-26: blanket sweep implemented, refuted by measurement, reverted)

The sweep above was implemented in `compiler/src/codegen.cpp`
(`emit_mirror_sweep()` at 7 ret sites: `Op::Return`, `Op::ReturnErr`,
the list-fail block, both `emit_return_float` paths, 2 inline
float-call fail blocks), compiled, and initially looked correct:
`r2_multi` reported `collected` at every n — the probe's leak was
fixed. But the binary then **SIGSEGV'd deterministically** under
shipped and H2 alike (-O0; -O2 identical) on any run with 2+ native
calls; `no_weakref.py` (no weakref involved) reproduces it, so the
crash is independent of the liveness observable.

**The trace (ground truth, 33 watchpoint hits,
`/tmp/opencode/c20-phase2/watch_rc2.log`).** Post-fix, the object's
refcount hits **0 at `__pyc_main`'s decref during call 1** — freed
while main still holds it; call 2 is use-after-free. Pre-fix the same
call ends at rc 3 → main's decref → 2 (leak, alive). The sweep is the
only difference: it releases **2** mirror refs per call where the true
orphan is **1** — over-release of exactly 1 → refcount underflow → UAF.

**Ledger resolved** (closes point 6's open detail). The param-seed
mirror `.o.b` is a **borrowed cache (net 0)**: the seed's asb incref
is cancelled by the seed's `emit_decref` (lower.cpp:2849), and the
seed only runs for params the body never re-stores (lower.cpp:2830
`param_writes` check). The IR dump of `r2_multi` confirms: the body's
asb (`.islot1.b`, the `x = o` store) is the **only unpaired mirror
incref**; the seed's net is 0 whether one or both of its asb arms
execute (the second overwrites the first and releases it). The
measured +1 leak is entirely the body-stored local mirror `.x.b`.

**Reverted** (`git checkout compiler/src/codegen.cpp`; tree clean).
Baseline re-verified post-revert: sweep-free IR (0 markers, 15 rets),
`r2_multi` shipped collected@1,2 / ALIVE@3,4,5, H2 ALIVE@1..5, all
exit 0; `make -C verify fast` **914/914 (100.00%)**.

**Fix direction (revised).** The correct fix must release
**body-stored** mirrors at exit but **not** seed-balanced ones. Codegen
cannot tell them apart by op type — both the seed's mirror store and
the body's `x = o` store lower to the same unbox-miss → asb pattern —
so lowering/codegen coordination is required. Three candidate designs
are recorded in `CORRECTNESS.md` §C20 "Fix direction"; lower.cpp is a
lock file, so designs touching it need user authorisation (the
2026-12-26 authorisation covered codegen.cpp only). The corpus
liveness regression probe (3+ calls, boxed value into an int-candidate
local, weakref must die) is **still pending** — it is the gate the
correct fix must pass. **[Superseded by Phase 4 below: Design 2 chosen
and authorised incl. lower.cpp; probe landed as
`verify/corpus/language/weakref_frame_exit.py`.]**

## Phase-4 result (2026-12-26: Design 2 "uniform ownership" implemented and verified)

The user picked **Design 2** and authorised lower.cpp. Implementation:

- `compiler/src/lower.cpp`: the param seed's `emit_decref` removed from
  both paths (int seed old :2849, float seed old :2904); comments
  updated. Every mirror is now uniformly **owned** — the seed's asb/asfb
  incref is released exactly once by the exit sweep instead of being
  cancelled at seed time.
- `compiler/src/codegen.cpp`: `emit_mirror_sweep()` — straight-line, no
  branches: per islot/fslot, `load .b; store .b = null; store .s = 0;
  pyc_rt_decref(.b)`. Safe because `.b` is non-null only in state 2 and
  `pyc_rt_decref` is `Py_XDECREF` (support.cpp:620); idempotent. Called
  at all 6 ret-emitting sites (same set as the Phase-3 attempt:
  `Op::Return`, `Op::ReturnErr`, `emit_list_fail_block`, both
  `emit_return_float` paths, the two float-call fail blocks).

Why this does not repeat Phase 3's over-release: the seed no longer
drops its own ref, so seed mirror `.o.b` is owned (+1) and the sweep
releases it (−1) → net 0 (Phase 3 decref'd an already-balanced borrowed
cache → −1 over-release → UAF). Body mirror `.x.b`: +1/−1 → net 0 (the
fixed leak). Re-stored params: no seed; body +1/−1 → net 0. Overwrite
edge: the store releases the old `.b`, the sweep the new → net 0.

Verification (all measured, Design-2 compiler):

- `r2_multi`: `collected` at every n — shipped -O0 n=1..5, shipped -O2
  n=1,3,5, H2 -O0 n=1..5, H2 -O2 n=1,3,5; all exit 0.
- `except_exc_collect.py`: `as True / bare True` under oracle, shipped
  AND H2 (pre-fix H2: `as False / bare False`).
- Probe landed: `verify/corpus/language/weakref_frame_exit.py` (n=5
  hard-coded; the corpus runner passes no argv). Oracle and Design-2
  compiler byte-identical (`calls=5 collected`) under shipped/H2 ×
  -O0/-O2; pre-fix binary prints `calls=5 ALIVE` — the probe catches
  the bug.
- `make -C verify`: **937/937 (100.00%)**, +1 case (the probe);
  `make -C verify fast`: **915/915 (100.00%)** — nothing regressed;
  `compiler/baseline-language.json` refreshed 936→937.
- Perf smoke (-O2): nbody 1.33x, spectralnorm 1.32x, nqueens 1.15x —
  all ≥ CPython. Drift ALERTs vs the committed baseline are confounded
  by a stale baseline (its CPython-side absolute times differ ~2.8x —
  oracle timing is compiler-independent); d_sp deltas mixed ±10%,
  nbody (densest mirror program, 385 edges) improved 1.26→1.33.
- I6 (`make -C verify metric`, full Lib/test): **375/389 (96.40%)** vs
  baseline 376/389; comparator "nothing regressed". The -1 is
  `test_logging.py` `oracle_varied: True` (CPython disagreed with itself
  — measured wall-clock line `Ran 274 tests in Xs` varies between idle
  runs; pyc absent from oracle runs). No compiler regression; libtest
  baseline left at 376/389.

Follow-ups (not blocking): a float-machine probe (the fslot asfb edge,
`PyFloat_CheckExact` miss, has the identical bug and is sweep-covered
but untraced/unprobed; needs a float-candidate local receiving a
non-exact float), and confirming the direct-frame/i64/wrapper `ret`
sites (codegen.cpp ~3341–3450, not sweep-covered) cannot host state-2
mirrors.

**Blast-radius static screen (2026-12-26, reverted compiler).**
`/tmp/opencode/c20/blast_scan.sh` compiles every `verify/corpus` .py
with `--emit-llvm` and counts state-2 mirror stores. Result:
**371/1160 programs (32.0%) carry ≥1 edge; 789 unaffected; 0 compile
failures.** Per tier: language 248/914, concurrency 9/10, stress
47/85, programs 49/93, realapp 13/19, boundary 3/27, known-gaps
2/12. Densest: `nbody_unroll.py` (385), `nbody_soa.py` (153),
`int_stress.py` (147). Edges are an upper bound on exposure (seed
mirrors are balanced; an edge only leaks if the body-stored mirror
executes with a boxed value and the function goes native) — the
dynamic refcount probe is the precise instrument. Strategy recorded in
`rebuild/STATUS.md` §2026-12-26.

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