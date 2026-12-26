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

## C4 — native `i * j` wraps instead of becoming a bignum

**Status: closed.** Files: `compiler/src/lower.cpp` only.

`i = 0` records `int_bounds_[i] = {0,0}`. `try_aug_int` updates the SSA
value and does not update that bound. A later `i * i` still sees `{0,0}`,
so `emit_int_rvalue` sets `IntMulOvf.text = "nsw"`. Codegen then emits
`mul nsw` with no overflow branch. Clang `-O2` deletes the following
checked add and boxes the wrapped product with `PyLong_FromLongLong`.

Native code runs on the third call of a function (`kWarmupCalls = 2` in
`compiler/src/rt/support.cpp`). The first two calls are ceval and match.
The third call of `verify/corpus/language/int_aug_mul_overflow.py` prints
`-2199023255551` instead of `(2**40 - 1) ** 2`. Do not change the warmup.

**Fix.** A bound recorded before a loop does not describe the values
inside or after that loop. Before lowering a `while` or `for` body, drop
`int_bounds_` for every name the loop writes, and do not restore the
pre-loop bound when the loop ends. The `for`-range index bound installed
by `RangeBoundScope` is a real proof for that index; leave it in place.
After this, `expr_i64_bounds` must not call a product of those names a
fit, and `emit_int_rvalue` must not set `nsw` on it. The existing
`llvm.smul.with.overflow` deopt and the boxed redo stay. Do not turn the
fitting loop into a boxed loop to make the probe pass.

**Also in this fix, nothing else.** Do not defer `PyLong_FromLongLong`
on `IntStore`. That mirror is why a fitting native `s += i * j` is still
about as slow as ceval; it is the next slice, and it has to keep
`int_frame_observe.py` matching. Do not edit `codegen.cpp` or
`support.cpp`.

**Done.** `int_aug_mul_overflow.py` matches the sysroot on all three
prints at `-O0` and `-O2`. `int_aug_mul_fit.py` and `int_frame_observe.py`
still match. `make -C verify fast`: 876/876 impactful, 874 byte-identical.
The two `STDERR_DIFFERS` rows are the existing `case_208.py` /
`case_209.py`. A pre-loop `{0,0}` bound is dropped for every name a
`while` or `for` writes, and it is not restored when the loop ends. The
const-range `for` index proof stays. The product uses
`llvm.smul.with.overflow` and the boxed redo.

## C5 — int locals stay unboxed until something can observe them

**Status: closed.** Files: `compiler/src/codegen.cpp`,
`compiler/src/rt/support.cpp`, `compiler/src/rt/frame.cpp`,
`compiler/include/pyc/rt/support.hpp`.

`emit_int_store_i64` writes the i64 slot and then always calls
`PyLong_FromLongLong` plus `pyc_rt_store_local`. On a fitting native
`s += i * j` (third call, n=2000, `-O2`, LTO off) that mirror is the
cost: about 0.11s versus CPython 0.13s. The multiply is already an
unboxed overflow op (C4). Do not box the local on the steady path.

**Fix.** An `IntStore` of an i64 updates the slot and a per-slot dirty
flag. It does not call `PyLong_FromLongLong`. Publish dirty slots by
the existing `PyLong_FromLongLong` + `pyc_rt_store_local` +
`pyc_rt_decref` sequence, then clear the flag. Publish only at an
observe point:

- Before a call that can run Python or read the frame (`emit_call`,
  `LookupMethod`, `IsTrue`, `IterNext`, `Unpack`, `Raise`, imports,
  class build, and any other emitted libpython / `pyc_rt_*` call).
- On the untraced `set_lasti` slow path (cache miss or a tracer),
  before the call. The inline fast store does not publish. Cold
  landing pads do not publish: an exception is already set, and the
  raise or call that started the unwind already published.
- On `Return` and `ReturnErr`.
- On the boxed edge of an int overflow, negation, or failed unbox,
  before leaving the unboxed op.
- Before `pyc_rt_handle_pending`, and only on the tick that runs
  handlers. `pyc_rt_periodic` stays every 2048 (`kWarmupCalls` is
  unrelated; do not change it). Split the counter into
  `pyc_rt_periodic_due`, which uses that same counter and does not
  run handlers. Codegen emits due, publishes only when it returns 1,
  then `pyc_rt_handle_pending`. The i32 result and the error edge stay
  what `pyc_rt_periodic` returns today. Do not publish on the 2047
  ticks that return 0.
- Before `pyc_rt_gil_maybe_release`, and only when
  `pyc_rt_gil_drop_requested` says another thread set the drop bit.
  Publish, then call `maybe_release`, while the GIL is still held.
  When the bit is clear the result is 0 and nothing is published.
  `pyc_rt_gil_acquire` does not publish.

A publish uses the same unchecked `PyLong_FromLongLong` as
`emit_frame_store_i64` does today. A boxed `StoreLocal` of an int
local still writes the frame and clears the dirty flag, because the
object it stores is the value.

These calls do not publish and must not grow a `PyLong_FromLongLong`:
`pyc_rt_incref`, `pyc_rt_decref`, `pyc_rt_unbox_int`,
`pyc_rt_gil_acquire`, `pyc_rt_gil_release`, and the publish sequence
itself.

`del` of a name drops it from `int_locals` in `scope.cpp`. Do not
build a delete path for this slice.

**Also in this fix, nothing else.** Do not edit `lower.cpp`. Do not
mark more loops GIL-free, and do not drop the GIL around a publish.
Do not emit `nsw` without a fit proof. Do not change the two-call
warmup. Do not unbox floats or lists. A fitting inner loop with no
tracer, no call, and no waiting thread must not call
`PyLong_FromLongLong` on its backedge.

**Done.** An `IntStore` writes the i64 and a dirty flag. Publish runs
only at an observe: a call that can run Python, the `set_lasti` slow
path, return, the overflow edge, `pyc_rt_periodic_due` when it returns
1, and `pyc_rt_gil_drop_requested` when another thread set the drop
bit. The five probes match at `-O0` and `-O2`. `make -C verify fast`:
878/878 impactful, 876 byte-identical. `make -C verify verify`:
900/900 impactful, 898 byte-identical. The two `STDERR_DIFFERS` rows
are still `case_208.py` / `case_209.py`. On this host, five wall-clock
runs of a 3-call `kern(2000)` at `-O2` with LTO off: pyc 0.05s (one
cold run 0.07s) versus CPython 0.13–0.15s. The same program before
this slice was about 0.11s versus 0.13s. The steady backedge does not
call `PyLong_FromLongLong`.

## C6 — float temporaries and accumulators of `+` `-` `*`

**Status: closed.** Files: `compiler/include/pyc/ir/ir.hpp`,
`compiler/src/ir.cpp`, `compiler/src/scope.cpp`,
`compiler/src/lower.cpp`, `compiler/src/codegen.cpp`,
`compiler/src/rt/support.cpp`, `compiler/include/pyc/rt/support.hpp`.

`dx`, `dy`, `s += ...` in the numeric kernels are still boxed
`PyFloat` operations. `Float64` exists on `ir::Type` and is unused.
There is no float local set.

**Fix.** A local is a float local when every binding is a float
expression and the name is not a parameter, a cell, a comprehension
target, or an `int_local`. A float expression is a `ConstFloat`, a
name that is itself a float local, unary `+`/`-` of a float
expression, or `+` `-` `*` whose leaves are only those, plus `Call`
and `Subscript` (unboxed at runtime). `AugAssign` of `+` `-` `*` may
have that same shape of value. Anything else drops the name: `/`,
`//`, `%`, `**`, an int or string literal, an attribute, a list
display, an unpacking target. A function that reads `locals`, `vars`,
`eval`, `exec`, or `dir` gets no float locals, same as `int_locals`.

Lower those names into a tagged slot (`double`, boxed object, state,
dirty), parallel to the int slot. State 1 is a machine double this
compiler produced. Loading state 2, or a `Call` / `Subscript` /
non-candidate name used as an operand, calls `pyc_rt_unbox_float`:
1 only for `PyFloat_CheckExact` (not a subclass, not an int, not
`bool`). On 0, that operation takes the existing boxed
`PyNumber_Add` / `Subtract` / `Multiply` path, once, with the
operands already evaluated. The boxed result is stored back through
the same slot: exact float becomes state 1, anything else state 2.

`+` `-` `*` of two doubles is `fadd` / `fsub` / `fmul` with no
`fast`, `nnan`, `ninf`, `nsz`, or `reassoc` flag. A float constant
that becomes a machine operand is the IEEE hex of the `ConstFloat`
already in the AST, not `%.17g`. Unary minus is `fneg` (or
`fsub -0.0, x` if that is the only form that keeps the sign of zero
identical to CPython; the signed-zero probe is the judge).

Publishing matches C5. A float store sets the dirty flag and does not
call `PyFloat_FromDouble`. The existing observe points publish dirty
float slots with `PyFloat_FromDouble`, `pyc_rt_store_local`, and
`pyc_rt_decref`, then clear the flag. Cold landing pads still do not
publish. Do not publish on the 2047 idle periodic ticks or on a GIL
check that does not drop.

**Also in this fix, nothing else.** Do not unbox list or tuple
storage. Do not turn `**` or `/` into a libm call. Do not coerce an
int to a double on the fast path. Do not mark any new loop GIL-free.
Do not change the warmup. Do not emit `nsw` changes. A failed unbox
is the boxed number protocol, never a wrong value.

**Done.** A float local is a tagged double slot. `+` `-` `*` and unary
minus of those slots are bare `fadd` / `fsub` / `fmul` / `fneg`, with
IEEE hex immediates and no fast-math flags. A value that is not an
exact `PyFloat` deopts that operation to `PyNumber_*`. Dirty slots
publish with `PyFloat_FromDouble` at the C5 observe points. `/`, `**`,
and list storage stay boxed. The seven float probes match the sysroot
at `-O0` and `-O2`. `int_aug_mul_overflow.py` and `int_frame_observe.py`
still match at `-O2`. `make -C verify fast`: 885/885 impactful, 883
byte-identical. `make -C verify verify`: 907/907 impactful, 905
byte-identical, nothing regressed against the previous 894. That run
is now `compiler/baseline-language.json`.
The two `STDERR_DIFFERS` rows are still `case_208.py` / `case_209.py`.
On hal9k, the smoke harness (`-O2`, 1 warmup + 7 runs, medians) after
this slice: nbody 1.299s versus CPython 1.738s (1.34×), spectralnorm
1.082s versus 1.455s (1.34×). Stdout matched. Those ratios sit in the
same band as the pre-C5 smoke on this host.

## C7 — exact `/` stays a double

**Status: closed.** Files: `compiler/include/pyc/ir/ir.hpp`,
`compiler/src/ir.cpp`, `compiler/src/scope.cpp`,
`compiler/src/lower.cpp`, `compiler/src/codegen.cpp`.

CPython `float_div` (sysroot 3.14.7 `libpython`, `float_div`) converts
an exact float or an int, raises `ZeroDivisionError: division by zero`
when the divisor compares ordered-equal to `0.0` (both signs; a NaN
divisor is unordered and is not that error), then does IEEE division.
Overflow and `inf/inf` are returned floats, not exceptions.
`int / int` is not that operation. It matches IEEE division only when
both integers lie in `[-2**53, 2**53]`, where every integer is an exact
double. A 54-bit integer divided by 3 is
`3002399751580331.0` from `int / int` and `3002399751580330.5` from
`float(int) / float(int)`.

