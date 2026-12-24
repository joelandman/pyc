#define Py_BUILD_CORE 1
#include <Python.h>
#include "pyc/rt/support.hpp"
#include <cstdint>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "cpython/funcobject.h"
#include "internal/pycore_interpframe.h"
#include "internal/pycore_code.h"
#include "internal/pycore_ceval.h"
#include "internal/pycore_frame.h"
#include "internal/pycore_instruments.h"
#include "internal/pycore_call.h"

// C1b: an interpreter frame on CPython's datastack, not a PyFrameObject.
//
// PyFrame_New (C1a) was measured at 59.88 ns/call — 2.43× slower than
// CPython. Pushing _PyInterpreterFrame via _PyThreadState_PushFrame and
// leaving PyFrameObject lazy is the path CHARTER costed (~8–12 ns).
//
// The iframe lives on the thread's datastack (heap chunks), so a lazy
// PyFrameObject created by sys._getframe can take ownership via
// _PyFrame_ClearExceptCode rather than dangle at a C-stack address.
//
// Layout comes from the target headers. A field rename or GIL/free-threaded
// split is a compile error here (I8). GIL 3.14.7: FRAME_SPECIALS_SIZE == 10.

#ifndef Py_GIL_DISABLED
static_assert(FRAME_SPECIALS_SIZE == 10,
              "cp314 _PyInterpreterFrame specials changed; update C1b");
#endif

// P2d: keeping the codegen location fast path OFF while a LINE tool can
// fire.
//
// A location update is emitted as: if (unit_table[slot] != 0 && tstate !=
// NULL && tstate->c_tracefunc == NULL) inline the instr_ptr/f_lineno store;
// else call the runtime (pyc_rt_set_lasti). The inline store was written
// before monitoring LINE existed and never calls the runtime, so a LINE tool
// registered after a slot's first visit would never see that slot again --
// measured on the mon_line probe: B=0 against the oracle's 12018, because
// events fired from ceval's INSTRUMENTED_LINE only while functions were in
// their warmup window.
//
// The fix stays inside the runtime: a NULL pyc_rt_tstate is the gate's
// documented "call the runtime" trigger (codegen.cpp, emit_loc_update: "A
// null thread-state pointer also calls"), so while a monitoring LINE tool
// can fire we hold pyc_rt_tstate NULL and every location update takes the
// slow path, where set_lasti_impl delivers the event. Tool 7
// (PY_MONITORING_SYS_TRACE_ID) is excluded: settrace's LINE is served by
// maybe_line_trace through the gate's own live c_tracefunc check, and bit 7
// without a tracer fires nothing. Local-only registrations
// (monitoring.set_local_events) are per-code and invisible here;
// set_lasti_impl's mon_line check catches them on the first slow visit and
// holds the thread on the slow path from then on.
static bool line_tool_active(PyThreadState* ts) {
    if (!ts) return false;
    uint8_t tools = ts->interp->monitors.tools[PY_MONITORING_EVENT_LINE];
    return (tools & (uint8_t)~(1u << PY_MONITORING_SYS_TRACE_ID)) != 0;
}

// CPython's eval loop calls this when eval_breaker has events. It runs
// signal handlers AND detaches the GIL only if another thread asked
// (_PY_GIL_DROP_REQUEST_BIT). Unconditional SaveThread/RestoreThread
// deadlocked test_logging; this is the request-only path.
extern "C" int pyc_rt_handle_pending(void) {
    pyc_rt_gil_ensure();
    PyThreadState* ts = PyThreadState_Get();
    // P2d: codegen calls this at every loop head (amortised to one call per
    // 2048 iterations by pyc_rt_periodic_due), the one in-body trigger
    // point: a tool registered inside a running body must take the fast
    // path off before the next cached slot is revisited.
    if (line_tool_active(ts)) pyc_rt_tstate = nullptr;
    return _Py_HandlePending(ts);
}

// GIL-free phi-while (unboxing step 11): the body is provably heap-free, so
// it MAY run without the GIL. But 3.14's SaveThread/RestoreThread is a full
// stop-the-world-aware GIL handoff (~54 ns/pair, measured), and CPython's
// own eval loop releases only when another thread set the drop-request bit.
// This is that request, checked per iteration with one relaxed atomic load:
// nobody waiting keeps the GIL held at ~zero cost, and a waiting thread gets
// the per-iteration preemption the unconditional drop used to give. Returns
// 1 if the GIL was dropped (the existing pyc_rt_gil_acquire sites must run),
// 0 if it stayed held.
extern "C" int pyc_rt_gil_drop_requested(void) {
    return _Py_eval_breaker_bit_is_set(PyThreadState_Get(),
                                      _PY_GIL_DROP_REQUEST_BIT)
               ? 1
               : 0;
}

extern "C" int pyc_rt_gil_maybe_release(void) {
    if (!pyc_rt_gil_drop_requested()) return 0;
    pyc_rt_gil_release();
    return 1;
}

// The generated body reads this instead of calling PyThreadState_Get on
// every line. Nested enters on the same thread store the same pointer.
// A null means this thread has not pushed a frame; codegen then calls.
extern "C" __thread PyThreadState* pyc_rt_tstate = nullptr;

// Offsets for the inline instr_ptr store. static_assert fires in every
// user program if a header bump moves a field or the stackref tag changes.
// The fast path masks f_executable.bits with ~Py_TAG_REFCNT, which is the
// GIL non-debug BITS_TO_PTR_MASKED. Free-threading addresses bytecode
// through the thread-local copy, not co_code_adaptive.
#ifndef Py_GIL_DISABLED
static_assert(sizeof(void*) == 8, "loc fast path stores an 8-byte stackref");
static_assert(sizeof(int) == 4, "unit cache is an i32 table");
static_assert(sizeof(_Py_CODEUNIT) == 2, "code unit width");
static_assert(sizeof(_PyStackRef) == sizeof(uintptr_t), "stackref width");
static_assert(offsetof(_PyStackRef, bits) == 0, "stackref bits");
static_assert(sizeof(PycLocAbi) == 72, "PycLocAbi layout");
static_assert(offsetof(PycLocAbi, ptr_mask) == 56, "PycLocAbi layout");
static_assert(offsetof(PycLocAbi, off_cur) == 64, "PycLocAbi layout");
#else
static_assert(false, "pyc loc fast path is the GIL frame layout");
#endif

extern "C" const PycLocAbi pyc_rt_loc_abi = {
    (long long)offsetof(_PyInterpreterFrame, instr_ptr),
    (long long)offsetof(_PyInterpreterFrame, frame_obj),
    (long long)offsetof(_PyInterpreterFrame, f_executable),
    (long long)offsetof(PyCodeObject, co_code_adaptive),
    (long long)offsetof(PyFrameObject, f_lineno),
    (long long)offsetof(PyThreadState, c_tracefunc),
    (long long)sizeof(_Py_CODEUNIT),
    (unsigned long long)~(uintptr_t)Py_TAG_REFCNT,
    (long long)offsetof(PyThreadState, current_frame),
};

