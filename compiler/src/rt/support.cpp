// Internal monitoring bits (PY_RETURN lives on interp->monitors.tools).
// Py_BUILD_CORE has to be set before Python.h, same as frame.cpp.
#define Py_BUILD_CORE 1
#include "pyc/rt/support.hpp"
#include "internal/pycore_interp.h"
#include "internal/pycore_instruments.h"

#include <marshal.h>      // PyMarshal_ReadObjectFromString
#include <frameobject.h>   // PyFrame_New, for synthesised tracebacks
#include <methodobject.h>
// _PyCode_ConstantKey and PyDict_SetDefaultRef come in through Python.h.
// cpython/dictobject.h refuses a direct include.

#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <new>
#include <set>
#include <atomic>
#include <unordered_map>

extern "C" {

// CPython's ordinary PyFunction dispatcher, used when a pyc-managed function
// is given a code object that this compiler did not produce.
extern "C" PyObject* _PyFunction_Vectorcall(PyObject* func,
                                            PyObject* const* stack,
                                            size_t nargsf,
                                            PyObject* kwnames);

// ceval's LOAD_ATTR method form. Declared here so this file does not need
// Py_BUILD_CORE; the symbol is exported from libpython.
extern "C" int _PyObject_GetMethod(PyObject* obj, PyObject* name,
                                   PyObject** method);

// MAKE_FUNCTION's version assignment, same story (Python/bytecodes.c):
// exported from libpython, declared here rather than taking pycore headers.
extern "C" void _PyFunction_SetVersion(PyFunctionObject* func, uint32_t version);

// traceback.c: a fresh traceback entry for the current frame, used by
// CPython's except* naked-exception wrap (_PyEval_ExceptionGroupMatch).
extern "C" PyObject* _PyTraceBack_FromFrame(PyObject* tb_next,
                                            PyFrameObject* frame);

// The module dict of __main__, resolved ONCE.
//
// This used to call PyImport_AddModule("__main__") on every global access --
// building a PyUnicode from the literal, searching sys.modules, and fetching
// the module dict, before the actual lookup even started -- on every read AND
// every write. It was the dominant cost of a global by a wide margin:
//
//     3M iterations      before     after      CPython
//     local  int +=      0.087s     0.091s     0.098s
//     global int +=      0.560s     0.134s     0.132s
//     attribute loop     0.346s     0.134s     0.129s
//
// __main__'s dict does not change for the lifetime of a compiled program, so
// it is resolved at startup and held. All eleven globals_dict() callers see
// the identical borrowed dict they saw before; only the cost changes.
//
// The lazy path stays as a fallback for anything that runs before
// pyc_rt_globals_init, because a borrowed reference to a module that has not
// been created yet is not something to guess at.
static PyObject* g_globals_cache = nullptr;
static std::vector<PyObject*> g_extra_consts;
static PyObject* g_id_enter = nullptr;
static PyObject* g_id_exit = nullptr;
static PyObject* g_id_aenter = nullptr;
static PyObject* g_id_aexit = nullptr;

extern "C" int pyc_rt_stash_marshal(const char* p, Py_ssize_t n) {
    PyObject* o = PyMarshal_ReadObjectFromString(const_cast<char*>(p), n);
    if (!o) return -1;
    g_extra_consts.push_back(o);
    return 0;
}

static PyObject* g_adopted_code = nullptr;

// One compiled program is one compilation unit. CPython merges equal constants
// and equal co_linetable bytes across the code objects of that unit
// (test_compile.TestCompile.test_merge_constants / test_merge_code_attrs).
// Each function is marshalled on its own, so the objects arrive distinct;
// this cache is what puts them back together. It must not collapse True with
// 1, or one code object with another: _PyCode_ConstantKey is what draws those
// lines, and code objects are updated in place rather than replaced.
static PyObject* g_const_cache = nullptr;

static PyObject* const_cache() {
    if (!g_const_cache) g_const_cache = PyDict_New();
    return g_const_cache;
}

static PyObject* object_from_key(PyObject* key) {
    if (PyTuple_CheckExact(key) && PyTuple_GET_SIZE(key) >= 2)
        return Py_NewRef(PyTuple_GET_ITEM(key, 1));
    return Py_NewRef(key);
}

static PyObject* cache_put(PyObject* o) {
    if (o == Py_None || o == Py_Ellipsis) return Py_NewRef(o);
    PyObject* cache = const_cache();
    if (!cache) return nullptr;
    PyObject* key = _PyCode_ConstantKey(o);
    if (!key) return nullptr;
    PyObject* found = nullptr;
    int res = PyDict_SetDefaultRef(cache, key, key, &found);
    Py_DECREF(key);
    if (res < 0) return nullptr;
    PyObject* canon = object_from_key(found);
    Py_DECREF(found);
    return canon;
}

static PyObject* intern_const(PyObject* o);

static int intern_code_fields(PyCodeObject* co) {
    PyObject* consts = intern_const(co->co_consts);
    if (!consts) return -1;
    if (consts != co->co_consts) Py_SETREF(co->co_consts, consts);
    else Py_DECREF(consts);
    PyObject* lines = intern_const(co->co_linetable);
    if (!lines) return -1;
    if (lines != co->co_linetable) Py_SETREF(co->co_linetable, lines);
    else Py_DECREF(lines);
    return 0;
}

static PyObject* intern_tuple(PyObject* o) {
    Py_ssize_t n = PyTuple_GET_SIZE(o);
    PyObject* rebuilt = PyTuple_New(n);
    if (!rebuilt) return nullptr;
    int changed = 0;
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject* item = PyTuple_GET_ITEM(o, i);
        PyObject* u = intern_const(item);
        if (!u) { Py_DECREF(rebuilt); return nullptr; }
        if (u != item) changed = 1;
        PyTuple_SET_ITEM(rebuilt, i, u);
    }
    if (!changed) {
        Py_DECREF(rebuilt);
        return cache_put(o);
    }
    PyObject* canon = cache_put(rebuilt);
    Py_DECREF(rebuilt);
    return canon;
}

static PyObject* intern_frozenset(PyObject* o) {
    if (PySet_Size(o) == 0) return cache_put(o);
    PyObject* it = PyObject_GetIter(o);
    if (!it) return nullptr;
    PyObject* items = PyList_New(0);
    if (!items) { Py_DECREF(it); return nullptr; }
    int changed = 0;
    PyObject* item;
    while ((item = PyIter_Next(it)) != nullptr) {
        PyObject* u = intern_const(item);
        int diff = u != item;
        Py_DECREF(item);
        if (!u) { Py_DECREF(it); Py_DECREF(items); return nullptr; }
        if (diff) changed = 1;
        int app = PyList_Append(items, u);
        Py_DECREF(u);
        if (app < 0) { Py_DECREF(it); Py_DECREF(items); return nullptr; }
    }
    Py_DECREF(it);
    if (PyErr_Occurred()) { Py_DECREF(items); return nullptr; }
    if (!changed) {
        Py_DECREF(items);
        return cache_put(o);
    }
    PyObject* neu = PyFrozenSet_New(items);
    Py_DECREF(items);
    if (!neu) return nullptr;
    PyObject* canon = cache_put(neu);
    Py_DECREF(neu);
    return canon;
}

static PyObject* intern_const(PyObject* o) {
    if (!o) return nullptr;
    if (o == Py_None || o == Py_Ellipsis) return Py_NewRef(o);
    if (PyCode_Check(o)) {
        if (intern_code_fields(reinterpret_cast<PyCodeObject*>(o)) < 0) return nullptr;
        return Py_NewRef(o);
    }
    if (PyTuple_CheckExact(o)) return intern_tuple(o);
    if (PyFrozenSet_CheckExact(o)) return intern_frozenset(o);
    return cache_put(o);
}

extern "C" int pyc_rt_stash_code(const char* p, Py_ssize_t n) {
    if (g_adopted_code) {
        Py_DECREF(g_adopted_code);
        g_adopted_code = nullptr;
    }
    PyObject* o = PyMarshal_ReadObjectFromString(const_cast<char*>(p), n);
    if (!o) return -1;
    if (!PyCode_Check(o)) {
        Py_DECREF(o);
        PyErr_SetString(PyExc_SystemError, "pyc stashed function code is not a code object");
        return -1;
    }
    if (intern_code_fields(reinterpret_cast<PyCodeObject*>(o)) < 0) {
        Py_DECREF(o);
        return -1;
    }
    g_adopted_code = o;
    return 0;
}

extern "C" void pyc_rt_globals_init(void) {
    PyObject* m = PyImport_AddModule("__main__");   // borrowed
    g_globals_cache = m ? PyModule_GetDict(m) : nullptr;   // borrowed
    g_id_enter = PyUnicode_InternFromString("__enter__");
    g_id_exit = PyUnicode_InternFromString("__exit__");
    g_id_aenter = PyUnicode_InternFromString("__aenter__");
    g_id_aexit = PyUnicode_InternFromString("__aexit__");
}

static PyObject* globals_dict() {
    PyObject* g = PyEval_GetGlobals();
    if (g) return g;
    if (g_globals_cache) return g_globals_cache;
    PyObject* m = PyImport_AddModule("__main__");   // borrowed
    return m ? PyModule_GetDict(m) : nullptr;       // borrowed
}

static PyObject* mapping_get(PyObject* map, PyObject* key) {
    if (!map || !key) return nullptr;
    if (PyDict_CheckExact(map)) {
        PyObject* v = nullptr;
        if (PyDict_GetItemRef(map, key, &v) < 0) return nullptr;
        return v;
    }
    PyObject* v = PyObject_GetItem(map, key);
    if (v) return v;
    if (PyErr_ExceptionMatches(PyExc_KeyError)) PyErr_Clear();
    return nullptr;
}

static void raise_name_not_defined(PyObject* name) {
    PyErr_Format(PyExc_NameError, "name '%U' is not defined", name);
    PyObject* exc = PyErr_GetRaisedException();
    if (!exc) return;
    if (PyObject_SetAttrString(exc, "name", name) < 0) PyErr_Clear();
    PyErr_SetRaisedException(exc);
}

// Name lookup inside a CLASS BODY. CPython compiles these to LOAD_NAME:
// the class namespace first, then globals, then builtins. Going straight to
// the global path makes a class-level name invisible to anything else in the
// body -- `x = 7` then `def get(self, k, default=x)` raised NameError, because
// the default is evaluated in the class body, where x is a namespace entry and
// not a global.
PyObject* pyc_rt_load_classname(PyObject* ns, const char* name, PyObject* cell) {
    PyObject* key = PyUnicode_FromString(name);
    if (!key) return nullptr;
    PyObject* v = nullptr;
    if (PyDict_GetItemRef(ns, key, &v) < 0) { Py_DECREF(key); return nullptr; }
    Py_DECREF(key);
    if (v) return v;
    if (cell && PyCell_Check(cell)) {
        v = PyCell_GET(cell);
        if (v) return Py_NewRef(v);
        PyErr_Format(PyExc_NameError,
                     "cannot access free variable '%s' where it is not "
                     "associated with a value in enclosing scope",
                     name ? name : "?");
        return nullptr;
    }
    return pyc_rt_load_global(name);
}

// Global access with the name already built and INTERNED.
//
// pyc_rt_load_global below builds a fresh PyUnicode from the C string on every
// single access -- an allocation, a UTF-8 decode and a hash, per global read --
// and pyc_rt_store_global does the same through PyDict_SetItemString. The name
// is interned instead, so the dict lookup compares pointers and reuses a
// cached hash, which is what CPython's LOAD_GLOBAL relies on.
//
// Worth recording what this is and is not worth. Interning was the FIRST
// hypothesis for the 4.5x gap on globals and it was REFUTED: on its own it
// moved 3M global increments 0.560s -> 0.512s, nowhere near the 0.087s a local
// costs. The gap was the __main__ lookup above. Measured separately once that
// was cached, interning is a real but secondary win -- 0.148/0.176s without,
// 0.122/0.116s with -- which the larger cost had been hiding.
extern "C" PyObject* pyc_rt_load_global_obj(PyObject* name) {
    PyObject* g = globals_dict();
    if (!g) return nullptr;
    PyObject* v = mapping_get(g, name);
    if (v) return v;
    if (PyErr_Occurred()) return nullptr;
    // Not a module global: try builtins. This is what makes `print` an
    // ordinary name lookup rather than a special case in lowering (I3).
    PyObject* b = PyEval_GetBuiltins();             // borrowed
    v = mapping_get(b, name);
    if (v) return v;
    if (PyErr_Occurred()) return nullptr;
    raise_name_not_defined(name);
    return nullptr;
}

extern "C" int pyc_rt_store_global_obj(PyObject* name, PyObject* v) {
    PyObject* g = globals_dict();
    if (!g) return -1;
    return PyDict_SetItem(g, name, v);              // INCREFs v
}

// Build one interned name for the table. Interned so dict lookups compare
// pointers; kept separate from the literal table so literal identity semantics
// are untouched.
extern "C" PyObject* pyc_rt_intern(const char* name) {
    return PyUnicode_InternFromString(name);
}

PyObject* pyc_rt_load_global(const char* name) {
    PyObject* g = globals_dict();
    if (!g) return nullptr;
    PyObject* key = PyUnicode_FromString(name);
    if (!key) return nullptr;

    PyObject* v = mapping_get(g, key);
    if (v) { Py_DECREF(key); return v; }
    if (PyErr_Occurred()) { Py_DECREF(key); return nullptr; }

    // Not a module global: try builtins. This is what makes `print` an
    // ordinary name lookup rather than a special case in lowering (I3).
    PyObject* b = PyEval_GetBuiltins();             // borrowed
    v = mapping_get(b, key);
    if (v) { Py_DECREF(key); return v; }
    if (PyErr_Occurred()) { Py_DECREF(key); return nullptr; }

    raise_name_not_defined(key);
    Py_DECREF(key);
    return nullptr;
}

int pyc_rt_store_global(const char* name, PyObject* v) {
    PyObject* g = globals_dict();
    if (!g) return -1;
    return PyDict_SetItemString(g, name, v);        // INCREFs v
}

thread_local void* tls_module_frame = nullptr;
thread_local PyCodeObject* tls_module_code = nullptr;
static const char* g_source_file = "<pyc>";
static constexpr int kLineSlots = 8192;
static constexpr uint8_t kNop = 27;

static void append_varint(std::vector<char>& o, unsigned val) {
    while (val >= 64) {
        o.push_back(static_cast<char>(64 | (val & 63)));
        val >>= 6;
    }
    o.push_back(static_cast<char>(val));
}
static void append_svarint(std::vector<char>& o, int val) {
    unsigned uval = val < 0 ? (((0u - (unsigned)val) << 1) | 1u)
                            : ((unsigned)val << 1);
    append_varint(o, uval);
}

static bool build_linemap(PyObject** bytecode, PyObject** linetable,
                          const int* locs = nullptr, int nlocs = 0,
                          int firstlineno = 1, int falsy_idx = 1) {
    // falsy_idx: the co_consts index of a falsy value (Py_None). The slot
    // header's LOAD_CONST loads it and the POP_JUMP_IF_TRUE pops it; being
    // falsy, the jump is never taken, so ceval skips the slots (see
    // kEvalCodeSlots).
    // The eval-stub header. Two shapes:
    //
    // kEvalCode (frames with no location slots, e.g. comprehension stubs
    // whose line events are quieted): RESUME; LOAD_CONST 0; PUSH_NULL;
    // CALL 0 + 3 cache units; RETURN_VALUE; then NOP pad to kLineSlots
    // units. Execution ends at the return; nothing is ever parked or
    // executed past it, so the pad needs no locations of its own.
    char kEvalCode[] = {
        '\x80', '\x00',
        '\x52', '\x00',
        '\x21', '\x00',
        '\x34', '\x00',
        0, 0, 0, 0, 0, 0,
        '\x23', '\x00',
        0, 0, 0, 0, 0, 0, 0, 0
    };
    // kEvalCodeSlots (frames with location slots): kStubHeaderUnits units
    // (see support.hpp): RESUME; LOAD_CONST 0; PUSH_NULL; CALL 0 + 3 caches;
    // LOAD_CONST <falsy> (unit 7, arg filled in by the caller);
    // POP_JUMP_IF_TRUE 1 (unit 8); +1 cache; RETURN_VALUE (unit 10). The
    // caller then appends one NOP per location slot (unit
    // kStubHeaderUnits+slot, matching the linetable).
    //
    // The POP_JUMP_IF_TRUE is the reachability trick: at runtime the loaded
    // constant is falsy, so the jump is NOT taken and ceval falls through to
    // the RETURN without ever executing the slots -- the stub therefore fires
    // no line events of its own. But mark_stacks (the 3.14 f_lineno setter's
    // jump validator) follows the jump EDGE, so every slot stays reachable and
    // a debugger line jump is accepted. A RETURN before the slots (old layout)
    // made them unreachable ("can't jump from unreachable code"); letting ceval
    // run the slots made it fire spurious line events.
    //
    // PUSH_NULL is load-bearing in both: the 3.14 CALL reads self_or_null
    // from stack[-1] and the callable from stack[-2], and LOAD_GLOBAL
    // provides that NULL itself ("g + NULL") while LOAD_CONST does not.
    // Without it the CALL reads the slot below the constant and segfaults.
    char kEvalCodeSlots[] = {
        '\x80', '\x00',   // RESUME (0)
        '\x52', '\x00',   // LOAD_CONST 0 (1)  -- the eval function
        '\x21', '\x00',   // PUSH_NULL (2)
        '\x34', '\x00',   // CALL 0 (3)
        0, 0, 0, 0, 0, 0, // CALL caches (4,5,6)
        '\x52', 0,        // LOAD_CONST ? (7)  -- arg set to the falsy const idx
        '\x67', 0x01,     // POP_JUMP_IF_TRUE 1 (8)  -- target = first slot
        0, 0,             // cache (9)
        '\x23', '\x00'    // RETURN_VALUE (10)
    };
    if (!locs || nlocs <= 0) {
        std::vector<char> codebuf(kLineSlots * 2, 0);
        std::memcpy(codebuf.data(), kEvalCode, sizeof kEvalCode);
        for (int i = (int)sizeof kEvalCode; i + 1 < kLineSlots * 2; i += 2)
            codebuf[static_cast<std::size_t>(i)] = static_cast<char>(kNop);
        std::vector<char> lines;
        lines.reserve(static_cast<std::size_t>(kLineSlots) * 6);
        // lasti=0 is RESUME: CPython reports (firstlineno, firstlineno, 0, 0)
        // so traceback prints the def line plus a blank caret line.
        lines.push_back(static_cast<char>(128 | (14 << 3)));
        append_svarint(lines, 0);
        append_varint(lines, 0);
        append_varint(lines, 1);
        append_varint(lines, 1);
        for (int i = 1; i < kLineSlots; ++i) {
            lines.push_back(static_cast<char>(128 | (11 << 3)));
            lines.push_back(0);
            lines.push_back(0);
        }
        *bytecode = PyBytes_FromStringAndSize(codebuf.data(), (Py_ssize_t)codebuf.size());
        *linetable = PyBytes_FromStringAndSize(lines.data(), (Py_ssize_t)lines.size());
        return *bytecode && *linetable;
    }
    int nunits = kStubHeaderUnits + nlocs;  // header + one NOP per slot
    std::vector<char> codebuf(nunits * 2, 0);
    std::memcpy(codebuf.data(), kEvalCodeSlots, sizeof kEvalCodeSlots);
    // Unit 7's LOAD_CONST loads the falsy constant (Py_None); its falseness is
    // what makes the POP_JUMP_IF_TRUE skip the slots at runtime.
    codebuf[15] = static_cast<char>(falsy_idx);
    for (int i = (int)sizeof kEvalCodeSlots; i + 1 < nunits * 2; i += 2)
        codebuf[static_cast<std::size_t>(i)] = static_cast<char>(kNop);
    std::vector<char> lines;
    // Header: kStubHeaderUnits units, all the def line. A linetable entry's
    // 3-bit length field covers at most 8 units, so split the 11-unit header
    // into 8 + 3.
    lines.push_back(static_cast<char>(128 | (14 << 3) | 7));
    append_svarint(lines, 0);
    append_varint(lines, 0);
    append_varint(lines, 1);
    append_varint(lines, 1);
    lines.push_back(static_cast<char>(128 | (14 << 3) | 2));
    append_svarint(lines, 0);
    append_varint(lines, 0);
    append_varint(lines, 1);
    append_varint(lines, 1);
    int prev = firstlineno > 0 ? firstlineno : 1;
    for (int i = 0; i < nlocs; ++i) {
        int line = locs[i * 4];
        int end_line = locs[i * 4 + 1];
        int col = locs[i * 4 + 2];
        int end_col = locs[i * 4 + 3];
        if (line < 1) line = prev;
        if (end_line < line) end_line = line;
        if (col < 0) col = 0;
        if (end_col < 0) end_col = 0;
        if (end_line == line && end_col < col) end_col = col;
        lines.push_back(static_cast<char>(128 | (14 << 3)));
        append_svarint(lines, line - prev);
        append_varint(lines, (unsigned)(end_line - line));
        append_varint(lines, (unsigned)col + 1);
        append_varint(lines, (unsigned)end_col + 1);
        prev = line;
    }
    *bytecode = PyBytes_FromStringAndSize(codebuf.data(), (Py_ssize_t)codebuf.size());
    *linetable = PyBytes_FromStringAndSize(lines.data(), (Py_ssize_t)lines.size());
    return *bytecode && *linetable;
}

const char* pyc_rt_source_file(void) { return g_source_file; }

void pyc_rt_set_source_file(const char* file) {
    if (file && file[0]) g_source_file = file;
    if (tls_module_code) {
        PyObject* u = PyUnicode_FromString(g_source_file);
        if (u) {
            Py_XSETREF(tls_module_code->co_filename, u);
        } else {
            PyErr_Clear();
        }
    }
}

static PyObject* pyc_eval_names(void) {
    PyObject* name = PyUnicode_InternFromString("__pyc_eval__");
    if (!name) return nullptr;
    PyObject* names = PyTuple_Pack(1, name);
    Py_DECREF(name);
    return names;
}

static PyMethodDef pyc_eval_method = {
    "__pyc_eval__",
    (PyCFunction)pyc_rt_run_from_frame,
    METH_NOARGS,
    nullptr
};

// The __pyc_eval__ builtin as a function object. Created once and kept for
// the process lifetime: the eval-stub code objects hold it in co_consts
// (LOAD_CONST), so it must outlive any individual code object.
static PyObject* pyc_eval_fn(void) {
    static PyObject* fn = nullptr;
    if (!fn) fn = PyCFunction_New(&pyc_eval_method, nullptr);
    return fn;
}

// C19: builtins must stay exactly CPython's. This hook used to register the
// eval helper as builtins.__pyc_eval__ — needed when the stubs were
// LOAD_GLOBAL-based (18b1e41). They are LOAD_CONST-based now (kEvalCodeSlots:
// RESUME; LOAD_CONST 0; PUSH_NULL; CALL), and the function stub loads the
// helper by identity from co_consts[0], which no globals dict can shadow.
// The builtins entry therefore has no consumer left, and it was observable
// divergence: builtins enumeration and builtin pickling see a name CPython
// does not have (Lib/test/test_xpickle.py test_builtin_functions pickles
// every builtin in a plain-CPython worker; 12 errors, exit 1). Measured:
// with the registration removed, verify fast 914/914, obs_* 5/5, the eval
// and TRACING probes, and test_xpickle all match the oracle. The hook stays
// (declared in support.hpp, called from pyc_rt_main) as a no-op.
extern "C" int pyc_rt_install_helpers(void) {
    return 0;
}

