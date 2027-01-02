#pragma once
// Runtime helpers the generated code calls (INTERFACES.md §4).
//
// These exist so codegen emits ONE call per IR instruction instead of
// open-coding namespace lookup or argument unpacking in LLVM IR. Anything
// with a decision in it lives here, in C++, where it can be read and tested;
// the emitted IR stays a mechanical translation of pyc::ir.
#include <Python.h>
#include <cstdint>

// Length of the eval-stub dispatch header, in code units. Units
// 0..kStubHeaderUnits-1 are: RESUME; LOAD_CONST 0 (the __pyc_eval__ function);
// PUSH_NULL; CALL 0 (+3 caches); LOAD_CONST <falsy> ; POP_JUMP_IF_TRUE over the
// location slots; (+1 cache); RETURN_VALUE.
//
// The POP_JUMP_IF_TRUE is load-bearing in a subtle way: it is never taken at
// runtime (the loaded constant is falsy), so ceval falls straight through to
// the RETURN and never executes the slots -- meaning the stub fires no line
// events of its own (a precise line-counting tracer sees only the impl's). But
// mark_stacks (the 3.14 f_lineno setter's jump validator) follows the jump
// EDGE, so every location slot is reachable and a debugger line jump from a
// line event is accepted. With the RETURN before the slots (the old layout) the
// slots were unreachable and every jump failed with "can't jump from
// unreachable code"; with ceval executing the slots it would fire spurious
// line events. Location `slot` lives at unit kStubHeaderUnits + slot.
// build_linemap (support.cpp) writes it and the parking convention (frame.cpp)
// reads it -- keep the two in lockstep through this constant.
constexpr int kStubHeaderUnits = 11;