extern "C" void* pyc_rt_interp_enter(PyCodeObject* code, PyObject* globals,
                                     PyObject* locals, PyObject* func) {
    if (!code || !globals) return nullptr;
    PyThreadState* ts = PyThreadState_Get();
    // P2d: hold the fast-path trigger NULL while a LINE tool can fire (see
    // line_tool_active). Nested enters on the same thread store the same
    // (null) value, so the whole thread stays on the slow path; when the
    // tool set goes quiet the next enter restores the pointer.
    pyc_rt_tstate = line_tool_active(ts) ? nullptr : ts;
    int size = code->co_framesize;
    if (size < FRAME_SPECIALS_SIZE) size = FRAME_SPECIALS_SIZE;
    _PyInterpreterFrame* f = _PyThreadState_PushFrame(ts, (size_t)size);
    if (!f) { PyErr_NoMemory(); return nullptr; }
    f->previous = ts->current_frame;
    f->f_executable = PyStackRef_FromPyObjectNew(reinterpret_cast<PyObject*>(code));
    f->f_globals = globals;
    f->f_builtins = PyEval_GetBuiltins();
    if (func && PyFunction_Check(func)) {
        auto* fo = reinterpret_cast<PyFunctionObject*>(func);
        if (fo->func_globals) f->f_globals = fo->func_globals;
        if (fo->func_builtins) f->f_builtins = fo->func_builtins;
    }
    f->f_locals = locals;
    if (locals) Py_INCREF(locals);
    f->frame_obj = nullptr;
    // A CPython frame starts AT the RESUME instruction: PyFrame_GetLineNumber
    // on a fresh frame resolves to co_firstlineno, which is exactly what the
    // PyTrace_CALL event must report (the callee's def line, not the first
    // body line). Starting one unit past RESUME made call events report the
    // line of the first real instruction.
    f->instr_ptr = _PyCode_CODE(code) + code->_co_firsttraceable;
    {
        int nplus = code->co_nlocalsplus;
        if (nplus < 0) nplus = 0;
        // The datastack region holds `size` pointer slots; the frame struct
        // owns the first FRAME_SPECIALS_SIZE of them, the rest is
        // localsplus (codeobject.c: co_framesize = nlocalsplus + stacksize
        // + FRAME_SPECIALS_SIZE). Indexing with `size` here would walk 10
        // slots past the region into the next frame's territory.
        int nslots = size - FRAME_SPECIALS_SIZE;
        if (nslots < 0) nslots = 0;
        if (nplus > nslots) nplus = nslots;
        // Zero the fast slots AND the whole eval-stack region. The compiled
        // body keeps its expression temporaries in C++ registers; the
        // frame's Python stack is never written. Uninitialized heap garbage
        // in those slots only bites when CPython's f_lineno setter
        // (frameobject.c) executes a debugger jump across a stack-depth
        // change: its pop loop PyStackRef_CLOSEs the frame stack, and on
        // garbage that is a segfault. With NULL slots every such pop is a
        // no-op, which is exactly right -- there is nothing in the frame
        // stack to release.
        for (int i = 0; i < nslots; ++i) f->localsplus[i] = PyStackRef_NULL;
        // CPython starts the stack pointer at nplus because its eval loop
        // keeps it live as execution pushes. The compiled flow does not, so
        // a stale depth-0 pointer would make the setter's pop loop read the
        // live local slots first and then run off the end of the array.
        // Pin it at the top of the valid region instead: every pop stays
        // inside the NULL region (pop count <= stacksize = nslots - nplus)
        // and the locals are never touched.
        f->stackpointer = f->localsplus + nslots;
    }
#ifdef Py_GIL_DISABLED
    f->tlbc_index = 0;
#endif
    f->return_offset = 0;
    f->owner = FRAME_OWNED_BY_THREAD;
    f->visited = 0;
#ifdef Py_DEBUG
    f->lltrace = 0;
#endif
    // sys._getframemodulename reads f_funcobj via PyFunction_GetModule.
    // Compiled callables are real PyFunction objects; `func` is the def-time
    // function so a later `__name__` rebind on the module is not picked up.
    PyObject* fn = func;
    if (!fn || !PyFunction_Check(fn)) {
        fn = PyFunction_New(reinterpret_cast<PyObject*>(code), globals);
        if (!fn) {
            Py_XDECREF(locals);
            PyStackRef_CLOSE(f->f_executable);
            _PyThreadState_PopFrame(ts, f);
            return nullptr;
        }
        f->f_funcobj = PyStackRef_FromPyObjectNew(fn);
        Py_DECREF(fn);
    } else {
        f->f_funcobj = PyStackRef_FromPyObjectNew(fn);
    }
    ts->current_frame = f;
    // CPython's eval loop counts Python frames via py_recursion_remaining
    // (_Py_EnterRecursivePy). Py_EnterRecursiveCall only checks C stack, so
    // sys.setrecursionlimit was a no-op for compiled calls.
    if (ts->py_recursion_remaining-- <= 0) {
        ts->py_recursion_remaining++;
        PyErr_SetString(PyExc_RecursionError,
                        "maximum recursion depth exceeded");
        ts->current_frame = f->previous;
        if (locals) Py_DECREF(locals);
        PyStackRef_CLOSE(f->f_funcobj);
        PyStackRef_CLOSE(f->f_executable);
        _PyThreadState_PopFrame(ts, f);
        return nullptr;
    }
    return f;
}

#ifndef CO_FAST_LOCAL
#define CO_FAST_LOCAL 0x20
#define CO_FAST_CELL  0x40
#define CO_FAST_FREE  0x80
#endif

// Allocate a closure cell while the current frame reads as "incomplete",
// matching CPython. CPython allocates the cell in MAKE_CELL, which sits BEFORE
// the RESUME (the first traceable instruction), so when the allocation runs
// the frame is still incomplete. tracemalloc's frame domain starts its
// backchain at the first COMPLETE frame (_PyFrame_GetFirstComplete), so an
// incomplete frame is skipped and the cell is attributed to the CALLER, not
// to this frame -- this is what test_no_incomplete_frames checks.
//
// pyc's synthetic code object has RESUME at offset 0 (_co_firsttraceable ==
// 0), so a pyc frame can never be "incomplete" by the instr_ptr rule
// (instr_ptr < bytecode + 0 is always false). The equivalent window is the
// first branch of _PyFrame_IsIncomplete: owner >= FRAME_OWNED_BY_INTERPRETER.
// Set it around the allocation and restore immediately. The window is a single
// PyCell_New (no re-entrant C-API call inside it reads owner), cell creation
// is rare, and the two byte stores are negligible, so the overhead is a
// non-issue and it is safe when tracemalloc is off too (owner is restored
// before anything else runs).
extern "C" PyObject* pyc_rt_cell_new(PyObject* seed) {
    PyThreadState* ts = PyThreadState_Get();
    _PyInterpreterFrame* f = ts ? ts->current_frame : nullptr;
    char saved = 0;
    if (f) { saved = f->owner; f->owner = FRAME_OWNED_BY_INTERPRETER; }
    PyObject* cell = PyCell_New(seed);
    if (f) f->owner = saved;
    return cell;
}

static _PyInterpreterFrame* frame_from_arg_or_current(void* vp) {
    if (vp) return static_cast<_PyInterpreterFrame*>(vp);
    PyThreadState* ts = PyThreadState_Get();
    return ts ? ts->current_frame : nullptr;
}

static void mark_cell_kind(_PyInterpreterFrame* f, int slot) {
    PyCodeObject* co = reinterpret_cast<PyCodeObject*>(
        PyStackRef_AsPyObjectBorrow(f->f_executable));
    if (!co || slot < 0 || slot >= co->co_nlocalsplus) return;
    if (!co->co_localspluskinds || !PyBytes_Check(co->co_localspluskinds)) return;
    char* kinds = PyBytes_AS_STRING(co->co_localspluskinds);
    if (slot >= PyBytes_GET_SIZE(co->co_localspluskinds)) return;
    // A code object compiled by CPython already carries cell and free bits,
    // including argument flags on the same byte. Replacing the byte drops
    // those flags. The stub's cells are still plain CO_FAST_LOCAL until the
    // prologue stores a cell, which is the only case that needs a write.
    unsigned char cur = (unsigned char)kinds[slot];
    if (cur & (CO_FAST_CELL | CO_FAST_FREE)) return;
    int nfast = co->co_nlocals;
    if (slot >= nfast)
        kinds[slot] = (char)CO_FAST_FREE;
    else
        kinds[slot] = (char)(cur | CO_FAST_LOCAL | CO_FAST_CELL);
}

extern "C" PyObject* pyc_rt_frame_local_borrow(void* vp, int slot) {
    _PyInterpreterFrame* f = frame_from_arg_or_current(vp);
    if (!f || slot < 0) return nullptr;
    PyCodeObject* co = reinterpret_cast<PyCodeObject*>(
        PyStackRef_AsPyObjectBorrow(f->f_executable));
    int nplus = co ? co->co_nlocalsplus : 0;
    if (nplus < 0 || slot >= nplus) return nullptr;
    return PyStackRef_AsPyObjectBorrow(f->localsplus[slot]);
}

extern "C" void pyc_rt_frame_local_set(void* vp, int slot, PyObject* v) {
    _PyInterpreterFrame* f = frame_from_arg_or_current(vp);
    if (!f || slot < 0) { Py_XINCREF(v); return; }
    PyCodeObject* co = reinterpret_cast<PyCodeObject*>(
        PyStackRef_AsPyObjectBorrow(f->f_executable));
    int nplus = co ? co->co_nlocalsplus : 0;
    if (nplus < 0 || slot >= nplus) { Py_XINCREF(v); return; }
    _PyStackRef old = f->localsplus[slot];
    f->localsplus[slot] = v ? PyStackRef_FromPyObjectNew(v) : PyStackRef_NULL;
    PyStackRef_XCLOSE(old);
    if (v && PyCell_Check(v)) mark_cell_kind(f, slot);
}

// PEP 709 LOAD_FAST_AND_CLEAR / the matching STORE_FAST. The snapshot is an
// owned 2-tuple so a landing pad can put the slot back before it drops the
// tuple. A NULL slot is not the same as a slot holding None.
extern "C" PyObject* pyc_rt_slot_take(void* frame, int slot) {
    PyObject* old = pyc_rt_frame_local_borrow(frame, slot);
    int was_null = old ? 0 : 1;
    PyObject* tup = PyTuple_New(2);
    if (!tup) return nullptr;
    PyObject* flag = was_null ? Py_True : Py_False;
    Py_INCREF(flag);
    PyTuple_SET_ITEM(tup, 0, flag);
    PyObject* shown = old ? old : Py_None;
    Py_INCREF(shown);
    PyTuple_SET_ITEM(tup, 1, shown);
    pyc_rt_store_local(frame, slot, nullptr);
    return tup;
}

extern "C" void pyc_rt_slot_put(void* frame, int slot, PyObject* snapshot) {
    if (!snapshot || !PyTuple_Check(snapshot) || PyTuple_GET_SIZE(snapshot) != 2)
        return;
    PyObject* flag = PyTuple_GET_ITEM(snapshot, 0);
    PyObject* obj = PyTuple_GET_ITEM(snapshot, 1);
    if (flag == Py_True)
        pyc_rt_store_local(frame, slot, nullptr);
    else
        pyc_rt_store_local(frame, slot, obj);
}

extern "C" int pyc_rt_frame_local_is_null(int slot) {
    _PyInterpreterFrame* f = frame_from_arg_or_current(nullptr);
    if (!f || slot < 0) return -1;
    PyCodeObject* co = reinterpret_cast<PyCodeObject*>(
        PyStackRef_AsPyObjectBorrow(f->f_executable));
    int nplus = co ? co->co_nlocalsplus : 0;
    if (nplus < 0 || slot >= nplus) return -1;
    return PyStackRef_IsNull(f->localsplus[slot]) ? 1 : 0;
}