**Fix.** `/` of values already proved exact may stay a machine double.

- Two doubles: `fcmp oeq` of the divisor against `0.0`, then plain
  `fdiv` with no `fast`, `nnan`, `ninf`, `nsz`, or `reassoc` flag.
  Ordered-equal, including `-0.0`, takes the existing boxed
  `PyNumber_TrueDivide` on the operands already evaluated. That call
  raises. A NaN divisor falls through to `fdiv` and the result is NaN.
- An `i64` in `[-2**53, 2**53]` converts with `sitofp` and then uses the
  same division. Outside that closed range, or on any value that is not
  an exact float or an int local or a const int, the operation stays
  `PyNumber_TrueDivide`. Do not `sitofp` a wider int. Integer `0` is in
  range; it converts to `0.0` and the zero check raises through the
  boxed call.
- A float local may be bound by this `/`, including `s /= x`, when both
  sides qualify. The quotient is stored as a dirty double. It is not
  boxed until an observe point. `//`, `%`, and `**` still drop the name.

**No result pool.** The 12.5e6 `mat` evaluations in spectralnorm are
calls. Each live quotient is one value, not one slot per trip. A
pre-sized pool of `PyFloat` objects, or writing `ob_fval` of a recycled
object, aliases any value the caller stores (`xs.append(mat(i, 1))`
must keep distinct objects). CPython already recycles a dead float
through a freelist of 100 (`Py_floats_MAXFREELIST`). Do not add a pool,
do not mutate a float object, and do not allocate a trip-count buffer.
Do not inline `mat` and do not change the call ABI in this slice: a
direct double return drops `mat`'s frame from tracebacks and tracers.
The return of a real call stays one `PyFloat_FromDouble`.

**Also in this fix, nothing else.** Do not unbox list or tuple storage.
Do not unbox parameters. Do not mark any new loop GIL-free. Do not
change the warmup. Do not emit `nsw` changes. A failed exactness check
is the boxed number protocol, never a wrong value.

**Done.** `FloatDiv` is `fcmp oeq` against `0.0`, then plain `fdiv`.
Ordered-equal, including `-0.0`, publishes dirty slots and calls
`PyNumber_TrueDivide`. A NaN divisor divides. An `i64` in
`[-2**53, 2**53]` is `sitofp` and then the same division; a wider int
stays boxed. The quotient of a float local stays a dirty double. No
pool, no inlining, no call-ABI change. `mat` still selects no float
locals, because its parameters are not int locals. The six division
and float probes match the sysroot at `-O0` and `-O2`, and
`int_aug_mul_overflow.py` still matches at `-O2`. `make -C verify
fast`: 889/889 impactful, 887 byte-identical. `make -C verify verify`:
911/911 impactful, 909 byte-identical, nothing regressed against
the previous 907. That run is now `compiler/baseline-language.json`.
The two `STDERR_DIFFERS` rows are still `case_208.py` and
`case_209.py`.

## C8 — a name is a float leaf

**Status: closed.** Files: `compiler/src/scope.cpp`,
`compiler/src/lower.cpp`.

`dx = x1 - x2` in `advance` does not select `dx`. The `for` unpack
calls `bind` with no value, so `x1` and `x2` are dropped. A `+` `-` `*`
leaf is a float constant, a name that is already a float local, a call,
or a subscript. A plain name is not a leaf, so the subtraction is not
a float expression. Call and subscript already unbox with
`pyc_rt_unbox_float`.

**Fix.** A name that lives in a local slot of this function is a leaf
of `+` `-` `*` and a div operand, including a parameter and an unpack
target. It does not have to be a float local. An int local is not a
leaf (no `sitofp` on `+`). A cell or free variable is not a leaf.
Lowering loads the object and uses the existing unbox. Exact float:
the operation is `fadd` / `fsub` / `fmul` / `fdiv` and the result can
be a float local. Anything else: that one operation is `PyNumber_*`
and the slow store is the existing boxed `store_name`. The unpack
target stays an object slot. Do not unbox list or tuple storage.

`dx = x1 - x2` then selects `dx`. `mag = ... ** -1.5` still does not
select `mag`.

**Also in this fix, nothing else.** Do not add `**`. Do not change
`//` or `%`. Do not inline. Do not change the call ABI, the warmup,
or which loops are GIL-free. Do not emit `nsw` changes. A failed
unbox is never a wrong value.

**Done.** A local slot, including a parameter and an unpack target, is
a leaf of `+` `-` `*` and `/`. An int local, a cell, and a free
variable are not. The name is loaded and unboxed with
`pyc_rt_unbox_float`. The arithmetic result may be a float local. The
unpack target stays an object. A miss stores the `PyNumber_*` result
through `store_name`. `floatlocals kern: dx dy dz` on
`float_name_unpack.py`. `advance` selects `dx dy dz b1m b2m` and does
not select `mag` or `x1`. The five probes match the sysroot at `-O0`
and `-O2`, and `int_aug_mul_overflow.py` still matches at `-O2`.
`make -C verify fast`: 892/892 impactful, 890 byte-identical.
`make -C verify verify`: 914/914 impactful, 912 byte-identical, 3
cases ahead of the 911 baseline, nothing regressed. That run is now
`compiler/baseline-language.json`. The two `STDERR_DIFFERS` rows are
still `case_208.py` and `case_209.py`. A later hal9k `-O2` smoke of this commit was nbody
1.294s versus 1.735s (1.34×) and spectralnorm 1.100s versus 1.460s
(1.33×).

## C9 — exact float `**`

**Status: closed.** Files: `compiler/include/pyc/ir/ir.hpp`,
`compiler/src/ir.cpp`, `compiler/src/scope.cpp`,
`compiler/src/lower.cpp`, `compiler/src/codegen.cpp`,
`compiler/tools/check_ir_wellformed.py`.

`mag = dt * ((dx*dx + dy*dy + dz*dz) ** -1.5)` does not select `mag`.
`**` is not a float expression, so the power is `PyNumber_Power` and
the name is dropped. `dx`, `dy`, and `dz` are already float locals.

CPython 3.14.7 `float_pow` (`Objects/floatobject.c` at tag v3.14.7)
handles the non-finite cases itself, then calls libm `pow` only for a
finite positive base other than 1. Measured on this sysroot: a positive
finite power such as `(1.25**2 + 0.5**2 + 0.25**2) ** -1.5` is a float;
`1e308 ** 2` and `1e-300 ** -1.5` raise `OverflowError` whose text is
the errno message; `1e-300 ** 2` is `+0.0` with no exception;
`0.0 ** -1.5` and `(-0.0) ** -1.5` raise `ZeroDivisionError: zero to a
negative power`; `(-0.0) ** 3.0` keeps the sign; `nan ** 0` and
`1.0 ** nan` are `1.0`; `2.0 ** nan` is nan; `2.0 ** inf` and
`inf ** 2.0` are successful infinities; `(-2.0) ** -1.5` is complex;
`(-2.0) ** 3` is the float `-8.0`; `2 ** 10` and `(-2) ** 3` stay
`int`. A subclass that overrides `__pow__` or `__rpow__` must run
that method. `pow(x, y, z)` is a call, not this operator.

**Fix.** `**` of two exact floats may stay a machine double when the
runtime guards match `float_pow`'s libm domain.

- Both operands are exact floats, by the same unbox as `+` (`PyFloat_CheckExact`). A slot leaf unboxes. An int local, a const int, a cell, and a free name are not power operands. No `sitofp`. `2 ** 10` stays `PyNumber_Power`.
- `FloatPow` is a terminator, same shape as `FloatDiv`: `target` is the double, `target_else` is the boxed `PyNumber_Power` (third argument `None`). `**=` uses `PyNumber_InPlacePower` on that edge. Publish dirty slots on the else edge before the boxed call.
- Guards, with no `fast`, `nnan`, `ninf`, `nsz`, or `reassoc` flag. Base `fcmp ogt` `+0.0` (this rejects NaN, `+0.0`, and `-0.0`). Exponent is finite (`ord`, and `fabs` is not inf). Base `fcmp oeq` `1.0` yields the double `1.0` and does not call `pow`. Otherwise call libm `pow` (`declare double @pow(double, double)`), not `llvm.pow`: LLVM will not set `errno`, and clang's `-fno-math-errno` drops it. Do not read `errno`. After `pow`, a NaN or an infinity takes `target_else`. Any other result, including `+0.0` from underflow, is the value. Non-finite inputs never reach `pow`; the boxed call returns their infinities and their `1.0` results.
- The power is a float expression when both operands are float expressions or slot leaves under the C8 leaf rule. The result may be a float local, including `s **= e`. `advance` then selects `mag`. A negative base, a zero base, and an overflow stay on the boxed call, so the stored value may be a complex or the call may raise. The unpack target stays an object.
- Add `float.pow` to the wellformed terminator regex. The regex must list every `ir::is_terminator` operator, including the float terminators it already omitted.

**Also in this fix, nothing else.** Do not unbox list or tuple storage.
Do not change `//` or `%`. Do not inline. Do not change the call ABI,
the warmup, or which loops are GIL-free. Do not emit `nsw` changes.
A failed guard is the boxed number protocol, never a wrong value.

**Done.** `FloatPow` requires an exact-float base ordered-greater than
`+0.0` and a finite exponent. A base of `1.0` yields `1.0` without
calling `pow`. Otherwise the call is libm `pow` with no fast-math
flags. A NaN or an infinity result publishes dirty slots and calls
`PyNumber_Power` (or `PyNumber_InPlacePower` for `**=`) with a `None`
modulus. `floatlocals kern: dx dy dz mag`. `advance` selects
`b1m b2m dx dy dz mag`. The `-O2` LLVM of `float_pow_mag.py` contains
`call double @pow` and no `llvm.pow`. The three probes match the
sysroot at `-O0` and `-O2`, and `int_aug_mul_overflow.py` still matches
at `-O2`. `make -C verify fast`: 895/895 impactful, 893 byte-identical.
`make -C verify verify`: 917/917 impactful, 915 byte-identical, 3 cases
ahead of the 914 baseline, nothing regressed. The two `STDERR_DIFFERS`
rows are still `case_208.py` and `case_209.py`. The baseline was not
refreshed. No nbody timing was taken.

## C10 — exact float `+=` / `-=` into a subscript

**Status: closed.** Files: `compiler/src/lower.cpp` only.

`v1[0] -= dx * b2m` loads the list element and calls
`PyNumber_InPlaceSubtract`. `dx * b2m` is already a float expression,
and the element in `advance` is an exact float, but the update still
boxes both sides. The same shape is `r[0] += dt * vx`.

Measured on sysroot CPython 3.14.7. The evaluation order of
`base()[key()] -= rhs()` is base, key, `__getitem__`, rhs,
in-place op, `__setitem__` on that same base and key. An index error
does not evaluate the right-hand side. The base expression runs once.
`[1] += [2]` mutates the inner list and keeps its identity; a float
subtraction stores a new object and leaves the previous object
unchanged. A float subclass `__isub__` runs. An exact float minus a
subclass that defines `__rsub__` runs `__rsub__` and does not do IEEE
subtraction. An int element becomes a float through the number
protocol. `-0.0 - 0.0` stays `-0.0`.

**Fix.** A subscript augmented add or subtract whose right-hand side
is already a float expression may use `fadd` / `fsub`.

- Evaluate the base and the key once. `PyObject_GetItem` next. Only if
  that succeeds, evaluate the right-hand side with the existing float
  lowering. Then unbox the item with `PyFloat_CheckExact`.