int pyc_rt_push_module_frame(const int* locs, int nlocs, const int* jtl,
                             int njtl) {
    PyObject* g = globals_dict();
    if (!g) return -1;
    PyObject *bytecode = nullptr, *linetable = nullptr;
    if (!build_linemap(&bytecode, &linetable, locs, nlocs)) {
        Py_XDECREF(bytecode); Py_XDECREF(linetable); return -1;
    }
    PyObject* empty_bytes = PyBytes_FromStringAndSize("", 0);
    PyObject* empty_tuple = PyTuple_New(0);
    PyObject* names = pyc_eval_names();
    PyObject* filename = PyUnicode_FromString(g_source_file);
    PyObject* name = PyUnicode_FromString("<module>");
    PyObject* consts = PyTuple_Pack(1, Py_None);
    if (!empty_bytes || !empty_tuple || !names || !filename || !name || !consts) {
        Py_XDECREF(bytecode); Py_XDECREF(linetable); Py_XDECREF(empty_bytes);
        Py_XDECREF(empty_tuple); Py_XDECREF(names);
        Py_XDECREF(filename); Py_XDECREF(name);
        Py_XDECREF(consts);
        return -1;
    }
    PyCodeObject* co = PyUnstable_Code_NewWithPosOnlyArgs(
        0, 0, 0, 0, 1, 0,
        bytecode, consts, names, empty_tuple,
        empty_tuple, empty_tuple, filename, name, name, 1,
        linetable, empty_bytes);
    Py_DECREF(bytecode); Py_DECREF(linetable); Py_DECREF(empty_bytes);
    Py_DECREF(empty_tuple); Py_DECREF(names);
    Py_DECREF(filename); Py_DECREF(name); Py_DECREF(consts);
    if (!co) return -1;
    pyc_rt_note_jump_lines(co, jtl, njtl);
    void* f = pyc_rt_interp_enter(co, g, g, nullptr);
    if (!f) { Py_DECREF(co); return -1; }
    tls_module_frame = f;
    tls_module_code = co;
    return 0;
}

void pyc_rt_pop_module_frame(void) {
    pyc_rt_interp_leave(tls_module_frame);
    Py_XDECREF(tls_module_code);
    tls_module_frame = nullptr;
    tls_module_code = nullptr;
}

// Refcounting, as something the optimiser can SEE.
//
// codegen used to emit calls to Py_IncRef/Py_DecRef, which are the out-of-line
// entry points in libpython -- CPython's own code never uses them, it uses the
// Py_INCREF/Py_DECREF macros. An opaque call per reference is not just its own
// cost: it is a barrier the optimiser cannot reason across, so nothing else in
// the loop can be moved, folded, or kept in a register either. Measured on the
// same objects and the same C-API calls, out-of-line vs inlined:
//
//     36.7 ns/iter  ->  11.3 ns/iter        (3.3x, no unboxing involved)
//
// These wrappers expand the target header's macros, so immortal objects and
// the free-threaded build's atomics are handled by CPython's own definition
// for the version being targeted rather than by an ABI guess here. They are
// inlined into the generated module by LTO (see pyc); without LTO they are
// correct, just no faster than what they replaced.
//
// X variants deliberately: codegen relies on the null tolerance Py_DecRef had.
static thread_local PyThreadState* pyc_gil_saved = nullptr;
static thread_local int pyc_gil_free_depth = 0;

extern "C" void pyc_rt_gil_ensure(void) {
    if (pyc_gil_saved) {
        PyEval_RestoreThread(pyc_gil_saved);
        pyc_gil_saved = nullptr;
    }
}

void pyc_rt_incref(PyObject* o) { pyc_rt_gil_ensure(); Py_XINCREF(o); }
void pyc_rt_decref(PyObject* o) { pyc_rt_gil_ensure(); Py_XDECREF(o); }

extern "C" int pyc_rt_gil_release(void) {
    if (!pyc_gil_saved) pyc_gil_saved = PyEval_SaveThread();
    pyc_gil_free_depth++;
    return 0;
}

extern "C" int pyc_rt_gil_acquire(void) {
    if (pyc_gil_free_depth > 0) pyc_gil_free_depth--;
    if (pyc_gil_free_depth == 0) pyc_rt_gil_ensure();
    return 0;
}

thread_local PyObject* tls_frame_locals = nullptr;
thread_local const char* const* tls_frame_names = nullptr;
thread_local int tls_frame_nnames = 0;

PyObject* pyc_rt_load_local(void* frame, int slot, const char* name) {
    PyObject* v = pyc_rt_frame_local_borrow(frame, slot);
    if (!v) {
        PyErr_Format(PyExc_UnboundLocalError,
                     "cannot access local variable '%s' where it is not "
                     "associated with a value", name);
        return nullptr;
    }
    Py_INCREF(v);
    return v;
}

// `del x` on a local. CPython's DELETE_FAST raises UnboundLocalError when the
// slot is already empty rather than silently succeeding, and a later read of
// the slot must raise too -- which pyc_rt_load_local already does, since it
// treats NULL as unbound. So deleting is clearing the slot, not storing None:
// storing None would make the name still bound, to the wrong value.
int pyc_rt_del_local(void* frame, int slot, const char* name) {
    PyObject* old = pyc_rt_frame_local_borrow(frame, slot);
    if (!old) {
        PyErr_Format(PyExc_UnboundLocalError,
                     "cannot access local variable '%s' where it is not "
                     "associated with a value", name);
        return -1;
    }
    pyc_rt_frame_local_set(frame, slot, nullptr);
    if (tls_frame_locals && slot >= 0 && slot < tls_frame_nnames
        && tls_frame_names && tls_frame_names[slot]
        && PyDict_DelItemString(tls_frame_locals, tls_frame_names[slot]) < 0)
        PyErr_Clear();
    return 0;
}

void pyc_rt_store_local(void* frame, int slot, PyObject* v) {
    pyc_rt_frame_local_set(frame, slot, v);
    if (tls_frame_locals && slot >= 0 && slot < tls_frame_nnames
        && tls_frame_names && tls_frame_names[slot]) {
        PyObject* shown = v;
        if (v && PyCell_Check(v)) shown = PyCell_GET(v);
        if (shown) PyDict_SetItemString(tls_frame_locals, tls_frame_names[slot], shown);
        else if (PyDict_DelItemString(tls_frame_locals, tls_frame_names[slot]) < 0)
            PyErr_Clear();
    }
}

// --- callables -------------------------------------------------------------

// Set from the anonymous namespace once func_vectorcall exists. Applied
// after pyc_rt_make_function's version write. SetVectorcall clears the
// version; it runs last, and only for the i64-sum direct_native path.
static void (*pyc_arm_direct_native)(PyObject*) = nullptr;

namespace {
// Each function owns its PyMethodDef so ml_name carries its real name.
// Setting __name__ afterwards does not work: it is read-only on a
// builtin_function_or_method, and the failed SetAttr left an exception set
// that surfaced later as an unrelated SystemError.
// nargs counts POSITIONALLY-BINDABLE parameters. Keyword-only parameters
// occupy the next nkwonly slots: ordinary slots that positional binding may not
// reach, which is exactly what makes them keyword-only. kwdefaults is a dict
// keyed by name rather than a tuple, because a REQUIRED keyword-only parameter
// is a hole and a tuple cannot hold one.
// Double entry of a float-returning function. The object entry stays PycImpl.
using PycFloatImpl = double (*)(void*);
struct Bound { PycImpl impl; int nargs; int nkwonly; int nposonly; int nlocals;
               char* name; const char* const* argnames;
               int vararg; int kwarg; int nfree; int firstlineno;
               const int* locs; int nlocs; const int* jtl; int njtl;
               PyObject* code;
               // Install func_vectorcall at creation. The two-call ceval
               // warmup stays the default; this is the i64 sum shape only.
               int direct_native;
               std::atomic<uint32_t> warmup_calls{0};
               // Trailing so the positional brace in pyc_rt_make_function
               // still value-initialises warmup_calls. Set from the stash
               // after the allocation succeeds.
               PycFloatImpl fimpl = nullptr; };
// One slot, consumed by the next pyc_rt_make_function. Not thread-local:
// function creation for one program is single-threaded.
void* g_float_impl = nullptr;
std::unordered_map<PyObject*, Bound*> g_func_bound;
std::unordered_map<PyObject*, Bound*> g_code_bound;
std::unordered_map<PyObject*, Bound*> g_weakref_bound;
std::set<PyObject*> g_weakrefs;
PyObject* g_bound_wr_cb = nullptr;

// Code-object cache (float-fusion Stage B follow-up). pyc_rt_make_function
// rebuilds the code object on every call: make_func_code -> build_linemap
// re-serializes the whole loc table (~273K retired instructions per call for
// the matmul <sumcomp>, measured via perf at the N=1000 pin). For a
// loop-invariant site the code object and its Bound are deterministic, so
// build once and reuse. Keyed by the native impl pointer, unique per function
// site. Conservative gate: direct_native only (those arm func_vectorcall at
// creation, so they never consult the Bound's warmup_calls counter, and a
// shared Bound cannot mis-arm them), and only when no adopted-code /
// extra-consts are pending (those make the code object input-dependent). The
// cache holds a strong ref to the code object for the process lifetime, so
// its Bound -- freed only via the weakref callback when the code object would
// die -- stays alive and is attached exactly once.
struct CachedSite { PyObject* code; Bound* bound; };
static std::unordered_map<const void*, CachedSite> g_code_cache;

void pyc_rt_shutdown(void) {
    if (g_bound_wr_cb) {
        Py_DECREF(g_bound_wr_cb);
        g_bound_wr_cb = nullptr;
    }
    for (PyObject* wr : g_weakrefs)
        Py_DECREF(wr);
    g_weakrefs.clear();
    g_weakref_bound.clear();
    g_code_bound.clear();
}

constexpr int kMoveCost = 2;
constexpr int kCaseCost = 1;
constexpr size_t kMaxSuggest = 40;

int subst_cost(char a, char b) {
    if ((a & 31) != (b & 31)) return kMoveCost;
    if (a == b) return 0;
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
    return a == b ? kCaseCost : kMoveCost;
}

Py_ssize_t edit_distance(const char* a, size_t na, const char* b, size_t nb,
                         size_t max_cost, size_t* buf) {
    while (na && nb && a[0] == b[0]) { a++; na--; b++; nb--; }
    while (na && nb && a[na - 1] == b[nb - 1]) { na--; nb--; }
    if (na == 0 || nb == 0) return static_cast<Py_ssize_t>((na + nb) * kMoveCost);
    if (na > kMaxSuggest || nb > kMaxSuggest) return static_cast<Py_ssize_t>(max_cost + 1);
    if (nb < na) { const char* t = a; a = b; b = t; size_t tn = na; na = nb; nb = tn; }
    if ((nb - na) * kMoveCost > max_cost) return static_cast<Py_ssize_t>(max_cost + 1);
    size_t tmp = kMoveCost;
    for (size_t i = 0; i < na; ++i) { buf[i] = tmp; tmp += kMoveCost; }
    size_t result = 0;
    for (size_t bi = 0; bi < nb; ++bi) {
        char code = b[bi];
        size_t distance = result = bi * kMoveCost;
        size_t minimum = static_cast<size_t>(-1);
        for (size_t i = 0; i < na; ++i) {
            size_t substitute = distance + static_cast<size_t>(subst_cost(code, a[i]));
            distance = buf[i];
            size_t insdel = (result < distance ? result : distance) + kMoveCost;
            result = insdel < substitute ? insdel : substitute;
            buf[i] = result;
            if (result < minimum) minimum = result;
        }
        if (minimum > max_cost) return static_cast<Py_ssize_t>(max_cost + 1);
    }
    return static_cast<Py_ssize_t>(result);
}

PyObject* keyword_suggestion(PyObject* dir, PyObject* name) {
    if (!dir || !name || !PyList_CheckExact(dir)) return nullptr;
    Py_ssize_t n = PyList_GET_SIZE(dir);
    if (n <= 0 || n >= 750) return nullptr;
    Py_ssize_t nsz = 0;
    const char* ns = PyUnicode_AsUTF8AndSize(name, &nsz);
    if (!ns) { PyErr_Clear(); return nullptr; }
    size_t buf[kMaxSuggest];
    Py_ssize_t best_d = PY_SSIZE_T_MAX;
    PyObject* best = nullptr;
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject* item = PyList_GET_ITEM(dir, i);
        if (PyUnicode_Check(item) && PyUnicode_Compare(name, item) == 0) continue;
        Py_ssize_t isz = 0;
        const char* is = PyUnicode_AsUTF8AndSize(item, &isz);
        if (!is) { PyErr_Clear(); continue; }
        Py_ssize_t max_d = (nsz + isz + 3) * kMoveCost / 6;
        if (best_d != PY_SSIZE_T_MAX && max_d > best_d - 1) max_d = best_d - 1;
        Py_ssize_t d = edit_distance(ns, static_cast<size_t>(nsz), is,
                                     static_cast<size_t>(isz),
                                     static_cast<size_t>(max_d), buf);
        if (d > max_d) continue;
        if (!best || d < best_d) { best = item; best_d = d; }
    }
    if (best) Py_INCREF(best);
    return best;
}

static void pyc_bound_free(Bound* b) {
    std::free(b->name);
    delete b;
}

static void pyc_bound_wr_cleanup(PyObject* wr) {
    auto itw = g_weakref_bound.find(wr);
    if (itw == g_weakref_bound.end()) return;
    Bound* b = itw->second;
    g_weakref_bound.erase(itw);
    auto itr = g_weakrefs.find(wr);
    if (itr != g_weakrefs.end()) {
        g_weakrefs.erase(itr);
        Py_DECREF(wr);
    }
    if (b->code) {
        auto itc = g_code_bound.find(b->code);
        if (itc != g_code_bound.end() && itc->second == b)
            g_code_bound.erase(itc);
    }
    pyc_bound_free(b);
}

static PyObject* pyc_bound_wr_cb(PyObject*, PyObject* wr) {
    pyc_bound_wr_cleanup(wr);
    return Py_NewRef(Py_None);
}

static PyMethodDef pyc_bound_wr_def = {
    "pyc_bound_weakref_callback", (PyCFunction)pyc_bound_wr_cb, METH_O, nullptr};

static PyObject* pyc_bound_wr_callback_obj() {
    if (!g_bound_wr_cb)
        g_bound_wr_cb = PyCFunction_New(&pyc_bound_wr_def, nullptr);
    return g_bound_wr_cb;
}

static bool pyc_bound_attach(Bound* b, PyObject* code) {
    b->code = code;
    g_code_bound[code] = b;
    PyObject* cb = pyc_bound_wr_callback_obj();
    if (!cb) {
        g_code_bound.erase(code);
        pyc_bound_free(b);
        return false;
    }
    PyObject* wr = PyWeakref_NewRef(code, cb);
    if (!wr) {
        g_code_bound.erase(code);
        pyc_bound_free(b);
        return false;
    }
    g_weakref_bound[wr] = b;
    g_weakrefs.insert(wr);
    return true;
}

Bound* bound_from_code(PyObject* code) {
    if (!code || !PyCode_Check(code)) return nullptr;
    auto it = g_code_bound.find(code);
    if (it != g_code_bound.end()) return it->second;
    return nullptr;
}

static bool same_obj(PyObject* a, PyObject* b, bool* err) {
    if (a == b) return true;
    if (!a || !b) return false;
    int eq = PyObject_RichCompareBool(a, b, Py_EQ);
    if (eq < 0) { *err = true; return false; }
    return eq == 1;
}

// code.replace() builds a new code object and does not copy co_extra, so the
// native body is not keyed by the object now executing. The closure-injection
// test keeps every field except co_freevars and co_code, and co_code is the
// original stub with a prefix. Stubs are not unique, so a match also requires
// the fields replace leaves alone. Two registered bodies that still match is
// a refusal, not a guess.
Bound* bound_from_replaced(PyObject* code, bool* err) {
    *err = false;
    if (!code || !PyCode_Check(code)) return nullptr;
    auto* e = reinterpret_cast<PyCodeObject*>(code);
    PyObject* eb = PyCode_GetCode(e);
    if (!eb) { *err = true; return nullptr; }
    Py_ssize_t en = PyBytes_GET_SIZE(eb);
    const char* ep = PyBytes_AS_STRING(eb);
    Bound* found = nullptr;
    int nfound = 0;
    for (const auto& kv : g_code_bound) {
        if (!kv.first || !PyCode_Check(kv.first) || kv.first == code) continue;
        auto* r = reinterpret_cast<PyCodeObject*>(kv.first);
        if (e->co_firstlineno != r->co_firstlineno) continue;
        if (!same_obj(e->co_filename, r->co_filename, err)) {
            if (*err) break;
            continue;
        }
        if (!same_obj(e->co_name, r->co_name, err)) {
            if (*err) break;
            continue;
        }
        if (!same_obj(e->co_qualname, r->co_qualname, err)) {
            if (*err) break;
            continue;
        }
        if (!same_obj(e->co_consts, r->co_consts, err)) {
            if (*err) break;
            continue;
        }
        if (!same_obj(e->co_names, r->co_names, err)) {
            if (*err) break;
            continue;
        }
        if (!same_obj(e->co_linetable, r->co_linetable, err)) {
            if (*err) break;
            continue;
        }
        PyObject* rb = PyCode_GetCode(r);
        if (!rb) { *err = true; break; }
        Py_ssize_t rn = PyBytes_GET_SIZE(rb);
        bool suffix = rn >= 22 && en >= rn && ((en - rn) % 2) == 0
            && std::memcmp(ep + (en - rn), PyBytes_AS_STRING(rb), (size_t)rn) == 0;
        Py_DECREF(rb);
        if (!suffix) continue;
        found = kv.second;
        nfound++;
        if (nfound > 1) break;
    }
    Py_DECREF(eb);
    if (*err) return nullptr;
    if (nfound == 1) return found;
    return nullptr;
}

Bound* bound_from_func(PyObject* func) {
    if (!func || !PyFunction_Check(func)) return nullptr;
    auto it = g_func_bound.find(func);
    if (it != g_func_bound.end()) return it->second;
    return bound_from_code(PyFunction_GET_CODE(func));
}

PyCodeObject* make_func_code(Bound* b) {
    PyObject* adopted = g_adopted_code;
    g_adopted_code = nullptr;
    if (adopted) {
        // Nested generator consts already live inside the adopted code object.
        // The stash queue would otherwise leak into the next function.
        for (PyObject* c : g_extra_consts) Py_DECREF(c);
        g_extra_consts.clear();
        auto* co = reinterpret_cast<PyCodeObject*>(adopted);
        if (co->co_nlocalsplus != b->nlocals) {
            Py_DECREF(adopted);
            PyErr_SetString(PyExc_SystemError,
                            "pyc local layout does not match code object");
            std::free(b->name);
            delete b;
            return nullptr;
        }
        if (!pyc_bound_attach(b, adopted)) {
            Py_DECREF(adopted);
            return nullptr;
        }
        return co;
    }
    int nfree = b->nfree > 0 ? b->nfree : 0;
    int nfast = b->nlocals - nfree;
    if (nfast < 0) nfast = 0;
    PyObject* varnames = PyTuple_New(nfast);
    if (!varnames) { std::free(b->name); delete b; return nullptr; }
    for (int i = 0; i < nfast; ++i) {
        const char* s = (b->argnames && i < b->nlocals && b->argnames[i])
                            ? b->argnames[i] : "";
        PyObject* u = PyUnicode_FromString(s);
        if (!u) { Py_DECREF(varnames); std::free(b->name); delete b; return nullptr; }
        PyTuple_SET_ITEM(varnames, i, u);
    }
    PyObject* freevars = PyTuple_New(nfree);
    if (!freevars) { Py_DECREF(varnames); std::free(b->name); delete b; return nullptr; }
    for (int i = 0; i < nfree; ++i) {
        int slot = nfast + i;
        const char* s = (b->argnames && slot < b->nlocals && b->argnames[slot])
                            ? b->argnames[slot] : "";
        PyObject* u = PyUnicode_FromString(s);
        if (!u) { Py_DECREF(varnames); Py_DECREF(freevars); std::free(b->name); delete b; return nullptr; }
        PyTuple_SET_ITEM(freevars, i, u);
    }
    const int nextra = (int)g_extra_consts.size();
    PyObject* evalfn = pyc_eval_fn();
    PyObject* consts = PyTuple_New(nextra + 2);
    if (consts && evalfn) {
        // Const 0 is the __pyc_eval__ dispatch function: the stub's
        // LOAD_CONST loads it by identity, which no globals dict can
        // shadow (a LOAD_GLOBAL can, e.g. under annotationlib's
        // _StringifierDict). pyc_eval_fn returns a borrowed reference to
        // a process-lifetime object, so take an owning reference for the
        // tuple: SET_ITEM below steals exactly one.
        Py_INCREF(evalfn);
        PyTuple_SET_ITEM(consts, 0, evalfn);
        for (int i = 0; i < nextra; ++i)
            PyTuple_SET_ITEM(consts, i + 1, g_extra_consts[static_cast<size_t>(i)]);
        g_extra_consts.clear();
        Py_INCREF(Py_None); PyTuple_SET_ITEM(consts, nextra + 1, Py_None);
    }
    if (!consts) { Py_DECREF(varnames); Py_DECREF(freevars); std::free(b->name); delete b; return nullptr; }
    PyObject *bytecode = nullptr, *linetable = nullptr;
    // The slot header's POP_JUMP_IF_TRUE loads a falsy constant (the Py_None
    // stashed at index nextra+1) so it is never taken at runtime.
    if (!build_linemap(&bytecode, &linetable, b->locs, b->nlocs, b->firstlineno,
                       nextra + 1)) {
        Py_XDECREF(bytecode); Py_XDECREF(linetable);
        Py_DECREF(varnames); Py_DECREF(freevars); Py_DECREF(consts);
        std::free(b->name); delete b;
        return nullptr;
    }
    PyObject* empty_bytes = PyBytes_FromStringAndSize("", 0);
    PyObject* empty_tuple = PyTuple_New(0);
    PyObject* names = pyc_eval_names();
    PyObject* filename = PyUnicode_FromString(g_source_file);
    const char* full = b->name ? b->name : "<fn>";
    const char* shortn = full;
    if (const char* dot = std::strrchr(full, '.')) shortn = dot + 1;
    PyObject* name = PyUnicode_FromString(shortn);
    PyObject* qual = PyUnicode_FromString(full);
    if (!bytecode || !linetable || !empty_bytes || !empty_tuple || !names ||
        !filename || !name || !qual) {
        Py_XDECREF(bytecode); Py_XDECREF(linetable); Py_XDECREF(empty_bytes);
        Py_XDECREF(empty_tuple); Py_XDECREF(names);
        Py_XDECREF(filename); Py_XDECREF(name); Py_XDECREF(qual);
        Py_DECREF(varnames); Py_DECREF(freevars); Py_DECREF(consts);
        std::free(b->name); delete b;
        return nullptr;
    }
    int flags = CO_OPTIMIZED | CO_NEWLOCALS;
    if (b->vararg >= 0) flags |= CO_VARARGS;
    if (b->kwarg >= 0) flags |= CO_VARKEYWORDS;
    PyCodeObject* co = PyUnstable_Code_NewWithPosOnlyArgs(
        b->nargs, b->nposonly, b->nkwonly, nfast, 2, flags,
        bytecode, consts, names, varnames,
        freevars, empty_tuple, filename, name, qual,
        b->firstlineno > 0 ? b->firstlineno : 1,
        linetable, empty_bytes);
    Py_DECREF(bytecode); Py_DECREF(linetable); Py_DECREF(empty_bytes);
    Py_DECREF(empty_tuple); Py_DECREF(names);
    Py_DECREF(filename); Py_DECREF(name); Py_DECREF(qual);
    Py_DECREF(varnames); Py_DECREF(freevars); Py_DECREF(consts);
    if (!co) { std::free(b->name); delete b; return nullptr; }
    pyc_rt_note_jump_lines(co, b->jtl, b->njtl);
    if (!pyc_bound_attach(b, reinterpret_cast<PyObject*>(co))) {
        Py_DECREF(co);
        return nullptr;
    }
    return co;
}