// CPython's super_init_without_args: the class cell is whatever free
// variable of the executing frame is named __class__, not a slot chosen
// when the function was compiled.
extern "C" PyObject* pyc_rt_super_from_frame(void) {
    PyThreadState* ts = PyThreadState_Get();
    _PyInterpreterFrame* f = ts ? ts->current_frame : nullptr;
    PyCodeObject* co = nullptr;
    if (f)
        co = reinterpret_cast<PyCodeObject*>(
            PyStackRef_AsPyObjectBorrow(f->f_executable));
    if (!co || !PyCode_Check(co) || co->co_argcount == 0) {
        PyErr_SetString(PyExc_RuntimeError, "super(): no arguments");
        return nullptr;
    }
    if (co->co_nlocalsplus < 1 || PyStackRef_IsNull(f->localsplus[0])) {
        PyErr_SetString(PyExc_RuntimeError, "super(): arg[0] deleted");
        return nullptr;
    }
    PyObject* firstarg = PyStackRef_AsPyObjectBorrow(f->localsplus[0]);
    if (co->co_localspluskinds && PyBytes_Check(co->co_localspluskinds)
        && PyBytes_GET_SIZE(co->co_localspluskinds) > 0
        && ((unsigned char)PyBytes_AS_STRING(co->co_localspluskinds)[0] & CO_FAST_CELL)) {
        if (!firstarg || !PyCell_Check(firstarg)) {
            PyErr_SetString(PyExc_RuntimeError, "super(): arg[0] deleted");
            return nullptr;
        }
        firstarg = PyCell_Get(firstarg);
        if (!firstarg) {
            if (!PyErr_Occurred())
                PyErr_SetString(PyExc_RuntimeError, "super(): arg[0] deleted");
            return nullptr;
        }
    } else {
        Py_INCREF(firstarg);
    }

    static PyObject* klass_name = nullptr;
    if (!klass_name) {
        klass_name = PyUnicode_InternFromString("__class__");
        if (!klass_name) { Py_DECREF(firstarg); return nullptr; }
    }
    PyObject* type = nullptr;
    PyObject* names = co->co_localsplusnames;
    int first_free = PyUnstable_Code_GetFirstFree(co);
    for (int i = first_free; i < co->co_nlocalsplus; ++i) {
        PyObject* name = PyTuple_GET_ITEM(names, i);
        int eq = PyObject_RichCompareBool(name, klass_name, Py_EQ);
        if (eq < 0) { Py_DECREF(firstarg); return nullptr; }
        if (!eq) continue;
        if (PyStackRef_IsNull(f->localsplus[i])) {
            PyErr_SetString(PyExc_RuntimeError, "super(): bad __class__ cell");
            Py_DECREF(firstarg);
            return nullptr;
        }
        PyObject* cell = PyStackRef_AsPyObjectBorrow(f->localsplus[i]);
        if (!cell || !PyCell_Check(cell)) {
            PyErr_SetString(PyExc_RuntimeError, "super(): bad __class__ cell");
            Py_DECREF(firstarg);
            return nullptr;
        }
        type = PyCell_Get(cell);
        if (!type) {
            if (!PyErr_Occurred())
                PyErr_SetString(PyExc_RuntimeError, "super(): empty __class__ cell");
            Py_DECREF(firstarg);
            return nullptr;
        }
        if (!PyType_Check(type)) {
            PyErr_Format(PyExc_RuntimeError,
                         "super(): __class__ is not a type (%s)",
                         Py_TYPE(type)->tp_name);
            Py_DECREF(type);
            Py_DECREF(firstarg);
            return nullptr;
        }
        break;
    }
    if (!type) {
        PyErr_SetString(PyExc_RuntimeError, "super(): __class__ cell not found");
        Py_DECREF(firstarg);
        return nullptr;
    }
    PyObject* builtins = PyEval_GetBuiltins();
    PyObject* fn = builtins ? PyDict_GetItemString(builtins, "super") : nullptr;
    if (!fn) {
        PyErr_SetString(PyExc_SystemError, "super(): builtin missing");
        Py_DECREF(type);
        Py_DECREF(firstarg);
        return nullptr;
    }
    PyObject* args[2] = {type, firstarg};
    PyObject* out = PyObject_Vectorcall(fn, args, 2, nullptr);
    Py_DECREF(type);
    Py_DECREF(firstarg);
    return out;
}

static int maybe_line_trace(_PyInterpreterFrame* f, PyThreadState* ts, int line) {
    if (!ts || ts->tracing || !ts->c_tracefunc) return 0;
    // CPython invariant: a LINE event never fires while an exception is set.
    // The eval loop's error path TAKES the exception out of the thread state
    // (exception_unwind: _PyErr_GetRaisedException) before resuming at the
    // handler, and the exception events isolate it the same way. Calling the
    // user trace function with an exception set would trip the vectorcall
    // result check (SystemError: "returned a result with an exception set")
    // and destroy the program's own exception, so a location update that
    // still sees an in-flight exception must stay silent rather than fire.
    if (PyErr_Occurred()) return 0;
    while (f && _PyFrame_IsIncomplete(f)) f = f->previous;
    if (!f) return 0;
    PyFrameObject* fo = _PyFrame_GetFrameObject(f);
    if (!fo) { PyErr_Clear(); return 0; }
    if (!fo->f_trace_lines) return 0;
    // Mirror CPython's sys.settrace fast path (instrumentation.c, the
    // PY_MONITORING_SYS_TRACE_ID special case) exactly:
    //  * what_event is LINE for the call's duration. The f_lineno setter
    //    (frameobject.c) rejects debugger jumps when what_event < 0 and its
    //    allowed-event switch keys off it -- without this, every
    //    `frame.f_lineno = N` inside a trace function raised ValueError.
    //  * f_lineno is a cache (-1 uncomputed, 0 invalid, >0 cached): set it
    //    for the call, reset to 0 afterwards so the next read recomputes
    //    from instr_ptr, which a debugger jump may have moved.
    //  * fo is a borrowed reference; the trace function may clear or free
    //    the frame object, so hold a reference across the call.
    //  * The first argument is c_traceobj, the object the user paired with
    //    the trace function (settrace_to_record pairs the recording list).
    //    Passing the thread state -- which on the main thread lives inside
    //    _PyRuntime -- made any C tracer that dereferences its "object"
    //    argument read garbage and segfault.
    int old_what = ts->what_event;
    ts->what_event = PY_MONITORING_EVENT_LINE;
    ts->tracing++;
    Py_INCREF(fo);
    fo->f_lineno = line;
    int r = ts->c_tracefunc(ts->c_traceobj, fo, PyTrace_LINE, Py_None);
    fo->f_lineno = 0;
    Py_DECREF(fo);
    ts->tracing--;
    ts->what_event = old_what;
    // The trampoline's return is the ONLY error signal: it is non-zero iff
    // the user trace function's own call raised (sysmodule.c
    // trace_trampoline: result == NULL). A program exception already in
    // flight when the event fires is NOT an error -- CPython fires the line
    // event with it set (handler-selection, unwind) and keeps propagating it;
    // checking PyErr_Occurred() here would misroute the program's exception
    // into the callback-raised error edge.
    return r;
}

// instr_ptr has to sit on a unit whose location is this source line: traceback
// carets read tb_lasti back through the line table. The compiler passes a
// dense slot (0..n-1) for each site. by_slot[slot] is that unit after the
// first visit; the coordinate maps exist only to fill a slot once. The eval
// stub's padding makes unit (kStubHeaderUnits + slot) that instruction, so a
// stub records the slot directly and never builds the maps.
struct LocKey {
    int line = 0;
    int end_line = 0;
    int col = 0;
    int end_col = 0;
    bool operator==(const LocKey& o) const {
        return line == o.line && end_line == o.end_line &&
               col == o.col && end_col == o.end_col;
    }
};
struct LocKeyHash {
    size_t operator()(const LocKey& k) const {
        size_t h = (size_t)k.line * 1315423911u;
        h ^= (size_t)k.end_line + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= (size_t)k.col + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= (size_t)k.end_col + 0x9e3779b9u + (h << 6) + (h >> 2);
        return h;
    }
};
struct LocIndex {
    // -1: this slot has not been resolved yet. A resolved unit is >= 0.
    std::vector<int> by_slot;
    bool direct = false;
    std::unordered_map<LocKey, int, LocKeyHash> exact;
    std::unordered_map<LocKey, int, LocKeyHash> start_col;
    std::unordered_map<int, int> line_only;
};

static std::unordered_map<PyCodeObject*, LocIndex*> g_loc_index;
// Lines a debugger jump may REDIRECT to, per code object: the statement
// line heads the compiler's codegen branches to in its jump table. The
// f_lineno setter accepts any line with a unit (its stack analysis runs on
// the synthetic bytecode), but the compiled flow can only land where codegen
// put a branch target; a jump elsewhere must not be reported as a redirect.
static std::unordered_map<PyCodeObject*, std::unordered_set<int>> g_jump_lines;
static std::unordered_set<int64_t> g_loc_watched;
static thread_local int g_loc_building = 0;
// DISABLEd LINE tools per code unit. CPython clears the tool's bit for the
// unit (remove_line_tools, instrumentation.c:864) so that unit stops firing
// LINE for that tool; pyc's native code does not run the per-unit tool bits
// ceval consults, so the disabled set lives here, keyed by code unit. It
// persists until the code object is destroyed; see notes/p2d-firing-rule.md
// §4 for the residual divergence (CPython also re-enables on a tool's LINE
// off->on transition or on restart_events()).
static std::unordered_map<PyCodeObject*,
                          std::unordered_map<int, uint8_t>> g_line_disabled;