- Both exact: `FloatAdd` or `FloatSub`, no fast-math flags, then
  `PyFloat_FromDouble` and `PyObject_SetItem` of that new object.
  Publish dirty floats before the boxed calls, as the other float
  edges do.
- Any other item or right-hand side: `PyNumber_InPlaceAdd` or
  `PyNumber_InPlaceSubtract` on the object `GetItem` already returned,
  then `SetItem`. Do not call `GetItem` again. Do not use the binary
  operator. A list element must keep its identity when it extends.
- Attribute targets, other operators, and a right-hand side that is
  not a float expression stay on the existing path. A bare name is
  not a float expression. Do not change the leaf rules.

**Also in this fix, nothing else.** Do not give the list an unboxed
layout, a tile, or a cached double. Do not write `ob_fval` of the old
element. Do not inline. Do not change the call ABI, the warmup, which
loops are GIL-free, or `nsw`.

**Done.** Subscript `+=` and `-=` of a float expression load the item
once, then `fadd` or `fsub` into a new float when both sides are exact.
Anything else is `PyNumber_InPlaceAdd` or `PyNumber_InPlaceSubtract`
on that same object. The list stays an array of objects. The `-O2`
LLVM of `float_list_update.py` has 3 `fsub` and 6 `fadd`, each stored
with `PyFloat_FromDouble`, and no fast-math flags. `kern`'s
`co_varnames` stay `(v, dx, b)` when the function has no float local;
the scratch name is only an alloca flag. The three probes match the
sysroot at `-O0` and `-O2`, and `int_aug_mul_overflow.py` still matches
at `-O2`. `nbody.py 200` matches the sysroot. `make -C verify fast`:
898/898 impactful, 896 byte-identical. `make -C verify verify`:
920/920 impactful, 918 byte-identical, 6 cases ahead of the 914
baseline, nothing regressed. The two `STDERR_DIFFERS` rows are still
`case_208.py` and `case_209.py`. The baseline was not refreshed. No
nbody timing was taken.

## C11 — int parameters in registers

**Status: closed.** Files: `compiler/src/scope.cpp`, `compiler/src/lower.cpp`.

`mat` in `verify/perf/workloads/spectralnorm.py` is
`return 1.0 / ((i + j) * (i + j + 1) / 2 + i + 1)`. Precedence makes
that `1.0 / ((((i + j) * (i + j + 1)) / 2) + i + 1)`. N is 500, so the
indexes in that program are `0..499` and the product fits in both i64
and the 53-bit mantissa. The compiler still boxes every operator.
`int_locals` inserts every slot and then erases the whole `slotnames`
vector. That vector is the named parameters plus `*args` and
`**kwargs`, so a parameter never becomes an int local. The comment
there says unboxing a parameter would require proving every caller.
That is the wrong fence: the argument object stays in the frame slot,
and `IntLoad` / `pyc_rt_unbox_int` (`PyLong_CheckExact`, then
`PyLong_AsLongLongAndOverflow`) already fails closed.

Stopping the erase is not enough. `lower_binop` always calls
`PyNumber_*`. `is_int_expr` already accepts a const i64, an int local,
`+` `-` `*` of those, and unary `+`/`-`, and `emit_int_rvalue` already
emits `IntAddOvf` / `IntSubOvf` / `IntMulOvf` / `IntNegOvf`. Nothing
connects a value-position expression to that path, so `return (i + j)`
still boxes at the add. `is_div_operand` accepts an int-local name and
an exact const int, not a sum of them, so `(i + j) * (i + j + 1) / 2`
is not a float expression. `is_float_leaf` does not accept an int
local or a const int, so that quotient `+ i + 1` is not one either.
`return` of a float name must stay a load of that object. `return` of
a bare parameter must stay `LoadLocal`.

**Fix.** A named parameter may stay an int candidate. An int
expression stays i64 across the operators that already have an
overflow check, and becomes a double only inside the existing exact
range.

- In `int_locals`, keep a posonly, positional, or keyword-only
  parameter that survives the rules already there: a non-int
  assignment, `del`, `global`, `nonlocal`, a capture, a comprehension
  target, or any read of `locals` / `vars` / `eval` / `exec` / `dir`
  drops it, the same as any other local. Still erase the `*args` name
  and the `**kwargs` name. `function_locals` must still see the full
  slot list. Do not re-insert a name the other rules dropped. The dump
  under `PYC_DUMP_INTLOCALS` and the set published on the function use
  the same predicate.
- Do not make a parameter a float local. `float_locals` keeps erasing
  parameters. An int local is still not a float local.
- A value-position `+` `-` `*` (and unary `+`/`-`) whose operands are
  int expressions uses `emit_int_rvalue`. Box once, with the existing
  `IntBox`, where the value has to be an object. A failed unbox or an
  i64 overflow uses `PyNumber_*` for that operation. This shape has no
  calls and no subscripts, so the existing deopt that re-lowers the
  expression is sound. Do not run both the fast op and the slow op.
- That same int expression is a div operand, and a leaf of float
  `+` `-` `*` . It is not a leaf of `**`. Scope and lowering accept
  the same shape. A const int already in `[-2**53, 2**53]` is a leaf
  of those three float ops, so `+ 1` does not drop the expression.
- Where the i64 feeds `/` or float `+` `-` `*`, range-check that
  temporary the way `emit_int_name_fval` range-checks a name. Sitofp
  only for a value in `[-2**53, 2**53]` (`kI64ExactDouble` counts).
  Outside that range, box the i64 and use `PyNumber_*`. On i64
  overflow, do not sitofp; use `PyNumber_*` on the Python values.
  Integer `//` is unchanged. `i / 3` with `i == 2**53 + 1` is the
  integer quotient rounded to a float, not `float(i) / 3`.
- The float fast path is the existing one: `fcmp oeq` against `0.0`
  then plain `fdiv`, and `fadd` / `fsub` / `fmul` with no fast-math
  flags. A float expression in value position boxes once with
  `PyFloat_FromDouble`. A name that is already a float local still
  loads as that object when it is the whole value.
- `//`, `%`, `**`, shifts, and bitwise ops stay on `PyNumber_*`. Do
  not teach `emit_int_rvalue` those operators. A parameter that is an
  int candidate and is only used that way still loads as an object.
- Bool fails `PyLong_CheckExact`. An int subclass fails it, so
  `I.__add__` runs. A str parameter used in `+` takes `PyNumber_Add`.
  `return i` of a non-int is the same object that was passed.

**Also in this fix, nothing else.** Do not change the call ABI. Do
not inline `mat`. Do not return a raw double. Do not emit `nsw`
without a fit proof; a parameter has no bounds. Do not mark a new
loop GIL-free. Do not change the warmup. Do not unbox list or tuple
storage, and do not write `ob_fval`. Do not edit `codegen.cpp` or
`rt/support.cpp`. Lambdas are not given a separate analysis.

**Done.** A named parameter stays an int candidate. `*args` and
`**kwargs` stay out. `PYC_DUMP_INTLOCALS` on `int_param_mat.py` prints
`intlocals mat: i* j*` and no float locals for `mat`. The `-O2` LLVM
of that function has 3 `llvm.sadd.with.overflow.i64`, 1
`llvm.smul.with.overflow.i64`, 2 `sitofp`, 2 plain `fdiv`, 2 plain
`fadd`, and `PyFloat_FromDouble` on the return. `PyNumber_Add` is on
the overflow and unbox edges. There is no `nsw` and no fast-math
flag. A value-position float unbox inserts the `.pyc.float.scratch`
alloca flag when the function has no float local. That name is not a
`co_varname`. The four new probes match the sysroot at `-O0` and
`-O2`, and `int_aug_mul_overflow.py`, `float_plus_int.py`, and
`int_true_div.py` still match at both. `nbody.py 200` and the
spectralnorm workload match the sysroot. `make -C verify fast`:
902/902 impactful, 900 byte-identical. `make -C verify verify`:
924/924 impactful, 922 byte-identical, nothing regressed. The two
`STDERR_DIFFERS` rows are still `case_208.py` and `case_209.py`.
That run is now `compiler/baseline-language.json`. A later spectralnorm
timing on this host was 1.088s versus 1.450s (1.33×), the same ratio
as the C8 smoke. The perf baseline was not replaced.

## C12 — a float call feeds its double to the caller

**Status: closed.** Files: `compiler/src/lower.cpp`,
`compiler/src/codegen.cpp`, `compiler/src/rt/support.cpp` if the
trampoline needs a second entry, and `compiler/include/pyc/ir/ir.hpp`
if the call needs a new opcode. Not `scope.cpp`.

`s += mat(i, j) * a[j]` in `mul` and `at` is already a float
expression. `s` is a float local. The product unboxes the call result
and the list element, then `fmul` and `fadd`. Measured on the current
`-O2` LLVM of that loop: `fmul` and `fadd` are present, and so are
`pyc_rt_call`, `PyObject_GetItem`, and `PyFloat_FromDouble`. `mat`
still returns a pointer. The caller boxes nothing it computed; it
unboxes the object `mat` just built. After C11, spectralnorm on this
host was 1.088s versus 1.450s (1.33×), the same ratio as before the
indexes were in registers.

A CPython slice of the same trip count put 12.5e6 calls of `mat` at
1.218s and the same expression inlined, still boxed, at 1.095s. The
call itself is about a tenth of a second. The statement that can move
the program is the quotient arriving as a double.

**Fix.** A call used as a float operand may receive the callee's
double. The callee keeps its own frame.

- The callee qualifies only when this compilation lowers it, the call
  is a plain positional call of that function by a name that is not
  assigned, deleted, or closed over, and every `return` value is an
  arithmetic float expression. A bare name does not qualify: `return s`
  of a float local is that object. A function with a free variable, a
  decorator, `*args`, `**kwargs`, or a return that is not that
  arithmetic expression does not qualify. A call with keywords, a
  star, or the wrong number of arguments stays `pyc_rt_call`.
- On the success path the float operand is that double. There is no
  `PyFloat_FromDouble` of the result and no `FloatUnbox` of it. The
  existing object entry is unchanged: a caller that needs an object
  still gets a new float from `PyFloat_FromDouble`, and the vectorcall
  trampoline still returns a pointer. The first two calls are still
  the warmup ceval calls. Do not change `kWarmupCalls`.
- The double entry runs on the callee's frame, the same frame a
  traceback already names. `1.0 / j` with `j == 0` raises
  `ZeroDivisionError` inside the callee, and the traceback names the
  callee. Do not inline the body into the caller. Do not call the
  native body with the caller's frame.
- An exception from the callee propagates once. Do not also run the
  object call. Arguments are evaluated once.
- The other operand is unchanged. `a[j]` stays `PyObject_GetItem` and
  the existing exact-float unbox. Do not specialize list layout, do
  not write `ob_fval`, and do not give the list an unboxed array.
- No fast-math flags. No new GIL-free loop. No `nsw` without a fit
  proof.