PyObject* trampoline(PyObject* func, PyObject* const* args, Py_ssize_t npos,
                     PyObject* kwargs, PyObject* kwnames) {
    Bound* b = bound_from_func(func);
    if (!b) {
        PyErr_Format(PyExc_SystemError,
                     "pyc callable lost its native implementation");
        return nullptr;
    }
    // P2g fast path: every positional parameter bound from args, no
    // keywords, no vararg/kwarg/kwonly/free slots. The general machinery
    // below cannot fire on this shape: the qualname lookup feeds only
    // error messages; the defaults/missing analysis finds every named
    // param bound (npos == b->nargs); keyword binding has nothing to
    // bind. What runs here is the SAME sequence the general path runs
    // for this shape — interp_enter, TLS swap, the positional
    // store_local bind, EnterRecursiveCall, profile_enter (PY_START),
    // impl, profile_return (PY_RETURN), interp_leave — with the same
    // frame, the same events, and the same cleanups on every failure
    // (no-globals/no-code SystemError, interp_enter failure, recursion
    // failure, monitoring failure). Skipping the general sections is
    // instruction removal, not semantic change: every observation
    // route (obs_* suite, TRACING probes, monitoring) sees identical
    // state.
    if (!kwargs && !kwnames && npos == b->nargs && b->vararg < 0 &&
        b->kwarg < 0 && b->nkwonly == 0 && b->nfree == 0) {
        PyObject* g = PyFunction_GET_GLOBALS(func);
        if (!g) g = globals_dict();
        auto* co = reinterpret_cast<PyCodeObject*>(PyFunction_GET_CODE(func));
        if (!g || !co) {
            PyErr_SetString(PyExc_SystemError,
                            "pyc function has no code or globals");
            return nullptr;
        }
        void* fr = pyc_rt_interp_enter(co, g, nullptr, func);
        if (!fr) return nullptr;
        PyObject* prev_tls = tls_frame_locals;
        const char* const* prev_names = tls_frame_names;
        int prev_n = tls_frame_nnames;
        tls_frame_locals = nullptr;
        tls_frame_names = b->argnames;
        tls_frame_nnames = b->nlocals;
        for (Py_ssize_t i = 0; i < npos; ++i)
            pyc_rt_store_local(fr, static_cast<int>(i), args[i]);
        if (Py_EnterRecursiveCall("")) {
            tls_frame_locals = prev_tls;
            tls_frame_names = prev_names;
            tls_frame_nnames = prev_n;
            pyc_rt_interp_leave(fr);
            return nullptr;
        }
        // Call after a successful bind. A signature TypeError has no
        // events — and none can occur on this shape.
        if (pyc_rt_profile_enter(fr) < 0) {
            Py_LeaveRecursiveCall();
            tls_frame_locals = prev_tls;
            tls_frame_names = prev_names;
            tls_frame_nnames = prev_n;
            pyc_rt_interp_leave(fr);
            return nullptr;
        }
        PyObject* r = b->impl(fr);
        // Return / unwind while this frame is still current.
        if (pyc_rt_profile_return(fr, r) < 0) {
            Py_XDECREF(r);
            r = nullptr;
        }
        Py_LeaveRecursiveCall();
        tls_frame_locals = prev_tls;
        tls_frame_names = prev_names;
        tls_frame_nnames = prev_n;
        pyc_rt_interp_leave(fr);
        return r;
    }
    PyObject* defaults = PyFunction_GET_DEFAULTS(func);
    PyObject* kwdefaults = PyFunction_GET_KW_DEFAULTS(func);
    PyObject* closure = PyFunction_GET_CLOSURE(func);
    const char* nm = b->name ? b->name : "<fn>";
    if (func) {
        PyObject* nobj = reinterpret_cast<PyFunctionObject*>(func)->func_qualname;
        if (nobj && PyUnicode_Check(nobj)) {
            const char* s = PyUnicode_AsUTF8(nobj);
            if (s) nm = s;
        }
    }
    if (npos > b->nargs && b->vararg < 0) {
        // CPython names the whole accepted RANGE when defaults make the lower
        // bound differ: "takes from 1 to 2 positional arguments".
        Py_ssize_t ndef0 = defaults ? PyTuple_GET_SIZE(defaults) : 0;
        int nkwonly_given = 0;
        if (b->nkwonly > 0 && b->argnames) {
            if (kwargs) {
                for (int i = b->nargs; i < b->nargs + b->nkwonly; ++i) {
                    if (b->argnames[i] && PyDict_GetItemString(kwargs, b->argnames[i]))
                        nkwonly_given++;
                }
            } else if (kwnames) {
                Py_ssize_t nk = PyTuple_GET_SIZE(kwnames);
                for (Py_ssize_t j = 0; j < nk; ++j) {
                    const char* ks = PyUnicode_AsUTF8(PyTuple_GET_ITEM(kwnames, j));
                    if (!ks) continue;
                    for (int i = b->nargs; i < b->nargs + b->nkwonly; ++i) {
                        if (b->argnames[i] && std::strcmp(ks, b->argnames[i]) == 0) {
                            nkwonly_given++;
                            break;
                        }
                    }
                }
            }
        }
        if (nkwonly_given > 0 && ndef0 == 0)
            PyErr_Format(PyExc_TypeError,
                         "%s() takes %d positional argument%s but %zd positional "
                         "argument%s (and %d keyword-only argument%s) were given",
                         nm, b->nargs, b->nargs == 1 ? "" : "s", npos,
                         npos == 1 ? "" : "s", nkwonly_given,
                         nkwonly_given == 1 ? "" : "s");
        else if (ndef0 > 0)
            PyErr_Format(PyExc_TypeError,
                         "%s() takes from %zd to %d positional argument%s "
                         "but %zd %s given",
                         nm, (Py_ssize_t)b->nargs - ndef0, b->nargs,
                         b->nargs == 1 ? "" : "s", npos,
                         npos == 1 ? "was" : "were");
        else
            PyErr_Format(PyExc_TypeError,
                         "%s() takes %d positional argument%s but %zd %s given",
                         nm, b->nargs, b->nargs == 1 ? "" : "s", npos,
                         npos == 1 ? "was" : "were");
        return nullptr;
    }
    std::vector<const char*> missing;
    std::vector<const char*> missing_kwonly;
    // Positional-only names that arrived as keywords. Collected rather than
    // reported on sight, because CPython names them all in one message:
    // "got some positional-only arguments passed as keyword arguments: 'a, b'".
    std::vector<const char*> posonly_kw;
    {
        PyObject* g = PyFunction_GET_GLOBALS(func);
        if (!g) g = globals_dict();
        auto* co = reinterpret_cast<PyCodeObject*>(PyFunction_GET_CODE(func));
        if (!g || !co) {
            PyErr_SetString(PyExc_SystemError, "pyc function has no code or globals");
            return nullptr;
        }
        void* fr = pyc_rt_interp_enter(co, g, nullptr, func);
        if (!fr) return nullptr;
        PyObject* prev_tls = tls_frame_locals;
        const char* const* prev_names = tls_frame_names;
        int prev_n = tls_frame_nnames;
        tls_frame_locals = nullptr;
        tls_frame_names = b->argnames;
        tls_frame_nnames = b->nlocals;
        auto fail_frame_cleanup = [&]() -> PyObject* {
            tls_frame_locals = prev_tls;
            tls_frame_names = prev_names;
            tls_frame_nnames = prev_n;
            pyc_rt_interp_leave(fr);
            return nullptr;
        };
        auto bind_kw = [&](PyObject* k, PyObject* val) -> int {
                const char* ks = PyUnicode_AsUTF8(k);
                if (!ks) return -1;
                int slot = -1;
                for (int i = b->nposonly; i < b->nargs + b->nkwonly; ++i)
                    if (std::strcmp(ks, b->argnames[i]) == 0) { slot = i; break; }
                if (slot < 0) {
                    if (b->kwarg >= 0) {
                        PyObject* d = pyc_rt_frame_local_borrow(fr, b->kwarg);
                        if (!d) { PyErr_BadInternalCall(); return -1; }
                        if (PyDict_SetItem(d, k, val) < 0) return -1;
                        return 0;
                    }
                    bool posonly_name = false;
                    for (int i = 0; i < b->nposonly; ++i)
                        if (std::strcmp(ks, b->argnames[i]) == 0) { posonly_name = true; break; }
                    if (posonly_name) { posonly_kw.push_back(ks); return 0; }
                    {
                        const char* sug = nullptr;
                        if (b->argnames) {
                            PyObject* cands = PyList_New(0);
                            if (cands) {
                                for (int i = b->nposonly; i < b->nargs + b->nkwonly; ++i) {
                                    if (!b->argnames[i] || !b->argnames[i][0]) continue;
                                    PyObject* u = PyUnicode_FromString(b->argnames[i]);
                                    if (!u || PyList_Append(cands, u) < 0) { Py_XDECREF(u); break; }
                                    Py_DECREF(u);
                                }
                                PyObject* kn = PyUnicode_FromString(ks);
                                if (kn) {
                                    PyObject* s = keyword_suggestion(cands, kn);
                                    if (s) {
                                        sug = PyUnicode_AsUTF8(s);
                                        PyErr_Format(PyExc_TypeError,
                                            "%s() got an unexpected keyword argument '%s'. Did you mean '%s'?",
                                            nm, ks, sug ? sug : "");
                                        Py_DECREF(s);
                                        Py_DECREF(kn); Py_DECREF(cands);
                                        return -1;
                                    }
                                    Py_DECREF(kn);
                                }
                                Py_DECREF(cands);
                            }
                        }
                        PyErr_Format(PyExc_TypeError,
                                     "%s() got an unexpected keyword argument '%s'",
                                     nm, ks);
                    }
                    return -1;
                }
                if (pyc_rt_frame_local_borrow(fr, slot)) {
                    PyErr_Format(PyExc_TypeError,
                                 "%s() got multiple values for argument '%s'",
                                 nm, ks);
                    return -1;
                }
                pyc_rt_store_local(fr, slot, val);
                return 0;
        };
        Py_ssize_t nnamed = npos < b->nargs ? npos : b->nargs;
        for (Py_ssize_t i = 0; i < nnamed; ++i)
            pyc_rt_store_local(fr, static_cast<int>(i), args[i]);
        if (b->vararg >= 0) {
            Py_ssize_t nextra = npos > nnamed ? npos - nnamed : 0;
            PyObject* extra = PyTuple_New(nextra);
            if (!extra) return fail_frame_cleanup();
            for (Py_ssize_t i = 0; i < nextra; ++i) {
                PyObject* a = args[nnamed + i];
                Py_INCREF(a);
                PyTuple_SET_ITEM(extra, i, a);
            }
            pyc_rt_store_local(fr, b->vararg, extra);
            Py_DECREF(extra);
        }
        if (b->kwarg >= 0) {
            PyObject* d = PyDict_New();
            if (!d) return fail_frame_cleanup();
            pyc_rt_store_local(fr, b->kwarg, d);
            Py_DECREF(d);
        }
        // Free variables occupy the LAST nfree slots, holding the cells
        // themselves so writes through them are visible to the enclosing scope.
        if (b->nfree > 0) {
            if (!closure || !PyTuple_Check(closure)) {
                PyErr_SetString(PyExc_SystemError, "pyc function has no closure");
                return fail_frame_cleanup();
            }
            for (int i = 0; i < b->nfree; ++i) {
                PyObject* cell = PyTuple_GET_ITEM(closure, i);
                pyc_rt_store_local(fr, b->nlocals - b->nfree + i, cell);
            }
        }
        if (kwargs) {
            PyObject *k, *val;
            Py_ssize_t pos = 0;
            while (PyDict_Next(kwargs, &pos, &k, &val)) {
                if (bind_kw(k, val) < 0) return fail_frame_cleanup();
            }
        } else if (kwnames) {
            Py_ssize_t nkw = PyTuple_GET_SIZE(kwnames);
            for (Py_ssize_t i = 0; i < nkw; ++i) {
                if (bind_kw(PyTuple_GET_ITEM(kwnames, i), args[npos + i]) < 0)
                    return fail_frame_cleanup();
            }
        }
        if (!posonly_kw.empty()) {
            // Reported before missing-argument analysis: CPython complains about
            // the keyword misuse itself, not about the positional slot it left
            // unfilled.
            std::string names;
            for (std::size_t i = 0; i < posonly_kw.size(); ++i) {
                if (i) names += ", ";
                names += posonly_kw[i];
            }
            PyErr_Format(PyExc_TypeError,
                         "%s() got some positional-only arguments passed as "
                         "keyword arguments: '%s'", nm, names.c_str());
            return fail_frame_cleanup();
        }
        {
            // Defaults cover the LAST k parameters, so parameter i takes
            // defaults[i - (nargs - k)].
            Py_ssize_t ndef = defaults ? PyTuple_GET_SIZE(defaults) : 0;
            Py_ssize_t first_def = b->nargs - ndef;
            for (int i = 0; i < b->nargs; ++i) {
                if (pyc_rt_frame_local_borrow(fr, i)) continue;
                if (ndef && i >= first_def) {
                    PyObject* d = PyTuple_GET_ITEM(defaults, i - first_def);
                    pyc_rt_store_local(fr, i, d);
                    continue;
                }
                missing.push_back(b->argnames[i]);
            }
            // Keyword-only parameters are reported SEPARATELY by CPython:
            // "missing 1 required keyword-only argument: 'b'". Collected apart so
            // the message says which kind, rather than lumping them in with
            // positional and being wrong about it.
            for (int i = b->nargs; i < b->nargs + b->nkwonly; ++i) {
                if (pyc_rt_frame_local_borrow(fr, i)) continue;
                PyObject* d = kwdefaults
                    ? PyDict_GetItemString(kwdefaults, b->argnames[i]) : nullptr;
                if (d) { pyc_rt_store_local(fr, i, d); continue; }
                missing_kwonly.push_back(b->argnames[i]);
            }
            // CPython reports ALL missing parameters in one message, counted and
            // joined: "missing 2 required positional arguments: 'a' and 'b'"; three
            // or more use an Oxford comma. Positional and keyword-only get separate
            // messages, and positional is reported first when both are missing.
            auto join = [](const std::vector<const char*>& v) {
                std::string names;
                for (std::size_t k2 = 0; k2 < v.size(); ++k2) {
                    if (k2) names += (v.size() == 2) ? " and "
                                   : (k2 + 1 == v.size() ? ", and " : ", ");
                    names += "'"; names += v[k2]; names += "'";
                }
                return names;
            };
            if (!missing.empty()) {
                std::string names = join(missing);
                PyErr_Format(PyExc_TypeError,
                             "%s() missing %zd required positional argument%s: %s",
                             nm, (Py_ssize_t)missing.size(),
                             missing.size() == 1 ? "" : "s", names.c_str());
                return fail_frame_cleanup();
            }
            if (!missing_kwonly.empty()) {
                std::string names = join(missing_kwonly);
                PyErr_Format(PyExc_TypeError,
                             "%s() missing %zd required keyword-only argument%s: %s",
                             nm, (Py_ssize_t)missing_kwonly.size(),
                             missing_kwonly.size() == 1 ? "" : "s", names.c_str());
                return fail_frame_cleanup();
            }
        }
        if (Py_EnterRecursiveCall("")) return fail_frame_cleanup();
        // Call after a successful bind. A signature TypeError has no events.
        if (pyc_rt_profile_enter(fr) < 0) {
            Py_LeaveRecursiveCall();
            return fail_frame_cleanup();
        }
        PyObject* r = b->impl(fr);
        // Return / unwind while this frame is still current.
        if (pyc_rt_profile_return(fr, r) < 0) {
            Py_XDECREF(r);
            r = nullptr;
        }
        Py_LeaveRecursiveCall();
        tls_frame_locals = prev_tls;
        tls_frame_names = prev_names;
        tls_frame_nnames = prev_n;
        pyc_rt_interp_leave(fr);
        return r;
    }
}

// CPython 3.14's adaptive engine rewrites _co_code_adaptive as code RUNS:
// the first RESUME execution is quickened to RESUME_CHECK, and after
// SPECIALIZATION_THRESHOLD executions with consistent types each
// instruction specializes in place (BINARY_OP -> BINARY_OP_ADD_INT,
// FOR_ITER -> FOR_ITER_LIST, CALL -> CALL_PY_GENERAL, ...). Measured in
// the target 3.14: after 1 call the code shows RESUME_CHECK, after 2 it
// shows the type-specialized opcodes, and the state is stable from there
// on for a single type.
//
// pyc's native execution never runs that engine, so a pyc-managed code
// object would stay in its compile-time state forever: dis(adaptive=True),
// test_opcache's specialization assertions, and opcode-trace tests all
// see un-specialized opcodes that CPython would have rewritten. The first
// kWarmupCalls calls of every function therefore run through CPython's
// own dispatcher, which specializes the code object exactly the way an
// interpreted run would, and only then does execution switch to native.
//
// The trampoline is installed LAZILY (pyc_warmup_dispatch) rather than at
// function creation: specialize_py_call refuses to write CALL_PY_GENERAL
// while the callee's vectorcall is not _PyFunction_Vectorcall
// (SPEC_FAIL_CALL_VECTORCALL, Python/specialize.c), so a pyc callee that
// carried the trampoline from birth kept every caller's CALL cache
// generic forever. With the standard vectorcall in place for the warmup
// calls, callers' CALL opcodes specialize the way CPython's would; when
// the trampoline is finally swapped in, PyFunction_SetVectorcall clears
// the function's version, so a caller cache that stored it deopts to the
// generic CALL on the next call and dispatches to the trampoline there.
//
// Calls that reach a still-warming-up function from the interpreter
// (a generic CALL during some other warmup, or CALL_PY_GENERAL from an
// already-specialized ceval caller) execute the code object in ceval and
// advance its adaptive state the same way; they are simply not counted
// toward the switch, which only delays it. A call dispatched by the
// native helpers while the window is still open goes through the
// standard vectorcall the same way.
static constexpr uint32_t kWarmupCalls = 2;  // SPECIALIZATION_THRESHOLD of the target 3.14

PyObject* func_vectorcall(PyObject* callable, PyObject* const* args,
                          size_t nargsf, PyObject* kwnames) {
    return trampoline(callable, args, PyVectorcall_NARGS(nargsf), nullptr, kwnames);
}

void arm_direct_native_impl(PyObject* fn) {
    if (!fn || !PyFunction_Check(fn)) return;
    PyFunction_SetVectorcall(reinterpret_cast<PyFunctionObject*>(fn),
                             func_vectorcall);
}
struct ArmDirectNative {
    ArmDirectNative() { pyc_arm_direct_native = arm_direct_native_impl; }
};
static ArmDirectNative arm_direct_native_init;

// P1 policy experiment (temporary, env-gated). H2: arm the native
// trampoline at creation for EVERY pyc function, not just the i64-sum
// direct_native shape. The trampoline is func_vectorcall (non-standard),
// so PyFunction_SetVectorcall clears the function version and callers'
// CALL opcodes stay generic (SPEC_FAIL_CALL_VECTORCALL); the code object
// never runs through ceval, so its adaptive state stays at compile time.
// That is the measured cost of this policy (see notes/p1-*).
static int p1_force_direct() {
    static int v = -1;
    if (v < 0) {
        const char* s = getenv("PYC_P1_FORCE_DIRECT");
        v = (s && s[0] == '1') ? 1 : 0;
    }
    return v;
}

// P1 policy experiment (temporary, env-gated). H1: count calls arriving
// from ceval toward the warmup window. The window counter is only reached
// by the pyc dispatch entries (pyc_rt_call*), so a function called
// exclusively from ceval frames never engages (NATIVE_PATH_FINDING §2).
// H1 installs a counting wrapper as the function's vectorcall AT CREATION:
// every call -- ceval or native-dispatched -- arrives there, is counted,
// and the call that observes done == kWarmupCalls swaps in the native
// trampoline and executes natively (same off-by-one as pyc_warmup_dispatch).
// The warmup calls still execute through _PyFunction_Vectorcall, so the
// code object specializes in ceval exactly as CPython would -- adaptive-
// state parity is kept, unlike H2. The cost mirrors H2's: the wrapper is
// a non-standard vectorcall, so callers' CALL opcodes cannot specialize
// onto this function (SPEC_FAIL_CALL_VECTORCALL) while the window is open
// -- and not after the swap either, since func_vectorcall is non-standard
// too. Unbound functions (created by ceval's MAKE_FUNCTION inside a
// ceval-running body, e.g. nqueens' rec) get no wrapper: they have no
// Bound and the trampoline would refuse them.
static int p1_count_ceval() {
    static int v = -1;
    if (v < 0) {
        const char* s = getenv("PYC_P1_COUNT_CEVAL");
        v = (s && s[0] == '1') ? 1 : 0;
    }
    return v;
}

PyObject* p1_counting_vectorcall(PyObject* callable, PyObject* const* args,
                                 size_t nargsf, PyObject* kwnames) {
    Bound* b = bound_from_func(callable);
    if (b) {
        uint32_t done = b->warmup_calls.fetch_add(1, std::memory_order_relaxed);
        if (done >= kWarmupCalls) {
            // Window closed: this call is the first native one.
            PyFunction_SetVectorcall(reinterpret_cast<PyFunctionObject*>(callable),
                                     func_vectorcall);
            return trampoline(callable, args, PyVectorcall_NARGS(nargsf),
                              nullptr, kwnames);
        }
    }
    return _PyFunction_Vectorcall(callable, args, nargsf, kwnames);
}

