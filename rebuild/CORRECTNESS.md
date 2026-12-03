# Correctness plan

CHARTER order: correctness, completeness, performance. This file is the work
that remains on the first of those. Performance is [UNBOXING.md](UNBOXING.md).

Every item below was measured. Probes that currently fail live in
`verify/corpus/known-gaps/` and are in the PR gate so the published number
carries the gap.

## C1 — per-function Python frames (P0)

**Status: closed.** Not opt-in (I2). Frame probes live in `language/`.

**C1a** was eager `PyFrame_New` (59.88 ns/call, 2.43× slower than CPython).
**C1b** pushes `_PyInterpreterFrame` on the thread datastack via
`_PyThreadState_PushFrame`. `PyFrameObject` is created only if something
asks (`sys._getframe`); `_PyFrame_ClearExceptCode` takes ownership so it
does not dangle. Measured: `locals()` returns the dict, `incomplete=0`,
`FRAME_SPECIALS_SIZE == 10` on cp314. Function, module, and class bodies
all use this path.

**Done.** Nine frame probes in `language/`.

## C2 — compiled loops never offer the GIL (hang)

**Status: closed.** `pyc_rt_periodic` calls `_Py_HandlePending`, which
detaches the GIL only when another thread set `_PY_GIL_DROP_REQUEST_BIT`.
That is CPython's eval-breaker path, not unconditional SaveThread.
The one proved GIL-free region (a heap-free phi-`while`) calls
`pyc_rt_gil_maybe_release`, which does the same check and otherwise
returns still holding the GIL. Detail: [GIL.md](GIL.md).
Further GIL narrowing: [GIL.md](GIL.md).

Measured: `thread_starvation.py` matches CPython; `loop_periodic.py` still
matches; concurrency corpus 10/10; `test_syslog` 11/11 in 0.18s;
`test_logging` **finishes** in 25s (no deadlock). Unconditional
SaveThread/RestoreThread was the deadlock: it dropped the GIL on every
2048 iterations whether anyone was waiting.

## C3 — remaining language diffs that are not C1/C2

**Status: residual.** The gate record is `compiler/baseline-language.json`
(894/894 impactful). The 887/887 figure is the 2026-11-07 log.
`STDERR_DIFFERS` does not count against the rate. `frame_lineno_and_traceback.py` and
`test_with.py` match the sysroot, including caret columns
(`adc0c4e`). Two language-corpus stderr rows (`case_208.py`,
`case_209.py`) were not impactful on the 2026-10-02 fast gate and were
not re-diagnosed. Compiled functions fire PEP 669 `PY_START` / `PY_RETURN` / `PY_UNWIND`
from the trampoline, and Python-level calls fire `CALL` / `C_RETURN` /
`C_RAISE` (`profile_call_return.py`). `test_sys_setprofile`, `test_cprofile`,
and `test_pstats` match the sysroot when run as scripts.

Do not start "drive `Lib/test` under unittest" here. That is a completeness
increment and **will lower** the published I6 number; it is not a
correctness fix.

## Order

C1 and C2 closed. Unboxing may proceed.

## Locations — `instr_ptr` for traceback carets

**Status: the untraced steady state does not call `pyc_rt_set_lasti`.**
Each native function has an `i32` table, one entry per location slot.
Zero means unresolved; a resolved entry is `unit + 1`. The first visit
of a slot still calls. That call writes the unit it resolved, whether
the code object is an eval stub or an adopted one (`co_positions`).
The inline store does not guess `kStubHeaderUnits + slot`. A later
visit loads the word. If `pyc_rt_tstate` is null, or `c_tracefunc` is
set (including a tracer installed mid-call), the visit calls, so line
events, back-edge force, and debugger jumps stay in the runtime.
Otherwise the IR stores `instr_ptr` and, when a frame object exists,
`f_lineno`, from the offsets in `pyc_rt_loc_abi`. Quiet sites
(traceback, `FireException`, `quiet_loc`) use the same store and do
not fire a line. `__pyc_main` is entered with a null frame argument;
the store then uses `PyThreadState.current_frame`.

The table is per native function. It is filled against the code object
of the call that resolved the slot. Probes matched the sysroot:
`frame_lineno_and_traceback.py`, `traceback_firstline.py`,
`tb_caught.py`, `loop_line_events.py`, `c_trace_contract.py`,
`comp_inline_trace.py`. `make -C verify fast` after this change:
872/872, 870 byte-identical. `STDERR_DIFFERS` remains `case_208.py`
and `case_209.py`. No new profile. The 2026-10-02 `test_unicodedata.py`
figure in STATUS is the old per-line call.