// Bumped before an index is freed, so a thread-local pointer cannot be used
// after the code object that owned it is destroyed.
static uint64_t g_loc_epoch = 1;
struct LocHot {
    PyCodeObject* co = nullptr;
    LocIndex* idx = nullptr;
    uint64_t epoch = 0;
};
static thread_local LocHot g_loc_hot;

static int loc_as_int(PyObject* item, int index) {
    PyObject* v = PyTuple_GetItem(item, index);
    if (!v || v == Py_None) return -1;
    long n = PyLong_AsLong(v);
    if (n == -1 && PyErr_Occurred()) {
        PyErr_Clear();
        return -1;
    }
    return (int)n;
}

static int loc_watch(PyCodeEvent event, PyCodeObject* co) {
    if (event != PY_CODE_EVENT_DESTROY || !co) return 0;
    auto it = g_loc_index.find(co);
    if (it != g_loc_index.end()) {
        g_loc_epoch++;
        delete it->second;
        g_loc_index.erase(it);
    }
    g_jump_lines.erase(co);
    g_line_disabled.erase(co);
    return 0;
}

extern "C" void pyc_rt_note_jump_lines(PyCodeObject* co, const int* lines,
                                       int nlines) {
    if (!co || !lines || nlines <= 0) return;
    auto& set = g_jump_lines[co];
    for (int i = 0; i < nlines; ++i) set.insert(lines[i]);
}

// Per interpreter. An interpreter id is not reused, so a destroyed
// interpreter cannot make the next one skip registration.
static bool ensure_loc_watch() {
    PyInterpreterState* interp = PyInterpreterState_Get();
    int64_t id = PyInterpreterState_GetID(interp);
    if (id < 0) {
        PyErr_Clear();
        return false;
    }
    if (!g_loc_watched.insert(id).second) return true;
    if (PyCode_AddWatcher(loc_watch) < 0) {
        PyErr_Clear();
        g_loc_watched.erase(id);
        return false;
    }
    return true;
}

// The eval stub's linetable is built so unit (kStubHeaderUnits + slot) has this location.
// A real code object can have some other instruction at that unit with the
// same start column and a shorter span; accepting it drops the end column
// (test_with.NestedWith.testExceptionLocation reported self.InitRaises
// without the call parentheses).
static bool is_eval_stub(PyCodeObject* co) {
    PyObject* names = co->co_names;
    if (!names || !PyTuple_Check(names) || PyTuple_GET_SIZE(names) != 1)
        return false;
    PyObject* n = PyTuple_GET_ITEM(names, 0);
    if (!PyUnicode_Check(n)) return false;
    int cmp = PyUnicode_CompareWithASCIIString(n, "__pyc_eval__");
    if (cmp == -1 && PyErr_Occurred()) PyErr_Clear();
    return cmp == 0;
}

// end_line is part of the key: CPython stamps a BINARY_OP with the whole
// expression span, so `x += (` on line N (end N+3) and the LOAD of the
// target `x` on line N share (line, col, end_col) and differ only in
// end_line. Keying on three coordinates made the two units collide and the
// caret render for the target instead of the multi-line expression.
static int lookup_loc(const LocIndex* idx, int line, int end_line, int col,
                      int end_col) {
    if (col >= 0 && end_col >= 0) {
        auto it = idx->exact.find(LocKey{line, end_line, col, end_col});
        if (it != idx->exact.end()) return it->second;
    }
    if (col >= 0) {
        auto it = idx->start_col.find(LocKey{line, 0, col, 0});
        if (it != idx->start_col.end()) return it->second;
    }
    auto it = idx->line_only.find(line);
    if (it != idx->line_only.end()) return it->second;
    return -1;
}

static LocIndex* loc_hot_get(PyCodeObject* co) {
    if (g_loc_hot.co == co && g_loc_hot.epoch == g_loc_epoch)
        return g_loc_hot.idx;
    return nullptr;
}

static void loc_hot_set(PyCodeObject* co, LocIndex* idx) {
    g_loc_hot.co = co;
    g_loc_hot.idx = idx;
    g_loc_hot.epoch = g_loc_epoch;
}

// -1 if this slot has not been resolved. The stored value is the unit.
static int slot_cached(const LocIndex* idx, int slot) {
    if (slot < 0 || (std::size_t)slot >= idx->by_slot.size()) return -1;
    return idx->by_slot[(std::size_t)slot];
}

static void slot_store(LocIndex* idx, int slot, int off) {
    if (slot < 0 || off < 0) return;
    if ((std::size_t)slot >= idx->by_slot.size())
        idx->by_slot.resize((std::size_t)slot + 1, -1);
    idx->by_slot[(std::size_t)slot] = off;
}

static LocIndex* build_loc_index(PyCodeObject* co) {
    if (!ensure_loc_watch()) return nullptr;
    auto* idx = new LocIndex;
    PyObject* saved = PyErr_GetRaisedException();
    PyObject* it = PyObject_CallMethod(
        reinterpret_cast<PyObject*>(co), "co_positions", nullptr);
    if (!it) {
        PyErr_Clear();
        delete idx;
        PyErr_SetRaisedException(saved);
        return nullptr;
    }
    int unit = 0;
    for (;;) {
        PyObject* item = PyIter_Next(it);
        if (!item) {
            if (PyErr_Occurred()) PyErr_Clear();
            break;
        }
        if (PyTuple_Check(item) && PyTuple_GET_SIZE(item) >= 4) {
            int line = loc_as_int(item, 0);
            int end_line = loc_as_int(item, 1);
            int col = loc_as_int(item, 2);
            int end_col = loc_as_int(item, 3);
            if (line > 0) {
                if (end_line <= 0) end_line = line;
                if (col >= 0 && end_col >= 0)
                    idx->exact.try_emplace(LocKey{line, end_line, col, end_col}, unit);
                if (col >= 0)
                    idx->start_col.try_emplace(LocKey{line, 0, col, 0}, unit);
                idx->line_only.try_emplace(line, unit);
            }
        }
        Py_DECREF(item);
        unit++;
    }
    Py_DECREF(it);
    PyErr_SetRaisedException(saved);
    g_loc_index[co] = idx;
    return idx;
}

// One PyCode_Addr2Location per unit. Used only when the index cannot be
// built; the indexed path is the one that runs.
static int unit_for_source(PyCodeObject* co, int line, int end_line, int col,
                           int end_col, int legacy) {
    Py_ssize_t nbytes = _PyCode_NBYTES(co);
    int exact = -1, start_only = -1, first = -1;
    for (int addr = 0; addr + 1 < nbytes; addr += (int)sizeof(_Py_CODEUNIT)) {
        int sl = 0, el = 0, sc = -1, ec = -1;
        if (!PyCode_Addr2Location(co, addr, &sl, &sc, &el, &ec)) continue;
        if (sl != line) continue;
        if (end_line > 0 && el > 0 && el != end_line) continue;
        int unit = addr / (int)sizeof(_Py_CODEUNIT);
        if (first < 0) first = unit;
        if (col >= 0 && sc == col && start_only < 0) start_only = unit;
        if (col >= 0 && end_col >= 0 && sc == col && ec == end_col && exact < 0)
            exact = unit;
    }
    if (exact >= 0) return exact;
    if (start_only >= 0) return start_only;
    if (first >= 0) return first;
    return legacy;
}

// 0 in the generated table means "not resolved". The stored value is unit+1.
// Every writer stores the same unit for a slot, so a plain store is enough.
static void cache_unit(int* cache, int slot, int unit) {
    if (!cache || slot < 0 || unit < 0) return;
    cache[slot] = unit + 1;
}

// --- sys.monitoring LINE firing (P2d) ------------------------------------
//
// The rule, from the target's eval loop (notes/p2d-firing-rule.md):
// CPython fires LINE at INSTRUMENTED_LINE units -- line starts, jump targets
// and exception handlers -- unless the previous unit is on the same line
// (the RESUME case excepted), for the union of the global tool set and the
// code's local (set_local_events) registrations, minus PY_MONITORING_SYS_TRACE_ID,
// which CPython serves through the c_tracefunc special case instead
// (_Py_call_instrumentation_line, instrumentation.c:1298). settrace ALSO
// fires same-line backward jumps through tool 7's JUMP adapter
// (sys_trace_jump_func, legacy_tracing.c) -- that is the force slot's case,
// and a monitoring-only tool never sees it (measured: a one-line loop gives
// settrace 1003 vs monitoring 3 on 3.14.7). So the tool loop below fires on
// every do_fire EXCEPT the force slot, and settrace keeps its own path.

