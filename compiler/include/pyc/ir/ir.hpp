#pragma once
// Typed SSA IR (INTERFACES.md §3).
//
// Refcount operations are EXPLICIT instructions, not an implicit convention.
// That is the whole point: §4 records each C-API symbol's ownership contract,
// and making IncRef/DecRef first-class lets a verifier prove balance instead
// of trusting that lowering remembered. The old tree's leaks came from exactly
// the opposite arrangement.
#include "pyc/diagnostics.hpp"
#include "pyc/rt/capi.hpp"

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace pyc::ir {

using rt::Ownership;

// The lattice. Top is a boxed PyObject* of unknown type; everything below is a
// refinement A3 has PROVED. Codegen may assume nothing lowering did not prove.
//
// Only Boxed is produced today: the first lowering is deliberately all-C-API,
// because I2 means the boxed path must stay correct underneath every future
// unboxing. Optimising a correct baseline is safe; the reverse is not.
struct Type {
    enum class Kind { Top, Boxed, Int64, Float64, Bool, ExactType, Bottom };
    Kind kind = Kind::Boxed;
    std::string exact_type;          // valid iff kind == ExactType
    bool is_boxed() const { return kind == Kind::Top || kind == Kind::Boxed
                                || kind == Kind::ExactType; }
};

struct Value {
    std::uint32_t id = 0;
    Type type;
    bool valid() const { return id != 0; }   // 0 is the null value
};

enum class Op {
    // constants -- ConstInt carries DECIMAL TEXT, never an int64: materialising
    // a literal into a machine word is how the old tree wrapped factorial(25).
    ConstInt, ConstFloat, ConstStr, ConstBytes, ConstBool, ConstNone,
    ConstEllipsis,
    // names
    LoadGlobal, StoreGlobal, LoadLocal, StoreLocal, DelLocal,
    // Name lookup in a CLASS BODY: the namespace under construction, then
    // globals, then builtins (CPython's LOAD_NAME). args[0] is the namespace
    // dict, text is the name.
    LoadClassName,
    // calls
    CallCApi,        // symbol from §4's table, with its ownership contract
    CallObject,      // PyObject_Vectorcall on a runtime callable
    // Attribute load used only as the callee of a call. args are (obj, name).
    // The result is the callable. Codegen also fills a self slot: the object
    // when the callable is an unbound method descriptor, otherwise null.
    // Mirrors CPython LOAD_ATTR's NULL|self form. A bare attribute load stays
    // CallCApi PyObject_GetAttr, which does allocate the bound method.
    LookupMethod,
    // refcounting, explicit and verifiable
    IncRef, DecRef,
    // control flow
    Br, CondBr, Return,
    // Return failure with a Python exception already set. The C-API
    // convention (INTERFACES §3), not setjmp/longjmp: the old tree's
    // jump-based frames are a documented frame-leak source.
    ReturnErr,
    // truthiness for a branch predicate: PyObject_IsTrue, -1 on error
    IsTrue,
    // Pointer identity. NOT a C-API call: `is` is defined as object identity,
    // so it is a machine comparison and cannot raise. (Py_Is exists but has no
    // recorded ownership contract, so §4 would refuse it anyway.)
    Is,
    // Logical negation of a machine int, for `not in` and `is not`.
    IntNot,
    // `del name` at module scope; `text` is the name (a C string).
    DelGlobal,
    // A machine integer (not a PyObject), for C-API integer parameters.
    IntConst,
    // A null PyObject*. Not a Python value: it is the "no pending exception"
    // and "no pending return" marker that try/finally's dispatch tests, and
    // the one thing a phi over those paths needs that no Python constant can
    // express. Never incref'd or decref'd -- its ownership is AlwaysNull.
    ConstNull,
    // A complex literal. `text` is "<real> <imag>"; both are raw doubles,
    // so this cannot go through the generic PyObject* call path.
    ConstComplex,
    // Fixed unpack of `imm` targets. The result is not a PyObject: it is a
    // pointer to `imm` new references written by the runtime (exact list or
    // tuple) or by the miss edge. Not owned and never decref'd. `imm == 0`
    // yields a null pointer and still checks arity.
    Unpack,
    // Load item `imm` from an Unpack buffer. Moves the reference; no incref.
    // Cannot fail and carries no location of its own.
    UnpackLoad,
    // Raise an exception; always transfers to the error edge.
    Raise,
    // Build a class from a populated namespace dict. `text` is the class
    // name; args are (bases_tuple, namespace).
    BuildClass,
    // Import a module by name. A dedicated op because the C-API entry points
    // take a C STRING, not a PyObject*, so they do not fit the generic call
    // path. `imm` selects which: 0 imports the named module itself (the leaf
    // of a dotted path), 1 imports it and yields the TOP-LEVEL package, which
    // is what plain `import a.b` binds.
    ImportModule,
    // Append one traceback entry as an exception leaves this function.
    // `text` is the function name, `loc` supplies the line, and the module
    // supplies the file. Emitted only on paths that actually propagate.
    AddTraceback,
    // Fire the 'exception' trace event: an exception is THROWN in this frame
    // (a fresh raise, or one arriving from a callee). CPython maps the legacy
    // event to PY_MONITORING_EVENT_RAISE / STOP_ITERATION, so it fires per
    // frame in the propagation chain -- here (the raising frame, at the raise)
    // and in each caller (at the call that raised). A bare re-raise does not
    // throw (RERAISE is not mapped), so its pad omits this. Emitted at the
    // entry of the throwing landing pads; the runtime reports the in-flight
    // exception as (type, value, traceback).
    FireException,
    // A standalone location update: sets the frame's line to `loc` and fires
    // the LINE event, with no other effect. This is CPython's NOP at a compound
    // statement header (the `try:`/`except:`/`finally:` line): the eval loop
    // reaches the NOP and the line changes, firing the event, even though no
    // operation executes there. Emitted at compound-statement headers so their
    // line fires in order, before the body. Loud like any line update (jump
    // target + loc_err edge).
    SetLine,
    // Build a generator FUNCTION. `text` is the marshalled code object; args
    // are the closure tuple of cells and the defaults tuple, either of which
    // may be the null value.
    MakeGenFunc,
    // Build a generator expression (rebuild/GENERATORS.md). `text` is the
    // marshalled code object CPython produced at build time; args are the
    // closure tuple of cells and the eagerly-evaluated outer ITERATOR.
    // pyc does not implement suspension: the linked interpreter runs the body.
    MakeGenexp,
    // Cell access. A cell variable's slot holds a PyCell, so reading it is
    // two steps, not one.
    CellNew, CellGet, CellSet,
    // Advance an iterator. THREE-way: PyIter_Next returns NULL both at
    // exhaustion (no exception) and on error (exception set), so the two are
    // distinguished by PyErr_Occurred. `target` is the body, `target_else`
    // the exhausted path, `on_error` the landing pad.
    IterNext,
    // SSA merge. `args` are the incoming values and `phi_blocks` the matching
    // predecessor block indices, positionally. Real phis rather than allocas
    // because §3 specifies typed SSA and lowering knows its predecessors
    // exactly -- it created them.
    Phi,
    // Build a callable from a lowered function and bind it in the enclosing
    // scope. Codegen turns this into a PyCFunction over the emitted C entry.
    MakeFunction,
    // Unboxing (rebuild/UNBOXING.md). IntLoad/IntAddOvf are terminators
    // with a fast edge (`target`) and a deopt edge (`target_else`).
    I64Const,        // machine i64; `text` is decimal, must fit signed 64
    IntLoad,         // slot in `imm`; result i64 on fast edge (`target`)
    IntUnbox,        // args[0] boxed; result i64 on fast edge (`target`)
    IntStore,        // args[0] is i64, `target` is slot
    IntAddOvf, IntSubOvf, IntMulOvf,
    IntNegOvf,       // unary minus; one arg
    // i64 compare. `imm` is Py_LT..Py_GE (0..5). Result is i32 0/1, never a
    // PyObject -- boxing it must go through PyBool_FromLong so `type(a < b)`
    // stays `bool`. Not a terminator; cannot fail.
    IntCmp,
    // Runtime guard for `for i in range(...)` (rebuild/UNBOXING.md).
    // `target` is the range-id; `imm` is nargs; args are callee, a0, a1, a2
    // (id 0 = null). Result is i32: 1 if the callee is builtin range and the
    // args are exact ints that fit i64.
    RangeGuard,
    // Advance a native range. `imm` is the range-id. Fast edge yields the
    // current i64 (`target`); `target_else` is exhaustion (incl. add overflow).
    RangeNext,
    // Load start/stop/step written by RangeGuard. `imm` is the range-id;
    // `text` is "i" / "e" / "p". Not a terminator.
    RangeBound,
    // No machine effect. Exists so a statement that CPython still gives a
    // line number (`pass`) records that line. The implicit return must not
    // move f_lineno, and without this marker the line stays on the `if`.
    Nop,
    // PEP 709 slot swap. SlotTake reads localsplus[`target`], clears it, and
    // returns an owned 2-tuple (was_null, obj). SlotPut writes that snapshot
    // back. Neither is a comprehension frame: the loop runs in this function.
    SlotTake,
    SlotPut,
    // Exception-table cleanup of an inlined comprehension. `imm` is the
    // comp's line. The runtime parks the in-flight exception, fires one
    // LINE event (even when that line is already current), and puts the
    // exception back. No source location: a location update would move
    // instr_ptr before AddTraceback, and the caret belongs to the raise.
    UnwindLine,
    // Float locals (C6/C7/C9). Fast path is exact floats only. FloatLoad,
    // FloatUnbox, FloatDiv, and FloatPow are terminators: `target` is the
    // double, `target_else` is the already-evaluated boxed operand.
    // FloatDiv's else edge is an ordered-equal zero divisor (both signs;
    // NaN is not). FloatPow's else edge is outside libm pow's domain:
    // base not greater than +0, a non-finite exponent, or a NaN/inf
    // result. Add/Sub/Mul/Neg/FromI64 are plain IEEE ops (no fast-math
    // flags) and are not terminators. IntBox is the deopt of an i64 operand.
    F64Const,        // machine double; `text` is an LLVM hex float, or bits:<signed>
    FloatLoad,       // slot in `imm`; result double on the fast edge
    FloatUnbox,      // args[0] boxed; result double on the fast edge
    FloatStore,      // args[0] is double, `target` is the slot
    FloatAdd, FloatSub, FloatMul,
    FloatDiv,        // terminator: target = fdiv, target_else = zero divisor
    FloatPow,        // terminator: target = in-domain double, target_else = boxed
    FloatNeg,        // unary minus; one double arg
    FloatFromI64,    // sitofp of an i64 already in [-2**53, 2**53]
    IntBox,          // i64 -> owned PyLong (deopt of an int operand)
    FloatBox,        // double -> new owned exact float
    // C12. A qualifying callee can hand its double to a float operand.
    // ReturnFloat's arg is that double. The object entry boxes it
    // (PyFloat_FromDouble, on_error on NULL). The double entry returns it.
    // CallFloat is the call: args[0] is the callee object, the rest are the
    // positional arguments (evaluated once). imm is the callee function
    // index. target receives the double; target_else receives an object
    // (warmup ceval, or a slow return parked by the double entry), which
    // the next FloatHeld in that block loads. on_error is the callee's
    // exception: the object call does not also run.
    // text "direct": the positional arguments are already i64 or double,
    // and the caller may use @pyfN.direct when the runtime says the call
    // is quiet. The framed enter path stays the refusal edge.
    ReturnFloat,
    CallFloat,
    FloatHeld,       // owned object parked for the current CallFloat else edge
    // C13. Exact-list subscript. Not terminators: both edges have the
    // same shape and rejoin in the instruction. ListGet's result is a
    // new reference. ListSet does not steal args[2]. on_error is rc==-1
    // or the miss path's PyObject_GetItem / PyObject_SetItem failure.
    // rc==0 is a miss with no exception; codegen runs the protocol call.
    ListGet,         // args: obj, key
    ListSet,         // args: obj, key, value
    // Float-fusion Stage B prototype. Nested exact-list element-read for
    // the fused matmul shape: L[key1][key2] -> double, one runtime call,
    // no IntBox, no intermediate reference. Terminator: target is the hit
    // edge (the result double is loaded from %float.scratch there),
    // target_else is the miss edge (no exception; the caller drains
    // boxed). imm 0: args[1] is a boxed key1, args[2] a raw i64 key2
    // (A[i][k]). imm 1: args[1] a raw i64 key1, args[2] a boxed key2
    // (B[k][j]). The helper exact-checks every level; a miss returns 0.
    ListGet2Float,   // args: L, key1, key2; result double on the hit edge
    // C15. Quiet integer call. CallInt is not a terminator: the runtime
    // check, the unbox, and the framed reentry rejoin on one owned object.
    // args[0] is the callee, the rest are the positional arguments
    // (evaluated once). imm is the callee function index. text is the
    // comma-separated closure-tuple indices of the read-only int frees.
    // on_error is the callee exception; a refused quiet check is the
    // object call, and a failed unbox enters the framed body once.
    CallInt,
    // Direct-only. Bitwise ops of two fitting i64s stay in i64 (no nsw).
    // Shifts are terminators: target is the fitting result, target_else
    // is the value or count that does not fit.
    IntAnd, IntOr, IntXor, IntBitNot,
    IntLShift, IntRShift,
    // Direct recursive edge: args are the i64 parameters then the i64
    // frees. target is status 1 (result i64). The other statuses leave
    // the direct body; codegen branches them to the framed reentry or
    // the exception edge. Not used in the framed function.
    IntRecur,
    ReturnInt,       // direct return of an i64
    IntBail,         // direct value/shift does not fit
    IntPropagate,    // direct child raised; do not recompute
};

const char* op_name(Op op);

// THE definition of a terminator. Lowering uses it to drop unreachable
// instructions, codegen to decide whether a block needs an `unreachable`.
// Keeping two copies has now cost four false results (ret, phi, iter.next,
// raise), so there is exactly one.
//
// check_ir_wellformed.py still carries its own regex, because it reads printed
// text rather than linking this header. That copy is documented there.
inline bool is_terminator(Op op) {
    return op == Op::Br || op == Op::CondBr || op == Op::Return
        || op == Op::ReturnErr || op == Op::IterNext || op == Op::Raise
        || op == Op::IntLoad || op == Op::IntUnbox
        || op == Op::IntAddOvf || op == Op::IntSubOvf
        || op == Op::IntMulOvf || op == Op::IntNegOvf || op == Op::RangeNext
        || op == Op::FloatLoad || op == Op::FloatUnbox
        || op == Op::FloatDiv || op == Op::FloatPow
        || op == Op::ListGet2Float
        || op == Op::ReturnFloat || op == Op::CallFloat
        || op == Op::IntLShift || op == Op::IntRShift
        || op == Op::IntRecur || op == Op::ReturnInt
        || op == Op::IntBail || op == Op::IntPropagate;
}

struct Instr {
    Op op = Op::ConstNone;
    std::vector<Value> args;
    std::optional<Value> result;
    Ownership result_ownership = Ownership::NotAnObject;

    std::string text;                // literal text / name / C-API symbol
    std::uint32_t target = 0;        // Br / CondBr: block index
    std::uint32_t target_else = 0;   // CondBr
    SourceLoc loc;

    // Set when the instruction can fail. INTERFACES §3: a call that may raise
    // MUST have somewhere to go when it does, so codegen can always emit the
    // check. Absent here means "provably cannot fail".
    std::optional<std::uint32_t> on_error;

    // The location update's OWN error edge, separate from on_error. A loud
    // location update reports -2 when the trace callback raised (or the
    // f_lineno setter rejected a debugger jump); codegen branches that -2
    // here. It must not share on_error: on_error keys the INSTRUCTION's result
    // check, and a call may return NULL legitimately (GetHandledException).
    // Set by lowering for every loud site (see lower.cpp emit); the pad
    // releases the owned temporaries as if the statement failed there.
    std::optional<std::uint32_t> loc_err;

    // An integer operand that is NOT a Python object: a container size, a
    // slot index. Kept separate from args so codegen never has to guess which
    // operands are PyObject* and which are machine integers. Last in the
    // struct so existing aggregate initialisers keep their meaning.
    // Phi only: predecessor block per incoming value, positional with args.
    std::vector<std::uint32_t> phi_blocks;

    // Operand value ids this call STEALS. A stolen reference is released by
    // the callee, so no decref appears for it -- which reads as a leak to
    // anything auditing the IR. Recorded from §4's table so the dump is
    // self-describing and the checker needs no second copy of the steal list.
    std::vector<std::uint32_t> stolen;

    std::int64_t imm = 0;
    // Whether `imm` is meaningful. Without this, an immediate of 0 -- Py_LT,
    // or index 0 of a container -- prints as absent, so `a < b` and a call
    // with no immediate look identical in the IR dump.
    bool has_imm = false;
    // Br: this branch is a LOOP BACK EDGE (target = the loop head). CPython
    // fires exactly one LINE event for the re-entered check line on every
    // back edge -- even when the line does not change (a backward jump to a
    // unit on the same line still fires; the legacy jump handler does it) --
    // so codegen emits the force-fire location update for it
    // (pyc_rt_set_lasti_be).
    bool backedge = false;
    // The location update happens (traceback caret) but never fires a LINE
    // event. For the entry machinery of a comprehension's synthetic frame:
    // CPython 3.14 inlines comprehensions (PEP 709), so that frame does not
    // exist in the oracle and its entry must contribute no line event -- the
    // caller already fired the comprehension's line when it evaluated the
    // iterable. Without this the fresh-frame fire (below, frame.cpp) would
    // add an event the oracle never has.
    bool quiet_loc = false;
};

struct Block {
    std::string label;
    std::vector<Instr> instrs;
};

struct Function {
    std::string name;
    // Positional params first, then keyword-only. nkwonly is the length of that
    // trailing run: a keyword-only parameter occupies an ordinary slot, it just
    // may not be filled positionally, so the split is a COUNT rather than a
    // separate list.
    std::vector<std::string> params;
    int nkwonly = 0;
    // The first nposonly params are POSITIONAL-ONLY: bindable by position and
    // never by keyword. A keyword of that name is not an error by itself -- if
    // the function has **kwargs it lands there, which is the whole reason
    // `def g(a, /, **kw)` can be called as `g(1, a=2)`.
    int nposonly = 0;
    // Fast locals, CPython-style: a name assigned anywhere in the body is
    // local throughout, so the slot set is fixed before lowering begins.
    std::vector<std::string> locals;
    std::vector<Block> blocks;
    std::uint32_t next_value = 1;    // 0 reserved for "no value"

    // Locals held in CELLS because a nested function reads them, and names
    // read FROM an enclosing function's cells. Both occupy ordinary local
    // slots; the difference is that the slot holds a cell rather than a value.
    // Placed last so existing aggregate initialisers keep their meaning.
    std::vector<std::string> cellvars;
    std::vector<std::string> freevars;
    std::vector<std::string> extra_marshal;
    // Marshalled CPython code object. Empty: the runtime builds the eval stub.
    // Set only when `locals` is that code object's localsplus order, so the
    // frame slots and co_localsplusnames name the same cells.
    std::string cpython_code;
    // Locals the scope analysis proved hold only Python ints. Codegen
    // keeps them in tagged i64 slots (rebuild/UNBOXING.md).
    std::set<std::string> int_locals;
    // Locals whose every binding is a float +/−/* expression. Tagged
    // double slots, same publish rule as int_locals. Never also an int.
    std::set<std::string> float_locals;
    // Skip the two-call ceval warmup and install the native trampoline at
    // creation. Set only when this function's first call is an i64
    // `sum(<index or i64 const> for name in range(...))`, whose native body
    // is faster than the warmup bytecode. Other functions stay on the
    // warmup so their callers' CALL caches can still specialize.
    bool direct_native = false;
    // Every return is an arithmetic float expression (a bare name does not
    // count) and this compilation owns the callee. Codegen also emits
    // `double (ptr frame)`. The object entry stays `ptr (ptr frame)`.
    bool float_ret = false;
    // C14. Arithmetic on parameters only: codegen emits
    // `define double @pyfN.direct` with one unboxed argument per parameter
    // and no frame pointer. `direct_params` is 'i' (i64) or 'd' (double)
    // per parameter. The bool stays set for a zero-argument entry, whose
    // parameter string is empty. A body with a call, subscript, attribute,
    // or assigned name leaves both clear and stays on the framed entry.
    bool float_direct = false;
    std::string direct_params;
    // C15. `define i64 @pyfN.i64` with one i64 per parameter and one i64
    // per read-only free int. idirect is that body. int_arg_ids are the
    // value ids of those incoming i64s (parameters, then frees). The
    // framed blocks stay the traced and deopt path.
    bool int_direct = false;
    std::vector<int> int_free_idx;
    std::vector<std::string> int_free;
    std::vector<std::uint32_t> int_arg_ids;
    std::vector<Block> idirect;

    Value fresh(Type t = {}) { return Value{next_value++, std::move(t)}; }
};

struct Module {
    std::string source_file;
    std::vector<Function> functions;   // functions[0] is the module body

};

std::string to_string(const Module& m);

}  // namespace pyc::ir