**Done.** A qualifying call used as a float operand takes the
callee's double, and the callee keeps its frame. In the `-O2` LLVM
of `float_call_mat.py`, `@pyf2_mul` has 5 `pyc_rt_float_enter` of
`@pyf1_mat.f64`, 5 `call double @pyf1_mat.f64`, and 5
`pyc_rt_float_leave`. The success path `fmul`s that double with the
unboxed `PyObject_GetItem` of `a[j]` (5 `fmul`, 5 `fadd`, 5
`PyObject_GetItem`). `@pyf3_go` still calls `mat(0, 0)` with
`pyc_rt_call` (7 of those, and no float enter). `@pyf1_mat.f64`
returns the `fdiv` as `ret double` (2 plain `fdiv`, 2 `fadd`, 2
`sitofp`, no `nsw`). The object entry still boxes with
`PyFloat_FromDouble`. No fast-math flag on `mat`, `mat.f64`, `mul`,
or `go`. `float_call_mat.py`, `float_call_frame.py`,
`float_call_kind.py`, `int_param_mat.py`, and `float_value_leaf.py`
match the sysroot at `-O0` and `-O2`. The zero-divisor traceback is
`ZeroDivisionError ['names', 'mul', 'mat']` on all three calls. A
string returned through a non-qualifying call keeps its identity, a
float `+=` of a str is `TypeError`, and a keyword call stays an
object float. `nbody.py 200` and the spectralnorm workload match the
sysroot. `make -C verify fast`: 905/905 impactful, 903
byte-identical. `make -C verify verify`: 927/927 impactful, 925
byte-identical, three cases ahead of the 924 baseline, nothing
regressed. `STDERR_DIFFERS` is still `case_208.py` and
`case_209.py`. That run is now `compiler/baseline-language.json`.
The perf baseline was not replaced. No timing was taken.

## C13 — an exact list subscript loads and stores the object

**Status: closed.** Files: `compiler/src/lower.cpp`,
`compiler/src/codegen.cpp`, `compiler/src/rt/support.cpp`,
`compiler/include/pyc/rt/support.hpp`, and
`compiler/include/pyc/ir/ir.hpp`, `compiler/src/ir.cpp`, and
`compiler/tools/check_ir_wellformed.py` if the check needs a new
opcode. Not `scope.cpp`. Not the generated C-API table.

`v1[0] -= ...` and `a[j]` still go through `PyObject_GetItem` and
`PyObject_SetItem`. The element is already a Python object. C10
stores a new float. C12 left the list load as `PyObject_GetItem`.
This slice is that load and the matching store. It is not the
for-loop unpack, which stays `PyObject_GetIter`.

**Fix.** A subscript whose container is an exact list and whose key
is an exact int in range loads or stores that slot. The object in
the slot stays boxed.

- The fast path is `PyList_CheckExact`, an exact `PyLong` key, and
  an index `0 <= i < size`. Use `PyList_GET_ITEM` and the
  `list_ass_item` store order: incref the new object, replace the
  slot, decref the old one. Do not steal the value the caller still
  owns. A get returns a new reference. Do this in the runtime with
  the CPython macros. Do not encode a `PyListObject` layout in
  LLVM, and do not add the helper to the generated C-API table.
- Return three ways, like the float enter: 1 means the slot
  operation happened, 0 means this is not that shape and no
  exception is set, and -1 means an exception is set. On 0 the
  existing `PyObject_GetItem` or `PyObject_SetItem` runs. On -1 it
  does not also run. A miss must not leave `OverflowError` set.
  A negative index, a bool, a slice, a non-int, an int that does
  not fit in `Py_ssize_t`, a tuple, a dict, and a list subclass are
  misses.
- A list subclass takes `__getitem__` and `__setitem__` because
  `PyList_CheckExact` is false. Do not use `PyList_Check`.
- Subscript `+=` and `-=` keep C10's order: base, key, one get,
  then the right-hand side, then the op, then one set of a new
  float. A get that fails does not evaluate the right-hand side.
  Do not write `ob_fval`. Do not give the list an unboxed layout.
  Do not unbox the element in this slice.
- Replacing an element decrefs it once, so a `__del__` on that
  object runs when the list held the last reference. Storing an
  object and loading it back is that object. Storing the same
  object does not free it.
- No new GIL-free loop. No fast-math flags. No `nsw` without a fit
  proof. Do not change warmup. Do not change tuple iteration.

**Done.** An exact list and an exact in-range int use the slot. The
object stays boxed. `pyc_rt_list_get` and `pyc_rt_list_set` return 1
when the slot operation happened, 0 when the shape misses and no
exception is set, and -1 when an exception is already set. A too-wide
int clears `OverflowError` and returns 0. The `-O2` LLVM of
`return a[0]` on a list is one `pyc_rt_list_get`, a load of that
slot when the code is 1, and `PyObject_GetItem` only when the code
is 0. A code of -1 is the error edge. A tuple subscript has the same
split, so it still calls `PyObject_GetItem` on the miss. A store is
`pyc_rt_list_set`, then `PyObject_SetItem` only on the miss. The
store increfs the new object, replaces the slot, and decrefs the
old one. No fast-math flag. `list_exact_index.py`,
`list_exact_kind.py`, `list_exact_aug.py`, and
`float_list_order.py` match the sysroot at `-O0` and `-O2`.
`nbody.py 200` and the spectralnorm workload match the sysroot.
`make -C verify fast`: 908/908 impactful, 906 byte-identical.
`make -C verify verify`: 930/930 impactful, 928 byte-identical,
three cases ahead of the 927 baseline, nothing regressed.
`STDERR_DIFFERS` is still `case_208.py` and `case_209.py`. The
baseline was not refreshed. nbody on this host, `-O2`, 1 warmup
and 7 runs, argv `500000`, was 1.302s versus 1.733s (1.33×,
p25–p75 1.292–1.312 versus 1.724–1.739). Stdout matched. That is
the same band as the C10 run (1.310s versus 1.734s). The perf
baseline was not replaced.

## C14 — a quiet float call does not build a frame

**Status: closed.** Files: `compiler/src/lower.cpp`,
`compiler/src/codegen.cpp`, `compiler/src/rt/support.cpp`,
`compiler/include/pyc/rt/support.hpp`,
`compiler/include/pyc/ir/ir.hpp`, `compiler/src/ir.cpp`.
Not `scope.cpp`. Not the generated C-API table.

C12 passes the callee's double back to the caller. The success path
still calls `pyc_rt_float_enter`, which builds a frame, stores the
arguments, and enters the profile and recursion machinery.
`pyc_rt_float_leave` tears that frame down. `mat` is that call,
about 12.5 million times in spectralnorm. The body is arithmetic on
its parameters.

**Fix.** A C12 float call whose body contains no other call may run
a direct entry when nothing is tracing.

- The direct entry is `define double @pyfN.direct` with one unboxed
  argument per parameter: `i64` for an int expression, `double` for
  a float expression. It takes no frame pointer. On the success path
  it does not call `pyc_rt_interp_enter`, `pyc_rt_profile_enter`,
  `pyc_rt_profile_ccall`, or `Py_EnterRecursiveCall`.
- The caller uses that entry only when a runtime check says the call
  is quiet: warmup is already past `kWarmupCalls`, the callable is
  the function this call compiled, and no trace function, profile
  function, or monitoring tool is armed. Otherwise the existing
  framed `pyc_rt_float_enter` and `@pyfN.f64` path runs, unchanged.
  A call the quiet check refuses does not count as a warmup call.
  A call it accepts counts once, the same way enter does.
- The success path does not allocate a `PyFloat` for the result and
  does not box the arguments it already holds as `i64` or `double`.
- A zero divisor, an overflow, or any other edge that must raise or
  deopt does not also run the object call. That edge may enter the
  framed body once, using the argument values already evaluated.
  The traceback names the callee, as it does today. The argument
  expressions run once.
- A body that contains a call, a subscript, an attribute, or an
  assigned name stays on the framed entry. `mat(0, 0)` from a
  non-float position stays `pyc_rt_call`. Do not inline the callee.
  Do not change `kWarmupCalls`. No fast-math flags. No new GIL-free
  loop. No `nsw` without a fit proof.

**Done.** `mat` has `define double @pyf1_mat.direct(i64, i64)`. In
`@pyf2_mul` the quiet edge is `pyc_rt_float_quiet` then
`call double @pyf1_mat.direct`. That block does not call
`pyc_rt_interp_enter`. A deopt calls `pyc_rt_float_reenter` and then
the framed body once. `@pyf3_go` still uses `pyc_rt_call` (7 calls).
No fast-math flag. `float_call_mat.py`, `float_call_frame.py`,
`float_call_kind.py`, `float_call_trace.py`, and `int_param_mat.py`
match the sysroot at `-O0` and `-O2`. The zero-divisor traceback
still names `mat`. `make -C verify fast`: 909/909 impactful, 907
byte-identical. `make -C verify verify`: 931/931 impactful, 929
byte-identical, four cases ahead of the 927 baseline, nothing
regressed. `STDERR_DIFFERS` is still `case_208.py` and
`case_209.py`. The baseline was not refreshed. Spectralnorm on this
host, `-O2`, 1 warmup and 7 runs, was 1.120s versus 1.508s (1.35×,
p25–p75 1.117–1.126 versus 1.492–1.520). Stdout matched. The run
before this change was 1.101s versus 1.482s (1.35×). Same band.
The perf baseline was not replaced.

## C15 — a quiet integer call passes raw integers

**Status: closed.** Files: `compiler/src/lower.cpp`,
`compiler/src/codegen.cpp`, `compiler/src/rt/support.cpp`,
`compiler/include/pyc/rt/support.hpp`,
`compiler/include/pyc/ir/ir.hpp`, `compiler/src/ir.cpp`.
Not `scope.cpp`. Not the generated C-API table.

`rec` in nqueens is the program. Before this slice it was 0.706s
versus 0.814s on this host (1.15×). `row`, `cols`, `ld`, and `rd`
are parameters. `n` and `limit` are closure cells read on every
call. The call still passes and returns objects and builds a frame.

**Fix.** A function whose parameters are ints, whose free variables
are ints it only reads, and whose body is int arithmetic, bitwise
ops, shifts, comparisons, `if`, `while`, assignment, and calls to
itself, may run a direct entry when nothing is tracing. Every
return is an int.

- The direct entry is `define i64 @pyfN.i64` with one `i64` per
  parameter and one `i64` per read-only free int. It takes no frame
  pointer. The success path does not call `pyc_rt_interp_enter`,
  `pyc_rt_profile_enter`, or `pyc_rt_profile_ccall`.
- The recursive call passes those integers through. It does not
  load the cells again and it does not box the arguments.
- The caller uses that entry only when the call is quiet: warmup is
  past `kWarmupCalls`, the callable is the function this call
  compiled, and no trace function, profile function, or monitoring
  tool is armed. Otherwise the existing object call runs. A refused
  check does not count a warmup call. An accepted one counts once.
- The direct path checks the recursion depth without building a
  frame. On `RecursionError`, on an `i64` that does not fit, or on
  a shift that does not fit, it enters the framed body once with
  the values already evaluated. It does not also run the object
  call. The traceback names the function. No `nsw` without a fit
  proof. Python `~` stays the framed path unless the value fits in
  `i64`.
- Do not inline the callee. Do not change `kWarmupCalls`. No new
  GIL-free loop. No fast-math flags.