// The tool set a LINE event fires for on `code`, with bit 7 cleared: pyc
// delivers the settrace LINE through maybe_line_trace's c_tracefunc special
// case, the mirror of CPython's own, which clears the bit before the tool
// loop (instrumentation.c:1331-1357); serving it through tool 7's registered
// callback as well would fire the tracer twice. Local registrations are
// version-checked the way update_instrumentation_data does
// (instrumentation.c:1681-1687): a freed-and-reused tool id invalidates the
// code's local bits, and a stale bit must not fire.
static uint8_t line_fire_tools(PyThreadState* ts, PyCodeObject* code) {
    PyInterpreterState* interp = ts->interp;
    uint8_t tools = interp->monitors.tools[PY_MONITORING_EVENT_LINE];
    _PyCoMonitoringData* mon = code->_co_monitoring;
    if (mon) {
        uint8_t local = mon->local_monitors.tools[PY_MONITORING_EVENT_LINE];
        for (int t = 0; t < PY_MONITORING_TOOL_IDS; ++t) {
            if (!((local >> t) & 1u)) continue;
            if (mon->tool_versions[t] != interp->monitoring_tool_versions[t])
                continue;  // tool id freed/reused: registration is stale
            tools |= (uint8_t)(1u << t);
        }
    }
    tools &= (uint8_t)~(1u << PY_MONITORING_SYS_TRACE_ID);
    return tools;
}

// True when a LINE event could fire for the current frame right now: a
// settrace tracer is installed, or a tool has LINE registered for the
// frame's code. Bit 7 alone (settrace) without c_tracefunc fires nothing
// (instrumentation.c:1332 checks c_tracefunc != NULL).
static bool line_will_fire_frame(PyThreadState* ts) {
    if (!ts) return false;
    if (ts->c_tracefunc) return true;
    _PyInterpreterFrame* f = ts->current_frame;
    if (!f) return false;
    PyCodeObject* co = reinterpret_cast<PyCodeObject*>(
        PyStackRef_AsPyObjectBorrow(f->f_executable));
    return co && line_fire_tools(ts, co) != 0;
}

// A LINE callback returned DISABLE: clear the tool's bit for this code unit
// (CPython: remove_line_tools, instrumentation.c:864).
static void line_disable(PyCodeObject* code, int unit, int tool) {
    if (unit < 0 || tool < 0 || tool >= PY_MONITORING_TOOL_IDS) return;
    g_line_disabled[code][unit] |= (uint8_t)(1u << tool);
}

// Defined below with the other monitoring delivery; declared here because
// set_lasti_impl fires LINE through it.
static int fire_monitor(_PyInterpreterFrame* f, int event,
                        PyObject* const* extras, int nextra,
                        int line_arg = -1);

static int set_lasti_impl(int slot, int line, int end_line, int col,
                          int end_col, bool fire, bool force, bool always = false,
                          int* cache = nullptr) {
    // slot -1 means "no compiler-assigned slot": the unit is resolved from the
    // source coordinates alone (lookup_loc / unit_for_source) and nothing is
    // cached by slot. Used by pyc_rt_fire_line, which fires a line event at a
    // point the compiler cannot place a location update.
    if (slot < -1 || line < 1) return -1;
    if (end_line <= 0) end_line = line;
    pyc_rt_gil_ensure();
    PyThreadState* ts = PyThreadState_Get();
    _PyInterpreterFrame* f = ts->current_frame;
    if (!f) return -1;
    PyCodeObject* co = reinterpret_cast<PyCodeObject*>(
        PyStackRef_AsPyObjectBorrow(f->f_executable));
    if (!co) return -1;
    // Py_SIZE is the code-unit count. PyCode_GetCode copies the bytecode
    // into a cached bytes object on first use and takes a reference after
    // that; neither is needed to clamp the unit.
    // A LINE tool registered for this code (globally or locally) makes the
    // slow path mandatory: the cached fast path below would skip both the
    // fire decision and the monitoring delivery. Zero cost while no tool
    // has LINE: one read of the interpreter's tool byte.
    uint8_t mon_line = line_fire_tools(ts, co);
    // P2d: the fire decision lives here, so the codegen fast path must not
    // run while a LINE tool can fire for this code: hold pyc_rt_tstate NULL
    // (the gate's "call the runtime" trigger, see line_tool_active). This
    // also catches local-only registrations (set_local_events), which
    // line_tool_active cannot see, on their first slow visit. When the tool
    // set goes quiet again, restore the pointer so the gate resumes the
    // inline store on the next update. Restoring is safe here by
    // definition: a frame is current (the !f early return above), so this
    // thread has pushed a frame and pyc_rt_tstate's "null means no frame"
    // contract does not apply.
    if (mon_line) {
        pyc_rt_tstate = nullptr;
    } else if (pyc_rt_tstate == nullptr) {
        pyc_rt_tstate = ts;
    }
    // No tracer, no LINE tool, and this slot's unit is already known.
    // f_lineno and a traceback both read instr_ptr, so the steady state
    // still stores it. The coordinate lookup and the line-table walk run on
    // the first visit of the slot, maybe_line_trace runs only while
    // c_tracefunc is set, and the monitoring LINE only while mon_line is set.
    if (!ts->c_tracefunc && !mon_line) {
        LocIndex* hot = loc_hot_get(co);
        int hit = hot ? slot_cached(hot, slot) : -1;
        if (hit >= 0) {
            f->instr_ptr = _PyCode_CODE(co) + hit;
            if (f->frame_obj) f->frame_obj->f_lineno = line;
            // The IR cache missed (that is why this call ran) or a tracer
            // has since been cleared. Record the unit so the next untraced
            // visit stores instr_ptr without calling.
            cache_unit(cache, slot, hit);
            return -1;
        }
    }
    Py_ssize_t nunits = Py_SIZE(co);
    if (nunits <= 0) return -1;
    // The eval stub's linetable puts location `slot` at unit
    // (kStubHeaderUnits + slot); a slot-less call (slot -1) has no such
    // convention and falls back to the first traceable unit if the coordinate
    // walk comes up empty.
    int legacy = (slot >= 0) ? kStubHeaderUnits + slot : co->_co_firsttraceable;
    if (legacy < co->_co_firsttraceable) legacy = co->_co_firsttraceable;
    if (legacy >= nunits) legacy = (int)nunits - 1;

    LocIndex* idx = loc_hot_get(co);
    if (!idx) {
        auto have = g_loc_index.find(co);
        if (have != g_loc_index.end()) {
            idx = have->second;
            loc_hot_set(co, idx);
        }
    }
    int off = idx ? slot_cached(idx, slot) : -1;
    if (off < 0 && !g_loc_building) {
        if (!idx && is_eval_stub(co)) {
            // build_linemap wrote this location at unit (kStubHeaderUnits + slot).
            // The watcher frees the index; skip caching if it cannot be
            // registered, and recompute the unit on the next call.
            // A slot-less call has no such convention: leave off < 0 and let
            // the tail walk the stub's real linetable for the line's unit.
            if (ensure_loc_watch()) {
                idx = new LocIndex;
                idx->direct = true;
                g_loc_index[co] = idx;
                loc_hot_set(co, idx);
            }
            off = (slot >= 0) ? legacy : -1;
        } else if (!idx) {
            g_loc_building++;
            idx = build_loc_index(co);
            g_loc_building--;
            if (idx) loc_hot_set(co, idx);
            off = idx ? lookup_loc(idx, line, end_line, col, end_col)
                      : unit_for_source(co, line, end_line, col, end_col,
                                        legacy);
        } else if (idx->direct) {
            off = (slot >= 0) ? legacy : -1;
        } else {
            off = lookup_loc(idx, line, end_line, col, end_col);
        }
    } else if (off < 0) {
        off = unit_for_source(co, line, end_line, col, end_col, legacy);
    }
    if (off < 0) {
        // Slot-less: the unit comes from the source coordinates alone (the
        // stub's linetable carries real per-unit positions). Only a slot call
        // falls back to its (kStubHeaderUnits + slot) convention.
        if (slot < 0) off = unit_for_source(co, line, end_line, col, end_col,
                                            legacy);
        if (off < 0) off = legacy;
    }
    if (off >= nunits) off = (int)nunits - 1;
    if (idx) slot_store(idx, slot, off);
    // Including the keep_instr case: the cached value is this slot's unit,
    // not the instruction the back edge left in place. An untraced visit
    // does move instr_ptr, so the unit is what the inline store must write.
    cache_unit(cache, slot, off);
    // fire=false is the quiet variant: the location update is for the
    // traceback caret (the AddTraceback path and quiet_loc slots), not a
    // line event.
    //
    // Whether a loud update FIRES is CPython's unit rule, decided here
    // rather than at compile time: a LINE event fires when the line of the
    // unit being entered differs from the line of the unit the frame is
    // currently on. A loop's back edge re-enters an earlier unit, so the
    // same slot can be entered from a different line on every pass, and no
    // emission order the compiler sees can decide that. The frame's current
    // unit is the only record of which line was left.
    //
    // A frame is FRESH until its first location update moves instr_ptr off
    // the RESUME unit. CPython fires the first marked unit after RESUME
    // even when its line equals co_firstlineno (the prev_opcode == RESUME
    // case in _Py_call_instrumentation_line), so a fresh frame's first
    // loud update always fires -- this is what makes `def f(): pass` (body
    // on the def line) report a line event.
    //
    // force is the back-edge variant (pyc_rt_set_lasti_be). CPython fires a
    // backward jump's line event in exactly two complementary cases, and this
    // slot is the half the re-entered check slot does NOT cover:
    //   line changed -> the re-entered check slot fires it (normal rule),
    //                    so this back edge must stay silent, or it doubles;
    //   same line    -> no unit on the way in changes line, so nothing would
    //                    fire; the legacy jump handler fires the unchanged
    //                    line for same-line BACKWARD jumps (this is why a
    //                    one-line list comp fires per iteration).
    // Net: one event per back edge, in both cases, attributed to the check
    // line.
    //
    // always is the comprehension-cleanup variant (pyc_rt_unwind_line). The
    // exception-table handler is its own line start, so the cleanup fires
    // whether or not its line equals the raising instruction. It is not a
    // back edge: a line change must still fire.
    //
    // The back edge is stamped with the CHECK line. When it does not fire
    // (the line-changing case) it must NOT move instr_ptr to the check line:
    // the re-entered check slot then compares against the BODY unit it came
    // from, sees a line change, and fires. Storing the check line here would
    // make that re-entry look same-line and swallow the event.
    const bool fresh =
        f->instr_ptr == _PyCode_CODE(co) + co->_co_firsttraceable;
    bool do_fire = fire;
    bool keep_instr = false;
    if (do_fire && (ts->c_tracefunc || mon_line) && f->instr_ptr && !fresh) {
        int prev = (int)(f->instr_ptr - _PyCode_CODE(co));
        if (prev < 0) prev = 0;
        if (prev >= nunits) prev = (int)nunits - 1;
        int pl = 0, pc = 0, pel = 0, pec = 0;
        bool same = PyCode_Addr2Location(co, prev * (int)sizeof(_Py_CODEUNIT),
                                         &pl, &pc, &pel, &pec) && pl == line;
        if (always) {
            do_fire = true;
        } else if (force) {
            do_fire = same;
            if (!do_fire) keep_instr = true;
        } else {
            do_fire = !same;
        }
    }
    _Py_CODEUNIT* placed = nullptr;
    if (!keep_instr) {
        f->instr_ptr = _PyCode_CODE(co) + off;
        placed = f->instr_ptr;
        if (f->frame_obj && line > 0) f->frame_obj->f_lineno = line;
    }
    if (!do_fire) return -1;
    // CPython's order (instrumentation.c:1298): the settrace special case
    // runs first and its error returns before the tool loop, so a tracer
    // that raised suppresses the monitoring delivery for this event. The
    // force slot is the settrace JUMP-adapter case (a same-line backward
    // jump, sys_trace_jump_func): a monitoring-only tool never sees it
    // (notes/p2d-firing-rule.md §2), so `!force` gates the tool loop.
    if (ts->c_tracefunc) {
        if (maybe_line_trace(f, ts, line) != 0) return -2;
    }
    if (mon_line && !force) {
        // fire_monitor guards PyErr_Occurred/ts->tracing/CO_NO_MONITORING_EVENTS;
        // -2 means a callback RAISED (its exception is left set): the call
        // site routes it to its error edge exactly as CPython routes an
        // instrumentation callback error from INSTRUMENTED_LINE.
        if (fire_monitor(f, PY_MONITORING_EVENT_LINE, nullptr, 0, line) < 0)
            return -2;
    }
    // The line-event callbacks may redirect execution: a debugger assigns
    // frame.f_lineno and the CPython setter (frameobject.c) rewrites
    // instr_ptr. CPython's eval loop (INSTRUMENTED_LINE) picks up the
    // rewritten pointer and dispatches straight to it, so this call reports
    // the landing line and codegen branches the compiled flow to it. Both
    // delivery paths are checked with one comparison: a settrace tracer
    // redirects through the setter, a monitoring callback could reach the
    // frame through sys._getframe. -2 above already reported a callback
    // that RAISED (the trampoline returning non-zero: the setter rejecting
    // an illegal jump, or a failing user trace function): the exception is
    // left set and the call site routes it to its error edge, exactly as
    // CPython routes a trace-function error to the error: label. An
    // exception already in flight is NOT reported this way (see
    // maybe_line_trace).
    if (!placed || f->instr_ptr == placed) return -1;
    int newoff = (int)(f->instr_ptr - _PyCode_CODE(co));
    if (newoff < 0) newoff = 0;
    if (newoff >= nunits) newoff = (int)nunits - 1;
    int nl = 0, nc = 0, nel = 0, nec = 0;
    if (!PyCode_Addr2Location(co, newoff * (int)sizeof(_Py_CODEUNIT),
                              &nl, &nc, &nel, &nec))
        return -1;
    // codegen's jump table branches only to the lines it marked redirectable
    // (statement line heads whose block has no head phis). The setter accepts
    // any line with a unit, so a line codegen cannot land on must not be
    // reported: doing so would branch to a switch case that does not exist.
    // A code object that was never noted (note_jump_lines not called) is
    // treated as having no valid targets, so the jump is silently dropped
    // rather than routed into an unhandled switch arm.
    auto jt = g_jump_lines.find(co);
    if (jt == g_jump_lines.end() || !jt->second.count(nl)) return -1;
    return nl;
}