// Count one native-dispatched call toward the callee's warmup window and
// install the trampoline when the window closes. It must run BEFORE the
// dispatch: the call that observes done == kWarmupCalls is the first one
// that executes natively.
static void pyc_warmup_dispatch(PyObject* callable) {
    // H1: the counting wrapper (p1_counting_vectorcall) sits on the
    // vectorcall and counts EVERY call, native-dispatched included --
    // PyObject_Vectorcall below routes through it. Counting here too
    // would double-count.
    if (p1_count_ceval()) return;
    if (!PyFunction_Check(callable)) return;
    // P2g's early exit ("skip the count when the vectorcall is already
    // func_vectorcall") was REVERTED 2026-12-30. Under H2 every function
    // is direct_native from birth, so the skip froze warmup_calls at 0
    // and starved the int/float quiet gates (< kWarmupCalls -> refuse):
    // every int-arg call fell to the trampoline general path instead of
    // the i64 direct gate (nqueens 0.33x oracle; the revert restores
    // 15.55x, and the skip saved only 30.6 instr/native-call). The gates
    // bootstrap through THIS function: the first kWarmupCalls refusals
    // route through pyc_rt_call and land here — for a born-native
    // function this is the only counter advancer. Do not re-add the skip
    // without giving the gates another way to open. See
    // notes/p2g-warmup-skip-rootcause.md.
    Bound* b = bound_from_func(callable);
    if (!b) return;
    uint32_t done = b->warmup_calls.fetch_add(1, std::memory_order_relaxed);
    if (done == kWarmupCalls)
        PyFunction_SetVectorcall(reinterpret_cast<PyFunctionObject*>(callable),
                                 func_vectorcall);
}

int pyc_func_watch(PyFunction_WatchEvent ev, PyFunctionObject* func, PyObject* new_value) {
    PyObject* fn = reinterpret_cast<PyObject*>(func);
    if (ev == PyFunction_EVENT_CREATE) {
        Bound* b = bound_from_func(fn);
        // P1-TEMP instrumentation (remove before ship).
        {
            static int p1_warmup_dbg2 = -1;
            if (p1_warmup_dbg2 < 0)
                p1_warmup_dbg2 = getenv("PYC_P1_WARMUP_DEBUG") ? 1 : 0;
            if (p1_warmup_dbg2) {
                PyObject* code = PyFunction_GET_CODE(func);
                Py_ssize_t clen = 0;
                char hexbuf[64];
                if (code && PyCode_Check(code)) {
                    PyObject* cb = PyCode_GetCode(reinterpret_cast<PyCodeObject*>(code));
                    if (cb) {
                        clen = PyBytes_GET_SIZE(cb);
                        Py_ssize_t nh = clen < 24 ? clen : 24;
                        const unsigned char* bp = reinterpret_cast<const unsigned char*>(PyBytes_AS_STRING(cb));
                        int off = 0;
                        for (Py_ssize_t i = 0; i < nh; ++i)
                            off += snprintf(hexbuf + off, sizeof(hexbuf) - off, "%02x ", bp[i]);
                        hexbuf[off ? off - 1 : 0] = 0;
                        Py_DECREF(cb);
                    }
                }
                const char* nm = (b && b->name) ? b->name : "<unbound>";
                fprintf(stderr, "[pyc-warmup] create fn=%s bound=%d direct=%d codelen=%zd code=%s\n",
                        nm, b ? 1 : 0, b ? b->direct_native : -1, clen, hexbuf);
            }
        }
        if (b) {
            // Record the binding only. The vectorcall itself is installed
            // by pyc_warmup_dispatch after the adaptive warmup window, so
            // that callers' CALL caches can specialize in the meantime.
            // direct_native is the exception: the i64 sum body is faster
            // than those warmup calls, and a once-called function never
            // reaches the third call.
            g_func_bound[fn] = b;
            if (b->direct_native)
                PyFunction_SetVectorcall(func, func_vectorcall);
            else if (p1_count_ceval())
                // H1: counting wrapper from birth; see p1_count_ceval.
                PyFunction_SetVectorcall(func, p1_counting_vectorcall);
        }
    } else if (ev == PyFunction_EVENT_MODIFY_CODE && new_value) {
        Bound* nb = bound_from_code(new_value);
        if (nb) {
            g_func_bound[fn] = nb;
            // H1: reopen the window with the counting wrapper instead of
            // arming the trampoline outright, so the new code object still
            // gets its ceval warmup calls.
            if (p1_count_ceval())
                PyFunction_SetVectorcall(func, p1_counting_vectorcall);
            else
                PyFunction_SetVectorcall(func, func_vectorcall);
        } else if (g_func_bound.erase(fn) > 0) {
            PyFunction_SetVectorcall(func, _PyFunction_Vectorcall);
        }
    } else if (ev == PyFunction_EVENT_DESTROY) {
        // P1-TEMP instrumentation (remove before ship): dump the warmup
        // counter of every bound function as it is destroyed, so the
        // dispatch policy can be observed directly. Gated on an env var.
        static int p1_warmup_dbg = -1;
        if (p1_warmup_dbg < 0)
            p1_warmup_dbg = getenv("PYC_P1_WARMUP_DEBUG") ? 1 : 0;
        if (p1_warmup_dbg) {
            Bound* b = bound_from_func(fn);
            if (b) {  // bound pyc functions only; skip stdlib/unbound noise
                PyObject* code = PyFunction_GET_CODE(func);
                Py_ssize_t clen = 0;
                if (code && PyCode_Check(code)) {
                    PyObject* cb = PyCode_GetCode(reinterpret_cast<PyCodeObject*>(code));
                    if (cb) { clen = PyBytes_GET_SIZE(cb); Py_DECREF(cb); }
                }
                const char* nm = b->name ? b->name : "<fn>";
                fprintf(stderr,
                        "[pyc-warmup] destroy fn=%s warmup=%u direct=%d codelen=%zd\n",
                        nm, b->warmup_calls.load(std::memory_order_relaxed),
                        b->direct_native, clen);
            }
        }
        g_func_bound.erase(fn);
    }
    return 0;
}

void ensure_func_watch() {
    static bool done = false;
    if (done) return;
    done = true;
    PyFunction_AddWatcher(pyc_func_watch);
}

// Nesting: an f64 body can call another f64 body. One record per enter.
// The parked object is separate and holds at most one steal, because leave
// consumes it before the caller parks its own return.
struct FloatFrame {
    void* frame;
    PyObject* prev_tls;
    const char* const* prev_names;
    int prev_n;
    int recursive;
    int ccall_armed;
    PyObject* callable;
    PyObject* arg0;
};
thread_local std::vector<FloatFrame> g_float_frames;
thread_local PyObject* g_float_park = nullptr;

}  // namespace

// The next make_function adopts this pointer as its double entry. A later
// make that was not stashed sees a null and stays object-only.
void pyc_rt_stash_float_impl(void* impl) {
    g_float_impl = impl;
}

static int float_return_monitored() {
    PyThreadState* ts = PyThreadState_Get();
    if (!ts || ts->tracing || !ts->interp) return 0;
    return ts->interp->monitors.tools[PY_MONITORING_EVENT_PY_RETURN] != 0;
}

static void float_restore_tls(const FloatFrame& rec) {
    tls_frame_locals = rec.prev_tls;
    tls_frame_names = rec.prev_names;
    tls_frame_nnames = rec.prev_n;
}

// Caller frame is current again after interp_leave, which is when C_RAISE
// and C_RETURN must fire. PY_RETURN / PY_UNWIND already ran on `rec.frame`.
static int float_fail(const FloatFrame& rec) {
    if (rec.recursive) Py_LeaveRecursiveCall();
    float_restore_tls(rec);
    pyc_rt_interp_leave(rec.frame);
    if (rec.ccall_armed > 0)
        pyc_rt_profile_craise(rec.callable, rec.arg0);
    return -1;
}

// Direct-entry result, read by the caller after @pyfN.direct returns.
// The success path stores 1. A parked object is status 0. An exception
// is status -1. The callable stash is borrowed for the raise/deopt edge.
extern "C" __thread int pyc_float_direct_status = 0;
extern "C" __thread PyObject* pyc_float_direct_obj = nullptr;
static __thread PyObject* pyc_float_direct_fn = nullptr;

// Quiet means the framed entry would observe nothing: no trace function,
// no profile function, no in-progress trace, and no monitoring tool bit.
// A default interpreter has every tools[] byte clear.
static int float_trace_armed() {
    PyThreadState* ts = PyThreadState_Get();
    if (!ts || ts->tracing || ts->c_tracefunc || ts->c_profilefunc) return 1;
    if (!ts->interp) return 1;
    for (int i = 0; i < _PY_MONITORING_UNGROUPED_EVENTS; ++i)
        if (ts->interp->monitors.tools[i]) return 1;
    return 0;
}

// Same shape test as float_enter. Returns the bound record, or null when
// this call must stay on the framed path. Never sets an exception.
static Bound* float_direct_bound(PyObject* callable, void* expect_impl,
                                 Py_ssize_t nargs) {
    if (!callable || !PyFunction_Check(callable)) return nullptr;
    Bound* b = bound_from_func(callable);
    if (!b || !b->fimpl) return nullptr;
    if (reinterpret_cast<void*>(b->fimpl) != expect_impl) return nullptr;
    if (b->vararg >= 0 || b->kwarg >= 0 || b->nkwonly != 0 || b->nfree != 0)
        return nullptr;
    if (nargs != b->nargs) return nullptr;
    return b;
}

// 1: quiet and counted. 0: refused, warmup unchanged, no exception.
// An accept counts once, matching float_enter: old == kWarmupCalls installs
// the vectorcall. A refusal does not fetch_add, so the following framed
// enter or pyc_rt_call is the only counter.
int pyc_rt_float_quiet(PyObject* callable, void* expect_impl, Py_ssize_t nargs) {
    Bound* b = float_direct_bound(callable, expect_impl, nargs);
    if (!b) return 0;
    if (float_trace_armed()) return 0;
    if (b->warmup_calls.load(std::memory_order_relaxed) < kWarmupCalls)
        return 0;
    uint32_t old = b->warmup_calls.fetch_add(1, std::memory_order_relaxed);
    if (old == kWarmupCalls)
        PyFunction_SetVectorcall(reinterpret_cast<PyFunctionObject*>(callable),
                                 func_vectorcall);
    pyc_float_direct_fn = callable;
    return 1;
}

// Frame for a direct call that must raise or deopt. The arguments are the
// values the direct entry already evaluated. No warmup check and no second
// fetch_add: quiet counted this call when it accepted.
int pyc_rt_float_reenter(PyObject** args, Py_ssize_t nargs, void** frame_out) {
    if (frame_out) *frame_out = nullptr;
    PyObject* callable = pyc_float_direct_fn;
    if (!callable || !PyFunction_Check(callable)) {
        PyErr_SetString(PyExc_SystemError, "pyc float direct has no callable");
        return -1;
    }
    Bound* b = bound_from_func(callable);
    if (!b || !b->fimpl) {
        PyErr_SetString(PyExc_SystemError, "pyc float direct has no entry");
        return -1;
    }
    if (nargs != b->nargs || (nargs > 0 && !args)) {
        PyErr_SetString(PyExc_SystemError, "pyc float direct arity");
        return -1;
    }
    PyObject* arg0 = (nargs > 0) ? args[0] : nullptr;
    int armed = pyc_rt_profile_ccall(callable, arg0);
    if (armed < 0) return -1;

    PyObject* g = PyFunction_GET_GLOBALS(callable);
    if (!g) g = globals_dict();
    auto* co = reinterpret_cast<PyCodeObject*>(PyFunction_GET_CODE(callable));
    if (!g || !co) {
        PyErr_SetString(PyExc_SystemError, "pyc function has no code or globals");
        if (armed > 0) pyc_rt_profile_craise(callable, arg0);
        return -1;
    }
    void* fr = pyc_rt_interp_enter(co, g, nullptr, callable);
    if (!fr) {
        if (armed > 0) pyc_rt_profile_craise(callable, arg0);
        return -1;
    }
    FloatFrame rec;
    rec.frame = fr;
    rec.prev_tls = tls_frame_locals;
    rec.prev_names = tls_frame_names;
    rec.prev_n = tls_frame_nnames;
    rec.recursive = 0;
    rec.ccall_armed = armed;
    rec.callable = callable;
    rec.arg0 = arg0;
    tls_frame_locals = nullptr;
    tls_frame_names = b->argnames;
    tls_frame_nnames = b->nlocals;
    for (Py_ssize_t i = 0; i < nargs; ++i)
        pyc_rt_store_local(fr, static_cast<int>(i), args[i]);
    if (Py_EnterRecursiveCall("")) return float_fail(rec);
    rec.recursive = 1;
    if (pyc_rt_profile_enter(fr) < 0) return float_fail(rec);
    g_float_frames.push_back(rec);
    if (frame_out) *frame_out = fr;
    return 1;
}

// 1: frame is bound, caller invokes `expect_impl` and then float_leave.
// 0: not taken (warmup, shape, or a different callable). No exception.
// -1: an exception is set. The caller must not also run the object call.
// Warmup matches pyc_warmup_dispatch: the first kWarmupCalls native
// dispatches stay on ceval, and this path does not count a call it refuses.
int pyc_rt_float_enter(PyObject* callable, void* expect_impl,
                       PyObject** args, Py_ssize_t nargs, void** frame_out) {
    if (frame_out) *frame_out = nullptr;
    if (!callable || !PyFunction_Check(callable)) return 0;
    Bound* b = bound_from_func(callable);
    if (!b || !b->fimpl) return 0;
    if (reinterpret_cast<void*>(b->fimpl) != expect_impl) return 0;
    if (b->vararg >= 0 || b->kwarg >= 0 || b->nkwonly != 0 || b->nfree != 0)
        return 0;
    if (nargs != b->nargs) return 0;
    if (nargs > 0 && !args) return 0;
    if (b->warmup_calls.load(std::memory_order_relaxed) < kWarmupCalls)
        return 0;

    PyObject* arg0 = (nargs > 0) ? args[0] : nullptr;
    int armed = pyc_rt_profile_ccall(callable, arg0);
    if (armed < 0) return -1;

    PyObject* g = PyFunction_GET_GLOBALS(callable);
    if (!g) g = globals_dict();
    auto* co = reinterpret_cast<PyCodeObject*>(PyFunction_GET_CODE(callable));
    if (!g || !co) {
        PyErr_SetString(PyExc_SystemError, "pyc function has no code or globals");
        if (armed > 0) pyc_rt_profile_craise(callable, arg0);
        return -1;
    }
    void* fr = pyc_rt_interp_enter(co, g, nullptr, callable);
    if (!fr) {
        // interp_enter already popped the frame on RecursionError.
        if (armed > 0) pyc_rt_profile_craise(callable, arg0);
        return -1;
    }
    FloatFrame rec;
    rec.frame = fr;
    rec.prev_tls = tls_frame_locals;
    rec.prev_names = tls_frame_names;
    rec.prev_n = tls_frame_nnames;
    rec.recursive = 0;
    rec.ccall_armed = armed;
    rec.callable = callable;
    rec.arg0 = arg0;
    tls_frame_locals = nullptr;
    tls_frame_names = b->argnames;
    tls_frame_nnames = b->nlocals;
    for (Py_ssize_t i = 0; i < nargs; ++i)
        pyc_rt_store_local(fr, static_cast<int>(i), args[i]);
    if (Py_EnterRecursiveCall("")) return float_fail(rec);
    rec.recursive = 1;
    if (pyc_rt_profile_enter(fr) < 0) return float_fail(rec);
    // Count only a call whose body is about to run. old == kWarmupCalls is
    // the first native call; later object calls must hit the trampoline.
    uint32_t old = b->warmup_calls.fetch_add(1, std::memory_order_relaxed);
    if (old == kWarmupCalls)
        PyFunction_SetVectorcall(reinterpret_cast<PyFunctionObject*>(callable),
                                 func_vectorcall);
    g_float_frames.push_back(rec);
    if (frame_out) *frame_out = fr;
    return 1;
}

// Steals. A null is not a return value (the f64 ret double 0 is the
// register filler, not an object). One slot: leave runs before the caller
// parks.
void pyc_rt_float_park(PyObject* obj) {
    if (!obj) return;
    Py_XDECREF(g_float_park);
    g_float_park = obj;
}

// 1: `value` is the callee's double. No new float object on this path
// unless a PY_RETURN tool is armed, and that box is only for the event.
// 0: `*out_obj` is the owned object the callee returned (const identity,
// or a slow PyNumber result). -1: exception, already traced in the callee.
int pyc_rt_float_leave(void* frame, double value, PyObject** out_obj) {
    (void)frame;
    if (g_float_frames.empty()) {
        if (!PyErr_Occurred())
            PyErr_SetString(PyExc_SystemError, "pyc float leave without a frame");
        return -1;
    }
    FloatFrame rec = g_float_frames.back();
    g_float_frames.pop_back();

    if (PyErr_Occurred()) {
        Py_XDECREF(g_float_park);
        g_float_park = nullptr;
        if (pyc_rt_profile_return(rec.frame, nullptr) < 0) {
            if (rec.recursive) Py_LeaveRecursiveCall();
            float_restore_tls(rec);
            pyc_rt_interp_leave(rec.frame);
            if (rec.ccall_armed > 0)
                pyc_rt_profile_craise(rec.callable, rec.arg0);
            return -1;
        }
        return float_fail(rec);
    }

    if (g_float_park) {
        PyObject* obj = g_float_park;
        g_float_park = nullptr;
        if (pyc_rt_profile_return(rec.frame, obj) < 0) {
            Py_DECREF(obj);
            return float_fail(rec);
        }
        if (rec.recursive) Py_LeaveRecursiveCall();
        float_restore_tls(rec);
        pyc_rt_interp_leave(rec.frame);
        if (rec.ccall_armed > 0 &&
            pyc_rt_profile_creturn(rec.callable, rec.arg0) < 0) {
            Py_DECREF(obj);
            return -1;
        }
        if (out_obj) *out_obj = obj;
        else Py_DECREF(obj);
        return 0;
    }

    if (float_return_monitored()) {
        PyObject* boxed = PyFloat_FromDouble(value);
        if (!boxed) {
            pyc_rt_profile_return(rec.frame, nullptr);
            return float_fail(rec);
        }
        int pr = pyc_rt_profile_return(rec.frame, boxed);
        Py_DECREF(boxed);
        if (pr < 0) return float_fail(rec);
    }
    if (rec.recursive) Py_LeaveRecursiveCall();
    float_restore_tls(rec);
    pyc_rt_interp_leave(rec.frame);
    if (rec.ccall_armed > 0 &&
        pyc_rt_profile_creturn(rec.callable, rec.arg0) < 0)
        return -1;
    return 1;
}

// C15. Separate from the float TLS: a direct integer call and a direct
// float call can both be live on one thread, and neither may clobber the
// other. The callable stash is the function quiet accepted. Nested
// reentry saves and restores it.
extern "C" __thread int pyc_int_direct_status = 0;
extern "C" __thread PyObject* pyc_int_direct_obj = nullptr;
static __thread PyObject* pyc_int_direct_fn = nullptr;

struct IntFrame {
    void* frame;
    PyObject* prev_tls;
    const char* const* prev_names;
    int prev_n;
    int recursive;
    int ccall_armed;
    PyObject* callable;
    PyObject* arg0;
    PyObject* saved_fn;
};
static thread_local std::vector<IntFrame> g_int_frames;

static Bound* int_direct_bound(PyObject* callable, void* expect_impl,
                               Py_ssize_t nargs) {
    if (!callable || !PyFunction_Check(callable)) return nullptr;
    Bound* b = bound_from_func(callable);
    if (!b || !b->impl) return nullptr;
    if (reinterpret_cast<void*>(b->impl) != expect_impl) return nullptr;
    if (b->vararg >= 0 || b->kwarg >= 0 || b->nkwonly != 0) return nullptr;
    if (nargs != b->nargs) return nullptr;
    return b;
}

// 1: quiet and counted. 0: refused, warmup unchanged, no exception.
// nfree may be non-zero. Identity is the framed entry, not a float body.
int pyc_rt_int_quiet(PyObject* callable, void* expect_impl, Py_ssize_t nargs) {
    Bound* b = int_direct_bound(callable, expect_impl, nargs);
    if (!b) return 0;
    if (float_trace_armed()) return 0;
    if (b->warmup_calls.load(std::memory_order_relaxed) < kWarmupCalls)
        return 0;
    uint32_t old = b->warmup_calls.fetch_add(1, std::memory_order_relaxed);
    if (old == kWarmupCalls)
        PyFunction_SetVectorcall(reinterpret_cast<PyFunctionObject*>(callable),
                                 func_vectorcall);
    pyc_int_direct_fn = callable;
    return 1;
}

int pyc_rt_closure_i64(PyObject* fn, int index, int64_t* out) {
    if (!fn || !out || index < 0 || !PyFunction_Check(fn)) return 0;
    PyObject* clo = PyFunction_GET_CLOSURE(fn);
    if (!clo || !PyTuple_Check(clo) || index >= (int)PyTuple_GET_SIZE(clo))
        return 0;
    PyObject* cell = PyTuple_GET_ITEM(clo, index);
    if (!cell || !PyCell_Check(cell)) return 0;
    return pyc_rt_unbox_int(PyCell_GET(cell), out);
}

// 1 only when the Python depth was positive and the C stack check passed.
// A C-stack error is cleared so the framed reentry raises it with a frame.
// The counter is unchanged on 0.
int pyc_rt_int_depth_enter(void) {
    PyThreadState* ts = PyThreadState_Get();
    if (!ts || ts->py_recursion_remaining <= 0) return 0;
    if (Py_EnterRecursiveCall("")) {
        PyErr_Clear();
        return 0;
    }
    ts->py_recursion_remaining--;
    return 1;
}

void pyc_rt_int_depth_leave(void) {
    PyThreadState* ts = PyThreadState_Get();
    if (ts) ts->py_recursion_remaining++;
    Py_LeaveRecursiveCall();
}

static void int_restore_tls(const IntFrame& rec) {
    tls_frame_locals = rec.prev_tls;
    tls_frame_names = rec.prev_names;
    tls_frame_nnames = rec.prev_n;
    pyc_int_direct_fn = rec.saved_fn;
}

static int int_install_closure(void* fr, Bound* b, PyObject* callable) {
    if (b->nfree <= 0) return 0;
    PyObject* closure = PyFunction_GET_CLOSURE(callable);
    if (!closure || !PyTuple_Check(closure) ||
        PyTuple_GET_SIZE(closure) < b->nfree) {
        PyErr_SetString(PyExc_SystemError, "pyc function has no closure");
        return -1;
    }
    for (int i = 0; i < b->nfree; ++i) {
        PyObject* cell = PyTuple_GET_ITEM(closure, i);
        pyc_rt_store_local(fr, b->nlocals - b->nfree + i, cell);
    }
    return 0;
}

// Pop a frame that was entered but not yet pushed, or that leave is
// tearing down. `pushed` is false when the record is still local.
static int int_fail(const IntFrame& rec, bool pushed) {
    if (pushed && !g_int_frames.empty()) g_int_frames.pop_back();
    if (rec.recursive) Py_LeaveRecursiveCall();
    int_restore_tls(rec);
    pyc_rt_interp_leave(rec.frame);
    if (rec.ccall_armed > 0)
        pyc_rt_profile_craise(rec.callable, rec.arg0);
    return -1;
}

