# C19 — `__pyc_eval__` pollutes `builtins` (test_xpickle)

Ticket: pyc registered an internal CFunction `__pyc_eval__` into `builtins`
at interpreter init. CPython's builtins has no such name. CPython's
`test_xpickle.py::test_builtin_functions` enumerates every builtin, pickles
each, and unpickles it in a plain-CPython worker subprocess, which cannot
resolve `builtins.__pyc_eval__` → 12 errors, exit 1 (oracle exit 0).
Observable divergence, not a test artifact.

## Reproduction (baseline, before fix)

`./compiler/tools/pyc $PYC_SYSROOT/lib/python3.14/test/test_xpickle.py
-o /tmp/opencode/c19/tx -O0`, run with `env -u LD_LIBRARY_PATH -u PYTHONPATH`:

    exit=1
    12 x ERROR: test_builtin_functions ... (name='__pyc_eval__', proto=0..5)
          (both PyPicklePython311Compat and CPicklePython311Compat classes)
    Ran 232 tests ... FAILED (errors=12, skipped=38)

Oracle (`$PYC_SYSROOT/bin/python3.14 test_xpickle.py`): exit 0,
`Ran 232 tests ... OK (skipped=38)`.

## The mechanism (read, then measured)

Two code-object paths carry `co_names = ("__pyc_eval__",)`:

1. **Function stub** (`make_func_code`, support.cpp): `co_consts[0]` is the
   cached `pyc_eval_fn()` CFunction; the stub bytecode is
   `RESUME; LOAD_CONST 0; PUSH_NULL; CALL 0; ...` — the helper is loaded by
   **identity**, no name resolution. Opcode bytes confirmed against the
   target: `0x52`=LOAD_CONST(82), `0x21`=PUSH_NULL(33), `0x34`=CALL(52),
   `0x80`=RESUME(128); LOAD_GLOBAL is 92 and appears nowhere in the stub.
   The comment at the consts site says the LOAD_CONST choice is deliberate:
   "no globals dict can shadow" it (LOAD_GLOBAL can, e.g. annotationlib's
   `_StringifierDict`).
2. **Module frame** (`pyc_rt_push_module_frame`): `co_consts = (Py_None,)`,
   same LOAD_CONST-shaped bytecode. The module body runs **native**
   (`body()` in `pyc_rt_main`); this code object is a placeholder for
   introspection (frames, tracebacks, line events). Its bytecode is never
   executed by ceval — were it, `LOAD_CONST 0` would load None and CALL it
   (pre-existing latent inconsistency; unchanged by C19, out of scope).

`co_names` on both shapes is a **marker**, not a resolution: `is_eval_stub`
(frame.cpp) keys the linetable unit convention (`kStubHeaderUnits + slot`)
off it. Module-level line events depend on that marker (mon probes below).

History: commit `18b1e41` ("eval: call __pyc_eval__") introduced
LOAD_GLOBAL-based stubs and the builtins registration together. A later
commit converted the stubs to LOAD_CONST + PUSH_NULL (the
`kStubHeaderUnits`/debugger-jump work) and wired `co_consts[0]`; the
builtins registration was left behind — vestigial.
## The load-bearing question (measured, not assumed)

Experiment: make `pyc_rt_install_helpers` a no-op (no `PyDict_SetItemString`
into builtins), recompile, run every gate. The runtime is compiled per
program by the driver, so no compiler rebuild was needed for the probe loop.

Result: **nothing broke.** Whatever needed the builtins entry would have
failed loudly (NameError / TypeError at the first call). Instead:

| gate | result |
|---|---|
| test_xpickle | exit 0, 0 `__pyc_eval__` errors, `OK (skipped=38)` — oracle parity |
| eval/exec probes (8) | all ok — see below |
| obs_* (5) | 5/5 byte-identical |
| TRACING corpus (4) | all ok |
| mon probes | mon_line 12018/12018, min_line 13/13, warm_line 78/78 — exact |
| `make -C verify fast` | 914/914, 100%, 912 byte-identical |
| nbody -O2 compile | 49.31 s (gate ≤ 180 s) |