extern "C" int pyc_rt_set_lasti(int slot, int line, int end_line, int col,
                                int end_col, int* cache) {
    return set_lasti_impl(slot, line, end_line, col, end_col, true, false,
                          false, cache);
}

extern "C" void pyc_rt_set_lasti_q(int slot, int line, int end_line, int col,
                                   int end_col, int* cache) {
    (void)set_lasti_impl(slot, line, end_line, col, end_col, false, false,
                         false, cache);
}

// Loop back edge: see the force note in set_lasti_impl.
extern "C" int pyc_rt_set_lasti_be(int slot, int line, int end_line, int col,
                                   int end_col, int* cache) {
    return set_lasti_impl(slot, line, end_line, col, end_col, true, true,
                          false, cache);
}

// Fire the LINE event for `line` at a point the compiler cannot place a
// location update: the `with` line during exception dispatch, where the
// caller (pyc_rt_exit_exc) has just taken the in-flight exception OUT of the
// raised state, so maybe_line_trace's invariant (no LINE event while an
// exception is set) holds and the event may fire. The unit is resolved from
// the source coordinates alone (slot -1: no compiler-assigned slot, nothing
// cached), landing on the with line's first unit, as CPython's
// WITH_EXCEPT_HANDLER lands on the with line. Same -1 / -2 / landing-line
// return convention as pyc_rt_set_lasti: -1 no redirect, -2 the line-event
// callback raised (its exception is left in the raised state), >0 the
// debugger redirected to that line (instr_ptr already rewritten by the
// f_lineno setter; the redirect takes effect at the next location update).
extern "C" int pyc_rt_fire_line(int line) {
    pyc_rt_gil_ensure();
    PyThreadState* ts = PyThreadState_Get();
    // Not just settrace: CPython marks the exception-table handler a line
    // start, so the with-dispatch LINE fires for registered tools too. The
    // caller (pyc_rt_exit_exc) has taken the in-flight exception OUT of the
    // raised state, so fire_monitor's no-exception guard holds.
    if (!line_will_fire_frame(ts)) return -1;
    return set_lasti_impl(-1, line, line, -1, -1, true, false);
}

// Comprehension exception-table cleanup. CPython takes the exception out of
// the thread state before the handler runs, then the handler's first real
// line fires a LINE event while the fast slots still hold the iteration
// values, and only then does STORE_FAST put the saved slots back. A LINE
// event never fires while an exception is set, and the cleanup line often
// equals the raising line, so neither a normal update nor a back-edge update
// is the right call. instr_ptr is restored: AddTraceback records the raise,
// not the cleanup.
extern "C" int pyc_rt_unwind_line(int line) {
    if (line < 1) return 0;
    pyc_rt_gil_ensure();
    PyThreadState* ts = PyThreadState_Get();
    // Not just settrace: the handler's LINE fires for registered tools too
    // (the handler is a line start; the exception is taken out below, so
    // fire_monitor's no-exception guard holds).
    if (!ts || ts->tracing || !line_will_fire_frame(ts)) return 0;
    PyObject* exc = PyErr_GetRaisedException();
    if (!exc) return 0;
    _PyInterpreterFrame* f = ts->current_frame;
    _Py_CODEUNIT* saved = f ? f->instr_ptr : nullptr;
    int r = set_lasti_impl(-1, line, line, -1, -1, true, false, true);
    if (f && saved) f->instr_ptr = saved;
    if (r == -2) {
        Py_DECREF(exc);
        return -2;
    }
    PyErr_SetRaisedException(exc);
    return 0;
}