**Done.** `rec` is `define i64 @pyf2_rec.i64(i64, i64, i64, i64, i64, i64)`
for `row`, `cols`, `ld`, `rd`, `limit`, and `n`. The recursive edge
is `call i64 @pyf2_rec.i64` and does not call `pyc_rt_interp_enter`.
There is no `nsw` and no fast-math flag. A shift that does not fit
bails before that call. `int_call_nqueens.py`, `int_call_depth.py`,
`int_call_trace.py`, `recursion_limit.py`, and the nqueens workload
match the sysroot at `-O0` and `-O2`. The depth probe still raises
`RecursionError`. `make -C verify fast`: 912/912 impactful, 910
byte-identical. `make -C verify verify`: 934/934 impactful, 932
byte-identical, seven cases ahead of the 927 baseline, nothing
regressed. The baseline was not refreshed. nqueens on this host,
`-O2`, 1 warmup and 7 runs, N=13, was 0.687s versus 0.798s (1.16×,
p25–p75 0.681–0.694 versus 0.792–0.800). Stdout matched. The run
before this change was 0.706s versus 0.814s (1.15×). The pyc
quartile moved down by about 0.02s. The perf baseline was not
replaced.

## C16 — an exact list or tuple unpacks without a new tuple

**Status: closed.** Files: `compiler/src/lower.cpp`,
`compiler/src/codegen.cpp`, `compiler/src/rt/support.cpp`,
`compiler/include/pyc/rt/support.hpp`. Not `scope.cpp`. Not the
generated C-API table.

`pyc_rt_unpack` turns the value into a tuple with
`PySequence_Tuple`, then each target is `PyObject_GetItem`. A list
of three floats in the nbody pair loop pays for a new tuple on
every unpack. The elements stay boxed. This slice does not change
the `for` iterator and does not change starred unpack.

**Fix.** A fixed unpack of an exact list or an exact tuple whose
size is the target count loads those slots. It does not allocate
a tuple.

- `PyList_CheckExact` or `PyTuple_CheckExact`, and the size equals
  the target count. A list or tuple subclass is not exact. Use
  `PyList_GET_ITEM` or `PyTuple_GET_ITEM` and return a new
  reference. Do not encode a list or tuple layout in LLVM. Do the
  macros in the runtime.
- Any other object, including a custom iterable, stays on
  `pyc_rt_unpack`. A starred target stays on `pyc_rt_unpack_ex`.
- A size mismatch raises the same `ValueError` text
  `pyc_rt_unpack` raises today, including the count that was
  found. Do not report a subclass through the exact path.
- The loaded object is the object that was stored. Nested unpack
  still works. No new GIL-free loop. Do not write `ob_fval`. Do
  not give the list an unboxed layout.

**Done.** The helper is `pyc_rt_unpack_exact`. A fixed unpack of an
exact list or exact tuple of the right length loads the slots and
does not allocate a tuple. The miss edge still calls
`PySequence_Tuple`. A starred unpack stays on `pyc_rt_unpack_ex`.
No fast-math flag. `unpack_exact.py`, `float_list_order.py`, and
`nbody.py 200` match the sysroot at `-O0` and `-O2`.
`make -C verify fast`: 913/913 impactful, 911 byte-identical.
`make -C verify verify`: 935/935 impactful, 933 byte-identical,
eight cases ahead of the 927 baseline, nothing regressed.
`STDERR_DIFFERS` is still `case_208.py` and `case_209.py`. The
baseline was not refreshed. nbody on this host, `-O2`, 1 warmup
and 7 runs, argv `500000`, was 1.306s versus 1.737s (1.33×,
p25–p75 1.289–1.313 versus 1.727–1.742). Stdout matched. The run
before this change was 1.295s versus 1.770s (1.37×). Same band.
The perf baseline was not replaced.

## C17 — a quiet float call does not publish the caller frame

**Status: closed.** Files: `compiler/src/codegen.cpp`.
`compiler/src/lower.cpp` only if the call instruction needs a flag
this file cannot see. Not `compiler/src/rt/support.cpp`. Not
`scope.cpp`. Not the generated C-API table.

C14 runs `mat` as `call double @pyf1_mat.direct` when
`pyc_rt_float_quiet` accepts. Spectralnorm stayed 1.120s versus
1.508s (1.35×). In `@pyf*_mul` the edge that reaches that direct
call still publishes dirty locals: a dirty float slot calls
`pyc_rt_gil_ensure`, `PyFloat_FromDouble`, and `pyc_rt_store_local`.
`s += mat(i, j) * a[j]` dirties `s` every iteration, so each of the
~12.5 million calls boxes the accumulator into the caller frame.
The location fast path also stores the caller frame's instruction
pointer. The quiet check stays on this slice.

**Fix.** The quiet success path does not write the caller frame.

- `pyc_rt_float_quiet` still runs at the call. Do not hoist it out
  of the loop. An accept still counts once. Do not change
  `kWarmupCalls`. The location slot for this call is still recorded
  once, in the same order as today, so the object entry and the
  double entry keep one table.
- When the check accepts and `@pyfN.direct` returns status 1, that
  path does not call `PyFloat_FromDouble`, `PyLong_FromLongLong`,
  `pyc_rt_store_local`, `pyc_rt_gil_ensure`, `pyc_rt_set_lasti`, or
  `pyc_rt_set_lasti_q` for this call. It does not store the caller
  frame's instruction pointer or `f_lineno`.
- When the check refuses, publish dirty locals and update the caret
  before the framed call, as today. A tracer, a profile function, or
  a monitoring tool still sees the caller locals and the callee
  frame.
- When the direct call returns status 0 or -1, publish dirty locals
  and point the caret at this call before any Python handler
  observes the caller frame. A formatted `ZeroDivisionError`
  traceback matches the sysroot, including the caller's line. The
  callee's name stays in the traceback. Argument expressions still
  run once. Do not also run the object call.
- A direct call that is not quiet keeps today's publish. Do not
  inline the callee. No fast-math flags. No new GIL-free loop. No
  `nsw` without a fit proof. Do not write `ob_fval`.

**Done.** The quiet success path does not box a dirty local. In
`-O0` LLVM the six predecessor steps of both
`call double @pyf1_mat.direct` calls contain no
`PyFloat_FromDouble`, no `PyLong_FromLongLong`, and no
`pyc_rt_store_local`. `pyc_rt_float_quiet` is still the gate. The
framed edge and the status 0/−1 edge still publish. The callee
load's untraced location fast path still stores the caller frame's
instruction pointer. No fast-math flag. `float_call_mat.py`,
`float_call_frame.py`, `float_call_kind.py`, `float_call_trace.py`,
`float_call_loop.py`, and `int_param_mat.py` match the sysroot at
`-O0` and `-O2`. The zero-divisor traceback still names `mat`, and
`mul`'s line stays 14. `make -C verify fast`: 914/914 impactful,
912 byte-identical. `make -C verify verify`: 936/936 impactful,
934 byte-identical, nine cases ahead of the 927 baseline, nothing
regressed. `STDERR_DIFFERS` is still `case_208.py` and
`case_209.py`. That run is now `compiler/baseline-language.json`.
Spectralnorm on this host, `-O2`, 1 warmup and 7 runs, was 1.130s
versus 1.501s
(1.33×, p25–p75 1.120–1.132 versus 1.479–1.510). Stdout matched.
The run before this change, at `be241e7`, was 1.075s versus
1.455s (1.35×, p25–p75 1.075–1.077 versus 1.439–1.455). The pyc
quartile moved up by about 0.05s and does not overlap. Do not
claim a speedup. The perf baseline was not replaced.

## Order

C1, C2, C4, C5, C6, C7, C8, C9, C10, C11, C12, C13, C14, C15, C16,
and C17 are closed. A quiet float call does not publish the caller
frame, and a traced or raising call still does. An exact list or
tuple of the right length may unpack by slot, and every other
iterable stays on `PySequence_Tuple`. A quiet integer call may
pass raw integers,
and a traced or raising call keeps its frame. A quiet float call
may skip the callee frame, and a traced or raising call keeps it.
An exact list subscript may load or store the boxed element
directly, and every other subscript stays on `PyObject_GetItem` and
`PyObject_SetItem`. A call used as a float operand may take the
callee's double, and the callee
keeps its frame. A named parameter stays an int candidate, and
an int expression stays in i64 until it is boxed at an object
boundary or converted for an exact float op inside `[-2**53, 2**53]`.
Unboxing may proceed only on top of a multiply that deopts when the
product does not fit in i64. Do not unbox list storage. Exact `/` is
`fdiv` after the zero-divisor check, not a libm call. Subscript `+=`
and `-=` of an exact float store a new float into the existing list.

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

## C18 — float object identity across the box boundary

**Status: closed.** Decision 2026-12-24 (user): box-once-and-cache, plus a
compile warning on the identity-observable shape. Files:
`compiler/src/scope.cpp`, `compiler/src/lower.cpp`,
`compiler/src/codegen.cpp`, `compiler/src/rt/frame.cpp`, and
`compiler/src/pyc_lower_main.cpp` (warning rendering).

### The divergence (measured; native path = third call, `kWarmupCalls = 2`)

A float that lives unboxed (a float candidate: a named parameter or local
rebound by a float expression — C6/C8/C11, and float params from P2b) is
re-boxed with a fresh `PyFloat` when read in object position. `is` compares
heap identity, so it can disagree with CPython. Values never disagree.
Oracle = sysroot 3.14.7; pyc = integrated tree, no cache. Measured:

| shape | oracle | pyc | class |
|---|---|---|---|
| `y=x; z=x; y is z` (double read, candidate) | True | False | intra-invocation |
| `y=x; y is x` before rebind (candidate) | True | False | intra-invocation |
| `f(a) is a` (cross-boundary, candidate) | True | False | residual |
| `x is 0.0` (const literal, across code objects) | True | False | residual |
| `f() is f()` returning a shared const | True | True | matches |
| non-candidate double read | True | True | matches |
| `x is None` on a candidate | matches | matches | matches |

The "intra-invocation" two are the box-once-and-cache target: each
object-position read boxes afresh today, so two reads of the same
un-rebound value give different objects. The "residual" two are not
fixable by a per-slot cache: cross-boundary returns a fresh box that is
not the caller's original object, and pyc does not share float constants
across code objects the way CPython shares `0.0`. (The fix column is
design intent; the slice's probes must confirm it — measure, do not
assume.)

### The fix

