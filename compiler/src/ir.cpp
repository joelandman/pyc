#include <cstdio>
#include "pyc/ir/ir.hpp"

#include <sstream>

namespace pyc::ir {

const char* op_name(Op op) {
    switch (op) {
        case Op::ConstInt:    return "const.int";
        case Op::ConstFloat:  return "const.float";
        case Op::ConstStr:    return "const.str";
        case Op::ConstBytes:  return "const.bytes";
        case Op::ConstBool:   return "const.bool";
        case Op::ConstNone:   return "const.none";
        case Op::ConstEllipsis: return "const.ellipsis";
        case Op::DelLocal:    return "del.local";
        case Op::LoadGlobal:  return "load.global";
        case Op::StoreGlobal: return "store.global";
        case Op::LoadLocal:   return "load.local";
        case Op::StoreLocal:  return "store.local";
        case Op::CallCApi:    return "call.capi";
        case Op::CallObject:  return "call.object";
        case Op::LookupMethod: return "lookup.method";
        case Op::IncRef:      return "incref";
        case Op::DecRef:      return "decref";
        case Op::Br:          return "br";
        case Op::CondBr:      return "condbr";
        case Op::Return:      return "ret";
        case Op::ReturnErr:   return "ret.err";
        case Op::IsTrue:      return "istrue";
        case Op::Is:          return "is";
        case Op::IntNot:      return "int.not";
        case Op::Phi:         return "phi";
        case Op::IterNext:    return "iter.next";
        case Op::ImportModule: return "import";
        case Op::BuildClass:  return "buildclass";
        case Op::Raise:       return "raise";
        case Op::Unpack:      return "unpack";
        case Op::UnpackLoad:  return "unpack.load";
        case Op::ConstComplex: return "const.complex";
        case Op::IntConst:    return "int.const";
        case Op::ConstNull:   return "const.null";
        case Op::DelGlobal:   return "del.global";
        case Op::AddTraceback: return "add.traceback";
        case Op::FireException: return "fire.exception";
        case Op::SetLine: return "set.line";
        case Op::MakeGenFunc: return "make.genfunc";
        case Op::MakeGenexp:  return "make.genexp";
        case Op::CellNew:     return "cell.new";
        case Op::CellGet:     return "cell.get";
        case Op::CellSet:     return "cell.set";
        case Op::MakeFunction: return "makefunc";
        case Op::LoadClassName: return "load.classname";
        case Op::I64Const:    return "i64.const";
        case Op::IntLoad:     return "int.load";
        case Op::IntUnbox:    return "int.unbox";
        case Op::IntStore:    return "int.store";
        case Op::IntAddOvf:   return "int.add.ovf";
        case Op::IntSubOvf:   return "int.sub.ovf";
        case Op::IntMulOvf:   return "int.mul.ovf";
        case Op::IntNegOvf:   return "int.neg.ovf";
        case Op::IntCmp:      return "int.cmp";
        case Op::RangeGuard:  return "range.guard";
        case Op::RangeNext:   return "range.next";
        case Op::RangeBound:  return "range.bound";
        case Op::Nop:         return "nop";
        case Op::SlotTake:    return "slot.take";
        case Op::SlotPut:     return "slot.put";
        case Op::UnwindLine:  return "unwind.line";
        case Op::F64Const:    return "f64.const";
        case Op::FloatLoad:   return "float.load";
        case Op::FloatUnbox:  return "float.unbox";
        case Op::FloatStore:  return "float.store";
        case Op::FloatAdd:    return "float.add";
        case Op::FloatSub:    return "float.sub";
        case Op::FloatMul:    return "float.mul";
        case Op::FloatDiv:    return "float.div";
        case Op::FloatPow:    return "float.pow";
        case Op::FloatNeg:    return "float.neg";
        case Op::FloatFromI64: return "float.from.i64";
        case Op::IntBox:      return "int.box";
        case Op::FloatBox:    return "float.box";
        case Op::ReturnFloat: return "ret.float";
        case Op::CallFloat:   return "call.float";
        case Op::FloatHeld:   return "float.held";
        case Op::ListGet:     return "list.get";
        case Op::ListSet:     return "list.set";
        case Op::ListGet2Float: return "list.get2.float";
        case Op::CallInt:     return "call.int";
        case Op::IntAnd:      return "int.and";
        case Op::IntOr:       return "int.or";
        case Op::IntXor:      return "int.xor";
        case Op::IntBitNot:   return "int.bitnot";
        case Op::IntLShift:   return "int.lshift";
        case Op::IntRShift:   return "int.rshift";
        case Op::IntRecur:    return "int.recur";
        case Op::ReturnInt:   return "ret.int";
        case Op::IntBail:     return "int.bail";
        case Op::IntPropagate: return "int.propagate";
    }
    return "?";
}

static const char* own_name(Ownership o) {
    switch (o) {
        case Ownership::Owned:       return "owned";
        case Ownership::Borrowed:    return "borrowed";
        case Ownership::AlwaysNull:  return "null";
        case Ownership::NotAnObject: return "-";
        case Ownership::Unknown:     return "unknown";
    }
    return "?";
}

std::string to_string(const Module& m) {
    std::ostringstream o;
    o << "; module " << m.source_file << "\n";
    for (const Function& f : m.functions) {
        o << "\nfunc " << f.name << "(";
        for (std::size_t i = 0; i < f.params.size(); ++i)
            o << (i ? ", " : "") << f.params[i];
        o << ")";
        if (!f.locals.empty()) {
            o << "  ; locals:";
            for (const std::string& l : f.locals) o << " " << l;
        }
        if (!f.cellvars.empty()) {
            o << "  ; cells:";
            for (const std::string& l : f.cellvars) o << " " << l;
        }
        if (!f.freevars.empty()) {
            o << "  ; free:";
            for (const std::string& l : f.freevars) o << " " << l;
        }
        if (!f.float_locals.empty()) {
            o << "  ; floats:";
            for (const std::string& l : f.float_locals) o << " " << l;
        }
        if (f.float_ret) o << "  ; floatret";
        if (f.float_direct) o << "  ; direct:" << f.direct_params;
        if (f.int_direct) {
            o << "  ; intdirect";
            for (const std::string& nm : f.int_free) o << " " << nm;
        }
        o << "\n";
        for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
            const Block& b = f.blocks[bi];
            o << "  " << (b.label.empty() ? "bb" + std::to_string(bi) : b.label) << ":\n";
            for (const Instr& in : b.instrs) {
                o << "    ";
                if (in.result) o << "%" << in.result->id << " = ";
                o << op_name(in.op);
                if (in.op == Op::MakeGenexp || in.op == Op::MakeGenFunc) {
                    // The marshalled code object is arbitrary BYTES. The IR
                    // dump is a text artifact that tools read and diff, so it
                    // carries the blob's size, never its contents -- printing
                    // it raw made the listing invalid UTF-8.
                    o << " <code " << in.text.size() << " bytes>";
                } else if (!in.text.empty()) {
                    // Escape control bytes. Printing raw made the listing
                    // unparseable, not merely ugly: a string constant holding
                    // a NUL ('a\\x00b') truncated the line, so every static
                    // tool reading this dump saw a block with no terminator
                    // and misattributed everything after it. That produced 12
                    // phantom "0 terminators" and a pile of phantom leaks.
                    // Same class as the <code N bytes> case just above.
                    o << " \"";
                    for (unsigned char c : in.text) {
                        switch (c) {
                            case '"':  o << "\\\""; break;
                            case '\\': o << "\\\\"; break;
                            case '\n': o << "\\n";  break;
                            case '\r': o << "\\r";  break;
                            case '\t': o << "\\t";  break;
                            default:
                                // ASCII-only, deliberately. A bytes literal
                                // can hold 0xff, which is not valid UTF-8, and
                                // a reader decoding this dump as text dies on
                                // it. Non-ASCII text is less readable as \xNN
                                // but the listing always parses.
                                if (c < 0x20 || c >= 0x7f) {
                                    char b[8];
                                    std::snprintf(b, sizeof b, "\\x%02x", c);
                                    o << b;
                                } else {
                                    o << (char)c;
                                }
                        }
                    }
                    o << "\"";
                }
                if (in.op == Op::Phi) {
                    for (std::size_t i = 0; i < in.args.size(); ++i)
                        o << (i ? ", " : " ") << "[%" << in.args[i].id << ", bb"
                          << in.phi_blocks[i] << "]";
                } else {
                    for (const Value& a : in.args) o << " %" << a.id;
                }
                for (std::uint32_t sid : in.stolen) o << " steals:%" << sid;
                if (in.has_imm) o << " #" << in.imm;
                if (in.op == Op::Br) o << " -> bb" << in.target;
                if (in.op == Op::CondBr)
                    o << " -> bb" << in.target << ", bb" << in.target_else;
                if (in.op == Op::IterNext)
                    o << " -> body bb" << in.target << ", done bb" << in.target_else;
                if (in.op == Op::IntLoad || in.op == Op::IntUnbox
                    || in.op == Op::IntAddOvf
                    || in.op == Op::IntSubOvf || in.op == Op::IntMulOvf
                    || in.op == Op::IntNegOvf
                    || in.op == Op::FloatLoad || in.op == Op::FloatUnbox
                    || in.op == Op::FloatDiv || in.op == Op::FloatPow
                    || in.op == Op::CallFloat)
                    o << " -> ok bb" << in.target << ", deopt bb" << in.target_else;
                if (in.op == Op::ListGet2Float)
                    o << " -> hit bb" << in.target << ", miss bb"
                      << in.target_else;
                if (in.op == Op::RangeNext)
                    o << " -> body bb" << in.target << ", done bb" << in.target_else;
                if (in.result && in.result_ownership != Ownership::NotAnObject)
                    o << "  ; " << own_name(in.result_ownership);
                if (in.on_error) {
                    // 0xFFFFFFFF marks "needs an error edge, not yet built".
                    // Printing it as a block number would imply a target that
                    // does not exist.
                    if (*in.on_error == 0xFFFFFFFFu) o << "  ; may raise (error edge TODO)";
                    else o << "  ; on_error -> bb" << *in.on_error;
                }
                if (in.loc_err)
                    o << "  ; loc_err -> bb" << *in.loc_err;
                o << "\n";
            }
        }
    }
    return o.str();
}

}  // namespace pyc::ir