// The 'exception' trace event. CPython fires it (legacy
// PY_MONITORING_EVENT_RAISE / STOP_ITERATION -> PyTrace_EXCEPTION) every time
// an exception is THROWN in a frame: a fresh `raise`, and the moment an
// exception arrives from a callee -- so once per frame in the propagation
// chain. Unlike a LINE update it fires WITH the exception set: it REPORTS it,
// as (type, value, traceback), the exception's current state.
//
// The in-flight exception is taken out of the thread state for the callback's
// duration. That both lets the user's trace function run without it set and
// makes the callback's own error the ONLY exception that can be set after the
// call -- so we can tell it apart from the program's. On success the original
// is restored; if the callback raised, its exception replaces the original and
// stays in flight (CPython propagates the callback's error) and the original
// is dropped.
extern "C" int pyc_rt_trace_exception(void) {
    pyc_rt_gil_ensure();
    PyThreadState* ts = PyThreadState_Get();
    if (!ts || ts->tracing || !ts->c_tracefunc) return 0;
    PyObject* exc = PyErr_GetRaisedException();   // taken out; we own it
    if (exc == NULL) return 0;
    _PyInterpreterFrame* f = ts->current_frame;
    while (f && _PyFrame_IsIncomplete(f)) f = f->previous;
    PyFrameObject* fo = f ? _PyFrame_GetFrameObject(f) : NULL;
    // No frame object to report on: cannot fire, but the exception must not
    // be dropped -- put it back and carry on as if the event never happened.
    if (!fo) { PyErr_SetRaisedException(exc); return 0; }
    PyObject* type = (PyObject*)Py_TYPE(exc);
    PyObject* tb = PyException_GetTraceback(exc); // new ref, or NULL
    PyObject* tb_use = tb ? tb : Py_None;
    PyObject* tuple = PyTuple_Pack(3, type, exc, tb_use);
    if (tb) Py_DECREF(tb);
    if (tuple == NULL) { Py_DECREF(exc); return -2; }
    int old_what = ts->what_event;
    ts->what_event = PY_MONITORING_EVENT_RAISE;
    ts->tracing++;
    Py_INCREF(fo);
    ts->c_tracefunc(ts->c_traceobj, fo, PyTrace_EXCEPTION, tuple);
    Py_DECREF(fo);
    ts->tracing--;
    ts->what_event = old_what;
    Py_DECREF(tuple);
    // Whatever is set now is the callback's own error, never the program's.
    if (PyErr_Occurred() == NULL) {
        PyErr_SetRaisedException(exc);            // restore; steals our ref
        return 0;
    }
    Py_DECREF(exc);                               // callback's error is in flight
    return -2;
}

extern "C" void pyc_rt_set_lineno(int line) {
    pyc_rt_set_location(line, -1, -1);
}

extern "C" void pyc_rt_set_location(int line, int col, int end_col) {
    (void)col;
    (void)end_col;
    if (line < 1) return;
    pyc_rt_gil_ensure();
    PyThreadState* ts = PyThreadState_Get();
    _PyInterpreterFrame* f = ts->current_frame;
    if (!f) return;
    PyCodeObject* co = reinterpret_cast<PyCodeObject*>(
        PyStackRef_AsPyObjectBorrow(f->f_executable));
    if (!co) return;
    PyObject* raw = PyCode_GetCode(co);
    if (!raw) { PyErr_Clear(); return; }
    Py_ssize_t nunits = PyBytes_GET_SIZE(raw) / (Py_ssize_t)sizeof(_Py_CODEUNIT);
    Py_DECREF(raw);
    if (nunits <= 0) return;
    int off = line - co->co_firstlineno;
    if (off < 0) off = 0;
    if (off < co->_co_firsttraceable) off = co->_co_firsttraceable;
    if (off >= nunits) off = (int)nunits - 1;
    f->instr_ptr = _PyCode_CODE(co) + off;
    if (f->frame_obj) f->frame_obj->f_lineno = line;
    if (ts->c_tracefunc) maybe_line_trace(f, ts, line);
}

extern "C" void pyc_rt_traceback_here(void) {
    pyc_rt_gil_ensure();
    PyObject *t = nullptr, *v = nullptr, *tb = nullptr;
    PyErr_Fetch(&t, &v, &tb);
    if (!t) return;
    PyThreadState* ts = PyThreadState_Get();
    _PyInterpreterFrame* f = ts->current_frame;
    while (f && _PyFrame_IsIncomplete(f)) f = f->previous;
    if (!f) { PyErr_Restore(t, v, tb); return; }
    PyFrameObject* fo = _PyFrame_GetFrameObject(f);
    if (!fo) { PyErr_Clear(); PyErr_Restore(t, v, tb); return; }
    // No "is the top entry already this frame?" check: CPython's error:
    // label calls PyTraceBack_Here unconditionally, and the same frame
    // legitimately appears twice when an exception is re-raised in it
    // (a bare re-raise appends nothing; an explicit `raise exc` appends).
    // The entry COUNT is the contract: one per error: pass, and the
    // re-route pads (re-raise, with/finally cleanup, dispatch no-match)
    // no longer pass through here.
    PyErr_Restore(t, v, tb);
    PyTraceBack_Here(fo);
}

static void snapshot_newlocals_into_fast(_PyInterpreterFrame* f) {
    PyObject* dict = f->f_locals;
    if (!dict || !PyDict_Check(dict)) return;
    PyCodeObject* co = reinterpret_cast<PyCodeObject*>(
        PyStackRef_AsPyObjectBorrow(f->f_executable));
    if (!co || !(co->co_flags & CO_NEWLOCALS)) return;
    PyObject* names = co->co_localsplusnames;
    if (!names || !PyTuple_Check(names)) {
        Py_CLEAR(f->f_locals);
        return;
    }
    int nplus = co->co_nlocalsplus;
    Py_ssize_t nt = PyTuple_GET_SIZE(names);
    if (nplus > nt) nplus = (int)nt;
    char* kinds = nullptr;
    Py_ssize_t nk = 0;
    if (co->co_localspluskinds && PyBytes_Check(co->co_localspluskinds)) {
        kinds = PyBytes_AS_STRING(co->co_localspluskinds);
        nk = PyBytes_GET_SIZE(co->co_localspluskinds);
    }
    PyObject *et = nullptr, *ev = nullptr, *tb = nullptr;
    PyErr_Fetch(&et, &ev, &tb);
    for (int i = 0; i < nplus; ++i) {
        if (kinds && i < nk && (kinds[i] & (CO_FAST_CELL | CO_FAST_FREE)))
            continue;
        PyObject* name = PyTuple_GET_ITEM(names, i);
        PyObject* val = PyDict_GetItemWithError(dict, name);
        if (!val && PyErr_Occurred()) PyErr_Clear();
        if (!PyStackRef_IsNull(f->localsplus[i]))
            PyStackRef_CLOSE(f->localsplus[i]);
        f->localsplus[i] = val ? PyStackRef_FromPyObjectNew(val)
                               : PyStackRef_NULL;
    }
    Py_CLEAR(f->f_locals);
    PyErr_Restore(et, ev, tb);
}

// Highest set tool id in a monitoring bitset. `bits` is never zero.
static int monitor_msb(uint8_t bits) {
    int tool = 7;
    while ((bits & (uint8_t)(1u << tool)) == 0) --tool;
    return tool;
}

static const char* monitor_event_name(int event) {
    switch (event) {
    case PY_MONITORING_EVENT_PY_UNWIND: return "PY_UNWIND";
    case PY_MONITORING_EVENT_CALL: return "CALL";
    case PY_MONITORING_EVENT_C_RETURN: return "C_RETURN";
    case PY_MONITORING_EVENT_C_RAISE: return "C_RAISE";
    default: return "monitoring";
    }
}

// C_RETURN and C_RAISE are ancillary: the tool bit lives on CALL, and the
// callable is stored under the ancillary event id.
static int monitor_tool_event(int event) {
    if (event == PY_MONITORING_EVENT_C_RETURN ||
        event == PY_MONITORING_EVENT_C_RAISE)
        return PY_MONITORING_EVENT_CALL;
    return event;
}