// Python recursion is already exhausted. Push a frame only long enough to
// name this function on the traceback, then pop it. The body does not run:
// `if n == 0: return 0` at the limit would otherwise return 0.
static int int_hit_recursion(PyObject* callable, Bound* b, PyObject** args,
                             Py_ssize_t nargs, int armed, PyObject* arg0) {
    PyThreadState* ts = PyThreadState_Get();
    if (!ts) {
        PyErr_SetString(PyExc_SystemError, "pyc int direct has no thread");
        if (armed > 0) pyc_rt_profile_craise(callable, arg0);
        return -1;
    }
    int saved = ts->py_recursion_remaining;
    ts->py_recursion_remaining = 1;
    PyObject* g = PyFunction_GET_GLOBALS(callable);
    if (!g) g = globals_dict();
    auto* co = reinterpret_cast<PyCodeObject*>(PyFunction_GET_CODE(callable));
    if (!g || !co) {
        ts->py_recursion_remaining = saved;
        PyErr_SetString(PyExc_SystemError, "pyc function has no code or globals");
        if (armed > 0) pyc_rt_profile_craise(callable, arg0);
        return -1;
    }
    IntFrame rec;
    rec.frame = nullptr;
    rec.prev_tls = tls_frame_locals;
    rec.prev_names = tls_frame_names;
    rec.prev_n = tls_frame_nnames;
    rec.recursive = 0;
    rec.ccall_armed = armed;
    rec.callable = callable;
    rec.arg0 = arg0;
    rec.saved_fn = pyc_int_direct_fn;
    void* fr = pyc_rt_interp_enter(co, g, nullptr, callable);
    if (!fr) {
        ts->py_recursion_remaining = saved;
        int_restore_tls(rec);
        if (armed > 0) pyc_rt_profile_craise(callable, arg0);
        return -1;
    }
    rec.frame = fr;
    tls_frame_locals = nullptr;
    tls_frame_names = b->argnames;
    tls_frame_nnames = b->nlocals;
    for (Py_ssize_t i = 0; i < nargs; ++i)
        pyc_rt_store_local(fr, static_cast<int>(i), args[i]);
    if (int_install_closure(fr, b, callable) < 0) {
        pyc_rt_traceback_here();
        int_restore_tls(rec);
        pyc_rt_interp_leave(fr);
        ts->py_recursion_remaining = saved;
        if (armed > 0) pyc_rt_profile_craise(callable, arg0);
        return -1;
    }
    PyErr_SetString(PyExc_RecursionError, "maximum recursion depth exceeded");
    pyc_rt_traceback_here();
    int_restore_tls(rec);
    pyc_rt_interp_leave(fr);
    ts->py_recursion_remaining = saved;
    if (armed > 0) pyc_rt_profile_craise(callable, arg0);
    return -1;
}

int pyc_rt_int_reenter(PyObject** args, Py_ssize_t nargs, void** frame_out) {
    if (frame_out) *frame_out = nullptr;
    PyObject* callable = pyc_int_direct_fn;
    if (!callable || !PyFunction_Check(callable)) {
        PyErr_SetString(PyExc_SystemError, "pyc int direct has no callable");
        return -1;
    }
    Bound* b = bound_from_func(callable);
    if (!b || !b->impl) {
        PyErr_SetString(PyExc_SystemError, "pyc int direct has no entry");
        return -1;
    }
    if (nargs != b->nargs || (nargs > 0 && !args)) {
        PyErr_SetString(PyExc_SystemError, "pyc int direct arity");
        return -1;
    }
    PyObject* arg0 = (nargs > 0) ? args[0] : nullptr;
    int armed = pyc_rt_profile_ccall(callable, arg0);
    if (armed < 0) return -1;

    PyThreadState* ts = PyThreadState_Get();
    if (ts && ts->py_recursion_remaining <= 0)
        return int_hit_recursion(callable, b, args, nargs, armed, arg0);

    PyObject* g = PyFunction_GET_GLOBALS(callable);
    if (!g) g = globals_dict();
    auto* co = reinterpret_cast<PyCodeObject*>(PyFunction_GET_CODE(callable));
    if (!g || !co) {
        PyErr_SetString(PyExc_SystemError, "pyc function has no code or globals");
        if (armed > 0) pyc_rt_profile_craise(callable, arg0);
        return -1;
    }
    void* fr = pyc_rt_interp_enter(co, g, nullptr, callable);
    if (!fr) {
        if (armed > 0) pyc_rt_profile_craise(callable, arg0);
        return -1;
    }
    IntFrame rec;
    rec.frame = fr;
    rec.prev_tls = tls_frame_locals;
    rec.prev_names = tls_frame_names;
    rec.prev_n = tls_frame_nnames;
    rec.recursive = 0;
    rec.ccall_armed = armed;
    rec.callable = callable;
    rec.arg0 = arg0;
    rec.saved_fn = pyc_int_direct_fn;
    tls_frame_locals = nullptr;
    tls_frame_names = b->argnames;
    tls_frame_nnames = b->nlocals;
    for (Py_ssize_t i = 0; i < nargs; ++i)
        pyc_rt_store_local(fr, static_cast<int>(i), args[i]);
    if (int_install_closure(fr, b, callable) < 0) return int_fail(rec, false);
    if (Py_EnterRecursiveCall("")) {
        pyc_rt_traceback_here();
        return int_fail(rec, false);
    }
    rec.recursive = 1;
    if (pyc_rt_profile_enter(fr) < 0) return int_fail(rec, false);
    g_int_frames.push_back(rec);
    if (frame_out) *frame_out = fr;
    return 1;
}

PyObject* pyc_rt_int_leave(void* frame, PyObject* result) {
    (void)frame;
    if (g_int_frames.empty()) {
        Py_XDECREF(result);
        if (!PyErr_Occurred())
            PyErr_SetString(PyExc_SystemError, "pyc int leave without a frame");
        return nullptr;
    }
    IntFrame rec = g_int_frames.back();
    g_int_frames.pop_back();
    if (PyErr_Occurred() || !result) {
        Py_XDECREF(result);
        if (pyc_rt_profile_return(rec.frame, nullptr) < 0) {
            if (rec.recursive) Py_LeaveRecursiveCall();
            int_restore_tls(rec);
            pyc_rt_interp_leave(rec.frame);
            if (rec.ccall_armed > 0)
                pyc_rt_profile_craise(rec.callable, rec.arg0);
            return nullptr;
        }
        if (rec.recursive) Py_LeaveRecursiveCall();
        int_restore_tls(rec);
        pyc_rt_interp_leave(rec.frame);
        if (rec.ccall_armed > 0)
            pyc_rt_profile_craise(rec.callable, rec.arg0);
        return nullptr;
    }
    if (pyc_rt_profile_return(rec.frame, result) < 0) {
        Py_DECREF(result);
        if (rec.recursive) Py_LeaveRecursiveCall();
        int_restore_tls(rec);
        pyc_rt_interp_leave(rec.frame);
        if (rec.ccall_armed > 0)
            pyc_rt_profile_craise(rec.callable, rec.arg0);
        return nullptr;
    }
    if (rec.recursive) Py_LeaveRecursiveCall();
    int_restore_tls(rec);
    pyc_rt_interp_leave(rec.frame);
    if (rec.ccall_armed > 0 &&
        pyc_rt_profile_creturn(rec.callable, rec.arg0) < 0) {
        Py_DECREF(result);
        return nullptr;
    }
    return result;
}

PyObject* pyc_rt_invoke_code(PyObject* code, void* frame) {
    Bound* b = bound_from_code(code);
    if (!b) {
        bool err = false;
        b = bound_from_replaced(code, &err);
        if (err) return nullptr;
    }
    if (!b) {
        PyErr_SetString(PyExc_SystemError, "pyc eval of non-pyc code");
        return nullptr;
    }
    if (Py_EnterRecursiveCall("")) return nullptr;
    PyObject* r = b->impl(frame);
    Py_LeaveRecursiveCall();
    return r;
}

PyObject* pyc_rt_make_function(const char* name, PycImpl impl,
                               int nargs, int nkwonly, int nposonly, int nlocals,
                               const char* const* argnames,
                               PyObject* defaults, PyObject* kwdefaults,
                               int vararg_slot, int kwarg_slot,
                               PyObject** closure, int nfree, int firstlineno,
                               const int* locs, int nlocs,
                               const int* jtl, int njtl,
                               int direct_native) {
    // Consume even when this make fails, so the next function cannot
    // adopt a double entry that was not stashed for it.
    void* saved_fimpl = g_float_impl;
    g_float_impl = nullptr;
    ensure_func_watch();
    // --- code-object cache (g_code_cache) ---
    // build_linemap re-serializes the loc table on every make_function; for a
    // loop-invariant site the code object + Bound are deterministic, so build
    // once and reuse. direct_native gates on arm-at-creation (no dependence on
    // the shared warmup_calls counter); adopted-code / extra-consts would make
    // the code object input-dependent and are excluded.
    const bool cacheable =
        direct_native && (g_adopted_code == nullptr) && g_extra_consts.empty();
    Bound* b = nullptr;
    PyCodeObject* co = nullptr;
    if (cacheable) {
        auto cit = g_code_cache.find((const void*)impl);
        if (cit != g_code_cache.end()) {
            b = cit->second.bound;
            co = (PyCodeObject*)cit->second.code;
            Py_INCREF(co);  // temp ref; the common-path Py_DECREF(co) drops it
        }
    }
    if (!co) {
        char* owned = strdup(name);
        if (!owned) return PyErr_NoMemory();
        b = new (std::nothrow) Bound{impl, nargs, nkwonly, nposonly, nlocals, owned,
                                     argnames, vararg_slot, kwarg_slot, nfree,
                                     firstlineno > 0 ? firstlineno : 1,
                                     locs, nlocs,
                                     jtl, njtl,
                                     nullptr, direct_native ? 1 : 0};
        if (!b) { std::free(owned); return PyErr_NoMemory(); }
        b->fimpl = reinterpret_cast<PycFloatImpl>(saved_fimpl);
        // P1-TEMP instrumentation (remove before ship).
        {
            static int p1_mf_dbg = -1;
            if (p1_mf_dbg < 0)
                p1_mf_dbg = getenv("PYC_P1_WARMUP_DEBUG") ? 1 : 0;
            if (p1_mf_dbg)
                fprintf(stderr, "[pyc-warmup] make_function name=%s direct=%d nfree=%d\n",
                        name, direct_native, nfree);
        }
        co = make_func_code(b);
        if (!co) return nullptr;
        if (cacheable) {
            Py_INCREF(co);  // cache holds a strong ref for the process lifetime
            g_code_cache[(const void*)impl] = CachedSite{(PyObject*)co, b};
        }
    }
    // --- end code-object cache ---
    PyObject* g = globals_dict();
    if (!g) { Py_DECREF(co); PyErr_SetString(PyExc_RuntimeError, "no globals"); return nullptr; }
    PyObject* qn = PyUnicode_FromString(name);
    if (!qn) { Py_DECREF(co); return nullptr; }
    PyObject* fn = PyFunction_NewWithQualName(reinterpret_cast<PyObject*>(co), g, qn);
    uint32_t fversion = co->co_version;
    Py_DECREF(co);
    Py_DECREF(qn);
    if (!fn) return nullptr;
    if (defaults && PyFunction_SetDefaults(fn, defaults) < 0) { Py_DECREF(fn); return nullptr; }
    if (kwdefaults && PyFunction_SetKwDefaults(fn, kwdefaults) < 0) { Py_DECREF(fn); return nullptr; }
    if (nfree > 0) {
        PyObject* clo = PyTuple_New(nfree);
        if (!clo) { Py_DECREF(fn); return nullptr; }
        for (int i = 0; i < nfree; ++i) {
            Py_INCREF(closure[i]);
            PyTuple_SET_ITEM(clo, i, closure[i]);
        }
        int rc = PyFunction_SetClosure(fn, clo);
        Py_DECREF(clo);
        if (rc < 0) { Py_DECREF(fn); return nullptr; }
    }
    // CPython assigns a function's version only in the MAKE_FUNCTION
    // opcode, and specialize_py_call refuses to write CALL_PY_GENERAL for
    // a callee whose version is not valid (SPEC_FAIL_OUT_OF_VERSIONS).
    // A function created from C never runs that opcode, so it would keep
    // FUNC_VERSION_UNSET forever and no caller could ever specialize CALL
    // to it. Give it the version its code object already carries -- the
    // same value MAKE_FUNCTION would have written. It must be LAST: the
    // SetDefaults/SetKwDefaults/SetClosure setters above all clear the
    // version (CPython's SET_FUNCTION_ATTRIBUTE bytecode avoids that by
    // writing the field directly).
    _PyFunction_SetVersion(reinterpret_cast<PyFunctionObject*>(fn), fversion);
    // The standard vectorcall is kept deliberately for the adaptive
    // warmup window; pyc_warmup_dispatch installs the trampoline once it
    // closes (see the comment above it). direct_native installs it now,
    // after the version write: SetVectorcall clears the version, and a
    // non-standard vectorcall is exactly what stops callers specialising
    // CALL onto a body that will not run in ceval.
    g_func_bound[fn] = b;
    // P1/H2 experiment: PYC_P1_FORCE_DIRECT arms every function, not just
    // the codegen-marked direct_native (i64-sum) shape. See p1_force_direct.
    if ((direct_native || p1_force_direct()) && pyc_arm_direct_native)
        pyc_arm_direct_native(fn);
    return fn;
}

extern "C" int pyc_rt_is_builtin_sum(PyObject* obj) {
    if (!obj) return 0;
    PyObject* b = PyEval_GetBuiltins();
    if (!b || !PyDict_Check(b)) return 0;
    PyObject* sum = PyDict_GetItemString(b, "sum");
    return sum && obj == sum;
}

extern "C" int pyc_rt_unbox_int(PyObject* o, int64_t* out) {
    pyc_rt_gil_ensure();
    if (!o || !PyLong_CheckExact(o) || !out) return 0;
    int ovf = 0;
    long long v = PyLong_AsLongLongAndOverflow(o, &ovf);
    if (ovf || PyErr_Occurred()) {
        PyErr_Clear();
        return 0;
    }
    *out = (int64_t)v;
    return 1;
}

extern "C" int pyc_rt_unbox_float(PyObject* o, double* out) {
    pyc_rt_gil_ensure();
    if (!o || !PyFloat_CheckExact(o) || !out) return 0;
    *out = PyFloat_AS_DOUBLE(o);
    return 1;
}

// 1 and *idx set when obj is an exact list and key is an exact int in
// range. A subclass is a miss (CheckExact, not Check) so its slots run.
// A negative index is a miss, not an adjusted index. An int that does
// not fit is a miss and must not leave OverflowError set.
static int pyc_exact_list_index(PyObject* obj, PyObject* key, Py_ssize_t* idx) {
    if (!obj || !key || !PyList_CheckExact(obj) || !PyLong_CheckExact(key))
        return 0;
    Py_ssize_t i = PyLong_AsSsize_t(key);
    if (i == -1 && PyErr_Occurred()) {
        if (!PyErr_ExceptionMatches(PyExc_OverflowError)) return -1;
        PyErr_Clear();
        return 0;
    }
    if (i < 0 || i >= PyList_GET_SIZE(obj)) return 0;
    *idx = i;
    return 1;
}

extern "C" int pyc_rt_list_get(PyObject* obj, PyObject* key, PyObject** out) {
    pyc_rt_gil_ensure();
    if (!out) return 0;
    Py_ssize_t i = 0;
    int rc = pyc_exact_list_index(obj, key, &i);
    if (rc != 1) return rc;
    PyObject* item = PyList_GET_ITEM(obj, i);
    Py_INCREF(item);
    *out = item;
    return 1;
}

extern "C" int pyc_rt_list_set(PyObject* obj, PyObject* key, PyObject* value) {
    pyc_rt_gil_ensure();
    if (!value) return 0;
    Py_ssize_t i = 0;
    int rc = pyc_exact_list_index(obj, key, &i);
    if (rc != 1) return rc;
    // list_ass_item order. Incref first so storing the same object
    // cannot free it. The slot is replaced before the old ref is
    // dropped, so a last-reference __del__ runs once, against the
    // list that already holds the new object. value is not stolen.
    PyObject* old = PyList_GET_ITEM(obj, i);
    Py_INCREF(value);
    PyList_SET_ITEM(obj, i, value);
    Py_DECREF(old);
    return 1;
}

// --- float-fusion Stage B prototype: specialized element-read ------------
//
// The fused matmul element `A[i][k] * B[k][j]` reads two levels of nested
// exact lists per element. The general path (ListGet + FloatUnbox, boxed
// keys, owned intermediates) costs ~5x CPython's adaptive-specialized
// ceval per element. These two helpers do the whole nested read in one
// call: exact-list + bounds + exact-float checks, the double copied to
// *out, no references taken or dropped, no IntBox for the raw-i64 level.
//
// Miss semantics mirror pyc_exact_list_index: a subclass, a negative
// index, an out-of-range index, a non-exact-int key, and a non-float
// element are all misses (0) with NO exception -- the caller branches to
// its boxed drain, which restores CPython semantics (I2). An OverflowError
// from a too-wide boxed key is cleared (the boxed drain re-raises whatever
// CPython would). The row and the element are borrowed: the GIL is held
// for the whole call, so no refcount churn is possible on this path.

// Exact list + raw i64 index in range -> the item (borrowed), or null.
static PyObject* pyc_exact_list_item_i64(PyObject* obj, int64_t idx) {
    if (!obj || !PyList_CheckExact(obj)) return nullptr;
    if (idx < 0 || idx >= (int64_t)PyList_GET_SIZE(obj)) return nullptr;
    return PyList_GET_ITEM(obj, (Py_ssize_t)idx);
}

// Exact list + exact int key in range -> the item (borrowed), or null.
// Same miss rules as pyc_exact_list_index (negative = miss, overflow
// cleared), but no -1 error edge: this path has no exception to raise.
static PyObject* pyc_exact_list_item_key(PyObject* obj, PyObject* key) {
    if (!obj || !key || !PyList_CheckExact(obj) || !PyLong_CheckExact(key))
        return nullptr;
    Py_ssize_t i = PyLong_AsSsize_t(key);
    if (i == -1 && PyErr_Occurred()) {
        PyErr_Clear();
        return nullptr;
    }
    if (i < 0 || i >= (Py_ssize_t)PyList_GET_SIZE(obj)) return nullptr;
    return PyList_GET_ITEM(obj, i);
}

// L[key1 boxed][key2 i64] -> double. See the block comment above.
extern "C" int pyc_rt_list_get2_float(PyObject* L, PyObject* key1,
                                      int64_t key2, double* out) {
    pyc_rt_gil_ensure();
    if (!out) return 0;
    PyObject* row = pyc_exact_list_item_key(L, key1);
    if (!row) return 0;
    PyObject* item = pyc_exact_list_item_i64(row, key2);
    if (!item || !PyFloat_CheckExact(item)) return 0;
    *out = PyFloat_AS_DOUBLE(item);
    return 1;
}

// L[key1 i64][key2 boxed] -> double. See the block comment above.
extern "C" int pyc_rt_list_get2i_float(PyObject* L, int64_t key1,
                                       PyObject* key2, double* out) {
    pyc_rt_gil_ensure();
    if (!out) return 0;
    PyObject* row = pyc_exact_list_item_i64(L, key1);
    if (!row) return 0;
    PyObject* item = pyc_exact_list_item_key(row, key2);
    if (!item || !PyFloat_CheckExact(item)) return 0;
    *out = PyFloat_AS_DOUBLE(item);
    return 1;
}

extern "C" int pyc_rt_range_native(PyObject* callee, PyObject* a0, PyObject* a1,
                                   PyObject* a2, int nargs,
                                   int64_t* start, int64_t* stop, int64_t* step) {
    PyObject* b = PyEval_GetBuiltins();
    if (!b || !PyDict_Check(b) || !callee) return 0;
    PyObject* rng = PyDict_GetItemString(b, "range");
    if (!rng || callee != rng) return 0;
    int64_t s = 0, e = 0, p = 1;
    if (nargs == 1) {
        if (!pyc_rt_unbox_int(a0, &e)) return 0;
    } else if (nargs == 2) {
        if (!pyc_rt_unbox_int(a0, &s) || !pyc_rt_unbox_int(a1, &e)) return 0;
    } else if (nargs == 3) {
        if (!pyc_rt_unbox_int(a0, &s) || !pyc_rt_unbox_int(a1, &e)
            || !pyc_rt_unbox_int(a2, &p)) return 0;
        if (p == 0) return 0;
    } else return 0;
    *start = s; *stop = e; *step = p;
    return 1;
}

extern "C" void pyc_rt_raise_unbound(const char* name) {
    pyc_rt_gil_ensure();
    PyErr_Format(PyExc_UnboundLocalError,
                 "cannot access local variable '%s' where it is not "
                 "associated with a value", name ? name : "");
}

// Part of the periodic check CPython's interpreter loop performs, which
// compiled code did not do at all. Called at every loop head, amortised over a
// counter as CPython amortises its own eval-breaker check.
//
// WHAT THIS FIXES. Signals never ran: `signal.alarm(1)` with
// `while True: n += 1` never reached the handler, and neither did Ctrl-C, so a
// compiled program in a loop could not be interrupted AT ALL.
//
// GIL yield: CPython drops the GIL only when another thread asked
// (_PY_GIL_DROP_REQUEST_BIT), via _Py_HandlePending. Unconditional
// SaveThread/RestoreThread fixed thread_starvation and deadlocked
// test_logging. HandlePending is the request-only path (C2).
extern "C" int pyc_rt_periodic_due(void) {
    static thread_local unsigned n = 0;
    if (++n < 2048) return 0;
    n = 0;
    return 1;
}

extern "C" int pyc_rt_periodic(void) {
    if (!pyc_rt_periodic_due()) return 0;
    return pyc_rt_handle_pending();
}

// ceval expands a bound method before CALL, then emits C_RETURN for whatever
// was actually called. CALL_FUNCTION_EX does not expand, and it skips
// C_RETURN when the callable is a Python function or a bound method
// (test_sys_setprofile.test_method_with_c_function).
static PyObject* finish_profiled_call(PyObject* reported, PyObject* arg0,
                                      PyObject* result, int skip_cret) {
    if (skip_cret) return result;
    if (!result) {
        if (pyc_rt_profile_craise(reported, arg0) < 0) return nullptr;
        return nullptr;
    }
    if (pyc_rt_profile_creturn(reported, arg0) < 0) {
        Py_DECREF(result);
        return nullptr;
    }
    return result;
}

static void profile_call_target(PyObject* callable, PyObject* const* args,
                                Py_ssize_t nargs, int expand_method,
                                PyObject** reported, PyObject** arg0,
                                int* skip_cret) {
    *skip_cret = 0;
    *arg0 = nullptr;
    *reported = callable;
    if (expand_method && callable && PyMethod_Check(callable)) {
        *reported = PyMethod_GET_FUNCTION(callable);
        *arg0 = PyMethod_GET_SELF(callable);
        return;
    }
    if (nargs > 0 && args) *arg0 = args[0];
    if (!expand_method && callable &&
        (PyFunction_Check(callable) || PyMethod_Check(callable)))
        *skip_cret = 1;
}