#ifdef __cplusplus
extern "C" {
#endif

// A lowered Python function: takes the owning interpreter frame, returns a
// new reference or NULL with an exception set.
typedef PyObject* (*PycImpl)(void* frame);

// Namespace access. Globals fall back to builtins, then raise NameError --
// which is why `print` needs no special case anywhere in lowering.
PyObject* pyc_rt_load_global(const char* name);          // new ref, or NULL
int       pyc_rt_store_global(const char* name, PyObject* v);

// A local read before assignment is UnboundLocalError, not a fallback to a
// global of the same name (the distinction scope.cpp exists to preserve).
PyObject* pyc_rt_load_local(void* frame, int slot, const char* name);
void      pyc_rt_store_local(void* frame, int slot, PyObject* v);
int       pyc_rt_del_local(void* frame, int slot, const char* name);
// Owned (was_null, obj) snapshot of one fast slot, which is left empty.
// was_null is True when the slot was NULL; obj is then None and must not
// be written back. pyc_rt_slot_put is the inverse and does not raise.
PyObject* pyc_rt_slot_take(void* frame, int slot);
void      pyc_rt_slot_put(void* frame, int slot, PyObject* snapshot);
// Park the in-flight exception, fire one LINE event at `line` (a
// comprehension's exception-table cleanup re-fires even on the raising
// line), then put the exception back. 0 on success, -2 if the callback
// raised (its exception stays in flight). Does not move instr_ptr.
int       pyc_rt_unwind_line(int line);

// Wrap a lowered function as a Python callable.
// `argnames` is the parameter list, needed so the callee can bind keyword
// arguments by name. Without it a compiled function is METH_VARARGS and
// rejects every keyword call -- which turned an honest compile error into a
// runtime TypeError when keyword CALLS started lowering.
// `defaults` is a tuple covering the LAST k named parameters, or NULL.
// vararg_slot / kwarg_slot are local slot indices for *args / **kwargs, or -1.
//
// Defaults are evaluated once at DEF time and shared across calls -- the
// behaviour behind the mutable-default surprise -- so they are built by the
// caller, not here.
int pyc_rt_stash_marshal(const char* p, Py_ssize_t n);
// The next pyc_rt_make_function uses this marshalled code object as
// func.__code__ instead of the eval stub. One pending object; the make
// consumes it.
int pyc_rt_stash_code(const char* p, Py_ssize_t n);
PyObject* pyc_rt_make_function(const char* name, PycImpl impl,
                               int nargs, int nkwonly, int nposonly, int nlocals,
                               const char* const* argnames,
                               PyObject* defaults, PyObject* kwdefaults,
                               int vararg_slot, int kwarg_slot,
                               PyObject** closure, int nfree, int firstlineno,
                               const int* locs, int nlocs,
                               const int* jtl, int njtl,
                               int direct_native);

// Run a compiled function body from the current eval frame (exec/eval of
// f.__code__). frame is the current interpreter frame.
PyObject* pyc_rt_invoke_code(PyObject* code, void* frame);
PyObject* pyc_rt_run_from_frame(PyObject* self, PyObject* args);

// Vectorcall over an argument array.
PyObject* pyc_rt_call(PyObject* callable, PyObject** args, Py_ssize_t nargs);

// C14. 1: this call is quiet (warmup already past the ceval window, the
// callable is `expect_impl`'s function, nothing is tracing). Counted once,
// the same way float_enter counts a call it accepts. The caller then invokes
// the direct entry. 0: not taken. No exception, and the warmup counter is
// unchanged. The result of a direct call is `pyc_float_direct_status`:
// 1 the returned double, 0 the owned object in `pyc_float_direct_obj`,
// -1 an exception already set.
int pyc_rt_float_quiet(PyObject* callable, void* expect_impl, Py_ssize_t nargs);
// Raise/deopt edge of a direct call. `args` were already evaluated. Builds
// one callee frame and does not count warmup again. 1: *frame_out is bound.
// -1: exception set; the caller must not also run the object call.
int pyc_rt_float_reenter(PyObject** args, Py_ssize_t nargs, void** frame_out);
extern __thread int pyc_float_direct_status;
extern __thread PyObject* pyc_float_direct_obj;

// C15. Same quiet rule as float_quiet, for an integer direct entry.
// nfree may be non-zero. 1: counted once, caller invokes @pyfN.i64.
// 0: refused, warmup unchanged, no exception.
int pyc_rt_int_quiet(PyObject* callable, void* expect_impl, Py_ssize_t nargs);
// Framed reentry of a direct integer call. args were already evaluated.
// Does not count warmup. 1: *frame_out is bound (closure cells installed).
// -1: exception set, including RecursionError with this function on the
// traceback. The caller must not also run the object call.
int pyc_rt_int_reenter(PyObject** args, Py_ssize_t nargs, void** frame_out);
// Pops the frame int_reenter pushed. result is owned or null. Returns it.
PyObject* pyc_rt_int_leave(void* frame, PyObject* result);
// 1 and *out set when closure[index] holds an exact i64. 0, no exception,
// when the cell is empty, not an int, or does not fit.
int pyc_rt_closure_i64(PyObject* fn, int index, int64_t* out);
// 1: py_recursion_remaining was positive and is now one lower, and the C
// stack check passed. 0: unchanged, no exception (a C-stack error is
// cleared so the framed reentry can raise it with a frame).
int pyc_rt_int_depth_enter(void);
void pyc_rt_int_depth_leave(void);
// Direct-call result. 1: the returned i64. 0: owned object in
// pyc_int_direct_obj. -1: exception already set.
extern __thread int pyc_int_direct_status;
extern __thread PyObject* pyc_int_direct_obj;
PyObject* pyc_rt_call_kw(PyObject* callable, PyObject** args, Py_ssize_t npos,
                          PyObject* kwnames);
PyObject* pyc_rt_call_ex(PyObject* callable, PyObject* args, PyObject* kwargs);

// LOAD_ATTR's method form. On success `callable` is a new reference and
// *self_slot is either a borrowed `obj` (unbound method: the caller prepends
// it) or NULL (the callable is already bound, or it is not a method).
// Lookup runs before argument evaluation. It does not build a bound method
// for a function or a method descriptor; classmethod and a custom
// __getattribute__ still go through the ordinary attribute path.
PyObject* pyc_rt_lookup_method(PyObject* obj, PyObject* name, PyObject** self_slot);
// `self` NULL means call `callable` on `args` unchanged.
PyObject* pyc_rt_call_bound(PyObject* callable, PyObject* self,
                            PyObject** args, Py_ssize_t nargs);
PyObject* pyc_rt_call_bound_kw(PyObject* callable, PyObject* self,
                               PyObject** args, Py_ssize_t npos,
                               PyObject* kwnames);
PyObject* pyc_rt_kwnames_from_csv(const char* csv);

// Literals. The integer literal arrives as DECIMAL TEXT and is parsed by
// CPython, so a value of any magnitude is exact -- there is no path here
// through a machine word.
PyObject* pyc_rt_int_from_text(const char* digits);
PyObject* pyc_rt_str(const char* utf8, Py_ssize_t len);
PyObject* pyc_rt_bytes(const char* data, Py_ssize_t len);
PyObject* pyc_rt_none(void);

// Build a class from an already-populated namespace.
//
// CPython's __build_class__ runs the body with the frame's f_locals bound to
// the namespace mapping, which a compiled callable cannot do. Instead the body
// is lowered inline with its stores directed into `ns`, and this performs the
// rest of what __build_class__ does: resolve the most-derived metaclass and
// call it. type.__new__ still runs __set_name__ and __init_subclass__, so
// those hooks are not lost.
PyObject* pyc_rt_build_class(const char* name, PyObject* bases, PyObject* ns,
                             PyObject* meta, PyObject* kwds);

// Resolve the metaclass for a class statement. An explicit `metaclass=` wins
// and is REMOVED from kwds; otherwise the most derived among the bases' types.
// A conflict is a TypeError, as in CPython, never a silently wrong type.
PyObject* pyc_rt_expand_bases(PyObject* bases);
PyObject* pyc_rt_pep695_orig_bases(PyObject* orig, PyObject* type_params);
PyObject* pyc_rt_ns_or(PyObject* ns, PyObject* name, PyObject* fallback);
int pyc_rt_set_orig_bases(PyObject* cls, PyObject* orig, PyObject* expanded);
PyObject* pyc_rt_class_meta(PyObject* bases, PyObject* kwds);

// meta.__prepare__(name, bases, **kwds), or a plain dict when absent. Required
// for correctness, not convenience: enum.EnumMeta.__prepare__ returns an
// _EnumDict that records member order, and a plain dict yields a wrong enum
// rather than a failing one.
PyObject* pyc_rt_class_prepare(PyObject* meta, PyObject* name,
                               PyObject* bases, PyObject* kwds);

// The periodic check CPython's interpreter loop performs: run pending signal
// handlers, and offer the GIL to any thread waiting for it. Called at every
// loop head. Returns -1 if a handler raised, so Ctrl-C propagates.
// pyc_rt_periodic_due owns the 2048 counter and does not run handlers.
// 1 means this tick should publish then call pyc_rt_handle_pending.
int pyc_rt_periodic_due(void);
int pyc_rt_periodic(void);
int pyc_rt_handle_pending(void);
int pyc_rt_gil_release(void);
int pyc_rt_gil_acquire(void);
// 1 if another thread set the GIL drop-request bit. Does not drop the GIL.
int pyc_rt_gil_drop_requested(void);
// 1 if the GIL was dropped (another thread set the drop-request bit), 0 if
// it stayed held. The request-only gate for GIL-free loop bodies.
int pyc_rt_gil_maybe_release(void);
void pyc_rt_gil_ensure(void);
// 1 and writes *out if o is an exact int that fits in i64; 0 otherwise
// (bool is rejected: it is an int subclass). No exception on 0.
int pyc_rt_unbox_int(PyObject* o, int64_t* out);
// 1 and writes *out if o is an exact float (not a subclass); 0 otherwise.
// No exception on 0. *out is written only on success.
int pyc_rt_unbox_float(PyObject* o, double* out);
// Exact list, exact non-negative int key, 0 <= i < size. A bool, a
// negative index, a slice, a subclass, and an int that does not fit are
// misses (0), not adjusted indexes. OverflowError from a too-wide int
// is cleared. 1: the slot op happened. -1: an exception is set. A get
// writes a new reference to *out only on 1. A set does not steal value
// (incref the new object, replace the slot, decref the old one).
int pyc_rt_list_get(PyObject* obj, PyObject* key, PyObject** out);
int pyc_rt_list_set(PyObject* obj, PyObject* key, PyObject* value);
// Float-fusion Stage B prototype: the specialized matmul element-read.
// Nested exact-list read L[key1][key2] -> double, for the two key shapes a
// fused `A[i][k] * B[k][j]` element needs. The loop-var level is keyed by a
// raw i64 (no IntBox); the other level by the captured boxed object. Every
// level is exact-checked: L exact list, key an exact int (the boxed level)
// or a raw i64 (the keyed level), 0 <= index < size, L[key1] exact list,
// L[key1][key2] an exact float. Hit: *out = the element's double, return 1.
// Miss: return 0, NO exception set -- the caller's boxed drain restores
// CPython semantics (I2). No references are taken or dropped: the row and
// the element are borrowed for the call, the double is copied out.
// Variant 1: key1 boxed, key2 raw i64 (A[i][k]).
// Variant 2: key1 raw i64, key2 boxed (B[k][j]).
int pyc_rt_list_get2_float(PyObject* L, PyObject* key1, int64_t key2,
                           double* out);
int pyc_rt_list_get2i_float(PyObject* L, int64_t key1, PyObject* key2,
                            double* out);
// 1 when obj is the current builtins['sum']. Identity, not a name match:
// a shadowed or rebound sum must take the real call.
int pyc_rt_is_builtin_sum(PyObject* obj);
int pyc_rt_range_native(PyObject* callee, PyObject* a0, PyObject* a1, PyObject* a2,
                        int nargs, int64_t* start, int64_t* stop, int64_t* step);
void pyc_rt_raise_unbound(const char* name);

// Global access with the name already built and interned once at startup.
// Building the name per access cost an allocation, a decode and a hash every
// time, and made a global read 4.5x slower than CPython's.
PyObject* pyc_rt_load_global_obj(PyObject* name);
int pyc_rt_store_global_obj(PyObject* name, PyObject* v);
PyObject* pyc_rt_intern(const char* name);

// Refcounting the optimiser can see through. Expand the target's own
// Py_XINCREF/Py_XDECREF macros; inlined into generated code by LTO.
void pyc_rt_incref(PyObject* o);
void pyc_rt_decref(PyObject* o);

// Resolve __main__'s dict once, at startup. Without it every global read and
// write called PyImport_AddModule("__main__") first.
void pyc_rt_globals_init(void);
int pyc_rt_install_helpers(void);

// Raise. Accepts a class or an instance, as `raise` does, and always returns
// -1 so the caller's error edge is taken.
int pyc_rt_raise(PyObject* exc);

// `raise X from Y`. Sets __cause__ and __suppress_context__. A class cause is
// instantiated, None suppresses the context without setting a cause, and
// anything else is the TypeError CPython gives -- checked BEFORE raising, so a
// bad cause replaces the requested exception rather than following it.
int pyc_rt_raise_from(PyObject* exc, PyObject* cause);

// Unpack `value` into exactly `n` items, returning them as a tuple. The
// arity check and its message live here rather than in emitted IR, because
// CPython's wording ("not enough values to unpack (expected 3, got 2)")
// is part of observable behaviour and belongs where it can be read.
PyObject* pyc_rt_unpack(PyObject* value, Py_ssize_t n);

// 1: `value` is an exact list or an exact tuple of length `n`. `out[0..n)`
// receives a new reference to each element. No tuple is allocated. `out`
// may be null when `n == 0`.
// 0: not an exact list or exact tuple (null, a subclass, anything else).
// No exception is set.
// -1: an exact list or tuple whose length is not `n`. ValueError is set
// with the same text as pyc_rt_unpack, and `out` is left untouched.
int pyc_rt_unpack_exact(PyObject* value, Py_ssize_t n, PyObject** out);

// `seq` is the owned result of PySequence_Tuple(value), or null if that
// call failed. On success the same reference is returned. A length other
// than `n` decrefs `seq` and sets the ValueError pyc_rt_unpack uses. A
// null `seq` with TypeError set is rewritten to
// "cannot unpack non-iterable %s object".
PyObject* pyc_rt_unpack_seq(PyObject* value, PyObject* seq, Py_ssize_t n);

// Make a class-body value behave like a method when it needs to.
//
// A compiled function is a PyCFunction, which is NOT a descriptor, so it never
// binds self. A plain Python function is, which is why CPython needs no such
// step. But a decorator may already have produced a descriptor -- property,
// staticmethod, classmethod -- and wrapping THAT would break it, turning
// `@property def v` into a bound method instead of a computed attribute.
// So the wrap is conditional on the value still being one of ours.
PyObject* pyc_rt_bind_method(PyObject* v);

// Context-manager protocol. __enter__ and __exit__ are looked up on the TYPE,
// not the instance, which is what the language specifies and what makes the
// protocol work for classes that define them.
PyObject* pyc_rt_cm_exit(PyObject* mgr);       // unbound __exit__
PyObject* pyc_rt_cm_enter(PyObject* mgr);      // result of __enter__
int pyc_rt_exit_normal(PyObject* exitf, PyObject* mgr);
// Calls exit(type, value, tb) with the exception currently set. `line` is
// the `with` line: with the exception taken out of the raised state, it
// fires the LINE event for it (CPython fires the with line on the way into
// __exit__); 0 disables the fire.
//   1  suppressed -- the error is cleared and execution continues
//   0  not suppressed -- the exception is restored for propagation
//  -1  __exit__ itself failed (or the with-line trace callback raised)
int pyc_rt_exit_exc(PyObject* exitf, PyObject* mgr, std::int64_t line);

// Append every item of `iterable` to `list`. Used for `*x` in a call or a
// literal, where the star's contents are spliced rather than nested.
int pyc_rt_extend(PyObject* list, PyObject* iterable);

// `assert cond, msg` -- raises AssertionError. msg may be NULL.
int pyc_rt_assert_fail(PyObject* msg);
// `del name` at module scope.
int pyc_rt_del_global(const char* name);
// `del name` in a class body (DELETE_NAME). Misses are NameError.
int pyc_rt_del_classname(PyObject* ns, PyObject* name);

// Read a cell. An empty cellvar is UnboundLocalError; an empty freevar is
// NameError. PyCell_Get returns NULL with no exception set.
PyObject* pyc_rt_cell_get(PyObject* cell, const char* name, int is_free);
int pyc_rt_cell_set(PyObject* cell, PyObject* v, const char* name);
// Allocate a cell (PyCell_New) while the current frame reads as "incomplete",
// so tracemalloc attributes it to the caller, not this frame (CPython's
// MAKE_CELL sits before RESUME). `seed` is the initial value for a cellvar
// that is a parameter, or NULL.
PyObject* pyc_rt_cell_new(PyObject* seed);
PyObject* pyc_rt_star_annotation(PyObject* v);
PyObject* pyc_rt_annotate_check_format(PyObject* format);

// Class-body name lookup: namespace, then globals, then builtins (LOAD_NAME).
PyObject* pyc_rt_load_classname(PyObject* ns, const char* name, PyObject* cell);

// Unresolvable zero-argument super(); raises the RuntimeError CPython raises.
int pyc_rt_super_fail(int has_args);
// Zero-argument super() with no compile-time __class__ cell. Reads the
// current frame the way CPython's super() does, so a cell injected by
// code.replace is visible.
PyObject* pyc_rt_super_from_frame(void);
PyObject* pyc_rt_call_super0(PyObject* fn, PyObject* klass, PyObject* self);
PyObject* pyc_rt_super_classcell(PyObject* cell);
int pyc_rt_check_classcell(PyObject* cell, PyObject* cls, PyObject* name);

// Pattern matching. Py_None means "did not match"; a tuple holds the extracted
// values; NULL with an exception set is a real error.
PyObject* pyc_rt_match_sequence(PyObject* subj, Py_ssize_t nbefore,
                                Py_ssize_t nafter, int has_star);
PyObject* pyc_rt_match_mapping(PyObject* subj, PyObject* keys, int want_rest);
PyObject* pyc_rt_match_class(PyObject* subj, PyObject* cls, int npos,
                             PyObject* kwnames);

// Append one traceback entry (file/function/line) to the exception being
// propagated. Innermost frame first. See pyc_rt_add_traceback in support.cpp.
void pyc_rt_add_traceback(PyObject** cache, const char* file,
                          const char* func, int line);

// A generator expression: marshalled code object + closure cells + the outer
// iterator, run by the linked interpreter. See rebuild/GENERATORS.md.
PyObject* pyc_rt_make_genexp(const char* blob, Py_ssize_t len, PyObject** cache,
                             PyObject* closure, PyObject* iterator);

// A generator function: marshalled code object + closure cells + defaults.
PyObject* pyc_rt_make_genfunc(const char* blob, Py_ssize_t len, PyObject** cache,
                              PyObject* closure, PyObject* defaults,
                              PyObject* kwdefaults);

// Bare `raise`: re-raise whatever exception is currently being handled.
int pyc_rt_reraise(void);
// Entering/leaving an except block. CPython keeps a separate "currently
// handled" exception, which is what bare `raise` and sys.exc_info() read --
// clearing the raised error is not the same thing. push returns the previous
// handled exception so nesting restores correctly.
PyObject* pyc_rt_push_handled(PyObject* exc);
int pyc_rt_pop_handled(PyObject* prev);
int pyc_rt_set_handled(PyObject* exc);
PyObject* pyc_rt_except_star_split(PyObject* exc, PyObject* type);
int pyc_rt_except_star_note(PyObject* contribs);
PyObject* pyc_rt_except_star_finish(PyObject* orig, PyObject* contribs,
                                    PyObject* rest);
PyObject* pyc_rt_newref(PyObject* o);
PyObject* pyc_rt_type_param(PyObject* kind, PyObject* name, PyObject* bound,
                            PyObject* deflt);
int pyc_rt_del_if_same(PyObject* ns, PyObject* name, PyObject* tv);
PyObject* pyc_rt_type_alias(PyObject* name, PyObject* value, PyObject* params);
PyObject* pyc_rt_interpolation(PyObject* value, PyObject* expr,
                               PyObject* conv, PyObject* spec);
PyObject* pyc_rt_template(PyObject* parts);
// `from mod import *`
int pyc_rt_import_star(PyObject* mod);

// Extended unpacking: `a, *rest, b = value`. Returns a tuple of
// nbefore + 1 + nafter items whose middle element is a list holding whatever
// the fixed positions did not claim.
PyObject* pyc_rt_unpack_ex(PyObject* value, Py_ssize_t nbefore, Py_ssize_t nafter);

// C1b: interpreter frame on the thread datastack. locals is borrowed.
void* pyc_rt_interp_enter(PyCodeObject* code, PyObject* globals, PyObject* locals,
                          PyObject* func);
PyObject* pyc_rt_frame_local_borrow(void* frame, int slot);
void  pyc_rt_frame_local_set(void* frame, int slot, PyObject* v);
int   pyc_rt_frame_local_is_null(int slot);
void  pyc_rt_interp_leave(void* frame);
// PEP 669 call/return for a compiled function. 0 ok, -1 with an exception set.
// `retval` NULL means the function failed (PY_UNWIND); a value is PY_RETURN.
int pyc_rt_profile_enter(void* frame);
int pyc_rt_profile_return(void* frame, PyObject* retval);
// Python-level call. arg0 is borrowed; NULL is the missing-arg sentinel.
// ccall returns 1 if a profiler was already active (the caller must emit
// creturn/craise), 0 if it was not, -1 with an exception set.
// A call that itself installs the profiler must not emit a return event.
int pyc_rt_profile_ccall(PyObject* callable, PyObject* arg0);
int pyc_rt_profile_creturn(PyObject* callable, PyObject* arg0);
int pyc_rt_profile_craise(PyObject* callable, PyObject* arg0);
int pyc_rt_push_module_frame(const int* locs, int nlocs, const int* jtl, int njtl);
void pyc_rt_pop_module_frame(void);
PyObject* pyc_rt_push_frame(PyObject* name, PyObject* locals);
void pyc_rt_set_source_file(const char* file);
const char* pyc_rt_source_file(void);
void pyc_rt_shutdown(void);
void pyc_rt_set_lineno(int line);
void pyc_rt_set_location(int line, int col, int end_col);
// Byte offsets the untraced location fast path uses. codegen loads these
// once per function and stores instr_ptr / f_lineno itself; it does not
// include Python.h, so the offsets live here and are filled with offsetof
// in frame.cpp. Field order is the LLVM constant's field order.
// GIL layout only: free-threading's thread-local bytecode base is a
// different pointer, and frame.cpp refuses that build.
struct PycLocAbi {
    long long off_instr;
    long long off_frame_obj;
    long long off_exec;
    long long off_code;
    long long off_lineno;
    long long off_trace;
    long long unit_bytes;
    unsigned long long ptr_mask;
    // __pyc_main is entered with a null frame argument; the module frame
    // lives on the thread state. A function's %frame is that same pointer.
    long long off_cur;
};
extern const PycLocAbi pyc_rt_loc_abi;
// Set on every frame push to this thread's PyThreadState. The generated
// body loads it and then c_tracefunc; a null pointer takes the call.
extern __thread PyThreadState* pyc_rt_tstate;

// Returns the line a debugger jump redirected to (the trace callback set
// frame.f_lineno and CPython's setter moved instr_ptr), or -1 when no jump
// happened. A negative other than -1 is -2: the trace callback raised (the
// setter rejected the jump, or the user trace function failed); the caller
// must treat it as a failed call and take its error edge.
// `cache` is the function's unit table (0 = unresolved, else unit + 1).
// The call writes the slot it resolved. Null skips the write (no slot).
int pyc_rt_set_lasti(int slot, int line, int end_line, int col, int end_col,
                     int* cache);
// Quiet variant: same location update (traceback caret) but never fires a
// PyTrace_LINE event. Used when the compiler knows the line did not change,
// which is CPython's rule for suppressing line events. Never jumps: no trace
// call means nothing can assign f_lineno, so it stays void.
void pyc_rt_set_lasti_q(int slot, int line, int end_line, int col, int end_col,
                        int* cache);

// Back-edge variant: a loop back edge always produces one LINE event
// for the re-entered line (CPython fires it at the JUMP when the line is
// unchanged, at the target's line event when it changes). Same jump contract
// as pyc_rt_set_lasti.
int pyc_rt_set_lasti_be(int slot, int line, int end_line, int col, int end_col,
                        int* cache);
// Fire the LINE event for `line` without a compiler-assigned slot (the unit
// is resolved from the source coordinates alone). For a point the compiler
// cannot place a location update at: the `with` line during exception
// dispatch, called by pyc_rt_exit_exc after the exception has been taken out
// of the raised state. Same -1 / -2 / landing-line contract as
// pyc_rt_set_lasti; a redirect (>0) takes effect at the next location update.
int pyc_rt_fire_line(int line);
// Fire the 'exception' trace event for the in-flight exception: a fresh raise
// or an exception arriving from a callee (CPython's PY_MONITORING_EVENT_RAISE /
// STOP_ITERATION -> legacy PyTrace_EXCEPTION mapping). Unlike a LINE update it
// fires WITH the exception set -- it reports it, as (type, value, traceback).
// If the user's trace function raises, that exception REPLACES the original
// and stays in flight; otherwise the original is restored. Returns 0 when the
// original was restored, -2 when a callback error took over.
int pyc_rt_trace_exception(void);
// Record the lines this code object's jump table can redirect to. Called from
// the trampoline with the compiler's target-line list; the setter may accept
// a jump codegen cannot land on, and those must not be reported as redirects.
void pyc_rt_note_jump_lines(PyCodeObject* co, const int* lines, int nlines);
void pyc_rt_traceback_here(void);
int pyc_rt_tuple_maybe_untrack(PyObject* t);

#ifdef __cplusplus
}
#endif