// Compiled calls never enter ceval, and stub code objects have no per-code
// monitors, so _Py_call_instrumentation would see an empty tool set.
// sys.setprofile and cProfile both register on the interpreter-global bits.
// tstate->tracing is held across each callback; without that the callback
// (itself a compiled function) re-enters this helper forever.
// `extras` is borrowed. nextra 0 is PY_START; 1 is a return value or
// exception; 2 is (callable, arg0) for CALL / C_RETURN / C_RAISE.
// `line_arg >= 0` selects the LINE convention: the callback takes
// (code, line_no) instead of (code, offset), the tool set is the
// global-OR-local LINE set with bit 7 cleared (line_fire_tools), and a
// DISABLE response drops the tool for this code unit (line_disable) the way
// CPython's remove_line_tools does. LINE is the only event with that
// convention; every other event passes the default -1.
static int fire_monitor(_PyInterpreterFrame* f, int event,
                        PyObject* const* extras, int nextra,
                        int line_arg) {
    if (!f) return 0;
    PyThreadState* ts = PyThreadState_Get();
    if (!ts || ts->tracing) return 0;
    // CPython never reaches INSTRUMENTED_LINE with an exception set (the
    // unwind path takes it out before the handler runs), so a LINE delivery
    // that still sees one stays silent -- the same guard maybe_line_trace
    // uses. The other events fire at points where no exception is in flight
    // (their callers take it out themselves), so the guard is LINE-only.
    if (event == PY_MONITORING_EVENT_LINE && PyErr_Occurred()) return 0;
    PyCodeObject* code = reinterpret_cast<PyCodeObject*>(
        PyStackRef_AsPyObjectBorrow(f->f_executable));
    if (!code || (code->co_flags & CO_NO_MONITORING_EVENTS)) return 0;
    int tool_event = monitor_tool_event(event);
    if (tool_event < 0 || tool_event >= _PY_MONITORING_UNGROUPED_EVENTS) return 0;
    if (event < 0 || event >= _PY_MONITORING_EVENTS) return 0;
    PyInterpreterState* interp = ts->interp;
    uint8_t tools;
    if (event == PY_MONITORING_EVENT_LINE) {
        tools = line_fire_tools(ts, code);
    } else {
        tools = interp->monitors.tools[tool_event];
    }
    if (!tools) return 0;

    _Py_CODEUNIT* base = _PyCode_CODE(code);
    long units = 0;
    if (f->instr_ptr && base && f->instr_ptr >= base)
        units = (long)(f->instr_ptr - base);
    if (event == PY_MONITORING_EVENT_LINE) {
        // A tool that DISABLEd this unit is out of the set for it (CPython:
        // remove_line_tools clears the per-unit bit, instrumentation.c:864).
        auto dis = g_line_disabled.find(code);
        if (dis != g_line_disabled.end()) {
            auto bit = dis->second.find((int)units);
            if (bit != dis->second.end())
                tools = (uint8_t)(tools & ~bit->second);
        }
        if (!tools) return 0;
    }
    PyObject* arg1 = line_arg >= 0
        ? PyLong_FromLong(line_arg)
        : PyLong_FromLong(units * (long)sizeof(_Py_CODEUNIT));
    if (!arg1) return -1;

    int nargs = 2 + nextra;
    PyObject* slot[5] = {nullptr, reinterpret_cast<PyObject*>(code), arg1, nullptr, nullptr};
    for (int i = 0; i < nextra && i < 2; ++i) slot[3 + i] = extras[i];
    size_t nargsf = (size_t)nargs | PY_VECTORCALL_ARGUMENTS_OFFSET;
    PyObject** callargs = &slot[1];
    int err = 0;
    while (tools) {
        int tool = monitor_msb(tools);
        tools = (uint8_t)(tools & ~(uint8_t)(1u << tool));
        PyObject* instrument = interp->monitoring_callables[tool][event];
        if (!instrument) continue;
        int old_what = ts->what_event;
        ts->what_event = event;
        ts->tracing++;
        PyObject* res = _PyObject_VectorcallTstate(
            ts, instrument, callargs, nargsf, nullptr);
        ts->tracing--;
        ts->what_event = old_what;
        if (!res) { err = -1; break; }
        int disabled = res == &_PyInstrumentation_DISABLE;
        Py_DECREF(res);
        if (!disabled) continue;
        // Local events: removing a tool rewrites bytecode we do not run.
        // PEP 669 allows a spurious event after DISABLE.
        if (PY_MONITORING_IS_INSTRUMENTED_EVENT(event)) {
            // LINE is per code unit: CPython drops the tool from this unit
            // and keeps serving the other tools; pyc records the drop in
            // g_line_disabled (its native code never runs the ceval bits).
            if (event == PY_MONITORING_EVENT_LINE)
                line_disable(code, (int)units, tool);
            continue;
        }
        PyErr_Format(PyExc_ValueError,
                     "Cannot disable %s events. Callback removed.",
                     monitor_event_name(event));
        Py_CLEAR(interp->monitoring_callables[tool][event]);
        err = -1;
        break;
    }
    Py_DECREF(arg1);
    return err;
}

static _PyInterpreterFrame* caller_frame() {
    PyThreadState* ts = PyThreadState_Get();
    return ts ? ts->current_frame : nullptr;
}

extern "C" int pyc_rt_profile_enter(void* frame) {
    return fire_monitor(static_cast<_PyInterpreterFrame*>(frame),
                        PY_MONITORING_EVENT_PY_START, nullptr, 0);
}

extern "C" int pyc_rt_profile_return(void* frame, PyObject* retval) {
    auto* f = static_cast<_PyInterpreterFrame*>(frame);
    if (retval)
        return fire_monitor(f, PY_MONITORING_EVENT_PY_RETURN, &retval, 1);
    // A NULL return with no exception is an internal failure, not an unwind.
    if (!PyErr_Occurred()) return 0;
    PyObject* exc = PyErr_GetRaisedException();
    if (!exc) return 0;
    int err = fire_monitor(f, PY_MONITORING_EVENT_PY_UNWIND, &exc, 1);
    if (err == 0) PyErr_SetRaisedException(exc);
    else Py_DECREF(exc);
    return err;
}

// CALL / C_RETURN / C_RAISE for a Python-level call. arg0 NULL means the
// instrumentation missing-arg sentinel (no positional argument).
static PyObject* profile_arg0(PyObject* arg0) {
    return arg0 ? arg0 : &_PyInstrumentation_MISSING;
}

extern "C" int pyc_rt_profile_ccall(PyObject* callable, PyObject* arg0) {
    PyThreadState* ts = PyThreadState_Get();
    if (!ts || ts->tracing || !ts->current_frame) return 0;
    if (!ts->interp->monitors.tools[PY_MONITORING_EVENT_CALL]) return 0;
    PyObject* extras[2] = {callable, profile_arg0(arg0)};
    if (fire_monitor(ts->current_frame, PY_MONITORING_EVENT_CALL, extras, 2) < 0)
        return -1;
    return 1;
}

extern "C" int pyc_rt_profile_creturn(PyObject* callable, PyObject* arg0) {
    PyObject* extras[2] = {callable, profile_arg0(arg0)};
    return fire_monitor(caller_frame(), PY_MONITORING_EVENT_C_RETURN, extras, 2);
}

extern "C" int pyc_rt_profile_craise(PyObject* callable, PyObject* arg0) {
    PyThreadState* ts = PyThreadState_Get();
    if (!ts || ts->tracing) return 0;
    if (!ts->interp->monitors.tools[PY_MONITORING_EVENT_CALL]) return 0;
    PyObject* exc = PyErr_GetRaisedException();
    if (!exc) return 0;
    PyObject* extras[2] = {callable, profile_arg0(arg0)};
    int err = fire_monitor(ts->current_frame, PY_MONITORING_EVENT_C_RAISE,
                           extras, 2);
    if (err == 0) PyErr_SetRaisedException(exc);
    else Py_DECREF(exc);
    return err;
}

extern "C" void pyc_rt_interp_leave(void* frame) {
    if (!frame) return;
    auto* f = static_cast<_PyInterpreterFrame*>(frame);
    PyThreadState* ts = PyThreadState_Get();
    ts->py_recursion_remaining++;
    if (ts->current_frame == f) ts->current_frame = f->previous;
    if (f->frame_obj)
        snapshot_newlocals_into_fast(f);
    _PyFrame_ClearExceptCode(f);
    PyStackRef_CLOSE(f->f_executable);
    _PyThreadState_PopFrame(ts, f);
}

static void iframe_capsule_dtor(PyObject* cap) {
    void* f = PyCapsule_GetPointer(cap, "pyc.iframe");
    if (!f) { PyErr_Clear(); return; }
    pyc_rt_interp_leave(f);
}

extern "C" PyObject* pyc_rt_push_frame(PyObject* name, PyObject* locals) {
    PyObject* g = PyEval_GetGlobals();
    if (!g) {
        PyObject* m = PyImport_AddModule("__main__");
        g = m ? PyModule_GetDict(m) : nullptr;
    }
    if (!g || !locals) return nullptr;
    const char* nm = "<class>";
    if (name && PyUnicode_Check(name)) {
        const char* s = PyUnicode_AsUTF8(name);
        if (s && s[0]) nm = s;
    }
    PyCodeObject* co = PyCode_NewEmpty(pyc_rt_source_file(), nm, 1);
    if (!co) return nullptr;
    // GetLocals on an optimized code object rebuilds f_locals from
    // empty fast locals and drops the class namespace mapping, so
    // locals()["x"]=43 would not be visible to LOAD_NAME.
    co->co_flags &= ~CO_OPTIMIZED;
    void* f = pyc_rt_interp_enter(co, g, locals, nullptr);
    Py_DECREF(co);
    if (!f) return nullptr;
    PyObject* cap = PyCapsule_New(f, "pyc.iframe", iframe_capsule_dtor);
    if (!cap) { pyc_rt_interp_leave(f); return nullptr; }
    return cap;
}

extern "C" PyObject* pyc_rt_run_from_frame(PyObject*, PyObject*) {
    PyFrameObject* fo = PyEval_GetFrame();
    _PyInterpreterFrame* f = fo ? fo->f_frame : PyThreadState_Get()->current_frame;
    if (!f) {
        PyErr_SetString(PyExc_RuntimeError, "pyc eval without a frame");
        return nullptr;
    }
    PyObject* code = PyStackRef_AsPyObjectBorrow(f->f_executable);
    if (!code) {
        PyErr_SetString(PyExc_RuntimeError, "pyc eval without a code object");
        return nullptr;
    }
    auto* co = reinterpret_cast<PyCodeObject*>(code);
    int nfree = (int)PyCode_GetNumFree(co);
    if (nfree > 0 && !PyStackRef_IsNull(f->f_funcobj)) {
        PyObject* func = PyStackRef_AsPyObjectBorrow(f->f_funcobj);
        if (func && PyFunction_Check(func)) {
            PyObject* clo = PyFunction_GET_CLOSURE(func);
            if (clo && PyTuple_Check(clo)) {
                Py_ssize_t cn = PyTuple_GET_SIZE(clo);
                int base = PyUnstable_Code_GetFirstFree(co);
                for (int i = 0; i < nfree && i < cn; ++i) {
                    PyObject* cell = PyTuple_GET_ITEM(clo, i);
                    if (PyCell_Check(cell))
                        pyc_rt_frame_local_set(f, base + i, cell);
                }
            }
        }
    }
    return pyc_rt_invoke_code(code, f);
}
