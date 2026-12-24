# P2d — CPython 3.14.7 sys.monitoring LINE firing rule (measured + source)

Base: this worktree at d2538f0. Oracle: `$PYC_SYSROOT/bin/python3`
(cp314-3.14.7-tier1). CPython source read at
`/home/joe/build/cpython-sysroot/Python-3.14.7` (the pinned target).

## 1. The mechanism (source)

LINE for `sys.monitoring` is delivered by the **INSTRUMENTED_LINE** opcode,
inserted into a code object's bytecode only while a LINE event is active for
some tool on that code:

- `Python/instrumentation.c:1510 initialize_lines()` marks which code units
  are *line starts*: the first instruction of each line at/after
  `_co_firsttraceable` (excluding RESUME, POP_ITER, END_FOR, END_SEND,
  END_ASYNC_FOR), plus every jump target that carries a line
  (`:1562-1608`: POP_JUMP_*, JUMP_FORWARD, FOR_ITER/SEND, JUMP_BACKWARD*),
  plus every exception-table handler that carries a line (`:1609-1631`).
- `force_instrument_lock_held()` (`:1775`) replaces the opcode at each marked
  unit with INSTRUMENTED_LINE (`MODIFY_BYTECODE`/`instrument_line`, `:795`),
  stashing the original opcode in `_co_monitoring->lines`.
- The eval loop's `TARGET(INSTRUMENTED_LINE)` (`generated_cases.c.h:7171`)
  calls `_Py_call_instrumentation_line(tstate, frame, this_instr, prev_instr)`
  unless `tstate->tracing` (inside a callback: no fire, just restore).

### The fire decision — `_Py_call_instrumentation_line` (instrumentation.c:1298)

1. `line` = line of `this_instr`; `prev_line` = line of `prev_instr` (the
   instruction *physically before* the INSTRUMENTED_LINE unit).
2. **Fire unless** (`prev_line == line` AND `prev_opcode` not in
   {RESUME, INSTRUMENTED_RESUME}). Same-line re-entry is silent; the first
   marked unit after RESUME always fires.
3. Tool set (`:1324`): per-unit `line_tools[i]` when allocated (multi-tool),
   else `interp->monitors.tools[LINE] | code->_co_monitoring->local_monitors
   .tools[LINE]` (global + per-code local events).
4. **settrace special case** (`:1331`): if bit `PY_MONITORING_SYS_TRACE_ID`
   (7, `pycore_instruments.h:27`) is set and `c_tracefunc != NULL`: honour
   `frame_obj->f_trace_lines`, set `what_event = LINE`, `tracing++`, call
   `c_tracefunc` directly with `f_lineno` staged, then **clear bit 7** from
   the tool set. A tracer error returns -1 *before* any tool fires.
5. Tool loop (`:1366`): each remaining tool 0..5 gets
   `callback(code, line)`. Error → -1 (propagates). `DISABLE` →
   `remove_line_tools(code, i, tool)` — the tool bit is cleared **for that
   code unit only** (persists until the tool's LINE transitions off→on or
   `restart_events()` re-instruments; docs/sys.monitoring.rst:307-330).

### No-LINE-while-exception-set

INSTRUMENTED_LINE sits at ordinary instruction positions reached by normal
dispatch; exception handlers are reached through the unwind path which takes
the exception out of the thread state first (`_PyErr_GetRaisedException`),
so the handler's own INSTRUMENTED_LINE fires with no exception set. frame.cpp
already encodes this (`maybe_line_trace`'s `PyErr_Occurred()` guard,
:422-430) and `pyc_rt_unwind_line`/`pyc_rt_fire_line` take the exception out
before firing. The monitoring path must keep the same guard.

## 2. settrace ≠ monitoring on same-line backward jumps (measured)

`/tmp/opencode/p2d/same_line.py` on the oracle:

```
f_oneline   (3-iter one-line loop):  settrace=6     monitoring=3
gen_oneline (1000-iter one-line):    settrace=1003  monitoring=3
f_multi / gen_multi (multi-line):    settrace=9/2003  monitoring=9/2003  (equal)
```

The extra settrace events are **not** INSTRUMENTED_LINE. `sys.settrace`
additionally enables tool 7's **JUMP** event (`set_monitoring_trace_events`,
legacy_tracing.c) whose callback `sys_trace_jump_func` (legacy_tracing.c:~700)
fires `PyTrace_LINE` for a **same-line BACKWARD jump** (forward jumps and
line-changing backward jumps return DISABLE: "Will be handled by target
INSTRUMENTED_LINE"). A monitoring-only tool never registers JUMP, so it never
gets those events: same-line back edge → **no LINE** for monitoring, LINE for
settrace. This is the "legacy jump handler" frame.cpp's force-slot comment
refers to — it models the *settrace* rule only.

## 3. Empirical rule table (oracle, /tmp/opencode/p2d/rule_table.py)

settrace vs monitoring LINE counts per shape (single call each):

```
SAME f_try_catch 17/17   SAME f_try_else 5/5     SAME f_with 14/14
SAME f_with_raise 23/23  SAME f_break_continue 17/17  SAME f_while 9/9
SAME f_nested 27/27      SAME f_if_elif 19/19    SAME f_gen 7/7
DIFF f_comp 5/1  (one-line list comp = same-line back edge, §2)
SAME f_raise_catch 17/17
```

So the two mechanisms agree everywhere except same-line backward jumps,
where settrace fires per iteration and monitoring does not.

## 4. Consequence for pyc (the gate to implement)

pyc's `set_lasti_impl` already computes CPython's unit rule (`do_fire`):
normal = fire on line change (fresh frame always fires); `force` (back-edge
slot) = fire on same line only (the settrace jump-adapter case); `always`
(unwind cleanup) = fire. The monitoring path must fire with:

- normal/`always` updates: same `do_fire` as settrace (rule §1.2),
- `force` slot: **never** for monitoring (§2 — that slot exists for the
  settrace JUMP adapter only),
- tool set: global `monitors.tools[LINE]` OR per-code
  `local_monitors.tools[LINE]` (version-checked), **minus bit 7** (pyc
  delivers settrace LINE via `maybe_line_trace`, mirroring §1.4's clear),
- guards: no fire while `PyErr_Occurred()`, while `ts->tracing`, or for
  `CO_NO_MONITORING_EVENTS` code (all already precedent in frame.cpp),
- ordering: settrace special case first; its error suppresses the tool loop
  (§1.4/§1.5); callback args `(code, line)`; DISABLE removes the tool for
  that code unit (pyc keeps its own per-(code,unit) disabled set; CPython's
  `line_tools` is not consulted because pyc-fired DISABLEs never touch it and
  ceval-built `line_tools` is usually absent for pyc code objects).

Known residual divergence (recorded, not waved): CPython re-enables a
DISABLEd LINE unit when the tool's LINE transitions off→on or on
`restart_events()`; pyc's disabled set persists until the code object is
destroyed. Reachable only by programs that DISABLE inside a LINE callback
and then re-enable; no Lib/test 3.14 test does this for LINE (the LINE tests
use a Recorder whose `disable` flag stays False; the DISABLE tests use
PY_START).