PyObject* pyc_rt_lookup_method(PyObject* obj, PyObject* name,
                               PyObject** self_slot) {
    if (!self_slot) {
        PyErr_SetString(PyExc_SystemError, "pyc method lookup missing self slot");
        return nullptr;
    }
    *self_slot = nullptr;
    if (!obj || !name) {
        PyErr_SetString(PyExc_SystemError, "pyc method lookup missing object");
        return nullptr;
    }
    // *method must be NULL on entry. Return 1: caller owns `method` and must
    // pass `obj` as the first argument. Return 0: caller owns `method` and
    // calls it as-is (GetAttr fallback, instance override, data descriptor).
    PyObject* method = nullptr;
    int unbound = _PyObject_GetMethod(obj, name, &method);
    if (!method) return nullptr;
    if (unbound) *self_slot = obj;
    return method;
}

// Prepend a borrowed self when the lookup said the callable is unbound.
// A null self is the ordinary call. The argument vector is borrowed either
// way; nothing here is a bound-method object.
static PyObject* vectorcall_prepend(PyObject* callable, PyObject* self,
                                    PyObject** args, Py_ssize_t nargs,
                                    PyObject* kwnames) {
    pyc_warmup_dispatch(callable);
    PyObject** buf = args;
    Py_ssize_t total = nargs;
    PyObject* heap = nullptr;
    PyObject* stack_buf[16];
    if (self) {
        // args is positional values followed by keyword values. The vectorcall
        // positional count grows by one (self); the keyword values have to
        // move with it or the callee reads them off the end of this buffer.
        Py_ssize_t nkw = (kwnames && PyTuple_Check(kwnames))
                             ? PyTuple_GET_SIZE(kwnames) : 0;
        Py_ssize_t ncopy = nargs + nkw;
        total = nargs + 1;
        Py_ssize_t nbuf = total + nkw;
        buf = stack_buf;
        if (nbuf > 16) {
            heap = static_cast<PyObject*>(
                PyMem_Malloc(static_cast<size_t>(nbuf) * sizeof(PyObject*)));
            if (!heap) {
                PyErr_NoMemory();
                return nullptr;
            }
            buf = reinterpret_cast<PyObject**>(heap);
        }
        buf[0] = self;
        if (ncopy > 0 && args)
            memcpy(buf + 1, args, static_cast<size_t>(ncopy) * sizeof(PyObject*));
    }
    PyObject *reported, *arg0;
    int skip = 0;
    profile_call_target(callable, buf, total, 1, &reported, &arg0, &skip);
    int armed = pyc_rt_profile_ccall(reported, arg0);
    if (armed < 0) {
        PyMem_Free(heap);
        return nullptr;
    }
    PyObject* r = PyObject_Vectorcall(callable, buf, static_cast<size_t>(total),
                                      kwnames);
    if (armed) r = finish_profiled_call(reported, arg0, r, skip);
    PyMem_Free(heap);
    return r;
}

PyObject* pyc_rt_call_bound(PyObject* callable, PyObject* self,
                            PyObject** args, Py_ssize_t nargs) {
    return vectorcall_prepend(callable, self, args, nargs, nullptr);
}

PyObject* pyc_rt_call_bound_kw(PyObject* callable, PyObject* self,
                               PyObject** args, Py_ssize_t npos,
                               PyObject* kwnames) {
    return vectorcall_prepend(callable, self, args, npos, kwnames);
}

PyObject* pyc_rt_call(PyObject* callable, PyObject** args, Py_ssize_t nargs) {
    pyc_warmup_dispatch(callable);
    PyObject *reported, *arg0;
    int skip = 0;
    profile_call_target(callable, args, nargs, 1, &reported, &arg0, &skip);
    int armed = pyc_rt_profile_ccall(reported, arg0);
    if (armed < 0) return nullptr;
    PyObject* r = PyObject_Vectorcall(callable, args, (size_t)nargs, nullptr);
    if (!armed) return r;
    return finish_profiled_call(reported, arg0, r, skip);
}

PyObject* pyc_rt_call_kw(PyObject* callable, PyObject** args, Py_ssize_t npos,
                         PyObject* kwnames) {
    pyc_warmup_dispatch(callable);
    PyObject *reported, *arg0;
    int skip = 0;
    profile_call_target(callable, args, npos, 1, &reported, &arg0, &skip);
    int armed = pyc_rt_profile_ccall(reported, arg0);
    if (armed < 0) return nullptr;
    PyObject* r = PyObject_Vectorcall(callable, args, (size_t)npos, kwnames);
    if (!armed) return r;
    return finish_profiled_call(reported, arg0, r, skip);
}

PyObject* pyc_rt_kwnames_from_csv(const char* csv) {
    if (!csv || !csv[0]) return PyTuple_New(0);
    Py_ssize_t n = 1;
    for (const char* p = csv; *p; ++p) if (*p == ',') n++;
    PyObject* t = PyTuple_New(n);
    if (!t) return nullptr;
    const char* p = csv;
    for (Py_ssize_t i = 0; i < n; ++i) {
        const char* e = p;
        while (*e && *e != ',') e++;
        PyObject* s = PyUnicode_FromStringAndSize(p, e - p);
        if (!s) { Py_DECREF(t); return nullptr; }
        PyUnicode_InternInPlace(&s);
        PyTuple_SET_ITEM(t, i, s);
        p = *e ? e + 1 : e;
    }
    return t;
}

PyObject* pyc_rt_call_ex(PyObject* callable, PyObject* args, PyObject* kwargs) {
    pyc_warmup_dispatch(callable);
    PyObject* t = args;
    int own = 0;
    if (!t) {
        t = PyTuple_New(0);
        if (!t) return nullptr;
        own = 1;
    } else if (!PyTuple_Check(t)) {
        t = PySequence_Tuple(args);
        if (!t) return nullptr;
        own = 1;
    }
    PyObject* arg0 = nullptr;
    if (t && PyTuple_Check(t) && PyTuple_GET_SIZE(t) > 0)
        arg0 = PyTuple_GET_ITEM(t, 0);
    PyObject *reported, *ignored;
    int skip = 0;
    profile_call_target(callable, nullptr, 0, 0, &reported, &ignored, &skip);
    (void)ignored;
    int armed = pyc_rt_profile_ccall(callable, arg0);
    if (armed < 0) {
        if (own) Py_DECREF(t);
        return nullptr;
    }
    PyObject* r = PyObject_Call(callable, t, kwargs);
    // arg0 is borrowed from t. Finish the event before dropping the tuple.
    if (armed) r = finish_profiled_call(callable, arg0, r, skip);
    if (own) Py_DECREF(t);
    return r;
}

PyObject* pyc_rt_int_from_text(const char* digits) {
    return PyLong_FromString(digits, nullptr, 10);
}
PyObject* pyc_rt_str(const char* utf8, Py_ssize_t len) {
    PyObject* s = PyUnicode_DecodeUTF8(utf8, len, "surrogatepass");
    if (!s || len < 0) return s;
    // CPython interns a co_const whose text is ASCII [A-Za-z0-9_]*
    // (Objects/codeobject.c should_intern_string). The default and the
    // value of `return "str_value"` are that object, so intern identity
    // is observable. A space, a NUL, or a non-ASCII byte stays fresh.
    int intern = 1;
    for (Py_ssize_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(utf8[i]);
        if (c >= 0x80 || (!Py_ISALNUM(c) && c != '_')) { intern = 0; break; }
    }
    if (intern) PyUnicode_InternInPlace(&s);
    return s;
}
PyObject* pyc_rt_bytes(const char* data, Py_ssize_t len) {
    return PyBytes_FromStringAndSize(data, len);
}

}  // extern "C"

extern "C" PyObject* pyc_rt_none(void) { Py_RETURN_NONE; }
// `...` is a singleton like None, not a value to materialise.
// No Py_RETURN_ELLIPSIS macro exists -- that family covers None/True/False
// and stops there, so the reference is taken explicitly.
extern "C" PyObject* pyc_rt_ellipsis(void) { return Py_NewRef(Py_Ellipsis); }

// Resolve the metaclass for `class C(bases, metaclass=M, **kwds)`.
//
// An explicit `metaclass=` wins and is REMOVED from kwds, because it is
// consumed by class creation and must not be forwarded to the metaclass call
// or to __init_subclass__. Otherwise the most derived among the bases' types,
// which is what type.__call__ requires: using `type` unconditionally breaks
// any class whose base has a custom metaclass (ABCMeta, enum.EnumMeta), and
// does so with a confusing error far from the cause.
//
// The winner must then be a subclass of every candidate. CPython raises
// "metaclass conflict" for that, and so does this, rather than producing a
// class whose type is silently wrong.
extern "C" PyObject* pyc_rt_expand_bases(PyObject* bases) {
    if (!bases || !PyTuple_Check(bases)) {
        PyErr_SetString(PyExc_TypeError, "bases must be a tuple");
        return nullptr;
    }
    Py_ssize_t n = PyTuple_GET_SIZE(bases);
    PyObject* acc = nullptr;
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject* base = PyTuple_GET_ITEM(bases, i);
        if (PyType_Check(base)) {
            if (acc && PyList_Append(acc, base) < 0) goto fail;
            continue;
        }
        PyObject* meth = nullptr;
        if (PyObject_GetOptionalAttrString(base, "__mro_entries__", &meth) < 0)
            goto fail;
        if (!meth) {
            if (acc && PyList_Append(acc, base) < 0) goto fail;
            continue;
        }
        PyObject* repl = PyObject_CallOneArg(meth, bases);
        Py_DECREF(meth);
        if (!repl) goto fail;
        if (!PyTuple_Check(repl)) {
            PyErr_SetString(PyExc_TypeError, "__mro_entries__ must return a tuple");
            Py_DECREF(repl);
            goto fail;
        }
        if (!acc) {
            acc = PyList_New(0);
            if (!acc) { Py_DECREF(repl); return nullptr; }
            for (Py_ssize_t j = 0; j < i; ++j) {
                if (PyList_Append(acc, PyTuple_GET_ITEM(bases, j)) < 0) {
                    Py_DECREF(repl); goto fail;
                }
            }
        }
        Py_ssize_t rn = PyTuple_GET_SIZE(repl);
        for (Py_ssize_t j = 0; j < rn; ++j) {
            if (PyList_Append(acc, PyTuple_GET_ITEM(repl, j)) < 0) {
                Py_DECREF(repl); goto fail;
            }
        }
        Py_DECREF(repl);
    }
    if (!acc) { Py_INCREF(bases); return bases; }
    {
        PyObject* out = PyList_AsTuple(acc);
        Py_DECREF(acc);
        return out;
    }
fail:
    Py_XDECREF(acc);
    return nullptr;
}

// `class C[T]:` is `class C(Generic[T])` with T in __type_params__. CPython
// appends Generic[*type_params] to the original bases (Unpack wrapping a
// TypeVarTuple) so __mro_entries__ yields Generic and C[int] is a GenericAlias.
extern "C" PyObject* pyc_rt_pep695_orig_bases(PyObject* orig, PyObject* type_params) {
    if (!orig || !PyTuple_Check(orig) || !type_params || !PyTuple_Check(type_params)) {
        PyErr_SetString(PyExc_TypeError, "PEP 695 bases require tuples");
        return nullptr;
    }
    Py_ssize_t pn = PyTuple_GET_SIZE(type_params);
    if (pn == 0) {
        Py_INCREF(orig);
        return orig;
    }
    PyObject* typing = PyImport_ImportModule("typing");
    if (!typing) return nullptr;
    PyObject* generic = PyObject_GetAttrString(typing, "Generic");
    PyObject* unpack = PyObject_GetAttrString(typing, "Unpack");
    PyObject* tvt = PyObject_GetAttrString(typing, "TypeVarTuple");
    Py_DECREF(typing);
    if (!generic || !unpack || !tvt) {
        Py_XDECREF(generic); Py_XDECREF(unpack); Py_XDECREF(tvt);
        return nullptr;
    }
    PyObject* items = PyTuple_New(pn);
    if (!items) {
        Py_DECREF(generic); Py_DECREF(unpack); Py_DECREF(tvt);
        return nullptr;
    }
    for (Py_ssize_t i = 0; i < pn; ++i) {
        PyObject* p = PyTuple_GET_ITEM(type_params, i);
        int is_tvt = PyObject_IsInstance(p, tvt);
        if (is_tvt < 0) {
            Py_DECREF(items); Py_DECREF(generic); Py_DECREF(unpack); Py_DECREF(tvt);
            return nullptr;
        }
        PyObject* item;
        if (is_tvt) {
            item = PyObject_GetItem(unpack, p);
            if (!item) {
                Py_DECREF(items); Py_DECREF(generic); Py_DECREF(unpack); Py_DECREF(tvt);
                return nullptr;
            }
        } else {
            item = Py_NewRef(p);
        }
        PyTuple_SET_ITEM(items, i, item);
    }
    Py_DECREF(tvt);
    Py_DECREF(unpack);
    PyObject* key = pn == 1 ? PyTuple_GET_ITEM(items, 0) : items;
    PyObject* ga = PyObject_GetItem(generic, key);
    Py_DECREF(generic);
    Py_DECREF(items);
    if (!ga) return nullptr;
    Py_ssize_t n = PyTuple_GET_SIZE(orig);
    PyObject* out = PyTuple_New(n + 1);
    if (!out) { Py_DECREF(ga); return nullptr; }
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject* b = PyTuple_GET_ITEM(orig, i);
        Py_INCREF(b);
        PyTuple_SET_ITEM(out, i, b);
    }
    PyTuple_SET_ITEM(out, n, ga);
    return out;
}

extern "C" PyObject* pyc_rt_ns_or(PyObject* ns, PyObject* name, PyObject* fallback) {
    if (!ns || !name || !fallback) { PyErr_BadInternalCall(); return nullptr; }
    PyObject* v = PyObject_GetItem(ns, name);
    if (v) return v;
    if (!PyErr_Occurred()) return Py_NewRef(fallback);
    if (PyErr_ExceptionMatches(PyExc_KeyError)
        || PyErr_ExceptionMatches(PyExc_AttributeError)) {
        PyErr_Clear();
        return Py_NewRef(fallback);
    }
    return nullptr;
}

extern "C" int pyc_rt_set_orig_bases(PyObject* ns, PyObject* orig,
                                     PyObject* expanded) {
    if (!ns || orig == expanded) return 0;
    PyObject* key = PyUnicode_InternFromString("__orig_bases__");
    if (!key) return -1;
    int r = PyObject_SetItem(ns, key, orig);
    Py_DECREF(key);
    return r;
}

extern "C" PyObject* pyc_rt_class_meta(PyObject* bases, PyObject* kwds) {
    PyObject* meta = nullptr;
    if (kwds) {
        PyObject* explicit_meta = nullptr;
        if (PyDict_GetItemStringRef(kwds, "metaclass", &explicit_meta) < 0)
            return nullptr;
        if (explicit_meta) {
            if (PyDict_DelItemString(kwds, "metaclass") < 0) {
                Py_DECREF(explicit_meta);
                return nullptr;
            }
            meta = explicit_meta;                        // owned
        }
    }
    Py_ssize_t n = (bases && PyTuple_Check(bases)) ? PyTuple_GET_SIZE(bases) : 0;
    if (!meta) {
        if (n == 0)
            meta = Py_NewRef(reinterpret_cast<PyObject*>(&PyType_Type));
        else {
            PyObject* b0 = PyTuple_GET_ITEM(bases, 0);
            meta = Py_NewRef(reinterpret_cast<PyObject*>(Py_TYPE(b0)));
        }
    }

    // An explicit metaclass that is not a type at all is legal: CPython calls
    // it directly and skips the derivation entirely.
    if (!PyType_Check(meta)) return meta;
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject* b = PyTuple_GET_ITEM(bases, i);        // borrowed
        PyObject* bt = reinterpret_cast<PyObject*>(Py_TYPE(b));
        int sub = PyObject_IsSubclass(bt, meta);
        if (sub < 0) { Py_DECREF(meta); return nullptr; }
        if (sub) { Py_INCREF(bt); Py_DECREF(meta); meta = bt; continue; }
        int rev = PyObject_IsSubclass(meta, bt);
        if (rev < 0) { Py_DECREF(meta); return nullptr; }
        if (!rev) {
            Py_DECREF(meta);
            PyErr_SetString(PyExc_TypeError,
                "metaclass conflict: the metaclass of a derived class must be "
                "a (non-strict) subclass of the metaclasses of all its bases");
            return nullptr;
        }
    }
    return meta;
}

// meta.__prepare__(name, bases, **kwds), or a plain dict when the metaclass
// does not define it.
//
// This is not optional sugar. enum.EnumMeta.__prepare__ returns an _EnumDict
// that records member order and rejects duplicates; building an enum in a
// plain dict instead produces a class that is wrong rather than one that
// fails, which is the outcome I1 exists to prevent.
extern "C" PyObject* pyc_rt_class_prepare(PyObject* meta, PyObject* name,
                                          PyObject* bases, PyObject* kwds) {
    PyObject* prep = nullptr;
    if (PyObject_GetOptionalAttrString(meta, "__prepare__", &prep) < 0)
        return nullptr;
    if (!prep) return PyDict_New();

    PyObject* args = PyTuple_Pack(2, name, bases);
    if (!args) { Py_DECREF(prep); return nullptr; }
    PyObject* ns = PyObject_Call(prep, args, kwds);
    Py_DECREF(args);
    Py_DECREF(prep);
    if (!ns) return nullptr;
    // CPython requires a mapping here and says so plainly.
    if (!PyMapping_Check(ns)) {
        PyErr_Format(PyExc_TypeError,
                     "%.200s.__prepare__() must return a mapping, not %.200s",
                     PyType_Check(meta) ? ((PyTypeObject*)meta)->tp_name : "<metaclass>",
                     Py_TYPE(ns)->tp_name);
        Py_DECREF(ns);
        return nullptr;
    }
    return ns;
}

// type.__new__ wraps three names when it finds a plain function under them:
// __new__ becomes a staticmethod, __init_subclass__ and __class_getitem__
// become classmethods. It tests PyFunction_Check. Compiled callables are
// real PyFunction objects, so this matches CPython's own wrap.
static int wrap_class_attr(PyObject* ns, const char* name, PyTypeObject* kind) {
    PyObject* key = PyUnicode_FromString(name);
    if (!key) return -1;
    PyObject* fn = nullptr;
    int rc = PyMapping_GetOptionalItem(ns, key, &fn);
    if (rc < 0 || !fn) { Py_DECREF(key); return rc < 0 ? -1 : 0; }
    if (!PyFunction_Check(fn)) {
        Py_DECREF(fn); Py_DECREF(key); return 0;
    }
    PyObject* wrapped = PyObject_CallOneArg(reinterpret_cast<PyObject*>(kind), fn);
    Py_DECREF(fn);
    if (!wrapped) { Py_DECREF(key); return -1; }
    int set = PyObject_SetItem(ns, key, wrapped);
    Py_DECREF(wrapped);
    Py_DECREF(key);
    return set;
}

extern "C" PyObject* pyc_rt_build_class(const char* name, PyObject* bases,
                                        PyObject* ns, PyObject* meta,
                                        PyObject* kwds) {
    if (wrap_class_attr(ns, "__new__", &PyStaticMethod_Type) < 0) return nullptr;
    if (wrap_class_attr(ns, "__init_subclass__", &PyClassMethod_Type) < 0) return nullptr;
    if (wrap_class_attr(ns, "__class_getitem__", &PyClassMethod_Type) < 0) return nullptr;
    // CPython's compiler emits `__module__ = __name__` into every class body,
    // so the namespace reaches the metaclass already carrying it. pyc did not,
    // so no compiled class had __module__ at all -- and unittest reads
    // cls.__module__ during discovery, which is why 55 Lib/test files died with
    // `AttributeError: __module__` before running a single test.
    //
    // Set it here rather than in the lowerer: it belongs to every class
    // regardless of how the body was lowered, and one site cannot drift from
    // another. Only when absent, so an explicit `__module__ = ...` in the body
    // still wins, as it does in CPython.
    PyObject* modkey = PyUnicode_InternFromString("__module__");
    if (!modkey) return nullptr;
    int has_mod = PyMapping_HasKey(ns, modkey);
    if (has_mod < 0) { Py_DECREF(modkey); return nullptr; }
    if (has_mod == 0) {
        PyObject* g = globals_dict();                       // borrowed
        PyObject* modname = g ? PyDict_GetItemString(g, "__name__") : nullptr;
        if (modname && PyDict_SetItem(ns, modkey, modname) < 0) {
            Py_DECREF(modkey);
            return nullptr;
        }
    }
    Py_DECREF(modkey);

    PyObject* nm = PyUnicode_FromString(name);
    if (!nm) return nullptr;
    PyObject* args = PyTuple_Pack(3, nm, bases, ns);
    Py_DECREF(nm);
    if (!args) return nullptr;
    // kwds carries whatever the class statement wrote besides metaclass, and
    // reaches both the metaclass and __init_subclass__ -- which is how
    // `class C(Base, boundary=STRICT)` and `class C(Base, x=1)` work at all.
    PyObject* cls = PyObject_Call(meta, args, kwds);
    Py_DECREF(args);
    return cls;
}

// `raise X from Y`.
//
// Measured against 3.14.7, and every line below is one of those observations:
//
//   raise T from v          __cause__ = v,      __suppress_context__ = True
//   raise T from ValueError __cause__ = ValueError()  -- the CLASS is called
//   raise T from None       __cause__ = None,   __suppress_context__ = True
//   raise T                 __cause__ = None,   __suppress_context__ = False
//   raise T from 42         TypeError: exception causes must derive from
//                           BaseException
//
// The `from None` row is the one worth stating twice: it does not merely leave
// __cause__ unset, it SUPPRESSES the implicit context, which is the entire
// point of writing it. __context__ itself is still recorded in every case;
// only its display is suppressed.
//
// The cause is validated BEFORE the exception is raised, so a bad cause
// produces the TypeError instead of the requested exception, as CPython does.
extern "C" int pyc_rt_raise_from(PyObject* exc, PyObject* cause) {
    PyObject* c = nullptr;                      // owned, or null for None
    if (cause == Py_None) {
        c = nullptr;
    } else if (PyExceptionClass_Check(cause)) {
        c = PyObject_CallNoArgs(cause);
        if (!c) return -1;
        if (!PyExceptionInstance_Check(c)) {
            PyErr_Format(PyExc_TypeError,
                         "calling %R should have returned an instance of "
                         "BaseException, not %R",
                         cause, Py_TYPE(c));
            Py_DECREF(c);
            return -1;
        }
    } else if (PyExceptionInstance_Check(cause)) {
        c = Py_NewRef(cause);
    } else {
        PyErr_SetString(PyExc_TypeError,
                        "exception causes must derive from BaseException");
        return -1;
    }

    if (pyc_rt_raise(exc) == 0) {               // never happens: it returns -1
        Py_XDECREF(c);
        return -1;
    }
    // Take the exception back so the cause can be attached to the NORMALISED
    // object -- `raise ValueError from e` raises a class, and only after
    // normalisation is there an instance to attach to.
    PyObject* raised = PyErr_GetRaisedException();
    if (!raised) { Py_XDECREF(c); return -1; }
    PyException_SetCause(raised, c);            // steals c; sets suppress_context
    PyErr_SetRaisedException(raised);           // steals raised
    return -1;
}