**Box-once-and-cache.** A float-candidate slot carries a cached `PyObject*`
box beside the double. An object-position read returns the cached box
(incref'd), creating it on first use. A rebind updates the double and drops
or replaces the cache. Intra-invocation aliasing becomes stable: two
object-position reads of the same un-rebound value return the same object,
matching CPython. Cross-boundary and constant-literal identity stay
residual; the warning flags them.

Constraints:
- The hot float arithmetic path (`fadd`/`fsub`/`fmul` on doubles) is
  untouched. The s_float ratio must not regress (>= 1.675x).
- The cached box is refcounted and GC-traced: the frame owns a reference;
  rebind and frame teardown decref it; the frame tracer visits it.
- Unbound-local semantics (obs_unbound) and P2d LINE/monitoring parity
  (mon_line 12018/12018) are preserved — `rt/frame.cpp` is touched.
- The TRACING contract is preserved.

**Compile warning.** When lowering sees `is` / `is not` / `id()` with an
operand that is a float candidate, emit a `Diagnostic::Severity::Warning`
naming construct, line, and reason, stating both implications: identity of
unboxed floats may diverge from CPython (correctness), and the shape forces
the boxing path (performance). `is None` / `is not None` against a candidate
is measured correct and does not warn. Detection is name-level static: it
catches `is`/`id()` on a candidate name, not floats flowing through
containers, calls, or aliases — that limitation is documented. Warnings must
be rendered to stderr (today `lower_envelope` renders only Errors and only
on failure), must not fail compilation (`had_error` stays false), and must
not regress the corpus rate (STDERR_DIFFERS does not count against the
rate, C3).

**Done.** Part A (`codegen.cpp` `emit_float_load_boxed`): a state-1 object
read publishes the slot's `.v` into the frame slot when `.d`=1
(`emit_frame_store_boxed`, XCLOSE of the old slot, `.d`=0) and reads the slot
back through `pyc_rt_load_local`, so an object read returns a STABLE object
instead of a fresh `PyFloat_FromDouble` per read. The frame slot is the cache:
refcounted, GC-traversed, released by CPython's frame teardown — no leak-prone
new field (`.b` is not released on frame exit, so caching there would leak one
ref per read; floats are not GC-tracked, so refcounting is load-bearing and the
frame slot supplies it). Invariant: state 1 + `.d`=0 ⇒ non-null frame slot
(param init, `emit_float_store_boxed`, and publish all write the slot and clear
`.d`; a double store sets `.d`=1). Part B (`lower.cpp` `can_store_float`): a
bare float-local Name RHS returns false, so `y = x` copies x's OBJECT through
the generic path — CPython copies the reference, not the value. A ConstFloat
RHS keeps the double store. Warning (`lower.cpp` + `pyc_lower_main.cpp`):
`is`/`is not`/`id()` over a float candidate (name-level static; `is None` /
`is not None` excluded; chained comparisons covered; `id` verified to resolve
to the builtin) emits a Warning-severity diagnostic naming the correctness and
performance implications, rendered to stderr (deduped per
file:line:col:message; before the failure early-return so it reaches stderr on
failure paths too), never an Error (exit 0).

Measured, 3-call native path (third call; `kWarmupCalls=2`), oracle = sysroot
3.14.7. FIXED (were oracle True / pyc False, now match): intra-invocation
double-read `y=x; z=x; y is z`, pre-rebind alias `y=x; y is x`, and
cross-boundary `f(a) is a` (Part B propagates the param's argument object).
Controls match: non-candidate reads, `x is None`, `x is x`, arith-then-is, and
`0.0 is 0.0` within one code object. RESIDUAL (documented, unchanged): a
ConstFloat RHS store keeps a double, so its object read is a fresh box —
`x=0.0; x is 0.0` and two `=0.0` stores compared are oracle True / pyc False.
The ticket's two "residual" rows are superseded: cross-boundary is fixed by
Part B, and the "const literal across code objects" row was a 1-call probe
artifact — under 3-call probing the non-candidate shape matches. The warning
fires on every residual shape (and on `x is x`, which cannot diverge — the
detection is conservative by design). Details + soundness: the agent's
notes/c18-ident-cache.md.

Gates: obs_* 5/5 byte-identical. `make -C verify fast` 914/914, 100%, 912
byte-identical (the 2 STDERR_DIFFERS are the pre-existing harness_tmpdir /
heap_address volatile collapses, not C18 — corpus warning count 0/1160). P2d
mon_line 12018/12018 exact. TRACING mon_events byte-identical to base. s_float
bar on the integrated tree 1.689x (pyc 0.3003s vs oracle 0.5071s,
byte-identical; measured under load ~14 with `verify fast` concurrent, the
ratio held) and the paired same-load c18/base = 0.9946 / 0.9981 / 1.0026 /
0.9974 — Part A is off the hot path (`fadd`/`fsub`/`fmul` read `.v` via
`emit_float_load`, never `emit_float_load_boxed`). nbody -O2 compile 48.84s
(gate ≤ 180s).

## C19 — `__pyc_eval__` pollutes `builtins` (test_xpickle)

**Status: closed** (integrated `c5eb30d`, 2026-12-24). Decision
2026-12-24 (user): fix test_xpickle, then P1 (serial — both touch the
`rt/support.cpp` lock file). Files: `compiler/src/rt/support.cpp` only
(the ticket also allowed `entry.cpp`/`frame.cpp`; neither needed a change).

**Empirical finding (the load-bearing question, answered by measurement):**
the builtins registration was **vestigial**. Neither the function-stub nor
the module-frame path resolves `__pyc_eval__` through globals/builtins. The
function stub loads the helper by **LOAD_CONST identity** from `co_consts[0]`
(opcode bytes confirmed: `RESUME; LOAD_CONST 0; PUSH_NULL; CALL` — LOAD_GLOBAL
appears nowhere). The module-frame code object's bytecode is **never executed**
(the module body runs native, `body()` in `pyc_rt_main`); its
`co_names = ("__pyc_eval__",)` is only an `is_eval_stub` **marker** that keys
the linetable unit convention (`kStubHeaderUnits + slot`) — module-level line
events depend on the marker, not on any name resolution. History: `18b1e41`
introduced LOAD_GLOBAL-based stubs + the registration together; a later commit
converted the stubs to LOAD_CONST + `co_consts[0]` and left the registration
behind. Making `pyc_rt_install_helpers` a no-op broke **nothing** (every gate
below passed), which is the measurement that settles it.

**The fix:** `pyc_rt_install_helpers` (support.cpp) is now a documented no-op
(`return 0`, does not touch builtins). `pyc_eval_fn()`/`pyc_eval_method`
(the function stub's `co_consts[0]`) and `pyc_eval_names()`/the `co_names`
marker are deliberately kept — they are the mechanism, not pollution.

**Gates (agent-measured on the branch; coordinator re-verified on the
integrated tree `c5eb30d`):** test_xpickle exit 1 (12 `__pyc_eval__` errors)
→ exit 0, 0 errors, `Ran 232 tests ... OK (skipped=38)`, stdout
byte-identical to the oracle (modulo the timing line). `make -C verify fast`
914/914, 100%, 912 byte-identical (the 2 STDERR_DIFFERS are the pre-existing
harness_tmpdir/heap_address volatile collapses). obs_* 5/5. TRACING corpus
4/4 (loop_line_events, region_focus, c_trace_contract, int_trace_locals — all
in the 914). P2d mon probes at exact parity (min_line 13/13, warm_line 78/78,
both_probe settrace 39/39 + monitoring 49/49). eval/exec 8/8 incl.
func_exec_code. Builtins-cleanliness: `hasattr(builtins, "__pyc_eval__")` is
False, `dir(builtins)` count 159 == oracle, no pyc-specific names,
`from builtins import *` adds none. nbody -O2 compile 49.31s (≤ 180s).

**Coordination need (optional follow-up, not blocking):** full removal of the
hook (the function + the `entry.cpp:295` call + the `support.hpp:237`
declaration) needs `support.hpp`, outside the ticket's editable set, so it was
left as a documented no-op rather than done out-of-boundary. The removal is
provably semantically identical to the no-op (it returns 0; the call site
checks `< 0`). Deferred to keep the verified state intact ahead of P1.

### The divergence (measured 2026-12-24, integrated tree, -O0)

pyc registers an internal CFunction `__pyc_eval__` (wrapping
`pyc_rt_run_from_frame`, METH_NOARGS) into `builtins` via
`pyc_rt_install_helpers` (support.cpp:530-537), called once from
entry.cpp:295. CPython's `builtins` has no such name. CPython's
`test/test_xpickle.py::test_builtin_functions` (pickletester.py:3156)
enumerates every builtin, pickles each, and unpickles it in a worker
subprocess that is plain CPython. The worker cannot resolve
`builtins.__pyc_eval__` -> `AttributeError: Can't get attribute
'__pyc_eval__' on <module 'builtins'>` -> 12 errors -> exit 1 (oracle
exit 0). This is observable divergence, not a test artifact: builtins
enumeration and builtin pickling see `__pyc_eval__` under pyc and not
under CPython.

### The load-bearing question (do not remove on assumption)

Two paths reference `__pyc_eval__`:
* Function stubs (support.cpp:983-997): stored in `co_consts[0]`, loaded
  by **LOAD_CONST (identity)** -- deliberate, "no globals dict can shadow"
  it. This path needs NO builtins entry.
* Module frame (`pyc_rt_push_module_frame`, support.cpp:539-569): puts
  `__pyc_eval__` in **co_names** (`pyc_eval_names()`), with co_consts =
  `(Py_None,)`. co_names implies **LOAD_GLOBAL**, which resolves through
  globals then builtins. This path likely DOES need the builtins entry.

Verify empirically which path(s) need builtins. The fix must remove the
builtins pollution WITHOUT breaking either path -- do not just delete the
registration if the module frame depends on it.

### The fix (choose by measurement)

Get `__pyc_eval__` out of `builtins` so pyc's builtins matches CPython's,
keeping the eval/tracing mechanism working. Candidate directions:
* Switch the module-frame path to identity (co_consts / LOAD_CONST),
  matching the function stub -- then builtins is unneeded.
* Or inject `__pyc_eval__` into the specific frame's globals dict -- NOT
  builtins.
* Or, if the registration is genuinely vestigial, remove it.
Do not keep it in builtins and accept the failure; do not special-case the
test.

### Gates

* `test_xpickle`: exit 0, the 12 `__pyc_eval__` errors gone, stdout
  byte-identical to the oracle.
* `make -C verify fast`: 914/914, no new failures.
* obs_* 5/5; TRACING corpus; P2d mon probes.
* eval()/exec() and module-entry probes still work (the mechanism must
  survive).
* A probe showing `hasattr(builtins, "__pyc_eval__")` is False under pyc
  and `dir(builtins)` matches the oracle (no pyc-specific names left).
* nbody -O2 compile <= 180s.

### Constraints

- Touches the runtime eval mechanism -- real regression risk; `verify
  fast` (914) is the safety net. Correctness first: a passing test_xpickle
  that breaks eval is a wrong fix.
- MAY edit: support.cpp, entry.cpp, frame.cpp (sole writer this ticket).
  MAY NOT edit: verify/**, rebuild/**. Report any need outside rt/.

## C20 — orphaned int/float mirror reference at native-function exit (weakref target pinned forever)

**Status: FIXED (Design 2 "uniform ownership", 2026-12-26, Phase 4
below) — every slot mirror is owned and released exactly once by a
function-exit sweep; the param seed no longer drops its own mirror ref.
Leak and the Phase-3 over-release both gone; probe + liveness + I6
gates measured (I6: 375/389, no compiler regression — the -1 is
test_logging oracle flakiness). History: mechanism localised Phase 2
(three-way converged); first fix attempt (blanket sweep, Phase 3)
empirically REFUTED (over-release → SIGSEGV) and reverted; Design 2
authorised by the user 2026-12-26 incl. lower.cpp edits.**
**NOT latent** — the original "latent under shipped policy" framing is
refuted by measurement below. Provenance: P1 (native dispatch policy)
reported this as the disqualifier for its H2 (`direct_native`)
hypothesis; formalized here as a correctness slice. Detail:
`notes/p1-findings.md` §"H2 corpus I1 failure"; also recorded in
`rebuild/PERF_PLAN.md` §P1 and `rebuild/STATUS.md`. Probe sources and
the full Phase-1 record: `notes/c20-frame-liveness.md`.

**Severity correction (2026-12-26, coordinator-measured).** The leak is
**live under the shipped production policy**. Call-count sweep
(`r2_multi.py`: `def f(o): x = o; return 1`, object passed in, weakref
liveness checked after `obj = None; gc.collect()`; identical at `-O0`
and `-O2`):

| calls | oracle | shipped | H2 (`PYC_P1_FORCE_DIRECT=1`) |
|---|---|---|---|
| 1 | collected | collected | ALIVE |
| 2 | collected | collected | ALIVE |
| 3 | collected | **ALIVE** | ALIVE |
| 5 | collected | **ALIVE** | ALIVE |

Shipped installs the trampoline after `kWarmupCalls` (=2) warmup calls,
so the **3rd call runs the native impl and leaks**. Any function called
3+ times whose int/float-candidate local receives a boxed (non-int)
value orphans one reference per native call — memory retention, plus a
silent wrong answer (I1) for any program that observes liveness. The
PR gate misses it because the corpus checks return *values*, not object
*liveness*, and the one liveness-checking corpus program
(`verify/corpus/language/except_exc_collect.py`) calls its function
<3 times (below the warmup threshold), so it passes under shipped
(914/914) and fails only under H2 (913/914).

**The original divergence (still true, now understood as one instance
of the general bug).** `verify/corpus/language/except_exc_collect.py`
prints `as True / bare True` under oracle/shipped/H1 and
**`as False / bare False` under H2** — a silent wrong answer. H2 arms
at creation, so its very first call runs the impl and leaks; shipped
leaks from call 3 onward. Same defect.

**Mechanism (Phase 2: gdb watchpoint trace + two independent source
audits; all three agents converged. Full records:
`/tmp/opencode/c20-phase2/findings.md` (gdb, ephemeral),
`/tmp/opencode/c20-src/findings.md`, `/tmp/opencode/c20-src2/findings.md`
(source audits, ephemeral — key content folded into this ticket and
`notes/c20-frame-liveness.md`).**

1. **The leak is NOT frame teardown** (corrects Phase 1's conclusion).
   `pyc_rt_interp_leave → _PyFrame_ClearExceptCode → _PyFrame_ClearLocals`
   (frame.cpp) releases *every* frame-slot reference on return; the gdb
   17-hit watchpoint trace confirms both frame slots are released
   (hits 12–13). The frame side is provably balanced.
2. **The orphan is the state-2 object-mirror reference** in the
   int-unboxing state machine: the `%islotN.b` C-stack alloca
   (codegen.cpp:275-285). When an int-candidate local is stored a
   non-int value, `emit_int_store_boxed`'s **asb** edge takes
   `pyc_rt_incref(source)` and stores it in `.b`
   (**codegen.cpp:2206-2211**). `.b` refs are released in the whole
   compiler *only* on mirror-**overwrite** (codegen.cpp:2201-2203 asi,
   2207-2211 asb, 1911-1914 int-store-i64 slow edge). A local stored
   once and never re-stored gets no overwrite → the ref survives.
3. **There is no function-exit mirror sweep.** The `Op::Return` arm
   (codegen.cpp:1660-1689) emits a bare `ret` (normal and cold blocks
   alike); the islot/fslot allocas are C-stack allocas, not frame
   slots, so `_PyFrame_ClearLocals` cannot see them. A non-NULL `.b`
   at return is **orphaned**: the alloca dies with the C frame and the
   reference is lost forever.
4. **gdb ledger:** executed path = 3 explicit `pyc_rt_incref`s
   (offsets 0x914e5, 0x92041, 0x92296) vs 2 `pyc_rt_decref`s (0x916ca,
   0x924bb) → net **+1**. The pair-less incref is **0x92296 = the asb
   mirror store (codegen.cpp:2206)**; the mirror-read incref
   (0x92041 = codegen.cpp:2173-2174) *is* balanced by lowering's
   `release(v)` (lower.cpp:9915/4893 → the decref at 0x924bb).
   Post-return pointer scan (C stack + datastack + heap): the surviving
   ref has **no live owner** — it is a lost reference, not a held one.
   The `pyc_rt_slot_take` snapshot tuple is refcount-clean (a red
   herring); frame republish (`store_local`, codegen.cpp:2214) takes
   its own frame ref and does not consume the mirror ref.
5. **The float state machine has the identical bug**
   (`emit_float_store_boxed`, codegen.cpp:2497-2533 — same asb
   pattern, same missing exit release; source-audited, not yet
   gdb-traced).
6. **Param-seed bad path (lower.cpp:2843-2848)** — the open ledger
   detail is **RESOLVED by the Phase-3 trace** (below). The earlier
   source-audit claim ("`emit_decref(obj)` drops the *snapshot*
   (GetItem) reference, not the `.b` reference") was a **misreading**:
   `PyTuple_GetItem` returns *borrowed* (its incref never fires a
   refcnt watchpoint), so there is no snapshot ref to drop. What the
   seed actually does: asb takes +1 into `.o.b`, `store_back`
   republishes into frame slot 0 (+1), then `emit_decref(obj)` drops
   one ref — cancelling the asb incref. The param mirror `.o.b` is
   left as a **borrowed cache (net 0)**, `.s == 2`; the seed is
   net-balanced, exactly as its comment intends. The measured **+1**
   leak is therefore entirely the **body-stored local mirror `.x.b`**
   (the `x = o` asb store), not the seed mirror. The static +2
   prediction is refuted.
7. **Phase 1 results stand** (refcnt 3-vs-2, holder C-level and
   invisible to `gc.get_referrers`, assignment-triggered, no exception
   or gc needed, deterministic 3/3) — they localised the hold to a
   C-level native slot; Phase 2 identified *which* slot and *why*.

**Corrections to the P1 record (from the source audits).**
- "H1-native still CORRECT" (`notes/p1-findings.md`) was **vacuous**:
  under H1 the native impl never ran for those probes. `inner` *raises*
  and the try block aborts at the first raise, so it is called <3× per
  phase; gdb shows `warmup=2` and the impl breakpoints
  (`pyf1_f`, `pyc_rt_run_from_frame`, `pyc_rt_invoke_code`) never fire
  under H1. The adopted code object carries real CPython bytecode
  (verified by disassembly: `RESUME; LOAD_FAST; STORE_FAST;
  LOAD_SMALL_INT; RETURN_VALUE`), so ceval executes the body during
  warmup — correct, no islot, no leak.
- "The bug requires H2's create-time-armed / 0-ceval-run profile" is
  **wrong**: H2 only changes *when* the impl first runs (call 1 vs
  call 3). The defect is in codegen's mirror lifecycle, not in the
  arming policy; "block create-time arming" would only hide it.

**Phase 3 (2026-12-26): first fix attempt implemented and refuted.**
The approved blanket exit sweep — `emit_mirror_sweep()` before every
`ret` (7 sites: `Op::Return`, `Op::ReturnErr`, the list-fail block,
both `emit_return_float` paths, 2 inline float-call fail blocks); for
every islot/fslot with `.s == 2`: `decref(.b); .b = null; .s = 0` —
was implemented in codegen.cpp, compiled, and initially looked
correct: `r2_multi` reported `collected` at every n (the probe's leak
was fixed). But the binary then **SIGSEGV'd deterministically** under
shipped and H2 alike (-O0; -O2 identical), on any run with 2+ native
calls; `no_weakref.py` (no weakref involved) reproduces it. Watchpoint
trace (33 hits, `/tmp/opencode/c20-phase2/watch_rc2.log`): post-fix
the object's refcount hits **0 at `__pyc_main`'s decref during call
1** — freed while main still holds it; call 2 is use-after-free.
Pre-fix the same call ends at rc 3 → main's decref → 2 (leak, alive).
The sweep is the only difference: it releases **2** mirror refs per
call where the true orphan is **1**. `.o.b` is a borrowed cache (point
6, resolved); `.x.b` is the owned orphan. The point-4 ledger closes
only this way: the seed's asb ↔ the seed's `emit_decref` is one of the
two balanced pairs (else the seed would add a second orphan and the
net would be +2, refuting the measurement), leaving the unpaired asb
(0x92296) as the body's `x = o` store. Over-release of exactly 1 →
refcount underflow → UAF. **Reverted** (`git checkout
compiler/src/codegen.cpp`; tree clean). Baseline re-verified
post-revert: sweep-free IR (0 markers, 15 rets), `r2_multi` shipped
collected@1,2 / ALIVE@3,4,5, H2 ALIVE@1..5, all exit 0;
`make -C verify fast` 914/914 (100.00%).

**Fix direction (Phase 3, revised — blanket sweep refuted).** The
correct fix must release **body-stored** mirrors at exit but **not**
seed-balanced ones. Codegen cannot tell them apart by op type: both
the seed's mirror store and the body's `x = o` store lower to the same
unbox-miss → asb pattern; the distinction exists only in lowering
(the seed emits the extra `emit_decref`, and only for params the body
never re-stores — lower.cpp:2830 `param_writes` check). Candidate
designs, to be picked by measurement, not reasoning:
1. Lowering marks seed-created mirrors as borrowed (flag or state
   value); the sweep skips borrowed mirrors. Touches lower.cpp +
   codegen.cpp.
2. Drop the seed's `emit_decref`s (lower.cpp:2849/2904) so every
   mirror is uniformly owned, and the sweep releases every `.s == 2`
   mirror. Ledger-consistent for never-re-stored params (seed +1,
   sweep −1) and re-stored params (seed creates no mirror; body's asb
   +1, sweep −1). Must verify exception/landing-pad exits and the
   mirror-overwrite edge (which already releases the old `.b`).
   Touches lower.cpp. **[CHOSEN 2026-12-26 — user picked Design 2 and
   authorised lower.cpp; implemented in Phase 4 below.]**
3. Keep the seed's `emit_decref`; emit the sweep only for mirrors a
   body store can reach (lowering tracks reachability). Touches
   lower.cpp + codegen.cpp.
Note: lower.cpp is a lock file; the 2026-12-26 authorisation covered
codegen.cpp only — designs 1-3 need the user's go-ahead for lower.cpp.
**(Granted 2026-12-26 for Design 2.)** Do NOT fix by disabling native,
by special-casing the test, or by making the lazy gate a permanent
workaround.

**Phase 4 (2026-12-26): Design 2 implemented and verified.**
User authorised Design 2 (uniform ownership) incl. lower.cpp edits.

*Implementation.*
- `compiler/src/lower.cpp`: removed the `emit_decref` from both
  param-seed paths (int seed, old line 2849; float seed, old line
  2904); comments updated. Every mirror is now uniformly **owned**: the
  seed's asb/asfb incref is no longer cancelled at seed time and is
  instead released exactly once by the exit sweep.
- `compiler/src/codegen.cpp`: `emit_mirror_sweep()` — straight-line,
  no branches: for each islot/fslot of the current function,
  `load .b; store .b = null; store .s = 0; pyc_rt_decref(.b)`. Safe
  because `.b` is non-null only in state 2 (only the asb/asfb edge
  stores a non-null `.b`, in lockstep with `.s = 2`; the asi edge,
  entry, and the sweep itself null it) and `pyc_rt_decref` is
  `Py_XDECREF` (support.cpp:620), so a slot that never received a
  mirror decrefs null (no-op). Idempotent. Called at all 6
  ret-emitting sites — `Op::Return`, `Op::ReturnErr`,
  `emit_list_fail_block`, both `emit_return_float` paths, and the
  `emit_call_float_direct` / `emit_call_float` fail blocks — the same
  site set as the Phase-3 attempt, now with the correct ledger.

*Ledger (why this does not repeat Phase 3's over-release).* Seed mirror
`.o.b`: asb +1, sweep −1 → net 0 (Phase-3 bug: seed's asb +1 *and*
seed's `emit_decref` −1 made it a borrowed cache the sweep then
decref'd again → −1 over-release). Body-stored mirror `.x.b`: asb +1,
sweep −1 → net 0 (pre-fix: +1 orphan). Re-stored params: the seed does
not run (lower.cpp:2830 `param_writes`); body asb +1, sweep −1 → net 0.
Overwrite edge: the asb store releases the old `.b` itself, the new one
is owned, the sweep releases it → net 0. Every reference released
exactly once.

*Verification (all measured 2026-12-26 on the Design-2 compiler).*
- `r2_multi` sweep: shipped -O0 `collected` at n=1,2,3,4,5; shipped
  -O2 `collected` at n=1,3,5; H2 -O0 `collected` at n=1..5; H2 -O2
  `collected` at n=1,3,5. All exit 0. (Pre-fix: ALIVE shipped 3+, H2
  1+.)
- `except_exc_collect.py`: `as True / bare True` under oracle, shipped,
  AND H2 (byte-identical). Pre-fix H2 printed `as False / bare False`.
- New corpus regression probe
  `verify/corpus/language/weakref_frame_exit.py` (r2_multi shape, n=5
  hard-coded — the corpus runner passes no argv): oracle `calls=5
  collected`; Design-2 compiler byte-identical under shipped -O0/-O2
  and H2 -O0/-O2; pre-fix binary (`r2_reverted` n=5) prints `calls=5
  ALIVE` — the probe catches the bug and gates it.
- `make -C verify` (language + known-gaps + concurrency): **937/937
  (100.00%)**, +1 case (the new probe), nothing regressed;
  `compiler/baseline-language.json` refreshed 936→937 per the
  comparator's standard procedure. (`make -C verify fast` 914/914 was
  measured pre-probe; verify subsumes it — re-run post-metric for the
  exact fast number.)
- Perf smoke (-O2, 7 runs): nbody 1.33x, spectralnorm 1.32x, ast_parse
  1.11x, xml_build 1.11x, decimal_pi 1.00x, nqueens 1.15x — every
  workload ≥ CPython. The drift ALERTs vs `perf/baseline.json` are
  confounded by a stale baseline: the baseline's **CPython-side**
  absolute times differ ~2.8x from current (nbody 4.845 s vs 1.741 s),
  and oracle timing is independent of any compiler change. The d_sp
  speedup deltas are mixed within ±10%, and nbody — the densest mirror
  program in the corpus (385 edges) — *improved* (1.26→1.33). Perf is a
  report-only target; bands are healthy.
- I6 (`make -C verify metric`, full `Lib/test`): **375/389 (96.40%)** vs
  baseline 376/389 (96.66%); comparator verdict **"OK — compared,
  nothing regressed."** The only pass→fail transition is
  `test_logging.py`, which the harness flagged `oracle_varied: True`
  (baseline: `False`) → `ORACLE_UNSTABLE`: the harness ran CPython twice
  and CPython disagreed with itself. Measured directly — test_logging's
  wall-clock line `Ran 274 tests in Xs` varies between two idle runs
  (23.223 s vs 22.598 s), pure CPython output with pyc absent from the
  oracle runs, so no compiler change can cause it. `test_runpy.py`
  TIMEOUT is pre-existing (already impactful in the baseline; a
  longrunning case whose *oracle* hit the 600 s cap). No case moved
  pass→fail on a pyc flag; no new I1 silent-wrong; no case disappeared.
  **I6: no compiler regression.** The libtest baseline is left at
  376/389 — the 1-case dip is flakiness, not absorbed into the baseline.

*Follow-ups (recorded, not blocking).*
- Float-machine probe: the fslot asfb edge (`pyc_rt_unbox_float`
  requires `PyFloat_CheckExact`, support.cpp:2272) has the identical
  bug and is covered by the sweep (`emit_mirror_sweep` walks
  `float_locals` too), but it is neither gdb-traced nor probe-tested.
  A probe needs a float-candidate local (the `FloatCandidates`
  fixed-point analysis, scope.cpp:1172) receiving a non-exact float
  (e.g. a `float` subclass). **Empirical obstacle (measured
  2026-12-26):** `def f(o): x = o; return x` classifies `o`/`x` as INT
  candidates (`PYC_DUMP_INTLOCALS=1` → `intlocals f: o* x*`,
  `floatlocals f:` empty) — a param is never bound to a non-int in the
  body, so it always survives `IntCandidates`, and float candidates
  exclude int locals (scope.cpp:1193). Float candidacy therefore
  requires float-typed dataflow, which conflicts with a non-exact
  runtime value: float arithmetic on a subclass returns an *exact*
  float, and a param cannot seed float candidacy. ~~Reaching the asfb
  edge needs a non-trivial construction (e.g. a call/subscript the
  float analysis unboxes but that yields a subclass) — a research task,
  not a one-liner.~~
  **RESOLVED (measured 2026-12-26, same day): the asfb edge IS
  reachable, the float leak was LIVE, and the probe now exists.** The
  obstacle is bypassed by a dead-code binding: `if False: o = o + 0.0`
  makes the param `o` a float candidate (the candidate analysis counts
  bindings under `if False`; classification dump: `floatlocals f: o
  p`) WITHOUT re-binding `o` at runtime, so `o` still holds the
  caller's non-exact `MyFloat`; then `p = o` (`p` a float candidate
  too, `is_float(o)`) stores the non-exact value into `p`'s fslot —
  `pyc_rt_unbox_float` fails `PyFloat_CheckExact` and the asfb mirror
  edge executes at runtime. Measured with a pre-fix binary (HEAD~1
  `codegen.cpp`/`lower.cpp` rebuilt): weakref target **ALIVE** at n=5
  under both shipped and H2 — the float machine had the identical C20
  bug, live, not theoretical. With the Design-2 compiler:
  **collected** (shipped/H2 × -O0/-O2), byte-identical with the
  oracle. Corpus probe `verify/corpus/language/weakref_float_exit.py`
  (fails pre-fix, passes post-fix); baseline refreshed 937→938;
  `make -C verify` 938/938, `fast` 916/916 — nothing regressed. No
  call/subscript construction was needed.
- ~~The direct-frame / i64 / wrapper emitters' `ret double` sites
  (codegen.cpp ~3341–3450) are NOT covered by the sweep — same site set
  as Phase 3. Whether those ABIs can host state-2 mirrors is unverified;
  if they can, the sweep must be extended there.~~
  **RESOLVED (audited 2026-12-26): no sweep extension needed — the fix
  is complete across all four function ABIs.** Codegen emits four
  `define`s: main (`ptr`/`i32`, codegen.cpp:385), f64 entry
  (`double`, :451), direct-frame (`double …direct`, :3176), i64
  (`i64 …i64`, :4036). There is no "wrapper" emitter (the follow-up's
  mention was speculative). Coverage:
  - **Main + f64 entry — swept.** Both route through `emit_blocks`
    (:877; main calls it at :370/:405, `emit_f64_function` at :429/:458)
    → `emit_instr` (:1270), which holds every sweep site
    (`Op::Return` :1694, `Op::ReturnErr` :1715, `Op::ReturnFloat` →
    `emit_return_float` :1727/:2994, the list-fail and float-call fail
    blocks). `emit_f64_` only changes the emitted `ret` to `double`; the
    sweep precedes it. These are the **only** ABIs that emit the
    islot/fslot asb/asfb mirror edges.
  - **Direct-frame — mirror-free by construction.** Entry
    (:3183–3197) initialises every param slot to state 1 (`.s = 1`,
    `.b = null`). The eligible-op gate `direct_loud_ok` (:3015) admits
    only exact numeric ops (IntLoad, FloatAdd/Sub/Mul/Div, IntCmp,
    IntAddOvf…, CondBr/Br/Phi, ReturnFloat, DecRef, a GIL-acquire
    CallCApi) and **no store op** — there is no path that writes a boxed
    value into `.b`, so a state-2 mirror cannot exist. Any function that
    boxes a value into a candidate local has a block failing
    `direct_block_ok` (:3034) and falls to the main emitter (swept).
  - **i64 — mirror-free by construction.** `emit_int_direct_function`
    (:4013–4357) operates purely on i64 SSA values (`%v{arg_id}`); it
    references no `islot`/`fslot`/`.b`/`int_locals`/`float_locals`
    anywhere (verified over its full body), and re-boxes the i64 result
    at `ibox`. `Op::ReturnInt` stores `@pyc_int_direct_obj = null` then
    `ret i64`; `decref_args` releases boxed *arguments*, not mirrors.
    A state-2 mirror cannot exist.
  Conclusion: the sweep's site set (main emitter) is exactly the set of
  ABIs that can host mirrors; the direct/i64 ABIs cannot, so there is no
  residual C20 leak there and nothing to extend.

**Gates (for the fix) — status 2026-12-26 (Phase 4).**

- [x] New corpus regression probe: a function called 3+ times, an
   int-candidate local receiving a non-int object, weakref must die
   after `gc.collect()` — output byte-identical to the oracle. Fails
   under shipped pre-fix; must pass post-fix.
   → `verify/corpus/language/weakref_frame_exit.py`; oracle/shipped/
   H2 × -O0/-O2 all `calls=5 collected`; pre-fix binary `ALIVE`.
- [x] `except_exc_collect.py` prints `as True / bare True` under BOTH
   the shipped policy AND H2. → measured (Phase 4).
- [x] `r2_multi` sweep: shipped `-O0`/`-O2` report `collected` at
   1/2/3/5 calls. → measured (Phase 4; H2 too).
- [x] `make -C verify fast`: 914/914 + the new probe, no new
   failures. → re-run post-fix **915/915 (100.00%)** (913 byte-identical);
   `make -C verify` (language + known-gaps + concurrency) **937/937
   (100.00%)** incl. the probe.
- [x] I6: `Lib/test` pass rate may not regress. → metric
  **375/389 (96.40%)**, comparator "nothing regressed"; the -1 vs
  baseline is `test_logging.py` `oracle_varied: True` (CPython
  disagreed with itself — measured wall-clock line, pyc absent from
  oracle runs). No compiler regression.
- [x] No regression in the nbody / spectralnorm / nqueens perf bands.
   → nbody 1.33x, spectralnorm 1.32x, nqueens 1.15x (all ≥ CPython;
   drift ALERTs confounded by a stale baseline — see Phase 4).

**Constraints.**

- `compiler/src/codegen.cpp` and `compiler/src/lower.cpp` are lock
  files (one writer); this fix is authorised by the user 2026-12-26
  after the three-way localisation — codegen.cpp first, then lower.cpp
  for Design 2 (Phase 4).
- I1 invariant: a silent wrong answer is the worst outcome. This bug
  is exactly that class (memory retention + observable liveness
  divergence); it must not remain live under any policy.
- Do not unbox a vector/tile/list to fix this (Fusion invariant,
  `rebuild/FUSION_RUNTIME_FINDING.md`); the fix is reference liveness,
  not layout.
- Blast radius quantified 2026-12-26 (static screen, pre-fix compiler):
  **371/1160 corpus programs (32.0%) carry ≥1 state-2 mirror edge**;
  789 unaffected; 0 compile failures. Per tier: language 248/914,
  concurrency 9/10, stress 47/85, programs 49/93, realapp 13/19,
  boundary 3/27, known-gaps 2/12. Densest: `nbody_unroll.py` (385),
  `nbody_soa.py` (153), `int_stress.py` (147). Edges are an upper
  bound on exposure (seed mirrors are balanced); the dynamic refcount
  probe is the precise instrument. Strategy + scanner:
  `rebuild/STATUS.md` §2026-12-26, `/tmp/opencode/c20/blast_scan.sh`.