So the **function-stub LOAD_CONST path covers everything**; the builtins
registration is vestigial. Neither the function-stub nor the module-frame
path resolves `__pyc_eval__` through globals/builtins.

### eval/exec probes (all ok, exit 0, oracle-identical)

`eval_min`, `exec_min`, `eval_in_func`, `eval_globals`, `compile_exec`,
`func_exec_code` (execs a compiled function's `__code__` through the stub —
the load-bearing eval path), `frame_builtins`, and the new
`probe_builtins` (below). Runner: `/tmp/opencode/c19/run_probe.sh`.

### Builtins-cleanliness probe (`/tmp/opencode/c19/probe_builtins.py`)

Under pyc: `hasattr(builtins, "__pyc_eval__")` is **False**; `sorted(dir(builtins))`
and its count (159) are **byte-identical to the oracle**; a module-level
`from builtins import *` pulls in **no** pyc-specific names. The only
`star_extra` entry is `__builtins__`, an `exec`-injected module attribute
that the oracle shows identically — `__pyc_eval__` is absent on both sides.
Probe stdout is byte-identical pyc-vs-oracle.

## The fix

`pyc_rt_install_helpers` (support.cpp) is now a documented no-op: it no
longer touches builtins. `entry.cpp` keeps calling the hook (the
support.hpp declaration is outside this ticket's file boundary; removing
the call would leave the defined function dead — see Coordination).

Why not delete the function outright: the only other references are the
declaration in `compiler/include/pyc/rt/support.hpp:237` (not in the
ticket's editable set) and the call in `entry.cpp:295`. A full removal
needs support.hpp edited; that is reported as a coordination need rather
than done out-of-boundary.

What is deliberately kept:
- `pyc_eval_fn()` / `pyc_eval_method` — still the function stub's
  `co_consts[0]`, loaded by LOAD_CONST identity. This is the mechanism.
- `pyc_eval_names()` and the `co_names = ("__pyc_eval__",)` marker on both
  code-object shapes — `is_eval_stub` keys the linetable unit convention
  off it; module-level line events depend on it. It is a marker string in
  a code object, never a builtins entry, so it does not pollute builtins
  and is not seen by builtin enumeration/pickling.

## Gates (final build, this branch)

- test_xpickle: exit 0, 0 `__pyc_eval__` errors, `OK (skipped=38)`;
  `Ran 232 tests` matches oracle; error count + exit code match.
- `make -C verify fast`: 914/914, 100.00%, 912 byte-identical (the 2
  STDERR_DIFFERS are the pre-existing harness_tmpdir / heap_address
  volatile collapses, not C19).
- obs_*: 5/5 byte-identical (obs_locals, obs_tracer, obs_getframe,
  obs_traceback, obs_unbound).
- TRACING corpus: loop_line_events, region_focus, c_trace_contract,
  int_trace_locals — all ok.
- P2d mon probes: mon_line 12018/12018, min_line 13/13, warm_line 78/78.
- eval/exec: 8/8 ok (incl. func_exec_code, the stub-eval path).
- Builtins-cleanliness: probe_builtins ok (hasattr False, names == oracle,
  `from builtins import *` adds nothing).
- nbody -O2 compile: 49.31 s (≤ 180 s).

## Coordination needs / left undone

- Full removal of the hook (function + `entry.cpp` call + the
  `support.hpp:237` declaration) needs support.hpp, which is outside this
  ticket's editable files. Left as a documented no-op instead.
- Pre-existing, out of scope, unchanged by C19:
  - The module-frame stub's `co_consts[0]` is `Py_None` while its bytecode
    is LOAD_CONST-shaped; if ceval ever executed it, it would CALL None.
    It never does (native module body). Latent, not triggered.
  - Stub code objects carry `co_names = ("__pyc_eval__",)`, observable via
    `sys._getframe(0).f_code.co_names` / `inspect` on a compiled function.
    Predates C19; it is the `is_eval_stub` marker; changing it is an
    A3/lowering concern.