extern "C" int pyc_rt_raise(PyObject* exc) {
    // `raise E` and `raise E(...)` are both legal: a class is instantiated by
    // PyErr_SetObject, an instance is raised as-is. Anything else is the
    // TypeError CPython gives, rather than a confusing failure later.
    if (PyExceptionClass_Check(exc)) {
        PyErr_SetObject(exc, nullptr);
    } else if (PyExceptionInstance_Check(exc)) {
        PyErr_SetObject(PyExceptionInstance_Class(exc), exc);
    } else {
        PyErr_SetString(PyExc_TypeError,
                        "exceptions must derive from BaseException");
    }
    return -1;
}

// CPython 3.14 includes the actual count; older versions did not. The
// wording is observable, and the differential harness flagged the omission
// as a P0 -- nothing else would have caught it.
static void unpack_arity_error(Py_ssize_t n, Py_ssize_t got) {
    if (got < n)
        PyErr_Format(PyExc_ValueError,
                     "not enough values to unpack (expected %zd, got %zd)", n, got);
    else
        PyErr_Format(PyExc_ValueError,
                     "too many values to unpack (expected %zd, got %zd)", n, got);
}

extern "C" PyObject* pyc_rt_unpack_seq(PyObject* value, PyObject* seq, Py_ssize_t n) {
    if (!seq) {
        if (PyErr_ExceptionMatches(PyExc_TypeError)) {
            PyErr_Clear();
            PyErr_Format(PyExc_TypeError, "cannot unpack non-iterable %s object",
                         Py_TYPE(value)->tp_name);
        }
        return nullptr;
    }
    // PySequence_Tuple returns an exact tuple, so GET_SIZE is safe.
    Py_ssize_t got = PyTuple_GET_SIZE(seq);
    if (got != n) {
        unpack_arity_error(n, got);
        Py_DECREF(seq);
        return nullptr;
    }
    return seq;
}

extern "C" PyObject* pyc_rt_unpack(PyObject* value, Py_ssize_t n) {
    return pyc_rt_unpack_seq(value, PySequence_Tuple(value), n);
}

extern "C" int pyc_rt_unpack_exact(PyObject* value, Py_ssize_t n, PyObject** out) {
    // CheckExact, not Check: a subclass must keep its __iter__. Null is a
    // miss so the sequence path can raise, and so Py_TYPE is not applied
    // to a null. Size is checked before any incref, so a mismatch leaves
    // `out` untouched and allocates nothing.
    if (!value) return 0;
    if (PyList_CheckExact(value)) {
        Py_ssize_t got = PyList_GET_SIZE(value);
        if (got != n) {
            unpack_arity_error(n, got);
            return -1;
        }
        if (n > 0 && !out) {
            PyErr_SetString(PyExc_SystemError, "pyc_rt_unpack_exact: null buffer");
            return -1;
        }
        for (Py_ssize_t i = 0; i < n; ++i)
            out[i] = Py_NewRef(PyList_GET_ITEM(value, i));
        return 1;
    }
    if (PyTuple_CheckExact(value)) {
        Py_ssize_t got = PyTuple_GET_SIZE(value);
        if (got != n) {
            unpack_arity_error(n, got);
            return -1;
        }
        if (n > 0 && !out) {
            PyErr_SetString(PyExc_SystemError, "pyc_rt_unpack_exact: null buffer");
            return -1;
        }
        for (Py_ssize_t i = 0; i < n; ++i)
            out[i] = Py_NewRef(PyTuple_GET_ITEM(value, i));
        return 1;
    }
    return 0;
}

extern "C" PyObject* pyc_rt_bind_method(PyObject* v) {
    // A pyc function is now a descriptor in its own right, so there is nothing
    // to wrap: binding happens on attribute access, for methods defined in the
    // class body and for functions assigned to the class afterwards alike.
    Py_XINCREF(v);
    return v;
}

namespace {
PyObject* mro_lookup(PyObject* mgr, PyObject* name) {
    if (!name) return nullptr;
    PyTypeObject* tp = Py_TYPE(mgr);
    PyObject* mro = tp->tp_mro;
    if (!mro || !PyTuple_Check(mro)) return nullptr;
    Py_ssize_t n = PyTuple_GET_SIZE(mro);
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject* base = PyTuple_GET_ITEM(mro, i);
        if (!PyType_Check(base)) continue;
        PyObject* dict = reinterpret_cast<PyTypeObject*>(base)->tp_dict;
        if (!dict) continue;
        PyObject* v = nullptr;
        if (PyDict_GetItemRef(dict, name, &v) < 0) return nullptr;
        if (v) return v;
    }
    return nullptr;
}

PyObject* type_lookup(PyObject* mgr, PyObject* name, const char* cname) {
    PyObject* f = mro_lookup(mgr, name);
    if (f) return f;
    if (PyErr_Occurred()) return nullptr;
    // C types often keep __enter__/__exit__ in tp_methods, not tp_dict.
    if (name) {
        int r = PyObject_GetOptionalAttr(reinterpret_cast<PyObject*>(Py_TYPE(mgr)),
                                         name, &f);
        if (r < 0) return nullptr;
        if (r > 0) return f;
    }
    PyObject* ae = mro_lookup(mgr, g_id_aenter);
    PyObject* ax = mro_lookup(mgr, g_id_aexit);
    const bool async_cm = ae && ax;
    Py_XDECREF(ae);
    Py_XDECREF(ax);
    if (async_cm) {
        PyErr_Format(PyExc_TypeError,
                     "'%s' object does not support the context manager protocol "
                     "(missed %s method) but it supports the asynchronous "
                     "context manager protocol. Did you mean to use 'async with'?",
                     Py_TYPE(mgr)->tp_name, cname);
    } else {
        PyErr_Format(PyExc_TypeError,
                     "'%s' object does not support the context manager protocol "
                     "(missed %s method)",
                     Py_TYPE(mgr)->tp_name, cname);
    }
    return nullptr;
}

PyObject* call_unbound(PyObject* f, PyObject* self, PyObject* const* extra,
                       Py_ssize_t nextra) {
    PyObject* stack[4];
    stack[0] = self;
    for (Py_ssize_t i = 0; i < nextra; ++i) stack[1 + i] = extra[i];
    return PyObject_Vectorcall(f, stack, 1 + nextra, nullptr);
}
}  // namespace

extern "C" PyObject* pyc_rt_cm_exit(PyObject* mgr) {
    return type_lookup(mgr, g_id_exit, "__exit__");
}

extern "C" PyObject* pyc_rt_cm_enter(PyObject* mgr) {
    PyObject* f = type_lookup(mgr, g_id_enter, "__enter__");
    if (!f) return nullptr;
    PyObject* r = call_unbound(f, mgr, nullptr, 0);
    Py_DECREF(f);
    return r;
}

extern "C" int pyc_rt_exit_normal(PyObject* exitf, PyObject* mgr) {
    PyObject* extra[3] = {Py_None, Py_None, Py_None};
    PyObject* r = call_unbound(exitf, mgr, extra, 3);
    if (!r) return -1;
    Py_DECREF(r);
    return 0;
}

extern "C" int pyc_rt_exit_exc(PyObject* exitf, PyObject* mgr,
                               std::int64_t line) {
    PyObject* exc = PyErr_GetRaisedException();          // clears the indicator
    if (!exc) return 0;
    PyObject* prev_handled = PyErr_GetHandledException();
    PyErr_SetHandledException(exc);
    // CPython fires the `with` line when the exception unwinds into __exit__:
    // the exception is already OUT of the raised state (taken above, held as
    // the handled one), so the line event may fire, and the __exit__ call is
    // attributed to the with line. The fire must happen here -- after the
    // take, before the call -- because a LINE event never fires while an
    // exception is still set (maybe_line_trace's CPython invariant), and the
    // compiler cannot place an instruction between the two. -2 means the
    // line-event callback raised: its exception propagates and the with's
    // exception is dropped, exactly as the error paths below treat a raising
    // __exit__. A debugger redirect (>0) rewrites instr_ptr and takes effect
    // at the next location update.
    if (line > 0 && pyc_rt_fire_line((int)line) == -2) {
        PyObject* raised = PyErr_GetRaisedException();
        if (raised && raised != exc) Py_DECREF(exc);
        else if (!raised) PyErr_SetRaisedException(exc);
        PyErr_SetHandledException(prev_handled);
        Py_XDECREF(prev_handled);
        return -1;
    }
    PyObject* type = reinterpret_cast<PyObject*>(Py_TYPE(exc));
    PyObject* tb = PyException_GetTraceback(exc);
    PyObject* extra[3] = {type, exc, tb ? tb : Py_None};
    PyObject* r = call_unbound(exitf, mgr, extra, 3);
    Py_XDECREF(tb);
    PyErr_SetHandledException(prev_handled);
    Py_XDECREF(prev_handled);
    if (!r) {
        PyObject* raised = PyErr_GetRaisedException();
        if (raised && raised != exc) Py_DECREF(exc);
        else if (!raised) raised = exc;
        PyErr_SetRaisedException(raised);
        return -1;
    }
    int suppress = PyObject_IsTrue(r);
    Py_DECREF(r);
    if (suppress < 0) {
        PyObject* raised = PyErr_GetRaisedException();
        if (raised && raised != exc) Py_DECREF(exc);
        else if (!raised) raised = exc;
        PyErr_SetRaisedException(raised);
        return -1;
    }
    if (suppress) { Py_DECREF(exc); return 1; }
    PyErr_SetRaisedException(exc);
    return 0;
}

extern "C" int pyc_rt_extend(PyObject* list, PyObject* iterable) {
    PyObject* it = PyObject_GetIter(iterable);
    if (!it) return -1;
    for (;;) {
        PyObject* item = PyIter_Next(it);
        if (!item) break;
        int r = PyList_Append(list, item);
        Py_DECREF(item);
        if (r < 0) { Py_DECREF(it); return -1; }
    }
    Py_DECREF(it);
    return PyErr_Occurred() ? -1 : 0;
}

extern "C" PyObject* pyc_rt_unpack_ex(PyObject* value, Py_ssize_t nbefore,
                                      Py_ssize_t nafter) {
    PyObject* all = PySequence_Tuple(value);
    if (!all) return nullptr;
    Py_ssize_t n = PyTuple_GET_SIZE(all);
    if (n < nbefore + nafter) {
        PyErr_Format(PyExc_ValueError,
                     "not enough values to unpack (expected at least %zd, got %zd)",
                     nbefore + nafter, n);
        Py_DECREF(all);
        return nullptr;
    }
    PyObject* out = PyTuple_New(nbefore + 1 + nafter);
    if (!out) { Py_DECREF(all); return nullptr; }
    for (Py_ssize_t i = 0; i < nbefore; ++i) {
        PyObject* v = PyTuple_GET_ITEM(all, i);
        Py_INCREF(v);
        PyTuple_SET_ITEM(out, i, v);
    }
    PyObject* mid = PyList_New(0);
    if (!mid) { Py_DECREF(all); Py_DECREF(out); return nullptr; }
    for (Py_ssize_t i = nbefore; i < n - nafter; ++i) {
        if (PyList_Append(mid, PyTuple_GET_ITEM(all, i)) < 0) {
            Py_DECREF(mid); Py_DECREF(all); Py_DECREF(out); return nullptr;
        }
    }
    PyTuple_SET_ITEM(out, nbefore, mid);            // steals mid
    for (Py_ssize_t i = 0; i < nafter; ++i) {
        PyObject* v = PyTuple_GET_ITEM(all, n - nafter + i);
        Py_INCREF(v);
        PyTuple_SET_ITEM(out, nbefore + 1 + i, v);
    }
    Py_DECREF(all);
    return out;
}

// Zero-argument super() that could not be resolved at compile time. CPython
// raises at RUN time here, with a message that depends on why: a frame with no
// arguments at all has nothing to bind, while one with arguments but no class
// cell was simply not compiled inside a class body.
// A generator expression (rebuild/GENERATORS.md). The code object was
// compiled by CPython at BUILD time and marshalled into the binary; pyc
// supplies the closure cells and the outer iterator, and the linked
// interpreter runs the body. The result is a real generator -- same type,
// same laziness, same send/throw/close -- because it IS one.
extern "C" PyObject* pyc_rt_make_genexp(const char* blob, Py_ssize_t len,
                                        PyObject** cache, PyObject* closure,
                                        PyObject* iterator) {
    if (!*cache) {
        // Unmarshalled once per call site, not once per evaluation: a genexp
        // inside a loop would otherwise re-read the code object every time.
        *cache = PyMarshal_ReadObjectFromString(const_cast<char*>(blob), len);
        if (!*cache) return nullptr;
    }
    PyObject* g = globals_dict();
    if (!g) return nullptr;
    PyObject* fn = PyFunction_New(*cache, g);
    if (!fn) return nullptr;
    if (closure && closure != Py_None
        && PyFunction_SetClosure(fn, closure) < 0) { Py_DECREF(fn); return nullptr; }
    PyObject* gen = PyObject_CallOneArg(fn, iterator);
    Py_DECREF(fn);
    return gen;
}

// Append one traceback entry for a compiled function.
//
// pyc compiles Python functions to native functions, so there are no Python
// frames and a propagating exception carried no location at all: an uncaught
// error in a deployed binary printed its type and message and nothing else.
// A synthetic code object plus a frame over it gives PyTraceBack_Here
// something to record, which is the technique Cython uses for the same reason.
//
// Frames are appended INNERMOST FIRST, as the exception unwinds, which is the
// order PyTraceBack_Here expects.
//
// The caret markers CPython draws under the failing expression are NOT
// reproduced: they come from co_positions() indexed by an instruction offset,
// and a frame with no bytecode has no meaningful offset. File, line, function
// and the source text are exact; the carets are not attempted rather than
// approximated.
//
// Cost is paid only on the error path. The code object is cached per call
// site so a raise inside a loop does not rebuild it.
extern "C" void pyc_rt_add_traceback(PyObject** cache, const char* file,
                                     const char* func, int line) {
    (void)cache; (void)file; (void)func; (void)line;
    pyc_rt_traceback_here();
}

extern "C" int pyc_rt_tuple_maybe_untrack(PyObject* t) {
    if (!t || !PyTuple_CheckExact(t)) return 0;
    if (!PyObject_GC_IsTracked(t)) return 0;
    Py_ssize_t n = PyTuple_GET_SIZE(t);
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject* x = PyTuple_GET_ITEM(t, i);
        if (x && PyObject_GC_IsTracked(x)) return 0;
    }
    PyObject_GC_UnTrack(t);
    return 0;
}

// A generator FUNCTION. Same mechanism as a generator expression: the body was
// compiled by CPython at build time and is run by the linked interpreter.
// pyc supplies the closure cells and the DEFAULTS -- both are evaluated in the
// enclosing scope at def time, which is pyc's job and not the wrapper's.
extern "C" PyObject* pyc_rt_make_genfunc(const char* blob, Py_ssize_t len,
                                         PyObject** cache, PyObject* closure,
                                         PyObject* defaults, PyObject* kwdefaults) {
    if (!*cache) {
        *cache = PyMarshal_ReadObjectFromString(const_cast<char*>(blob), len);
        if (!*cache) return nullptr;
    }
    PyObject* g = globals_dict();
    if (!g) return nullptr;
    PyObject* fn = PyFunction_New(*cache, g);
    if (!fn) return nullptr;
    if (closure && closure != Py_None
        && PyFunction_SetClosure(fn, closure) < 0) { Py_DECREF(fn); return nullptr; }
    if (defaults && defaults != Py_None
        && PyFunction_SetDefaults(fn, defaults) < 0) { Py_DECREF(fn); return nullptr; }
    if (kwdefaults && kwdefaults != Py_None
        && PyFunction_SetKwDefaults(fn, kwdefaults) < 0) { Py_DECREF(fn); return nullptr; }
    return fn;
}

// --- structural pattern matching -------------------------------------------
//
// Three-way results, because "did not match" is not an error: these return
// Py_None for no-match, a tuple of the extracted values for a match, and NULL
// with an exception set for a real failure.

// A sequence pattern matches what CPython's MATCH_SEQUENCE matches: the type
// carries Py_TPFLAGS_SEQUENCE. That deliberately EXCLUDES str, bytes and
// bytearray -- `case [a, b]` must not match "ab" -- which a PySequence_Check
// test would get wrong, since that is true for str.
extern "C" PyObject* pyc_rt_match_sequence(PyObject* subj, Py_ssize_t nbefore,
                                           Py_ssize_t nafter, int has_star) {
    if (!PyType_HasFeature(Py_TYPE(subj), Py_TPFLAGS_SEQUENCE)) Py_RETURN_NONE;
    Py_ssize_t size = PySequence_Size(subj);
    if (size < 0) return nullptr;
    if (has_star) { if (size < nbefore + nafter) Py_RETURN_NONE; }
    else          { if (size != nbefore)         Py_RETURN_NONE; }

    Py_ssize_t out_n = nbefore + nafter + (has_star ? 1 : 0);
    PyObject* out = PyTuple_New(out_n);
    if (!out) return nullptr;
    Py_ssize_t k = 0;
    for (Py_ssize_t i = 0; i < nbefore; ++i) {
        PyObject* it = PySequence_GetItem(subj, i);
        if (!it) { Py_DECREF(out); return nullptr; }
        PyTuple_SET_ITEM(out, k++, it);                 // steals
    }
    if (has_star) {
        PyObject* mid = PySequence_GetSlice(subj, nbefore, size - nafter);
        if (!mid) { Py_DECREF(out); return nullptr; }
        // The star name binds a LIST, whatever the subject's own type is.
        PyObject* lst = PySequence_List(mid);
        Py_DECREF(mid);
        if (!lst) { Py_DECREF(out); return nullptr; }
        PyTuple_SET_ITEM(out, k++, lst);
    }
    for (Py_ssize_t i = 0; i < nafter; ++i) {
        PyObject* it = PySequence_GetItem(subj, size - nafter + i);
        if (!it) { Py_DECREF(out); return nullptr; }
        PyTuple_SET_ITEM(out, k++, it);
    }
    return out;
}

// A mapping pattern matches what MATCH_MAPPING matches: Py_TPFLAGS_MAPPING.
// A missing key is NOT an error -- it simply does not match -- so KeyError is
// caught here rather than propagated.
extern "C" PyObject* pyc_rt_match_mapping(PyObject* subj, PyObject* keys,
                                          int want_rest) {
    if (!PyType_HasFeature(Py_TYPE(subj), Py_TPFLAGS_MAPPING)) Py_RETURN_NONE;
    Py_ssize_t nk = PyTuple_Size(keys);
    if (nk < 0) return nullptr;
    PyObject* out = PyTuple_New(nk + (want_rest ? 1 : 0));
    if (!out) return nullptr;
    for (Py_ssize_t i = 0; i < nk; ++i) {
        PyObject* key = PyTuple_GET_ITEM(keys, i);          // borrowed
        PyObject* val = PyObject_GetItem(subj, key);
        if (!val) {
            if (PyErr_ExceptionMatches(PyExc_KeyError)) {
                PyErr_Clear();
                Py_DECREF(out);
                Py_RETURN_NONE;
            }
            Py_DECREF(out);
            return nullptr;
        }
        PyTuple_SET_ITEM(out, i, val);                      // steals
    }
    if (want_rest) {
        // **rest binds a dict of everything the pattern did not name.
        PyObject* rest = PyDict_New();
        if (!rest) { Py_DECREF(out); return nullptr; }
        PyObject* items = PyMapping_Items(subj);
        if (!items) { Py_DECREF(rest); Py_DECREF(out); return nullptr; }
        Py_ssize_t n = PyList_Size(items);
        for (Py_ssize_t i = 0; i < n; ++i) {
            PyObject* kv = PyList_GET_ITEM(items, i);        // borrowed
            PyObject* k = PyTuple_GET_ITEM(kv, 0);
            PyObject* v = PyTuple_GET_ITEM(kv, 1);
            int seen = 0;
            for (Py_ssize_t j = 0; j < nk && !seen; ++j) {
                int eq = PyObject_RichCompareBool(k, PyTuple_GET_ITEM(keys, j), Py_EQ);
                if (eq < 0) { Py_DECREF(items); Py_DECREF(rest); Py_DECREF(out); return nullptr; }
                seen = eq;
            }
            if (!seen && PyDict_SetItem(rest, k, v) < 0) {
                Py_DECREF(items); Py_DECREF(rest); Py_DECREF(out); return nullptr;
            }
        }
        Py_DECREF(items);
        PyTuple_SET_ITEM(out, nk, rest);                    // steals
    }
    return out;
}

// A class pattern: isinstance, then positional attributes named by
// __match_args__ and keyword attributes by name. A missing attribute does not
// match rather than raising, which is why AttributeError is caught here.
extern "C" PyObject* pyc_rt_match_class(PyObject* subj, PyObject* cls,
                                        int npos, PyObject* kwnames) {
    int ins = PyObject_IsInstance(subj, cls);
    if (ins < 0) return nullptr;
    if (!ins) Py_RETURN_NONE;

    Py_ssize_t nkw = kwnames ? PyTuple_Size(kwnames) : 0;
    if (nkw < 0) return nullptr;
    PyObject* out = PyTuple_New(npos + nkw);
    if (!out) return nullptr;

    if (npos > 0) {
        // int(x), str(x) and friends bind the SUBJECT itself rather than an
        // attribute. CPython marks those types with _Py_TPFLAGS_MATCH_SELF;
        // reading its flag is better than keeping a list of type names here
        // that would drift from the language.
        if (PyType_Check(cls)
            && PyType_HasFeature((PyTypeObject*)cls, _Py_TPFLAGS_MATCH_SELF)) {
            if (npos != 1) {
                PyErr_Format(PyExc_TypeError,
                             "%s() accepts 1 positional sub-pattern (%d given)",
                             ((PyTypeObject*)cls)->tp_name, npos);
                Py_DECREF(out);
                return nullptr;
            }
            Py_INCREF(subj);
            PyTuple_SET_ITEM(out, 0, subj);
        } else {
            PyObject* margs = PyObject_GetAttrString(cls, "__match_args__");
            if (!margs) {
                if (!PyErr_ExceptionMatches(PyExc_AttributeError)) { Py_DECREF(out); return nullptr; }
                PyErr_Clear();
                PyErr_Format(PyExc_TypeError,
                             "%s() accepts 0 positional sub-patterns (%d given)",
                             PyType_Check(cls) ? ((PyTypeObject*)cls)->tp_name : "?", npos);
                Py_DECREF(out);
                return nullptr;
            }
            if (!PyTuple_Check(margs)) {
                Py_DECREF(margs); Py_DECREF(out);
                PyErr_SetString(PyExc_TypeError, "__match_args__ must be a tuple");
                return nullptr;
            }
            if (PyTuple_Size(margs) < npos) {
                // CPython pluralises on the ACCEPTED count, not the given one:
                // "accepts 1 positional sub-pattern (2 given)". Measured, not
                // guessed -- the plural form here was the single difference the
                // match stress test found.
                PyErr_Format(PyExc_TypeError,
                             "%s() accepts %zd positional sub-pattern%s (%d given)",
                             PyType_Check(cls) ? ((PyTypeObject*)cls)->tp_name : "?",
                             PyTuple_Size(margs),
                             PyTuple_Size(margs) == 1 ? "" : "s", npos);
                Py_DECREF(margs); Py_DECREF(out);
                return nullptr;
            }
            for (int i = 0; i < npos; ++i) {
                PyObject* nm = PyTuple_GET_ITEM(margs, i);
                PyObject* v = PyObject_GetAttr(subj, nm);
                if (!v) {
                    if (PyErr_ExceptionMatches(PyExc_AttributeError)) {
                        PyErr_Clear(); Py_DECREF(margs); Py_DECREF(out); Py_RETURN_NONE;
                    }
                    Py_DECREF(margs); Py_DECREF(out); return nullptr;
                }
                PyTuple_SET_ITEM(out, i, v);
            }
            Py_DECREF(margs);
        }
    }
    for (Py_ssize_t i = 0; i < nkw; ++i) {
        PyObject* v = PyObject_GetAttr(subj, PyTuple_GET_ITEM(kwnames, i));
        if (!v) {
            if (PyErr_ExceptionMatches(PyExc_AttributeError)) {
                PyErr_Clear(); Py_DECREF(out); Py_RETURN_NONE;
            }
            Py_DECREF(out); return nullptr;
        }
        PyTuple_SET_ITEM(out, npos + i, v);
    }
    return out;
}

extern "C" int pyc_rt_super_fail(int has_args) {
    if (has_args && pyc_rt_frame_local_is_null(0) == 1) {
        PyErr_SetString(PyExc_RuntimeError, "super(): arg[0] deleted");
        return -1;
    }
    PyErr_SetString(PyExc_RuntimeError,
                    has_args ? "super(): __class__ cell not found"
                             : "super(): no arguments");
    return -1;
}

extern "C" PyObject* pyc_rt_call_super0(PyObject* fn, PyObject* klass,
                                        PyObject* self) {
    PyObject* b = PyEval_GetBuiltins();
    PyObject* builtin = b ? PyDict_GetItemString(b, "super") : nullptr;
    if (fn != builtin)
        return PyObject_CallNoArgs(fn);
    PyObject* args[2] = {klass, self};
    return PyObject_Vectorcall(fn, args, 2, nullptr);
}

extern "C" PyObject* pyc_rt_super_classcell(PyObject* cell) {
    if (!cell || !PyCell_Check(cell)) {
        PyErr_SetString(PyExc_RuntimeError, "super(): bad __class__ cell");
        return nullptr;
    }
    PyObject* v = PyCell_GET(cell);
    if (!v) {
        PyErr_SetString(PyExc_RuntimeError, "super(): empty __class__ cell");
        return nullptr;
    }
    Py_INCREF(v);
    return v;
}

extern "C" int pyc_rt_check_classcell(PyObject* cell, PyObject* cls,
                                      PyObject* name) {
    if (!cell || !PyCell_Check(cell) || !cls || !PyType_Check(cls)) return 0;
    PyObject* cell_cls = PyCell_GET(cell);
    if (cell_cls == cls) return 0;
    if (!cell_cls) {
        PyErr_Format(PyExc_RuntimeError,
                     "__class__ not set defining %R as %R. "
                     "Was __classcell__ propagated to type.__new__?",
                     name, cls);
    } else {
        PyErr_Format(PyExc_TypeError,
                     "__class__ set to %R defining %R as %R",
                     cell_cls, name, cls);
    }
    return -1;
}

extern "C" int pyc_rt_assert_fail(PyObject* msg) {
    if (!msg) {
        PyErr_SetNone(PyExc_AssertionError);
        return -1;
    }
    PyObject* e = PyObject_CallOneArg(PyExc_AssertionError, msg);
    if (!e) return -1;
    PyErr_SetRaisedException(e);
    return -1;
}

// CPython 3.14 DELETE_NAME deletes from the class namespace only. Any
// failure from the mapping, including a missing key, becomes
// "name '…' is not defined" with the previous exception cleared. A global
// of the same spelling is not touched.
extern "C" int pyc_rt_del_classname(PyObject* ns, PyObject* name) {
    if (!ns || !name) { PyErr_BadInternalCall(); return -1; }
    if (PyObject_DelItem(ns, name) == 0) return 0;
    PyErr_Clear();
    raise_name_not_defined(name);
    return -1;
}

extern "C" int pyc_rt_del_global(const char* name) {
    PyObject* g = globals_dict();
    if (!g) return -1;
    if (PyDict_DelItemString(g, name) < 0) {
        // CPython reports a missing global as NameError, not KeyError.
        PyErr_Clear();
        PyObject* key = PyUnicode_FromString(name);
        if (!key) return -1;
        raise_name_not_defined(key);
        Py_DECREF(key);
        return -1;
    }
    return 0;
}

extern "C" PyObject* pyc_rt_star_annotation(PyObject* v) {
    if (!v) { PyErr_BadInternalCall(); return nullptr; }
    PyObject* t = PySequence_Tuple(v);
    if (!t) return nullptr;
    if (PyTuple_GET_SIZE(t) != 1) {
        Py_DECREF(t);
        PyErr_SetString(PyExc_TypeError,
                        "starred annotation must unpack to one value");
        return nullptr;
    }
    PyObject* r = PyTuple_GET_ITEM(t, 0);
    Py_INCREF(r);
    Py_DECREF(t);
    return r;
}

extern "C" PyObject* pyc_rt_annotate_check_format(PyObject* format) {
    long f = PyLong_AsLong(format);
    if (f == -1 && PyErr_Occurred()) return nullptr;
    if (f > 2) {
        PyErr_SetNone(PyExc_NotImplementedError);
        return nullptr;
    }
    Py_RETURN_NONE;
}

extern "C" int pyc_rt_cell_set(PyObject* cell, PyObject* v, const char* name) {
    if (PyCell_Set(cell, v) < 0) return -1;
    if (tls_frame_locals && name && name[0]) {
        if (v) PyDict_SetItemString(tls_frame_locals, name, v);
        else if (PyDict_DelItemString(tls_frame_locals, name) < 0)
            PyErr_Clear();
    }
    return 0;
}

extern "C" PyObject* pyc_rt_cell_get(PyObject* cell, const char* name, int is_free) {
    PyObject* v = PyCell_Get(cell);
    if (!v && !PyErr_Occurred()) {
        const char* n = name ? name : "?";
        if (is_free)
            PyErr_Format(PyExc_NameError,
                         "cannot access free variable '%s' where it is not "
                         "associated with a value in enclosing scope", n);
        else
            PyErr_Format(PyExc_UnboundLocalError,
                         "cannot access local variable '%s' where it is not "
                         "associated with a value", n);
    }
    return v;
}

extern "C" int pyc_rt_reraise(void) {
    PyObject* exc = PyErr_GetHandledException();
    if (!exc) {
        PyErr_SetString(PyExc_RuntimeError, "No active exception to reraise");
        return -1;
    }
    PyErr_SetRaisedException(exc);        // steals exc
    return -1;
}

// `from X import a, b` is NOT `import X` followed by getattr.
//
// CPython compiles it to __import__(X, ..., fromlist=("a","b"), 0), and the
// FROMLIST is what makes the import machinery load X.a and X.b when they are
// submodules and bind them on X. Importing X alone leaves them unbound, so
// `from test import support` raised
//   AttributeError: module 'test' has no attribute 'support'
// -- 113 of 389 Lib/test files died on exactly this.
//
// names is a comma-separated list rather than a tuple so the lowering stays one
// call with two string constants; building the tuple is this function's job.
extern "C" PyObject* pyc_rt_import_from(PyObject* module, PyObject* names,
                                        int level) {
    const char* csv = PyUnicode_AsUTF8(names);
    if (!csv) return nullptr;
    PyObject* fromlist = PyList_New(0);
    if (!fromlist) return nullptr;
    const char* p = csv;
    while (*p) {
        const char* comma = std::strchr(p, ',');
        Py_ssize_t len = comma ? (comma - p) : (Py_ssize_t)std::strlen(p);
        PyObject* item = PyUnicode_FromStringAndSize(p, len);
        if (!item || PyList_Append(fromlist, item) < 0) {
            Py_XDECREF(item); Py_DECREF(fromlist); return nullptr;
        }
        Py_DECREF(item);
        if (!comma) break;
        p = comma + 1;
    }
    PyObject* globals = globals_dict();          // borrowed, may be null
    PyObject* mod = PyImport_ImportModuleLevelObject(
        module, globals, globals, fromlist, level);
    Py_DECREF(fromlist);
    return mod;                                  // new reference
}

// The attribute half of `from X import Y`. CPython's IMPORT_FROM tries getattr
// and, when that fails, falls back to sys.modules["X.Y"] -- which is what makes
// a partially-initialised circular import work. Reproduced here rather than
// left as a bare getattr.
extern "C" PyObject* pyc_rt_import_attr(PyObject* mod, PyObject* name) {
    PyObject* v = PyObject_GetAttr(mod, name);
    if (v) return v;
    if (!PyErr_ExceptionMatches(PyExc_AttributeError)) return nullptr;

    PyObject *t = nullptr, *ev = nullptr, *tb = nullptr;
    PyErr_Fetch(&t, &ev, &tb);                   // keep the original error
    PyObject* pkg = PyObject_GetAttrString(mod, "__name__");
    if (pkg && PyUnicode_Check(pkg)) {
        PyObject* full = PyUnicode_FromFormat("%U.%U", pkg, name);
        if (full) {
            PyObject* sysmods = PyImport_GetModuleDict();      // borrowed
            PyObject* sub = sysmods ? PyDict_GetItem(sysmods, full) : nullptr;
            if (sub) {
                Py_INCREF(sub);
                Py_XDECREF(pkg); Py_DECREF(full);
                Py_XDECREF(t); Py_XDECREF(ev); Py_XDECREF(tb);
                return sub;
            }
            Py_DECREF(full);
        }
    }
    Py_XDECREF(pkg);
    PyErr_Clear();                               // from the fallback probing
    PyErr_Restore(t, ev, tb);                    // restore the real AttributeError
    return nullptr;
}

extern "C" int pyc_rt_import_star(PyObject* mod) {
    // Honour __all__ when present; otherwise copy public names, which is what
    // `import *` means. Copying everything would drag in imported modules and
    // private helpers the author did not intend to export.
    PyObject* g = globals_dict();
    if (!g) return -1;
    PyObject* all = PyObject_GetAttrString(mod, "__all__");
    if (all) {
        PyObject* seq = PySequence_Fast(all, "__all__ must be a sequence");
        Py_DECREF(all);
        if (!seq) return -1;
        Py_ssize_t n = PySequence_Fast_GET_SIZE(seq);
        for (Py_ssize_t i = 0; i < n; ++i) {
            PyObject* nm = PySequence_Fast_GET_ITEM(seq, i);   // borrowed
            PyObject* v = PyObject_GetAttr(mod, nm);
            if (!v) { Py_DECREF(seq); return -1; }
            int r = PyDict_SetItem(g, nm, v);
            Py_DECREF(v);
            if (r < 0) { Py_DECREF(seq); return -1; }
        }
        Py_DECREF(seq);
        return 0;
    }
    PyErr_Clear();
    PyObject* d = PyObject_GetAttrString(mod, "__dict__");
    if (!d) return -1;
    PyObject *k, *v;
    Py_ssize_t pos = 0;
    while (PyDict_Next(d, &pos, &k, &v)) {
        const char* ks = PyUnicode_AsUTF8(k);
        if (!ks) { Py_DECREF(d); return -1; }
        if (ks[0] == '_') continue;
        if (PyDict_SetItem(g, k, v) < 0) { Py_DECREF(d); return -1; }
    }
    Py_DECREF(d);
    return 0;
}

extern "C" PyObject* pyc_rt_push_handled(PyObject* exc) {
    PyObject* prev = PyErr_GetHandledException();     // new ref or NULL
    Py_XINCREF(exc);
    PyErr_SetHandledException(exc);                   // steals
    // NULL would be indistinguishable from failure at the call site, so an
    // absent previous exception is reported as None.
    if (!prev) Py_RETURN_NONE;
    return prev;
}

extern "C" int pyc_rt_pop_handled(PyObject* prev) {
    PyObject* p = (prev == Py_None) ? nullptr : prev;
    Py_XINCREF(p);
    PyErr_SetHandledException(p);                     // steals
    return 0;
}

extern "C" int pyc_rt_set_handled(PyObject* exc) {
    Py_XINCREF(exc);
    PyErr_SetHandledException(exc);
    return 0;
}

// except*: split `exc` into (match, rest). Non-groups are wrapped when they
// match, so the handler always sees an ExceptionGroup (PEP 654).
static int except_star_type_ok(PyObject* type) {
    PyObject* b = PyEval_GetBuiltins();
    PyObject* eg = b ? PyDict_GetItemString(b, "ExceptionGroup") : nullptr;
    auto bad_eg = [eg](PyObject* t) {
        return eg && t == eg;
    };
    auto fail_eg = []() {
        PyErr_SetString(PyExc_TypeError,
            "catching ExceptionGroup with except* is not allowed. Use except instead.");
        return 0;
    };
    auto fail_cls = []() {
        PyErr_SetString(PyExc_TypeError,
            "catching classes that do not inherit from BaseException is not allowed");
        return 0;
    };
    if (PyTuple_Check(type)) {
        Py_ssize_t n = PyTuple_GET_SIZE(type);
        for (Py_ssize_t i = 0; i < n; i++) {
            PyObject* t = PyTuple_GET_ITEM(type, i);
            if (bad_eg(t)) return fail_eg();
            if (!PyExceptionClass_Check(t)) return fail_cls();
        }
        return 1;
    }
    if (bad_eg(type)) return fail_eg();
    if (!PyExceptionClass_Check(type)) return fail_cls();
    return 1;
}

extern "C" int pyc_rt_except_star_note(PyObject* contribs) {
    if (!contribs) { PyErr_BadInternalCall(); return -1; }
    PyObject* e = PyErr_GetRaisedException();
    if (!e) e = Py_NewRef(Py_None);
    int r = PyList_Append(contribs, e);
    Py_DECREF(e);
    return r;
}

extern "C" PyObject* pyc_rt_except_star_finish(PyObject* orig, PyObject* contribs,
                                               PyObject* rest) {
    if (!orig || !contribs) { PyErr_BadInternalCall(); return nullptr; }
    PyObject* tb = PyException_GetTraceback(orig);
    if (tb) Py_DECREF(tb);
    else {
        Py_INCREF(orig);
        PyErr_SetRaisedException(orig);
        pyc_rt_traceback_here();
        orig = PyErr_GetRaisedException();
        if (!orig) return nullptr;
    }
    if (rest && rest != Py_None) {
        if (PyList_Append(contribs, rest) < 0) return nullptr;
    }
    return PyUnstable_Exc_PrepReraiseStar(orig, contribs);
}

extern "C" PyObject* pyc_rt_except_star_split(PyObject* exc, PyObject* type) {
    if (!exc || !type) { PyErr_BadInternalCall(); return nullptr; }
    if (!except_star_type_ok(type)) return nullptr;
    PyObject* splitf = PyObject_GetAttrString(exc, "split");
    if (splitf) {
        PyObject* pair = PyObject_CallOneArg(splitf, type);
        Py_DECREF(splitf);
        if (!pair) return nullptr;
        if (!PyTuple_Check(pair)) {
            PyErr_Format(PyExc_TypeError,
                         "split must return a tuple, not %.200s",
                         Py_TYPE(pair)->tp_name);
            Py_DECREF(pair);
            return nullptr;
        }
        Py_ssize_t n = PyTuple_GET_SIZE(pair);
        if (n < 2) {
            PyErr_Format(PyExc_TypeError,
                         "split must return a 2-tuple, got tuple of size %zd", n);
            Py_DECREF(pair);
            return nullptr;
        }
        return pair;
    }
    PyErr_Clear();
    int m = PyErr_GivenExceptionMatches(exc, type);
    if (m < 0) return nullptr;
    PyObject* match;
    PyObject* rest;
    if (m) {
        PyObject* lst = PyList_New(1);
        if (!lst) return nullptr;
        Py_INCREF(exc);
        PyList_SET_ITEM(lst, 0, exc);
        PyObject* b = PyEval_GetBuiltins();
        PyObject* eg = b ? PyDict_GetItemString(b, "ExceptionGroup") : nullptr;
        match = eg ? PyObject_CallFunction(eg, "sO", "", lst) : nullptr;
        Py_DECREF(lst);
        if (!match) return nullptr;
        // CPython's naked wrap (_PyEval_ExceptionGroupMatch) gives the NEW
        // group a fresh traceback: one entry for the current frame at the
        // except* dispatch, while the sub-exception keeps its own tb. The
        // frame's instr_ptr is stamped at the handler span by the split
        // call (lowering passes the ExceptHandler loc), so the entry lands
        // where the oracle's does.
        PyFrameObject* fo = PyThreadState_GetFrame(PyThreadState_Get());
        if (fo) {
            PyObject* tb = _PyTraceBack_FromFrame(nullptr, fo);
            if (!tb) { Py_DECREF(fo); return nullptr; }
            if (PyException_SetTraceback(match, tb) < 0) {
                Py_DECREF(tb); Py_DECREF(fo); Py_DECREF(match);
                return nullptr;
            }
            Py_DECREF(tb);
            Py_DECREF(fo);
        }
        rest = Py_NewRef(Py_None);
    } else {
        match = Py_NewRef(Py_None);
        rest = Py_NewRef(exc);
    }
    PyObject* out = PyTuple_Pack(2, match, rest);
    Py_DECREF(match);
    Py_DECREF(rest);
    return out;
}

extern "C" PyObject* pyc_rt_newref(PyObject* o) {
    if (!o) { PyErr_BadInternalCall(); return nullptr; }
    return Py_NewRef(o);
}

extern "C" PyObject* pyc_rt_type_param(PyObject* kind, PyObject* name,
                                       PyObject* bound, PyObject* deflt) {
    if (!kind || !name) { PyErr_BadInternalCall(); return nullptr; }
    long k = PyLong_AsLong(kind);
    if (k < 0 && PyErr_Occurred()) return nullptr;
    PyObject* typing = PyImport_ImportModule("typing");
    if (!typing) return nullptr;
    const char* clsname = k == 1 ? "TypeVarTuple" : k == 2 ? "ParamSpec" : "TypeVar";
    PyObject* cls = PyObject_GetAttrString(typing, clsname);
    Py_DECREF(typing);
    if (!cls) return nullptr;
    PyObject* kw = PyDict_New();
    if (!kw) { Py_DECREF(cls); return nullptr; }
    if (k == 0 && PyDict_SetItemString(kw, "infer_variance", Py_True) < 0) {
        Py_DECREF(kw); Py_DECREF(cls); return nullptr;
    }
    if (deflt && deflt != Py_None) {
        if (PyDict_SetItemString(kw, "default", deflt) < 0) {
            Py_DECREF(kw); Py_DECREF(cls); return nullptr;
        }
    }
    PyObject* args;
    if (k == 0 && bound && bound != Py_None && PyTuple_Check(bound)) {
        PyObject* n = PyTuple_Pack(1, name);
        if (!n) { Py_DECREF(kw); Py_DECREF(cls); return nullptr; }
        args = PySequence_Concat(n, bound);
        Py_DECREF(n);
    } else {
        args = PyTuple_Pack(1, name);
        if (args && bound && bound != Py_None && k != 1) {
            if (PyDict_SetItemString(kw, "bound", bound) < 0) {
                Py_DECREF(args); Py_DECREF(kw); Py_DECREF(cls); return nullptr;
            }
        }
    }
    if (!args) { Py_DECREF(kw); Py_DECREF(cls); return nullptr; }
    PyObject* r = PyObject_Call(cls, args, kw);
    Py_DECREF(args); Py_DECREF(kw); Py_DECREF(cls);
    return r;
}

extern "C" int pyc_rt_del_if_same(PyObject* ns, PyObject* name, PyObject* tv) {
    if (!ns || !name || !tv) { PyErr_BadInternalCall(); return -1; }
    PyObject* cur = PyObject_GetItem(ns, name);
    if (!cur) { PyErr_Clear(); return 0; }
    int same = (cur == tv);
    Py_DECREF(cur);
    if (same && PyObject_DelItem(ns, name) < 0) return -1;
    return 0;
}

extern "C" PyObject* pyc_rt_type_alias(PyObject* name, PyObject* value,
                                       PyObject* params) {
    // A function value is CPython's compute_value thunk (INTRINSIC_TYPEALIAS).
    // The public TypeAliasType constructor stores value eagerly, which makes
    // `type T = dict[str, T]` a NameError and `type X = 1/0` raise at the
    // statement rather than on __value__.
    if (value && PyFunction_Check(value)) {
        typedef PyObject* (*intrinsic1)(PyThreadState*, PyObject*);
        struct intrinsic1_info { intrinsic1 func; const char* name; };
        extern const intrinsic1_info _PyIntrinsics_UnaryFunctions[];
        PyObject* args = PyTuple_Pack(3, name, params ? params : Py_None, value);
        if (!args) return nullptr;
        PyObject* r = _PyIntrinsics_UnaryFunctions[11].func(
            PyThreadState_Get(), args);
        Py_DECREF(args);
        return r;
    }
    PyObject* typing = PyImport_ImportModule("typing");
    if (!typing) return nullptr;
    PyObject* cls = PyObject_GetAttrString(typing, "TypeAliasType");
    Py_DECREF(typing);
    if (!cls) return nullptr;
    PyObject* args = PyTuple_Pack(2, name, value);
    if (!args) { Py_DECREF(cls); return nullptr; }
    PyObject* kw = nullptr;
    if (params && params != Py_None) {
        kw = PyDict_New();
        if (!kw || PyDict_SetItemString(kw, "type_params", params) < 0) {
            Py_XDECREF(kw); Py_DECREF(args); Py_DECREF(cls); return nullptr;
        }
    }
    PyObject* r = PyObject_Call(cls, args, kw);
    Py_XDECREF(kw);
    Py_DECREF(args);
    Py_DECREF(cls);
    return r;
}

extern "C" PyObject* pyc_rt_interpolation(PyObject* value, PyObject* expr,
                                          PyObject* conv, PyObject* spec) {
    PyObject* mod = PyImport_ImportModule("string.templatelib");
    if (!mod) return nullptr;
    PyObject* cls = PyObject_GetAttrString(mod, "Interpolation");
    Py_DECREF(mod);
    if (!cls) return nullptr;
    PyObject* args = PyTuple_Pack(4, value, expr, conv, spec);
    if (!args) { Py_DECREF(cls); return nullptr; }
    PyObject* r = PyObject_Call(cls, args, nullptr);
    Py_DECREF(args);
    Py_DECREF(cls);
    return r;
}

extern "C" PyObject* pyc_rt_template(PyObject* parts) {
    PyObject* mod = PyImport_ImportModule("string.templatelib");
    if (!mod) return nullptr;
    PyObject* cls = PyObject_GetAttrString(mod, "Template");
    Py_DECREF(mod);
    if (!cls) return nullptr;
    PyObject* args = PySequence_Tuple(parts);
    if (!args) { Py_DECREF(cls); return nullptr; }
    PyObject* r = PyObject_Call(cls, args, nullptr);
    Py_DECREF(args);
    Py_DECREF(cls);
    return r;
}
