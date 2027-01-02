// Typed AST -> typed SSA IR (INTERFACES.md §2 -> §3).
//
// Three things this must never become, per A3's directive:
//
//   * a dispatch chain on node-kind or method-name STRINGS. Dispatch is
//     std::visit over the generated variants, so a node kind CPython adds
//     stops the build (I4) instead of falling through an if-else chain.
//   * a special case per builtin. print/len/sum are not known here at all;
//     they are ordinary global loads followed by a call, which is why they
//     cannot diverge from each other the way the old tree's did.
//   * unboxed without proof. Nothing here unboxes: every value is a boxed
//     PyObject* obtained from a §4 symbol. I2 requires the boxed path to stay
//     correct beneath any future unboxing, so it is built first.
#include "pyc/ast/generated.hpp"
#include "pyc/ast/generated_walk.hpp"
#include "pyc/genexp.hpp"
#include "pyc/ir/ir.hpp"
#include "pyc/rt/capi.hpp"

#include <string>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstdint>
#include <bit>
#include <functional>
#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <utility>

namespace pyc {
// Locals provably holding only ints, and so eligible to live in a machine
// register. Reported by PYC_DUMP_INTLOCALS while the analysis is being
// validated against the corpus, ahead of anything depending on it.
std::set<std::string> int_locals(const std::vector<std::string>&,
                                 const std::vector<pyc::ast::stmt>&,
                                 const std::set<std::string>&,
                                 const std::set<std::string>&);
std::set<std::string> float_locals(const std::vector<std::string>&,
                                   const std::vector<pyc::ast::stmt>&,
                                   const std::set<std::string>&,
                                   const std::set<std::string>&,
                                   const std::set<std::string>&);
std::vector<std::string> function_locals(const std::vector<std::string>&,
                                        const std::vector<pyc::ast::stmt>&);
std::set<std::string> nested_reads(const std::vector<pyc::ast::stmt>&);
std::set<std::string> declared_nonlocals(const std::vector<pyc::ast::stmt>&);
std::set<std::string> declared_globals(const std::vector<pyc::ast::stmt>&);
std::set<std::string> all_reads(const std::vector<pyc::ast::stmt>&);
std::set<std::string> classcell_reads(const std::vector<pyc::ast::stmt>&);
std::set<std::string> all_writes(const std::vector<pyc::ast::stmt>&);
std::set<std::string> nested_reads_expr(const pyc::ast::expr&);
std::set<std::string> comp_only_locals(const std::vector<std::string>&,
                                      const std::vector<pyc::ast::stmt>&);
std::set<std::string> walrus_writes(const pyc::ast::expr&);
}

namespace pyc {
namespace {

using namespace pyc::ast;
using pyc::rt::Ownership;

class Lowerer {
public:
    Lowerer(ir::Module& m, DiagnosticSink& d,
            const std::vector<GenexpEntry>& gx,
            const std::vector<FuncCodeEntry>& fc,
            const std::vector<AnnotationEntry>& an)
        : mod_(m), diags_(d), genexps_(gx), func_codes_(fc), annotations_(an) {}

    // Generator expressions carry a code object CPython compiled at build
    // time, keyed by source position (rebuild/GENERATORS.md).
    const std::vector<GenexpEntry>& genexps_;
    const GenexpEntry* find_genexp(const SourceLoc& loc) const {
        for (const GenexpEntry& g : genexps_)
            if (g.line == loc.line && g.col == loc.col) return &g;
        return nullptr;
    }

    // Canonical annotation strings for the STRING annotation format (from
    // __future__ import annotations). Keyed by the annotation's source
    // position so __annotate__ can look one up instead of evaluating it.
    const std::vector<AnnotationEntry>& annotations_;
    const AnnotationEntry* find_annotation(const SourceLoc& loc) const {
        for (const AnnotationEntry& a : annotations_)
            if (a.line == loc.line && a.col == loc.col) return &a;
        return nullptr;
    }

    // Ordinary functions: CPython's code object, keyed by qualname and
    // position. The native body still runs. The code object is installed
    // only when its localsplus names are the same set as ours, and then the
    // slots are renumbered into that order so f_code and the frame agree.
    const std::vector<FuncCodeEntry>& func_codes_;
    struct FuncKey {
        std::string qual;
        int line = 0;
        int end_col = 0;
        bool operator<(const FuncKey& o) const {
            if (qual != o.qual) return qual < o.qual;
            if (line != o.line) return line < o.line;
            return end_col < o.end_col;
        }
    };
    std::map<FuncKey, std::vector<std::size_t>> func_ix_;
    bool func_ix_ready_ = false;

    void prep_func_ix() {
        if (func_ix_ready_) return;
        func_ix_ready_ = true;
        for (std::size_t i = 0; i < func_codes_.size(); ++i) {
            const FuncCodeEntry& e = func_codes_[i];
            func_ix_[FuncKey{e.qual, e.line, e.end_col}].push_back(i);
        }
    }

    static bool same_names(std::vector<std::string> a, std::vector<std::string> b) {
        if (a.size() != b.size()) return false;
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
        return a == b;
    }

    static bool layout_ok(const FuncCodeEntry& fc,
                          const std::vector<std::string>& pyc_locals,
                          const std::vector<std::string>& freevars,
                          const std::vector<std::string>& params) {
        if (!same_names(pyc_locals, fc.locals) || !same_names(freevars, fc.freevars))
            return false;
        if (fc.freevars.size() > fc.locals.size() || fc.locals.size() < params.size())
            return false;
        for (std::size_t i = 0; i < params.size(); ++i)
            if (fc.locals[i] != params[i]) return false;
        std::size_t base = fc.locals.size() - fc.freevars.size();
        for (std::size_t i = 0; i < fc.freevars.size(); ++i)
            if (fc.locals[base + i] != fc.freevars[i]) return false;
        return true;
    }

    // Pops the next code object for this function. An exact (qual, line,
    // end_col) hit wins. Otherwise a sole remaining entry for that qualname
    // and line is used, so an end-column mismatch does not keep the stub
    // when the function is unambiguous.
    const FuncCodeEntry* take_func_code(const std::string& qual, int line, int end_col) {
        prep_func_ix();
        auto pop = [&](const FuncKey& k) -> const FuncCodeEntry* {
            auto it = func_ix_.find(k);
            if (it == func_ix_.end() || it->second.empty()) return nullptr;
            std::size_t i = it->second.front();
            it->second.erase(it->second.begin());
            return &func_codes_[i];
        };
        if (const FuncCodeEntry* e = pop(FuncKey{qual, line, end_col})) return e;
        const FuncKey* only = nullptr;
        int n = 0;
        for (const auto& kv : func_ix_) {
            if (kv.second.empty() || kv.first.qual != qual || kv.first.line != line)
                continue;
            only = &kv.first;
            n++;
        }
        if (n == 1) return pop(*only);
        return nullptr;
    }

    static int slot_named(const std::vector<std::string>& names, const std::string& want) {
        for (std::size_t i = 0; i < names.size(); ++i)
            if (names[i] == want) return (int)i;
        return -1;
    }

    void nested_scope_ranges(const std::vector<stmt>& body,
                             std::vector<std::pair<int, int>>& out) {
        for (const stmt& s : body) {
            std::visit(ov{
                [&](const FunctionDef& n) {
                    out.push_back({n.loc.line,
                                   n.loc.end_line ? n.loc.end_line : n.loc.line});
                },
                [&](const AsyncFunctionDef& n) {
                    out.push_back({n.loc.line,
                                   n.loc.end_line ? n.loc.end_line : n.loc.line});
                },
                [&](const ClassDef& n) {
                    out.push_back({n.loc.line,
                                   n.loc.end_line ? n.loc.end_line : n.loc.line});
                },
                [&](const If& n) {
                    nested_scope_ranges(n.body, out);
                    nested_scope_ranges(n.orelse, out);
                },
                [&](const While& n) {
                    nested_scope_ranges(n.body, out);
                    nested_scope_ranges(n.orelse, out);
                },
                [&](const For& n) {
                    nested_scope_ranges(n.body, out);
                    nested_scope_ranges(n.orelse, out);
                },
                [&](const AsyncFor& n) {
                    nested_scope_ranges(n.body, out);
                    nested_scope_ranges(n.orelse, out);
                },
                [&](const With& n) { nested_scope_ranges(n.body, out); },
                [&](const AsyncWith& n) { nested_scope_ranges(n.body, out); },
                [&](const Try& n) {
                    nested_scope_ranges(n.body, out);
                    nested_scope_ranges(n.orelse, out);
                    nested_scope_ranges(n.finalbody, out);
                    for (const excepthandler& h : n.handlers)
                        nested_scope_ranges(std::get<ExceptHandler>(h.v).body, out);
                },
                [&](const TryStar& n) {
                    nested_scope_ranges(n.body, out);
                    nested_scope_ranges(n.orelse, out);
                    nested_scope_ranges(n.finalbody, out);
                    for (const excepthandler& h : n.handlers)
                        nested_scope_ranges(std::get<ExceptHandler>(h.v).body, out);
                },
                [&](const Match& n) {
                    for (const match_case& c : n.cases)
                        nested_scope_ranges(c.body, out);
                },
                [&](const AnnAssign&) {}, [&](const Assert&) {},
                [&](const Assign&) {}, [&](const AugAssign&) {},
                [&](const Break&) {}, [&](const Continue&) {},
                [&](const Delete&) {}, [&](const Expr&) {},
                [&](const Global&) {}, [&](const Import&) {},
                [&](const ImportFrom&) {}, [&](const Nonlocal&) {},
                [&](const Pass&) {}, [&](const Raise&) {},
                [&](const Return&) {}, [&](const TypeAlias&) {},
            }, s.v);
        }
    }

    bool lower_module(const ast::mod& node) {
        const Module* mm = std::get_if<Module>(&node.v);
        if (!mm) return err("only a module can be compiled", "mod", {});
        // Which module names are a single unreplaced function. A call can
        // take that function's double only when the name still means it.
        note_float_scope(mm->body, true);
        mod_.functions.push_back(ir::Function{.name="__main__", .next_value=1});
        fn_idx_ = mod_.functions.size() - 1;
        cur()->blocks.push_back(ir::Block{"entry", {}});
        blk_ = 0;
        // Whole-module flag: inherited by every nested scope's __annotate__.
        str_annotations_ = future_annotations_enabled(mm->body);
        // Bound BEFORE the first statement runs. Measured: CPython answers
        // True to `"__annotate__" in vars(module)` even on the line above the
        // first annotation, and __annotations__ is CACHED on first access, so
        // binding it late produced a permanently empty dict for any module
        // that reads its own annotations.
        AnnItems mann;
        collect_annotations(mm->body, mann);
        if (!emit_annotate(mann, {})) return false;
        if (!mm->body.empty()) {
            const Expr* e = std::get_if<Expr>(&mm->body.front().v);
            if (e) {
                const Constant* c = std::get_if<Constant>(&e->value->v);
                if (c && std::holds_alternative<ConstStr>(c->value.v)) {
                    bool ok = true;
                    ir::Value doc = lower_expr(*e->value, &ok);
                    if (!ok) return false;
                    store_name("__doc__", doc, e->loc);
                }
            }
        }
        for (const stmt& s : mm->body)
            if (!lower_stmt(s)) return false;
        emit(ir::Instr{ir::Op::Return, {}, std::nullopt,
                       Ownership::NotAnObject, "", 0, 0, {}, std::nullopt});
        return true;
    }

private:
    ir::Module& mod_;
    DiagnosticSink& diags_;
    // An INDEX, not a pointer: mod_.functions grows while a nested def is
    // lowered, and a raw pointer into a vector that reallocates is a
    // use-after-free. ASAN caught exactly that here.
    std::size_t fn_idx_ = 0;
    // True when this module was compiled with `from __future__ import
    // annotations`: every scope in the module (nested ones included) then keeps
    // annotations as their canonical source string rather than evaluating
    // them. Detected once at module level; inherited by all nested scopes.
    bool str_annotations_ = false;
    // Named cur() rather than fn(): lower_call has a local `fn` holding the
    // callable, and a shadowed accessor there compiles into a call on a Value.
    ir::Function*       cur()       { return &mod_.functions[fn_idx_]; }
    const ir::Function* cur() const { return &mod_.functions[fn_idx_]; }
    std::size_t blk_ = 0;
    // name -> slot, for the function currently being lowered. Empty at module
    // level, where every name is a global.
    std::map<std::string, std::uint32_t> locals_;
    std::set<std::string> int_locals_;
    std::set<std::string> float_locals_;
    // Module-level function names a float call may target. One def, and
    // nothing else stores, deletes, or star-imports over the name.
    struct FloatBind { int defs = 0; bool killed = false; };
    std::map<std::string, FloatBind> float_bind_;
    bool float_bind_all_killed_ = false;
    std::map<std::string, std::size_t> float_fn_;
    // Qualifying integer functions, registered only after their framed body
    // is lowered, so a self-call inside that body stays an object call.
    std::map<std::string, std::size_t> int_fn_;
    std::map<std::string, ir::Value> live_i64_;
    std::map<std::string, std::pair<std::int64_t, std::int64_t>> int_bounds_;
    std::vector<std::optional<std::int64_t>> loop_trips_;
    // Proved range of a `for i in range(...)` index. The for assigns that
    // name, so the pre-loop bound is not put back when the scope ends: a
    // const-range proof stays, and without one the name keeps no bound.
    // loop_trips_ applies only while the body is lowered.
    struct RangeBoundScope {
        Lowerer& L;
        RangeBoundScope(Lowerer& l, const std::string& name, bool have,
                        std::int64_t lo, std::int64_t hi, std::int64_t trip)
            : L(l) {
            if (have) {
                L.int_bounds_[name] = {lo, hi};
                L.loop_trips_.push_back(trip);
            } else {
                L.int_bounds_.erase(name);
                L.loop_trips_.push_back(std::nullopt);
            }
        }
        ~RangeBoundScope() {
            if (!L.loop_trips_.empty()) L.loop_trips_.pop_back();
        }
    };
    // Boxed clone / deopt re-lowers the same statements and must not publish
    // the bound map it mutates while doing that.
    struct BoundSave {
        Lowerer& L;
        std::map<std::string, std::pair<std::int64_t, std::int64_t>> bounds;
        std::vector<std::optional<std::int64_t>> trips;
        explicit BoundSave(Lowerer& l)
            : L(l), bounds(l.int_bounds_), trips(l.loop_trips_) {}
        ~BoundSave() {
            L.int_bounds_ = std::move(bounds);
            L.loop_trips_ = std::move(trips);
        }
    };
    bool force_boxed_ints_ = false;
    std::vector<const std::vector<stmt>*> body_stk_;
    std::vector<std::size_t> stmt_idx_;
    struct I64Phi {
        std::uint32_t head = 0;
        std::string name;
        std::size_t instr_idx = 0;
        ir::Value phi;
    };
    std::vector<I64Phi> i64_phis_;
    std::uint32_t range_n_ = 0;
    std::string range_ctr_;
    // While set, every emitted instruction updates the frame's location
    // quietly (traceback caret, no LINE event). See quiet_loc in ir.hpp:
    // the comprehension's entry machinery has no counterpart in CPython 3.14
    // (PEP 709 inlines the loop into the caller).
    bool quiet_locs_ = false;
    // Set while a fused `sum`/`min`/`max` loop body is being lowered. A
    // NESTED genexpr consumed by such a loop cannot get its own synthetic
    // function created inside the outer loop's unwind pads without a
    // dominator violation -- so the inner one falls back to the real
    // generator. Matmul's `sum(...)` is never nested, so this never
    // touches the perf target.
    bool in_fused_loop_ = false;
    // Names in THIS function whose slot holds a cell: either a local something
    // nested reads (a cellvar) or a name inherited from an enclosing function
    // (a freevar). Both are read with cell.get rather than load.local.
    std::map<std::string, std::uint32_t> cells_;
    // Comprehension targets with no other binding. Outside the comp, a load
    // is LOAD_GLOBAL / LOAD_NAME (NameError), not a read of the fast slot.
    std::set<std::string> comp_only_;
    // Targets of comps currently being lowered inline. Loads of these names
    // see the fast slot even when the name is comp-only.
    std::set<std::string> comp_fast_;
    // One entry per inlined comp, outer first. A landing pad puts every
    // snapshot back (inner comp first) before it decrefs the owned tuples.
    struct SlotSnap {
        std::uint32_t slot = 0;
        ir::Value token;
    };
    struct CompRestore {
        SourceLoc loc;
        std::vector<SlotSnap> slots;
    };
    std::vector<CompRestore> comp_restores_;
    // Enclosing functions' cell maps, outermost first. A free name resolves by
    // searching outward, which is what makes capture work at any depth.
    std::vector<std::map<std::string, std::uint32_t>> enclosing_cells_;

    static SourceLoc expr_loc(const expr& e) {
        SourceLoc loc;
        std::visit(ov{
            [&](const Attribute& n){ loc = n.loc; }, [&](const Await& n){ loc = n.loc; },
            [&](const BinOp& n){ loc = n.loc; }, [&](const BoolOp& n){ loc = n.loc; },
            [&](const Call& n){ loc = n.loc; }, [&](const Compare& n){ loc = n.loc; },
            [&](const Constant& n){ loc = n.loc; }, [&](const Dict& n){ loc = n.loc; },
            [&](const DictComp& n){ loc = n.loc; }, [&](const FormattedValue& n){ loc = n.loc; },
            [&](const GeneratorExp& n){ loc = n.loc; }, [&](const IfExp& n){ loc = n.loc; },
            [&](const Interpolation& n){ loc = n.loc; }, [&](const JoinedStr& n){ loc = n.loc; },
            [&](const Lambda& n){ loc = n.loc; }, [&](const List& n){ loc = n.loc; },
            [&](const ListComp& n){ loc = n.loc; }, [&](const Name& n){ loc = n.loc; },
            [&](const NamedExpr& n){ loc = n.loc; }, [&](const Set& n){ loc = n.loc; },
            [&](const SetComp& n){ loc = n.loc; }, [&](const Slice& n){ loc = n.loc; },
            [&](const Starred& n){ loc = n.loc; }, [&](const Subscript& n){ loc = n.loc; },
            [&](const TemplateStr& n){ loc = n.loc; }, [&](const Tuple& n){ loc = n.loc; },
            [&](const UnaryOp& n){ loc = n.loc; }, [&](const Yield& n){ loc = n.loc; },
            [&](const YieldFrom& n){ loc = n.loc; },
        }, e.v);
        return loc;
    }
    bool err(std::string msg, std::string construct, SourceLoc loc) {
        diags_.report(Diagnostic{Diagnostic::Severity::Error, std::move(msg),
                                 std::move(loc), std::move(construct), {}});
        return false;
    }
    // I1: a construct we cannot lower is a hard error naming it and its line,
    // never a silent skip. This is what makes a coverage gap show up as a P2
    // COMPILE_ERROR in the harness rather than a P0 wrong answer.
    bool unsupported(const char* what, const SourceLoc& loc) {
        return err(std::string("cannot compile ") + what + " yet", what, loc);
    }
    // C18: a float candidate this function reads as a machine double. Only a
    // bare Name in the float-candidate set counts -- name-level static
    // detection, so a call result, attribute, or constant operand is unseen.
    const Name* float_cand(const expr& e) const {
        const Name* n = std::get_if<Name>(&e.v);
        if (!n) return nullptr;
        if (!float_locals_.count(n->id) || cells_.count(n->id)) return nullptr;
        return n;
    }
    // C18: `is` / `is not` / `id()` observing a float candidate. A Warning,
    // never an Error -- compilation proceeds (CollectingSink sets error_ only
    // for Error). It names both implications: float identity is not reliably
    // observable, and the object read forces a box that gives up the unboxed
    // -float fast path. `is None` / `is not None` is the None-check idiom and
    // is filtered by the callers, not here.
    void warn_float_identity_op(const char* op, const std::string& cand,
                                const SourceLoc& loc) {
        std::string msg = std::string(op) + " on float candidate '" + cand
            + "': float identity is not reliably observable across operations "
              "(correctness), and reading a float as an object forces boxing "
              "that gives up the unboxed-float fast path (performance); use "
              "== for value comparison";
        diags_.report(Diagnostic{Diagnostic::Severity::Warning, std::move(msg),
                                 loc, "identity", {}});
    }
    void warn_float_identity(const expr& a, const expr& b, const SourceLoc& loc) {
        auto is_none = [](const expr& e) {
            const Constant* c = std::get_if<Constant>(&e.v);
            return c && std::holds_alternative<ConstNone>(c->value.v);
        };
        if (is_none(a) || is_none(b)) return;   // None-check idiom, not identity
        const Name* cand = float_cand(a);
        if (!cand) cand = float_cand(b);
        if (!cand) return;
        warn_float_identity_op("is/is not", cand->id, loc);
    }

    ir::Value call_capi_imm(const char* symbol, std::vector<ir::Value> args,
                            std::int64_t imm, int imm_pos, const SourceLoc& loc,
                            bool* ok, std::vector<ir::Value> consume = {}) {
        return call_capi(symbol, std::move(args), loc, ok, std::move(consume),
                         imm, imm_pos);
    }

    bool terminated() const {
        const auto& is = cur()->blocks[blk_].instrs;
        return !is.empty() && ir::is_terminator(is.back().op);
    }
    // Anything after a terminator is unreachable, and a block with two
    // terminators is malformed IR that LLVM's verifier rejects outright --
    // the same "Module verification failed" class the old tree hit. Dropping
    // it here is not an optimisation; it is what keeps the IR well-formed
    // when `break` or `continue` ends a block that the enclosing construct
    // then tries to branch out of.
    void emit(ir::Instr i) {
        if (terminated()) return;
        if (quiet_locs_) i.quiet_loc = true;
        // A loud location update (every non-phi instruction with a line, except
        // AddTraceback and quiet_loc -- see codegen emit_location) can report
        // -2: the trace callback RAISED, or the f_lineno setter rejected a
        // debugger jump. CPython routes a trace-function error to the eval
        // loop's error: label, so the update needs its OWN error edge. It must
        // be separate from on_error: on_error keys the INSTRUCTION's result
        // check, and some calls return NULL legitimately (PyErr_GetHandledException:
        // nothing is being handled). Routing the -2 through on_error made
        // codegen's check() misroute that valid NULL into a pad and silently
        // drop the raise. Where an on_error pad already exists (a may_raise
        // call, built at this same point in call_capi) it is reused: the owned
        // set on a -2 (the call never ran) equals the set on its NULL return.
        if (i.loc.line > 0 && i.op != ir::Op::Phi && !i.quiet_loc
            && i.op != ir::Op::AddTraceback && !i.loc_err && !in_pad_)
            i.loc_err = i.on_error.value_or(make_landing_pad(i.loc));
        cur()->blocks[blk_].instrs.push_back(std::move(i));
    }

    // Loop back edge: a branch back to the loop head. CPython fires one LINE
    // event for the re-entered line on every backward edge -- same line or
    // not (the legacy jump handler fires the unchanged line) -- so the
    // runtime force-fires this location update (pyc_rt_set_lasti_be).
    void emit_backedge(std::uint32_t head, const SourceLoc& loc) {
        ir::Instr b{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                    "", head, 0, loc, std::nullopt};
        b.backedge = true;
        emit(std::move(b));
    }

    // Every call goes through §4's table, so ownership is never guessed.
    // `consume` names the temporaries this expression created and is done
    // with. Passing a value does NOT consume it -- a borrowed argument stays
    // live, which is why a list survives across every SetItem.
    //
    // `imm_pos` is where a non-object immediate sits in the C signature.
    // Without it, steal lookups use the wrong parameter index:
    // PyList_SetItem(list, index, item) steals param 2, but the IR carries
    // the index out-of-band, so item would be checked as param 1 and its
    // stolen reference wrongly released -- a double free.
    ir::Value call_capi(const char* symbol, std::vector<ir::Value> args,
                        const SourceLoc& loc, bool* ok,
                        std::vector<ir::Value> consume = {},
                        std::int64_t imm = 0, int imm_pos = -1,
                        bool pad = true) {
        const rt::CApiSymbol* sym = rt::lookup(symbol);
        if (!sym) {
            *ok = err(std::string("no C-API contract recorded for '") + symbol
                      + "'; lowering may not emit it (INTERFACES §4)", symbol, loc);
            return {};
        }
        if (!sym->emittable()) {
            *ok = err(std::string("C-API symbol '") + symbol + "' is not emittable: "
                      + (sym->banned ? std::string(sym->ban_reason)
                                     : std::string("its ownership contract is unrecorded")),
                      symbol, loc);
            return {};
        }
        // The table records the true C arity. Emitting the wrong number of
        // arguments produces an LLVM declaration that disagrees with the real
        // function, and the callee then reads garbage -- PyNumber_Power takes
        // (base, exp, modulus) and a two-argument call segfaults. Checking
        // here turns that entire class into a compile-time diagnostic.
        int passed = (int)args.size() + (imm_pos >= 0 ? 1 : 0);
        if (passed != sym->arity) {
            *ok = err(std::string("internal: '") + symbol + "' takes "
                      + std::to_string(sym->arity) + " argument(s), lowering "
                      "passed " + std::to_string(passed), symbol, loc);
            return {};
        }
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        ir::Instr in{ir::Op::CallCApi, args, out, sym->returns, symbol,
                     0, 0, loc, std::nullopt};
        in.imm = imm;
        in.has_imm = (imm_pos >= 0);
        // Record the steals on the instruction itself, from the same table
        // that drives the forget() below, so the IR dump says so.
        for (std::size_t i = 0; i < args.size(); ++i) {
            int cp = (imm_pos >= 0 && (int)i >= imm_pos) ? (int)i + 1 : (int)i;
            if (sym->steals_param(cp)) in.stolen.push_back(args[i].id);
        }
        // pad = false is for cleanup sequences that must run from INSIDE a
        // landing pad (the except-name unbind): a pad would re-run
        // pop_open_handlers for the entry being cleaned and recurse. Call
        // sites that pass false are op-by-op failure-free by construction.
        if (sym->may_raise && pad)
            in.on_error = make_landing_pad(loc, /*add_tb=*/true, /*fire_exc=*/true);
        emit(std::move(in));

        // A stolen reference now belongs to the callee: drop it from the live
        // set WITHOUT a decref.
        for (std::size_t i = 0; i < args.size(); ++i) {
            int cpos = (imm_pos >= 0 && (int)i >= imm_pos) ? (int)i + 1 : (int)i;
            if (sym->steals_param(cpos)) forget(args[i]);
        }
        for (const ir::Value& c : consume) if (owns(c)) release(c, loc);
        *ok = true;
        return out;
    }

    // Exact-list subscript. Not a C-API table symbol: call_capi cannot
    // emit it. rc 1 is the slot, rc 0 falls through to GetItem/SetItem
    // inside the opcode, rc -1 takes on_error and does not also call.
    // The value passed to a set is not stolen.
    ir::Value emit_list_get(const ir::Value& obj, const ir::Value& key,
                            const SourceLoc& loc, bool* ok,
                            std::vector<ir::Value> consume = {}) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        ir::Instr in{ir::Op::ListGet, {obj, key}, out, Ownership::Owned, "",
                     0, 0, loc, std::nullopt};
        in.on_error = make_landing_pad(loc);
        emit(std::move(in));
        for (const ir::Value& c : consume) if (owns(c)) release(c, loc);
        *ok = true;
        return out;
    }

    bool emit_list_set(const ir::Value& obj, const ir::Value& key,
                       const ir::Value& val, const SourceLoc& loc, bool* ok,
                       std::vector<ir::Value> consume = {}) {
        ir::Instr in{ir::Op::ListSet, {obj, key, val}, std::nullopt,
                     Ownership::NotAnObject, "", 0, 0, loc, std::nullopt};
        in.on_error = make_landing_pad(loc);
        emit(std::move(in));
        for (const ir::Value& c : consume) if (owns(c)) release(c, loc);
        *ok = true;
        return true;
    }

    // --- blocks ------------------------------------------------------------

    std::uint32_t new_block(std::string label) {
        cur()->blocks.push_back(ir::Block{std::move(label), {}});
        return static_cast<std::uint32_t>(cur()->blocks.size() - 1);
    }
    void set_block(std::uint32_t b) { blk_ = b; }

    // A landing pad releases exactly the temporaries this statement has taken
    // ownership of so far, then returns failure. Building it per call site
    // keeps the released set exact; identical pads are a later merge pass.
    //
    // This is the whole reason error edges exist: without it every raised
    // exception leaks whatever the statement was holding, which is the old
    // tree's frame-leak class reintroduced.
    // Blocks that handle an exception rather than propagating it. A landing
    // pad inside a try must reach the handler dispatch, not leave the
    // function -- that is the whole difference between `try` and no `try`.
    std::vector<std::uint32_t> try_stack_;
    // True while make_landing_pad is building a pad. emit() gives every loud
    // location-stamped instruction an error edge (a trace callback that
    // raises must route to a pad, not fall through), and a pad must never
    // build a pad for the instructions it emits: the pad's calls are
    // pad=false by construction, and recursing re-runs pop_open_handlers on
    // the entry being cleaned.
    bool in_pad_ = false;

    // add_tb = false for pads that ROUTE an exception the frame already
    // annotated: a successful bare re-raise, a with-cleanup that does not
    // suppress, a finally that re-raises, or a dispatch no-match. CPython
    // appends one traceback entry per frame at the error: label -- where
    // the failure or the raise was detected in this frame -- and its
    // exception_unwind (handler lookup) runs without a second pass. The
    // error-edge pads keep the entry; these would duplicate it.
    // fire_exc: whether this pad fires the 'exception' trace event on entry.
    // It defaults to add_tb, and for every pad the two are the same fact: a pad
    // that ADDS a traceback entry is one where an exception is THROWN in this
    // frame (a fresh raise, a failing op, or one arriving from a callee) --
    // CPython's PY_MONITORING_EVENT_RAISE / STOP_ITERATION -> legacy
    // PyTrace_EXCEPTION mapping fires exactly there. A pad that merely ROUTES
    // an exception the frame already threw (a bare re-raise, a with-cleanup
    // that does not suppress, a finally that re-raises, a dispatch no-match)
    // adds no entry and fires no event: RERAISE is not mapped. Pass fire_exc
    // explicitly only to override the add_tb rule.
    std::uint32_t make_landing_pad(const SourceLoc& loc, bool add_tb = true,
                                   std::optional<bool> fire_exc = std::nullopt) {
        std::uint32_t here = blk_;
        std::uint32_t pad = new_block("unwind." + std::to_string(pad_n_++));
        set_block(pad);
        bool saved_pad = in_pad_;
        in_pad_ = true;
        if (fire_exc.value_or(add_tb))
            emit(ir::Instr{ir::Op::FireException, {}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
        // Inlined comprehensions swapped fast slots for the loop. Put them
        // back before this pad drops the snapshot tuples (those tuples are
        // in owned_). Inner comps are restored first, then the outer one,
        // so a nested target ends on the value the outermost comp saved.
        //
        // CPython's exception-table cleanup is a line start of its own. It
        // fires one LINE event per comp, at that comp's line, while the
        // slots still hold the iteration values, and only then STORE_FASTs
        // the snapshot. A nested comp therefore fires twice: the inner
        // event sees every loop name, the outer event sees the inner names
        // already put back. The line is the comp's, not the instruction
        // that raised (a multi-line comp cleans up on its first line).
        for (auto rit = comp_restores_.rbegin(); rit != comp_restores_.rend(); ++rit) {
            if (!rit->slots.empty() && rit->loc.line > 0) {
                ir::Instr u{ir::Op::UnwindLine, {}, std::nullopt,
                            Ownership::NotAnObject, "", 0, 0, {}, std::nullopt};
                u.imm = rit->loc.line;
                u.has_imm = true;
                emit(std::move(u));
            }
            for (auto sit = rit->slots.rbegin(); sit != rit->slots.rend(); ++sit) {
                emit(ir::Instr{ir::Op::SlotPut, {sit->token}, std::nullopt,
                               Ownership::NotAnObject, "", sit->slot, 0, loc,
                               std::nullopt});
            }
        }
        // One decref per ENTRY, not per id. owned_ is a bag, not a set:
        // mark_owned is an unconditional push_back and forget erases the first
        // match and breaks, so two entries mean two references.
        //
        // This used to de-duplicate by SSA id, because promotion to the frame
        // was a COPY -- mark_owned(v) followed by frame_owned_.push_back(v),
        // one reference in two lists -- and releasing from each emitted two
        // decrefs into one pad. The de-dup masked that double free, but it can
        // only ever be right while nothing holds two GENUINE references, which
        // nothing structurally guaranteed.
        //
        // Promotion is now a MOVE at every site (forget then push), so a value
        // is in exactly one list per reference it holds, and each entry gets
        // its own decref. Do not reintroduce the de-dup: with moves in place it
        // would UNDER-release a value that legitimately holds two references.
        for (auto it = owned_.rbegin(); it != owned_.rend(); ++it)
            emit_decref(*it, loc);
        // An exception leaving an except handler must pop that handler's
        // exc_info, exactly as return/break/continue do via pop_open_handlers.
        // Only the frame-owned decref happened here, and dropping the
        // reference is not the same as popping the stack: CPython's
        // "currently handled exception" stayed set for the rest of the
        // program, so
        //
        //     try:
        //         try: raise ValueError("inner")
        //         except ValueError: raise TypeError("outer")
        //     except TypeError: pass
        //     raise KeyError("later")
        //
        // gave the KeyError a __context__ of ValueError('inner') -- an
        // exception that had been fully handled two statements earlier. Every
        // later raise in the program inherited it, and its traceback claimed
        // "During handling of the above exception, another exception occurred"
        // about something unrelated.
        //
        // The same defect was fixed once for the return path; the unwind path
        // was missed, because there the pad already touched the value and it
        // looked handled.
        //
        // This is only safe because pyc_rt_pop_handled is may_raise = false.
        // While it was marked as raising, call_capi built a landing pad for
        // it, that pad popped handlers, and the compiler recursed until it
        // hung -- diagnosing nothing at all.
        // A failing unbind cannot be reported from a pad (it returns a
        // block, not a status); same convention as the (void)ok above.
        (void)pop_open_handlers(loc);
        if (!try_stack_.empty()) drop_open_handled_exc(loc);
        // Record this frame on every unwind, including a local except.
        // CPython still puts the current frame on e.__traceback__ when
        // `try: raise E except E as e` catches in the same function;
        // previously we only annotated frames that left the function, so
        // dir(e.__traceback__) saw None.
        if (add_tb) {
            emit(ir::Instr{ir::Op::AddTraceback, {}, std::nullopt,
                           Ownership::NotAnObject,
                           fn_idx_ == 0 ? "<module>" : cur()->name,
                           0, 0, loc, std::nullopt});
        }
        if (try_stack_.empty()) {
            // Nothing catches here: release everything the frame holds and
            // propagate on the C-API convention.
            for (auto it = frame_owned_.rbegin(); it != frame_owned_.rend(); ++it)
                emit_decref(*it, loc);
            emit(ir::Instr{ir::Op::ReturnErr, {}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
        } else {
            // frame_owned_ is NOT released: the handler runs inside the same
            // frame and those values are still live for it.
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", try_stack_.back(), 0, loc, std::nullopt});
        }
        in_pad_ = saved_pad;
        set_block(here);
        return pad;
    }

    // --- statements --------------------------------------------------------

    bool lower_stmt(const stmt& s) {
        // Unreachable: this block already ended. emit() drops instructions in
        // a terminated block, but make_landing_pad builds pads in OTHER blocks
        // and those pads still referenced the dropped values -- so
        //
        //     def f():
        //         return 3
        //         raise RuntimeError("unreachable")
        //
        // emitted `call void @Py_DecRef(ptr %v2)` in a pad for a %v2 that was
        // never defined, and the module failed to assemble. Four lines of
        // Python, and it blocked Lib/test/test_compile and test_opcodes.
        //
        // Lowering nothing is also what CPython does with the statement: it is
        // compiled for syntax and never executed.
        if (terminated()) return true;
        // Temporaries do not outlive their statement, so the set an error
        // path must release is exactly what this statement has taken.
        auto saved = owned_;
        owned_.clear();
        bool ok = lower_stmt_inner(s);
        owned_ = saved;
        return ok;
    }

    bool lower_stmt_inner(const stmt& s) {
        bool ok = true;
        std::visit(ov{
            [&](const Expr& e)   { ok = lower_expr_stmt(e); },
            [&](const Assign& a) { ok = lower_assign(a); },
            [&](const Pass& n)   {
                // CPython attributes the fall-through return to this line.
                // A branch or epilogue must not move the line afterwards.
                if (n.loc.line > 0)
                    emit(ir::Instr{ir::Op::Nop, {}, std::nullopt,
                                   Ownership::NotAnObject, "", 0, 0, n.loc,
                                   std::nullopt});
            },
            // Everything else is a diagnostic, one arm each. No generic arm:
            // a node kind added upstream must break this build (I4).
            [&](const FunctionDef& n)      { ok = lower_functiondef(n); },
            [&](const AsyncFunctionDef& n) { ok = lower_async_functiondef(n); },
            [&](const ClassDef& n)         { ok = lower_classdef(n); },
            [&](const Return& n)           { ok = lower_return(n); },
            [&](const Delete& n)           { ok = lower_delete(n); },
            [&](const AugAssign& n)        { ok = lower_augassign(n); },
            [&](const AnnAssign& n)        { ok = lower_annassign(n); },
            [&](const For& n)              { ok = lower_for(n); },
            [&](const AsyncFor& n)         { ok = unsupported("async for", n.loc); },
            [&](const While& n)            { ok = lower_while(n); },
            [&](const If& n)               { ok = lower_if(n); },
            [&](const With& n)             { ok = lower_with(n); },
            [&](const AsyncWith& n)        { ok = unsupported("async with", n.loc); },
            [&](const Match& n)            { ok = lower_match(n); },
            [&](const Raise& n)            {
                if (!n.exc) {
                    // Re-raise whatever is currently being handled.
                    // CPython's do_raise (exc == NULL) branches on whether
                    // a handled exception exists:
                    //  * none: RuntimeError "No active exception to
                    //    reraise" -- a real error that passes the error:
                    //    label, with its traceback entry;
                    //  * one: install it as currently-raised and jump
                    //    straight to exception_unwind -- NO error: pass,
                    //    so NO traceback entry; the exception keeps the
                    //    entries from where it was actually raised.
                    // The branch is made here (not on pyc_rt_reraise's
                    // return), because that function reports the raised
                    // exception as -1 too: by the C convention both
                    // outcomes are "an error is set".
                    ir::Value h = emit_get_handled(n.loc);
                    ir::Value nn = const_null(n.loc);
                    ir::Value isnull = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
                    emit(ir::Instr{ir::Op::Is, {h, nn}, isnull, Ownership::NotAnObject,
                                   "", 0, 0, n.loc, std::nullopt});
                    std::uint32_t noactive_b = new_block("raise.noactive");
                    std::uint32_t go_b = new_block("raise.go");
                    emit(ir::Instr{ir::Op::CondBr, {isnull}, std::nullopt,
                                   Ownership::NotAnObject, "", noactive_b, go_b,
                                   n.loc, std::nullopt});
                    set_block(go_b);
                    // Steals h (the handled exception).
                    call_capi("PyErr_SetRaisedException", {h}, n.loc, &ok);
                    if (!ok) return;
                    std::uint32_t pad = make_landing_pad(n.loc, /*add_tb=*/false);
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                   Ownership::NotAnObject, "", pad, 0, n.loc,
                                   std::nullopt});
                    set_block(noactive_b);
                    // Sets the RuntimeError; its -1 return takes the error
                    // edge, which is the error: pass and keeps the entry.
                    call_capi("pyc_rt_reraise", {}, n.loc, &ok);
                    if (!ok) return;
                    std::uint32_t pad2 = make_landing_pad(n.loc);
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                   Ownership::NotAnObject, "", pad2, 0, n.loc,
                                   std::nullopt});
                    return;
                }
                ir::Value e = lower_expr(**n.exc, &ok);
                if (!ok) return;
                if (n.cause) {
                    // Exception first, then cause: that is the order CPython's
                    // compiler emits, and it is observable when either
                    // expression has a side effect.
                    ir::Value c = lower_expr(**n.cause, &ok);
                    if (!ok) return;
                    chain_handled_as_raised(n.loc);
                    call_capi("pyc_rt_raise_from", {e, c}, n.loc, &ok, {e, c});
                    if (!ok) return;
                    std::uint32_t pad = make_landing_pad(n.loc);
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                   Ownership::NotAnObject, "", pad, 0, n.loc,
                                   std::nullopt});
                    return;
                }
                chain_handled_as_raised(n.loc);
                emit(ir::Instr{ir::Op::Raise, {e}, std::nullopt,
                               Ownership::NotAnObject, "", 0, 0, n.loc,
                               make_landing_pad(n.loc, /*add_tb=*/true,
                                                /*fire_exc=*/true)});
            },
            [&](const Try& n)              { ok = lower_try(n); },
            [&](const TryStar& n)          { ok = lower_trystar(n); },
            [&](const Assert& n)           {
                // `assert c, m` is `if not c: raise AssertionError(m)`. The
                // message expression is evaluated ONLY on failure.
                ir::Value t = lower_predicate(*n.test, &ok);
                if (!ok) return;
                std::uint32_t fail_b = new_block("assert.fail");
                std::uint32_t okb    = new_block("assert.ok");
                emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt,
                               Ownership::NotAnObject, "", okb, fail_b, n.loc,
                               std::nullopt});
                set_block(fail_b);
                ir::Value m = ir::Value{};
                if (n.msg) { m = lower_expr(**n.msg, &ok); if (!ok) return; }
                call_capi("pyc_rt_assert_fail", {m}, n.loc, &ok,
                          m.valid() ? std::vector<ir::Value>{m} : std::vector<ir::Value>{});
                if (!ok) return;
                std::uint32_t pad = make_landing_pad(n.loc);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", pad, 0, n.loc, std::nullopt});
                set_block(okb);
            },
            [&](const Import& n)           { ok = lower_import(n); },
            [&](const ImportFrom& n)       { ok = lower_import_from(n); },
            [&](const Global&)             {
                // No code to emit: function_locals() has already excluded
                // these names, so every reference resolves to the global
                // path by construction. `nonlocal` is different -- it needs
                // closure cells -- and stays unsupported.
            },
            [&](const Nonlocal&)           {
                // No code: function_locals() already excludes these names, and
                // the closure analysis gives them a cell slot, so reads and
                // WRITES both go through the cell -- which is the whole point
                // of nonlocal as opposed to a plain free variable.
            },
            [&](const Break& n)            { ok = finish_jump(true, n.loc); },
            [&](const Continue& n)         { ok = finish_jump(false, n.loc); },
            [&](const TypeAlias& n)        { ok = lower_type_alias(n); },
        }, s.v);
        return ok;
    }

    // Truthiness goes through PyObject_IsTrue like everything else -- there is
    // no fast path for "obviously a bool", because that would be a proof we
    // have not made (I2). An i64 compare is a different proof: both sides are
    // int_locals or constants, so the predicate is an icmp, not a type test.
    ir::Value lower_predicate(const expr& e, bool* ok) {
        ir::Value fast;
        if (try_int_predicate(e, &fast, ok)) return fast;
        if (!*ok) return {};
        return lower_predicate_boxed(e, ok);
    }

    ir::Value lower_predicate_boxed(const expr& e, bool* ok) {
        // `if a and b` must not call __bool__ on `a` twice. A BoolOp used as
        // a condition is lowered straight to the branch; the value form below
        // would hand back an object whose truth was already decided.
        if (const BoolOp* b = std::get_if<BoolOp>(&e.v))
            return lower_boolop_predicate(*b, ok);
        // `if not (a or b)` inverts the jump. Materialising `not` and testing
        // the result would call __bool__ on `a` a second time.
        ir::Value inv;
        if (pred_inverted_boolop(e, &inv, ok)) return inv;
        ir::Value v = lower_expr(e, ok);
        if (!*ok) return {};
        ir::Value t = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        SourceLoc loc{};
        emit(ir::Instr{ir::Op::IsTrue, {v}, t, Ownership::NotAnObject,
                       "PyObject_IsTrue", 0, 0, loc, make_landing_pad(loc)});
        if (owns(v)) release(v, loc);
        return t;
    }

    struct Loop { std::uint32_t head, done; std::uint32_t boxed_head = 0; };

    // Defined further down, next to the try/finally lowering that builds it.
    struct FinallyCtx;

    // An except handler currently open. `try_depth` is try_stack_.size() when
    // the handler was entered: a nested try inside the handler pushes more,
    // and a landing pad must not pop this entry until unwind leaves it.
    struct HandledEntry {
        ir::Value prev;
        std::size_t try_depth;
        ir::Value held{};
        int drops = 2;
        // The handler's `as` name, when the dispatch pushes a matched
        // handler. The finally-suite and except* dispatch entries have
        // none, so their unwind unbinds nothing.
        std::optional<std::string> name;
    };

    // Saved lowering state while a nested function is built.
    struct FnScope {
        std::size_t fn, blk;
        std::map<std::string, std::uint32_t> locals;
        std::vector<ir::Value> owned, frame, class_ns, class_cells, class_dict_cells;
        std::vector<Loop> loops;
        std::vector<std::uint32_t> tries;
        std::map<std::string, std::uint32_t> cells;
        std::vector<std::map<std::string, std::uint32_t>> enclosing;
        // A nested function is a DIFFERENT function: the enclosing one's
        // pending cleanups and open handlers do not apply to it, and its
        // blocks are not addressable from here. See begin_function.
        std::vector<FinallyCtx*> fins;
        std::vector<HandledEntry> handled;
        std::size_t fin_depth;
        std::set<std::string> ints;
        std::map<std::string, ir::Value> live_i64;
        bool force_boxed_ints;
        std::uint32_t ranges;
        std::vector<std::map<std::string, ir::Value>> type_param_env;
        std::set<std::string> comp_only;
        std::set<std::string> comp_fast;
        std::vector<CompRestore> comp_restores;
        std::set<std::string> floats;
    };

    FnScope begin_function(const std::string& name,
                           const std::vector<std::string>& params,
                           const std::vector<std::string>& locals) {
        FnScope sc{fn_idx_, blk_, locals_, owned_, frame_owned_, class_ns_,
                   class_cells_, class_dict_cells_,
                   loops_, try_stack_, cells_, enclosing_cells_,
                   fin_stack_, handled_stack_, fin_loop_depth_, int_locals_,
                   live_i64_, force_boxed_ints_, range_n_};
        sc.type_param_env = type_param_env_;
        sc.comp_only = comp_only_;
        sc.comp_fast = comp_fast_;
        sc.comp_restores = comp_restores_;
        sc.floats = float_locals_;
        type_param_env_.clear();
        comp_only_.clear();
        comp_fast_.clear();
        comp_restores_.clear();
        mod_.functions.push_back(
            ir::Function{.name=name, .params=params, .next_value=1});
        fn_idx_ = mod_.functions.size() - 1;
        cur()->locals = locals;
        locals_.clear();
        for (std::uint32_t i = 0; i < locals.size(); ++i) locals_[locals[i]] = i;
        owned_.clear(); frame_owned_.clear(); class_ns_.clear();
        class_cells_.clear(); class_dict_cells_.clear();
        loops_.clear(); try_stack_.clear();
        // These are per-FUNCTION and were not being cleared. A `def` written
        // inside a try/finally or a `with` therefore inherited the enclosing
        // function's pending cleanup, so its `return` branched to a block that
        // exists in a DIFFERENT function -- "use of undefined value '%bbN'",
        // and the whole module failed to assemble.
        //
        // Pre-existing for try/finally; harmless for `with` only until `with`
        // gained a cleanup of its own, at which point it reached far more code
        // because unittest suites nest defs inside `with` constantly.
        fin_stack_.clear(); handled_stack_.clear(); fin_loop_depth_ = 0;
        enclosing_cells_.push_back(sc.cells);
        cells_.clear();
        int_locals_.clear();
        float_locals_.clear();
        live_i64_.clear();
        int_bounds_.clear();
        loop_trips_.clear();
        force_boxed_ints_ = false;
        range_n_ = 0;
        cur()->blocks.push_back(ir::Block{"entry", {}});
        blk_ = 0;
        return sc;
    }

    std::size_t end_function(const FnScope& sc) {
        std::size_t made = fn_idx_;
        fn_idx_ = sc.fn; blk_ = sc.blk; locals_ = sc.locals;
        owned_ = sc.owned; frame_owned_ = sc.frame; class_ns_ = sc.class_ns;
        class_cells_ = sc.class_cells;
        class_dict_cells_ = sc.class_dict_cells;
        loops_ = sc.loops; try_stack_ = sc.tries;
        cells_ = sc.cells; enclosing_cells_ = sc.enclosing;
        fin_stack_ = sc.fins; handled_stack_ = sc.handled;
        fin_loop_depth_ = sc.fin_depth;
        int_locals_ = sc.ints;
        float_locals_ = sc.floats;
        live_i64_ = sc.live_i64;
        force_boxed_ints_ = sc.force_boxed_ints;
        range_n_ = sc.ranges;
        type_param_env_ = sc.type_param_env;
        comp_only_ = sc.comp_only;
        comp_fast_ = sc.comp_fast;
        comp_restores_ = sc.comp_restores;
        return made;
    }

    ir::Value make_function_value(std::size_t idx, const std::string& name,
                                  const SourceLoc& loc,
                                  const std::vector<ir::Value>& closure = {},
                                  ir::Value defaults = {},
                                  int vararg_slot = -1, int kwarg_slot = -1,
                                  ir::Value kwdefaults = {}) {
        ir::Value fv = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        // args[0] = defaults, args[1] = kwdefaults, args[2..] = closure cells.
        std::vector<ir::Value> mkargs{defaults, kwdefaults};
        for (const ir::Value& c : closure) mkargs.push_back(c);
        // Slots are biased by one so 0 can mean "absent", matching the def
        // path -- MakeFunction reads target/target_else that way.
        ir::Instr mk{ir::Op::MakeFunction, mkargs, fv, Ownership::Owned, name,
                     (std::uint32_t)(vararg_slot + 1),
                     (std::uint32_t)(kwarg_slot + 1), loc, make_landing_pad(loc)};
        mk.imm = (std::int64_t)idx;
        mk.has_imm = true;
        emit(std::move(mk));
        mark_owned(fv);
        return fv;
    }

    // Names a nested construct reads that are LOCALS of the enclosing
    // function. Without closures these cannot be reached from the synthetic
    // function, so they are either passed as hidden arguments (comprehensions,
    // where we control the call) or refused (lambda, where the user calls it).
    void free_locals(const expr& e, std::set<std::string>& bound,
                     std::set<std::string>& out) {
        struct Scan {
            const std::map<std::string, std::uint32_t>& locals;
            std::set<std::string>& bound;
            std::set<std::string>& out;
            void name(const std::string& id) {
                if (!bound.count(id) && locals.count(id)) out.insert(id);
            }
        } sc{locals_, bound, out};
        walk_names(e, sc.bound, [&](const std::string& id){ sc.name(id); });
    }

    template <class F>
    void walk_names(const expr& e, std::set<std::string>& bound, F&& f) {
        // Deliberately conservative and simple: collect every Name read. Over-
        // reporting costs a redundant hidden argument; under-reporting would
        // silently read the wrong variable.
        std::function<void(const expr&)> go = [&](const expr& x) {
            std::visit(ov{
                [&](const Name& n){ f(n.id); },
                [&](const BinOp& n){ go(*n.left); go(*n.right); },
                [&](const BoolOp& n){ for (const expr& v : n.values) go(v); },
                [&](const UnaryOp& n){ go(*n.operand); },
                [&](const Compare& n){ go(*n.left); for (const expr& v : n.comparators) go(v); },
                [&](const Call& n){ go(*n.func); for (const expr& v : n.args) go(v);
                                    for (const keyword& k : n.keywords) go(*k.value); },
                [&](const Attribute& n){ go(*n.value); },
                [&](const Subscript& n){ go(*n.value); go(*n.slice); },
                [&](const IfExp& n){ go(*n.test); go(*n.body); go(*n.orelse); },
                [&](const Tuple& n){ for (const expr& v : n.elts) go(v); },
                [&](const List& n){ for (const expr& v : n.elts) go(v); },
                [&](const Set& n){ for (const expr& v : n.elts) go(v); },
                [&](const Dict& n){ for (const auto& k : n.keys) if (k && *k) go(**k);
                                    for (const expr& v : n.values) go(v); },
                [&](const Starred& n){ go(*n.value); },
                [&](const Slice& n){ if (n.lower && *n.lower) go(**n.lower);
                                     if (n.upper && *n.upper) go(**n.upper);
                                     if (n.step && *n.step) go(**n.step); },
                // The TARGET as well as the value. A walrus inside a
                // comprehension WRITES to the enclosing scope, so the name has
                // to be captured for the write to land there -- capturing only
                // what is read left `{k: (v := k*2) for k in ...}` writing to a
                // local slot of the synthetic function, and the enclosing `v`
                // was never assigned at all.
                [&](const NamedExpr& n){ go(*n.value); go(*n.target); },
                [&](const Lambda& n){ go(*n.body); },
                [&](const ListComp& n){ go(*n.elt); for (const comprehension& c : n.generators) go(*c.iter); },
                [&](const SetComp& n){ go(*n.elt); for (const comprehension& c : n.generators) go(*c.iter); },
                [&](const DictComp& n){ go(*n.key); go(*n.value);
                                        for (const comprehension& c : n.generators) go(*c.iter); },
                [&](const GeneratorExp& n){ go(*n.elt); for (const comprehension& c : n.generators) go(*c.iter); },
                [&](const Await& n){ go(*n.value); },
                [&](const Yield& n){ if (n.value) go(**n.value); },
                [&](const YieldFrom& n){ go(*n.value); },
                [&](const FormattedValue& n){ go(*n.value); },
                [&](const JoinedStr& n){ for (const expr& v : n.values) go(v); },
                [&](const TemplateStr& n){ for (const expr& v : n.values) go(v); },
                [&](const Interpolation& n){ go(*n.value); },
                [&](const Constant&){},
            }, x.v);
        };
        go(e);
    }

    ir::Value lower_lambda(const Lambda& n, bool* ok) {
        const arguments& a = *n.args;
        // *args and **kwargs work exactly as they do for a def -- same
        // trampoline, same slots -- including the `/` and `*` markers, which
        // are carried by nposonly and nkwonly exactly as they are for a def.
        // Lambda defaults are ordinary defaults: evaluated once, here, in the
        // enclosing scope. `lambda x, k=k: ...` inside a loop is the standard
        // way to capture the current value rather than the cell.
        ir::Value lam_defaults;
        if (!a.defaults.empty()) {
            lam_defaults = call_capi_imm("PyTuple_New", {},
                                         (std::int64_t)a.defaults.size(), 0, n.loc, ok);
            if (!*ok) return {};
            mark_owned(lam_defaults);
            for (std::size_t i = 0; i < a.defaults.size(); ++i) {
                ir::Value d = lower_expr(a.defaults[i], ok);
                if (!*ok) return {};
                call_capi_imm("PyTuple_SetItem", {lam_defaults, d},
                              (std::int64_t)i, 1, n.loc, ok);   // steals d
                if (!*ok) return {};
            }
        }
        const int nkwonly = (int)a.kwonlyargs.size();
        ir::Value lam_kwdefaults;
        if (nkwonly > 0) {
            bool any = false;
            for (const auto& kd : a.kw_defaults) if (kd.has_value()) any = true;
            if (any) {
                lam_kwdefaults = call_capi("PyDict_New", {}, n.loc, ok);
                if (!*ok) return {};
                mark_owned(lam_kwdefaults);
                for (std::size_t i = 0; i < a.kw_defaults.size() && i < a.kwonlyargs.size(); ++i) {
                    if (!a.kw_defaults[i].has_value()) continue;
                    ir::Value d = lower_expr(*a.kw_defaults[i].value(), ok);
                    if (!*ok) return {};
                    // Same published-spelling rule as the def path: a lambda
                    // in a class body is mangled by CPython, so the dict key
                    // must be the mangled name or the default is dropped.
                    ir::Value k = const_str(mangle_ident(a.kwonlyargs[i].arg), n.loc);
                    call_capi("PyDict_SetItem", {lam_kwdefaults, k, d}, n.loc, ok, {k, d});
                    if (!*ok) return {};
                }
            }
        }
        if (const GenexpEntry* gf = find_genexp(n.loc)) {
            ir::Value closure;
            if (!gf->freevars.empty()) {
                closure = call_capi_imm("PyTuple_New", {},
                                        (std::int64_t)gf->freevars.size(), 0, n.loc, ok);
                if (!*ok) return {};
                mark_owned(closure);
                for (std::size_t i = 0; i < gf->freevars.size(); ++i) {
                    const std::string& fv2 = gf->freevars[i];
                    auto cit = cells_.find(fv2);
                    if (cit == cells_.end()) {
                        *ok = err("function captures '" + fv2 +
                                  "', which has no closure cell here", "yield", n.loc);
                        return {};
                    }
                    ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                    emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned,
                                   fv2, cit->second, 0, n.loc, make_landing_pad(n.loc)});
                    mark_owned(cell);
                    call_capi_imm("PyTuple_SetItem", {closure, cell},
                                  (std::int64_t)i, 1, n.loc, ok);
                    if (!*ok) return {};
                }
            }
            ir::Value fv = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::MakeGenFunc,
                           {closure.valid() ? closure : ir::Value{},
                            lam_defaults.valid() ? lam_defaults : ir::Value{},
                            lam_kwdefaults.valid() ? lam_kwdefaults : ir::Value{}},
                           fv, Ownership::Owned, gf->code, 0, 0, n.loc,
                           make_landing_pad(n.loc)});
            mark_owned(fv);
            if (closure.valid() && owns(closure)) release(closure, n.loc);
            if (lam_defaults.valid() && owns(lam_defaults)) release(lam_defaults, n.loc);
            if (lam_kwdefaults.valid() && owns(lam_kwdefaults)) release(lam_kwdefaults, n.loc);
            *ok = true;
            return fv;
        }
        std::vector<std::string> params;
        for (const arg& p : a.posonlyargs) params.push_back(p.arg);
        for (const arg& p : a.args) params.push_back(p.arg);
        for (const arg& p : a.kwonlyargs) params.push_back(p.arg);
        // *args and **kwargs get their own slots, after the named parameters.
        std::vector<std::string> slotnames = params;
        int vararg_slot = -1, kwarg_slot = -1;
        if (a.vararg) { vararg_slot = (int)slotnames.size(); slotnames.push_back((*a.vararg)->arg); }
        if (a.kwarg)  { kwarg_slot  = (int)slotnames.size(); slotnames.push_back((*a.kwarg)->arg); }

        // A lambda captures through the same cells a nested def does. It used
        // to be refused here because a lambda is called by the USER, so a
        // captured local cannot be passed as a hidden argument the way a
        // comprehension's can -- cells remove that asymmetry.
        std::set<std::string> reads = nested_reads_expr(*n.body);
        std::set<std::string> own(slotnames.begin(), slotnames.end());
        std::vector<std::string> cellvars;
        std::vector<std::string> freevars;
        std::vector<ir::Value> closure_cells;
        for (const std::string& r : reads) {
            if (own.count(r)) { cellvars.push_back(r); continue; }
            if (r == "__classdict__" && !class_dict_cells_.empty()) {
                freevars.push_back(r);
                ir::Value c = class_dict_cells_.back();
                emit(ir::Instr{ir::Op::IncRef, {c}, std::nullopt,
                               Ownership::NotAnObject, "", 0, 0, n.loc, std::nullopt});
                closure_cells.push_back(c);
                continue;
            }
            auto cit = cells_.find(r);
            if (cit == cells_.end()) continue;
            freevars.push_back(r);
            ir::Value c = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, c, Ownership::Owned, r,
                           cit->second, 0, n.loc, make_landing_pad(n.loc)});
            mark_owned(c);
            closure_cells.push_back(c);
        }
        // CPython mangles a class-body lambda's names before compiling it:
        // co_varnames and co_kwonlydefaults carry the mangled spellings.
        // Mangle the native name lists so every table (locals, cells,
        // freevars) uses the PUBLISHED spelling; the body still spells names
        // raw, and lower_name/store_name resolve them through the same
        // fallback. The closure cells above were collected in raw order, so
        // mangling the lists keeps them positionally aligned.
        for (std::string& s : cellvars) s = mangle_ident(s);
        for (std::string& s : freevars) s = mangle_ident(s);
        std::vector<std::string> lam_locals;
        lam_locals.reserve(slotnames.size() + freevars.size());
        for (const std::string& s : slotnames) lam_locals.push_back(mangle_ident(s));
        for (const std::string& s : freevars) lam_locals.push_back(s);
        std::vector<std::string> man_params;
        man_params.reserve(params.size());
        for (const std::string& s : params) man_params.push_back(mangle_ident(s));
        std::string adopted_code;
        if (const FuncCodeEntry* fc = take_func_code(qualname("<lambda>"),
                                                     n.loc.line, n.loc.end_col)) {
            if (layout_ok(*fc, lam_locals, freevars, man_params)) {
                // fc's freevars are mangled; they match our mangled list, so
                // the closure cells keep their positions.
                std::vector<ir::Value> ordered;
                ordered.reserve(fc->freevars.size());
                for (const std::string& name : fc->freevars) {
                    for (std::size_t i = 0; i < freevars.size(); ++i) {
                        if (freevars[i] == name) {
                            ordered.push_back(closure_cells[i]);
                            break;
                        }
                    }
                }
                if (ordered.size() == closure_cells.size()) {
                    closure_cells = std::move(ordered);
                    freevars = fc->freevars;
                    lam_locals = fc->locals;
                    adopted_code = fc->code;
                }
            }
        }
        if (a.vararg) vararg_slot = slot_named(lam_locals, mangle_ident((*a.vararg)->arg));
        if (a.kwarg) kwarg_slot = slot_named(lam_locals, mangle_ident((*a.kwarg)->arg));

        FnScope sc = begin_function("<lambda>", params, lam_locals);
        cur()->nposonly = (int)a.posonlyargs.size();
        cur()->nkwonly = nkwonly;
        cur()->cellvars = cellvars;
        cur()->freevars = freevars;
        cur()->cpython_code = std::move(adopted_code);
        for (const std::string& c : cellvars) cells_[c] = locals_[c];
        for (const std::string& f2 : freevars) cells_[f2] = locals_[f2];
        for (const std::string& c : cellvars) {
            std::uint32_t slot = locals_[c];
            bool is_param = slot < params.size()
                         || (vararg_slot >= 0 && (int)slot == vararg_slot)
                         || (kwarg_slot >= 0 && (int)slot == kwarg_slot);
            ir::Value seed;
            if (is_param) {
                seed = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::LoadLocal, {}, seed, Ownership::Owned, c,
                               slot, 0, n.loc, std::nullopt});
                mark_owned(seed);
            }
            ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::CellNew,
                           seed.valid() ? std::vector<ir::Value>{seed}
                                        : std::vector<ir::Value>{},
                           cell, Ownership::Owned, c, 0, 0, n.loc,
                           make_landing_pad(n.loc)});
            mark_owned(cell);
            if (seed.valid()) release(seed, n.loc);
            emit(ir::Instr{ir::Op::StoreLocal, {cell}, std::nullopt,
                           Ownership::NotAnObject, c, slot, 0, n.loc, std::nullopt});
            release(cell, n.loc);
        }
        bool bok = true;
        ir::Value r = lower_expr(*n.body, &bok);
        if (bok)
            emit(ir::Instr{ir::Op::Return, {r}, std::nullopt, Ownership::NotAnObject,
                           "", 0, 0, n.loc, std::nullopt});
        std::size_t idx = end_function(sc);
        if (!bok) { *ok = false; return {}; }
        *ok = true;
        ir::Value out = make_function_value(idx, qualname("<lambda>"), n.loc, closure_cells,
                                            lam_defaults, vararg_slot, kwarg_slot,
                                            lam_kwdefaults);
        // Guarded, NOT unconditional: the lambda path restores the owned set
        // differently from the def path, and re-marking here double-freed the
        // captured cell -- `return lambda x: x + n` crashed with no output.
        for (const ir::Value& c : closure_cells) if (owns(c)) release(c, n.loc);
        if (lam_defaults.valid() && owns(lam_defaults)) release(lam_defaults, n.loc);
        if (lam_kwdefaults.valid() && owns(lam_kwdefaults)) release(lam_kwdefaults, n.loc);
        return out;
    }

    // Child expressions. Lambda and generator bodies are included; the callers
    // that must not enter them skip those arms themselves.
    void each_subexpr(const expr& e, const std::function<void(const expr&)>& go) {
        std::visit(ov{
            [&](const Name&) {}, [&](const Constant&) {},
            [&](const Lambda& n) { go(*n.body); },
            [&](const ListComp& n) {
                if (n.elt) go(*n.elt);
                for (const comprehension& g : n.generators) {
                    go(*g.iter);
                    for (const expr& c : g.ifs) go(c);
                }
            },
            [&](const SetComp& n) {
                if (n.elt) go(*n.elt);
                for (const comprehension& g : n.generators) {
                    go(*g.iter);
                    for (const expr& c : g.ifs) go(c);
                }
            },
            [&](const DictComp& n) {
                if (n.value) go(*n.value);
                if (n.key) go(*n.key);
                for (const comprehension& g : n.generators) {
                    go(*g.iter);
                    for (const expr& c : g.ifs) go(c);
                }
            },
            [&](const GeneratorExp& n) {
                if (n.elt) go(*n.elt);
                for (const comprehension& g : n.generators) {
                    go(*g.iter);
                    for (const expr& c : g.ifs) go(c);
                }
            },
            [&](const BinOp& n) { go(*n.left); go(*n.right); },
            [&](const BoolOp& n) { for (const expr& v : n.values) go(v); },
            [&](const UnaryOp& n) { go(*n.operand); },
            [&](const Compare& n) {
                go(*n.left);
                for (const expr& v : n.comparators) go(v);
            },
            [&](const Call& n) {
                go(*n.func);
                for (const expr& v : n.args) go(v);
                for (const keyword& k : n.keywords) go(*k.value);
            },
            [&](const Attribute& n) { go(*n.value); },
            [&](const Subscript& n) { go(*n.value); go(*n.slice); },
            [&](const IfExp& n) { go(*n.test); go(*n.body); go(*n.orelse); },
            [&](const Tuple& n) { for (const expr& v : n.elts) go(v); },
            [&](const List& n) { for (const expr& v : n.elts) go(v); },
            [&](const Set& n) { for (const expr& v : n.elts) go(v); },
            [&](const Dict& n) {
                for (const auto& k : n.keys) if (k && *k) go(**k);
                for (const expr& v : n.values) go(v);
            },
            [&](const Starred& n) { if (n.value) go(*n.value); },
            [&](const Slice& n) {
                if (n.lower && *n.lower) go(**n.lower);
                if (n.upper && *n.upper) go(**n.upper);
                if (n.step && *n.step) go(**n.step);
            },
            [&](const NamedExpr& n) {
                go(*n.value);
                if (n.target) go(*n.target);
            },
            [&](const Await& n) { go(*n.value); },
            [&](const Yield& n) { if (n.value) go(**n.value); },
            [&](const YieldFrom& n) { go(*n.value); },
            [&](const FormattedValue& n) {
                go(*n.value);
                if (n.format_spec && *n.format_spec) go(**n.format_spec);
            },
            [&](const JoinedStr& n) { for (const expr& v : n.values) go(v); },
            [&](const TemplateStr& n) { for (const expr& v : n.values) go(v); },
            [&](const Interpolation& n) {
                go(*n.value);
                if (n.format_spec && *n.format_spec) go(**n.format_spec);
            },
        }, e.v);
    }

    void add_unique(std::vector<std::string>& out, std::set<std::string>& seen,
                    const std::string& name) {
        if (seen.insert(name).second) out.push_back(name);
    }

    // Targets of list/set/dict comps nested in `e`, not of `e` itself and not
    // of anything inside a lambda or generator expression (those frames own
    // their targets).
    void collect_inlined_targets(const expr& e, std::vector<std::string>& out,
                                 std::set<std::string>& seen) {
        std::visit(ov{
            [&](const ListComp& n) {
                for (const comprehension& g : n.generators)
                    {
                        std::vector<std::string> t;
                        collect_target_names(*g.target, t);
                        for (const std::string& s : t) add_unique(out, seen, s);
                    }
                if (n.elt) collect_inlined_targets(*n.elt, out, seen);
                for (const comprehension& g : n.generators) {
                    for (const expr& c : g.ifs) collect_inlined_targets(c, out, seen);
                    collect_inlined_targets(*g.iter, out, seen);
                }
            },
            [&](const SetComp& n) {
                for (const comprehension& g : n.generators) {
                    std::vector<std::string> t;
                    collect_target_names(*g.target, t);
                    for (const std::string& s : t) add_unique(out, seen, s);
                }
                if (n.elt) collect_inlined_targets(*n.elt, out, seen);
                for (const comprehension& g : n.generators) {
                    for (const expr& c : g.ifs) collect_inlined_targets(c, out, seen);
                    collect_inlined_targets(*g.iter, out, seen);
                }
            },
            [&](const DictComp& n) {
                for (const comprehension& g : n.generators) {
                    std::vector<std::string> t;
                    collect_target_names(*g.target, t);
                    for (const std::string& s : t) add_unique(out, seen, s);
                }
                if (n.value) collect_inlined_targets(*n.value, out, seen);
                if (n.key) collect_inlined_targets(*n.key, out, seen);
                for (const comprehension& g : n.generators) {
                    for (const expr& c : g.ifs) collect_inlined_targets(c, out, seen);
                    collect_inlined_targets(*g.iter, out, seen);
                }
            },
            [&](const Lambda&) {},
            [&](const GeneratorExp&) {},
            [&](const Name&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Constant&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const BinOp&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const BoolOp&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const UnaryOp&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Compare&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Call&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Attribute&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Subscript&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const IfExp&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Tuple&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const List&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Set&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Dict&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Starred&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Slice&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const NamedExpr&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Await&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Yield&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const YieldFrom&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const FormattedValue&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const JoinedStr&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const TemplateStr&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
            [&](const Interpolation&) { each_subexpr(e, [&](const expr& c) { collect_inlined_targets(c, out, seen); }); },
        }, e.v);
    }

    // Names in `own` that a lambda or generator expression inside `e` reads.
    // Those need a fresh cell for the duration of the comp (CPython's
    // MAKE_CELL after LOAD_FAST_AND_CLEAR). Nested comps shadow their targets.
    void collect_captured(const expr& e, const std::set<std::string>& own,
                          std::set<std::string> shadow, bool in_closure,
                          std::set<std::string>& out) {
        auto params_of = [](const arguments& a, std::set<std::string>& sh) {
            for (const arg& p : a.posonlyargs) sh.insert(p.arg);
            for (const arg& p : a.args) sh.insert(p.arg);
            for (const arg& p : a.kwonlyargs) sh.insert(p.arg);
            if (a.vararg) sh.insert((*a.vararg)->arg);
            if (a.kwarg) sh.insert((*a.kwarg)->arg);
        };
        auto targets_of = [&](const std::vector<comprehension>& gens,
                              std::set<std::string>& sh) {
            for (const comprehension& g : gens) {
                std::vector<std::string> t;
                collect_target_names(*g.target, t);
                for (const std::string& s : t) sh.insert(s);
            }
        };
        std::visit(ov{
            [&](const Name& n) {
                if (in_closure && own.count(n.id) && !shadow.count(n.id))
                    out.insert(n.id);
            },
            [&](const Lambda& n) {
                auto sh = shadow;
                params_of(*n.args, sh);
                collect_captured(*n.body, own, std::move(sh), true, out);
            },
            [&](const GeneratorExp& n) {
                auto sh = shadow;
                targets_of(n.generators, sh);
                if (n.elt) collect_captured(*n.elt, own, sh, true, out);
                for (const comprehension& g : n.generators) {
                    collect_captured(*g.iter, own, sh, true, out);
                    for (const expr& c : g.ifs)
                        collect_captured(c, own, sh, true, out);
                }
            },
            [&](const ListComp& n) {
                auto sh = shadow;
                targets_of(n.generators, sh);
                if (n.elt) collect_captured(*n.elt, own, sh, in_closure, out);
                for (const comprehension& g : n.generators) {
                    collect_captured(*g.iter, own, sh, in_closure, out);
                    for (const expr& c : g.ifs)
                        collect_captured(c, own, sh, in_closure, out);
                }
            },
            [&](const SetComp& n) {
                auto sh = shadow;
                targets_of(n.generators, sh);
                if (n.elt) collect_captured(*n.elt, own, sh, in_closure, out);
                for (const comprehension& g : n.generators) {
                    collect_captured(*g.iter, own, sh, in_closure, out);
                    for (const expr& c : g.ifs)
                        collect_captured(c, own, sh, in_closure, out);
                }
            },
            [&](const DictComp& n) {
                auto sh = shadow;
                targets_of(n.generators, sh);
                if (n.value) collect_captured(*n.value, own, sh, in_closure, out);
                if (n.key) collect_captured(*n.key, own, sh, in_closure, out);
                for (const comprehension& g : n.generators) {
                    collect_captured(*g.iter, own, sh, in_closure, out);
                    for (const expr& c : g.ifs)
                        collect_captured(c, own, sh, in_closure, out);
                }
            },
            [&](const Constant&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const BinOp&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const BoolOp&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const UnaryOp&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Compare&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Call&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Attribute&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Subscript&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const IfExp&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Tuple&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const List&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Set&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Dict&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Starred&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Slice&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const NamedExpr&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Await&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Yield&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const YieldFrom&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const FormattedValue&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const JoinedStr&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const TemplateStr&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
            [&](const Interpolation&) { each_subexpr(e, [&](const expr& c) { collect_captured(c, own, shadow, in_closure, out); }); },
        }, e.v);
    }

    // PEP 709: run the comp in THIS frame. False means the caller keeps the
    // synthetic function (module and class bodies have no fast slots here, and
    // a drained generator expression is its own scope).
    bool try_inline_comp(const std::vector<comprehension>& gens,
                         const expr* elt, const expr* key,
                         const char* kind, const SourceLoc& loc, bool* ok,
                         const ir::Value& iter, ir::Value* out) {
        std::vector<std::string> own_names;
        std::set<std::string> seen;
        for (const comprehension& c : gens) {
            std::vector<std::string> t;
            collect_target_names(*c.target, t);
            for (const std::string& s : t) add_unique(own_names, seen, s);
        }
        std::vector<std::string> clear = own_names;
        auto nest_targets = [&](const expr& e) {
            collect_inlined_targets(e, clear, seen);
        };
        if (elt) nest_targets(*elt);
        if (key) nest_targets(*key);
        for (const comprehension& c : gens) {
            for (const expr& cond : c.ifs) nest_targets(cond);
            if (&c != &gens[0]) nest_targets(*c.iter);
        }
        for (const std::string& s : clear)
            if (!locals_.count(s)) return false;

        std::set<std::string> own(own_names.begin(), own_names.end());
        std::set<std::string> captured;
        auto cap = [&](const expr& e) {
            collect_captured(e, own, {}, false, captured);
        };
        if (elt) cap(*elt);
        if (key) cap(*key);
        for (const comprehension& c : gens) {
            for (const expr& cond : c.ifs) cap(cond);
            if (&c != &gens[0]) cap(*c.iter);
        }

        struct Edit {
            std::string name;
            bool added = false;
            bool removed = false;
            std::uint32_t slot = 0;
        };
        std::vector<Edit> edits;
        for (const std::string& name : own_names) {
            if (captured.count(name)) {
                if (!cells_.count(name)) {
                    cells_[name] = locals_[name];
                    edits.push_back(Edit{name, true, false, locals_[name]});
                }
            } else if (cells_.count(name)) {
                edits.push_back(Edit{name, false, true, cells_[name]});
                cells_.erase(name);
            }
        }
        std::vector<std::string> fast_added;
        for (const std::string& name : clear) {
            if (comp_fast_.insert(name).second) fast_added.push_back(name);
        }
        comp_restores_.push_back(CompRestore{loc, {}});
        auto undo = [&]() {
            for (auto it = edits.rbegin(); it != edits.rend(); ++it) {
                if (it->added) cells_.erase(it->name);
                if (it->removed) cells_[it->name] = it->slot;
            }
            for (const std::string& name : fast_added) comp_fast_.erase(name);
            if (!comp_restores_.empty()) comp_restores_.pop_back();
        };

        for (const std::string& name : clear) {
            std::uint32_t slot = locals_[name];
            ir::Value tok = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::SlotTake, {}, tok, Ownership::Owned, name,
                           slot, 0, loc, make_landing_pad(loc)});
            mark_owned(tok);
            comp_restores_.back().slots.push_back(SlotSnap{slot, tok});
        }
        for (const std::string& name : own_names) {
            if (!captured.count(name)) continue;
            ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::CellNew, {}, cell, Ownership::Owned, name,
                           0, 0, loc, make_landing_pad(loc)});
            mark_owned(cell);
            emit(ir::Instr{ir::Op::StoreLocal, {cell}, std::nullopt,
                           Ownership::NotAnObject, name, locals_[name], 0, loc,
                           std::nullopt});
            release(cell, loc);
        }

        bool bok = true;
        ir::Value acc;
        if (std::string(kind) == "list")
            acc = call_capi_imm("PyList_New", {}, 0, 0, loc, &bok);
        else if (std::string(kind) == "set")
            acc = call_capi("PySet_New", {ir::Value{}}, loc, &bok);
        else
            acc = call_capi("PyDict_New", {}, loc, &bok);
        if (!bok) { *ok = false; undo(); return true; }
        mark_owned(acc);

        std::function<bool(std::size_t, const ir::Value&)> nest =
            [&](std::size_t gi, const ir::Value& iter_v) -> bool {
                const comprehension& gg = gens[gi];
                // FOR_ITER and the following STORE_FAST share the for-clause
                // line. Stamping the store with the comp's first line makes a
                // multi-line comp fire that line before the name is bound.
                const SourceLoc for_loc = expr_loc(*gg.iter);
                std::uint32_t head = new_block("comp.head");
                std::uint32_t body = new_block("comp.body");
                std::uint32_t done = new_block("comp.done");
                std::uint32_t back = new_block("comp.back");
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", head, 0, loc, std::nullopt});
                set_block(head);
                ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::IterNext, {iter_v}, item, Ownership::Owned,
                               "", body, done, for_loc,
                               make_landing_pad(for_loc)});
                set_block(body);
                mark_owned(item);
                if (!store_target(*gg.target, item, for_loc)) return false;
                bool bk = true;
                for (const expr& cond : gg.ifs) {
                    ir::Value t = lower_predicate(cond, &bk);
                    if (!bk) return false;
                    std::uint32_t keep = new_block("comp.keep");
                    emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt,
                                   Ownership::NotAnObject, "", keep, back, loc,
                                   std::nullopt});
                    set_block(keep);
                }
                if (gi + 1 < gens.size()) {
                    ir::Value sub = lower_expr(*gens[gi + 1].iter, &bk);
                    if (!bk) return false;
                    ir::Value subit = call_capi("PyObject_GetIter", {sub}, loc,
                                                &bk, {sub});
                    if (!bk) return false;
                    mark_owned(subit);
                    if (!nest(gi + 1, subit)) return false;
                    release(subit, loc);
                } else {
                    std::string kk(kind);
                    if (kk == "list") {
                        ir::Value v = lower_expr(*elt, &bk);
                        if (bk) call_capi("PyList_Append", {acc, v}, loc, &bk, {v});
                    } else if (kk == "set") {
                        ir::Value v = lower_expr(*elt, &bk);
                        if (bk) call_capi("PySet_Add", {acc, v}, loc, &bk, {v});
                    } else {
                        ir::Value k2 = lower_expr(*key, &bk);
                        ir::Value v = bk ? lower_expr(*elt, &bk) : ir::Value{};
                        if (bk) call_capi("PyDict_SetItem", {acc, k2, v}, loc, &bk,
                                          {k2, v});
                    }
                    if (!bk) return false;
                }
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", back, 0, loc, std::nullopt});
                set_block(back);
                // The re-entered check is the for line. A same-line body
                // force-fires here; a line change stays silent and the head
                // fires instead.
                emit_backedge(head, for_loc);
                set_block(done);
                return true;
            };

        bok = nest(0, iter);
        if (!bok) { *ok = false; undo(); return true; }
        release(iter, loc);
        for (auto it = comp_restores_.back().slots.rbegin();
             it != comp_restores_.back().slots.rend(); ++it) {
            emit(ir::Instr{ir::Op::SlotPut, {it->token}, std::nullopt,
                           Ownership::NotAnObject, "", it->slot, 0, loc,
                           std::nullopt});
            release(it->token, loc);
        }
        undo();
        *ok = true;
        *out = acc;
        return true;
    }

    // A comprehension's loop names occupy fast slots of the enclosing
    // function, but a name with no other binding does not leak: after the
    // comp, CPython has put the previous slot contents back (often NULL) and
    // a bare use is LOAD_GLOBAL. Function bodies run the loop inline so the
    // trace frame is the enclosing function. Module scope, class bodies, and
    // drained generator expressions have no such slot and stay synthetic
    // functions — inlining those would store the loop name as a global.
    ir::Value lower_comp(const std::vector<comprehension>& gens,
                         const expr* elt, const expr* key,
                         const char* kind, const SourceLoc& loc, bool* ok,
                         bool allow_inline = true) {
        const comprehension& g = gens[0];
        if (g.is_async) { *ok = unsupported("async comprehensions", loc); return {}; }
        // `for k, v in pairs` binds several names; collect them all so the
        // synthetic function declares a slot for each.
        std::vector<std::string> vars;
        for (const comprehension& c : gens) {
            if (c.is_async) { *ok = unsupported("async comprehensions", loc); return {}; }
            collect_target_names(*c.target, vars);
        }

        std::set<std::string> bound(vars.begin(), vars.end());
        std::set<std::string> captured;
        free_locals(*elt, bound, captured);
        if (key) free_locals(*key, bound, captured);
        for (const comprehension& c : gens) {
            for (const expr& cond : c.ifs) free_locals(cond, bound, captured);
            // Attribute/subscript targets read names (`a` in `a.b`) that are
            // not bound by the comprehension; capture them so the store lands.
            free_locals(*c.target, bound, captured);
            // Only the FIRST iterable is evaluated outside; later ones are
            // expressions inside the comprehension and may capture too.
            if (&c != &gens[0]) free_locals(*c.iter, bound, captured);
        }
        std::vector<std::string> caps(captured.begin(), captured.end());

        // Evaluate the ITERABLE in the enclosing scope, as Python does.
        ir::Value seq = lower_expr(*g.iter, ok);
        if (!*ok) return {};
        ir::Value iter = call_capi("PyObject_GetIter", {seq}, expr_loc(*g.iter), ok, {seq});
        if (!*ok) return {};
        mark_owned(iter);

        if (allow_inline) {
            ir::Value inlined;
            if (try_inline_comp(gens, elt, key, kind, loc, ok, iter, &inlined))
                return inlined;
        }

        // A name this comprehension reads is, by that fact alone, a CELL in
        // the enclosing function: nested_reads() treats a comprehension body
        // as nested, so `n` in `[n * i for i in ...]` gets a cell slot purely
        // because the comprehension mentions it. LoadLocal on that slot yields
        // the CELL, not the value -- so the hidden argument has to be marked
        // as a cell inside the synthetic function too, or the body reads the
        // box instead of its contents. It did, and the result was a P0: a cell
        // has no __bool__ and no __len__, so `[bool(flag) for ...]` answered
        // True for a False flag, at exit 0, with no diagnostic.
        //
        // The cell is passed THROUGH rather than dereferenced here, so a read
        // in the body goes through the same cell the enclosing scope holds.
        // Dereferencing at capture time would snapshot the value and diverge
        // if anything rebinds it while the comprehension runs (I2).
        std::vector<ir::Value> capvals;
        std::vector<std::string> cell_caps;
        for (const std::string& c : caps) {
            ir::Value v = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            auto it = locals_.find(c);
            emit(ir::Instr{ir::Op::LoadLocal, {}, v, Ownership::Owned, c,
                           it->second, 0, loc, make_landing_pad(loc)});
            mark_owned(v);
            capvals.push_back(v);
            if (cells_.count(c)) cell_caps.push_back(c);
        }
        if (!class_cells_.empty()) {
            std::set<std::string> nr;
            if (elt) {
                auto r = nested_reads_expr(*elt);
                nr.insert(r.begin(), r.end());
            }
            if (key) {
                auto r = nested_reads_expr(*key);
                nr.insert(r.begin(), r.end());
            }
            if (nr.count("__class__") || nr.count("super")) {
                bool have = false;
                for (const std::string& c : caps) if (c == "__class__") { have = true; break; }
                if (!have) {
                    ir::Value c = class_cells_.back();
                    emit(ir::Instr{ir::Op::IncRef, {c}, std::nullopt,
                                   Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
                    caps.push_back("__class__");
                    capvals.push_back(c);
                    cell_caps.push_back("__class__");
                    if (!class_cell_used_.empty()) class_cell_used_.back() = 1;
                }
            }
            if (nr.count("__classdict__") && !class_dict_cells_.empty()) {
                bool have = false;
                for (const std::string& c : caps) if (c == "__classdict__") { have = true; break; }
                if (!have) {
                    ir::Value c = class_dict_cells_.back();
                    emit(ir::Instr{ir::Op::IncRef, {c}, std::nullopt,
                                   Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
                    caps.push_back("__classdict__");
                    capvals.push_back(c);
                    cell_caps.push_back("__classdict__");
                }
            }
        }

        std::vector<std::string> params{".0"};
        for (const std::string& c : caps) params.push_back(c);
        std::vector<std::string> locals = params;
        for (const std::string& x : vars) locals.push_back(x);
        locals.push_back(".acc");

        std::string fname = std::string("<") + kind + "comp>";
        FnScope sc = begin_function(fname, params, locals);
        // CPython 3.14 inlines comprehensions (PEP 709): this synthetic
        // frame's ENTRY machinery has no oracle counterpart, so it updates the
        // caret quietly (the caller already fired the comprehension's line when
        // it evaluated the iterable). The LOOP still fires: its back edge is
        // CPython's per-iteration line event.
        quiet_locs_ = true;
        // begin_function clears cells_; re-declare the captured cells so
        // lower_name emits cell.get for them rather than a raw load.
        for (const std::string& c : cell_caps) cells_[c] = locals_[c];
        {
            std::set<std::string> nested;
            if (elt) {
                auto r = nested_reads_expr(*elt);
                nested.insert(r.begin(), r.end());
            }
            if (key) {
                auto r = nested_reads_expr(*key);
                nested.insert(r.begin(), r.end());
            }
            for (const comprehension& c : gens)
                for (const expr& cond : c.ifs) {
                    auto r = nested_reads_expr(cond);
                    nested.insert(r.begin(), r.end());
                }
            for (const std::string& x : vars) {
                if (!nested.count(x) || cells_.count(x)) continue;
                cells_[x] = locals_[x];
                ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::CellNew, {}, cell, Ownership::Owned, x,
                               0, 0, loc, make_landing_pad(loc)});
                mark_owned(cell);
                emit(ir::Instr{ir::Op::StoreLocal, {cell}, std::nullopt,
                               Ownership::NotAnObject, x, locals_[x], 0, loc,
                               std::nullopt});
                release(cell, loc);
            }
        }
        bool bok = true;
        ir::Value acc;
        if (std::string(kind) == "list")
            acc = call_capi_imm("PyList_New", {}, 0, 0, loc, &bok);
        else if (std::string(kind) == "set")
            acc = call_capi("PySet_New", {ir::Value{}}, loc, &bok);
        else
            acc = call_capi("PyDict_New", {}, loc, &bok);
        if (bok) {
            mark_owned(acc);
            store_name(".acc", acc, loc);
            ir::Value it0 = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, it0, Ownership::Owned, ".0",
                           0, 0, loc, make_landing_pad(loc)});
            // MOVE, not copy: the frame takes the only reference, so the
            // value is in exactly one ownership list and a landing pad decrefs
            // it exactly once (issue #9).
            mark_owned(it0); forget(it0);
            frame_owned_.push_back(it0);
            // Entry machinery done: the loop's checks and back edge fire as
            // ordinary (force-fire) line events again.
            quiet_locs_ = false;

            // Nest the generators: each one is a loop whose body is the
            // next, and the innermost body accumulates. Written recursively
            // because the shape IS recursive -- flattening it would need an
            // explicit stack of loop headers for no benefit.
            std::function<bool(std::size_t, const ir::Value&)> nest =
                [&](std::size_t gi, const ir::Value& iter_v) -> bool {
                    const comprehension& gg = gens[gi];
                    std::uint32_t head = new_block("comp.head");
                    (void)0;
                    std::uint32_t body = new_block("comp.body");
                    std::uint32_t done = new_block("comp.done");
                    // CPython's JUMP_BACKWARD sits at the end of the body and
                    // fires the comprehension's line on every pass; the `if`
                    // skip edge lands on it too. Both edges therefore share
                    // this one force-fire slot.
                    std::uint32_t back = new_block("comp.back");
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                                   "", head, 0, loc, std::nullopt});
                    set_block(head);
                    ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                    emit(ir::Instr{ir::Op::IterNext, {iter_v}, item, Ownership::Owned,
                                   "", body, done, expr_loc(*gg.iter),
                                   make_landing_pad(expr_loc(*gg.iter))});
                    set_block(body);
                    mark_owned(item);
                    if (!store_target(*gg.target, item, loc)) return false;

                    bool bk = true;
                    for (const expr& cond : gg.ifs) {
                        ir::Value t = lower_predicate(cond, &bk);
                        if (!bk) return false;
                        std::uint32_t keep = new_block("comp.keep");
                        emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt,
                                       Ownership::NotAnObject, "", keep, back, loc,
                                       std::nullopt});
                        set_block(keep);
                    }

                    if (gi + 1 < gens.size()) {
                        ir::Value sub = lower_expr(*gens[gi + 1].iter, &bk);
                        if (!bk) return false;
                        ir::Value subit = call_capi("PyObject_GetIter", {sub}, loc,
                                                    &bk, {sub});
                        if (!bk) return false;
                        mark_owned(subit); forget(subit);
                        frame_owned_.push_back(subit);
                        if (!nest(gi + 1, subit)) return false;
                        frame_owned_.pop_back();
                        emit_decref(subit, loc);
                    } else {
                        ir::Value accv = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                        emit(ir::Instr{ir::Op::LoadLocal, {}, accv, Ownership::Owned,
                                       ".acc", (std::uint32_t)(locals.size() - 1), 0,
                                       loc, make_landing_pad(loc)});
                        mark_owned(accv);
                        std::string kk(kind);
                        if (kk == "list") {
                            ir::Value v = lower_expr(*elt, &bk);
                            if (bk) call_capi("PyList_Append", {accv, v}, loc, &bk, {v, accv});
                        } else if (kk == "set") {
                            ir::Value v = lower_expr(*elt, &bk);
                            if (bk) call_capi("PySet_Add", {accv, v}, loc, &bk, {v, accv});
                        } else {
                            ir::Value k2 = lower_expr(*key, &bk);
                            ir::Value v = bk ? lower_expr(*elt, &bk) : ir::Value{};
                            if (bk) call_capi("PyDict_SetItem", {accv, k2, v}, loc, &bk,
                                              {k2, v, accv});
                        }
                        if (!bk) return false;
                    }
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                                   "", back, 0, loc, std::nullopt});
                    set_block(back);
                    emit_backedge(head, loc);
                    set_block(done);
                    return true;
                };

            bok = nest(0, it0);
            if (bok) {
                frame_owned_.pop_back();
                emit_decref(it0, loc);   // frame held the only reference
                ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::LoadLocal, {}, out, Ownership::Owned,
                               ".acc", (std::uint32_t)(locals.size() - 1), 0, loc,
                               make_landing_pad(loc)});
                emit(ir::Instr{ir::Op::Return, {out}, std::nullopt,
                               Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
            }
        }
        std::size_t idx = end_function(sc);
        if (!bok) { *ok = false; return {}; }

        ir::Value fnv = make_function_value(idx, fname, loc);
        std::vector<ir::Value> args{fnv, iter};
        for (const ir::Value& c : capvals) args.push_back(c);
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> saved = args;
        SourceLoc cloc = expr_loc(*g.iter);
        emit(ir::Instr{ir::Op::CallObject, args, out, Ownership::Owned, "",
                       0, 0, cloc, make_landing_pad(cloc)});
        for (const ir::Value& a : saved) if (owns(a)) release(a, loc);
        mark_owned(out);
        *ok = true;
        return out;
    }

    // Every Name read anywhere in a statement list. Used to detect closure
    // capture before lowering, so it becomes a diagnostic rather than a
    // NameError at run time (I1).
    void stmt_names(const std::vector<stmt>& body, std::set<std::string>& bound,
                    std::set<std::string>& out) {
        auto note = [&](const expr& e) { free_locals(e, bound, out); };
        std::function<void(const stmt&)> go = [&](const stmt& s2) {
            std::visit(ov{
                [&](const Expr& x){ note(*x.value); },
                [&](const Return& x){ if (x.value) note(**x.value); },
                [&](const Assign& x){ note(*x.value); },
                [&](const AugAssign& x){ note(*x.value); note(*x.target); },
                [&](const AnnAssign& x){ if (x.value) note(**x.value); },
                [&](const If& x){ note(*x.test); for (const stmt& y : x.body) go(y);
                                  for (const stmt& y : x.orelse) go(y); },
                [&](const While& x){ note(*x.test); for (const stmt& y : x.body) go(y);
                                     for (const stmt& y : x.orelse) go(y); },
                [&](const For& x){ note(*x.iter); for (const stmt& y : x.body) go(y);
                                   for (const stmt& y : x.orelse) go(y); },
                [&](const AsyncFor& x){ note(*x.iter); for (const stmt& y : x.body) go(y); },
                [&](const Try& x){ for (const stmt& y : x.body) go(y);
                                   for (const stmt& y : x.orelse) go(y);
                                   for (const stmt& y : x.finalbody) go(y);
                                   for (const excepthandler& h : x.handlers)
                                       for (const stmt& y : std::get<ExceptHandler>(h.v).body) go(y); },
                [&](const TryStar& x){ for (const stmt& y : x.body) go(y); },
                [&](const With& x){ for (const withitem& w : x.items) note(*w.context_expr);
                                    for (const stmt& y : x.body) go(y); },
                [&](const AsyncWith& x){ for (const stmt& y : x.body) go(y); },
                [&](const Raise& x){ if (x.exc) note(**x.exc); },
                [&](const Assert& x){ note(*x.test); },
                [&](const Delete& x){ for (const expr& t : x.targets) note(t); },
                [&](const Match& x){ note(*x.subject);
                                     for (const match_case& c : x.cases)
                                         for (const stmt& y : c.body) go(y); },
                // A nested def's own body is a further scope; its captures are
                // reported when IT is lowered.
                [&](const FunctionDef&){}, [&](const AsyncFunctionDef&){},
                [&](const ClassDef&){}, [&](const Import&){}, [&](const ImportFrom&){},
                [&](const Global&){}, [&](const Nonlocal&){}, [&](const Pass&){},
                [&](const Break&){}, [&](const Continue&){}, [&](const TypeAlias&){},
            }, s2.v);
        };
        for (const stmt& s2 : body) go(s2);
    }

    // Bind a function whose BODY was compiled by CPython -- a generator
    // function, a coroutine, or an async generator. pyc still owns everything
    // the enclosing scope is responsible for: the defaults evaluated at def
    // time, the closure cells, the decorators, and the binding.
    //
    // Shared by def and async def rather than written twice. Two lowerings of
    // one construct is the drift that produced a leak in the def path while
    // the lambda path was correct, and an unsound second copy of try/finally.
    // async def. await, async for and async with are all SyntaxErrors outside
    // an async function, so compiling the body covers every one of them --
    // there is nothing left for pyc to lower inside it.
    bool lower_async_functiondef(const AsyncFunctionDef& n) {
        const arguments& a = *n.args;
        // Defaults are evaluated ONCE, here, in the enclosing scope.
        bool dok = true;
        ir::Value defaults;
        if (!a.defaults.empty()) {
            defaults = call_capi_imm("PyTuple_New", {},
                                     (std::int64_t)a.defaults.size(), 0, n.loc, &dok);
            if (!dok) return false;
            mark_owned(defaults);
            for (std::size_t i = 0; i < a.defaults.size(); ++i) {
                ir::Value d = lower_expr(a.defaults[i], &dok);
                if (!dok) return false;
                call_capi_imm("PyTuple_SetItem", {defaults, d},
                              (std::int64_t)i, 1, n.loc, &dok);    // steals d
                if (!dok) return false;
            }
        }
        ir::Value kwdefaults;
        if (!a.kwonlyargs.empty()) {
            bool any = false;
            for (const auto& kd : a.kw_defaults) if (kd.has_value()) any = true;
            if (any) {
                kwdefaults = call_capi("PyDict_New", {}, n.loc, &dok);
                if (!dok) return false;
                mark_owned(kwdefaults);
                for (std::size_t i = 0; i < a.kw_defaults.size() && i < a.kwonlyargs.size(); ++i) {
                    if (!a.kw_defaults[i].has_value()) continue;
                    ir::Value d = lower_expr(*a.kw_defaults[i].value(), &dok);
                    if (!dok) return false;
                    ir::Value k = const_str(a.kwonlyargs[i].arg, n.loc);
                    call_capi("PyDict_SetItem", {kwdefaults, k, d}, n.loc, &dok, {k, d});
                    if (!dok) return false;
                }
            }
        }
        std::map<std::string, ir::Value> tp_cells;
        ir::Value tp_tuple;
        if (!n.type_params.empty()) {
            std::vector<std::pair<std::string, ir::Value>> bindings;
            if (!emit_type_params(n.type_params, n.loc, &tp_tuple, &bindings))
                return false;
            for (auto& [nm, tv] : bindings) {
                ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::CellNew, {}, cell, Ownership::Owned, nm,
                               0, 0, n.loc, make_landing_pad(n.loc)});
                mark_owned(cell);
                emit(ir::Instr{ir::Op::CellSet, {cell, tv}, std::nullopt,
                               Ownership::NotAnObject, nm, 0, 0, n.loc, std::nullopt});
                tp_cells[nm] = cell;
                if (owns(tv)) release(tv, n.loc);
            }
            type_param_env_.pop_back();
        }
        return lower_cpython_function(n.name, n.decorator_list, defaults, n.loc,
                                      kwdefaults, tp_cells, tp_tuple,
                                      &*n.args, &n.returns);
    }

    bool lower_cpython_function(const std::string& name,
                                const std::vector<expr>& decorators,
                                ir::Value defaults, const SourceLoc& loc,
                                ir::Value kwdefaults = {},
                                std::map<std::string, ir::Value> extra_cells = {},
                                ir::Value tp_tuple = {},
                                const arguments* ann_args = nullptr,
                                const std::optional<Box<expr>>* ann_ret = nullptr) {
        const GenexpEntry* gf = find_genexp(loc);
        if (!gf) return err("no compiled code object for this function",
                            "async function definitions", loc);
        ir::Value closure;
        if (!gf->freevars.empty()) {
            bool cok = true;
            closure = call_capi_imm("PyTuple_New", {},
                                    (std::int64_t)gf->freevars.size(), 0, loc, &cok);
            if (!cok) return false;
            mark_owned(closure);
            for (std::size_t i = 0; i < gf->freevars.size(); ++i) {
                const std::string& fv2 = gf->freevars[i];
                ir::Value cell;
                if (auto eit = extra_cells.find(fv2); eit != extra_cells.end()) {
                    cell = eit->second;
                    emit(ir::Instr{ir::Op::IncRef, {cell}, std::nullopt,
                                   Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
                } else if (fv2 == "__class__" && !class_cells_.empty()) {
                    cell = class_cells_.back();
                    emit(ir::Instr{ir::Op::IncRef, {cell}, std::nullopt,
                                   Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
                    if (!class_cell_used_.empty()) class_cell_used_.back() = 1;
                } else if (fv2 == "__classdict__" && !class_dict_cells_.empty()) {
                    cell = class_dict_cells_.back();
                    emit(ir::Instr{ir::Op::IncRef, {cell}, std::nullopt,
                                   Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
                } else {
                    auto cit = cells_.find(fv2);
                    if (cit == cells_.end())
                        return err("function captures '" + fv2 +
                                   "', which has no closure cell here", "yield", loc);
                    cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                    emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned,
                                   fv2, cit->second, 0, loc, make_landing_pad(loc)});
                    mark_owned(cell);
                }
                call_capi_imm("PyTuple_SetItem", {closure, cell},
                              (std::int64_t)i, 1, loc, &cok);      // steals
                if (!cok) return false;
            }
        }
        // Decorators are evaluated BEFORE the function object exists
        // (CPython's bytecode order); see evaluate_decorators.
        std::vector<ir::Value> dvals;
        if (!decorators.empty()) {
            bool dek = true;
            dvals = evaluate_decorators(decorators, &dek);
            if (!dek) return false;
        }
        ir::Value fv = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::MakeGenFunc,
                       {closure.valid() ? closure : ir::Value{},
                        defaults.valid() ? defaults : ir::Value{},
                        kwdefaults.valid() ? kwdefaults : ir::Value{}},
                       fv, Ownership::Owned, gf->code, 0, 0, loc,
                       make_landing_pad(loc)});
        mark_owned(fv);
        if (closure.valid() && owns(closure)) release(closure, loc);
        if (defaults.valid() && owns(defaults)) release(defaults, loc);
        if (kwdefaults.valid() && owns(kwdefaults)) release(kwdefaults, loc);
        if (tp_tuple.valid()) {
            ir::Value key = const_str("__type_params__", loc);
            bool tok = true;
            call_capi("PyObject_SetAttr", {fv, key, tp_tuple}, loc, &tok, {key});
            if (!tok) return false;
            if (owns(tp_tuple)) release(tp_tuple, loc);
        }
        for (auto& [nm, cell] : extra_cells)
            if (owns(cell)) release(cell, loc);
        if (ann_args) {
            if (!attach_func_annotate(fv, *ann_args,
                    ann_ret ? *ann_ret : std::optional<Box<expr>>{}, loc))
                return false;
        }
        bool okd = true;
        fv = apply_decorators(decorators, dvals, fv, loc, &okd);
        if (!okd) return false;
        if (!class_ns_.empty()) {
            ir::Value m = call_capi("pyc_rt_bind_method", {fv}, loc, &okd, {fv});
            if (!okd) return false;
            mark_owned(m);
            store_name(name, m, loc);
            return true;
        }
        store_name(name, fv, loc);
        return true;
    }

    bool lower_functiondef(const FunctionDef& n) {
        // Captured before push_back: fn_idx_ is still the enclosing function.
        // A method's class_ns_ is set, so it is not the stable global name.
        const bool defined_at_module = fn_idx_ == 0 && class_ns_.empty();
        const arguments& a = *n.args;

        // Positional params first, then keyword-only. They are ordinary slots;
        // what makes them keyword-only is that the trampoline's positional
        // binding stops at nargs.
        // Order is load-bearing: positional-only first, then ordinary, then
        // keyword-only. The trampoline binds positionally from 0 and by
        // keyword from nposonly, so the `/` and `*` markers are expressed
        // entirely by where the counts fall in this one list.
        std::vector<std::string> params;
        for (const arg& p : a.posonlyargs) params.push_back(p.arg);
        for (const arg& p : a.args) params.push_back(p.arg);
        for (const arg& p : a.kwonlyargs) params.push_back(p.arg);
        const int nkwonly = (int)a.kwonlyargs.size();
        const int nposonly = (int)a.posonlyargs.size();

        // Defaults are evaluated ONCE, here, in the enclosing scope -- not per
        // call. That is the behaviour behind the mutable-default surprise, and
        // evaluating them at call time would be a different language.
        bool dok = true;
        ir::Value defaults;
        if (!a.defaults.empty()) {
            defaults = call_capi_imm("PyTuple_New", {},
                                     (std::int64_t)a.defaults.size(), 0, n.loc, &dok);
            if (!dok) return false;
            mark_owned(defaults);
            for (std::size_t i = 0; i < a.defaults.size(); ++i) {
                ir::Value d = lower_expr(a.defaults[i], &dok);
                if (!dok) return false;
                call_capi_imm("PyTuple_SetItem", {defaults, d},
                              (std::int64_t)i, 1, n.loc, &dok);   // steals d
                if (!dok) return false;
            }
        }

        // Keyword-only defaults are a DICT keyed by name, not a tuple:
        // kw_defaults is parallel to kwonlyargs with a hole where a parameter
        // is required, and a tuple cannot carry a hole. Evaluated here, once,
        // in the enclosing scope, exactly like the positional defaults.
        ir::Value kwdefaults;
        if (nkwonly > 0) {
            bool any = false;
            for (const auto& kd : a.kw_defaults) if (kd.has_value()) any = true;
            if (any) {
                kwdefaults = call_capi("PyDict_New", {}, n.loc, &dok);
                if (!dok) return false;
                mark_owned(kwdefaults);
                for (std::size_t i = 0; i < a.kw_defaults.size() && i < a.kwonlyargs.size(); ++i) {
                    if (!a.kw_defaults[i].has_value()) continue;   // required
                    ir::Value d = lower_expr(*a.kw_defaults[i].value(), &dok);
                    if (!dok) return false;
                    // The key must be the PUBLISHED spelling: the trampoline
                    // and the adopted code object both see the mangled name
                    // (CPython mangles a class-body parameter before it
                    // compiles it, so co_kwonlydefaults carries "_X__a").
                    // Keying by the raw "__a" makes the lookup miss and the
                    // default is silently dropped -- the caller then gets a
                    // TypeError for an argument that has a default.
                    ir::Value k = const_str(mangle_ident(a.kwonlyargs[i].arg), n.loc);
                    call_capi("PyDict_SetItem", {kwdefaults, k, d}, n.loc, &dok, {k, d});
                    if (!dok) return false;
                }
            }
        }

        // The qualname is fixed BEFORE the body is lowered, because lowering
        // the body pushes this function's own scope onto qual_.
        const std::string fn_qualname =
            (!func_globals_.empty() && func_globals_.back().count(n.name))
                ? n.name : qualname(n.name);

        std::map<std::string, ir::Value> tp_cells;
        ir::Value tp_tuple;
        if (!n.type_params.empty()) {
            std::vector<std::pair<std::string, ir::Value>> bindings;
            if (!emit_type_params(n.type_params, n.loc, &tp_tuple, &bindings))
                return false;
            for (auto& [nm, tv] : bindings) {
                ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::CellNew, {}, cell, Ownership::Owned, nm,
                               0, 0, n.loc, make_landing_pad(n.loc)});
                mark_owned(cell);
                emit(ir::Instr{ir::Op::CellSet, {cell, tv}, std::nullopt,
                               Ownership::NotAnObject, nm, 0, 0, n.loc, std::nullopt});
                tp_cells[nm] = cell;
                if (owns(tv)) release(tv, n.loc);
            }
            type_param_env_.pop_back();
        }

        // A def containing yield, and every async def, has its body compiled
        // by CPython and run by the interpreter (rebuild/GENERATORS.md).
        if (find_genexp(n.loc))
            return lower_cpython_function(n.name, n.decorator_list, defaults, n.loc,
                                          kwdefaults, tp_cells, tp_tuple,
                                          &*n.args, &n.returns);

        // Save the enclosing function's state: a nested def is lowered into a
        // separate ir::Function, and must not inherit the outer local map.
        std::size_t outer_fn = fn_idx_;
        std::size_t outer_blk = blk_;
        auto outer_locals = locals_;
        auto outer_owned = owned_;
        auto outer_loops = loops_;
        // try_stack_ too: a def inside a try otherwise emitted landing pads
        // branching to the ENCLOSING function's handler block, which is not a
        // label in this function at all.
        auto outer_tries = try_stack_;
        // Same reasoning, and it was missed: a `return` inside a def written
        // in a try/finally or a `with` body handed its value to the ENCLOSING
        // function's pending cleanup and branched to that cleanup's block --
        // "use of undefined value '%bbN'", and the module failed to assemble.
        // Pre-existing for try/finally, and reached far more code once `with`
        // gained a cleanup of its own, because unittest suites nest defs
        // inside `with` constantly.
        auto outer_fins = fin_stack_;
        auto outer_handled = handled_stack_;
        auto outer_fin_depth = fin_loop_depth_;
        // frame_owned_ must be saved too. A method lowered inside a class body
        // would otherwise inherit the class's namespace dict, and its landing
        // pads would emit a decref for a value defined in a DIFFERENT
        // function -- which LLVM rejects as "does not dominate all uses".
        auto outer_frame = frame_owned_;
        auto outer_class_ns = class_ns_;
        auto outer_class_cells = class_cells_;
        auto outer_class_dict_cells = class_dict_cells_;
        auto outer_cells = cells_;
        auto outer_enclosing = enclosing_cells_;
        auto outer_ints = int_locals_;
        auto outer_floats = float_locals_;
        auto outer_live = live_i64_;
        auto outer_force_boxed = force_boxed_ints_;
        auto outer_ranges = range_n_;
        auto outer_tp_env = type_param_env_;
        auto outer_comp_only = comp_only_;
        auto outer_comp_fast = comp_fast_;
        auto outer_comp_restores = comp_restores_;

        // *args and **kwargs get their own local slots, after the named
        // parameters and before everything else the body binds.
        std::vector<std::string> slotnames = params;
        int vararg_slot = -1, kwarg_slot = -1;
        if (a.vararg) { vararg_slot = (int)slotnames.size(); slotnames.push_back((*a.vararg)->arg); }
        if (a.kwarg)  { kwarg_slot  = (int)slotnames.size(); slotnames.push_back((*a.kwarg)->arg); }
        // *args / **kwargs stay out of the int set. Named parameters do not.
        std::set<std::string> star_names;
        if (a.vararg) star_names.insert((*a.vararg)->arg);
        if (a.kwarg) star_names.insert((*a.kwarg)->arg);

        // --- closure analysis -------------------------------------------
        std::vector<std::string> own_locals = function_locals(slotnames, n.body);
        std::set<std::string> glob_all = declared_globals(n.body);
        {
            std::set<std::string> extra;
            for (const std::string& g : glob_all) extra.insert(mangle_ident(g));
            glob_all.insert(extra.begin(), extra.end());
            own_locals.erase(std::remove_if(own_locals.begin(), own_locals.end(),
                [&](const std::string& l){ return glob_all.count(l); }),
                own_locals.end());
        }
        // A local is a CELL variable exactly when something nested reads it.
        // A name bound ONLY by a comprehension is not a binding for that
        // purpose: a nested function that mentions it does LOAD_GLOBAL, and
        // the function body does too. Making it a cell turned that NameError
        // into "cannot access free variable".
        std::set<std::string> inner = nested_reads(n.body);
        comp_only_ = comp_only_locals(slotnames, n.body);
        comp_fast_.clear();
        comp_restores_.clear();
        std::vector<std::string> cellvars;
        for (const std::string& l : own_locals)
            if (inner.count(l) && !comp_only_.count(l)) cellvars.push_back(l);

        if (std::getenv("PYC_DUMP_INTLOCALS")) {
            std::set<std::string> ints = int_locals(slotnames, n.body, inner, star_names);
            std::fprintf(stderr, "intlocals %s:", n.name.c_str());
            for (const std::string& l : own_locals)
                std::fprintf(stderr, " %s%s", l.c_str(), ints.count(l) ? "*" : "");
            std::fprintf(stderr, "\n");
        }
        // A name is FREE when this function (or something nested in it) reads
        // it, it is not local here, and an enclosing function holds it in a
        // cell. Searching outward is what makes depth-3 nesting work.
        std::vector<std::string> freevars;
        {
            // Every name mentioned in this body, nested scopes included.
            //
            // This used to be `inner` plus stmt_names(), and stmt_names()
            // funnels through free_locals(), which reports only names present
            // in the ENCLOSING scope's locals_. That is right for a
            // comprehension's hidden arguments and wrong here, because
            // lower_classdef legitimately clears locals_ before lowering a
            // class body -- names in a class body are not fast locals. So a
            // method of a class defined inside a function saw an EMPTY set of
            // directly-read names, found no free variables, and fell through
            // to load.global. `output.append(...)` inside such a method raised
            // NameError while the class BODY reading the same local worked.
            //
            // all_reads() is over-approximate on purpose. The filters below
            // are what make it exact: a name that this function binds is its
            // own local, and a name with no cell in any enclosing scope is not
            // free. Over-reporting costs an unused closure cell; under-
            // reporting reads the wrong variable.
            std::set<std::string> reads = all_reads(n.body);
            reads.insert(inner.begin(), inner.end());
            // `global x` means module scope even if an enclosing function has
            // a cell named x. Capturing it would read a different variable.
            for (const std::string& g : glob_all) reads.erase(g);
            // A `nonlocal` name is free even if it is only ever written.
            std::set<std::string> nl = declared_nonlocals(n.body);
            reads.insert(nl.begin(), nl.end());
            reads.erase("__class__");
            // Mentioning super or __class__ inside a class body captures the
            // implicit __class__ cell, exactly as CPython's symtable does.
            if (!class_cells_.empty()) {
                std::set<std::string> all = classcell_reads(n.body);
                if (all.count("super") || all.count("__class__")) {
                    reads.insert("__class__");
                    if (!class_cell_used_.empty()) class_cell_used_.back() = 1;
                }
                if (all.count("__classdict__")) reads.insert("__classdict__");
            }
            std::set<std::string> own(own_locals.begin(), own_locals.end());
            for (const std::string& r : reads) {
                if (own.count(r)) continue;
                if (r == "__class__" && !class_cells_.empty()) {
                    freevars.push_back(r);          // sourced from class_cells_
                    continue;
                }
                if (r == "__classdict__" && !class_dict_cells_.empty()) {
                    freevars.push_back(r);
                    continue;
                }
                bool in_enclosing = cells_.count(r) > 0;
                for (auto it = enclosing_cells_.rbegin();
                     !in_enclosing && it != enclosing_cells_.rend(); ++it)
                    in_enclosing = it->count(r) > 0;
                if (in_enclosing) freevars.push_back(r);
            }
            // CPython rejects `nonlocal x` with no binding in any enclosing
            // function scope at compile time. Falling through to the global
            // would run, and quietly write the wrong variable.
            for (const std::string& x : nl) {
                bool bound_outward = false;
                for (const std::string& f2 : freevars) if (f2 == x) { bound_outward = true; break; }
                if (!bound_outward) {
                    return err("no binding for nonlocal '" + x + "' found",
                               "nonlocal", n.loc);
                }
            }
        }
        // Closure cells for the nested function come from THIS function's
        // slots, so they must be read before the scope switches.
        for (const auto& [nm, cell] : tp_cells) {
            bool have = false;
            for (const std::string& f2 : freevars) if (f2 == nm) { have = true; break; }
            if (!have) freevars.push_back(nm);
        }
        // CPython mangles a class-body local before it allocates the slot.
        // The body still spells the name the way it was written, so each raw
        // name is aliased onto the mangled slot below. The published names
        // are the mangled ones: that is co_varnames, and it is what makes
        // the adopted code object's localsplus set match.
        std::vector<std::string> raw_all = own_locals;
        for (const std::string& fv2 : freevars) raw_all.push_back(fv2);
        std::vector<std::string> man_all;
        man_all.reserve(raw_all.size());
        for (const std::string& s : raw_all) man_all.push_back(mangle_ident(s));
        std::vector<std::string> man_free;
        man_free.reserve(freevars.size());
        for (const std::string& s : freevars) man_free.push_back(mangle_ident(s));
        std::vector<std::string> man_params;
        man_params.reserve(params.size());
        for (const std::string& s : params) man_params.push_back(mangle_ident(s));
        std::vector<std::string> alias_raw = raw_all;
        std::string adopted_code;
        if (const FuncCodeEntry* fc = take_func_code(fn_qualname, n.decorator_list.empty() ? n.loc.line : expr_loc(n.decorator_list.front()).line, n.loc.end_col)) {
            if (layout_ok(*fc, man_all, man_free, man_params)) {
                std::map<std::string, std::string> to_raw;
                bool clash = false;
                for (std::size_t i = 0; i < raw_all.size(); ++i) {
                    auto it = to_raw.find(man_all[i]);
                    if (it != to_raw.end() && it->second != raw_all[i]) {
                        clash = true;
                        break;
                    }
                    to_raw.emplace(man_all[i], raw_all[i]);
                }
                std::vector<std::string> ordered_raw;
                std::vector<std::string> ordered_free;
                bool map_ok = !clash && fc->locals.size() == raw_all.size();
                if (map_ok) {
                    for (const std::string& m : fc->locals) {
                        auto it = to_raw.find(m);
                        if (it == to_raw.end()) { map_ok = false; break; }
                        ordered_raw.push_back(it->second);
                    }
                }
                if (map_ok) {
                    for (const std::string& m : fc->freevars) {
                        auto it = to_raw.find(m);
                        if (it == to_raw.end()) { map_ok = false; break; }
                        ordered_free.push_back(it->second);
                    }
                }
                if (map_ok && ordered_raw.size() == fc->locals.size()
                    && ordered_free.size() == fc->freevars.size()) {
                    man_all = fc->locals;
                    alias_raw = std::move(ordered_raw);
                    freevars = std::move(ordered_free);
                    adopted_code = fc->code;
                }
            }
        }
        std::vector<std::string> all_locals = std::move(man_all);
        if (a.vararg) vararg_slot = slot_named(all_locals, mangle_ident((*a.vararg)->arg));
        if (a.kwarg) kwarg_slot = slot_named(all_locals, mangle_ident((*a.kwarg)->arg));
        // Closure cells for the nested function come from THIS function's
        // slots, so they must be read before the scope switches. Free-var
        // order is the adopted code object's order when one was installed.
        std::vector<ir::Value> closure_cells;
        for (const std::string& fv2 : freevars) {
            if (auto tit = tp_cells.find(fv2); tit != tp_cells.end()) {
                emit(ir::Instr{ir::Op::IncRef, {tit->second}, std::nullopt,
                               Ownership::NotAnObject, "", 0, 0, n.loc, std::nullopt});
                closure_cells.push_back(tit->second);
                continue;
            }
            if (fv2 == "__class__" && !class_cells_.empty()) {
                // Already a cell value in hand; it has no enclosing slot.
                ir::Value c = class_cells_.back();
                emit(ir::Instr{ir::Op::IncRef, {c}, std::nullopt,
                               Ownership::NotAnObject, "", 0, 0, n.loc, std::nullopt});
                closure_cells.push_back(c);
                continue;
            }
            if (fv2 == "__classdict__" && !class_dict_cells_.empty()) {
                ir::Value c = class_dict_cells_.back();
                emit(ir::Instr{ir::Op::IncRef, {c}, std::nullopt,
                               Ownership::NotAnObject, "", 0, 0, n.loc, std::nullopt});
                closure_cells.push_back(c);
                continue;
            }
            auto cit = cells_.find(fv2);
            if (cit == cells_.end()) continue;
            ir::Value c = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, c, Ownership::Owned, fv2,
                           cit->second, 0, n.loc, make_landing_pad(n.loc)});
            mark_owned(c);
            closure_cells.push_back(c);
        }

        mod_.functions.push_back(ir::Function{
            .name=n.name, .params=params, .nkwonly=nkwonly,
            .nposonly=nposonly, .next_value=1});
        fn_idx_ = mod_.functions.size() - 1;
        const std::size_t fn_index = fn_idx_;
        cur()->locals = all_locals;
        cur()->cellvars = cellvars;
        cur()->freevars = freevars;
        cur()->cpython_code = std::move(adopted_code);
        std::vector<std::pair<int, int>> nested;
        nested_scope_ranges(n.body, nested);
        int fn_end = n.loc.end_line ? n.loc.end_line : n.loc.line;
        for (const GenexpEntry& g : genexps_) {
            if (g.col < 0) {
                if (g.line == n.loc.line)
                    cur()->extra_marshal.push_back(g.code);
                continue;
            }
            if (g.line < n.loc.line || g.line > fn_end) continue;
            bool inner = false;
            for (auto [a, b] : nested)
                if (g.line >= a && g.line <= b) { inner = true; break; }
            if (!inner) cur()->extra_marshal.push_back(g.code);
        }
        // The body spells the name as written. Codegen allocates the int slot
        // under the published (possibly mangled) local name, so the set on the
        // function has to use that spelling or the slot is never created.
        {
            std::set<std::string> raw_ints = int_locals(slotnames, n.body, inner, star_names);
            int_locals_ = raw_ints;
            std::set<std::string> published;
            for (std::size_t i = 0; i < all_locals.size() && i < alias_raw.size(); ++i)
                if (raw_ints.count(alias_raw[i])) published.insert(all_locals[i]);
            cur()->int_locals = std::move(published);
            std::set<std::string> raw_fl = float_locals(slotnames, n.body, inner, raw_ints, star_names);
            float_locals_ = raw_fl;
            std::set<std::string> published_fl;
            for (std::size_t i = 0; i < all_locals.size() && i < alias_raw.size(); ++i)
                if (raw_fl.count(alias_raw[i])) published_fl.insert(all_locals[i]);
            cur()->float_locals = std::move(published_fl);
            if (std::getenv("PYC_DUMP_INTLOCALS")) {
                std::fprintf(stderr, "floatlocals %s:", n.name.c_str());
                for (const std::string& l : raw_fl)
                    std::fprintf(stderr, " %s", l.c_str());
                std::fprintf(stderr, "\n");
            }
        }
        live_i64_.clear();
        int_bounds_.clear();
        loop_trips_.clear();
        force_boxed_ints_ = false;
        range_n_ = 0;
        locals_.clear();
        for (std::uint32_t i = 0; i < all_locals.size(); ++i)
            locals_[all_locals[i]] = i;
        // The body names the local as written. The slot was allocated under
        // the mangled spelling so the adopted code object matches.
        for (std::size_t i = 0; i < alias_raw.size() && i < all_locals.size(); ++i)
            locals_[alias_raw[i]] = static_cast<std::uint32_t>(i);
        enclosing_cells_.push_back(cells_);
        cells_.clear();
        for (const std::string& c : cellvars) cells_[c] = locals_[c];
        for (const std::string& fv2 : freevars) cells_[fv2] = locals_[fv2];
        owned_.clear();
        loops_.clear();
        try_stack_.clear();
        fin_stack_.clear();
        handled_stack_.clear();
        fin_loop_depth_ = 0;
        frame_owned_.clear();
        class_ns_.clear();          // a method body is not a class body
        class_cells_.clear();       // nested defs LoadLocal __class__, not the class-body SSA
        class_dict_cells_.clear();
        type_param_env_.clear();
        auto outer_qual = qual_;
        // A name bound inside a function body is qualified through <locals>.
        // A method's qualname is "C.foo", so the class prefix stays, but the
        // enclosing FUNCTION contributes "name.<locals>". A `global def`
        // starts a new qualname root, the same as a module-level def.
        if (fn_qualname == n.name) qual_.clear();
        qual_.push_back(n.name + ".<locals>");
        cur()->blocks.push_back(ir::Block{"entry", {}});
        blk_ = 0;

        // Prologue: give each cell variable a cell. A parameter arrives as a
        // plain value, so its cell must be seeded with it and the slot
        // overwritten -- otherwise the nested function sees an empty cell.
        // These are not source statements: CPython's MAKE_CELL units carry the
        // def line but are never line-event marks, so a fresh frame must not
        // fire them. Lower them quietly so the first REAL statement owns the
        // fresh-frame line event.
        quiet_locs_ = true;
        for (const std::string& c : cellvars) {
            std::uint32_t slot = locals_[c];
            bool is_param = slot < params.size()
                         || (vararg_slot >= 0 && (int)slot == vararg_slot)
                         || (kwarg_slot >= 0 && (int)slot == kwarg_slot);
            ir::Value seed;
            if (is_param) {
                seed = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::LoadLocal, {}, seed, Ownership::Owned, c,
                               slot, 0, n.loc, std::nullopt});
                mark_owned(seed);
            }
            ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::CellNew,
                           seed.valid() ? std::vector<ir::Value>{seed}
                                        : std::vector<ir::Value>{},
                           cell, Ownership::Owned, c, 0, 0, n.loc,
                           make_landing_pad(n.loc)});
            mark_owned(cell);
            if (seed.valid()) release(seed, n.loc);
            emit(ir::Instr{ir::Op::StoreLocal, {cell}, std::nullopt,
                           Ownership::NotAnObject, c, slot, 0, n.loc, std::nullopt});
            release(cell, n.loc);
        }
        // IntLoad of a state-0 slot raises UnboundLocalError instead of
        // deopting. Copy each int parameter into its slot from the frame.
        // Exact i64 lands in state 1 with no extra reference. Anything else
        // lands in state 2. A parameter the body never stores would leak that
        // state-2 reference, so drop it: later loads only incref .b.
        {
            std::set<std::string> param_writes = all_writes(n.body);
            bool seed_ok = true;
            for (const std::string& p : params) {
                if (!int_locals_.count(p) || cells_.count(p)) continue;
                auto sit = locals_.find(p);
                if (sit == locals_.end()) continue;
                std::uint32_t slot = sit->second;
                ir::Value tok = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::SlotTake, {}, tok, Ownership::Owned, p,
                               slot, 0, n.loc, make_landing_pad(n.loc)});
                mark_owned(tok);
                ir::Value obj = call_capi_imm("PyTuple_GetItem", {tok}, 1, 1,
                                              n.loc, &seed_ok);
                if (!seed_ok) return false;
                auto store_back = [&]() {
                    emit(ir::Instr{ir::Op::StoreLocal, {obj}, std::nullopt,
                                   Ownership::NotAnObject, p, slot, 0, n.loc,
                                   std::nullopt});
                };
                if (param_writes.count(p)) {
                    store_back();
                    release(tok, n.loc);
                    continue;
                }
                ir::Value iv = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
                std::uint32_t okb = new_block("iparam.int");
                std::uint32_t bad = new_block("iparam.obj");
                std::uint32_t join = new_block("iparam.join");
                emit(ir::Instr{ir::Op::IntUnbox, {obj}, iv, Ownership::NotAnObject,
                               p, okb, bad, n.loc, std::nullopt});
                set_block(okb);
                store_back();
                release(tok, n.loc);
                emit_br(join, n.loc);
                set_block(bad);
                store_back();
                // .b holds one new reference (owned). This name is not
                // stored again, so the function-exit mirror sweep (codegen
                // emit_mirror_sweep) releases it at return. No decref here:
                // C20 Design 2 makes every mirror uniformly owned, and the
                // sweep drops it exactly once.
                release(tok, n.loc);
                emit_br(join, n.loc);
                set_block(join);
                (void)iv;
            }
        }
        // P2b: FloatLoad of a state-0 slot raises UnboundLocalError instead
        // of deopting. Copy each float parameter into its slot from the
        // frame. Exact floats land in state 1 with no extra reference.
        // Anything else lands in state 2. A parameter the body never stores
        // would leak that state-2 reference, so drop it: later loads only
        // incref .b, and the frame slot keeps the object alive for the call.
        {
            std::set<std::string> param_writes = all_writes(n.body);
            bool seed_ok = true;
            for (const std::string& p : params) {
                if (!float_locals_.count(p) || cells_.count(p)) continue;
                auto sit = locals_.find(p);
                if (sit == locals_.end()) continue;
                std::uint32_t slot = sit->second;
                ir::Value tok = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::SlotTake, {}, tok, Ownership::Owned, p,
                               slot, 0, n.loc, make_landing_pad(n.loc)});
                mark_owned(tok);
                ir::Value obj = call_capi_imm("PyTuple_GetItem", {tok}, 1, 1,
                                              n.loc, &seed_ok);
                if (!seed_ok) return false;
                auto store_back = [&]() {
                    emit(ir::Instr{ir::Op::StoreLocal, {obj}, std::nullopt,
                                   Ownership::NotAnObject, p, slot, 0, n.loc,
                                   std::nullopt});
                };
                if (param_writes.count(p)) {
                    store_back();
                    release(tok, n.loc);
                    continue;
                }
                ir::Value dbl = cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
                std::uint32_t okb = new_block("fparam.float");
                std::uint32_t bad = new_block("fparam.obj");
                std::uint32_t join = new_block("fparam.join");
                emit(ir::Instr{ir::Op::FloatUnbox, {obj}, dbl,
                               Ownership::NotAnObject, p, okb, bad, n.loc,
                               std::nullopt});
                set_block(okb);
                store_back();
                release(tok, n.loc);
                emit_br(join, n.loc);
                set_block(bad);
                store_back();
                // .b holds one new reference (owned). This name is not
                // stored again, so the function-exit mirror sweep (codegen
                // emit_mirror_sweep) releases it at return -- no decref here
                // (C20 Design 2, uniform ownership). Later loads only incref
                // .b, and the frame slot keeps the object alive for the call.
                release(tok, n.loc);
                emit_br(join, n.loc);
                set_block(join);
                (void)dbl;
            }
        }
        quiet_locs_ = false;

        // Register before the body so a recursive call and every later
        // function see the index. A rebound name does not change returns:
        // float_ret is set only when the name is eligible too.
        if (want_float_ret(n, defined_at_module, vararg_slot, kwarg_slot)) {
            cur()->float_ret = true;
            float_fn_[n.name] = fn_index;
            std::string spec;
            if (direct_params_of(n, &spec)) {
                cur()->float_direct = true;
                cur()->direct_params = std::move(spec);
            }
        }

        // Before the body, so a self-call can use the direct entry once
        // warmup has passed. The framed fallback stays a CallInt too: quiet
        // refusal is the object call, and a direct bail does not call it.
        bool ok = true;
        build_int_direct(n);
        func_globals_.push_back(glob_all);
        for (const stmt& s2 : n.body) if (!lower_stmt(s2)) { ok = false; break; }
        func_globals_.pop_back();
        if (ok) {
            // Falling off the end returns None. The line stays where the
            // last executed statement put it: CPython's implicit RETURN is
            // on that statement, and a def-line return reports f_lineno 0.
            SourceLoc no_line{};
            ir::Value none = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstNone, {}, none, Ownership::Owned, "",
                           0, 0, no_line, std::nullopt});
            emit(ir::Instr{ir::Op::Return, {none}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, no_line, std::nullopt});
        }

        fn_idx_ = outer_fn; blk_ = outer_blk; locals_ = outer_locals;
        owned_ = outer_owned; loops_ = outer_loops; try_stack_ = outer_tries;
        fin_stack_ = outer_fins; handled_stack_ = outer_handled;
        fin_loop_depth_ = outer_fin_depth;
        frame_owned_ = outer_frame; class_ns_ = outer_class_ns;
        class_cells_ = outer_class_cells;
        class_dict_cells_ = outer_class_dict_cells;
        cells_ = outer_cells; enclosing_cells_ = outer_enclosing;
        qual_ = outer_qual;
        int_locals_ = outer_ints;
        float_locals_ = outer_floats;
        live_i64_ = outer_live;
        force_boxed_ints_ = outer_force_boxed;
        range_n_ = outer_ranges;
        type_param_env_ = outer_tp_env;
        comp_only_ = outer_comp_only;
        comp_fast_ = outer_comp_fast;
        comp_restores_ = std::move(outer_comp_restores);
        if (!ok) return false;

        // Bind the callable in the enclosing scope, by the same store path any
        // other assignment uses -- a def is not special.
        ir::Value fv = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        // Reference the function by INDEX, not name. Two classes can each
        // define `who`, and looking it up by name both picked the wrong one
        // and emitted a duplicate LLVM symbol.
        // target/target_else carry the *args and **kwargs slot indices,
        // biased by one so 0 can mean "absent".
        // args[0] defaults, args[1] kwdefaults, args[2..] the closure cells.
        std::vector<ir::Value> mkargs{defaults.valid() ? defaults : ir::Value{},
                                      kwdefaults.valid() ? kwdefaults : ir::Value{}};
        for (const ir::Value& c : closure_cells) mkargs.push_back(c);
        // Decorators are evaluated BEFORE the function object exists
        // (CPython's bytecode order); see evaluate_decorators.
        std::vector<ir::Value> dvals;
        if (!n.decorator_list.empty()) {
            bool dek = true;
            dvals = evaluate_decorators(n.decorator_list, &dek);
            if (!dek) return false;
        }
        ir::Instr mk{ir::Op::MakeFunction, mkargs,
                     fv, Ownership::Owned, fn_qualname,
                     (std::uint32_t)(vararg_slot + 1),
                     (std::uint32_t)(kwarg_slot + 1),
                     n.loc, make_landing_pad(n.loc)};
        mk.imm = (std::int64_t)fn_index;
        mk.has_imm = true;
        emit(std::move(mk));
        mark_owned(fv);
        if (defaults.valid() && owns(defaults)) release(defaults, n.loc);
        if (kwdefaults.valid() && owns(kwdefaults)) release(kwdefaults, n.loc);
        if (tp_tuple.valid()) {
            ir::Value key = const_str("__type_params__", n.loc);
            bool tok = true;
            call_capi("PyObject_SetAttr", {fv, key, tp_tuple}, n.loc, &tok, {key});
            if (!tok) return false;
            if (owns(tp_tuple)) release(tp_tuple, n.loc);
        }
        // MakeFunction does not consume the cells -- it INCREFs them into the
        // closure tuple -- so the references loaded above are still ours. The
        // lambda path already released them; this one leaked one cell per
        // free variable, on every nested def that captures anything.
        // They were marked owned AFTER outer_owned was saved, so the restore
        // above dropped them from the owned set: re-mark before releasing.
        for (const ir::Value& c : closure_cells) { mark_owned(c); release(c, n.loc); }
        if (!set_docstring(fv, n.body, n.loc)) return false;
        if (!attach_func_annotate(fv, n)) return false;
        // A pyc function is a descriptor now, so a method in a class dict
        // binds self by itself; pyc_rt_bind_method is a pass-through kept so
        // the class path has one place to change if that stops being true.
        if (!class_ns_.empty()) {
            bool okm = true;
            fv = apply_decorators(n.decorator_list, dvals, fv, n.loc, &okm);
            if (!okm) return false;
            ir::Value m = call_capi("pyc_rt_bind_method", {fv}, n.loc, &okm, {fv});
            if (!okm) return false;
            mark_owned(m);
            store_name(n.name, m, n.loc);
            return true;
        }
        fv = apply_decorators(n.decorator_list, dvals, fv, n.loc, &ok);
        if (!ok) return false;
        store_name(n.name, fv, n.loc);
        return true;
    }

    // CPython evaluates the decorator expressions BEFORE the function object
    // exists (the MAKE_FUNCTION unit comes after the decorator CALLs in the
    // bytecode), then applies them bottom-up, each on its decorator's line:
    // @a @b def f  ->  f = a(b(f)). Keeping the two phases separate in that
    // order is what makes the LINE stream identical: the frame sits on the
    // innermost decorator's line when the make runs, so the first
    // application is a line change and fires, exactly like the oracle.
    std::vector<ir::Value> evaluate_decorators(const std::vector<expr>& decos,
                                               bool* ok) {
        std::vector<ir::Value> ds;
        ds.reserve(decos.size());
        for (const auto& d : decos) {
            ir::Value v = lower_expr(d, ok);
            if (!*ok) return {};
            ds.push_back(v);
        }
        return ds;
    }

    ir::Value apply_decorators(const std::vector<expr>& decos,
                               const std::vector<ir::Value>& ds,
                               ir::Value fv, const SourceLoc& loc, bool* ok) {
        for (int i = (int)ds.size() - 1; i >= 0; --i) {
            ir::Value d = ds[static_cast<std::size_t>(i)];
            const SourceLoc dloc = expr_loc(decos[static_cast<std::size_t>(i)]);
            ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            std::vector<ir::Value> args{d, fv};
            emit(ir::Instr{ir::Op::CallObject, args, out, Ownership::Owned, "",
                           0, 0, dloc, make_landing_pad(dloc)});
            if (owns(d)) release(d, dloc);
            if (owns(fv)) release(fv, dloc);
            mark_owned(out);
            fv = out;
        }
        return fv;
    }

    void kill_float_name(const std::string& n) {
        if (n.empty() || n == "_") return;
        float_bind_[n].killed = true;
    }
    void note_float_def(const std::string& n) {
        if (n.empty()) return;
        float_bind_[n].defs++;
    }
    bool float_name_eligible(const std::string& n) const {
        if (float_bind_all_killed_) return false;
        auto it = float_bind_.find(n);
        if (it == float_bind_.end()) return false;
        return it->second.defs == 1 && !it->second.killed;
    }
    void note_float_expr_binds(const expr& e, bool module,
                               const std::set<std::string>& globs) {
        for (const std::string& n : walrus_writes(e))
            if (module || globs.count(n)) kill_float_name(n);
    }
    void note_float_target(const expr& t, bool module,
                           const std::set<std::string>& globs) {
        if (const Name* n = std::get_if<Name>(&t.v)) {
            if (module || globs.count(n->id)) kill_float_name(n->id);
            return;
        }
        if (const Tuple* n = std::get_if<Tuple>(&t.v)) {
            for (const expr& e : n->elts) note_float_target(e, module, globs);
            return;
        }
        if (const List* n = std::get_if<List>(&t.v)) {
            for (const expr& e : n->elts) note_float_target(e, module, globs);
            return;
        }
        if (const Starred* n = std::get_if<Starred>(&t.v)) {
            if (n->value) note_float_target(*n->value, module, globs);
        }
    }
    void note_float_alias(const alias& a, bool dotted, bool module,
                          const std::set<std::string>& globs) {
        if (!a.asname && a.name == "*") {
            float_bind_all_killed_ = true;
            return;
        }
        std::string name = a.asname ? *a.asname : a.name;
        if (dotted && !a.asname) {
            auto dot = name.find('.');
            if (dot != std::string::npos) name = name.substr(0, dot);
        }
        if (module || globs.count(name)) kill_float_name(name);
    }
    void note_float_pat_name(const std::optional<std::string>& name, bool module,
                             const std::set<std::string>& globs) {
        if (!name || name->empty() || *name == "_") return;
        if (module || globs.count(*name)) kill_float_name(*name);
    }
    void note_float_pattern(const pattern& p, bool module,
                            const std::set<std::string>& globs) {
        std::visit(ov{
            [&](const MatchAs& n) {
                note_float_pat_name(n.name, module, globs);
                if (n.pattern) note_float_pattern(**n.pattern, module, globs);
            },
            [&](const MatchStar& n) { note_float_pat_name(n.name, module, globs); },
            [&](const MatchMapping& n) {
                note_float_pat_name(n.rest, module, globs);
                for (const expr& k : n.keys) note_float_expr_binds(k, module, globs);
                for (const pattern& s : n.patterns)
                    note_float_pattern(s, module, globs);
            },
            [&](const MatchOr& n) {
                for (const pattern& s : n.patterns)
                    note_float_pattern(s, module, globs);
            },
            [&](const MatchSequence& n) {
                for (const pattern& s : n.patterns)
                    note_float_pattern(s, module, globs);
            },
            [&](const MatchClass& n) {
                if (n.cls) note_float_expr_binds(*n.cls, module, globs);
                for (const pattern& s : n.patterns)
                    note_float_pattern(s, module, globs);
                for (const pattern& s : n.kwd_patterns)
                    note_float_pattern(s, module, globs);
            },
            [&](const MatchValue& n) {
                if (n.value) note_float_expr_binds(*n.value, module, globs);
            },
            [&](const MatchSingleton&) {},
        }, p.v);
    }
    void note_float_args(const arguments& a, bool module,
                         const std::set<std::string>& globs) {
        auto ann = [&](const arg& p) {
            if (p.annotation) note_float_expr_binds(**p.annotation, module, globs);
        };
        for (const arg& p : a.posonlyargs) ann(p);
        for (const arg& p : a.args) ann(p);
        if (a.vararg) ann(**a.vararg);
        for (const arg& p : a.kwonlyargs) ann(p);
        if (a.kwarg) ann(**a.kwarg);
        for (const expr& d : a.defaults) note_float_expr_binds(d, module, globs);
        for (const auto& kd : a.kw_defaults)
            if (kd) note_float_expr_binds(**kd, module, globs);
    }
    void note_float_type_params(const std::vector<type_param>& tps, bool module,
                                const std::set<std::string>& globs) {
        for (const type_param& tp : tps) {
            std::visit(ov{
                [&](const TypeVar& n) {
                    if (n.bound) note_float_expr_binds(**n.bound, module, globs);
                    if (n.default_value)
                        note_float_expr_binds(**n.default_value, module, globs);
                },
                [&](const ParamSpec& n) {
                    if (n.default_value)
                        note_float_expr_binds(**n.default_value, module, globs);
                },
                [&](const TypeVarTuple& n) {
                    if (n.default_value)
                        note_float_expr_binds(**n.default_value, module, globs);
                },
            }, tp.v);
        }
    }
    template <class Def>
    void note_float_def_stmt(const Def& n, bool module,
                             const std::set<std::string>& globs, bool counts) {
        if (counts && module) note_float_def(n.name);
        else if (module || globs.count(n.name)) kill_float_name(n.name);
        for (const expr& d : n.decorator_list)
            note_float_expr_binds(d, module, globs);
        if (n.args) note_float_args(*n.args, module, globs);
        if (n.returns) note_float_expr_binds(**n.returns, module, globs);
        note_float_type_params(n.type_params, module, globs);
        note_float_scope(n.body, false);
    }
    void note_float_handler(const excepthandler& h, bool module,
                            const std::set<std::string>& globs) {
        const ExceptHandler& eh = std::get<ExceptHandler>(h.v);
        if (eh.type) note_float_expr_binds(**eh.type, module, globs);
        note_float_pat_name(eh.name, module, globs);
        note_float_stmts(eh.body, module, globs);
    }
    void note_float_stmt(const stmt& s, bool module,
                         const std::set<std::string>& globs) {
        std::visit(ov{
            [&](const FunctionDef& n) { note_float_def_stmt(n, module, globs, true); },
            [&](const AsyncFunctionDef& n) {
                note_float_def_stmt(n, module, globs, false);
            },
            [&](const ClassDef& n) {
                if (module || globs.count(n.name)) kill_float_name(n.name);
                for (const expr& b : n.bases) note_float_expr_binds(b, module, globs);
                for (const keyword& k : n.keywords)
                    if (k.value) note_float_expr_binds(*k.value, module, globs);
                for (const expr& d : n.decorator_list)
                    note_float_expr_binds(d, module, globs);
                note_float_type_params(n.type_params, module, globs);
                note_float_scope(n.body, false);
            },
            [&](const Assign& n) {
                for (const expr& t : n.targets) note_float_target(t, module, globs);
                if (n.value) note_float_expr_binds(*n.value, module, globs);
            },
            [&](const AugAssign& n) {
                if (n.target) note_float_target(*n.target, module, globs);
                if (n.value) note_float_expr_binds(*n.value, module, globs);
            },
            [&](const AnnAssign& n) {
                if (n.value && n.target) note_float_target(*n.target, module, globs);
                if (n.annotation) note_float_expr_binds(*n.annotation, module, globs);
                if (n.value) note_float_expr_binds(**n.value, module, globs);
            },
            [&](const Delete& n) {
                for (const expr& t : n.targets) note_float_target(t, module, globs);
            },
            [&](const For& n) {
                if (n.target) note_float_target(*n.target, module, globs);
                if (n.iter) note_float_expr_binds(*n.iter, module, globs);
                note_float_stmts(n.body, module, globs);
                note_float_stmts(n.orelse, module, globs);
            },
            [&](const AsyncFor& n) {
                if (n.target) note_float_target(*n.target, module, globs);
                if (n.iter) note_float_expr_binds(*n.iter, module, globs);
                note_float_stmts(n.body, module, globs);
                note_float_stmts(n.orelse, module, globs);
            },
            [&](const While& n) {
                if (n.test) note_float_expr_binds(*n.test, module, globs);
                note_float_stmts(n.body, module, globs);
                note_float_stmts(n.orelse, module, globs);
            },
            [&](const If& n) {
                if (n.test) note_float_expr_binds(*n.test, module, globs);
                note_float_stmts(n.body, module, globs);
                note_float_stmts(n.orelse, module, globs);
            },
            [&](const With& n) {
                for (const withitem& w : n.items) {
                    if (w.context_expr)
                        note_float_expr_binds(*w.context_expr, module, globs);
                    if (w.optional_vars)
                        note_float_target(**w.optional_vars, module, globs);
                }
                note_float_stmts(n.body, module, globs);
            },
            [&](const AsyncWith& n) {
                for (const withitem& w : n.items) {
                    if (w.context_expr)
                        note_float_expr_binds(*w.context_expr, module, globs);
                    if (w.optional_vars)
                        note_float_target(**w.optional_vars, module, globs);
                }
                note_float_stmts(n.body, module, globs);
            },
            [&](const Try& n) {
                note_float_stmts(n.body, module, globs);
                note_float_stmts(n.orelse, module, globs);
                note_float_stmts(n.finalbody, module, globs);
                for (const excepthandler& h : n.handlers)
                    note_float_handler(h, module, globs);
            },
            [&](const TryStar& n) {
                note_float_stmts(n.body, module, globs);
                note_float_stmts(n.orelse, module, globs);
                note_float_stmts(n.finalbody, module, globs);
                for (const excepthandler& h : n.handlers)
                    note_float_handler(h, module, globs);
            },
            [&](const Match& n) {
                if (n.subject) note_float_expr_binds(*n.subject, module, globs);
                for (const match_case& c : n.cases) {
                    if (c.pattern) note_float_pattern(*c.pattern, module, globs);
                    if (c.guard) note_float_expr_binds(**c.guard, module, globs);
                    note_float_stmts(c.body, module, globs);
                }
            },
            [&](const Import& n) {
                for (const alias& a : n.names)
                    note_float_alias(a, true, module, globs);
            },
            [&](const ImportFrom& n) {
                for (const alias& a : n.names)
                    note_float_alias(a, false, module, globs);
            },
            [&](const TypeAlias& n) {
                if (n.name) note_float_target(*n.name, module, globs);
                note_float_type_params(n.type_params, module, globs);
                if (n.value) note_float_expr_binds(*n.value, module, globs);
            },
            [&](const Expr& n) {
                if (n.value) note_float_expr_binds(*n.value, module, globs);
            },
            [&](const Return& n) {
                if (n.value) note_float_expr_binds(**n.value, module, globs);
            },
            [&](const Assert& n) {
                if (n.test) note_float_expr_binds(*n.test, module, globs);
                if (n.msg) note_float_expr_binds(**n.msg, module, globs);
            },
            [&](const Raise& n) {
                if (n.exc) note_float_expr_binds(**n.exc, module, globs);
                if (n.cause) note_float_expr_binds(**n.cause, module, globs);
            },
            [&](const Global&) {}, [&](const Nonlocal&) {},
            [&](const Pass&) {}, [&](const Break&) {}, [&](const Continue&) {},
        }, s.v);
    }
    void note_float_stmts(const std::vector<stmt>& body, bool module,
                          const std::set<std::string>& globs) {
        for (const stmt& s : body) note_float_stmt(s, module, globs);
    }
    void note_float_scope(const std::vector<stmt>& body, bool module) {
        std::set<std::string> globs;
        if (!module) globs = declared_globals(body);
        note_float_stmts(body, module, globs);
    }

    // Covers: every way out returns an arithmetic float. Falls: a path can
    // reach the implicit None. Bad: a return that is not that float, or a
    // try/with whose cleanup this entry does not replay.
    enum class FloatRetKind { Covers, Falls, Bad };

    bool is_float_return_expr(const expr& e) const {
        if (const UnaryOp* u = std::get_if<UnaryOp>(&e.v)) {
            if (u->operand && std::holds_alternative<UAdd>(u->op.v))
                return is_float_return_expr(*u->operand);
        }
        if (std::holds_alternative<Name>(e.v)) return false;
        return is_float_expr(e);
    }
    bool const_float_return(const expr& e) const {
        if (const Constant* c = std::get_if<Constant>(&e.v))
            return std::holds_alternative<ConstFloat>(c->value.v);
        if (const UnaryOp* u = std::get_if<UnaryOp>(&e.v)) {
            if (!u->operand) return false;
            if (std::holds_alternative<UAdd>(u->op.v)
                || std::holds_alternative<USub>(u->op.v))
                return const_float_return(*u->operand);
        }
        return false;
    }
    FloatRetKind cover_stmts(const std::vector<stmt>& body) {
        FloatRetKind k = FloatRetKind::Falls;
        for (const stmt& s : body) {
            FloatRetKind t = cover_stmt(s);
            if (t == FloatRetKind::Bad) return FloatRetKind::Bad;
            if (t == FloatRetKind::Covers) k = FloatRetKind::Covers;
        }
        return k;
    }
    FloatRetKind cover_stmt(const stmt& s) {
        return std::visit(ov{
            [&](const Return& n) -> FloatRetKind {
                if (!n.value || !is_float_return_expr(**n.value))
                    return FloatRetKind::Bad;
                return FloatRetKind::Covers;
            },
            [&](const Raise&) -> FloatRetKind { return FloatRetKind::Covers; },
            [&](const If& n) -> FloatRetKind {
                FloatRetKind t = cover_stmts(n.body);
                FloatRetKind e = cover_stmts(n.orelse);
                if (t == FloatRetKind::Bad || e == FloatRetKind::Bad)
                    return FloatRetKind::Bad;
                if (t == FloatRetKind::Covers && e == FloatRetKind::Covers)
                    return FloatRetKind::Covers;
                return FloatRetKind::Falls;
            },
            [&](const For& n) -> FloatRetKind {
                if (cover_stmts(n.body) == FloatRetKind::Bad
                    || cover_stmts(n.orelse) == FloatRetKind::Bad)
                    return FloatRetKind::Bad;
                return FloatRetKind::Falls;
            },
            [&](const While& n) -> FloatRetKind {
                if (cover_stmts(n.body) == FloatRetKind::Bad
                    || cover_stmts(n.orelse) == FloatRetKind::Bad)
                    return FloatRetKind::Bad;
                return FloatRetKind::Falls;
            },
            [&](const Match& n) -> FloatRetKind {
                for (const match_case& c : n.cases)
                    if (cover_stmts(c.body) == FloatRetKind::Bad)
                        return FloatRetKind::Bad;
                return FloatRetKind::Falls;
            },
            [&](const Try&) -> FloatRetKind { return FloatRetKind::Bad; },
            [&](const TryStar&) -> FloatRetKind { return FloatRetKind::Bad; },
            [&](const With&) -> FloatRetKind { return FloatRetKind::Bad; },
            [&](const AsyncWith&) -> FloatRetKind { return FloatRetKind::Bad; },
            [&](const AsyncFor&) -> FloatRetKind { return FloatRetKind::Bad; },
            [&](const FunctionDef&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const AsyncFunctionDef&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const ClassDef&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const AnnAssign&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const Assert&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const Assign&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const AugAssign&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const Break&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const Continue&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const Delete&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const Expr&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const Global&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const Import&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const ImportFrom&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const Nonlocal&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const Pass&) -> FloatRetKind { return FloatRetKind::Falls; },
            [&](const TypeAlias&) -> FloatRetKind { return FloatRetKind::Falls; },
        }, s.v);
    }
    // Parameter names, i64 constants, float constants, unary +/- and
    // + - * /. A call, subscript, attribute, walrus, or any other node
    // stays on the framed entry. Pow stays framed: its domain check is
    // a library call, not this entry.
    bool direct_expr(const expr& e) const {
        if (const Constant* c = std::get_if<Constant>(&e.v)) {
            if (std::holds_alternative<ConstFloat>(c->value.v)) return true;
            const ConstBigInt* i = std::get_if<ConstBigInt>(&c->value.v);
            std::int64_t tmp;
            return i && parse_i64(i->digits, &tmp);
        }
        if (const Name* n = std::get_if<Name>(&e.v)) return is_param(n->id);
        if (const UnaryOp* u = std::get_if<UnaryOp>(&e.v)) {
            if (!u->operand) return false;
            if (!std::holds_alternative<UAdd>(u->op.v)
                && !std::holds_alternative<USub>(u->op.v))
                return false;
            return direct_expr(*u->operand);
        }
        if (const BinOp* b = std::get_if<BinOp>(&e.v)) {
            if (!b->left || !b->right) return false;
            if (!std::holds_alternative<Add>(b->op.v)
                && !std::holds_alternative<Sub>(b->op.v)
                && !std::holds_alternative<Mult>(b->op.v)
                && !std::holds_alternative<Div>(b->op.v))
                return false;
            return direct_expr(*b->left) && direct_expr(*b->right);
        }
        return false;
    }
    // One return of that expression, and any number of passes. Every
    // parameter is an int local or a float local, so the direct entry
    // has an unboxed argument for each.
    bool direct_params_of(const FunctionDef& n, std::string* spec) const {
        spec->clear();
        int returns = 0;
        for (const stmt& s : n.body) {
            if (std::holds_alternative<Pass>(s.v)) continue;
            const Return* r = std::get_if<Return>(&s.v);
            if (!r || !r->value || !direct_expr(**r->value)) return false;
            ++returns;
        }
        if (returns != 1) return false;
        for (const std::string& p : cur()->params) {
            if (int_locals_.count(p)) *spec += 'i';
            // P2h-ii 2(b): a float-candidate param (the B1 typing rule,
            // scope.cpp) gets the 'd' spec. The P2b deferral that kept 'd'
            // unreachable is retired: the direct body now admits FloatLoad
            // (codegen direct_loud_ok) and loads the param slot unconditionally
            // -- the prologue seeds it state-1 and no direct-whitelisted op
            // stores a slot, so .s is provably 1 (notes/p2h-ii-findings.md B5).
            // A param in NEITHER set still refuses the direct entry (I1a).
            else if (float_locals_.count(p)) *spec += 'd';
            else return false;
        }
        return true;
    }

    // C15. Direct i64 body for a function whose parameters are ints, whose
    // free variables are ints it only reads (the recursive name is not one),
    // and whose body is int arithmetic, bitwise ops, shifts, comparisons,
    // if, while, assignment, and calls to itself. Failure leaves the framed
    // function in place and does not register the name.
    void build_int_direct(const FunctionDef& n) {
        const arguments& a = *n.args;
        if (!n.decorator_list.empty() || !n.type_params.empty()) return;
        if (a.vararg || a.kwarg || !a.kwonlyargs.empty() || !a.defaults.empty())
            return;
        if (!cur()->cellvars.empty()) return;
        if (cur()->params.empty() && n.body.empty()) return;
        for (const std::string& p : cur()->params)
            if (!int_locals_.count(p) || cells_.count(p)) return;

        std::vector<int> free_idx;
        std::vector<std::string> free_names;
        for (int i = 0; i < (int)cur()->freevars.size(); ++i) {
            const std::string& fv = cur()->freevars[i];
            if (fv == n.name) continue;
            if (fv == "__class__" || fv == "__classdict__") return;
            free_idx.push_back(i);
            free_names.push_back(fv);
        }

        struct Bld {
            std::vector<ir::Block> blocks;
            std::uint32_t cur = 0;
            std::uint32_t bail = 1;
            bool failed = false;
            ir::Function* fn = nullptr;
            std::uint32_t nb(const char* lab) {
                blocks.push_back(ir::Block{lab, {}});
                return (std::uint32_t)blocks.size() - 1;
            }
            ir::Value i64() {
                return fn->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            }
            ir::Value i32() {
                return fn->fresh(ir::Type{ir::Type::Kind::Bool, {}});
            }
            void emit(ir::Instr in) {
                if (failed) return;
                if (cur >= blocks.size()) { failed = true; return; }
                if (!blocks[cur].instrs.empty()
                    && ir::is_terminator(blocks[cur].instrs.back().op)) {
                    failed = true;
                    return;
                }
                blocks[cur].instrs.push_back(std::move(in));
            }
        };
        Bld b;
        b.fn = cur();
        b.nb("entry");
        b.nb("ibail");
        b.nb("iprop");
        {
            ir::Instr bail;
            bail.op = ir::Op::IntBail;
            b.blocks[1].instrs.push_back(bail);
            ir::Instr prop;
            prop.op = ir::Op::IntPropagate;
            b.blocks[2].instrs.push_back(prop);
        }
        b.cur = 0;

        using Env = std::map<std::string, ir::Value>;
        Env env;
        // eval reads this map. Branches point it at their copy so a store
        // in a loop body is visible to the next expression in that body.
        Env* ep = &env;
        std::vector<std::uint32_t> arg_ids;
        auto bind_arg = [&](const std::string& name) {
            ir::Value v = b.i64();
            arg_ids.push_back(v.id);
            env[name] = v;
        };
        for (const std::string& p : cur()->params) bind_arg(p);
        for (const std::string& fv : free_names) bind_arg(fv);

        const std::int64_t kMin = std::int64_t{-9223372036854775807LL - 1};
        auto reject = [&]() { b.failed = true; };

        std::function<std::optional<ir::Value>(const expr&)> eval;
        std::function<std::optional<ir::Value>(const expr&)> eval_cond;
        enum class Flow { Falls, Always, Bad };
        std::function<Flow(const stmt&)> one;
        std::function<Flow(const std::vector<stmt>&)> seq;

        auto br_to = [&](std::uint32_t t) {
            ir::Instr in;
            in.op = ir::Op::Br;
            in.target = t;
            b.emit(std::move(in));
        };
        auto emit_ovf = [&](ir::Op op, ir::Value x, ir::Value y) -> ir::Value {
            ir::Value r = b.i64();
            std::uint32_t c = b.nb("iov");
            ir::Instr in;
            in.op = op;
            in.args = {x, y};
            in.result = r;
            in.target = c;
            in.target_else = b.bail;
            b.emit(std::move(in));
            b.cur = c;
            return r;
        };
        auto emit_bit = [&](ir::Op op, ir::Value x, ir::Value y) -> ir::Value {
            ir::Value r = b.i64();
            ir::Instr in;
            in.op = op;
            if (y.valid()) in.args = {x, y};
            else in.args = {x};
            in.result = r;
            b.emit(std::move(in));
            return r;
        };
        auto emit_c = [&](std::int64_t v) -> std::optional<ir::Value> {
            if (v == kMin) { reject(); return std::nullopt; }
            ir::Value r = b.i64();
            ir::Instr in;
            in.op = ir::Op::I64Const;
            in.result = r;
            in.text = std::to_string(v);
            b.emit(std::move(in));
            return r;
        };
        auto cmp_imm = [&](const cmpop& op) -> int {
            int imm = -1;
            std::visit(ov{
                [&](const Eq&) { imm = 2; },
                [&](const NotEq&) { imm = 3; },
                [&](const Lt&) { imm = 0; },
                [&](const LtE&) { imm = 1; },
                [&](const Gt&) { imm = 4; },
                [&](const GtE&) { imm = 5; },
                [&](const In&) { imm = -1; },
                [&](const NotIn&) { imm = -1; },
                [&](const Is&) { imm = -1; },
                [&](const IsNot&) { imm = -1; },
            }, op.v);
            return imm;
        };
        auto is_self = [&](const std::string& id) {
            if (id != n.name) return false;
            if (is_param(id)) return false;
            if (locals_.count(id) && !cells_.count(id)) return false;
            return true;
        };
        auto can_store = [&](const std::string& id) {
            if (id == n.name) return false;
            if (cells_.count(id)) return false;
            auto it = locals_.find(id);
            return it != locals_.end();
        };

        eval = [&](const expr& e) -> std::optional<ir::Value> {
            if (b.failed) return std::nullopt;
            std::optional<ir::Value> out;
            std::visit(ov{
                [&](const Constant& c) {
                    const ConstBigInt* i = std::get_if<ConstBigInt>(&c.value.v);
                    std::int64_t v = 0;
                    if (!i || !parse_i64(i->digits, &v)) { reject(); return; }
                    out = emit_c(v);
                },
                [&](const Name& nm) {
                    auto it = ep->find(nm.id);
                    if (it == ep->end()) { reject(); return; }
                    out = it->second;
                },
                [&](const UnaryOp& u) {
                    if (!u.operand) { reject(); return; }
                    auto inner = eval(*u.operand);
                    if (!inner) { reject(); return; }
                    if (std::holds_alternative<UAdd>(u.op.v)) { out = *inner; return; }
                    if (std::holds_alternative<USub>(u.op.v)) {
                        ir::Value r = b.i64();
                        std::uint32_t c = b.nb("ineg");
                        ir::Instr in;
                        in.op = ir::Op::IntNegOvf;
                        in.args = {*inner};
                        in.result = r;
                        in.target = c;
                        in.target_else = b.bail;
                        b.emit(std::move(in));
                        b.cur = c;
                        out = r;
                        return;
                    }
                    if (std::holds_alternative<Invert>(u.op.v)) {
                        out = emit_bit(ir::Op::IntBitNot, *inner, {});
                        return;
                    }
                    reject();
                },
                [&](const BinOp& bp) {
                    if (!bp.left || !bp.right) { reject(); return; }
                    auto L = eval(*bp.left);
                    auto R = eval(*bp.right);
                    if (!L || !R) { reject(); return; }
                    ir::Op op = ir::Op::IntAddOvf;
                    bool shift = false;
                    bool bit = false;
                    if (std::holds_alternative<Add>(bp.op.v)) op = ir::Op::IntAddOvf;
                    else if (std::holds_alternative<Sub>(bp.op.v)) op = ir::Op::IntSubOvf;
                    else if (std::holds_alternative<Mult>(bp.op.v)) op = ir::Op::IntMulOvf;
                    else if (std::holds_alternative<BitAnd>(bp.op.v)) {
                        op = ir::Op::IntAnd; bit = true;
                    } else if (std::holds_alternative<BitOr>(bp.op.v)) {
                        op = ir::Op::IntOr; bit = true;
                    } else if (std::holds_alternative<BitXor>(bp.op.v)) {
                        op = ir::Op::IntXor; bit = true;
                    } else if (std::holds_alternative<LShift>(bp.op.v)) {
                        op = ir::Op::IntLShift; shift = true;
                    } else if (std::holds_alternative<RShift>(bp.op.v)) {
                        op = ir::Op::IntRShift; shift = true;
                    } else { reject(); return; }
                    if (bit) out = emit_bit(op, *L, *R);
                    else if (shift) out = emit_ovf(op, *L, *R);
                    else out = emit_ovf(op, *L, *R);
                },
                [&](const Call& c) {
                    if (!c.func || !c.keywords.empty()) { reject(); return; }
                    for (const expr& arg : c.args)
                        if (std::holds_alternative<Starred>(arg.v)) { reject(); return; }
                    const Name* nm = std::get_if<Name>(&c.func->v);
                    if (!nm || !is_self(nm->id)) { reject(); return; }
                    if ((int)c.args.size() != (int)cur()->params.size()) {
                        reject(); return;
                    }
                    std::vector<ir::Value> argv;
                    for (const expr& arg : c.args) {
                        auto v = eval(arg);
                        if (!v) { reject(); return; }
                        argv.push_back(*v);
                    }
                    for (const std::string& fv : free_names) {
                        auto it = ep->find(fv);
                        if (it == ep->end()) { reject(); return; }
                        argv.push_back(it->second);
                    }
                    ir::Value r = b.i64();
                    std::uint32_t cblk = b.nb("irc");
                    ir::Instr in;
                    in.op = ir::Op::IntRecur;
                    in.args = std::move(argv);
                    in.result = r;
                    in.target = cblk;
                    b.emit(std::move(in));
                    b.cur = cblk;
                    out = r;
                },
                [&](const Attribute&) { reject(); },
                [&](const Await&) { reject(); },
                [&](const BoolOp&) { reject(); },
                [&](const Compare&) { reject(); },
                [&](const Dict&) { reject(); },
                [&](const DictComp&) { reject(); },
                [&](const FormattedValue&) { reject(); },
                [&](const GeneratorExp&) { reject(); },
                [&](const IfExp&) { reject(); },
                [&](const Interpolation&) { reject(); },
                [&](const JoinedStr&) { reject(); },
                [&](const Lambda&) { reject(); },
                [&](const List&) { reject(); },
                [&](const ListComp&) { reject(); },
                [&](const NamedExpr&) { reject(); },
                [&](const Set&) { reject(); },
                [&](const SetComp&) { reject(); },
                [&](const Slice&) { reject(); },
                [&](const Starred&) { reject(); },
                [&](const Subscript&) { reject(); },
                [&](const TemplateStr&) { reject(); },
                [&](const Tuple&) { reject(); },
                [&](const Yield&) { reject(); },
                [&](const YieldFrom&) { reject(); },
            }, e.v);
            if (b.failed || !out || !out->valid()) return std::nullopt;
            return out;
        };

        eval_cond = [&](const expr& e) -> std::optional<ir::Value> {
            if (b.failed) return std::nullopt;
            if (const Compare* c = std::get_if<Compare>(&e.v)) {
                if (!c->left || c->ops.size() != 1 || c->comparators.size() != 1)
                    { reject(); return std::nullopt; }
                int imm = cmp_imm(c->ops[0]);
                if (imm < 0) { reject(); return std::nullopt; }
                auto L = eval(*c->left);
                auto R = eval(c->comparators[0]);
                if (!L || !R) return std::nullopt;
                ir::Value r = b.i32();
                ir::Instr in;
                in.op = ir::Op::IntCmp;
                in.args = {*L, *R};
                in.result = r;
                in.imm = imm;
                in.has_imm = true;
                b.emit(std::move(in));
                return r;
            }
            auto v = eval(e);
            if (!v) return std::nullopt;
            auto z = emit_c(0);
            if (!z) return std::nullopt;
            ir::Value r = b.i32();
            ir::Instr in;
            in.op = ir::Op::IntCmp;
            in.args = {*v, *z};
            in.result = r;
            in.imm = 3;
            in.has_imm = true;
            b.emit(std::move(in));
            return r;
        };

        auto merge_env = [&](const Env& lt, const Env& rt,
                             std::uint32_t from_l, std::uint32_t from_r,
                             std::uint32_t join) {
            Env m;
            for (const auto& kv : lt) {
                auto it = rt.find(kv.first);
                if (it == rt.end()) continue;
                if (kv.second.id == it->second.id) {
                    m[kv.first] = kv.second;
                    continue;
                }
                ir::Value pv = b.i64();
                ir::Instr phi;
                phi.op = ir::Op::Phi;
                phi.args = {kv.second, it->second};
                phi.phi_blocks = {from_l, from_r};
                phi.result = pv;
                b.blocks[join].instrs.push_back(std::move(phi));
                m[kv.first] = pv;
            }
            return m;
        };

        seq = [&](const std::vector<stmt>& body) -> Flow {
            for (const stmt& s : body) {
                if (b.failed) return Flow::Bad;
                Flow f = one(s);
                if (f == Flow::Bad) return Flow::Bad;
                if (f == Flow::Always) return Flow::Always;
            }
            return b.failed ? Flow::Bad : Flow::Falls;
        };

        one = [&](const stmt& s) -> Flow {
            if (b.failed) return Flow::Bad;
            Flow flow = Flow::Falls;
            std::visit(ov{
                [&](const Pass&) {},
                [&](const Expr& ex) {
                    if (!ex.value || !eval(*ex.value)) reject();
                },
                [&](const Return& r) {
                    if (!r.value) { reject(); flow = Flow::Bad; return; }
                    auto v = eval(**r.value);
                    if (!v) { flow = Flow::Bad; return; }
                    ir::Instr in;
                    in.op = ir::Op::ReturnInt;
                    in.args = {*v};
                    b.emit(std::move(in));
                    flow = Flow::Always;
                },
                [&](const Assign& as) {
                    if (as.targets.size() != 1 || !as.value) { reject(); return; }
                    const Name* nm = std::get_if<Name>(&as.targets[0].v);
                    if (!nm || !can_store(nm->id)) { reject(); return; }
                    auto v = eval(*as.value);
                    if (!v) return;
                    (*ep)[nm->id] = *v;
                },
                [&](const AugAssign& ag) {
                    if (!ag.target || !ag.value) { reject(); return; }
                    const Name* nm = std::get_if<Name>(&ag.target->v);
                    if (!nm || !can_store(nm->id)) { reject(); return; }
                    auto it = ep->find(nm->id);
                    if (it == ep->end()) { reject(); return; }
                    ir::Value lhs = it->second;
                    auto rhs = eval(*ag.value);
                    if (!rhs) return;
                    ir::Op op = ir::Op::IntAddOvf;
                    bool bit = false;
                    bool shift = false;
                    if (std::holds_alternative<Add>(ag.op.v)) op = ir::Op::IntAddOvf;
                    else if (std::holds_alternative<Sub>(ag.op.v)) op = ir::Op::IntSubOvf;
                    else if (std::holds_alternative<Mult>(ag.op.v)) op = ir::Op::IntMulOvf;
                    else if (std::holds_alternative<BitAnd>(ag.op.v)) {
                        op = ir::Op::IntAnd; bit = true;
                    } else if (std::holds_alternative<BitOr>(ag.op.v)) {
                        op = ir::Op::IntOr; bit = true;
                    } else if (std::holds_alternative<BitXor>(ag.op.v)) {
                        op = ir::Op::IntXor; bit = true;
                    } else if (std::holds_alternative<LShift>(ag.op.v)) {
                        op = ir::Op::IntLShift; shift = true;
                    } else if (std::holds_alternative<RShift>(ag.op.v)) {
                        op = ir::Op::IntRShift; shift = true;
                    } else { reject(); return; }
                    ir::Value r = (bit ? emit_bit(op, lhs, *rhs)
                                       : emit_ovf(op, lhs, *rhs));
                    (void)shift;
                    if (b.failed) return;
                    (*ep)[nm->id] = r;
                },
                [&](const If& iff) {
                    if (!iff.test) { reject(); flow = Flow::Bad; return; }
                    std::uint32_t th = b.nb("ith");
                    std::uint32_t el = b.nb("iel");
                    std::uint32_t jn = b.nb("ij");
                    auto cond = eval_cond(*iff.test);
                    if (!cond) { flow = Flow::Bad; return; }
                    ir::Instr br;
                    br.op = ir::Op::CondBr;
                    br.args = {*cond};
                    br.target = th;
                    br.target_else = el;
                    b.emit(std::move(br));
                    Env* parent = ep;
                    Env et = *parent;
                    ep = &et;
                    b.cur = th;
                    Flow ft = seq(iff.body);
                    std::uint32_t from_t = b.cur;
                    if (ft == Flow::Falls) br_to(jn);
                    Env ee = *parent;
                    ep = &ee;
                    b.cur = el;
                    Flow fe = seq(iff.orelse);
                    std::uint32_t from_e = b.cur;
                    if (fe == Flow::Falls) br_to(jn);
                    ep = parent;
                    if (ft == Flow::Bad || fe == Flow::Bad) {
                        flow = Flow::Bad; return;
                    }
                    if (ft == Flow::Always && fe == Flow::Always) {
                        if (b.blocks[jn].instrs.empty()) {
                            ir::Instr dead;
                            dead.op = ir::Op::IntBail;
                            b.blocks[jn].instrs.push_back(dead);
                        }
                        flow = Flow::Always;
                        return;
                    }
                    b.cur = jn;
                    if (ft == Flow::Falls && fe == Flow::Falls)
                        *parent = merge_env(et, ee, from_t, from_e, jn);
                    else if (ft == Flow::Falls) *parent = std::move(et);
                    else *parent = std::move(ee);
                    flow = Flow::Falls;
                },
                [&](const While& wh) {
                    if (!wh.test) { reject(); flow = Flow::Bad; return; }
                    std::set<std::string> wr = all_writes(wh.body);
                    std::vector<std::string> carried;
                    for (const auto& kv : *ep)
                        if (wr.count(kv.first)) carried.push_back(kv.first);
                    std::uint32_t pre = b.cur;
                    std::uint32_t head = b.nb("iwh");
                    std::uint32_t bodyb = b.nb("iwb");
                    std::uint32_t exitb = b.nb("iwx");
                    std::uint32_t orelb = wh.orelse.empty() ? exitb : b.nb("iwo");
                    br_to(head);
                    b.cur = head;
                    struct Slot { std::string name; std::size_t at; };
                    std::vector<Slot> slots;
                    for (const std::string& name : carried) {
                        ir::Value pv = b.i64();
                        ir::Instr phi;
                        phi.op = ir::Op::Phi;
                        phi.args = {(*ep)[name]};
                        phi.phi_blocks = {pre};
                        phi.result = pv;
                        slots.push_back({name, b.blocks[head].instrs.size()});
                        b.blocks[head].instrs.push_back(std::move(phi));
                        (*ep)[name] = pv;
                    }
                    auto cond = eval_cond(*wh.test);
                    if (!cond) { flow = Flow::Bad; return; }
                    ir::Instr cbr;
                    cbr.op = ir::Op::CondBr;
                    cbr.args = {*cond};
                    cbr.target = bodyb;
                    cbr.target_else = orelb;
                    b.emit(std::move(cbr));
                    Env* parent = ep;
                    Env body_env = *parent;
                    ep = &body_env;
                    b.cur = bodyb;
                    Flow fb = seq(wh.body);
                    ep = parent;
                    if (fb == Flow::Bad) { flow = Flow::Bad; return; }
                    if (fb == Flow::Falls) {
                        std::uint32_t latch = b.cur;
                        br_to(head);
                        for (const Slot& sl : slots) {
                            auto it = body_env.find(sl.name);
                            if (it == body_env.end()) { reject(); flow = Flow::Bad; return; }
                            ir::Instr& phi = b.blocks[head].instrs[sl.at];
                            phi.args.push_back(it->second);
                            phi.phi_blocks.push_back(latch);
                        }
                    }
                    if (wh.orelse.empty()) {
                        b.cur = exitb;
                        flow = Flow::Falls;
                        return;
                    }
                    Env eo = *parent;
                    ep = &eo;
                    b.cur = orelb;
                    Flow fo = seq(wh.orelse);
                    ep = parent;
                    if (fo == Flow::Bad) { flow = Flow::Bad; return; }
                    if (fo == Flow::Falls) {
                        br_to(exitb);
                        b.cur = exitb;
                        *parent = std::move(eo);
                        flow = Flow::Falls;
                        return;
                    }
                    if (b.blocks[exitb].instrs.empty()) {
                        ir::Instr dead;
                        dead.op = ir::Op::IntBail;
                        b.blocks[exitb].instrs.push_back(dead);
                    }
                    flow = Flow::Always;
                },
                [&](const AnnAssign&) { reject(); },
                [&](const Assert&) { reject(); },
                [&](const AsyncFor&) { reject(); },
                [&](const AsyncFunctionDef&) { reject(); },
                [&](const AsyncWith&) { reject(); },
                [&](const Break&) { reject(); },
                [&](const ClassDef&) { reject(); },
                [&](const Continue&) { reject(); },
                [&](const Delete&) { reject(); },
                [&](const For&) { reject(); },
                [&](const FunctionDef&) { reject(); },
                [&](const Global&) { reject(); },
                [&](const Import&) { reject(); },
                [&](const ImportFrom&) { reject(); },
                [&](const Match&) { reject(); },
                [&](const Nonlocal&) { reject(); },
                [&](const Raise&) { reject(); },
                [&](const Try&) { reject(); },
                [&](const TryStar&) { reject(); },
                [&](const TypeAlias&) { reject(); },
                [&](const With&) { reject(); },
            }, s.v);
            if (b.failed) return Flow::Bad;
            return flow;
        };

        Flow top = seq(n.body);
        if (b.failed || top != Flow::Always) return;
        bool saw_ret = false;
        for (const ir::Block& blk : b.blocks) {
            if (blk.instrs.empty() || !ir::is_terminator(blk.instrs.back().op))
                return;
            for (std::size_t i = 0; i + 1 < blk.instrs.size(); ++i)
                if (ir::is_terminator(blk.instrs[i].op)) return;
            for (const ir::Instr& in : blk.instrs)
                if (in.op == ir::Op::ReturnInt) saw_ret = true;
        }
        if (!saw_ret) return;
        for (const ir::Instr& in : b.blocks[0].instrs)
            if (in.op == ir::Op::Phi) return;

        const std::uint32_t nb = (std::uint32_t)b.blocks.size();
        std::vector<std::vector<std::uint32_t>> preds(nb);
        for (std::uint32_t i = 0; i < nb; ++i) {
            const ir::Instr& t = b.blocks[i].instrs.back();
            auto add = [&](std::uint32_t d) {
                if (d < nb) preds[d].push_back(i);
            };
            switch (t.op) {
                case ir::Op::Br: add(t.target); break;
                case ir::Op::CondBr:
                    add(t.target); add(t.target_else); break;
                case ir::Op::IntAddOvf:
                case ir::Op::IntSubOvf:
                case ir::Op::IntMulOvf:
                case ir::Op::IntNegOvf:
                case ir::Op::IntLShift:
                case ir::Op::IntRShift:
                case ir::Op::IntRecur:
                    add(t.target);
                    break;
                default: break;
            }
        }
        for (std::uint32_t i = 0; i < nb; ++i) {
            for (const ir::Instr& in : b.blocks[i].instrs) {
                if (in.op != ir::Op::Phi) continue;
                if (in.phi_blocks.size() != in.args.size()) return;
                std::vector<std::uint32_t> left = preds[i];
                for (std::uint32_t p : in.phi_blocks) {
                    auto it = std::find(left.begin(), left.end(), p);
                    if (it == left.end()) return;
                    left.erase(it);
                }
                if (!left.empty()) return;
            }
        }

        cur()->int_direct = true;
        cur()->int_free_idx = std::move(free_idx);
        cur()->int_free = std::move(free_names);
        cur()->int_arg_ids = std::move(arg_ids);
        cur()->idirect = std::move(b.blocks);
        int_fn_[n.name] = fn_idx_;
    }

    bool want_float_ret(const FunctionDef& n, bool module_level,
                        int vararg_slot, int kwarg_slot) {
        if (!module_level || !n.decorator_list.empty() || !n.type_params.empty())
            return false;
        if (vararg_slot >= 0 || kwarg_slot >= 0) return false;
        if (!cur()->freevars.empty()) return false;
        if (!float_name_eligible(n.name)) return false;
        return cover_stmts(n.body) == FloatRetKind::Covers;
    }

    struct FVal;
    bool emit_return_float(const FVal& v, const std::vector<ir::Value>& snap,
                           const SourceLoc& loc) {
        {
            bool gok = true;
            call_capi("pyc_rt_gil_acquire", {}, loc, &gok);
            if (!gok) return false;
        }
        if (!pop_open_handlers(loc)) return false;
        drop_open_handled_exc(loc);
        fast_drop(v, loc);
        for (const ir::Value& o : snap)
            if (!v.obj.valid() || o.id != v.obj.id) emit_decref(o, loc);
        owned_.clear();
        ir::Instr ret{ir::Op::ReturnFloat, {v.dbl}, std::nullopt,
                      Ownership::NotAnObject, "", 0, 0, loc,
                      make_landing_pad(loc)};
        emit(std::move(ret));
        return true;
    }

    bool lower_return_float(const expr& e, const SourceLoc& loc) {
        FVal v;
        if (!emit_fval(e, &v, loc)) {
            if (!diags_.had_error())
                return err("internal: float return did not lower", "return", loc);
            return false;
        }
        // An i64 operand boxes as a PyLong. Returning it as a float would
        // change the value the caller sees.
        if (v.from_int) {
            bool ok = true;
            ir::Value obj = materialize(v, loc, &ok);
            if (!ok || !obj.valid()) return false;
            return finish_return(obj, loc);
        }
        if ((v.pure || v.dbl_ready()) && v.dbl.valid()) {
            auto snap = owned_;
            return emit_return_float(v, snap, loc);
        }
        if (!v.ok.valid() || !v.dbl.valid()) {
            if (!diags_.had_error())
                return err("internal: float return has no value", "return", loc);
            return false;
        }
        auto snap = owned_;
        std::uint32_t fast = new_block("fret.fast");
        std::uint32_t slow = new_block("fret.slow");
        emit_condbr(v.ok, fast, slow, loc);
        set_block(fast);
        if (!emit_return_float(v, snap, loc)) return false;
        set_block(slow);
        owned_ = snap;
        bool ok = true;
        ir::Value obj = materialize(v, loc, &ok);
        if (!ok || !obj.valid()) return false;
        return finish_return(obj, loc);
    }

    bool float_call_ok(const Call& c) const {
        if (!c.func || !c.keywords.empty()) return false;
        const Name* n = std::get_if<Name>(&c.func->v);
        if (!n) return false;
        if (locals_.count(n->id) || cells_.count(n->id) || comp_only_.count(n->id))
            return false;
        auto it = float_fn_.find(n->id);
        if (it == float_fn_.end() || it->second >= mod_.functions.size())
            return false;
        const ir::Function& callee = mod_.functions[it->second];
        if (!callee.float_ret || callee.nkwonly != 0 || !callee.freevars.empty())
            return false;
        for (const expr& a : c.args)
            if (std::holds_alternative<Starred>(a.v)) return false;
        return (int)c.args.size() == (int)callee.params.size();
    }

    // An i64 the caller already holds, or a float constant. Anything that
    // would need a deopt (a slot load, a float local) is not an argument
    // of the direct entry: the whole call stays boxed, and the argument
    // expressions still run once on that path.
    bool direct_arg(const expr& e, char kind, bool* is_const, std::int64_t* iconst,
                    double* fconst, ir::Value* live) const {
        *is_const = false;
        if (kind == 'i') {
            if (const Constant* c = std::get_if<Constant>(&e.v)) {
                const ConstBigInt* i = std::get_if<ConstBigInt>(&c->value.v);
                if (!i || !parse_i64(i->digits, iconst)) return false;
                *is_const = true;
                return true;
            }
            if (const Name* nm = std::get_if<Name>(&e.v)) {
                auto lv = live_i64_.find(nm->id);
                if (lv == live_i64_.end()) return false;
                *live = lv->second;
                return true;
            }
            return false;
        }
        if (kind == 'd') {
            if (const Constant* c = std::get_if<Constant>(&e.v)) {
                const ConstFloat* f = std::get_if<ConstFloat>(&c->value.v);
                if (!f) return false;
                *is_const = true;
                *fconst = f->value;
                return true;
            }
            return false;
        }
        return false;
    }

    bool emit_float_call(const Call& c, FVal* out, const SourceLoc& loc) {
        const Name* n = std::get_if<Name>(&c.func->v);
        if (!n) return false;
        auto it = float_fn_.find(n->id);
        if (it == float_fn_.end()) return false;
        const std::int64_t callee_idx = static_cast<std::int64_t>(it->second);
        bool callee_direct = false;
        std::string spec;
        if (it->second < mod_.functions.size()) {
            const ir::Function& cf = mod_.functions[it->second];
            callee_direct = cf.float_direct;
            spec = cf.direct_params;
        }
        struct Pending {
            bool is_const = false;
            bool is_f64 = false;
            std::int64_t iconst = 0;
            double fconst = 0;
            ir::Value live;
            // P2h-ii 2(c): a 'd' arg that is a float local. The callsite
            // FloatLoads its slot to a double; a miss (state != 1) keeps the
            // WHOLE call boxed. Never sitofp: every framed edge boxes the
            // direct args to reconstruct the frame, so a converted int arg
            // would reconstruct as FLOAT where CPython's frame holds the
            // original int -- an f_locals/traceback divergence (B2).
            bool is_load = false;
            std::string load_name;
            std::uint32_t load_slot = 0;
        };
        std::vector<Pending> pending;
        bool use_direct = callee_direct && spec.size() == c.args.size();
        bool any_load = false;
        if (use_direct) {
            pending.resize(c.args.size());
            for (std::size_t i = 0; i < c.args.size(); ++i) {
                Pending& p = pending[i];
                if (!direct_arg(c.args[i], spec[i], &p.is_const, &p.iconst,
                                &p.fconst, &p.live)) {
                    // The one widening of direct_arg: a 'd' arg naming a
                    // float local (not a cell) loads at the callsite. Any
                    // other failure keeps the whole call boxed (I1a).
                    if (spec[i] == 'd') {
                        if (const Name* nm = std::get_if<Name>(&c.args[i].v)) {
                            auto lit = locals_.find(nm->id);
                            if (lit != locals_.end()
                                && float_locals_.count(nm->id)
                                && !cells_.count(nm->id)) {
                                p.is_load = true;
                                p.load_name = nm->id;
                                p.load_slot = lit->second;
                                any_load = true;
                            }
                        }
                    }
                    if (!p.is_load) {
                        use_direct = false;
                        break;
                    }
                }
                p.is_f64 = spec[i] == 'd';
            }
        }
        if (cur()->float_locals.empty())
            cur()->float_locals.insert(".pyc.float.scratch");

        // P2h-ii 2(c): the load-eligible split. A FloatLoad chain over the
        // 'd' float-local args: HIT runs the direct machinery with the loaded
        // doubles, MISS runs the FULL boxed machinery (the whole call stays
        // boxed -- the original objects go to the framed callee). The two
        // instances are the emission below verbatim, per instance, sharing
        // only the done block; the out triple is a phi over all branches.
        if (use_direct && any_load) {
            std::vector<ir::Value> loaded(c.args.size());
            std::uint32_t cur_b = blk_;
            std::vector<std::uint32_t> miss_blocks;
            for (std::size_t i = 0; i < c.args.size(); ++i) {
                if (!pending[i].is_load) continue;
                std::uint32_t hit = new_block("fcall.ldhit");
                std::uint32_t miss = new_block("fcall.ldmiss");
                miss_blocks.push_back(miss);
                ir::Value dblv =
                    cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
                ir::Instr in{ir::Op::FloatLoad, {}, dblv, Ownership::NotAnObject,
                             pending[i].load_name, 0, 0, loc,
                             make_landing_pad(loc)};
                in.has_imm = true;
                in.imm = pending[i].load_slot;
                in.target = hit;
                in.target_else = miss;
                set_block(cur_b);
                emit(std::move(in));
                loaded[i] = dblv;
                cur_b = hit;
            }
            std::uint32_t done = new_block("fcall.done");
            std::vector<ir::Value> p_ok, p_dbl, p_obj;
            std::vector<std::uint32_t> p_blks;
            auto machinery = [&](bool direct) -> bool {
                bool ok2 = true;
                ir::Value callee2 = lower_expr(*c.func, &ok2);
                if (!ok2 || !callee2.valid()) return false;
                std::vector<ir::Value> margs;
                margs.reserve(c.args.size());
                if (direct) {
                    for (std::size_t i = 0; i < c.args.size(); ++i) {
                        const Pending& p = pending[i];
                        if (p.is_load) margs.push_back(loaded[i]);
                        else if (p.is_f64) margs.push_back(emit_f64(p.fconst, loc));
                        else if (p.is_const) margs.push_back(emit_i64(p.iconst, loc));
                        else margs.push_back(p.live);
                    }
                } else {
                    for (const expr& a : c.args) {
                        ir::Value v = lower_expr(a, &ok2);
                        if (!ok2 || !v.valid()) return false;
                        margs.push_back(v);
                    }
                }
                if (!owns(callee2)) mark_owned(callee2);
                if (!direct)
                    for (const ir::Value& a : margs)
                        if (!owns(a)) mark_owned(a);
                std::uint32_t okb2 = new_block("fcall.ok");
                std::uint32_t elseb2 = new_block("fcall.else");
                std::uint32_t uok2 = new_block("fcall.uok");
                std::uint32_t ubad2 = new_block("fcall.ubad");
                std::uint32_t pad2 = make_landing_pad(loc);
                ir::Value dbl2 =
                    cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
                ir::Instr cf2{ir::Op::CallFloat, {}, dbl2, Ownership::NotAnObject,
                              direct ? "direct" : "", 0, 0, loc, pad2};
                cf2.args.push_back(callee2);
                for (const ir::Value& a : margs) cf2.args.push_back(a);
                cf2.target = okb2;
                cf2.target_else = elseb2;
                cf2.imm = callee_idx;
                cf2.has_imm = true;
                emit(std::move(cf2));
                auto drop2 = [&]() {
                    // Direct arguments are i64 or double. The framed edge
                    // boxes them in codegen and drops those boxes itself.
                    if (!direct)
                        for (const ir::Value& a : margs) emit_decref(a, loc);
                    emit_decref(callee2, loc);
                };
                set_block(okb2);
                drop2();
                ir::Value ok1 = emit_i32(1, loc);
                ir::Value nul1 = emit_null(loc);
                emit_br(done, loc);
                set_block(elseb2);
                drop2();
                // The call pad and both decref pads already copied the arg
                // set. Later pads must not free them again.
                forget(callee2);
                if (!direct)
                    for (const ir::Value& a : margs) forget(a);
                ir::Value held2 =
                    cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::FloatHeld, {}, held2, Ownership::Owned,
                               "", 0, 0, loc, std::nullopt});
                mark_owned(held2);
                ir::Value udbl2 =
                    cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
                ir::Instr un2{ir::Op::FloatUnbox, {held2}, udbl2,
                              Ownership::NotAnObject, "", 0, 0, loc,
                              std::nullopt};
                un2.target = uok2;
                un2.target_else = ubad2;
                emit(std::move(un2));
                set_block(uok2);
                emit_decref(held2, loc);
                ir::Value ok1b = emit_i32(1, loc);
                ir::Value nul2 = emit_null(loc);
                emit_br(done, loc);
                set_block(ubad2);
                ir::Value ok0 = emit_i32(0, loc);
                ir::Value z = emit_f64(0.0, loc);
                emit_br(done, loc);
                p_blks.push_back(okb2);  p_ok.push_back(ok1);
                p_dbl.push_back(dbl2);   p_obj.push_back(nul1);
                p_blks.push_back(uok2);  p_ok.push_back(ok1b);
                p_dbl.push_back(udbl2);  p_obj.push_back(nul2);
                p_blks.push_back(ubad2); p_ok.push_back(ok0);
                p_dbl.push_back(z);      p_obj.push_back(held2);
                // Drop held2 from the live set at the END of THIS instance.
                // The done phi below takes the ubad2 reference by SSA, so the
                // bag entry is dead here. Leaving it in owned_ would let the
                // NEXT machinery instance's make_landing_pad snapshot it and
                // emit a decref of held2's %fcall.obj load from a pad the
                // defining elseb2 block does not dominate -- an LLVM
                // domination error. The single-call path never builds a pad
                // in that window; the split does, per instance.
                forget(held2);
                return true;
            };
            set_block(cur_b);
            if (!machinery(true)) return false;
            for (std::uint32_t mb : miss_blocks) {
                set_block(mb);
                if (!machinery(false)) return false;
            }
            set_block(done);
            out->pure = false;
            out->always_obj = false;
            out->from_int = false;
            out->int_ready = false;
            out->ok = emit_kind_phi(ir::Type::Kind::Bool,
                                    Ownership::NotAnObject, p_ok, p_blks, loc);
            out->dbl = emit_kind_phi(ir::Type::Kind::Float64,
                                     Ownership::NotAnObject, p_dbl, p_blks, loc);
            out->obj = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                     p_obj, p_blks, loc);
            return true;
        }

        bool ok = true;
        ir::Value callee = lower_expr(*c.func, &ok);
        if (!ok || !callee.valid()) return false;
        std::vector<ir::Value> args;
        args.reserve(c.args.size());
        if (use_direct) {
            for (const Pending& p : pending) {
                if (p.is_f64) args.push_back(emit_f64(p.fconst, loc));
                else if (p.is_const) args.push_back(emit_i64(p.iconst, loc));
                else args.push_back(p.live);
            }
        } else {
            for (const expr& a : c.args) {
                ir::Value v = lower_expr(a, &ok);
                if (!ok || !v.valid()) return false;
                args.push_back(v);
            }
        }
        if (!owns(callee)) mark_owned(callee);
        if (!use_direct) {
            for (const ir::Value& a : args)
                if (!owns(a)) mark_owned(a);
        }
        if (cur()->float_locals.empty())
            cur()->float_locals.insert(".pyc.float.scratch");

        std::uint32_t okb = new_block("fcall.ok");
        std::uint32_t elseb = new_block("fcall.else");
        std::uint32_t uok = new_block("fcall.uok");
        std::uint32_t ubad = new_block("fcall.ubad");
        std::uint32_t done = new_block("fcall.done");
        std::uint32_t pad = make_landing_pad(loc);
        ir::Value dbl = cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
        ir::Instr cf{ir::Op::CallFloat, {}, dbl, Ownership::NotAnObject,
                     use_direct ? "direct" : "", 0, 0, loc, pad};
        cf.args.push_back(callee);
        for (const ir::Value& a : args) cf.args.push_back(a);
        cf.target = okb;
        cf.target_else = elseb;
        cf.imm = callee_idx;
        cf.has_imm = true;
        emit(std::move(cf));

        auto drop_args = [&]() {
            // Direct arguments are i64 or double. The framed edge boxes
            // them in codegen and drops those boxes itself.
            if (!use_direct)
                for (const ir::Value& a : args) emit_decref(a, loc);
            emit_decref(callee, loc);
        };
        set_block(okb);
        drop_args();
        ir::Value ok1 = emit_i32(1, loc);
        ir::Value nul1 = emit_null(loc);
        emit_br(done, loc);

        set_block(elseb);
        drop_args();
        // The call pad and both decref pads already copied the arg set.
        // Later pads must not free them again.
        forget(callee);
        if (!use_direct)
            for (const ir::Value& a : args) forget(a);
        ir::Value held = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::FloatHeld, {}, held, Ownership::Owned,
                       "", 0, 0, loc, std::nullopt});
        mark_owned(held);
        ir::Value udbl = cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
        ir::Instr un{ir::Op::FloatUnbox, {held}, udbl, Ownership::NotAnObject,
                     "", 0, 0, loc, std::nullopt};
        un.target = uok;
        un.target_else = ubad;
        emit(std::move(un));

        set_block(uok);
        emit_decref(held, loc);
        ir::Value ok1b = emit_i32(1, loc);
        ir::Value nul2 = emit_null(loc);
        emit_br(done, loc);

        set_block(ubad);
        ir::Value ok0 = emit_i32(0, loc);
        ir::Value z = emit_f64(0.0, loc);
        emit_br(done, loc);

        set_block(done);
        forget(held);
        out->pure = false;
        out->always_obj = false;
        out->from_int = false;
        out->int_ready = false;
        out->ok = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                {ok1, ok1b, ok0}, {okb, uok, ubad}, loc);
        out->dbl = emit_kind_phi(ir::Type::Kind::Float64, Ownership::NotAnObject,
                                 {dbl, udbl, z}, {okb, uok, ubad}, loc);
        out->obj = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                 {nul1, nul2, held}, {okb, uok, ubad}, loc);
        return true;
    }

    bool lower_return(const Return& n) {
        // A computed arithmetic float leaves as a double. A bare name, a
        // unary-plus of a name, and a const-identity stay objects: `return s`
        // is that object, and `return 1.0` is the co_consts float.
        if (cur()->float_ret && n.value && fin_stack_.empty()
            && is_float_return_expr(**n.value)
            && !const_float_return(**n.value))
            return lower_return_float(**n.value, n.loc);
        bool ok = true;
        ir::Value v;
        if (n.value) { v = lower_expr(**n.value, &ok); if (!ok) return false; }
        else {
            v = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstNone, {}, v, Ownership::Owned, "",
                           0, 0, n.loc, std::nullopt});
            mark_owned(v);
        }
        return finish_return(v, n.loc);
    }

    // One store path for every assignable form. A target that is not a bare
    // name does not bind a variable at all -- it mutates an object through the
    // protocol -- which is why scope.cpp does not treat it as a binding.
    bool store_target(const expr& target, const ir::Value& v, const SourceLoc& loc) {
        bool ok = true;
        std::visit(ov{
            [&](const Name& n) { store_name(n.id, v, loc); },
            [&](const Attribute& n) {
                ir::Value obj = lower_expr(*n.value, &ok);
                if (!ok) return;
                ir::Value name = const_str(mangle_ident(n.attr), loc);
                call_capi("PyObject_SetAttr", {obj, name, v}, loc, &ok, {obj, name});
                if (ok && owns(v)) release(v, loc);
            },
            [&](const Subscript& n) {
                ir::Value obj = lower_expr(*n.value, &ok);
                if (!ok) return;
                ir::Value key = lower_expr(*n.slice, &ok);
                if (!ok) return;
                if (!emit_list_set(obj, key, v, loc, &ok, {obj, key})) return;
                if (owns(v)) release(v, loc);
            },
            [&](const Tuple& n)   { ok = unpack_into(n.elts, v, loc); },
            [&](const List& n)    { ok = unpack_into(n.elts, v, loc); },
            [&](const Starred& n) { ok = unsupported("starred assignment", n.loc); },
            // Not assignable; CPython rejects these at compile time, and so
            // must we -- with a diagnostic, never silently.
            [&](const BinOp& n){ ok = bad_target("an expression", n.loc); },
            [&](const BoolOp& n){ ok = bad_target("an expression", n.loc); },
            [&](const NamedExpr& n){ ok = bad_target("a walrus expression", n.loc); },
            [&](const UnaryOp& n){ ok = bad_target("an expression", n.loc); },
            [&](const Lambda& n){ ok = bad_target("a lambda", n.loc); },
            [&](const IfExp& n){ ok = bad_target("a conditional expression", n.loc); },
            [&](const Dict& n){ ok = bad_target("a dict literal", n.loc); },
            [&](const Set& n){ ok = bad_target("a set literal", n.loc); },
            [&](const ListComp& n){ ok = bad_target("a comprehension", n.loc); },
            [&](const SetComp& n){ ok = bad_target("a comprehension", n.loc); },
            [&](const DictComp& n){ ok = bad_target("a comprehension", n.loc); },
            [&](const GeneratorExp& n){ ok = bad_target("a generator", n.loc); },
            [&](const Await& n){ ok = bad_target("an await", n.loc); },
            [&](const Yield& n){ ok = bad_target("a yield", n.loc); },
            [&](const YieldFrom& n){ ok = bad_target("a yield", n.loc); },
            [&](const Compare& n){ ok = bad_target("a comparison", n.loc); },
            [&](const Call& n){ ok = bad_target("a call", n.loc); },
            [&](const FormattedValue& n){ ok = bad_target("an f-string", n.loc); },
            [&](const JoinedStr& n){ ok = bad_target("an f-string", n.loc); },
            [&](const TemplateStr& n){ ok = bad_target("a t-string", n.loc); },
            [&](const Interpolation& n){ ok = bad_target("a t-string", n.loc); },
            [&](const Constant& n){ ok = bad_target("a literal", n.loc); },
            [&](const Slice& n){ ok = bad_target("a slice", n.loc); },
        }, target.v);
        return ok;
    }

    // Enumerated, not `auto`. CPython does reject `del 1` in its own
    // compiler, but "upstream checks it" is exactly the assumption that has
    // been wrong three times in this project already, and a generic arm would
    // silently accept any node kind added later.
    bool lower_delete(const Delete& n) {
        bool ok = true;
        for (const expr& t : n.targets) {
            std::visit(ov{
                [&](const Attribute& a2) {
                    ir::Value obj = lower_expr(*a2.value, &ok);
                    if (!ok) return;
                    ir::Value nm = const_str(mangle_ident(a2.attr), n.loc);
                    call_capi("PyObject_DelAttr", {obj, nm}, n.loc, &ok, {obj, nm});
                },
                [&](const Subscript& s2) {
                    ir::Value obj = lower_expr(*s2.value, &ok);
                    if (!ok) return;
                    ir::Value key = lower_expr(*s2.slice, &ok);
                    if (!ok) return;
                    call_capi("PyObject_DelItem", {obj, key}, n.loc, &ok, {obj, key});
                },
                [&](const Name& n2)      {
                    if (!class_ns_.empty()) {
                        if (!class_nonlocals_.empty()
                            && class_nonlocals_.back().count(n2.id)) {
                            auto cit = cells_.find(n2.id);
                            if (cit != cells_.end()) {
                                ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                                emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned, n2.id,
                                               cit->second, 0, n.loc, make_landing_pad(n.loc)});
                                mark_owned(cell);
                                emit(ir::Instr{ir::Op::CellSet, {cell, ir::Value{}}, std::nullopt,
                                               Ownership::NotAnObject, n2.id, 0, 0, n.loc,
                                               std::nullopt});
                                release(cell, n.loc);
                                return;
                            }
                        }
                        if (!class_globals_.empty() && class_globals_.back().count(n2.id)) {
                            ir::Value r = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
                            emit(ir::Instr{ir::Op::DelGlobal, {}, r, Ownership::NotAnObject,
                                           n2.id, 0, 0, n.loc, make_landing_pad(n.loc)});
                            return;
                        }
                        // Same spelling store_name wrote. CPython 3.14 DELETE_NAME
                        // deletes only from this namespace; a miss is NameError,
                        // and a global of the same name is left in place.
                        const std::string id =
                            (locals_.count(n2.id) || cells_.count(n2.id))
                                ? n2.id : mangle_ident(n2.id);
                        ir::Value key = const_str(id, n.loc);
                        call_capi("pyc_rt_del_classname", {class_ns_.back(), key},
                                  n.loc, &ok, {key});
                        return;
                    }
                    auto cit = cells_.find(n2.id);
                    if (cit != cells_.end()) {
                        ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                        emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned, n2.id,
                                       cit->second, 0, n.loc, make_landing_pad(n.loc)});
                        mark_owned(cell);
                        emit(ir::Instr{ir::Op::CellSet, {cell, ir::Value{}}, std::nullopt,
                                       Ownership::NotAnObject, n2.id, 0, 0, n.loc,
                                       std::nullopt});
                        release(cell, n.loc);
                        return;
                    }
                    auto lit = locals_.find(n2.id);
                    if (lit != locals_.end()) {
                        emit(ir::Instr{ir::Op::DelLocal, {}, std::nullopt,
                                       Ownership::NotAnObject, n2.id, lit->second,
                                       0, n.loc, make_landing_pad(n.loc)});
                        return;
                    }
                    ir::Value r = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
                    emit(ir::Instr{ir::Op::DelGlobal, {}, r, Ownership::NotAnObject,
                                   n2.id, 0, 0, n.loc, make_landing_pad(n.loc)});
                },
                [&](const Tuple& n2) {
                    Delete inner{n2.elts, n.loc};
                    ok = lower_delete(inner);
                },
                [&](const List& n2) {
                    Delete inner{n2.elts, n.loc};
                    ok = lower_delete(inner);
                },
                [&](const Starred& n2)   { ok = bad_target("a starred target", n2.loc); },
                [&](const BinOp& x){ ok = bad_target("an expression", x.loc); },
                [&](const BoolOp& x){ ok = bad_target("an expression", x.loc); },
                [&](const NamedExpr& x){ ok = bad_target("a walrus expression", x.loc); },
                [&](const UnaryOp& x){ ok = bad_target("an expression", x.loc); },
                [&](const Lambda& x){ ok = bad_target("a lambda", x.loc); },
                [&](const IfExp& x){ ok = bad_target("a conditional expression", x.loc); },
                [&](const Dict& x){ ok = bad_target("a dict literal", x.loc); },
                [&](const Set& x){ ok = bad_target("a set literal", x.loc); },
                [&](const ListComp& x){ ok = bad_target("a comprehension", x.loc); },
                [&](const SetComp& x){ ok = bad_target("a comprehension", x.loc); },
                [&](const DictComp& x){ ok = bad_target("a comprehension", x.loc); },
                [&](const GeneratorExp& x){ ok = bad_target("a generator", x.loc); },
                [&](const Await& x){ ok = bad_target("an await", x.loc); },
                [&](const Yield& x){ ok = bad_target("a yield", x.loc); },
                [&](const YieldFrom& x){ ok = bad_target("a yield", x.loc); },
                [&](const Compare& x){ ok = bad_target("a comparison", x.loc); },
                [&](const Call& x){ ok = bad_target("a call", x.loc); },
                [&](const FormattedValue& x){ ok = bad_target("an f-string", x.loc); },
                [&](const JoinedStr& x){ ok = bad_target("an f-string", x.loc); },
                [&](const TemplateStr& x){ ok = bad_target("a t-string", x.loc); },
                [&](const Interpolation& x){ ok = bad_target("a t-string", x.loc); },
                [&](const Constant& x){ ok = bad_target("a literal", x.loc); },
                [&](const Slice& x){ ok = bad_target("a slice", x.loc); },
            }, t.v);
            if (!ok) break;
        }
        return ok;
    }

    // `a, b = value` and its nested forms. The arity check and CPython's
    // exact wording live in the runtime helper; here we only distribute.
    // A machine integer constant, for C-API parameters typed as integers.
    void emit_int_const(const ir::Value& dst, std::int64_t n, const SourceLoc& loc) {
        ir::Instr in{ir::Op::IntConst, {}, dst, Ownership::NotAnObject,
                     std::to_string(n), 0, 0, loc, std::nullopt};
        emit(std::move(in));
    }

    // Fixed unpack (`a, b = v`, and nested forms). A starred target stays on
    // pyc_rt_unpack_ex. Otherwise the runtime loads an exact list or tuple
    // by slot; every other iterable still goes through PySequence_Tuple.
    // Arity text lives in the runtime. The references are loaded, and the
    // source dropped, before any target is stored.
    bool unpack_into(const std::vector<expr>& targets, const ir::Value& v,
                     const SourceLoc& loc) {
        bool ok = true;
        int star = -1;
        for (std::size_t i = 0; i < targets.size(); ++i)
            if (std::holds_alternative<Starred>(targets[i].v)) {
                if (star >= 0) return err("two starred targets in one assignment",
                                          "assignment-target", loc);
                star = (int)i;
            }
        if (star >= 0) {
            // `a, *rest, b = v`: the star absorbs whatever the fixed positions
            // leave, so the split is a run-time decision.
            std::int64_t before = star;
            std::int64_t after = (std::int64_t)targets.size() - star - 1;
            ir::Value nb = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
            ir::Value na = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
            emit_int_const(nb, before, loc);
            emit_int_const(na, after, loc);
            ir::Value tup = call_capi("pyc_rt_unpack_ex", {v, nb, na}, loc, &ok);
            if (!ok) return false;
            mark_owned(tup);
            if (owns(v)) release(v, loc);
            for (std::size_t i = 0; i < targets.size(); ++i) {
                ir::Value idx = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                ir::Instr gi{ir::Op::ConstInt, {}, idx, Ownership::Owned,
                             std::to_string(i), 0, 0, loc, std::nullopt};
                emit(std::move(gi));
                mark_owned(idx);
                ir::Value item = call_capi("PyObject_GetItem", {tup, idx}, loc, &ok, {idx});
                if (!ok) return false;
                mark_owned(item);
                // Recurses, so `(a, (b, c)) = ...` works by construction.
                const expr* tgt = &targets[i];
                if (const Starred* st = std::get_if<Starred>(&tgt->v)) tgt = &*st->value;
                if (!store_target(*tgt, item, loc)) return false;
            }
            if (owns(tup)) release(tup, loc);
            return true;
        }
        ir::Value buf = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        ir::Instr in{ir::Op::Unpack, {v}, buf, Ownership::NotAnObject, "",
                     0, 0, loc, make_landing_pad(loc)};
        in.imm = (std::int64_t)targets.size();
        in.has_imm = true;
        emit(std::move(in));
        // Every slot is an owned SSA value before any store, so a later
        // store's pad releases the ones not yet bound. Line 0: the unpack
        // instruction already carries the statement location.
        std::vector<ir::Value> items;
        items.reserve(targets.size());
        for (std::size_t i = 0; i < targets.size(); ++i) {
            ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            ir::Instr ld{ir::Op::UnpackLoad, {buf}, item, Ownership::Owned,
                         "", 0, 0, SourceLoc{}, std::nullopt};
            ld.imm = (std::int64_t)i;
            ld.has_imm = true;
            emit(std::move(ld));
            mark_owned(item);
            items.push_back(item);
        }
        if (owns(v)) release(v, loc);
        for (std::size_t i = 0; i < targets.size(); ++i)
            if (!store_target(targets[i], items[i], loc)) return false;
        return true;
    }

    void store_target_keep(const expr& t, const ir::Value& v,
                           const SourceLoc& loc, bool* ok) {
        bool was = owns(v);
        if (was) forget(v);
        *ok = store_target(t, v, loc);
        if (was) mark_owned(v);
    }

    bool bad_target(const char* what, const SourceLoc& loc) {
        return err(std::string("cannot assign to ") + what, "assignment-target", loc);
    }

    // One store path for every binding form: def, assignment, everything.
    // While lowering a class body, every binding goes into the namespace dict
    // rather than a local or global slot. That is what makes `def m(self)`
    // inside a class become a method instead of a module-level function.
    std::vector<ir::Value> class_ns_;
    // __qualname__ prefix components. CPython puts the qualname, not the bare
    // name, in argument-binding TypeErrors: "C.foo()", "outer.<locals>.inner()".
    std::vector<std::string> qual_;
    // Zero-argument super() is compiler magic in CPython: the class object is
    // handed to the method through an implicit __class__ closure cell, which
    // is filled only AFTER the class exists. Methods are built before that, so
    // the cell -- not the class -- is what they capture.
    std::vector<ir::Value> class_cells_;
    std::vector<ir::Value> class_dict_cells_;
    std::vector<char> class_cell_used_;
    std::vector<std::set<std::string>> class_globals_;
    std::vector<std::set<std::string>> func_globals_;
    std::vector<std::set<std::string>> class_nonlocals_;
    std::vector<std::map<std::string, ir::Value>> type_param_env_;

    using AnnItems = std::vector<std::pair<std::string, const expr*>>;

    // True when the module begins with `from __future__ import annotations`
    // (PEP 563 / 649): a whole-module flag inherited by every nested scope, so
    // __annotate__ returns each annotation's canonical source string rather
    // than the evaluated value. The parse stage compiled the source first, so a
    // misplaced future import would already have been a hard SyntaxError; a bare
    // presence test here is therefore sound.
    static bool future_annotations_enabled(const std::vector<stmt>& body) {
        for (const stmt& s : body) {
            const ast::ImportFrom* imp = std::get_if<ast::ImportFrom>(&s.v);
            if (!imp || imp->module.value_or("") != "__future__") return false;
            for (const auto& a : imp->names)
                if (a.name == "annotations") return true;
        }
        return false;
    }

    // Every simple-name annotation belonging to THIS scope, in source order.
    // Descends into compound statements, which are the same scope, and stops
    // at a nested def or class, which are not. Measured: `if c: x: int = 5` at
    // module level does record x.
    static void collect_annotations(const std::vector<stmt>& body, AnnItems& out) {
        for (const stmt& s2 : body) {
            std::visit(ov{
                [&](const AnnAssign& a){
                    if (a.simple && std::holds_alternative<Name>(a.target->v))
                        out.emplace_back(std::get<Name>(a.target->v).id, &*a.annotation);
                },
                [&](const If& x){ collect_annotations(x.body, out);
                                  collect_annotations(x.orelse, out); },
                [&](const While& x){ collect_annotations(x.body, out);
                                     collect_annotations(x.orelse, out); },
                [&](const For& x){ collect_annotations(x.body, out);
                                   collect_annotations(x.orelse, out); },
                [&](const AsyncFor& x){ collect_annotations(x.body, out); },
                [&](const With& x){ collect_annotations(x.body, out); },
                [&](const AsyncWith& x){ collect_annotations(x.body, out); },
                [&](const Try& x){ collect_annotations(x.body, out);
                                   collect_annotations(x.orelse, out);
                                   collect_annotations(x.finalbody, out);
                                   for (const excepthandler& h : x.handlers)
                                       collect_annotations(
                                           std::get<ExceptHandler>(h.v).body, out); },
                [&](const TryStar& x){ collect_annotations(x.body, out); },
                [&](const Match& x){ for (const match_case& c : x.cases)
                                         collect_annotations(c.body, out); },
                // A nested scope keeps its own annotations, or discards them:
                // a function body's are recorded nowhere at all.
                [&](const auto&){},
            }, s2.v);
        }
    }

    static void note_self_store(const expr& target, const std::string& self,
                                std::vector<std::string>& out,
                                std::set<std::string>& seen) {
        if (const Attribute* a = std::get_if<Attribute>(&target.v)) {
            if (const Name* nm = std::get_if<Name>(&a->value->v)) {
                if (nm->id == self && !seen.count(a->attr)) {
                    seen.insert(a->attr);
                    out.push_back(a->attr);
                }
            }
        } else if (const Tuple* t = std::get_if<Tuple>(&target.v)) {
            for (const expr& e : t->elts) note_self_store(e, self, out, seen);
        } else if (const List* l = std::get_if<List>(&target.v)) {
            for (const expr& e : l->elts) note_self_store(e, self, out, seen);
        }
    }

    static void walk_method_stores(const std::vector<stmt>& body,
                                   const std::string& self,
                                   std::vector<std::string>& out,
                                   std::set<std::string>& seen) {
        for (const stmt& s2 : body) {
            std::visit(ov{
                [&](const Assign& a){
                    for (const expr& t : a.targets) note_self_store(t, self, out, seen);
                },
                [&](const AnnAssign& a){ note_self_store(*a.target, self, out, seen); },
                [&](const AugAssign& a){ note_self_store(*a.target, self, out, seen); },
                [&](const If& x){ walk_method_stores(x.body, self, out, seen);
                                  walk_method_stores(x.orelse, self, out, seen); },
                [&](const While& x){ walk_method_stores(x.body, self, out, seen);
                                     walk_method_stores(x.orelse, self, out, seen); },
                [&](const For& x){ walk_method_stores(x.body, self, out, seen);
                                   walk_method_stores(x.orelse, self, out, seen); },
                [&](const AsyncFor& x){ walk_method_stores(x.body, self, out, seen); },
                [&](const With& x){ walk_method_stores(x.body, self, out, seen); },
                [&](const AsyncWith& x){ walk_method_stores(x.body, self, out, seen); },
                [&](const Try& x){
                    walk_method_stores(x.body, self, out, seen);
                    walk_method_stores(x.orelse, self, out, seen);
                    walk_method_stores(x.finalbody, self, out, seen);
                    for (const excepthandler& h : x.handlers)
                        walk_method_stores(std::get<ExceptHandler>(h.v).body, self, out, seen);
                },
                [&](const TryStar& x){ walk_method_stores(x.body, self, out, seen); },
                [&](const Match& x){
                    for (const match_case& c : x.cases)
                        walk_method_stores(c.body, self, out, seen);
                },
                [&](const FunctionDef& n){ walk_method_stores(n.body, self, out, seen); },
                [&](const AsyncFunctionDef& n){ walk_method_stores(n.body, self, out, seen); },
                [&](const ClassDef&){}, [&](const Return&){}, [&](const Delete&){},
                [&](const Expr&){}, [&](const Raise&){}, [&](const Assert&){},
                [&](const Import&){}, [&](const ImportFrom&){}, [&](const Global&){},
                [&](const Nonlocal&){}, [&](const Pass&){}, [&](const Break&){},
                [&](const Continue&){}, [&](const TypeAlias&){},
            }, s2.v);
        }
    }

    static void collect_static_attrs(const std::vector<stmt>& body,
                                     std::vector<std::string>& out) {
        std::set<std::string> seen;
        for (const stmt& s2 : body) {
            const FunctionDef* fn = std::get_if<FunctionDef>(&s2.v);
            const AsyncFunctionDef* afn = std::get_if<AsyncFunctionDef>(&s2.v);
            const arguments* args = fn ? &*fn->args : (afn ? &*afn->args : nullptr);
            const std::vector<stmt>* mb = fn ? &fn->body : (afn ? &afn->body : nullptr);
            if (!args || !mb) continue;
            std::string self;
            if (!args->posonlyargs.empty()) self = args->posonlyargs[0].arg;
            else if (!args->args.empty()) self = args->args[0].arg;
            else continue;
            walk_method_stores(*mb, self, out, seen);
        }
    }

    std::string qualname(const std::string& name) const {
        std::string q;
        for (const std::string& c : qual_) { q += c; q += "."; }
        return q + name;
    }

    std::string mangle_class() const {
        for (auto it = qual_.rbegin(); it != qual_.rend(); ++it) {
            if (it->find(".<locals>") != std::string::npos) continue;
            size_t i = 0;
            while (i < it->size() && (*it)[i] == '_') ++i;
            if (i == it->size()) return {};
            return it->substr(i);
        }
        return {};
    }

    std::string mangle_ident(const std::string& id) const {
        std::string cls = mangle_class();
        if (cls.empty() || id.size() < 3 || id[0] != '_' || id[1] != '_')
            return id;
        if (id.size() >= 2 && id[id.size() - 1] == '_' && id[id.size() - 2] == '_')
            return id;
        return "_" + cls + id;
    }

    // Bind without consuming the caller's reference. The namespace INCREFs,
    // so the value remains ours to use afterwards -- which is what makes
    // `(x := f())` evaluate to the same object it binds.
    void store_name_keep(const std::string& name, const ir::Value& v,
                         const SourceLoc& loc) {
        bool was = owns(v);
        if (was) forget(v);
        store_name(name, v, loc);
        if (was) mark_owned(v);
    }

    void store_name(const std::string& raw, const ir::Value& v, const SourceLoc& loc) {
        std::string name = (locals_.count(raw) || cells_.count(raw)) ? raw : mangle_ident(raw);
        auto cit = cells_.find(name);
        if (cit != cells_.end() && class_ns_.empty()) {
            ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            bool ok = true;
            emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned, name,
                           cit->second, 0, loc, make_landing_pad(loc)});
            mark_owned(cell);
            emit(ir::Instr{ir::Op::CellSet, {cell, v}, std::nullopt,
                           Ownership::NotAnObject, name, 0, 0, loc, std::nullopt});
            release(cell, loc);
            if (owns(v)) release(v, loc);
            (void)ok;
            return;
        }
        if (!class_ns_.empty()) {
            if (!class_globals_.empty() && class_globals_.back().count(name)) {
                emit(ir::Instr{ir::Op::StoreGlobal, {v}, std::nullopt,
                               Ownership::NotAnObject, name, 0, 0, loc, std::nullopt});
                if (owns(v)) release(v, loc);
                return;
            }
            if (!class_nonlocals_.empty() && class_nonlocals_.back().count(name)) {
                auto ncit = cells_.find(name);
                if (ncit != cells_.end()) {
                    ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                    emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned, name,
                                   ncit->second, 0, loc, make_landing_pad(loc)});
                    mark_owned(cell);
                    emit(ir::Instr{ir::Op::CellSet, {cell, v}, std::nullopt,
                                   Ownership::NotAnObject, name, 0, 0, loc, std::nullopt});
                    release(cell, loc);
                    if (owns(v)) release(v, loc);
                    return;
                }
            }
            bool ok = true;
            ir::Value key = const_str(name, loc);
            call_capi("PyObject_SetItem", {class_ns_.back(), key, v}, loc, &ok, {key});
            if (owns(v)) release(v, loc);
            return;
        }
        auto it = locals_.find(name);
        if (it != locals_.end())
            emit(ir::Instr{ir::Op::StoreLocal, {v}, std::nullopt,
                           Ownership::NotAnObject, name, it->second, 0, loc, std::nullopt});
        else
            emit(ir::Instr{ir::Op::StoreGlobal, {v}, std::nullopt,
                           Ownership::NotAnObject, name, 0, 0, loc, std::nullopt});
        if (owns(v)) release(v, loc);
    }

    // CPython's implicit handler cleanup, `e = None; del e`, emitted on
    // every exit from an `except ... as e` suite. Normal fall-through emits
    // it inline in lower_try_except; the return/break/continue and unwind
    // exits emit it from pop_open_handlers, which runs INSIDE a landing
    // pad -- so this sequence must be pad-free. A pad here would recurse
    // forever: the pad re-runs pop_open_handlers for the very entry being
    // cleaned (the dispatch removes entries, the pop does not). Every op is
    // preceded in the same sequence by the store that makes it succeed --
    // the slot, global, cell, or namespace entry was bound when the handler
    // matched -- so none can fail; the ops below are the same ones
    // store_name and lower_delete emit, minus the error edges.
    bool except_unbind_name(const std::optional<std::string>& name,
                            const SourceLoc& loc) {
        if (!name) return true;
        const std::string nm =
            (locals_.count(*name) || cells_.count(*name))
                ? *name : mangle_ident(*name);
        ir::Value nn = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::ConstNone, {}, nn, Ownership::Owned, "",
                       0, 0, loc, std::nullopt});
        mark_owned(nn);
        // Slot indices are uint32_t (cells_/locals_): an `int` here would
        // narrow in the Instr brace-initialiser, which clang rejects.
        auto load_cell = [&](std::uint32_t slot) {
            ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned, nm,
                           slot, 0, loc, std::nullopt});
            mark_owned(cell);
            return cell;
        };
        auto cell_bind = [&](std::uint32_t slot) {
            ir::Value cell = load_cell(slot);
            emit(ir::Instr{ir::Op::CellSet, {cell, nn}, std::nullopt,
                           Ownership::NotAnObject, nm, 0, 0, loc,
                           std::nullopt});
            release(cell, loc);
            release(nn, loc);   // the cell holds its own reference now
        };
        auto cell_clear = [&](std::uint32_t slot) {
            ir::Value cell = load_cell(slot);
            emit(ir::Instr{ir::Op::CellSet, {cell, ir::Value{}}, std::nullopt,
                           Ownership::NotAnObject, nm, 0, 0, loc,
                           std::nullopt});
            release(cell, loc);
        };
        auto cit = cells_.find(nm);
        if (cit != cells_.end() && class_ns_.empty()) {
            cell_bind(cit->second);
            cell_clear(cit->second);
            return true;
        }
        if (!class_ns_.empty()) {
            if (!class_globals_.empty() && class_globals_.back().count(nm)) {
                emit(ir::Instr{ir::Op::StoreGlobal, {nn}, std::nullopt,
                               Ownership::NotAnObject, nm, 0, 0, loc,
                               std::nullopt});
                release(nn, loc);
                ir::Value r = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
                emit(ir::Instr{ir::Op::DelGlobal, {}, r, Ownership::NotAnObject,
                               nm, 0, 0, loc, std::nullopt});
                return true;
            }
            if (!class_nonlocals_.empty() && class_nonlocals_.back().count(nm)) {
                auto ncit = cells_.find(nm);
                if (ncit != cells_.end()) {
                    cell_bind(ncit->second);
                    cell_clear(ncit->second);
                    return true;
                }
            }
            bool ok = true;
            ir::Value key = const_str(nm, loc);
            call_capi("PyObject_SetItem", {class_ns_.back(), key, nn}, loc,
                      &ok, {key}, 0, -1, /*pad=*/false);
            if (!ok) return false;
            release(nn, loc);
            key = const_str(nm, loc);
            call_capi("pyc_rt_del_classname", {class_ns_.back(), key}, loc,
                      &ok, {key}, 0, -1, /*pad=*/false);
            return ok;
        }
        auto lit = locals_.find(nm);
        if (lit != locals_.end()) {
            emit(ir::Instr{ir::Op::StoreLocal, {nn}, std::nullopt,
                           Ownership::NotAnObject, nm, lit->second, 0, loc,
                           std::nullopt});
            release(nn, loc);
            emit(ir::Instr{ir::Op::DelLocal, {}, std::nullopt,
                           Ownership::NotAnObject, nm, lit->second, 0, loc,
                           std::nullopt});
            return true;
        }
        emit(ir::Instr{ir::Op::StoreGlobal, {nn}, std::nullopt,
                       Ownership::NotAnObject, nm, 0, 0, loc, std::nullopt});
        release(nn, loc);
        ir::Value r = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        emit(ir::Instr{ir::Op::DelGlobal, {}, r, Ownership::NotAnObject,
                       nm, 0, 0, loc, std::nullopt});
        return true;
    }

    bool lower_stmt_list(const std::vector<stmt>& body) {
        body_stk_.push_back(&body);
        stmt_idx_.push_back(0);
        for (std::size_t i = 0; i < body.size(); ++i) {
            stmt_idx_.back() = i;
            if (!lower_stmt(body[i])) {
                body_stk_.pop_back();
                stmt_idx_.pop_back();
                return false;
            }
        }
        body_stk_.pop_back();
        stmt_idx_.pop_back();
        return true;
    }

    void merge_live_i64(const std::map<std::string, ir::Value>& live_then,
                        std::uint32_t then_end,
                        const std::map<std::string, ir::Value>& live_else,
                        std::uint32_t else_end,
                        const SourceLoc& loc) {
        std::map<std::string, ir::Value> next;
        for (const auto& [name, tv] : live_then) {
            auto ev = live_else.find(name);
            if (ev == live_else.end()) continue;
            if (tv.id == ev->second.id) {
                next[name] = tv;
                continue;
            }
            ir::Value phi = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            ir::Instr in{ir::Op::Phi, {tv, ev->second}, phi, Ownership::NotAnObject,
                         "", 0, 0, loc, std::nullopt};
            in.phi_blocks = {then_end, else_end};
            cur()->blocks[blk_].instrs.insert(cur()->blocks[blk_].instrs.begin(),
                                              std::move(in));
            next[name] = phi;
        }
        live_i64_ = std::move(next);
    }

    bool lower_if(const If& n) {
        bool ok = true;
        ir::Value t = lower_predicate(*n.test, &ok);
        if (!ok) return false;
        std::uint32_t then_b = new_block("then");
        std::uint32_t else_b = new_block("else");
        std::uint32_t join_b = new_block("endif");
        emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt, Ownership::NotAnObject,
                       "", then_b, else_b, n.loc, std::nullopt});
        auto live_in = live_i64_;
        set_block(then_b);
        if (!lower_stmt_list(n.body)) return false;
        bool then_ok = !terminated();
        std::uint32_t then_end = (std::uint32_t)blk_;
        auto live_then = live_i64_;
        // A line here would clobber `pass` (or the last statement) back to
        // the `if` line before the implicit return is observed.
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", join_b, 0, SourceLoc{}, std::nullopt});
        live_i64_ = live_in;
        set_block(else_b);
        if (!lower_stmt_list(n.orelse)) return false;
        bool else_ok = !terminated();
        std::uint32_t else_end = (std::uint32_t)blk_;
        auto live_else = live_i64_;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", join_b, 0, SourceLoc{}, std::nullopt});
        set_block(join_b);
        if (then_ok && else_ok)
            merge_live_i64(live_then, then_end, live_else, else_end, n.loc);
        else if (then_ok) live_i64_ = std::move(live_then);
        else if (else_ok) live_i64_ = std::move(live_else);
        else live_i64_.clear();
        return true;
    }

    // Values owned by an enclosing construct rather than by the current
    // statement -- a loop's iterator, for instance. Landing pads must release
    // these too, or every exception raised inside a loop body leaks the
    // iterator. The per-statement reset alone cannot see them.
    std::vector<ir::Value> frame_owned_;

    ir::Value emit_import(const std::string& name, bool top_level,
                          const SourceLoc& loc) {
        ir::Value m = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        ir::Instr in{ir::Op::ImportModule, {}, m, Ownership::Owned, name,
                     0, 0, loc, make_landing_pad(loc)};
        in.imm = top_level ? 1 : 0;
        in.has_imm = true;
        emit(std::move(in));
        mark_owned(m);
        return m;
    }

    // Every integer in [-2**53, 2**53] is an exact double. Same bound as scope.
    static constexpr std::int64_t kI64ExactDouble = 9007199254740992LL;

    // A value the float fast path can produce, plus the boxed operand to use
    // when an unbox misses. `pure` is a machine double with no failure edge.
    // `always_obj` means `obj` is the evaluated object on both outcomes
    // (a call or subscript, evaluated once). Otherwise `obj` is null when
    // `ok` is true and the owned object when it is false.
    // `from_int` means `dbl` came from an i64. The slow path boxes that i64
    // as a PyLong, never as PyFloat_FromDouble of the sitofp. `int_ready`
    // means the i64 is statically inside the exact range, so `dbl` is
    // unconditional. Otherwise `has_obj` distinguishes an IntLoad miss
    // (real object, captured at evaluation time) from a range miss
    // (`obj` is null; IntBox the held i64 later).
    struct FVal {
        bool pure = false;
        bool always_obj = false;
        bool from_int = false;
        bool int_ready = false;
        ir::Value dbl{};
        ir::Value obj{};
        ir::Value ok{};
        ir::Value i64{};
        ir::Value has_obj{};
        bool dbl_ready() const { return pure || int_ready; }
    };

    // Clang 22's IR parser rejects the C99 spelling (0x1.0p+0): it lexes the
    // token as an integer. The 16-digit IEEE hex is the form fp() already
    // emits, and it keeps the sign of zero, NaN payloads, and inf.
    static std::string f64_text(double d) {
        std::uint64_t bits = std::bit_cast<std::uint64_t>(d);
        char buf[32];
        std::snprintf(buf, sizeof buf, "0x%016llX",
                      static_cast<unsigned long long>(bits));
        return buf;
    }

    ir::Value emit_f64(double d, const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
        emit(ir::Instr{ir::Op::F64Const, {}, out, Ownership::NotAnObject,
                       f64_text(d), 0, 0, loc, std::nullopt});
        return out;
    }

    ir::Value emit_f64_op(ir::Op op, std::vector<ir::Value> args, const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
        emit(ir::Instr{op, std::move(args), out, Ownership::NotAnObject,
                       "", 0, 0, loc, std::nullopt});
        return out;
    }

    ir::Value emit_i32(int v, const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        emit(ir::Instr{ir::Op::IntConst, {}, out, Ownership::NotAnObject,
                       std::to_string(v), 0, 0, loc, std::nullopt});
        return out;
    }

    ir::Value emit_null(const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::ConstNull, {}, out, Ownership::AlwaysNull,
                       "", 0, 0, loc, std::nullopt});
        return out;
    }

    ir::Value emit_float_box(const ir::Value& dbl, const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::FloatBox, {dbl}, out, Ownership::Owned,
                       "", 0, 0, loc, make_landing_pad(loc)});
        return out;
    }

    ir::Value emit_kind_phi(ir::Type::Kind kind, Ownership own,
                            const std::vector<ir::Value>& vals,
                            const std::vector<std::uint32_t>& blocks,
                            const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{kind, {}});
        ir::Instr in{ir::Op::Phi, vals, out, own, "", 0, 0, loc, std::nullopt};
        in.phi_blocks = blocks;
        cur()->blocks[blk_].instrs.insert(cur()->blocks[blk_].instrs.begin(),
                                          std::move(in));
        if (own == Ownership::Owned) mark_owned(out);
        return out;
    }

    void branch_all_ok(const std::vector<ir::Value>& oks, std::uint32_t okb,
                       std::uint32_t bad, const SourceLoc& loc) {
        if (oks.empty()) {
            emit_br(okb, loc);
            return;
        }
        for (std::size_t i = 0; i < oks.size(); ++i) {
            std::uint32_t next = (i + 1 == oks.size()) ? okb : new_block("flt.ok");
            emit_condbr(oks[i], next, bad, loc);
            if (i + 1 != oks.size()) set_block(next);
        }
    }

    // Real objects only. A maybe-value's object is null on the ok edge, and
    // decref of that null would call into the runtime on the steady path.
    void fast_drop(const FVal& v, const SourceLoc& loc) {
        if (v.always_obj) emit_decref(v.obj, loc);
    }

    ir::Value emit_i64(std::int64_t v, const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        emit(ir::Instr{ir::Op::I64Const, {}, out, Ownership::NotAnObject,
                       std::to_string(v), 0, 0, loc, std::nullopt});
        return out;
    }

    ir::Value emit_i64_cmp(const ir::Value& a, const ir::Value& b,
                           std::int64_t pred, const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        ir::Instr in{ir::Op::IntCmp, {a, b}, out, Ownership::NotAnObject,
                     "", 0, 0, loc, std::nullopt};
        in.has_imm = true;
        in.imm = pred;
        emit(std::move(in));
        return out;
    }

    ir::Value emit_int_box(const ir::Value& iv, const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::IntBox, {iv}, out, Ownership::Owned,
                       "", 0, 0, loc, make_landing_pad(loc)});
        return out;
    }

    ir::Value emit_float_from_i64(const ir::Value& iv, const SourceLoc& loc) {
        return emit_f64_op(ir::Op::FloatFromI64, {iv}, loc);
    }

    static bool i64_exact_double(std::int64_t v) {
        return v >= -kI64ExactDouble && v <= kI64ExactDouble;
    }

    // Const int in the exact-double range. Not a bool. Empty text is not 0.
    bool const_int_exact(const expr& e, std::int64_t* out) const {
        const Constant* c = std::get_if<Constant>(&e.v);
        if (!c) return false;
        const ConstBigInt* i = std::get_if<ConstBigInt>(&c->value.v);
        if (!i || i->digits.empty()) return false;
        std::int64_t v;
        if (!parse_i64(i->digits, &v) || !i64_exact_double(v)) return false;
        *out = v;
        return true;
    }

    ir::Value materialize(FVal v, const SourceLoc& loc, bool* ok) {
        // IntBox only on this slow path, after both operands were evaluated.
        if (v.from_int && v.int_ready) {
            ir::Value b = emit_int_box(v.i64, loc);
            mark_owned(b);
            return b;
        }
        if (v.from_int) {
            std::uint32_t take = new_block("idiv.box");
            std::uint32_t miss = new_block("idiv.miss");
            std::uint32_t use = new_block("idiv.use");
            std::uint32_t rng = new_block("idiv.rng");
            std::uint32_t done = new_block("idiv.boxd");
            emit_condbr(v.ok, take, miss, loc);
            set_block(take);
            ir::Value boxed_ok = emit_int_box(v.i64, loc);
            mark_owned(boxed_ok);
            emit_br(done, loc);
            forget(boxed_ok);
            set_block(miss);
            emit_condbr(v.has_obj, use, rng, loc);
            set_block(use);
            emit_br(done, loc);
            set_block(rng);
            ir::Value boxed_rng = emit_int_box(v.i64, loc);
            mark_owned(boxed_rng);
            emit_br(done, loc);
            forget(boxed_rng);
            set_block(done);
            ir::Value phi = emit_kind_phi(
                ir::Type::Kind::Boxed, Ownership::Owned,
                {boxed_ok, v.obj, boxed_rng}, {take, use, rng}, loc);
            forget(v.obj);
            *ok = true;
            return phi;
        }
        if (v.pure) {
            ir::Value b = emit_float_box(v.dbl, loc);
            mark_owned(b);
            return b;
        }
        if (v.always_obj) return v.obj;
        std::uint32_t take = new_block("flt.box");
        std::uint32_t use = new_block("flt.use");
        std::uint32_t done = new_block("flt.boxd");
        emit_condbr(v.ok, take, use, loc);
        set_block(take);
        ir::Value boxed = emit_float_box(v.dbl, loc);
        mark_owned(boxed);
        emit_br(done, loc);
        // The take-edge pad already snapshotted `boxed`. Drop it before the
        // use edge's pad is built: that edge never defined the box.
        forget(boxed);
        set_block(use);
        emit_br(done, loc);
        set_block(done);
        ir::Value phi = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                      {boxed, v.obj}, {take, use}, loc);
        forget(v.obj);
        *ok = true;
        return phi;
    }

    // A local slot loads as an object and unboxes. Not an int local (no
    // sitofp on + − *), not a cell or free variable, not a comp-only name
    // (those loads are globals outside the comprehension).
    bool is_slot_leaf(const std::string& id) const {
        if (int_locals_.count(id) || cells_.count(id) || comp_only_.count(id))
            return false;
        return locals_.count(id) > 0;
    }

    // Power leaf. An int expression is not one: `**` stays on PyNumber_*.
    bool is_float_leaf(const expr& e) const {
        if (std::holds_alternative<Call>(e.v) || std::holds_alternative<Subscript>(e.v))
            return true;
        if (const Name* n = std::get_if<Name>(&e.v))
            if (is_slot_leaf(n->id)) return true;
        return is_float_expr(e);
    }

    // Power leaf, or the int-expression shape. Float + − * only.
    bool is_arith_leaf(const expr& e) const {
        if (is_int_expr(e)) return true;
        return is_float_leaf(e);
    }

    bool is_float_expr(const expr& e) const {
        if (const Constant* c = std::get_if<Constant>(&e.v))
            return std::holds_alternative<ConstFloat>(c->value.v);
        if (const Name* n = std::get_if<Name>(&e.v))
            return float_locals_.count(n->id) > 0;
        if (const UnaryOp* u = std::get_if<UnaryOp>(&e.v)) {
            if (!u->operand) return false;
            if (!std::holds_alternative<UAdd>(u->op.v)
                && !std::holds_alternative<USub>(u->op.v))
                return false;
            return is_float_expr(*u->operand);
        }
        if (const BinOp* b = std::get_if<BinOp>(&e.v)) {
            if (!b->left || !b->right) return false;
            if (std::holds_alternative<Div>(b->op.v))
                return is_div_operand(*b->left) && is_div_operand(*b->right);
            // ** operands are power leaves, not int expressions.
            if (std::holds_alternative<Pow>(b->op.v))
                return is_float_leaf(*b->left) && is_float_leaf(*b->right);
            if (std::holds_alternative<Add>(b->op.v)
                || std::holds_alternative<Sub>(b->op.v)
                || std::holds_alternative<Mult>(b->op.v)) {
                if (is_int_expr(*b->left) && is_int_expr(*b->right)) return false;
                return is_arith_leaf(*b->left) && is_arith_leaf(*b->right);
            }
            return false;
        }
        return false;
    }

    // Call, subscript, slot leaf, float expr, or the int-expression shape.
    bool is_div_operand(const expr& e) const {
        if (std::holds_alternative<Call>(e.v) || std::holds_alternative<Subscript>(e.v))
            return true;
        if (is_int_expr(e)) return true;
        if (const Name* n = std::get_if<Name>(&e.v))
            if (is_slot_leaf(n->id)) return true;
        return is_float_expr(e);
    }

    bool emit_float_load_val(const std::string& name, std::uint32_t slot,
                             FVal* out, const SourceLoc& loc) {
        ir::Value dbl = cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
        std::uint32_t okb = new_block("flt.ld.ok");
        std::uint32_t bad = new_block("flt.ld.bad");
        std::uint32_t done = new_block("flt.ld.done");
        ir::Instr in{ir::Op::FloatLoad, {}, dbl, Ownership::NotAnObject,
                     name, 0, 0, loc, make_landing_pad(loc)};
        in.has_imm = true;
        in.imm = slot;
        in.target = okb;
        in.target_else = bad;
        emit(std::move(in));
        set_block(okb);
        ir::Value ok1 = emit_i32(1, loc);
        ir::Value nul = emit_null(loc);
        emit_br(done, loc);
        set_block(bad);
        ir::Value obj = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::LoadLocal, {}, obj, Ownership::Owned, name,
                       slot, 0, loc, make_landing_pad(loc)});
        mark_owned(obj);
        ir::Value ok0 = emit_i32(0, loc);
        ir::Value z = emit_f64(0.0, loc);
        emit_br(done, loc);
        set_block(done);
        out->pure = false;
        out->always_obj = false;
        out->ok = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                {ok1, ok0}, {okb, bad}, loc);
        out->dbl = emit_kind_phi(ir::Type::Kind::Float64, Ownership::NotAnObject,
                                 {dbl, z}, {okb, bad}, loc);
        out->obj = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                 {nul, obj}, {okb, bad}, loc);
        forget(obj);
        return true;
    }

    bool emit_unbox_val(const ir::Value& obj, FVal* out, const SourceLoc& loc) {
        // FloatUnbox writes through %float.scratch. Codegen allocates that
        // alloca only when float_locals is non-empty. The sentinel is an
        // alloca flag, not a frame local, so co_varnames stays put.
        if (cur()->float_locals.empty())
            cur()->float_locals.insert(".pyc.float.scratch");
        ir::Value dbl = cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
        std::uint32_t okb = new_block("flt.ub.ok");
        std::uint32_t bad = new_block("flt.ub.bad");
        std::uint32_t done = new_block("flt.ub.done");
        ir::Instr in{ir::Op::FloatUnbox, {obj}, dbl, Ownership::NotAnObject,
                     "", 0, 0, loc, std::nullopt};
        in.target = okb;
        in.target_else = bad;
        emit(std::move(in));
        set_block(okb);
        ir::Value ok1 = emit_i32(1, loc);
        emit_br(done, loc);
        set_block(bad);
        ir::Value ok0 = emit_i32(0, loc);
        ir::Value z = emit_f64(0.0, loc);
        emit_br(done, loc);
        set_block(done);
        out->pure = false;
        out->always_obj = true;
        out->obj = obj;
        out->ok = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                {ok1, ok0}, {okb, bad}, loc);
        out->dbl = emit_kind_phi(ir::Type::Kind::Float64, Ownership::NotAnObject,
                                 {dbl, z}, {okb, bad}, loc);
        return true;
    }

    bool emit_float_neg(FVal inner, FVal* out, const SourceLoc& loc) {
        if (inner.pure) {
            out->pure = true;
            out->always_obj = false;
            out->dbl = emit_f64_op(ir::Op::FloatNeg, {inner.dbl}, loc);
            return true;
        }
        std::uint32_t fast = new_block("flt.neg.fast");
        std::uint32_t slow = new_block("flt.neg.slow");
        std::uint32_t done = new_block("flt.neg.done");
        branch_all_ok({inner.ok}, fast, slow, loc);
        set_block(fast);
        ir::Value fd = emit_f64_op(ir::Op::FloatNeg, {inner.dbl}, loc);
        fast_drop(inner, loc);
        ir::Value fok = emit_i32(1, loc);
        ir::Value fnul = emit_null(loc);
        emit_br(done, loc);
        set_block(slow);
        bool ok = true;
        call_capi("pyc_rt_gil_acquire", {}, loc, &ok);
        if (!ok) return false;
        ir::Value obj = materialize(inner, loc, &ok);
        if (!ok) return false;
        ir::Value boxed = call_capi("PyNumber_Negative", {obj}, loc, &ok, {obj});
        if (!ok) return false;
        mark_owned(boxed);
        ir::Value sok = emit_i32(0, loc);
        ir::Value z = emit_f64(0.0, loc);
        std::uint32_t slow_from = static_cast<std::uint32_t>(blk_);
        emit_br(done, loc);
        set_block(done);
        out->pure = false;
        out->always_obj = false;
        out->ok = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                {fok, sok}, {fast, slow_from}, loc);
        out->dbl = emit_kind_phi(ir::Type::Kind::Float64, Ownership::NotAnObject,
                                 {fd, z}, {fast, slow_from}, loc);
        out->obj = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                 {fnul, boxed}, {fast, slow_from}, loc);
        forget(boxed);
        return true;
    }

    bool emit_float_binop(ir::Op op, const char* sym, FVal lhs, FVal rhs,
                          FVal* out, const SourceLoc& loc) {
        // dbl_ready covers a const int already in the exact range. That
        // operand has no ok bit; treating it as a failed unbox would read
        // an undefined value. The sum is a float, not an int.
        if (lhs.dbl_ready() && rhs.dbl_ready()) {
            out->pure = true;
            out->always_obj = false;
            out->from_int = false;
            out->int_ready = false;
            out->dbl = emit_f64_op(op, {lhs.dbl, rhs.dbl}, loc);
            return true;
        }
        std::uint32_t fast = new_block("flt.op.fast");
        std::uint32_t slow = new_block("flt.op.slow");
        std::uint32_t done = new_block("flt.op.done");
        std::vector<ir::Value> oks;
        if (!lhs.dbl_ready()) oks.push_back(lhs.ok);
        if (!rhs.dbl_ready()) oks.push_back(rhs.ok);
        branch_all_ok(oks, fast, slow, loc);
        set_block(fast);
        ir::Value fd = emit_f64_op(op, {lhs.dbl, rhs.dbl}, loc);
        fast_drop(lhs, loc);
        fast_drop(rhs, loc);
        ir::Value fok = emit_i32(1, loc);
        ir::Value fnul = emit_null(loc);
        emit_br(done, loc);
        set_block(slow);
        bool ok = true;
        call_capi("pyc_rt_gil_acquire", {}, loc, &ok);
        if (!ok) return false;
        ir::Value lo = materialize(lhs, loc, &ok);
        if (!ok) return false;
        ir::Value ro = materialize(rhs, loc, &ok);
        if (!ok) return false;
        ir::Value boxed = call_capi(sym, {lo, ro}, loc, &ok, {lo, ro});
        if (!ok) return false;
        mark_owned(boxed);
        ir::Value sok = emit_i32(0, loc);
        ir::Value z = emit_f64(0.0, loc);
        std::uint32_t slow_from = static_cast<std::uint32_t>(blk_);
        emit_br(done, loc);
        set_block(done);
        out->pure = false;
        out->always_obj = false;
        out->from_int = false;
        out->int_ready = false;
        out->ok = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                {fok, sok}, {fast, slow_from}, loc);
        out->dbl = emit_kind_phi(ir::Type::Kind::Float64, Ownership::NotAnObject,
                                 {fd, z}, {fast, slow_from}, loc);
        out->obj = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                 {fnul, boxed}, {fast, slow_from}, loc);
        forget(boxed);
        return true;
    }

    // Zero divisor and a failed exactness check share one slow block. The
    // fast edge is FloatDiv (fcmp oeq, then plain fdiv). Int operands are
    // already evaluated; IntBox runs only inside materialize.
    bool emit_float_div(const char* sym, FVal lhs, FVal rhs, FVal* out,
                        const SourceLoc& loc) {
        std::uint32_t fast = new_block("flt.div.fast");
        std::uint32_t slow = new_block("flt.div.slow");
        std::uint32_t dok = new_block("flt.div.ok");
        std::uint32_t done = new_block("flt.div.done");
        std::vector<ir::Value> oks;
        if (!lhs.dbl_ready()) oks.push_back(lhs.ok);
        if (!rhs.dbl_ready()) oks.push_back(rhs.ok);
        branch_all_ok(oks, fast, slow, loc);
        set_block(fast);
        ir::Value fd = cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
        ir::Instr div{ir::Op::FloatDiv, {lhs.dbl, rhs.dbl}, fd,
                      Ownership::NotAnObject, "", 0, 0, loc, std::nullopt};
        div.target = dok;
        div.target_else = slow;
        emit(std::move(div));
        set_block(dok);
        fast_drop(lhs, loc);
        fast_drop(rhs, loc);
        ir::Value fok = emit_i32(1, loc);
        ir::Value fnul = emit_null(loc);
        emit_br(done, loc);
        set_block(slow);
        bool ok = true;
        call_capi("pyc_rt_gil_acquire", {}, loc, &ok);
        if (!ok) return false;
        ir::Value lo = materialize(lhs, loc, &ok);
        if (!ok) return false;
        ir::Value ro = materialize(rhs, loc, &ok);
        if (!ok) return false;
        ir::Value boxed = call_capi(sym, {lo, ro}, loc, &ok, {lo, ro});
        if (!ok) return false;
        mark_owned(boxed);
        ir::Value sok = emit_i32(0, loc);
        ir::Value z = emit_f64(0.0, loc);
        std::uint32_t slow_from = static_cast<std::uint32_t>(blk_);
        emit_br(done, loc);
        set_block(done);
        out->pure = false;
        out->always_obj = false;
        out->from_int = false;
        out->int_ready = false;
        out->ok = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                {fok, sok}, {dok, slow_from}, loc);
        out->dbl = emit_kind_phi(ir::Type::Kind::Float64, Ownership::NotAnObject,
                                 {fd, z}, {dok, slow_from}, loc);
        out->obj = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                 {fnul, boxed}, {dok, slow_from}, loc);
        forget(boxed);
        return true;
    }

    // Same shape as div: exactness misses and a domain miss share one slow
    // block. The fast edge is FloatPow. The boxed call is PyNumber_Power or
    // PyNumber_InPlacePower with a None modulus. Ints are not operands.
    bool emit_float_pow(const char* sym, FVal lhs, FVal rhs, FVal* out,
                        const SourceLoc& loc) {
        std::uint32_t fast = new_block("flt.pow.fast");
        std::uint32_t slow = new_block("flt.pow.slow");
        std::uint32_t dok = new_block("flt.pow.ok");
        std::uint32_t done = new_block("flt.pow.done");
        std::vector<ir::Value> oks;
        if (!lhs.dbl_ready()) oks.push_back(lhs.ok);
        if (!rhs.dbl_ready()) oks.push_back(rhs.ok);
        branch_all_ok(oks, fast, slow, loc);
        set_block(fast);
        ir::Value fd = cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
        ir::Instr pw{ir::Op::FloatPow, {lhs.dbl, rhs.dbl}, fd,
                     Ownership::NotAnObject, "", 0, 0, loc, std::nullopt};
        pw.target = dok;
        pw.target_else = slow;
        emit(std::move(pw));
        set_block(dok);
        fast_drop(lhs, loc);
        fast_drop(rhs, loc);
        ir::Value fok = emit_i32(1, loc);
        ir::Value fnul = emit_null(loc);
        emit_br(done, loc);
        set_block(slow);
        bool ok = true;
        call_capi("pyc_rt_gil_acquire", {}, loc, &ok);
        if (!ok) return false;
        ir::Value lo = materialize(lhs, loc, &ok);
        if (!ok) return false;
        ir::Value ro = materialize(rhs, loc, &ok);
        if (!ok) return false;
        ir::Value none = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::ConstNone, {}, none, Ownership::Owned, "",
                       0, 0, loc, std::nullopt});
        mark_owned(none);
        ir::Value boxed = call_capi(sym, {lo, ro, none}, loc, &ok, {lo, ro, none});
        if (!ok) return false;
        mark_owned(boxed);
        ir::Value sok = emit_i32(0, loc);
        ir::Value z = emit_f64(0.0, loc);
        std::uint32_t slow_from = static_cast<std::uint32_t>(blk_);
        emit_br(done, loc);
        set_block(done);
        out->pure = false;
        out->always_obj = false;
        out->from_int = false;
        out->int_ready = false;
        out->ok = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                {fok, sok}, {dok, slow_from}, loc);
        out->dbl = emit_kind_phi(ir::Type::Kind::Float64, Ownership::NotAnObject,
                                 {fd, z}, {dok, slow_from}, loc);
        out->obj = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                 {fnul, boxed}, {dok, slow_from}, loc);
        forget(boxed);
        return true;
    }

    bool emit_const_int_fval(std::int64_t v, FVal* out, const SourceLoc& loc) {
        out->pure = false;
        out->always_obj = false;
        out->from_int = true;
        out->int_ready = true;
        out->i64 = emit_i64(v, loc);
        out->dbl = emit_f64(static_cast<double>(v), loc);
        return true;
    }

    // Prefer a live i64 over IntLoad. Out of range does not deopt the int
    // loop: this op's ok bit sends only the division to TrueDivide.
    // LoadLocal of a non-i64 slot happens here, before the other operand.
    bool emit_int_name_fval(const std::string& name, FVal* out,
                            const SourceLoc& loc) {
        auto it = locals_.find(name);
        if (it == locals_.end()) return false;
        ir::Type i64ty{ir::Type::Kind::Int64, {}};
        ir::Value iv;
        std::uint32_t have = static_cast<std::uint32_t>(blk_);
        std::uint32_t load_bad = 0;
        bool loaded = false;
        auto lv = live_i64_.find(name);
        if (lv != live_i64_.end()) {
            iv = lv->second;
        } else if (!int_locals_.count(name)) {
            return false;
        } else {
            loaded = true;
            iv = cur()->fresh(i64ty);
            have = new_block("idiv.ld");
            load_bad = new_block("idiv.miss");
            ir::Instr in{ir::Op::IntLoad, {}, iv, Ownership::NotAnObject,
                         name, 0, 0, loc, make_landing_pad(loc)};
            in.has_imm = true;
            in.imm = it->second;
            in.target = have;
            in.target_else = load_bad;
            emit(std::move(in));
        }
        std::uint32_t mid = new_block("idiv.hi");
        std::uint32_t inb = new_block("idiv.in");
        std::uint32_t outb = new_block("idiv.out");
        std::uint32_t done = new_block("idiv.done");
        set_block(have);
        ir::Value lo = emit_i64(-kI64ExactDouble, loc);
        ir::Value hi = emit_i64(kI64ExactDouble, loc);
        ir::Value ge = emit_i64_cmp(iv, lo, /*sge*/ 5, loc);
        ir::Value le = emit_i64_cmp(iv, hi, /*sle*/ 1, loc);
        emit_condbr(ge, mid, outb, loc);
        set_block(mid);
        emit_condbr(le, inb, outb, loc);
        set_block(inb);
        ir::Value dbl = emit_float_from_i64(iv, loc);
        ir::Value ok1 = emit_i32(1, loc);
        ir::Value h0 = emit_i32(0, loc);
        ir::Value n0 = emit_null(loc);
        emit_br(done, loc);
        set_block(outb);
        ir::Value ok0 = emit_i32(0, loc);
        ir::Value h0b = emit_i32(0, loc);
        ir::Value z = emit_f64(0.0, loc);
        ir::Value n1 = emit_null(loc);
        emit_br(done, loc);
        ir::Value loaded_obj, okm, hm, zm, zim;
        if (loaded) {
            set_block(load_bad);
            loaded_obj = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, loaded_obj, Ownership::Owned,
                           name, it->second, 0, loc, make_landing_pad(loc)});
            mark_owned(loaded_obj);
            okm = emit_i32(0, loc);
            hm = emit_i32(1, loc);
            zm = emit_f64(0.0, loc);
            zim = emit_i64(0, loc);
            emit_br(done, loc);
        }
        set_block(done);
        out->pure = false;
        out->always_obj = false;
        out->from_int = true;
        out->int_ready = false;
        if (loaded) {
            out->ok = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                    {ok1, ok0, okm}, {inb, outb, load_bad}, loc);
            out->has_obj = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                         {h0, h0b, hm}, {inb, outb, load_bad}, loc);
            out->dbl = emit_kind_phi(ir::Type::Kind::Float64, Ownership::NotAnObject,
                                     {dbl, z, zm}, {inb, outb, load_bad}, loc);
            out->obj = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                     {n0, n1, loaded_obj}, {inb, outb, load_bad}, loc);
            out->i64 = emit_kind_phi(ir::Type::Kind::Int64, Ownership::NotAnObject,
                                     {iv, iv, zim}, {inb, outb, load_bad}, loc);
            forget(loaded_obj);
        } else {
            out->ok = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                    {ok1, ok0}, {inb, outb}, loc);
            out->has_obj = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                         {h0, h0b}, {inb, outb}, loc);
            out->dbl = emit_kind_phi(ir::Type::Kind::Float64, Ownership::NotAnObject,
                                     {dbl, z}, {inb, outb}, loc);
            out->obj = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                     {n0, n1}, {inb, outb}, loc);
            out->i64 = iv;
        }
        return true;
    }

    bool emit_div_operand(const expr& e, FVal* out, const SourceLoc& loc) {
        return emit_num_operand(e, out, loc);
    }

    bool emit_fval(const expr& e, FVal* out, const SourceLoc& loc) {
        out->from_int = false;
        out->int_ready = false;
        if (const Constant* c = std::get_if<Constant>(&e.v)) {
            const ConstFloat* f = std::get_if<ConstFloat>(&c->value.v);
            if (!f) return false;
            out->pure = true;
            out->always_obj = false;
            out->dbl = emit_f64(f->value, loc);
            return true;
        }
        if (const Name* n = std::get_if<Name>(&e.v)) {
            auto it = locals_.find(n->id);
            if (it != locals_.end() && float_locals_.count(n->id))
                return emit_float_load_val(n->id, it->second, out, loc);
            // Slot leaf: the object is already evaluated. Unbox misses take
            // the same PyNumber_* slow path as a call or subscript.
            if (it == locals_.end() || !is_slot_leaf(n->id)) return false;
            ir::Value obj = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, obj, Ownership::Owned, n->id,
                           it->second, 0, loc, make_landing_pad(loc)});
            mark_owned(obj);
            return emit_unbox_val(obj, out, loc);
        }
        if (const UnaryOp* u = std::get_if<UnaryOp>(&e.v)) {
            if (!u->operand) return false;
            if (std::holds_alternative<UAdd>(u->op.v))
                return emit_fval(*u->operand, out, loc);
            if (!std::holds_alternative<USub>(u->op.v)) return false;
            if (const Constant* c = std::get_if<Constant>(&u->operand->v)) {
                if (const ConstFloat* f = std::get_if<ConstFloat>(&c->value.v)) {
                    double neg = std::bit_cast<double>(
                        std::bit_cast<std::uint64_t>(f->value) ^ (std::uint64_t{1} << 63));
                    out->pure = true;
                    out->always_obj = false;
                    out->dbl = emit_f64(neg, loc);
                    return true;
                }
            }
            FVal inner;
            if (!emit_fval(*u->operand, &inner, loc)) return false;
            return emit_float_neg(inner, out, loc);
        }
        if (const Call* c = std::get_if<Call>(&e.v)) {
            if (float_call_ok(*c)) return emit_float_call(*c, out, loc);
        }
        if (std::holds_alternative<Call>(e.v) || std::holds_alternative<Subscript>(e.v)) {
            bool ok = true;
            ir::Value obj = lower_expr(e, &ok);
            if (!ok || !obj.valid()) return false;
            if (!owns(obj)) mark_owned(obj);
            return emit_unbox_val(obj, out, loc);
        }
        if (const BinOp* b = std::get_if<BinOp>(&e.v)) {
            if (std::holds_alternative<Div>(b->op.v)) {
                if (!b->left || !b->right) return false;
                if (!is_div_operand(*b->left) || !is_div_operand(*b->right))
                    return false;
                FVal lhs, rhs;
                if (!emit_div_operand(*b->left, &lhs, loc)) return false;
                if (!emit_div_operand(*b->right, &rhs, loc)) return false;
                return emit_float_div("PyNumber_TrueDivide", lhs, rhs, out, loc);
            }
            if (std::holds_alternative<Pow>(b->op.v)) {
                if (!b->left || !b->right) return false;
                if (!is_float_leaf(*b->left) || !is_float_leaf(*b->right))
                    return false;
                FVal lhs, rhs;
                if (!emit_fval(*b->left, &lhs, loc)) return false;
                if (!emit_fval(*b->right, &rhs, loc)) return false;
                return emit_float_pow("PyNumber_Power", lhs, rhs, out, loc);
            }
            ir::Op op;
            const char* sym = nullptr;
            if (std::holds_alternative<Add>(b->op.v)) {
                op = ir::Op::FloatAdd; sym = "PyNumber_Add";
            } else if (std::holds_alternative<Sub>(b->op.v)) {
                op = ir::Op::FloatSub; sym = "PyNumber_Subtract";
            } else if (std::holds_alternative<Mult>(b->op.v)) {
                op = ir::Op::FloatMul; sym = "PyNumber_Multiply";
            } else return false;
            FVal lhs, rhs;
            if (!emit_num_operand(*b->left, &lhs, loc)) return false;
            if (!emit_num_operand(*b->right, &rhs, loc)) return false;
            return emit_float_binop(op, sym, lhs, rhs, out, loc);
        }
        return false;
    }

    void emit_float_store_dbl(const std::string& name, std::uint32_t slot,
                              const ir::Value& dbl, const SourceLoc& loc) {
        emit(ir::Instr{ir::Op::FloatStore, {dbl}, std::nullopt,
                       Ownership::NotAnObject, name, slot, 0, loc, std::nullopt});
    }

    bool store_float_val(const std::string& name, std::uint32_t slot,
                         FVal v, const SourceLoc& loc) {
        if (v.pure) {
            emit_float_store_dbl(name, slot, v.dbl, loc);
            return true;
        }
        std::uint32_t fast = new_block("flt.sv.fast");
        std::uint32_t slow = new_block("flt.sv.slow");
        std::uint32_t done = new_block("flt.sv.done");
        branch_all_ok({v.ok}, fast, slow, loc);
        set_block(fast);
        fast_drop(v, loc);
        emit_float_store_dbl(name, slot, v.dbl, loc);
        emit_br(done, loc);
        set_block(slow);
        bool ok = true;
        call_capi("pyc_rt_gil_acquire", {}, loc, &ok);
        if (!ok) return false;
        ir::Value obj = materialize(v, loc, &ok);
        if (!ok) return false;
        store_name(name, obj, loc);
        emit_br(done, loc);
        set_block(done);
        return true;
    }

    bool store_float_computed(const std::string& name, std::uint32_t slot,
                              ir::Op op, const char* sym, FVal lhs, FVal rhs,
                              const SourceLoc& loc) {
        if (lhs.dbl_ready() && rhs.dbl_ready()) {
            emit_float_store_dbl(name, slot, emit_f64_op(op, {lhs.dbl, rhs.dbl}, loc), loc);
            return true;
        }
        std::uint32_t fast = new_block("flt.st.fast");
        std::uint32_t slow = new_block("flt.st.slow");
        std::uint32_t done = new_block("flt.st.done");
        std::vector<ir::Value> oks;
        if (!lhs.dbl_ready()) oks.push_back(lhs.ok);
        if (!rhs.dbl_ready()) oks.push_back(rhs.ok);
        branch_all_ok(oks, fast, slow, loc);
        set_block(fast);
        fast_drop(lhs, loc);
        fast_drop(rhs, loc);
        emit_float_store_dbl(name, slot, emit_f64_op(op, {lhs.dbl, rhs.dbl}, loc), loc);
        emit_br(done, loc);
        set_block(slow);
        bool ok = true;
        call_capi("pyc_rt_gil_acquire", {}, loc, &ok);
        if (!ok) return false;
        ir::Value lo = materialize(lhs, loc, &ok);
        if (!ok) return false;
        ir::Value ro = materialize(rhs, loc, &ok);
        if (!ok) return false;
        ir::Value boxed = call_capi(sym, {lo, ro}, loc, &ok, {lo, ro});
        if (!ok) return false;
        mark_owned(boxed);
        store_name(name, boxed, loc);
        emit_br(done, loc);
        set_block(done);
        return true;
    }

    bool can_store_float(const std::string& name, const expr& value) const {
        if (!class_ns_.empty() || !float_locals_.count(name) || cells_.count(name))
            return false;
        if (!locals_.count(name)) return false;
        // C18: `y = x` with x a float local must bind y to x's OBJECT, the way
        // CPython copies the reference. A double store would hand y a copy of
        // the value and a fresh box, so `y is x` / `y is z` would be False.
        // Force the generic object path for a bare float-local Name: it loads
        // x's stable object (Part A read) and stores it through
        // emit_float_store_boxed. A ConstFloat RHS keeps the double store --
        // const-literal identity is a documented residual, not this fix.
        if (const Name* rhs = std::get_if<Name>(&value.v))
            if (float_locals_.count(rhs->id) && !cells_.count(rhs->id))
                return false;
        return is_float_expr(value);
    }

    bool can_aug_float(const AugAssign& n) const {
        if (!class_ns_.empty() || !n.target || !n.value) return false;
        const Name* nm = std::get_if<Name>(&n.target->v);
        if (!nm || !float_locals_.count(nm->id) || cells_.count(nm->id)) return false;
        if (!locals_.count(nm->id)) return false;
        if (std::holds_alternative<Div>(n.op.v))
            return is_div_operand(*n.value);
        if (std::holds_alternative<Pow>(n.op.v))
            return is_float_leaf(*n.value);
        if (!std::holds_alternative<Add>(n.op.v)
            && !std::holds_alternative<Sub>(n.op.v)
            && !std::holds_alternative<Mult>(n.op.v))
            return false;
        return is_float_expr(*n.value);
    }

    bool try_store_float(const std::string& name, const expr& value,
                         const SourceLoc& loc) {
        auto it = locals_.find(name);
        if (it == locals_.end()) return false;
        FVal v;
        if (!emit_fval(value, &v, loc)) return false;
        return store_float_val(name, it->second, v, loc);
    }

    bool try_aug_float(const AugAssign& n) {
        const Name* nm = std::get_if<Name>(&n.target->v);
        if (!nm) return false;
        auto it = locals_.find(nm->id);
        if (it == locals_.end()) return false;
        if (std::holds_alternative<Div>(n.op.v)) {
            FVal lhs, rhs, q;
            if (!emit_div_operand(*n.target, &lhs, n.loc)) return false;
            if (!emit_div_operand(*n.value, &rhs, n.loc)) return false;
            if (!emit_float_div("PyNumber_InPlaceTrueDivide", lhs, rhs, &q, n.loc))
                return false;
            return store_float_val(nm->id, it->second, q, n.loc);
        }
        if (std::holds_alternative<Pow>(n.op.v)) {
            FVal lhs, rhs, q;
            if (!emit_fval(*n.target, &lhs, n.loc)) return false;
            if (!emit_fval(*n.value, &rhs, n.loc)) return false;
            if (!emit_float_pow("PyNumber_InPlacePower", lhs, rhs, &q, n.loc))
                return false;
            return store_float_val(nm->id, it->second, q, n.loc);
        }
        ir::Op op;
        const char* sym;
        if (std::holds_alternative<Add>(n.op.v)) {
            op = ir::Op::FloatAdd; sym = "PyNumber_InPlaceAdd";
        } else if (std::holds_alternative<Sub>(n.op.v)) {
            op = ir::Op::FloatSub; sym = "PyNumber_InPlaceSubtract";
        } else if (std::holds_alternative<Mult>(n.op.v)) {
            op = ir::Op::FloatMul; sym = "PyNumber_InPlaceMultiply";
        } else return false;
        FVal lhs, rhs;
        if (!emit_fval(*n.target, &lhs, n.loc)) return false;
        if (!emit_fval(*n.value, &rhs, n.loc)) return false;
        return store_float_computed(nm->id, it->second, op, sym, lhs, rhs, n.loc);
    }

    bool try_aug_int(const AugAssign& n) {
        if (force_boxed_ints_) return false;
        const Name* nm = n.target ? std::get_if<Name>(&n.target->v) : nullptr;
        if (!nm || !int_locals_.count(nm->id) || !class_ns_.empty()) return false;
        ir::Op iop;
        if (std::holds_alternative<Add>(n.op.v)) iop = ir::Op::IntAddOvf;
        else if (std::holds_alternative<Sub>(n.op.v)) iop = ir::Op::IntSubOvf;
        else if (std::holds_alternative<Mult>(n.op.v)) iop = ir::Op::IntMulOvf;
        else return false;
        if (!is_int_expr(*n.value)) return false;
        auto it = locals_.find(nm->id);
        if (it == locals_.end()) return false;
        std::uint32_t deopt = new_block("int.aug.deopt");
        ir::Value lhs, rhs, out;
        bool fast = emit_int_rvalue(*n.target, &lhs, deopt, n.loc)
                 && emit_int_rvalue(*n.value, &rhs, deopt, n.loc);
        if (!fast) {
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", deopt, 0, n.loc, std::nullopt});
        } else {
            out = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            std::uint32_t okb = new_block("int.aug.ok");
            ir::Instr in{iop, {lhs, rhs}, out, Ownership::NotAnObject,
                         "", 0, 0, n.loc, std::nullopt};
            in.target = okb;
            in.target_else = deopt;
            if (iop == ir::Op::IntAddOvf) {
                std::int64_t vlo, vhi;
                auto sb = int_bounds_.find(nm->id);
                if (sb != int_bounds_.end() && sb->second.first >= 0
                    && expr_i64_bounds(*n.value, &vlo, &vhi) && vlo >= 0
                    && !loop_trips_.empty()) {
                    bool tok = true;
                    std::int64_t T = 1;
                    for (const auto& t : loop_trips_) {
                        if (!t) { tok = false; break; }
                        if (__builtin_mul_overflow(T, *t, &T)) { tok = false; break; }
                    }
                    std::int64_t acc, tot;
                    if (tok && !__builtin_mul_overflow(T, vhi, &acc)
                        && !__builtin_add_overflow(sb->second.second, acc, &tot))
                        in.text = "nsw";
                }
            }
            emit(std::move(in));
            set_block(okb);
            emit(ir::Instr{ir::Op::IntStore, {out}, std::nullopt,
                           Ownership::NotAnObject, nm->id, it->second, 0, n.loc,
                           std::nullopt});
            if (loop_boxed_head()) {
                std::uint32_t fast_blk = (std::uint32_t)blk_;
                set_block(deopt);
                if (!redo_aug_boxed(n, iop, nm->id)) return false;
                if (!deopt_to_boxed_loop(n.loc)) return false;
                set_block(fast_blk);
                live_i64_[nm->id] = out;
                return true;
            }
        }
        std::uint32_t done = new_block("int.aug.done");
        if (fast) {
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", done, 0, n.loc, std::nullopt});
        }
        set_block(deopt);
        if (!redo_aug_boxed(n, iop, nm->id)) return false;
        if (deopt_to_boxed_loop(n.loc)) {
            set_block(done);
            if (fast && out.valid()) live_i64_[nm->id] = out;
            return true;
        }
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", done, 0, n.loc, std::nullopt});
        set_block(done);
        live_i64_.erase(nm->id);
        return true;
    }

    bool redo_aug_boxed(const AugAssign& n, ir::Op iop, const std::string& name) {
        // The i64 that missed lives on the other edge. Protocol operands come
        // from the frame, not from that SSA value.
        bool saved_fb = force_boxed_ints_;
        auto saved_live = live_i64_;
        force_boxed_ints_ = true;
        live_i64_.clear();
        bool ok = true;
        ir::Value cur_v = lower_expr(*n.target, &ok);
        ir::Value rhs_b = ok ? lower_expr(*n.value, &ok) : ir::Value{};
        force_boxed_ints_ = saved_fb;
        live_i64_ = std::move(saved_live);
        const char* sym = iop == ir::Op::IntAddOvf ? "PyNumber_InPlaceAdd"
                        : iop == ir::Op::IntSubOvf ? "PyNumber_InPlaceSubtract"
                                                   : "PyNumber_InPlaceMultiply";
        ir::Value boxed;
        if (ok) boxed = call_capi(sym, {cur_v, rhs_b}, n.loc, &ok, {cur_v, rhs_b});
        if (!ok) return false;
        mark_owned(boxed);
        store_name(name, boxed, n.loc);
        return true;
    }

    // Subscript += / -= only, and only when the rhs is already a float
    // expression. A bare name is not one. Order: base, key, GetItem, rhs,
    // then the op, then SetItem on that same pair. GetItem's error edge is
    // before the rhs, so a missing index does not evaluate it. The base
    // runs once. Exact float is fadd/fsub into a new float; anything else
    // is PyNumber_InPlace* on the object already fetched, never a second
    // GetItem and never the binary operator. That object is owned once and
    // released on the edge that runs.
    bool is_subscript_float_aug(const AugAssign& n) const {
        if (!n.target || !n.value) return false;
        const Subscript* s = std::get_if<Subscript>(&n.target->v);
        if (!s || !s->value || !s->slice) return false;
        if (!std::holds_alternative<Add>(n.op.v)
            && !std::holds_alternative<Sub>(n.op.v))
            return false;
        return is_float_expr(*n.value);
    }

    bool try_aug_subscript_float(const AugAssign& n) {
        // FloatUnbox writes through %float.scratch. Codegen allocates that
        // alloca only when float_locals is non-empty, and a subscript target
        // is not a float local. A name that is not a slot creates the scratch
        // and no frame local, so leaf rules and co_varnames stay put.
        if (cur()->float_locals.empty())
            cur()->float_locals.insert(".pyc.float.scratch");
        const Subscript& s = std::get<Subscript>(n.target->v);
        const bool is_add = std::holds_alternative<Add>(n.op.v);
        ir::Op fop = is_add ? ir::Op::FloatAdd : ir::Op::FloatSub;
        const char* sym = is_add ? "PyNumber_InPlaceAdd"
                                 : "PyNumber_InPlaceSubtract";
        bool ok = true;
        ir::Value base = lower_expr(*s.value, &ok);
        if (!ok) return false;
        ir::Value key = lower_expr(*s.slice, &ok);
        if (!ok) return false;
        // Publish runs inside the call, as it does for every boxed edge.
        // Failure here does not evaluate the rhs. One get: the opcode's
        // miss edge is PyObject_GetItem, not a second load.
        ir::Value item = emit_list_get(base, key, n.loc, &ok);
        if (!ok) return false;
        mark_owned(item);
        FVal rhs;
        // is_float_expr was true. A miss is a lowering failure: do not
        // evaluate the rhs again on the generic path.
        if (!emit_fval(*n.value, &rhs, n.loc)) {
            if (!diags_.had_error())
                return err("internal: float expression did not lower",
                           "augmented assignment", n.loc);
            return false;
        }
        if (!rhs.pure && (!rhs.ok.valid() || !rhs.dbl.valid() || !rhs.obj.valid())) {
            if (!diags_.had_error())
                return err("internal: float expression has no value",
                           "augmented assignment", n.loc);
            return false;
        }
        FVal lhs;
        if (!emit_unbox_val(item, &lhs, n.loc)) return false;
        std::uint32_t fast = new_block("subaug.fast");
        std::uint32_t slow = new_block("subaug.slow");
        std::uint32_t done = new_block("subaug.done");
        std::vector<ir::Value> oks;
        oks.push_back(lhs.ok);
        if (!rhs.pure) oks.push_back(rhs.ok);
        auto at_branch = owned_;
        branch_all_ok(oks, fast, slow, n.loc);

        set_block(fast);
        ir::Value fd = emit_f64_op(fop, {lhs.dbl, rhs.dbl}, n.loc);
        ir::Value boxed = emit_float_box(fd, n.loc);
        mark_owned(boxed);
        // Same release the in-place consume does on the other edge, before
        // SetItem. lhs.obj is this reference; do not drop it twice.
        if (owns(item)) release(item, n.loc);
        if (rhs.always_obj && rhs.obj.valid() && owns(rhs.obj))
            release(rhs.obj, n.loc);
        if (!emit_list_set(base, key, boxed, n.loc, &ok, {base, key}))
            return false;
        if (owns(boxed)) release(boxed, n.loc);
        emit_br(done, n.loc);

        owned_ = at_branch;
        set_block(slow);
        // FloatDiv's else edge publishes, then the slow block reacquires
        // before the boxed number call. Unbox's miss edge publishes the
        // same way; InPlace and SetItem publish again at the call.
        call_capi("pyc_rt_gil_acquire", {}, n.loc, &ok);
        if (!ok) return false;
        ir::Value ro = materialize(rhs, n.loc, &ok);
        if (!ok || !ro.valid()) return false;
        ir::Value out = call_capi(sym, {item, ro}, n.loc, &ok, {item, ro});
        if (!ok) return false;
        mark_owned(out);
        if (!emit_list_set(base, key, out, n.loc, &ok, {base, key}))
            return false;
        if (owns(out)) release(out, n.loc);
        emit_br(done, n.loc);

        set_block(done);
        return true;
    }

    // `x += y` is NOT `x = x + y`: it calls the in-place slot, so a list
    // extends in place and a tuple does not. Using the binary operator would
    // change observable behaviour for every mutable type.
    bool lower_augassign(const AugAssign& n) {
        if (try_aug_int(n)) return true;
        if (can_aug_float(n)) return try_aug_float(n);
        // Failure here must not fall through: the rhs was already evaluated.
        if (is_subscript_float_aug(n)) return try_aug_subscript_float(n);
        const char* sym = nullptr;
        std::visit(ov{
            [&](const Add&)      { sym = "PyNumber_InPlaceAdd"; },
            [&](const Sub&)      { sym = "PyNumber_InPlaceSubtract"; },
            [&](const Mult&)     { sym = "PyNumber_InPlaceMultiply"; },
            [&](const Div&)      { sym = "PyNumber_InPlaceTrueDivide"; },
            [&](const FloorDiv&) { sym = "PyNumber_InPlaceFloorDivide"; },
            [&](const Mod&)      { sym = "PyNumber_InPlaceRemainder"; },
            [&](const Pow&)      { sym = "PyNumber_InPlacePower"; },
            [&](const LShift&)   { sym = "PyNumber_InPlaceLshift"; },
            [&](const RShift&)   { sym = "PyNumber_InPlaceRshift"; },
            [&](const BitOr&)    { sym = "PyNumber_InPlaceOr"; },
            [&](const BitXor&)   { sym = "PyNumber_InPlaceXor"; },
            [&](const BitAnd&)   { sym = "PyNumber_InPlaceAnd"; },
            [&](const MatMult&)  { sym = "PyNumber_InPlaceMatrixMultiply"; },
        }, n.op.v);
        if (!sym) return unsupported("this augmented operator", n.loc);

        bool ok = true;
        // The target must be evaluated EXACTLY ONCE. Reading it with
        // lower_expr and then writing it with store_target evaluates the
        // object expression twice, so `get_box().n += 1` called get_box()
        // twice -- visible whenever that expression has a side effect.
        // Evaluate the base (and subscript key) once here and reuse them.
        ir::Value base, key;
        bool has_base = false, has_key = false;
        std::visit(ov{
            [&](const Attribute& a) {
                base = lower_expr(*a.value, &ok); has_base = ok;
            },
            [&](const Subscript& a) {
                base = lower_expr(*a.value, &ok); if (!ok) return;
                key = lower_expr(*a.slice, &ok);  if (!ok) return;
                has_base = has_key = true;
            },
            [&](const auto&) {},
        }, n.target->v);
        if (!ok) return false;

        // Ownership differs by target kind, and getting it wrong here is a
        // DOUBLE FREE rather than a leak. call_capi does not register its
        // result as owned -- callers do -- but lower_expr already has, via
        // lower_name. Marking unconditionally therefore pushed the plain-name
        // case onto owned_ twice, and mark_owned is an unconditional
        // push_back, so the landing pad emitted `decref %27` twice.
        //
        // The effect: any augmented assignment on a BARE NAME whose operator
        // raises dropped one reference too many, freeing the object while the
        // binding still pointed at it. `m += 1` inside a plain try/except was
        // enough; every later use of `m` was a dangling pointer. Attribute and
        // subscript targets were never affected, which is what localises it.
        ir::Value cur_v;
        if (has_key) {
            cur_v = call_capi("PyObject_GetItem", {base, key}, n.loc, &ok);
            if (!ok) return false;
            mark_owned(cur_v);
        } else if (has_base) {
            ir::Value nm = const_str(mangle_ident(std::get<Attribute>(n.target->v).attr), n.loc);
            cur_v = call_capi("PyObject_GetAttr", {base, nm}, n.loc, &ok, {nm});
            if (!ok) return false;
            mark_owned(cur_v);
        } else {
            cur_v = lower_expr(*n.target, &ok);            // already owned
            if (!ok) return false;
        }
        ir::Value rhs = lower_expr(*n.value, &ok);
        if (!ok) return false;
        ir::Value out;
        if (std::string(sym) == "PyNumber_InPlacePower") {
            ir::Value none = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstNone, {}, none, Ownership::Owned, "",
                           0, 0, n.loc, std::nullopt});
            mark_owned(none);
            out = call_capi(sym, {cur_v, rhs, none}, n.loc, &ok, {cur_v, rhs, none});
        } else {
            out = call_capi(sym, {cur_v, rhs}, n.loc, &ok, {cur_v, rhs});
        }
        if (!ok) return false;
        mark_owned(out);
        // Write back through the SAME base/key, not a re-evaluation.
        if (has_key) {
            call_capi("PyObject_SetItem", {base, key, out}, n.loc, &ok, {base, key});
            if (ok && owns(out)) release(out, n.loc);
            return ok;
        }
        if (has_base) {
            ir::Value nm = const_str(mangle_ident(std::get<Attribute>(n.target->v).attr), n.loc);
            call_capi("PyObject_SetAttr", {base, nm, out}, n.loc, &ok, {base, nm});
            if (ok && owns(out)) release(out, n.loc);
            return ok;
        }
        return store_target(*n.target, out, n.loc);
    }

    // `x: int = 5`, `x: int`, `obj.a: int = 5`, `d[k]: int = 5`.
    //
    // Two independent halves, and conflating them is the trap. The ASSIGNMENT
    // is ordinary and always happens when a value is present. The ANNOTATION
    // is never evaluated here -- PEP 649 defers it to an __annotate__ function
    // -- and is recorded only for a SIMPLE NAME target in a class or module
    // body. Measured against CPython 3.14.7:
    //
    //   x: int = 5     module   binds x, records the annotation
    //   y: str         module   records the annotation, binds NOTHING
    //   a: int = 3     function binds a; annotations are not recorded at all
    //   b: float       function does nothing whatsoever
    //   o.attr: U = 7  assigns; `U` is NOT evaluated even if undefined
    //   d["k"]: U = 9  assigns; same
    //
    // The "not evaluated" part is the whole point of the feature and the
    // reason eager evaluation was rejected: the blocked Lib/test files are
    // largely annotation-machinery tests, whose annotations are deliberately
    // unresolvable (`pipe: str | undefined`, `attriberr: obj.missing`).
    bool lower_annassign(const AnnAssign& n) {
        bool ok = true;
        if (n.value) {
            ir::Value v = lower_expr(**n.value, &ok);
            if (!ok) return false;
            if (!store_target(*n.target, v, n.loc)) return false;
        }
        // A simple name in a class or module body is the only case CPython
        // records. `simple` is the parser's own flag for "bare name, not
        // parenthesised"; `(x): int` is deliberately not recorded, by CPython
        // and here.
        // Nothing else happens here. The annotation is collected by a
        // pre-scan of the scope and evaluated only inside __annotate__.
        (void)n;
        return true;
    }

    // Build `__annotate__(format)` for the scope just lowered and bind it, so
    // CPython's __annotations__ descriptor finds it. Verified against 3.14.7:
    // a class made by type() with __annotate__ in its namespace, and a module
    // global of that name, both yield working __annotations__.
    //
    // CPython's compiler-generated annotate accepts format 1 (VALUE) and 2
    // (VALUE_WITH_FAKE_GLOBALS) and raises NotImplementedError otherwise.
    // annotationlib rebinds __globals__ and calls format 2 to implement
    // FORWARDREF and STRING. A class body stores the function as
    // __annotate_func__; type's descriptor reads that. Storing __annotate__
    // left a regular dict entry that shadowed TypedDict's wrapper.
    ir::Value make_annotate_fn(const AnnItems& items, const SourceLoc& loc,
                               bool class_scope, bool* ok) {
        ir::Value defaults;
        if (class_scope) {
            ir::Value ns = class_ns_.back();
            defaults = call_capi_imm("PyTuple_New", {}, 1, 0, loc, ok);
            if (!*ok) return {};
            mark_owned(defaults);
            emit(ir::Instr{ir::Op::IncRef, {ns}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
            call_capi_imm("PyTuple_SetItem", {defaults, ns}, 0, 1, loc, ok);
            if (!*ok) return {};
        }

        std::set<std::string> reads;
        for (const auto& [name, ann] : items) {
            auto r = nested_reads_expr(*ann);
            reads.insert(r.begin(), r.end());
        }
        std::vector<std::string> freevars;
        std::vector<ir::Value> closure_cells;
        for (const std::string& r : reads) {
            auto cit = cells_.find(r);
            if (cit == cells_.end()) continue;
            freevars.push_back(r);
            ir::Value c = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, c, Ownership::Owned, r,
                           cit->second, 0, loc, make_landing_pad(loc)});
            mark_owned(c);
            closure_cells.push_back(c);
        }

        std::vector<std::string> params{"format"};
        std::vector<std::string> locals = params;
        if (class_scope) { params.push_back(".ns"); locals.push_back(".ns"); }
        for (const std::string& f2 : freevars) locals.push_back(f2);

        FnScope sc = begin_function("__annotate__", params, locals);
        cur()->freevars = freevars;
        for (const std::string& f2 : freevars) cells_[f2] = locals_[f2];
        {
            ir::Value fmt = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, fmt, Ownership::Owned, "format",
                           0, 0, loc, make_landing_pad(loc)});
            mark_owned(fmt);
            ir::Value chk = call_capi("pyc_rt_annotate_check_format", {fmt}, loc, ok, {fmt});
            if (*ok) { mark_owned(chk); release(chk, loc); }
        }
        auto saved_ns = class_ns_;
        class_ns_.clear();
        if (class_scope) {
            ir::Value ns = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, ns, Ownership::Owned, ".ns",
                           1, 0, loc, make_landing_pad(loc)});
            mark_owned(ns); forget(ns);
            frame_owned_.push_back(ns);
            class_ns_.push_back(ns);
        }
        ir::Value d = call_capi("PyDict_New", {}, loc, ok);
        if (*ok) {
            mark_owned(d); forget(d);
            frame_owned_.push_back(d);
            for (const auto& [name, ann] : items) {
                ir::Value v;
                if (str_annotations_) {
                    // The STRING annotation format: use CPython's own canonical
                    // source form rather than evaluating the annotation. Looked
                    // up by the annotation's source position, which the parse
                    // stage keyed the string on.
                    if (const AnnotationEntry* e = find_annotation(expr_loc(*ann))) {
                        v = const_str(e->text, loc);
                    } else {
                        // No canonical string was recorded for this annotation
                        // (should not happen: every collected annotation is
                        // emitted). Fall back to evaluating it so a missing
                        // entry degrades to the pre-fix behaviour instead of
                        // crashing __annotate__.
                        v = lower_expr(*ann, ok);
                        if (!*ok) break;
                    }
                } else {
                    v = lower_expr(*ann, ok);
                    if (!*ok) break;
                }
                ir::Value k = const_str(name, loc);
                call_capi("PyDict_SetItem", {d, k, v}, loc, ok, {k, v});
                if (!*ok) break;
            }
        }
        if (*ok) {
            frame_owned_.pop_back();
            if (class_scope && !frame_owned_.empty()) {
                emit_decref(frame_owned_.back(), loc);
                frame_owned_.pop_back();
            }
            emit(ir::Instr{ir::Op::Return, {d}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
        }
        class_ns_ = saved_ns;
        std::size_t idx = end_function(sc);
        if (!*ok) return {};
        ir::Value fn = make_function_value(idx, qualname("__annotate__"), loc,
                                           closure_cells, defaults);
        for (const ir::Value& c : closure_cells) if (owns(c)) release(c, loc);
        if (class_scope && owns(defaults)) release(defaults, loc);
        return fn;
    }

    bool emit_annotate(const AnnItems& items, const SourceLoc& loc) {
        if (items.empty()) return true;
        AnnItems keyed;
        for (const auto& [name, ann] : items)
            keyed.emplace_back(mangle_ident(name), ann);
        bool ok = true;
        ir::Value fn = make_annotate_fn(keyed, loc, !class_ns_.empty(), &ok);
        if (!ok) return false;
        store_name(class_ns_.empty() ? "__annotate__" : "__annotate_func__", fn, loc);
        if (owns(fn)) release(fn, loc);
        return true;
    }

    bool attach_func_annotate(const ir::Value& fv, const arguments& a,
                             const std::optional<Box<expr>>& returns,
                             const SourceLoc& loc) {
        AnnItems items;
        auto add_arg = [&](const arg& p) {
            if (p.annotation)
                items.emplace_back(mangle_ident(p.arg), &**p.annotation);
        };
        for (const arg& p : a.posonlyargs) add_arg(p);
        for (const arg& p : a.args) add_arg(p);
        if (a.vararg) add_arg(**a.vararg);
        for (const arg& p : a.kwonlyargs) add_arg(p);
        if (a.kwarg) add_arg(**a.kwarg);
        if (returns) items.emplace_back("return", &**returns);
        if (items.empty()) return true;
        bool ok = true;
        ir::Value fn = make_annotate_fn(items, loc, false, &ok);
        if (!ok) return false;
        ir::Value key = const_str("__annotate__", loc);
        call_capi("PyObject_SetAttr", {fv, key, fn}, loc, &ok, {key, fn});
        return ok;
    }
    bool attach_func_annotate(const ir::Value& fv, const FunctionDef& n) {
        return attach_func_annotate(fv, *n.args, n.returns, n.loc);
    }

    bool lower_with(const With& n) { return lower_with_item(n, 0); }

    // `with a as x, b as y:` is exactly `with a as x:` wrapping
    // `with b as y:`, which is how CPython compiles it. Recursing on the item
    // index desugars it without synthesising AST nodes: item `idx` sets up its
    // own __enter__/__exit__, and its body is either the next item or, at the
    // last one, the real body. Each item therefore gets its own landing pad and
    // its own __exit__, which is what makes the second manager's cleanup run
    // when the first one's body raises.
    // __exit__ must run on EVERY exit path, including return, break and
    // continue. This used to REFUSE those -- but the refusal scanned only the
    // body's DIRECT children, and `If` was on the allowed list, so
    //
    //     with CM():
    //         if c:
    //             return "early"
    //
    // compiled, skipped __exit__, and exited 0 with the wrong output: a P0
    // silent wrong answer, in the guard whose stated purpose was to prevent
    // exactly that. A file handle stayed open, a lock stayed held.
    //
    // Deepening the scan would have closed the hole and kept refusing 20
    // Lib/test files. Instead `with` now carries a FinallyCtx, which is the
    // machinery try/finally already uses for the same problem: an early exit
    // hands its pending return value or jump marker to the nearest cleanup
    // rather than branching past it, the cleanup runs once, and then dispatches
    // on what was pending. Nesting falls out for free -- after this __exit__
    // runs, finish_return routes to the NEXT enclosing cleanup.
    bool lower_with_item(const With& n, std::size_t idx) {
        bool ok = true;
        const withitem& w = n.items[idx];
        ir::Value mgr = lower_expr(*w.context_expr, &ok);
        if (!ok) return false;
        const SourceLoc wloc = expr_loc(*w.context_expr);
        // __exit__ is looked up BEFORE __enter__ runs, as CPython does: a
        // manager missing __exit__ must fail before any setup happens.
        ir::Value exitf = call_capi("pyc_rt_cm_exit", {mgr}, wloc, &ok);
        if (!ok) return false;
        mark_owned(exitf); forget(exitf);
        frame_owned_.push_back(exitf);
        if (!owns(mgr)) {
            emit(ir::Instr{ir::Op::IncRef, {mgr}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, wloc, std::nullopt});
            mark_owned(mgr);
        }
        forget(mgr);
        frame_owned_.push_back(mgr);
        ir::Value entered = call_capi("pyc_rt_cm_enter", {mgr}, wloc, &ok);
        if (!ok) return false;
        mark_owned(entered);
        if (w.optional_vars) { if (!store_target(**w.optional_vars, entered, n.loc)) return false; }
        else if (owns(entered)) release(entered, n.loc);

        FinallyCtx fin;
        fin.entry = new_block("with.cleanup");
        std::uint32_t dispatch = new_block("with.unwind");
        std::uint32_t after    = new_block("with.after");
        auto live_in = live_i64_;
        try_stack_.push_back(dispatch);
        fin_stack_.push_back(&fin);
        // A break or continue targeting a loop INSIDE this body branches
        // normally; only one leaving the body has to run __exit__ first.
        std::size_t saved_fin_depth = fin_loop_depth_;
        fin_loop_depth_ = loops_.size();
        if (idx + 1 < n.items.size()) {
            if (!lower_with_item(n, idx + 1)) ok = false;
        } else {
            for (const stmt& s2 : n.body) if (!lower_stmt(s2)) { ok = false; break; }
        }
        fin_loop_depth_ = saved_fin_depth;
        fin_stack_.pop_back();
        try_stack_.pop_back();
        if (!ok) return false;

        // Normal completion is just another edge into the cleanup, carrying
        // nothing. Recorded only if control can actually fall out: a body
        // ending in `return` leaves the block terminated, and an edge from a
        // terminated block would be a duplicate phi predecessor.
        if (!terminated()) {
            fin.edge((std::uint32_t)blk_, const_null(n.loc), const_null(n.loc),
                     const_null(n.loc), const_null(n.loc));
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", fin.entry, 0, n.loc, std::nullopt});
        }

        set_block(fin.entry);
        if (fin.pred_blocks.empty()) {
            // Nothing reaches the cleanup -- the body always raised. The block
            // still needs a terminator to be well formed; it is unreachable,
            // so __exit__ must NOT run here. The exception path below is what
            // actually calls it.
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", after, 0, n.loc, std::nullopt});
        } else {
        ir::Value p_ret = emit_phi(fin.pred_ret, fin.pred_blocks, n.loc);
        ir::Value p_brk, p_cont;
        if (fin.any_jump) {
            p_brk  = emit_phi(fin.pred_brk,  fin.pred_blocks, n.loc);
            p_cont = emit_phi(fin.pred_cont, fin.pred_blocks, n.loc);
            forget(p_brk); forget(p_cont);
        }
        // __exit__ can run arbitrary code and can raise, so a pending return
        // value has to be frame-owned across it or a landing pad leaks it.
        forget(p_ret);
        frame_owned_.push_back(p_ret);
        call_capi("pyc_rt_exit_normal", {exitf, mgr}, wloc, &ok);
        frame_owned_.pop_back();
        if (!ok) return false;

        std::uint32_t ret_b   = new_block("with.return");
        std::uint32_t jumps_b = new_block("with.jumps");
        {
            ir::Value nn = const_null(n.loc);
            ir::Value isnull = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            emit(ir::Instr{ir::Op::Is, {p_ret, nn}, isnull, Ownership::NotAnObject,
                           "", 0, 0, n.loc, std::nullopt});
            emit(ir::Instr{ir::Op::CondBr, {isnull}, std::nullopt,
                           Ownership::NotAnObject, "", jumps_b, ret_b,
                           n.loc, std::nullopt});
        }

        // Each early exit releases exitf itself. `after` is left to do its own,
        // so every path through the region drops exactly one reference.
        set_block(ret_b);
        emit_decref(exitf, n.loc);
        emit_decref(mgr, n.loc);
        mark_owned(p_ret);
        if (!finish_return(p_ret, n.loc)) return false;

        set_block(jumps_b);
        if (!fin.any_jump) {
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", after, 0, n.loc, std::nullopt});
        } else {
            ir::Value nb = const_null(n.loc), nc = const_null(n.loc);
            ir::Value is_brk = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            emit(ir::Instr{ir::Op::Is, {p_brk, nb}, is_brk, Ownership::NotAnObject,
                           "", 0, 0, n.loc, std::nullopt});
            ir::Value is_cont = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            emit(ir::Instr{ir::Op::Is, {p_cont, nc}, is_cont, Ownership::NotAnObject,
                           "", 0, 0, n.loc, std::nullopt});
            // At most one marker is non-null and Py_DecRef is Py_XDECREF, so
            // releasing both unconditionally is right on every path.
            mark_owned(p_brk); mark_owned(p_cont);
            release(p_brk, n.loc); release(p_cont, n.loc);

            std::uint32_t brk_b   = new_block("with.break");
            std::uint32_t nobrk_b = new_block("with.nobreak");
            emit(ir::Instr{ir::Op::CondBr, {is_brk}, std::nullopt,
                           Ownership::NotAnObject, "", nobrk_b, brk_b,
                           n.loc, std::nullopt});
            set_block(brk_b);
            emit_decref(exitf, n.loc);
            emit_decref(mgr, n.loc);
            reload_live_i64_from_slots(live_in, n.loc);
            if (!finish_jump(true, n.loc)) return false;

            set_block(nobrk_b);
            std::uint32_t cont_b = new_block("with.continue");
            emit(ir::Instr{ir::Op::CondBr, {is_cont}, std::nullopt,
                           Ownership::NotAnObject, "", after, cont_b,
                           n.loc, std::nullopt});
            set_block(cont_b);
            emit_decref(exitf, n.loc);
            emit_decref(mgr, n.loc);
            reload_live_i64_from_slots(live_in, n.loc);
            if (!finish_jump(false, n.loc)) return false;
        }
        }

        set_block(dispatch);
        SourceLoc keep = wloc;
        keep.line = 0;
        ir::Value sup = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        {
            // pyc_rt_exit_exc takes the in-flight exception out of the raised
            // state and, with it out, fires the `with` line (CPython fires the
            // with line on the way into __exit__), then calls __exit__. The
            // line travels as the int64 imm because a LINE event may not fire
            // while an exception is still set -- the fire has to happen inside
            // the call, after the take.
            ir::Instr in{ir::Op::CallCApi, {exitf, mgr}, sup, Ownership::NotAnObject,
                         "pyc_rt_exit_exc", 0, 0, keep, make_landing_pad(wloc)};
            in.imm = wloc.line;
            in.has_imm = true;
            emit(std::move(in));
        }
        std::uint32_t reraise = new_block("with.reraise");
        emit(ir::Instr{ir::Op::CondBr, {sup}, std::nullopt, Ownership::NotAnObject,
                       "", after, reraise, keep, std::nullopt});
        set_block(reraise);
        frame_owned_.pop_back();
        frame_owned_.pop_back();
        // __exit__ declined to suppress: the exception was already
        // annotated at the site it was detected in this frame; CPython
        // continues the unwind without a new error: pass.
        std::uint32_t pad = make_landing_pad(keep, /*add_tb=*/false);
        frame_owned_.push_back(exitf);
        frame_owned_.push_back(mgr);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", pad, 0, keep, std::nullopt});

        set_block(after);
        frame_owned_.pop_back();
        frame_owned_.pop_back();
        emit_decref(exitf, n.loc);
        emit_decref(mgr, n.loc);
        reload_live_i64_from_slots(live_in, n.loc);
        return true;
    }

    // One pending finally region. `preds` accumulates every edge into the
    // finally body together with what it is carrying: a pending exception, a
    // pending return value, or neither for normal completion.
    struct FinallyCtx {
        std::uint32_t entry;
        std::vector<std::uint32_t> pred_blocks;
        std::vector<ir::Value> pred_exc;   // pending exception, else null
        std::vector<ir::Value> pred_ret;   // pending return value, else null
        std::vector<ir::Value> pred_brk;   // non-null: a break is pending
        std::vector<ir::Value> pred_cont;  // non-null: a continue is pending
        bool any_jump = false;             // did any break/continue arrive here?
        // Four parallel edges rather than one integer discriminant: a pointer
        // phi already exists and needs no new IR, and "is this null" is the
        // same test the other two paths use.
        void edge(std::uint32_t b, ir::Value e, ir::Value r,
                  ir::Value k, ir::Value c) {
            pred_blocks.push_back(b); pred_exc.push_back(e);
            pred_ret.push_back(r); pred_brk.push_back(k); pred_cont.push_back(c);
        }
    };
    std::vector<FinallyCtx*> fin_stack_;
    // Except blocks currently open, holding the previous handled exception.
    // CPython pops its exc_info stack as a frame unwinds; pyc must do the same
    // on EVERY way out of a handler. Leaving one on the stack made the handled
    // exception the __context__ of the next unrelated one: `return` from an
    // except block, then a later raise, printed "During handling of the above
    // exception" for an exception that had been fully handled.
    std::vector<HandledEntry> handled_stack_;

    // Pop handlers this unwind is leaving, innermost first. A nested try
    // inside a handler is a deeper try_stack_: the handler stays open so a
    // later bare `raise` still sees it. Popping every open handler here made
    //
    //     try:
    //         raise TypeError("foo")
    //     except TypeError:
    //         try:
    //             raise KeyError("caught")
    //         except KeyError:
    //             pass
    //         raise
    //
    // report "No active exception to reraise" — the KeyError's pad had
    // already restored the TypeError off the stack.
    bool pop_open_handlers(const SourceLoc& loc) {
        std::size_t depth = try_stack_.size();
        for (auto it = handled_stack_.rbegin(); it != handled_stack_.rend(); ++it) {
            if (it->try_depth < depth) continue;
            bool ok = true;
            call_capi("pyc_rt_pop_handled", {it->prev}, loc, &ok);
            (void)ok;
            // CPython's handler cleanup is POP_EXCEPT and
            // `e = None; del e` as ONE unit, and it runs on every way out
            // of a handler suite: normal fall-through (inline in
            // lower_try_except), return/break/continue (finish_return /
            // finish_jump, here), and an exception unwinding out (the
            // landing pad, also here). Skipping the unbind on the
            // terminator paths left `e` bound in the dead frame, which
            // shows up in traceback locals (test_print). An entry exists
            // only after the handler matched, so the name is bound
            // whenever this fires.
            if (it->name && !except_unbind_name(it->name, loc)) return false;
        }
        return true;
    }

    void drop_open_handled_exc(const SourceLoc& loc) {
        std::size_t depth = try_stack_.size();
        for (auto it = handled_stack_.rbegin(); it != handled_stack_.rend(); ++it) {
            if (it->try_depth < depth) continue;
            emit_decref(it->prev, loc);
            if (!it->held.valid()) continue;
            for (int i = 0; i < it->drops; ++i) emit_decref(it->held, loc);
        }
    }

    // NULL means nothing is being handled, not failure. call_capi would treat
    // that NULL as an error edge.
    ir::Value emit_get_handled(const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::CallCApi, {}, out, Ownership::Owned,
                       "PyErr_GetHandledException", 0, 0, loc, std::nullopt});
        return out;
    }

    // CPython's RAISE installs the handled exception as currently-raised so
    // PyErr_SetObject (inside pyc_rt_raise) records it as __context__ and
    // breaks cycles. Bare `raise` does not go through this.
    void chain_handled_as_raised(const SourceLoc& loc) {
        ir::Value h = emit_get_handled(loc);
        ir::Value nn = const_null(loc);
        ir::Value isnull = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        emit(ir::Instr{ir::Op::Is, {h, nn}, isnull, Ownership::NotAnObject,
                       "", 0, 0, loc, std::nullopt});
        std::uint32_t has_b = new_block("raise.ctx");
        std::uint32_t cont_b = new_block("raise.go");
        emit(ir::Instr{ir::Op::CondBr, {isnull}, std::nullopt,
                       Ownership::NotAnObject, "", cont_b, has_b,
                       loc, std::nullopt});
        set_block(has_b);
        bool ok = true;
        call_capi("PyErr_SetRaisedException", {h}, loc, &ok);
        (void)ok;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", cont_b, 0, loc, std::nullopt});
        set_block(cont_b);
    }
    // Loop depth when the innermost finally region was entered. A break inside
    // a try/finally must run the cleanup on its way out, which the dispatch
    // does not yet carry; a break in a loop STARTED inside the try is a plain
    // branch and stays supported.
    std::size_t fin_loop_depth_ = 0;

    // A machine integer operand. §4's param_kinds marks these 'i', so codegen
    // widens them to the C parameter's width instead of passing a pointer.
    ir::Value int_const(std::int64_t v, const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        emit(ir::Instr{ir::Op::IntConst, {}, out, Ownership::NotAnObject,
                       std::to_string(v), 0, 0, loc, std::nullopt});
        return out;
    }

    ir::Value const_null(const SourceLoc& loc) {
        ir::Value v = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::ConstNull, {}, v, Ownership::AlwaysNull, "",
                       0, 0, loc, std::nullopt});
        return v;
    }

    bool raise_bad_except_type(const SourceLoc& loc) {
        bool ok = true;
        ir::Value te = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::LoadGlobal, {}, te, Ownership::Owned, "TypeError",
                       0, 0, loc, make_landing_pad(loc)});
        mark_owned(te);
        ir::Value msg = const_str(
            "catching classes that do not inherit from BaseException is not allowed",
            loc);
        ir::Value inst = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> args{te, msg};
        emit(ir::Instr{ir::Op::CallObject, args, inst, Ownership::Owned, "",
                       0, 0, loc, make_landing_pad(loc)});
        if (owns(te)) release(te, loc);
        if (owns(msg)) release(msg, loc);
        mark_owned(inst);
        chain_handled_as_raised(loc);
        std::uint32_t pad = make_landing_pad(loc);
        forget(inst);
        emit(ir::Instr{ir::Op::Raise, {inst}, std::nullopt,
                       Ownership::NotAnObject, "", 0, 0, loc, pad});
        return ok;
    }

    bool check_except_class(const ir::Value& x, const SourceLoc& loc,
                            std::uint32_t ok_b) {
        bool ok = true;
        ir::Value type_t = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::LoadGlobal, {}, type_t, Ownership::Owned, "type",
                       0, 0, loc, make_landing_pad(loc)});
        mark_owned(type_t);
        ir::Value is_t = call_capi("PyObject_IsInstance", {x, type_t}, loc, &ok,
                                   {type_t});
        if (!ok) return false;
        std::uint32_t sub_b = new_block("except.issubclass");
        std::uint32_t bad_b = new_block("except.badtype");
        emit(ir::Instr{ir::Op::CondBr, {is_t}, std::nullopt,
                       Ownership::NotAnObject, "", sub_b, bad_b, loc,
                       std::nullopt});
        set_block(sub_b);
        ir::Value be = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::LoadGlobal, {}, be, Ownership::Owned,
                       "BaseException", 0, 0, loc, make_landing_pad(loc)});
        mark_owned(be);
        ir::Value sub = call_capi("PyObject_IsSubclass", {x, be}, loc, &ok, {be});
        if (!ok) return false;
        emit(ir::Instr{ir::Op::CondBr, {sub}, std::nullopt,
                       Ownership::NotAnObject, "", ok_b, bad_b, loc,
                       std::nullopt});
        set_block(bad_b);
        return raise_bad_except_type(loc);
    }

    bool check_except_type(const ir::Value& ty, const SourceLoc& loc,
                           std::uint32_t ok_b) {
        auto saved = owned_;
        bool ok = true;
        ir::Value tup = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::LoadGlobal, {}, tup, Ownership::Owned, "tuple",
                       0, 0, loc, make_landing_pad(loc)});
        mark_owned(tup);
        ir::Value is_tup = call_capi("PyObject_IsInstance", {ty, tup}, loc, &ok,
                                     {tup});
        if (!ok) return false;
        std::uint32_t tup_b = new_block("except.istuple");
        std::uint32_t one_b = new_block("except.isone");
        emit(ir::Instr{ir::Op::CondBr, {is_tup}, std::nullopt,
                       Ownership::NotAnObject, "", tup_b, one_b, loc,
                       std::nullopt});
        set_block(one_b);
        if (!check_except_class(ty, loc, ok_b)) return false;
        set_block(tup_b);
        ir::Value it = call_capi("PyObject_GetIter", {ty}, loc, &ok);
        if (!ok) return false;
        mark_owned(it);
        std::uint32_t head = new_block("except.tuphead");
        std::uint32_t body = new_block("except.tupitem");
        std::uint32_t done = new_block("except.tupdone");
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", head, 0, loc, std::nullopt});
        set_block(head);
        ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::IterNext, {it}, item, Ownership::Owned, "",
                       body, done, loc, make_landing_pad(loc)});
        set_block(body);
        mark_owned(item);
        std::uint32_t item_ok = new_block("except.itemok");
        if (!check_except_class(item, loc, item_ok)) return false;
        set_block(item_ok);
        if (owns(item)) release(item, loc);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", head, 0, loc, std::nullopt});
        set_block(done);
        if (owns(it)) release(it, loc);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", ok_b, 0, loc, std::nullopt});
        owned_ = saved;
        return true;
    }

    bool lower_try(const Try& n) {
        if (n.finalbody.empty()) return lower_try_except(n, false);
        return lower_try_finally(n, false);
    }

    bool lower_trystar(const TryStar& n) {
        Try t{n.body, n.handlers, n.orelse, n.finalbody, n.loc};
        if (n.finalbody.empty()) return lower_try_except(t, true);
        return lower_try_finally(t, true);
    }

    // try/finally, with ONE copy of the cleanup.
    //
    // The earlier attempt duplicated the finally body at each exit. That is
    // unsound: the landing-pad model snapshots the live set when a pad is
    // created, so under nesting the two copies' pads become cross-reachable
    // and a pad decrefs a value defined only in the other copy.
    //
    // Instead every exit converges on one block, carrying WHY it left as a
    // pair of values -- pending exception, pending return -- merged by phis.
    // The cleanup runs once, then dispatches on those. Both predecessors
    // arrive with their statement temporaries already released (landing pads
    // decref owned_ before branching, and the normal path has none live), so
    // the live set at the join is the same on every edge, which is exactly
    // what the duplicated form could not guarantee.
    bool lower_try_finally(const Try& n, bool star) {
        FinallyCtx fin;
        fin.entry = new_block("finally.body");
        std::uint32_t catch_b = new_block("finally.catch");
        std::uint32_t after   = new_block("try.after");
        auto live_in = live_i64_;

        // The finally cleanup (push/snapshot of the handled exception, the
        // reraise/return/fall-through dispatch, the pop/snapshot release, and
        // the RERAISE) has no source line of its own: CPython's PUSH_EXC_INFO /
        // POP_EXCEPT / RERAISE machinery is non-traceable. Stamp all of it with
        // a line-0 location so it fires no LINE event and leaves lasti at the
        // finally body's last line (a following return then reports the finally
        // line, not the `try:` line).
        const SourceLoc book = SourceLoc{};

        // Uncaught exceptions from the guarded region land here, not in an
        // enclosing handler: the cleanup has to run first.
        try_stack_.push_back(catch_b);
        fin_stack_.push_back(&fin);
        std::size_t saved_fin_depth = fin_loop_depth_;
        fin_loop_depth_ = loops_.size();
        bool ok = true;
        if (n.handlers.empty() && n.orelse.empty()) {
            // A plain try/finally has no lower_try_except to emit the header
            // NOP, so fire the `try:` line here (CPython emits a NOP at the
            // header so it precedes the body's first line). Without it the
            // header line fires late, out of order, on the unwind path.
            emit(ir::Instr{ir::Op::SetLine, {}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, n.loc,
                           std::nullopt});
            for (const stmt& s2 : n.body) if (!lower_stmt(s2)) { ok = false; break; }
        } else {
            // try/except/finally is try/except wrapped in a finally region.
            // lower_try_except emits its own `try:` header NOP.
            Try inner{n.body, n.handlers, n.orelse, {}, n.loc};
            ok = lower_try_except(inner, star);
        }
        fin_stack_.pop_back();
        fin_loop_depth_ = saved_fin_depth;
        try_stack_.pop_back();
        if (!ok) return false;

        // Normal completion: nothing pending. Only if control can actually
        // fall out of the guarded region -- `try: return x finally: ...` ends
        // it with a terminator, and recording an edge from an already
        // terminated block produces a duplicate phi predecessor carrying a
        // different value, which LLVM rejects.
        if (!terminated()) {
            // The pending-value markers are null on the normal path; build them
            // with a line-0 location so the ConstNulls fire no LINE event.
            fin.edge((std::uint32_t)blk_, const_null(book), const_null(book),
                     const_null(book), const_null(book));
            // Normal completion into the cleanup: bookkeeping branch (no source
            // line), so it fires no LINE event and leaves lasti at the guarded
            // region's last line.
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", fin.entry, 0, book, std::nullopt});
        }

        // The unwind edge: take the exception so the cleanup runs with no
        // error set, exactly as CPython does, and carry it to the dispatch.
        set_block(catch_b);
        ir::Value exc = call_capi("PyErr_GetRaisedException", {}, n.loc, &ok);
        if (!ok) return false;
        mark_owned(exc);
        if (!handled_stack_.empty() && handled_stack_.back().held.valid()) {
            ir::Value outer = handled_stack_.back().held;
            ir::Value same = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            emit(ir::Instr{ir::Op::Is, {exc, outer}, same, Ownership::NotAnObject,
                           "", 0, 0, n.loc, std::nullopt});
            std::uint32_t drop_b = new_block("finally.reraise_dup");
            std::uint32_t keep_b = new_block("finally.owned");
            emit(ir::Instr{ir::Op::CondBr, {same}, std::nullopt, Ownership::NotAnObject,
                           "", drop_b, keep_b, n.loc, std::nullopt});
            set_block(drop_b);
            emit_decref(exc, n.loc);
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", keep_b, 0, n.loc, std::nullopt});
            set_block(keep_b);
        }
        fin.edge((std::uint32_t)blk_, exc, const_null(book),
                 const_null(book), const_null(book));
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", fin.entry, 0, book, std::nullopt});
        forget(exc);      // it lives on through the phi, not this name

        set_block(fin.entry);
        ir::Value p_exc  = emit_phi(fin.pred_exc,  fin.pred_blocks, n.loc);
        ir::Value p_ret  = emit_phi(fin.pred_ret,  fin.pred_blocks, n.loc);
        // Only when a break or continue actually reached this cleanup: the
        // body has been lowered by now, so every edge is known, and emitting
        // unused marker phis would create references nothing releases.
        ir::Value p_brk, p_cont;
        if (fin.any_jump) {
            p_brk  = emit_phi(fin.pred_brk,  fin.pred_blocks, n.loc);
            p_cont = emit_phi(fin.pred_cont, fin.pred_blocks, n.loc);
            forget(p_brk); forget(p_cont);
        }
        // The pending values must survive the cleanup, which may run arbitrary
        // code, so they are frame-owned across it rather than statement temps.
        forget(p_exc); forget(p_ret);
        frame_owned_.push_back(p_exc);
        frame_owned_.push_back(p_ret);

        // CPython PUSH_EXC_INFO before a finally that was entered by an
        // exception: the pending exception is the handled one for the
        // cleanup, so a bare `raise` re-raises it and `raise OSError` chains
        // it as __context__. On the normal path, snapshot the current handled
        // exception so a landing-pad pop is a no-op rather than clearing an
        // enclosing except.
        std::uint32_t push_b = new_block("finally.push");
        std::uint32_t snap_b = new_block("finally.snap");
        std::uint32_t none_b = new_block("finally.snapnone");
        std::uint32_t some_b = new_block("finally.snapsome");
        std::uint32_t body_b = new_block("finally.run");
        // PUSH_EXC_INFO / snapshot of the handled exception for the cleanup:
        // non-traceable bookkeeping, so a line-0 location (see `book`).
        {
            ir::Value nn = const_null(book);
            ir::Value isnull = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            emit(ir::Instr{ir::Op::Is, {p_exc, nn}, isnull, Ownership::NotAnObject,
                           "", 0, 0, book, std::nullopt});
            emit(ir::Instr{ir::Op::CondBr, {isnull}, std::nullopt,
                           Ownership::NotAnObject, "", snap_b, push_b,
                           book, std::nullopt});
        }
        set_block(push_b);
        ir::Value pushed_prev = call_capi("pyc_rt_push_handled", {p_exc}, book, &ok);
        if (!ok) return false;
        mark_owned(pushed_prev); forget(pushed_prev);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", body_b, 0, book, std::nullopt});
        set_block(snap_b);
        ir::Value snapped = emit_get_handled(book);
        {
            ir::Value nn = const_null(book);
            ir::Value isnull = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            emit(ir::Instr{ir::Op::Is, {snapped, nn}, isnull, Ownership::NotAnObject,
                           "", 0, 0, book, std::nullopt});
            emit(ir::Instr{ir::Op::CondBr, {isnull}, std::nullopt,
                           Ownership::NotAnObject, "", none_b, some_b,
                           book, std::nullopt});
        }
        set_block(none_b);
        ir::Value none_prev = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::ConstNone, {}, none_prev, Ownership::Owned, "",
                       0, 0, book, std::nullopt});
        forget(none_prev);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", body_b, 0, book, std::nullopt});
        set_block(some_b);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", body_b, 0, book, std::nullopt});
        set_block(body_b);
        ir::Value prev_h = emit_phi({pushed_prev, none_prev, snapped},
                                    {push_b, none_b, some_b}, book);
        forget(prev_h);
        frame_owned_.push_back(prev_h);
        handled_stack_.push_back({prev_h, try_stack_.size(), p_exc, 2});

        // The finally body's own statements own the line events (CPython has
        // no line for the `finally:` header). The bookkeeping around it --
        // reloading int locals before it, and popping the handled exception /
        // dropping the snapshot after it -- uses the line-0 `book` location
        // (see top of this function).
        reload_live_i64_from_slots(live_in, book);
        for (const stmt& s2 : n.finalbody) if (!lower_stmt(s2)) return false;
        handled_stack_.pop_back();
        frame_owned_.pop_back();
        if (!terminated()) {
            call_capi("pyc_rt_pop_handled", {prev_h}, book, &ok);
            if (!ok) return false;
            emit_decref(prev_h, book);
        }
        frame_owned_.pop_back();
        frame_owned_.pop_back();

        // Dispatch. Exception first: CPython re-raises after the cleanup
        // unless the cleanup itself left by another route.
        std::uint32_t exc_b  = new_block("finally.reraise");
        std::uint32_t noexc_b = new_block("finally.noexc");
        std::uint32_t ret_b  = new_block("finally.return");
        // Control-flow dispatch (was the cleanup a reraise / a return / a
        // fall-through?). CPython's POP_EXCEPT-and-check machinery has no
        // source line, so test the phis with a line-0 location: no LINE event,
        // and lasti stays at the finally body's last line.
        {
            ir::Value nn = const_null(book);
            ir::Value isnull = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            emit(ir::Instr{ir::Op::Is, {p_exc, nn}, isnull, Ownership::NotAnObject,
                           "", 0, 0, book, std::nullopt});
            emit(ir::Instr{ir::Op::CondBr, {isnull}, std::nullopt,
                           Ownership::NotAnObject, "", noexc_b, exc_b,
                           book, std::nullopt});
        }

        set_block(exc_b);
        // SetRaisedException STEALS, so p_exc must not be released after it.
        mark_owned(p_exc);
        // Reraise after the cleanup: CPython's RERAISE is non-traceable, so it
        // fires no LINE event and does not move lasti. Use a line-0 location
        // (and a line-0 pad, whose internal bookkeeping would otherwise re-fire
        // the `try:` line) -- otherwise the unwind re-fires the `try:` line out
        // of order, after the finally body.
        call_capi("PyErr_SetRaisedException", {p_exc}, book, &ok);
        if (!ok) return false;
        forget(p_exc);
        {
            // The pending exception was annotated where it was detected;
            // the cleanup ran and now the unwind continues. No new entry.
            std::uint32_t pad = make_landing_pad(book, /*add_tb=*/false);
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", pad, 0, book, std::nullopt});
        }

        set_block(noexc_b);
        {
            ir::Value nn = const_null(book);
            ir::Value isnull = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            emit(ir::Instr{ir::Op::Is, {p_ret, nn}, isnull, Ownership::NotAnObject,
                           "", 0, 0, book, std::nullopt});
            emit(ir::Instr{ir::Op::CondBr, {isnull}, std::nullopt,
                           Ownership::NotAnObject, "", after, ret_b,
                           book, std::nullopt});
        }

        set_block(ret_b);
        mark_owned(p_ret);
        // Return after the cleanup: the line is the finally body's last line
        // (lasti is already there), so complete the return with a line-0
        // location -- finish_return's Return would otherwise re-stamp the
        // `try:` line and the return event would report it.
        if (!finish_return(p_ret, book)) return false;

        // break and continue, in that order, after return. Emitted only when
        // one actually reached this cleanup: otherwise the dispatch would
        // branch to a loop that does not exist, and the shared exit path
        // reported "break outside a loop" for a try/finally containing no
        // break at all.
        set_block(after);
        // Fall-through continuation: bookkeeping only (see `book`); the next
        // real statement sets its own line.
        reload_live_i64_from_slots(live_in, book);
        if (!fin.any_jump) return true;

        // Both tests are computed BEFORE the markers are released: the
        // comparison only inspects the pointer, but reading a pointer whose
        // reference has already been dropped is the kind of detail that is
        // true until it isn't.
        // Break/continue dispatch after the cleanup: non-traceable bookkeeping
        // (see `book`); the loop's continuation sets the line.
        ir::Value nb = const_null(book), nc = const_null(book);
        ir::Value is_brk = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        emit(ir::Instr{ir::Op::Is, {p_brk, nb}, is_brk, Ownership::NotAnObject,
                       "", 0, 0, book, std::nullopt});
        ir::Value is_cont = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        emit(ir::Instr{ir::Op::Is, {p_cont, nc}, is_cont, Ownership::NotAnObject,
                       "", 0, 0, book, std::nullopt});
        // At most one marker is non-null; Py_DecRef is Py_XDECREF, so
        // releasing both unconditionally is correct on every path.
        mark_owned(p_brk); mark_owned(p_cont);
        release(p_brk, book); release(p_cont, book);

        std::uint32_t brk_b = new_block("finally.break");
        std::uint32_t nobrk_b = new_block("finally.nobreak");
        emit(ir::Instr{ir::Op::CondBr, {is_brk}, std::nullopt,
                       Ownership::NotAnObject, "", nobrk_b, brk_b,
                       book, std::nullopt});
        set_block(brk_b);
        if (!finish_jump(true, book)) return false;

        set_block(nobrk_b);
        std::uint32_t cont_b = new_block("finally.continue");
        std::uint32_t done_b = new_block("finally.done");
        emit(ir::Instr{ir::Op::CondBr, {is_cont}, std::nullopt,
                       Ownership::NotAnObject, "", done_b, cont_b,
                       book, std::nullopt});
        set_block(cont_b);
        if (!finish_jump(false, book)) return false;

        set_block(done_b);
        return true;
    }

    // break/continue, honouring any enclosing finally the same way a return
    // does: hand the pending jump to the nearest cleanup instead of branching
    // straight out, so it still runs.
    bool finish_jump(bool is_break, const SourceLoc& loc) {
        {
            bool gok = true;
            call_capi("pyc_rt_gil_acquire", {}, loc, &gok);
            if (!gok) return false;
        }
        if (!pop_open_handlers(loc)) return false;
        drop_open_handled_exc(loc);
        if (!fin_stack_.empty() && loops_.size() <= fin_loop_depth_) {
            FinallyCtx* f = fin_stack_.back();
            f->any_jump = true;
            ir::Value mark = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstNone, {}, mark, Ownership::Owned, "",
                           0, 0, loc, std::nullopt});
            forget(mark);
            f->edge((std::uint32_t)blk_, const_null(loc), const_null(loc),
                    is_break ? mark : const_null(loc),
                    is_break ? const_null(loc) : mark);
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", f->entry, 0, loc, std::nullopt});
            return true;
        }
        if (loops_.empty())
            return err(is_break ? "break outside a loop" : "continue outside a loop",
                       is_break ? "break" : "continue", loc);
        if (!is_break && loops_.back().boxed_head)
            add_i64_phi_incoming(loops_.back().head, (std::uint32_t)blk_);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject, "",
                       is_break ? loops_.back().done : loops_.back().head,
                       0, loc, std::nullopt});
        return true;
    }

    // Complete a return, honouring any enclosing finally: the value is handed
    // to the nearest pending cleanup rather than returned directly, so every
    // cleanup between here and the function boundary still runs.
    bool finish_return(const ir::Value& v, const SourceLoc& loc) {
        {
            bool gok = true;
            call_capi("pyc_rt_gil_acquire", {}, loc, &gok);
            if (!gok) return false;
        }
        if (!pop_open_handlers(loc)) return false;
        drop_open_handled_exc(loc);
        // The returned reference is handed on, so it must NOT be released --
        // but every other live temporary must be, or an early return leaks
        // exactly what a landing pad would have freed.
        for (auto it = owned_.rbegin(); it != owned_.rend(); ++it)
            if (it->id != v.id) emit_decref(*it, loc);
        if (!fin_stack_.empty()) {
            FinallyCtx* f = fin_stack_.back();
            f->edge((std::uint32_t)blk_, const_null(loc), v,
                    const_null(loc), const_null(loc));
            forget(v);
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", f->entry, 0, loc, std::nullopt});
            return true;
        }
        emit(ir::Instr{ir::Op::Return, {v}, std::nullopt, Ownership::NotAnObject,
                       "", 0, 0, loc, std::nullopt});
        forget(v);
        return true;
    }

    bool lower_try_except(const Try& n, bool star) {
        if (n.handlers.empty()) return unsupported("try without except", n.loc);

        std::uint32_t dispatch = new_block("except.dispatch");
        std::uint32_t after    = new_block("try.after");
        auto live_in = live_i64_;

        // Bookkeeping branches (the else path's branch into the continuation,
        // the handler lookup, and the handler-exit pop/unbind/release) have no
        // source line of their own: a line-0 location fires no LINE event and
        // leaves lasti where the real code left it. See the dispatch note.
        const SourceLoc book = SourceLoc{};

        try_stack_.push_back(dispatch);
        // CPython emits a NOP at the `try:` header (dis: a bare line before
        // the body) so the header line fires its LINE event in order, before
        // the body runs. Without it the header line fired late (after the
        // body's first line), out of order.
        emit(ir::Instr{ir::Op::SetLine, {}, std::nullopt,
                       Ownership::NotAnObject, "", 0, 0, n.loc, std::nullopt});
        bool ok = true;
        for (const stmt& s2 : n.body) if (!lower_stmt(s2)) { ok = false; break; }
        try_stack_.pop_back();
        if (!ok) return false;

        // `else` runs only when the body completed without raising. The branch
        // into the continuation after the else is bookkeeping (no source line).
        for (const stmt& s2 : n.orelse) if (!lower_stmt(s2)) return false;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", after, 0, book, std::nullopt});

        set_block(dispatch);
        // The handler lookup (PUSH_EXC_INFO -> CHECK_EXC_MATCH -> dispatch) is
        // non-traceable in CPython: it runs on the exception path with no line
        // event, and the line stays where the raise left it until the handler
        // BODY's first statement. Lower the match logic and the handler-exit
        // (pop/unbind/branch) quietly, and only the handler body itself loud --
        // otherwise every unwind re-fires the `try:` line and the implicit
        // return reports the `try:` line instead of the last body line.
        bool saved_quiet = quiet_locs_;
        quiet_locs_ = true;
        // (The handler-exit bookkeeping uses the line-0 `book` location defined
        // at the top of this function: no LINE event, lasti kept at the handler
        // body's last line so the implicit return reports it, not the `try:`
        // line.)
        ir::Value exc = call_capi("PyErr_GetRaisedException", {}, n.loc, &ok);
        if (!ok) return false;
        mark_owned(exc); forget(exc);
        frame_owned_.push_back(exc);
        if (!star) frame_owned_.push_back(exc);
        if (!star && !handled_stack_.empty() && handled_stack_.back().held.valid()) {
            ir::Value outer = handled_stack_.back().held;
            ir::Value same = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            emit(ir::Instr{ir::Op::Is, {exc, outer}, same, Ownership::NotAnObject,
                           "", 0, 0, n.loc, std::nullopt});
            std::uint32_t drop_b = new_block("except.reraise_dup");
            std::uint32_t keep_b = new_block("except.owned");
            emit(ir::Instr{ir::Op::CondBr, {same}, std::nullopt, Ownership::NotAnObject,
                           "", drop_b, keep_b, n.loc, std::nullopt});
            set_block(drop_b);
            emit_decref(exc, n.loc);
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", keep_b, 0, n.loc, std::nullopt});
            set_block(keep_b);
        }
        ir::Value prev_handled = call_capi("pyc_rt_push_handled", {exc}, n.loc, &ok);
        if (!ok) return false;
        mark_owned(prev_handled); forget(prev_handled);
        frame_owned_.push_back(prev_handled);

        ir::Value remaining = exc;
        ir::Value contribs{};
        if (star) {
            contribs = call_capi_imm("PyList_New", {}, 0, 0, n.loc, &ok);
            if (!ok) return false;
            mark_owned(contribs);
            handled_stack_.push_back({prev_handled, try_stack_.size()});
        }
        for (const excepthandler& h : n.handlers) {
            const ExceptHandler& eh = std::get<ExceptHandler>(h.v);
            std::uint32_t body_b = new_block("except.body");
            std::uint32_t next_b = new_block("except.next");
            ir::Value bound = exc;
            ir::Value rest;
            // CPython fires the `except:` line when it evaluates the clause's
            // type and checks the match (LOAD_GLOBAL + CHECK_EXC_MATCH are on
            // the except line), for EVERY handler it inspects -- whether or not
            // it ultimately matches. So fire it here, at the start of each
            // handler's dispatch, not only in a matching handler's body. The
            // match logic below then runs on the except line (loud), so lasti
            // stays there until the body's first statement or the next handler.
            quiet_locs_ = false;
            emit(ir::Instr{ir::Op::SetLine, {}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, eh.loc,
                           std::nullopt});
            if (star) {
                if (!eh.type) return unsupported("bare except*", n.loc);
                ir::Value ty = lower_expr(**eh.type, &ok);
                if (!ok) return false;
                ir::Value pair = call_capi("pyc_rt_except_star_split",
                                           {remaining, ty}, eh.loc, &ok, {ty});
                if (!ok) return false;
                mark_owned(pair);
                ir::Value i0 = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::ConstInt, {}, i0, Ownership::Owned, "0",
                               0, 0, eh.loc, std::nullopt});
                mark_owned(i0);
                ir::Value i1 = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::ConstInt, {}, i1, Ownership::Owned, "1",
                               0, 0, eh.loc, std::nullopt});
                mark_owned(i1);
                bound = call_capi("PyObject_GetItem", {pair, i0}, eh.loc, &ok, {i0});
                if (!ok) return false;
                mark_owned(bound);
                rest = call_capi("PyObject_GetItem", {pair, i1}, eh.loc, &ok, {i1});
                if (!ok) return false;
                mark_owned(rest);
                if (owns(pair)) release(pair, eh.loc);
                // Pads after the try must not decref these: they are defined
                // only on the exception path. Manual decref on each arm.
                forget(bound); forget(rest);
                ir::Value nn = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::ConstNone, {}, nn, Ownership::Owned, "",
                               0, 0, eh.loc, std::nullopt});
                mark_owned(nn);
                ir::Value isnone = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
                emit(ir::Instr{ir::Op::Is, {bound, nn}, isnone, Ownership::NotAnObject,
                               "", 0, 0, eh.loc, std::nullopt});
                release(nn, eh.loc);
                std::uint32_t nomatch_b = new_block("exceptstar.nomatch");
                emit(ir::Instr{ir::Op::CondBr, {isnone}, std::nullopt,
                               Ownership::NotAnObject, "", nomatch_b, body_b,
                               eh.loc, std::nullopt});
                set_block(nomatch_b);
                emit_decref(bound, eh.loc);
                if (remaining.id != exc.id) emit_decref(remaining, eh.loc);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", next_b, 0, eh.loc, std::nullopt});
            } else if (eh.type) {
                ir::Value ty = lower_expr(**eh.type, &ok);
                if (!ok) return false;
                std::uint32_t type_ok = new_block("except.typeok");
                if (!check_except_type(ty, eh.loc, type_ok)) return false;
                set_block(type_ok);
                ir::Value m = call_capi("PyErr_GivenExceptionMatches", {exc, ty},
                                        eh.loc, &ok, {ty});
                if (!ok) return false;
                emit(ir::Instr{ir::Op::CondBr, {m}, std::nullopt,
                               Ownership::NotAnObject, "", body_b, next_b,
                               eh.loc, std::nullopt});
            } else {
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", body_b, 0, eh.loc, std::nullopt});
            }
            set_block(body_b);
            // The except line was already fired at the start of this handler's
            // dispatch (CPython fires it while evaluating the clause). The body
            // entry bookkeeping (i64 reload, `as e` binding, set_handled) runs
            // on the except line: loud at eh.loc keeps lasti there and fires no
            // new event.
            reload_live_i64_from_slots(live_in, eh.loc);
            if (eh.name) store_name(*eh.name, bound, eh.loc);   // INCREFs; bound stays ours
            if (star) {
                call_capi("pyc_rt_set_handled", {bound}, eh.loc, &ok);
                if (!ok) return false;
                emit_decref(bound, eh.loc);
                mark_owned(rest);
            } else {
                handled_stack_.push_back(
                    {prev_handled, try_stack_.size(), exc, 2, eh.name});
            }
            std::uint32_t hcatch = 0;
            if (star) {
                hcatch = new_block("exceptstar.raised");
                try_stack_.push_back(hcatch);
            }
            // The except line was already fired at the start of this handler's
            // dispatch (CPython fires it while evaluating the clause), and the
            // body entry above ran on it. So the body is loud from here: each
            // statement fires its own line, starting with the body's first.
            for (const stmt& s2 : eh.body)
                if (!lower_stmt(s2)) {
                    if (star) try_stack_.pop_back();
                    else handled_stack_.pop_back();
                    return false;
                }
            quiet_locs_ = true;
            if (star) try_stack_.pop_back();
            else handled_stack_.pop_back();
            if (star) {
                if (!terminated()) {
                    if (!except_unbind_name(eh.name, n.loc)) return false;
                    call_capi("pyc_rt_except_star_note", {contribs}, n.loc, &ok);
                    if (!ok) return false;
                    forget(rest);
                    if (remaining.id != exc.id) emit_decref(remaining, n.loc);
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                                   "", next_b, 0, n.loc, std::nullopt});
                }
                set_block(hcatch);
                if (!except_unbind_name(eh.name, n.loc)) return false;
                call_capi("pyc_rt_except_star_note", {contribs}, n.loc, &ok);
                if (!ok) return false;
                forget(rest);
                if (remaining.id != exc.id) emit_decref(remaining, n.loc);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", next_b, 0, n.loc, std::nullopt});
            } else if (terminated()) {
                set_block(next_b);
                continue;
            } else {
                // Exit bookkeeping: no source line (see `book`). The handler
                // body already set lasti to its last line; keep it.
                call_capi("pyc_rt_pop_handled", {prev_handled}, book, &ok);
                if (!ok) return false;
                if (!except_unbind_name(eh.name, book)) return false;
                emit_decref(prev_handled, book);
                emit_decref(exc, book);
                emit_decref(exc, book);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", after, 0, book, std::nullopt});
            }
            set_block(next_b);
            if (star) remaining = rest;
        }

        // No handler matched: the exception propagates. This is bookkeeping
        // (pop the handled state, release, re-raise) with no source line of its
        // own, so it must not fire a LINE event. The dispatch's SetLine left
        // quiet_locs_ false, so re-quiet here.
        quiet_locs_ = true;
        if (star) handled_stack_.pop_back();
        call_capi("pyc_rt_pop_handled", {prev_handled}, n.loc, &ok);
        if (!ok) return false;
        frame_owned_.pop_back();
        emit_decref(prev_handled, n.loc);
        frame_owned_.pop_back();
        if (!star) frame_owned_.pop_back();
        if (star) {
            ir::Value result = call_capi("pyc_rt_except_star_finish",
                                         {exc, contribs, remaining}, n.loc, &ok,
                                         {contribs});
            if (!ok) return false;
            mark_owned(result);
            if (remaining.id != exc.id) emit_decref(remaining, n.loc);
            emit_decref(exc, n.loc);
            ir::Value nn = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstNone, {}, nn, Ownership::Owned, "",
                           0, 0, n.loc, std::nullopt});
            mark_owned(nn);
            ir::Value isnone = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            emit(ir::Instr{ir::Op::Is, {result, nn}, isnone, Ownership::NotAnObject,
                           "", 0, 0, n.loc, std::nullopt});
            release(nn, n.loc);
            std::uint32_t reraise_b = new_block("exceptstar.reraise");
            std::uint32_t done_b = new_block("exceptstar.done");
            emit(ir::Instr{ir::Op::CondBr, {isnone}, std::nullopt,
                           Ownership::NotAnObject, "", done_b, reraise_b,
                           n.loc, std::nullopt});
            set_block(done_b);
            emit_decref(result, n.loc);
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", after, 0, n.loc, std::nullopt});
            set_block(reraise_b);
            call_capi("PyErr_SetRaisedException", {result}, n.loc, &ok);
            if (!ok) return false;
            forget(result);
        } else {
            call_capi("PyErr_SetRaisedException", {exc}, n.loc, &ok);
            if (!ok) return false;
            forget(exc);
        }
        const ExceptHandler& last_h =
            std::get<ExceptHandler>(n.handlers.back().v);
        // No handler matched: the exception was already annotated where it
        // was detected in this frame. CPython's handler lookup runs inside
        // exception_unwind without a second error: pass, so this pad must
        // not append another entry for the same frame.
        std::uint32_t pad = make_landing_pad(last_h.loc, /*add_tb=*/false);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", pad, 0, n.loc, std::nullopt});

        set_block(after);
        // Merge-point bookkeeping: no source line (see `book`). Reaching here
        // from a handler, lasti is the handler body's last line; from the else
        // body, the else's last line. Either way the next real statement sets
        // its own line, so do not move lasti here.
        if (owns(prev_handled)) release(prev_handled, book);
        reload_live_i64_from_slots(live_in, book);
        // The continuation after the try is ordinary code again: restore the
        // caller's quiet state so its first statement fires its line event.
        quiet_locs_ = saved_quiet;
        return true;
    }

    static bool exits_block(const stmt& s2) {
        bool e = false;
        std::visit(ov{
            [&](const Return&){ e = true; }, [&](const Break&){ e = true; },
            [&](const Continue&){ e = true; },
            [&](const Expr&){}, [&](const Assign&){}, [&](const AugAssign&){},
            [&](const AnnAssign&){}, [&](const If&){}, [&](const While&){},
            [&](const For&){}, [&](const AsyncFor&){}, [&](const With&){},
            [&](const AsyncWith&){}, [&](const Try&){}, [&](const TryStar&){},
            [&](const Match&){}, [&](const FunctionDef&){},
            [&](const AsyncFunctionDef&){}, [&](const ClassDef&){},
            [&](const Import&){}, [&](const ImportFrom&){}, [&](const Global&){},
            [&](const Nonlocal&){}, [&](const Pass&){}, [&](const Raise&){},
            [&](const Assert&){}, [&](const Delete&){}, [&](const TypeAlias&){},
        }, s2.v);
        return e;
    }

    // A leading string literal in a body is its docstring. CPython exposes it
    // as __doc__; without this the attribute reads as None on every function.
    bool set_docstring(const ir::Value& fv, const std::vector<stmt>& body,
                       const SourceLoc& loc) {
        if (body.empty()) return true;
        const Expr* e = std::get_if<Expr>(&body.front().v);
        if (!e) return true;
        const Constant* c = std::get_if<Constant>(&e->value->v);
        if (!c || !std::holds_alternative<ConstStr>(c->value.v)) return true;
        bool ok = true;
        ir::Value doc = lower_expr(*e->value, &ok);
        if (!ok) return false;
        ir::Value key = const_str("__doc__", loc);
        call_capi("PyObject_SetAttr", {fv, key, doc}, loc, &ok, {key, doc});
        return ok;
    }


    // --- structural pattern matching (PEP 634) -----------------------------
    //
    // The binding model is the part that is easy to get wrong, so it is
    // stated here and tested directly. Captures are collected into SSA
    // TEMPORARIES while the pattern is tested, and only stored to their names
    // once the WHOLE pattern has matched. The guard runs after those stores.
    // Measured against CPython, that produces the observable asymmetry:
    //
    //   pattern fails            -> captures are NOT visible afterwards
    //   pattern matches, guard fails -> captures ARE visible afterwards
    //
    // Binding as each sub-pattern succeeds would get the first of those wrong.
    struct Capture { std::string name; ir::Value value; };

    // A capture takes its OWN reference the moment it is made, rather than
    // borrowing out of the helper tuple until lower_match binds it. That is
    // what lets a pattern release its `parts` as soon as the items are
    // extracted -- and it is the only formulation that works for or-patterns,
    // where an alternative's temporaries exist solely on its own path, so no
    // shared release list at the join could name them safely.
    void capture(std::vector<Capture>& caps, const std::string& name,
                 const ir::Value& v, const SourceLoc& loc) {
        emit(ir::Instr{ir::Op::IncRef, {v}, std::nullopt,
                       Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
        caps.push_back(Capture{name, v});
    }

    bool lower_match(const Match& n) {
        bool ok = true;
        ir::Value subject = lower_expr(*n.subject, &ok);
        if (!ok) return false;
        // The subject outlives every case test, so it is frame-owned rather
        // than a statement temporary. Promoted as a MOVE, and only when it is
        // actually owned: pushing an unowned value would have a landing pad
        // decref something this frame never owned, while the normal path (which
        // tested owns()) did not -- the two disagreed.
        const bool subj_owned = owns(subject);
        if (subj_owned) { forget(subject); frame_owned_.push_back(subject); }

        std::uint32_t after = new_block("match.after");
        auto live_in = live_i64_;
        for (const match_case& c : n.cases) {
            live_i64_ = live_in;
            std::uint32_t fail = new_block("match.next");
            std::vector<Capture> caps;
            if (!lower_pattern(*c.pattern, subject, fail, caps)) {
                if (subj_owned) frame_owned_.pop_back();
                return false;
            }
            // Pattern matched: NOW the names are bound.
            for (const Capture& cap : caps) {
                // The reference was taken in capture(); store_name consumes it.
                mark_owned(cap.value);
                store_name(cap.name, cap.value, n.loc);
            }
            std::uint32_t body_b = new_block("match.body");
            if (c.guard) {
                ir::Value g = lower_predicate(**c.guard, &ok);
                if (!ok) { if (subj_owned) frame_owned_.pop_back(); return false; }
                emit(ir::Instr{ir::Op::CondBr, {g}, std::nullopt,
                               Ownership::NotAnObject, "", body_b, fail,
                               n.loc, std::nullopt});
            } else {
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", body_b, 0, n.loc, std::nullopt});
            }
            set_block(body_b);
            for (const stmt& s2 : c.body)
                if (!lower_stmt(s2)) { if (subj_owned) frame_owned_.pop_back(); return false; }
            if (!terminated())
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", after, 0, n.loc, std::nullopt});
            set_block(fail);
        }
        // No case matched: match is not exhaustive, and that is not an error.
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", after, 0, n.loc, std::nullopt});
        set_block(after);
        if (subj_owned) { frame_owned_.pop_back(); emit_decref(subject, n.loc); }
        live_i64_.clear();
        return true;
    }

    // The helpers return Py_None for "did not match", which is distinct from
    // an error: an error arrives as a null and goes to the landing pad. Shared
    // by the sequence, mapping and class patterns.
    void branch_if_no_match(const ir::Value& parts, std::uint32_t fail,
                            const char* label, const SourceLoc& loc) {
        ir::Value none = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::ConstNone, {}, none, Ownership::Owned, "",
                       0, 0, loc, std::nullopt});
        mark_owned(none);
        ir::Value isnone = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        emit(ir::Instr{ir::Op::Is, {parts, none}, isnone, Ownership::NotAnObject,
                       "", 0, 0, loc, std::nullopt});
        release(none, loc);
        std::uint32_t cont = new_block(label);
        emit(ir::Instr{ir::Op::CondBr, {isnone}, std::nullopt,
                       Ownership::NotAnObject, "", fail, cont, loc, std::nullopt});
        set_block(cont);
    }

    // Emit a test of `pat` against `subj`, branching to `fail` when it does
    // not match. Captures are appended, not stored.
    bool lower_pattern(const pattern& pat, const ir::Value& subj,
                       std::uint32_t fail, std::vector<Capture>& caps) {
        bool ok = true;
        std::visit(ov{
            [&](const MatchValue& p) {
                // Compared with ==, unlike a singleton pattern.
                ir::Value want = lower_expr(*p.value, &ok);
                if (!ok) return;
                ir::Value cmp = call_capi_imm("PyObject_RichCompare", {subj, want},
                                              2 /*Py_EQ*/, 2, p.loc, &ok, {want});
                if (!ok) return;
                mark_owned(cmp);
                ir::Value t = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
                emit(ir::Instr{ir::Op::IsTrue, {cmp}, t, Ownership::NotAnObject,
                               "PyObject_IsTrue", 0, 0, p.loc, make_landing_pad(p.loc)});
                release(cmp, p.loc);
                std::uint32_t cont = new_block("pat.cont");
                emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt,
                               Ownership::NotAnObject, "", cont, fail, p.loc, std::nullopt});
                set_block(cont);
            },
            [&](const MatchSingleton& p) {
                // None/True/False are compared by IDENTITY, not ==.
                // Only None, True and False can appear here.
                ir::Value want = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                ir::Instr mk{ir::Op::ConstNone, {}, want, Ownership::Owned, "",
                             0, 0, p.loc, std::nullopt};
                std::visit(ov{
                    [&](const ConstNone&)     { mk.op = ir::Op::ConstNone; },
                    [&](const ConstBool& v)   { mk.op = ir::Op::ConstBool;
                                                mk.text = v.value ? "True" : "False"; },
                    [&](const ConstBigInt&)   { ok = unsupported("this singleton pattern", p.loc); },
                    [&](const ConstFloat&)    { ok = unsupported("this singleton pattern", p.loc); },
                    [&](const ConstStr&)      { ok = unsupported("this singleton pattern", p.loc); },
                    [&](const ConstBytes&)    { ok = unsupported("this singleton pattern", p.loc); },
                    [&](const ConstComplex&)  { ok = unsupported("this singleton pattern", p.loc); },
                    [&](const ConstEllipsis&) { ok = unsupported("this singleton pattern", p.loc); },
                    [&](const ConstTuple&)    { ok = unsupported("this singleton pattern", p.loc); },
                    [&](const ConstFrozenSet&){ ok = unsupported("this singleton pattern", p.loc); },
                }, p.value.v);
                if (!ok) return;
                emit(std::move(mk));
                mark_owned(want);
                ir::Value t = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
                emit(ir::Instr{ir::Op::Is, {subj, want}, t, Ownership::NotAnObject,
                               "", 0, 0, p.loc, std::nullopt});
                if (owns(want)) release(want, p.loc);
                std::uint32_t cont = new_block("pat.cont");
                emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt,
                               Ownership::NotAnObject, "", cont, fail, p.loc, std::nullopt});
                set_block(cont);
            },
            [&](const MatchAs& p) {
                // `_` (no name, no pattern) matches anything and binds nothing.
                if (p.pattern && !lower_pattern(**p.pattern, subj, fail, caps)) {
                    ok = false;
                    return;
                }
                if (p.name) capture(caps, *p.name, subj, p.loc);
            },
            [&](const MatchOr& p) {
                // Alternatives must bind the same names -- CPython rejects
                // anything else at compile time, and pyc inherits that check
                // through the compile() validation in pyc_parse.
                std::uint32_t done = new_block("pat.or.done");
                std::vector<std::uint32_t> pred_blocks;
                std::vector<std::vector<Capture>> alt_caps;
                for (std::size_t i = 0; i < p.patterns.size(); ++i) {
                    bool last = (i + 1 == p.patterns.size());
                    std::uint32_t next = last ? fail : new_block("pat.or.next");
                    std::vector<Capture> mine;
                    if (!lower_pattern(p.patterns[i], subj, next, mine)) { ok = false; return; }
                    pred_blocks.push_back((std::uint32_t)blk_);
                    alt_caps.push_back(std::move(mine));
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                                   "", done, 0, p.loc, std::nullopt});
                    if (!last) set_block(next);
                }
                set_block(done);
                // Each alternative binds the same names but with a different
                // value, so they meet in a phi -- one per captured name.
                if (!alt_caps.empty() && !alt_caps[0].empty()) {
                    for (std::size_t k = 0; k < alt_caps[0].size(); ++k) {
                        std::vector<ir::Value> vals;
                        for (const auto& ac : alt_caps) {
                            if (k >= ac.size()) { ok = false; return; }
                            vals.push_back(ac[k].value);
                        }
                        ir::Value merged = emit_phi(vals, pred_blocks, p.loc);
                        forget(merged);
                        caps.push_back(Capture{alt_caps[0][k].name, merged});
                    }
                }
            },
            [&](const MatchSequence& p) {
                // At most one star, and it splits the pattern into a fixed
                // prefix and a fixed suffix.
                std::size_t star = p.patterns.size();
                for (std::size_t i = 0; i < p.patterns.size(); ++i)
                    if (std::holds_alternative<MatchStar>(p.patterns[i].v)) {
                        if (star != p.patterns.size()) {
                            ok = err("more than one starred name in a sequence pattern",
                                     "sequence patterns", p.loc);
                            return;
                        }
                        star = i;
                    }
                const bool has_star = star != p.patterns.size();
                std::int64_t nbefore = (std::int64_t)(has_star ? star : p.patterns.size());
                std::int64_t nafter  = (std::int64_t)(has_star ? p.patterns.size() - star - 1 : 0);

                ir::Value parts = call_capi("pyc_rt_match_sequence",
                                            {subj, int_const(nbefore, p.loc),
                                             int_const(nafter, p.loc),
                                             int_const(has_star ? 1 : 0, p.loc)},
                                            p.loc, &ok);
                if (!ok) return;
                mark_owned(parts);
                // `parts` is a NEW reference. Every exit from here -- no match,
                // a sub-pattern failing, or success -- has to drop it, or it
                // leaks on the path taken (issue #5). Failures go through a
                // cleanup block rather than straight to `fail`.
                std::uint32_t drop = new_block("pat.seq.drop");
                branch_if_no_match(parts, drop, "pat.seq", p.loc);
                // The extracted values outlive the sub-pattern tests.
                forget(parts);
                frame_owned_.push_back(parts);
                std::int64_t k = 0;
                for (std::size_t i = 0; i < p.patterns.size(); ++i) {
                    ir::Value item = call_capi_imm("PyTuple_GetItem", {parts},
                                                   k++, 1, p.loc, &ok);
                    if (!ok) return;               // borrowed: not owned here
                    const pattern* sub = &p.patterns[i];
                    if (i == star) {
                        // The star binds the collected list itself.
                        const MatchStar& st = std::get<MatchStar>(sub->v);
                        if (st.name) capture(caps, *st.name, item, p.loc);
                        continue;
                    }
                    if (!lower_pattern(*sub, item, drop, caps)) { ok = false; return; }
                }
                frame_owned_.pop_back();
                // Success: the captures took their own references in
                // capture(), so nothing borrows out of `parts` any more.
                std::uint32_t seq_ok = new_block("pat.seq.ok");
                emit_decref(parts, p.loc);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", seq_ok, 0, p.loc, std::nullopt});
                set_block(drop);
                emit_decref(parts, p.loc);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", fail, 0, p.loc, std::nullopt});
                set_block(seq_ok);
            },
            [&](const MatchMapping& p)  {
                ir::Value keys = call_capi_imm("PyTuple_New", {},
                                               (std::int64_t)p.keys.size(), 0, p.loc, &ok);
                if (!ok) return;
                mark_owned(keys);
                for (std::size_t i = 0; i < p.keys.size(); ++i) {
                    ir::Value k = lower_expr(p.keys[i], &ok);
                    if (!ok) return;
                    call_capi_imm("PyTuple_SetItem", {keys, k},
                                  (std::int64_t)i, 1, p.loc, &ok);   // steals
                    if (!ok) return;
                }
                const bool want_rest = p.rest.has_value();
                ir::Value parts = call_capi("pyc_rt_match_mapping",
                                            {subj, keys, int_const(want_rest ? 1 : 0, p.loc)},
                                            p.loc, &ok, {keys});
                if (!ok) return;
                mark_owned(parts);
                std::uint32_t drop = new_block("pat.map.drop");
                branch_if_no_match(parts, drop, "pat.map", p.loc);
                forget(parts);
                frame_owned_.push_back(parts);
                for (std::size_t i = 0; i < p.patterns.size(); ++i) {
                    ir::Value item = call_capi_imm("PyTuple_GetItem", {parts},
                                                   (std::int64_t)i, 1, p.loc, &ok);
                    if (!ok) return;
                    if (!lower_pattern(p.patterns[i], item, drop, caps)) { ok = false; return; }
                }
                if (want_rest) {
                    ir::Value rest = call_capi_imm("PyTuple_GetItem", {parts},
                                                   (std::int64_t)p.patterns.size(), 1,
                                                   p.loc, &ok);
                    if (!ok) return;
                    capture(caps, *p.rest, rest, p.loc);
                }
                frame_owned_.pop_back();
                // Same contract as the sequence pattern: captures hold their
                // own references, so `parts` is released on success, and every
                // failure exit goes through `drop` (issue #5).
                std::uint32_t map_ok = new_block("pat.map.ok");
                emit_decref(parts, p.loc);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", map_ok, 0, p.loc, std::nullopt});
                set_block(drop);
                emit_decref(parts, p.loc);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", fail, 0, p.loc, std::nullopt});
                set_block(map_ok);
            },
            [&](const MatchClass& p)    {
                ir::Value cls = lower_expr(*p.cls, &ok);
                if (!ok) return;
                ir::Value kwnames;
                if (!p.kwd_attrs.empty()) {
                    kwnames = call_capi_imm("PyTuple_New", {},
                                            (std::int64_t)p.kwd_attrs.size(), 0, p.loc, &ok);
                    if (!ok) return;
                    mark_owned(kwnames);
                    for (std::size_t i = 0; i < p.kwd_attrs.size(); ++i) {
                        ir::Value nm = const_str(p.kwd_attrs[i], p.loc);
                        call_capi_imm("PyTuple_SetItem", {kwnames, nm},
                                      (std::int64_t)i, 1, p.loc, &ok);   // steals
                        if (!ok) return;
                    }
                }
                ir::Value parts = call_capi("pyc_rt_match_class",
                                            {subj, cls,
                                             int_const((std::int64_t)p.patterns.size(), p.loc),
                                             kwnames.valid() ? kwnames : ir::Value{}},
                                            p.loc, &ok,
                                            kwnames.valid()
                                                ? std::vector<ir::Value>{cls, kwnames}
                                                : std::vector<ir::Value>{cls});
                if (!ok) return;
                mark_owned(parts);
                std::uint32_t drop = new_block("pat.cls.drop");
                branch_if_no_match(parts, drop, "pat.cls", p.loc);
                forget(parts);
                frame_owned_.push_back(parts);
                for (std::size_t i = 0; i < p.patterns.size(); ++i) {
                    ir::Value item = call_capi_imm("PyTuple_GetItem", {parts},
                                                   (std::int64_t)i, 1, p.loc, &ok);
                    if (!ok) return;
                    if (!lower_pattern(p.patterns[i], item, drop, caps)) { ok = false; return; }
                }
                for (std::size_t i = 0; i < p.kwd_patterns.size(); ++i) {
                    ir::Value item = call_capi_imm("PyTuple_GetItem", {parts},
                                                   (std::int64_t)(p.patterns.size() + i), 1,
                                                   p.loc, &ok);
                    if (!ok) return;
                    if (!lower_pattern(p.kwd_patterns[i], item, drop, caps)) { ok = false; return; }
                }
                frame_owned_.pop_back();
                // Same contract as the sequence pattern: captures hold their
                // own references, so `parts` is released on success, and every
                // failure exit goes through `drop` instead of straight to
                // `fail` (issue #5).
                std::uint32_t cls_ok = new_block("pat.cls.ok");
                emit_decref(parts, p.loc);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", cls_ok, 0, p.loc, std::nullopt});
                set_block(drop);
                emit_decref(parts, p.loc);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", fail, 0, p.loc, std::nullopt});
                set_block(cls_ok);
            },
            [&](const MatchStar& p)     {
                // Only reachable inside a sequence pattern, which handles it.
                ok = err("starred pattern outside a sequence pattern",
                         "star patterns", p.loc);
            },
        }, pat.v);
        return ok;
    }

    bool lower_classdef(const ClassDef& n) {
        bool ok = true;
        // PEP 695: type params exist before bases, so `class C[T](list[T])`
        // and `class C[T, U: T]` see T. The overlay shadows enclosing locals
        // of the same name for the rest of this statement.
        std::vector<std::pair<std::string, ir::Value>> class_tps;
        ir::Value class_tp_tuple;
        if (!n.type_params.empty()) {
            if (!emit_type_params(n.type_params, n.loc, &class_tp_tuple, &class_tps))
                return false;
        }
        // CPython evaluates the decorator expressions BEFORE the bases and
        // the class body (measured order: decorator calls, bases, body, then
        // the bottom-up application), each on its decorator's line.
        std::vector<ir::Value> dvals;
        if (!n.decorator_list.empty()) {
            bool dek = true;
            dvals = evaluate_decorators(n.decorator_list, &dek);
            if (!dek) return false;
        }
        ir::Value bases;
        bool star_base = false;
        for (const expr& b : n.bases)
            if (std::holds_alternative<Starred>(b.v)) { star_base = true; break; }
        if (star_base) {
            bases = lower_spliced(n.bases, "PyTuple", n.loc, &ok);
            if (!ok) return false;
        } else {
            bases = call_capi_imm("PyTuple_New", {},
                                  (std::int64_t)n.bases.size(), 0, n.loc, &ok);
            if (!ok) return false;
            mark_owned(bases);
            for (std::size_t i = 0; i < n.bases.size(); ++i) {
                ir::Value b = lower_expr(n.bases[i], &ok);
                if (!ok) return false;
                // PyTuple_SetItem steals, so `b` must not be released after.
                call_capi_imm("PyTuple_SetItem", {bases, b}, (std::int64_t)i, 1, n.loc, &ok);
                if (!ok) return false;
            }
        }
        ir::Value orig_bases = bases;
        {
            ir::Value expanded = call_capi("pyc_rt_expand_bases", {bases}, n.loc, &ok);
            if (!ok) return false;
            mark_owned(expanded);
            bases = expanded;
        }

        // `class C(B, metaclass=M, **kw)`. The keywords are evaluated here, in
        // the enclosing scope and after the bases, which is the order CPython
        // uses. `metaclass=` is consumed by pyc_rt_class_meta and removed, so
        // it never reaches the metaclass call or __init_subclass__; everything
        // else is forwarded to both.
        ir::Value kwds;
        if (!n.keywords.empty()) {
            kwds = call_capi("PyDict_New", {}, n.loc, &ok);
            if (!ok) return false;
            mark_owned(kwds);
            for (const keyword& k : n.keywords) {
                ir::Value v = lower_expr(*k.value, &ok);
                if (!ok) return false;
                if (!k.arg) {
                    // `**kw` in a class statement merges into the same dict.
                    call_capi("PyDict_Update", {kwds, v}, n.loc, &ok, {v});
                } else {
                    ir::Value key = const_str(*k.arg, n.loc);
                    call_capi("PyDict_SetItem", {kwds, key, v}, n.loc, &ok, {key, v});
                }
                if (!ok) return false;
            }
        } else {
            kwds = const_null(n.loc);
        }

        ir::Value clsname = const_str(n.name, n.loc);
        ir::Value meta = call_capi("pyc_rt_class_meta", {bases, kwds}, n.loc, &ok);
        if (!ok) return false;
        mark_owned(meta); forget(meta);
        frame_owned_.push_back(meta);

        // The namespace comes from the METACLASS, not from PyDict_New. That is
        // load-bearing: enum.EnumMeta.__prepare__ returns an _EnumDict that
        // records member order and rejects duplicates, and building an enum in
        // a plain dict produces a class that is wrong rather than one that
        // fails.
        ir::Value ns = call_capi("pyc_rt_class_prepare",
                                 {meta, clsname, bases, kwds}, n.loc, &ok,
                                 {clsname});
        if (!ok) return false;
        mark_owned(ns);

        // The body is lowered INLINE in the enclosing function, with stores
        // redirected into ns. A class body is not a closure: it executes once,
        // immediately, which is why it needs no separate ir::Function.
        ir::Value ccell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::CellNew, {}, ccell, Ownership::Owned, "__class__",
                       0, 0, n.loc, make_landing_pad(n.loc)});
        mark_owned(ccell); forget(ccell);
        frame_owned_.push_back(ccell);
        class_cells_.push_back(ccell);
        class_cell_used_.push_back(0);
        ir::Value dcell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::CellNew, {}, dcell, Ownership::Owned, "__classdict__",
                       0, 0, n.loc, std::nullopt});
        mark_owned(dcell);
        emit(ir::Instr{ir::Op::CellSet, {dcell, ns}, std::nullopt,
                       Ownership::NotAnObject, "", 0, 0, n.loc, std::nullopt});
        forget(dcell);
        class_dict_cells_.push_back(dcell);

        class_ns_.push_back(ns);
        class_globals_.push_back(declared_globals(n.body));
        class_nonlocals_.push_back(declared_nonlocals(n.body));
        const bool global_cls =
            !func_globals_.empty() && func_globals_.back().count(n.name);
        std::vector<std::string> saved_qual;
        if (global_cls) { saved_qual = qual_; qual_.clear(); }
        const std::string qn_str = qualname(n.name);
        qual_.push_back(n.name);
        {
            ir::Value qn = const_str(qn_str, n.loc);
            store_name("__qualname__", qn, n.loc);
        }
        forget(ns); forget(bases);
        frame_owned_.push_back(ns);
        frame_owned_.push_back(bases);
        if (!n.keywords.empty()) { forget(kwds); frame_owned_.push_back(kwds); }
        auto saved_locals = locals_;
        locals_.clear();                  // names in a class body are not fast locals
        if (!n.type_params.empty()) {
            for (auto& [nm, tv] : class_tps)
                store_name_keep(nm, tv, n.loc);
        }
        {
            ir::Value ln = call_capi_imm("PyLong_FromLong", {},
                                         (std::int64_t)n.loc.line, 0, n.loc, &ok);
            if (!ok) return false;
            mark_owned(ln);
            store_name("__firstlineno__", ln, n.loc);
        }
        // A class body is not a call, so C1a's function trampoline never runs.
        // Push a frame whose f_locals is the namespace; locals() then sees
        // `y` rather than the enclosing module. The capsule destructor pops
        // it, so a landing pad that decrefs the guard unwinds the frame.
        ir::Value guard = call_capi("pyc_rt_push_frame", {clsname, ns}, n.loc, &ok);
        if (!ok) { class_ns_.pop_back(); class_globals_.pop_back();
                   class_nonlocals_.pop_back(); qual_.pop_back();
                   class_cells_.pop_back(); class_cell_used_.pop_back();
                   class_dict_cells_.pop_back(); return false; }
        mark_owned(guard);
        forget(guard);
        std::uint32_t cls_unwind = new_block("class.unwind");
        std::uint32_t cls_after  = new_block("class.after");
        try_stack_.push_back(cls_unwind);
        // Emitted while class_ns_ names this body's namespace, which is what
        // __annotate__ captures, and before the body so the timing matches the
        // module case.
        AnnItems cann;
        collect_annotations(n.body, cann);
        if (!emit_annotate(cann, n.loc)) { try_stack_.pop_back(); class_ns_.pop_back();
                                           class_globals_.pop_back();
                                           class_nonlocals_.pop_back();
                                           qual_.pop_back(); class_cells_.pop_back();
                                           class_cell_used_.pop_back();
                                           class_dict_cells_.pop_back();
                                           return false; }
        if (!n.body.empty()) {
            const Expr* e = std::get_if<Expr>(&n.body.front().v);
            if (e) {
                const Constant* c = std::get_if<Constant>(&e->value->v);
                if (c && std::holds_alternative<ConstStr>(c->value.v)) {
                    ir::Value doc = lower_expr(*e->value, &ok);
                    if (!ok) return false;
                    store_name("__doc__", doc, e->loc);
                }
            }
        }
        for (const stmt& s2 : n.body)
            if (!lower_stmt(s2)) { try_stack_.pop_back(); class_ns_.pop_back();
                                   class_globals_.pop_back();
                                   class_nonlocals_.pop_back();
                                   qual_.pop_back(); class_cells_.pop_back();
                                   class_cell_used_.pop_back();
                                   class_dict_cells_.pop_back();
                                   return false; }
        try_stack_.pop_back();
        for (auto& [nm, tv] : class_tps) {
            ir::Value key = const_str(nm, n.loc);
            call_capi("pyc_rt_del_if_same", {ns, key, tv}, n.loc, &ok, {key});
            if (!ok) return false;
        }
        bool need_classcell = !class_cell_used_.empty() && class_cell_used_.back();
        if (need_classcell) store_name_keep("__classcell__", ccell, n.loc);
        {
            std::vector<std::string> sattrs;
            collect_static_attrs(n.body, sattrs);
            ir::Value tup = call_capi_imm("PyTuple_New", {},
                                          (std::int64_t)sattrs.size(), 0, n.loc, &ok);
            if (!ok) return false;
            mark_owned(tup);
            for (std::size_t i = 0; i < sattrs.size(); ++i) {
                ir::Value s = const_str(sattrs[i], n.loc);
                call_capi_imm("PyTuple_SetItem", {tup, s}, (std::int64_t)i, 1, n.loc, &ok);
                if (!ok) return false;
            }
            store_name("__static_attributes__", tup, n.loc);
        }
        locals_ = saved_locals;
        class_ns_.pop_back();
        class_globals_.pop_back();
        class_nonlocals_.pop_back();
        qual_.pop_back();
        if (global_cls) qual_ = std::move(saved_qual);
        class_cells_.pop_back();
        class_cell_used_.pop_back();
        class_dict_cells_.pop_back();
        if (!terminated()) {
            emit_decref(dcell, n.loc);
            emit_decref(guard, n.loc);
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", cls_after, 0, n.loc, std::nullopt});
        }
        set_block(cls_unwind);
        emit_decref(dcell, n.loc);
        emit_decref(guard, n.loc);
        {
            std::uint32_t pad = make_landing_pad(n.loc);
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", pad, 0, n.loc, std::nullopt});
        }
        set_block(cls_after);
        // frame_owned_ is a stack and landing pads snapshot it, so every pop
        // must mirror its push in LIFO order. Pushed here, in order:
        // meta, ccell, ns, bases, and kwds when there are any.
        if (!n.keywords.empty()) frame_owned_.pop_back();   // kwds
        frame_owned_.pop_back();                            // bases
        frame_owned_.pop_back();                            // ns

        if (class_tp_tuple.valid()) {
            ir::Value new_orig = call_capi("pyc_rt_pep695_orig_bases",
                                           {orig_bases, class_tp_tuple}, n.loc, &ok);
            if (!ok) return false;
            mark_owned(new_orig);
            if (owns(orig_bases)) release(orig_bases, n.loc);
            orig_bases = new_orig;
            ir::Value new_bases = call_capi("pyc_rt_expand_bases", {orig_bases},
                                            n.loc, &ok);
            if (!ok) return false;
            mark_owned(new_bases);
            emit_decref(bases, n.loc);
            bases = new_bases;
        }

        call_capi("pyc_rt_set_orig_bases", {ns, orig_bases, bases}, n.loc, &ok,
                 {orig_bases});
        if (!ok) return false;
        ir::Value cls = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::BuildClass, {bases, ns, meta, kwds}, cls,
                       Ownership::Owned, n.name, 0, 0, n.loc,
                       make_landing_pad(n.loc)});
        mark_owned(cls);
        if (!n.keywords.empty()) emit_decref(kwds, n.loc);
        release(bases, n.loc);
        emit_decref(ns, n.loc);
        // type.__new__ fills the cell from ns['__classcell__']. Filling it
        // here skipped that, so metaclasses that drop or swap the cell never
        // raised, and ns never contained __classcell__.
        if (need_classcell) {
            ir::Value nm = const_str(n.name, n.loc);
            call_capi("pyc_rt_check_classcell", {ccell, cls, nm}, n.loc, &ok, {nm});
            if (!ok) return false;
        }
        if (class_tp_tuple.valid()) {
            ir::Value key = const_str("__type_params__", n.loc);
            call_capi("PyObject_SetAttr", {cls, key, class_tp_tuple}, n.loc, &ok, {key});
            if (!ok) return false;
            if (owns(class_tp_tuple)) release(class_tp_tuple, n.loc);
            for (auto& [nm, tv] : class_tps)
                if (owns(tv)) release(tv, n.loc);
            type_param_env_.pop_back();
        }
        frame_owned_.pop_back();                            // ccell
        emit_decref(ccell, n.loc);
        frame_owned_.pop_back();                            // meta
        emit_decref(meta, n.loc);
        cls = apply_decorators(n.decorator_list, dvals, cls, n.loc, &ok);
        if (!ok) return false;
        store_name(n.name, cls, n.loc);
        return true;
    }

    bool lower_import(const Import& n) {
        for (const alias& a : n.names) {
            if (a.asname) {
                // `import a.b as c` binds the LEAF module.
                ir::Value m = emit_import(a.name, false, n.loc);
                store_name(*a.asname, m, n.loc);
            } else {
                // `import a.b` binds the TOP-LEVEL package `a`, not `a.b` --
                // getting this backwards silently binds the wrong object.
                ir::Value m = emit_import(a.name, true, n.loc);
                std::string bind = a.name.substr(0, a.name.find('.'));
                store_name(bind, m, n.loc);
            }
        }
        return true;
    }

    bool lower_import_from(const ImportFrom& n) {
        const std::int64_t level = n.level ? *n.level : 0;
        for (const alias& a : n.names)
            if (a.name == "*") {
                bool wok = true;
                std::string m2 = n.module ? *n.module : std::string();
                if (m2.empty() && level == 0)
                    return unsupported("wildcard import without a module", n.loc);
                ir::Value modname = const_str(m2, n.loc);
                ir::Value names = const_str("*", n.loc);
                ir::Value mod = call_capi("pyc_rt_import_from",
                    {modname, names, int_const(level, n.loc)}, n.loc, &wok,
                    {modname, names});
                if (!wok) return false;
                mark_owned(mod);
                call_capi("pyc_rt_import_star", {mod}, n.loc, &wok, {mod});
                return wok;
            }
        std::string mod = n.module ? *n.module : std::string();
        if (mod.empty() && level == 0)
            return unsupported("import from an unnamed module", n.loc);

        bool ok = true;
        // Import WITH a fromlist. `import X` then getattr is not the same
        // thing: the fromlist is what makes the import machinery load X.Y when
        // Y is a submodule and bind it on X. Without it `from test import
        // support` raised AttributeError, which is how 113 Lib/test files died.
        std::string csv;
        for (const alias& a : n.names) {
            if (!csv.empty()) csv += ",";
            csv += a.name;
        }
        ir::Value modname = const_str(mod, n.loc);
        ir::Value names = const_str(csv, n.loc);
        ir::Value m = call_capi("pyc_rt_import_from",
                                {modname, names, int_const(level, n.loc)},
                                n.loc, &ok, {modname, names});
        if (!ok) return false;
        mark_owned(m);
        for (const alias& a : n.names) {
            ir::Value key = const_str(a.name, n.loc);
            // getattr with CPython's sys.modules fallback, not a bare getattr.
            ir::Value v = call_capi("pyc_rt_import_attr", {m, key}, n.loc, &ok, {key});
            if (!ok) return false;
            mark_owned(v);
            store_name(a.asname ? *a.asname : a.name, v, n.loc);
        }
        if (owns(m)) release(m, n.loc);
        return true;
    }

    bool is_native_range_for(const For& n) const {
        if (force_boxed_ints_) return false;
        const Name* t = n.target ? std::get_if<Name>(&n.target->v) : nullptr;
        if (!t || !int_locals_.count(t->id) || !class_ns_.empty())
            return false;
        if (locals_.find(t->id) == locals_.end()) return false;
        const Call* c = n.iter ? std::get_if<Call>(&n.iter->v) : nullptr;
        if (!c || c->args.empty() || c->args.size() > 3 || !c->keywords.empty())
            return false;
        const Name* f = std::get_if<Name>(&c->func->v);
        if (!f || f->id != "range") return false;
        for (const expr& a : c->args)
            if (std::holds_alternative<Starred>(a.v)) return false;
        return true;
    }

    // Guarded native `for i in range(...)`. The analysis types the target on
    // syntax alone; whether `range` is the builtin is decided here at run
    // time. Rebuild/UNBOXING.md: unguarded lowering of this is a silent
    // wrong answer.
    bool lower_for_range(const For& n) {
        const Call& c = std::get<Call>(n.iter->v);
        bool ok = true;
        ir::Value fn = lower_expr(*c.func, &ok);
        if (!ok) return false;
        std::vector<ir::Value> args{fn};
        for (const expr& a : c.args) {
            ir::Value v = lower_expr(a, &ok);
            if (!ok) return false;
            args.push_back(v);
        }
        std::uint32_t rid = range_n_++;
        ir::Value g = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        ir::Instr rg{ir::Op::RangeGuard, args, g, Ownership::NotAnObject,
                     "", rid, 0, c.loc, std::nullopt};
        rg.has_imm = true;
        rg.imm = (std::int64_t)c.args.size();
        emit(std::move(rg));

        std::uint32_t native_e = new_block("range.native");
        std::uint32_t boxed_e = new_block("range.boxed");
        std::uint32_t join = new_block("range.join");
        emit(ir::Instr{ir::Op::CondBr, {g}, std::nullopt, Ownership::NotAnObject,
                       "", native_e, boxed_e, c.loc, std::nullopt});

        set_block(native_e);
        for (const ir::Value& a : args) if (owns(a)) emit_decref(a, c.loc);
        ir::Value it_n = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::ConstNull, {}, it_n, Ownership::AlwaysNull, "",
                       0, 0, c.loc, std::nullopt});
        ir::Value stop_n = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        ir::Instr rb{ir::Op::RangeBound, {}, stop_n, Ownership::NotAnObject,
                     "e", 0, 0, c.loc, std::nullopt};
        rb.has_imm = true;
        rb.imm = (std::int64_t)rid;
        emit(std::move(rb));
        ir::Value start_n = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        ir::Instr rbi{ir::Op::RangeBound, {}, start_n, Ownership::NotAnObject,
                      "i", 0, 0, c.loc, std::nullopt};
        rbi.has_imm = true;
        rbi.imm = (std::int64_t)rid;
        emit(std::move(rbi));
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", join, 0, c.loc, std::nullopt});
        std::uint32_t native_end = (std::uint32_t)blk_;

        set_block(boxed_e);
        ir::Value seq = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> call_args = args;
        emit(ir::Instr{ir::Op::CallObject, std::move(call_args), seq,
                       Ownership::Owned, "", 0, 0, c.loc, make_landing_pad(c.loc)});
        mark_owned(seq);
        for (const ir::Value& a : args) if (owns(a)) emit_decref(a, c.loc);
        ir::Value it_b = call_capi("PyObject_GetIter", {seq}, c.loc, &ok, {seq});
        if (!ok) return false;
        mark_owned(it_b);
        ir::Value stop_b = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        emit(ir::Instr{ir::Op::I64Const, {}, stop_b, Ownership::NotAnObject,
                       "0", 0, 0, c.loc, std::nullopt});
        ir::Value start_b = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        emit(ir::Instr{ir::Op::I64Const, {}, start_b, Ownership::NotAnObject,
                       "0", 0, 0, c.loc, std::nullopt});
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", join, 0, c.loc, std::nullopt});
        std::uint32_t boxed_end = (std::uint32_t)blk_;

        set_block(join);
        for (const ir::Value& a : args) forget(a);
        forget(it_b);
        ir::Value it = emit_phi({it_n, it_b}, {native_end, boxed_end}, n.loc);
        forget(it);
        frame_owned_.push_back(it);
        ir::Value stop = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        {
            ir::Instr sp{ir::Op::Phi, {stop_n, stop_b}, stop, Ownership::NotAnObject,
                         "", 0, 0, n.loc, std::nullopt};
            sp.phi_blocks = {native_end, boxed_end};
            cur()->blocks[blk_].instrs.insert(cur()->blocks[blk_].instrs.begin(),
                                              std::move(sp));
        }
        ir::Value start = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        {
            ir::Instr sp{ir::Op::Phi, {start_n, start_b}, start, Ownership::NotAnObject,
                         "", 0, 0, n.loc, std::nullopt};
            sp.phi_blocks = {native_end, boxed_end};
            cur()->blocks[blk_].instrs.insert(cur()->blocks[blk_].instrs.begin(),
                                              std::move(sp));
        }

        std::uint32_t after = new_block("for.after");
        auto outer_live = live_i64_;
        if (!emit_for_range_loop(n, g, it, rid, after, false, stop, start))
            return false;
        set_block(after);
        rejoin_outer_live(std::move(outer_live), n.loc);
        return true;
    }

    bool emit_for_range_loop(const For& n, ir::Value g, ir::Value it,
                             std::uint32_t rid, std::uint32_t after, bool clone,
                             ir::Value stop, ir::Value start = {}) {
        const Name& tn = std::get<Name>(n.target->v);
        // CPython attributes the loop's check (FOR_ITER), its setup and its
        // natural exit to the ITERABLE's line (LOC(iter)); the target store
        // gets the for-statement line. A LINE event fires at runtime only
        // when the line changes, so every slot on those paths carries the
        // iterable's line. break/continue carry their own line (the GIL
        // acquire in finish_jump is CPython's line-carrying NOP); the break
        // block and the after-exit edges carry no line at all, so the frame
        // keeps the line the path left it on -- CPython's inherited
        // u_lineno, which is what the implicit return reports.
        const SourceLoc iterloc = expr_loc(*n.iter);
        std::int64_t rlo = 0, rhi = 0, rtrip = 0;
        const Call& rc = std::get<Call>(n.iter->v);
        bool have_rb = const_range_bounds(rc, &rlo, &rhi, &rtrip);
        RangeBoundScope rbs{*this, tn.id, have_rb, rlo, rhi, rtrip};
        // The range proof is real for this index only when the body does not
        // assign it. Every other name the loop writes loses its pre-loop
        // bound for the body and after the loop; nothing restores it.
        std::set<std::string> body_w = all_writes(n.body);
        std::set<std::string> else_w = all_writes(n.orelse);
        const bool index_proof = have_rb && !body_w.count(tn.id);
        if (!index_proof) body_w.insert(tn.id);
        if (n.iter) {
            for (const std::string& id : walrus_writes(*n.iter))
                if (!(index_proof && id == tn.id)) body_w.insert(id);
        }
        drop_int_bounds(body_w);
        auto slot = locals_.find(tn.id);
        std::uint32_t boxed = 0;
        if (clone) {
            live_i64_.clear();
            frame_owned_.push_back(it);
        } else {
            boxed = prepare_i64_loop(n.body, iterloc, tn.id);
        }
        if (boxed && start.valid()) live_i64_[tn.id] = start;
        struct CtrScope {
            std::string& slot;
            std::string old;
            ~CtrScope() { slot = std::move(old); }
        } ctr_scope{range_ctr_, range_ctr_};
        if (boxed && rc.args.size() <= 2) range_ctr_ = tn.id;
        std::uint32_t pre = (std::uint32_t)blk_;
        std::uint32_t head = new_block("for.head");
        std::uint32_t nat_next = new_block("range.next");
        std::uint32_t box_next = new_block("range.iter");
        std::uint32_t body_n = new_block("range.body.n");
        std::uint32_t body_b = new_block("range.body.b");
        std::uint32_t body = new_block("for.body");
        std::uint32_t done = new_block("for.done");
        std::uint32_t brk = new_block("for.break");
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", head, 0, iterloc, std::nullopt});

        set_block(head);
        if (boxed) begin_i64_loop(head, pre, brk, n.body, boxed, iterloc);
        else {
            live_i64_.clear();
            loops_.push_back({head, brk});
        }
        { bool pok = true; call_capi("pyc_rt_periodic", {}, iterloc, &pok);
          if (!pok) return false; }
        emit(ir::Instr{ir::Op::CondBr, {g}, std::nullopt, Ownership::NotAnObject,
                       "", nat_next, box_next, iterloc, std::nullopt});
        auto live_at_pred = live_i64_;

        set_block(nat_next);
        ir::Value iv = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        ir::Instr nxt{ir::Op::RangeNext, {stop}, iv, Ownership::NotAnObject,
                      "", body_n, done, iterloc, std::nullopt};
        nxt.has_imm = true;
        nxt.imm = (std::int64_t)rid;
        {
            const Call& rc = std::get<Call>(n.iter->v);
            if (rc.args.size() <= 2) {
                nxt.text = "1";
                if (auto cit = live_i64_.find(tn.id); cit != live_i64_.end())
                    nxt.args.push_back(cit->second);
            }
        }
        emit(std::move(nxt));
        set_block(body_n);
        emit(ir::Instr{ir::Op::IntStore, {iv}, std::nullopt, Ownership::NotAnObject,
                       tn.id, slot->second, 0, n.loc, std::nullopt});
        auto live_n = live_i64_;
        if (boxed && int_locals_.count(tn.id)) live_n[tn.id] = iv;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", body, 0, n.loc, std::nullopt});
        std::uint32_t nat_end = (std::uint32_t)blk_;

        set_block(box_next);
        ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::IterNext, {it}, item, Ownership::Owned, "",
                       body_b, done, iterloc, make_landing_pad(iterloc)});
        set_block(body_b);
        mark_owned(item);
        if (!store_target(*n.target, item, n.loc)) return false;
        if (boxed && int_locals_.count(tn.id) && slot != locals_.end()) {
            ir::Value bv = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            std::uint32_t okb = new_block("range.i.load");
            std::uint32_t fail = new_block("range.i.fail");
            ir::Instr in{ir::Op::IntLoad, {}, bv, Ownership::NotAnObject,
                         tn.id, 0, 0, n.loc, make_landing_pad(n.loc)};
            in.has_imm = true;
            in.imm = slot->second;
            in.target = okb;
            in.target_else = fail;
            emit(std::move(in));
            set_block(fail);
            {
                bool saved_fb = force_boxed_ints_;
                auto saved_live = live_i64_;
                auto saved_fo = frame_owned_;
                auto saved_own = owned_;
                BoundSave keep_bounds{*this};
                force_boxed_ints_ = true;
                live_i64_.clear();
                for (const stmt& s2 : n.body) if (!lower_stmt(s2)) return false;
                force_boxed_ints_ = saved_fb;
                if (!terminated())
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                   Ownership::NotAnObject, "", boxed, 0, n.loc,
                                   std::nullopt});
                live_i64_ = std::move(saved_live);
                frame_owned_ = std::move(saved_fo);
                owned_ = std::move(saved_own);
            }
            set_block(okb);
            live_i64_[tn.id] = bv;
        }
        auto live_b = live_i64_;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", body, 0, n.loc, std::nullopt});
        std::uint32_t box_end = (std::uint32_t)blk_;

        set_block(body);
        if (boxed) merge_live_i64(live_n, nat_end, live_b, box_end, n.loc);
        if (boxed) {
            for (std::size_t i = 0; i < n.body.size(); ++i) {
                stmt_idx_.back() = i;
                if (!lower_stmt(n.body[i])) return false;
            }
            finish_i64_loop_body(head);
        } else {
            for (const stmt& s2 : n.body) if (!lower_stmt(s2)) return false;
            loops_.pop_back();
        }
        emit_backedge(head, iterloc);

        set_block(brk);
        emit_decref(it, SourceLoc{});
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", after, 0, SourceLoc{}, std::nullopt});

        set_block(done);
        if (!frame_owned_.empty()) frame_owned_.pop_back();
        emit_decref(it, iterloc);
        live_i64_ = live_at_pred;
        // A bound installed while lowering the body is not true on the
        // else path (the body may not have run) or after the loop.
        drop_int_bounds(body_w);
        drop_int_bounds(else_w);
        for (const stmt& s2 : n.orelse) if (!lower_stmt(s2)) return false;
        drop_int_bounds(body_w);
        drop_int_bounds(else_w);
        if (!terminated())
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", after, 0, SourceLoc{}, std::nullopt});

        if (clone) return true;
        set_block(after);
        return finish_boxed_clone(boxed, after, n.loc, [&]{
            std::uint32_t ca = new_block("for.clone.after");
            if (!emit_for_range_loop(n, g, it, rid, ca, true, stop, start))
                return false;
            set_block(ca);
            return true;
        });
    }

    bool lower_for_over_iter(ir::Value it, const For& n, std::uint32_t after) {
        const Name* tn = n.target ? std::get_if<Name>(&n.target->v) : nullptr;
        std::string skip = tn ? tn->id : std::string{};
        std::set<std::string> body_w = all_writes(n.body);
        std::set<std::string> else_w = all_writes(n.orelse);
        if (n.target) {
            std::vector<std::string> tnames;
            collect_target_names(*n.target, tnames);
            body_w.insert(tnames.begin(), tnames.end());
        }
        if (n.iter)
            for (const std::string& id : walrus_writes(*n.iter)) body_w.insert(id);
        // No range proof for this index. The pre-loop bound does not
        // describe the target, or any other name the loop writes.
        drop_int_bounds(body_w);
        // Same line attribution as the range path: check/setup/exit on the
        // iterable's line, break and after-exit edges line-less.
        const SourceLoc iterloc = expr_loc(*n.iter);
        std::uint32_t boxed = prepare_i64_loop(n.body, iterloc, skip);
        std::uint32_t pre = (std::uint32_t)blk_;
        std::uint32_t head = new_block("for.head");
        std::uint32_t body = new_block("for.body");
        std::uint32_t done = new_block("for.done");
        std::uint32_t brk = new_block("for.break");
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", head, 0, iterloc, std::nullopt});
        set_block(head);
        if (boxed) begin_i64_loop(head, pre, brk, n.body, boxed, iterloc);
        else {
            live_i64_.clear();
            loops_.push_back({head, brk});
        }
        { bool pok = true; call_capi("pyc_rt_periodic", {}, iterloc, &pok);
          if (!pok) return false; }
        ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::IterNext, {it}, item, Ownership::Owned, "",
                       body, done, expr_loc(*n.iter),
                       make_landing_pad(expr_loc(*n.iter), /*add_tb=*/true,
                                        /*fire_exc=*/true)});
        auto live_at_pred = live_i64_;

        set_block(body);
        mark_owned(item);
        if (!store_target(*n.target, item, n.loc)) return false;
        if (boxed) {
            for (std::size_t i = 0; i < n.body.size(); ++i) {
                stmt_idx_.back() = i;
                if (!lower_stmt(n.body[i])) return false;
            }
            finish_i64_loop_body(head);
        } else {
            for (const stmt& s2 : n.body) if (!lower_stmt(s2)) return false;
            loops_.pop_back();
        }
        emit_backedge(head, iterloc);

        set_block(brk);
        emit_decref(it, SourceLoc{});
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", after, 0, SourceLoc{}, std::nullopt});

        set_block(done);
        if (!frame_owned_.empty()) frame_owned_.pop_back();
        emit_decref(it, iterloc);
        live_i64_ = live_at_pred;
        drop_int_bounds(body_w);
        drop_int_bounds(else_w);
        for (const stmt& s2 : n.orelse) if (!lower_stmt(s2)) return false;
        drop_int_bounds(body_w);
        drop_int_bounds(else_w);
        if (!terminated())
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", after, 0, SourceLoc{}, std::nullopt});
        if (boxed) {
            set_block(after);
            if (!finish_boxed_clone(boxed, after, n.loc, [&]{
                return lower_for_over_iter(it, n, after);
            })) return false;
        }
        return true;
    }

    bool lower_for(const For& n) {
        if (is_native_range_for(n)) return lower_for_range(n);

        bool ok = true;
        ir::Value seq = lower_expr(*n.iter, &ok);
        if (!ok) return false;
        // The ITERATOR PROTOCOL, not a type test. This is the single place
        // that decides how `for` traverses, so a user class defining
        // __iter__ works exactly as a list does -- the divergence the old
        // tree had between comprehensions and sum() is not expressible here.
        ir::Value it = call_capi("PyObject_GetIter", {seq}, expr_loc(*n.iter), &ok, {seq});
        if (!ok) return false;
        mark_owned(it); forget(it);
        frame_owned_.push_back(it);
        // `else` runs only when the loop was NOT broken out of, so exhaustion
        // and break cannot share an exit. Both must still release the iterator
        // exactly once.
        std::uint32_t after = new_block("for.after");
        auto outer_live = live_i64_;
        if (!lower_for_over_iter(it, n, after)) return false;
        set_block(after);
        rejoin_outer_live(std::move(outer_live), n.loc);
        return true;
    }

    void drop_int_bounds(const std::set<std::string>& names) {
        for (const std::string& nm : names) int_bounds_.erase(nm);
    }

    bool lower_while(const While& n) {
        auto outer_live = live_i64_;
        std::set<std::string> test_reads = nested_reads_expr(*n.test);
        std::set<std::string> test_walrus = walrus_writes(*n.test);
        // `i = 0` records {0,0}. An augassign in the body updates the SSA
        // value and not that bound, so a later `i * i` was proved to fit
        // and emitted `mul nsw` with no overflow edge. A pre-loop proof
        // does not describe a name this loop writes, inside or after it.
        std::set<std::string> body_w = all_writes(n.body);
        std::set<std::string> else_w = all_writes(n.orelse);
        body_w.insert(test_walrus.begin(), test_walrus.end());
        drop_int_bounds(body_w);
        // CPython attributes the while's check and natural exit to the
        // CONDITION's line; break/continue carry their own (finish_jump's
        // GIL acquire is CPython's line-carrying NOP), the break and
        // after-exit edges carry no line at all.
        const SourceLoc testloc = expr_loc(*n.test);
        std::uint32_t boxed = prepare_i64_loop(n.body, testloc, {},
                                              test_reads, test_walrus);
        std::uint32_t pre = (std::uint32_t)blk_;
        std::uint32_t head = new_block("while.head");
        std::uint32_t body = new_block("while.body");
        std::uint32_t done = new_block("while.done");
        std::uint32_t brk   = new_block("while.break");
        std::uint32_t after = new_block("while.after");
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", head, 0, testloc, std::nullopt});
        set_block(head);
        begin_i64_loop(head, pre, brk, n.body, boxed, testloc);
        bool ok = true;
        call_capi("pyc_rt_periodic", {}, testloc, &ok);
        if (!ok) return false;
        ir::Value t = lower_predicate(*n.test, &ok);
        if (!ok) return false;
        emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt, Ownership::NotAnObject,
                       "", body, done, testloc, std::nullopt});
        auto live_at_pred = live_i64_;
        set_block(body);
        // GIL-free body (step 11): provably heap-free, so it may run without
        // the GIL -- but only when a thread actually wants it. An
        // unconditional per-iteration SaveThread/RestoreThread is the full
        // 3.14 GIL handoff (~54 ns/pair, measured), while CPython's own eval
        // loop releases on request only. maybe_release is that request check
        // (relaxed atomic load of the eval breaker); the reacquire below and
        // in finish_jump/finish_return/deopt are no-ops when nothing was
        // dropped. The loop head's pyc_rt_periodic covers signals and the
        // 2048-iteration offer for everything else.
        bool gil_free = boxed && !stmts_have_nested_loop(n.body)
                     && stmts_gil_free(n.body);
        if (gil_free) {
            // These GIL handoffs have no CPython unit: a traceback caret is
            // fine, but they must not move the frame's line (the acquire sits
            // after the body, and carrying the check line there would make the
            // back edge look same-line and double the per-iteration event).
            bool gok = true;
            call_capi("pyc_rt_gil_maybe_release", {}, SourceLoc{}, &gok);
            if (!gok) return false;
        }
        for (std::size_t i = 0; i < n.body.size(); ++i) {
            stmt_idx_.back() = i;
            if (!lower_stmt(n.body[i])) return false;
        }
        if (gil_free && !terminated()) {
            bool gok = true;
            call_capi("pyc_rt_gil_acquire", {}, SourceLoc{}, &gok);
            if (!gok) return false;
        }
        finish_i64_loop_body(head);
        emit_backedge(head, testloc);

        set_block(brk);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", after, 0, SourceLoc{}, std::nullopt});

        set_block(done);
        live_i64_ = live_at_pred;
        drop_int_bounds(body_w);
        drop_int_bounds(else_w);
        for (const stmt& s2 : n.orelse) if (!lower_stmt(s2)) return false;
        drop_int_bounds(body_w);
        drop_int_bounds(else_w);
        if (!terminated())
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", after, 0, SourceLoc{}, std::nullopt});

        set_block(after);
        if (!finish_boxed_clone(boxed, after, n.loc, [&]{ return lower_while(n); }))
            return false;
        rejoin_outer_live(std::move(outer_live), n.loc);
        return true;
    }

    std::uint32_t pad_n_ = 0;
    std::vector<Loop> loops_;

    bool lower_expr_stmt(const Expr& e) {
        bool ok = true;
        ir::Value v = lower_expr(*e.value, &ok);
        if (!ok) return false;
        // An expression statement's value is discarded. If we own it, we must
        // release it -- this is where a leak would otherwise begin.
        if (v.valid() && owns(v)) emit_decref(v, e.loc);
        return true;
    }

    static bool parse_i64(const std::string& digits, std::int64_t* out) {
        errno = 0;
        char* end = nullptr;
        long long v = std::strtoll(digits.c_str(), &end, 10);
        if (errno == ERANGE || !end || *end) return false;
        *out = (std::int64_t)v;
        return true;
    }

    bool const_i64_expr(const expr& e, std::int64_t* v) const {
        if (const Constant* c = std::get_if<Constant>(&e.v)) {
            const ConstBigInt* i = std::get_if<ConstBigInt>(&c->value.v);
            return i && parse_i64(i->digits, v);
        }
        if (const Name* n = std::get_if<Name>(&e.v)) {
            auto it = int_bounds_.find(n->id);
            if (it != int_bounds_.end() && it->second.first == it->second.second) {
                *v = it->second.first;
                return true;
            }
        }
        return false;
    }

    bool const_range_bounds(const Call& c, std::int64_t* lo, std::int64_t* hi,
                            std::int64_t* trip) const {
        if (c.args.empty() || c.args.size() > 2 || !c.keywords.empty())
            return false;
        std::int64_t start = 0, stop = 0;
        if (c.args.size() == 1) {
            if (!const_i64_expr(c.args[0], &stop)) return false;
        } else {
            if (!const_i64_expr(c.args[0], &start)
             || !const_i64_expr(c.args[1], &stop))
                return false;
        }
        if (start >= stop) return false;
        std::int64_t t;
        if (__builtin_sub_overflow(stop, start, &t)) return false;
        *lo = start;
        *hi = stop - 1;
        *trip = t;
        return true;
    }

    static bool combine_add(std::int64_t a0, std::int64_t a1, std::int64_t b0,
                            std::int64_t b1, std::int64_t* lo, std::int64_t* hi) {
        std::int64_t c[4];
        if (__builtin_add_overflow(a0, b0, &c[0])
         || __builtin_add_overflow(a0, b1, &c[1])
         || __builtin_add_overflow(a1, b0, &c[2])
         || __builtin_add_overflow(a1, b1, &c[3]))
            return false;
        *lo = *hi = c[0];
        for (int i = 1; i < 4; ++i) {
            if (c[i] < *lo) *lo = c[i];
            if (c[i] > *hi) *hi = c[i];
        }
        return true;
    }
    static bool combine_sub(std::int64_t a0, std::int64_t a1, std::int64_t b0,
                            std::int64_t b1, std::int64_t* lo, std::int64_t* hi) {
        std::int64_t c[4];
        if (__builtin_sub_overflow(a0, b0, &c[0])
         || __builtin_sub_overflow(a0, b1, &c[1])
         || __builtin_sub_overflow(a1, b0, &c[2])
         || __builtin_sub_overflow(a1, b1, &c[3]))
            return false;
        *lo = *hi = c[0];
        for (int i = 1; i < 4; ++i) {
            if (c[i] < *lo) *lo = c[i];
            if (c[i] > *hi) *hi = c[i];
        }
        return true;
    }
    static bool combine_mul(std::int64_t a0, std::int64_t a1, std::int64_t b0,
                            std::int64_t b1, std::int64_t* lo, std::int64_t* hi) {
        std::int64_t c[4];
        if (__builtin_mul_overflow(a0, b0, &c[0])
         || __builtin_mul_overflow(a0, b1, &c[1])
         || __builtin_mul_overflow(a1, b0, &c[2])
         || __builtin_mul_overflow(a1, b1, &c[3]))
            return false;
        *lo = *hi = c[0];
        for (int i = 1; i < 4; ++i) {
            if (c[i] < *lo) *lo = c[i];
            if (c[i] > *hi) *hi = c[i];
        }
        return true;
    }

    bool expr_i64_bounds(const expr& e, std::int64_t* lo, std::int64_t* hi) const {
        return std::visit(ov{
            [&](const Constant& c) -> bool {
                const ConstBigInt* i = std::get_if<ConstBigInt>(&c.value.v);
                std::int64_t v;
                if (!i || !parse_i64(i->digits, &v)) return false;
                *lo = *hi = v;
                return true;
            },
            [&](const Name& n) -> bool {
                auto it = int_bounds_.find(n.id);
                if (it == int_bounds_.end()) return false;
                *lo = it->second.first;
                *hi = it->second.second;
                return true;
            },
            [&](const BinOp& n) -> bool {
                std::int64_t l0, l1, r0, r1;
                if (!expr_i64_bounds(*n.left, &l0, &l1)
                 || !expr_i64_bounds(*n.right, &r0, &r1))
                    return false;
                if (std::holds_alternative<Add>(n.op.v))
                    return combine_add(l0, l1, r0, r1, lo, hi);
                if (std::holds_alternative<Sub>(n.op.v))
                    return combine_sub(l0, l1, r0, r1, lo, hi);
                if (std::holds_alternative<Mult>(n.op.v))
                    return combine_mul(l0, l1, r0, r1, lo, hi);
                return false;
            },
            [&](const UnaryOp& n) -> bool {
                if (std::holds_alternative<UAdd>(n.op.v))
                    return expr_i64_bounds(*n.operand, lo, hi);
                if (!std::holds_alternative<USub>(n.op.v)) return false;
                std::int64_t a, b, x, y;
                if (!expr_i64_bounds(*n.operand, &a, &b)) return false;
                if (__builtin_sub_overflow(0, b, &x)
                 || __builtin_sub_overflow(0, a, &y))
                    return false;
                *lo = x < y ? x : y;
                *hi = x > y ? x : y;
                return true;
            },
            [&](const auto&) -> bool { return false; },
        }, e.v);
    }

    bool result_fits_i64(const expr& e) const {
        std::int64_t lo, hi;
        return expr_i64_bounds(e, &lo, &hi);
    }

    bool is_int_expr(const expr& e) const {
        return std::visit(ov{
            [&](const Constant& c) {
                const ConstBigInt* i = std::get_if<ConstBigInt>(&c.value.v);
                std::int64_t tmp;
                return i && parse_i64(i->digits, &tmp);
            },
            [&](const Name& n) {
                return int_locals_.count(n.id) > 0 || live_i64_.count(n.id) > 0;
            },
            [&](const BinOp& n) {
                return (std::holds_alternative<Add>(n.op.v)
                     || std::holds_alternative<Sub>(n.op.v)
                     || std::holds_alternative<Mult>(n.op.v))
                    && is_int_expr(*n.left) && is_int_expr(*n.right);
            },
            [&](const UnaryOp& n) {
                return (std::holds_alternative<UAdd>(n.op.v)
                     || std::holds_alternative<USub>(n.op.v))
                    && is_int_expr(*n.operand);
            },
            [&](const auto&) { return false; },
        }, e.v);
    }

    bool stmts_have_def(const std::vector<stmt>& body) const {
        struct F : ast::WalkSink {
            bool found = false;
            void on(std::string_view k) override {
                if (k == "FunctionDef" || k == "AsyncFunctionDef" || k == "ClassDef")
                    found = true;
            }
        } f;
        for (const stmt& s : body) ast::walk(s, f);
        return f.found;
    }

    bool stmts_have_cfg_join(const std::vector<stmt>& body) const {
        for (const stmt& s : body) {
            if (std::holds_alternative<Match>(s.v)
             || std::holds_alternative<TryStar>(s.v)
             || std::holds_alternative<AsyncWith>(s.v))
                return true;
            if (const If* n = std::get_if<If>(&s.v)) {
                if (stmts_have_cfg_join(n->body) || stmts_have_cfg_join(n->orelse))
                    return true;
            }
            if (const Try* n = std::get_if<Try>(&s.v)) {
                if (stmts_have_cfg_join(n->body) || stmts_have_cfg_join(n->orelse)
                    || stmts_have_cfg_join(n->finalbody))
                    return true;
                for (const excepthandler& h : n->handlers) {
                    const ExceptHandler* eh = std::get_if<ExceptHandler>(&h.v);
                    if (eh && stmts_have_cfg_join(eh->body)) return true;
                }
            }
            if (const With* n = std::get_if<With>(&s.v)) {
                if (stmts_have_cfg_join(n->body)) return true;
            }
        }
        return false;
    }

    bool stmts_gil_free(const std::vector<stmt>& body) const {
        struct F : ast::WalkSink {
            bool bad = false;
            void on(std::string_view k) override {
                if (k == "Call" || k == "Attribute" || k == "Subscript"
                    || k == "Raise" || k == "Await" || k == "Yield"
                    || k == "YieldFrom" || k == "List" || k == "Dict"
                    || k == "Set" || k == "Tuple" || k == "ListComp"
                    || k == "DictComp" || k == "SetComp" || k == "GeneratorExp"
                    || k == "Lambda" || k == "JoinedStr" || k == "FormattedValue"
                    || k == "Starred" || k == "Try" || k == "TryStar"
                    || k == "With" || k == "AsyncWith" || k == "Match"
                    || k == "For" || k == "AsyncFor")
                    bad = true;
            }
        } f;
        for (const stmt& s : body) ast::walk(s, f);
        return !f.bad;
    }

    bool stmts_have_nested_loop(const std::vector<stmt>& body) const {
        for (const stmt& s : body) {
            if (std::holds_alternative<For>(s.v)
             || std::holds_alternative<AsyncFor>(s.v)
             || std::holds_alternative<While>(s.v))
                return true;
            if (const If* n = std::get_if<If>(&s.v)) {
                if (stmts_have_nested_loop(n->body) || stmts_have_nested_loop(n->orelse))
                    return true;
            }
            if (const Try* n = std::get_if<Try>(&s.v)) {
                if (stmts_have_nested_loop(n->body) || stmts_have_nested_loop(n->orelse)
                    || stmts_have_nested_loop(n->finalbody))
                    return true;
                for (const excepthandler& h : n->handlers) {
                    const ExceptHandler* eh = std::get_if<ExceptHandler>(&h.v);
                    if (eh && stmts_have_nested_loop(eh->body)) return true;
                }
            }
            if (const With* n = std::get_if<With>(&s.v)) {
                if (stmts_have_nested_loop(n->body)) return true;
            }
        }
        return false;
    }

    bool nested_loops_phiable(const std::vector<stmt>& body) const {
        for (const stmt& s : body) {
            if (const For* n = std::get_if<For>(&s.v)) {
                if (!can_i64_phis(n->body) || !nested_loops_phiable(n->orelse))
                    return false;
            } else if (const While* n = std::get_if<While>(&s.v)) {
                if (!can_i64_phis(n->body) || !nested_loops_phiable(n->orelse))
                    return false;
            } else if (std::holds_alternative<AsyncFor>(s.v)) {
                return false;
            } else if (const If* n = std::get_if<If>(&s.v)) {
                if (!nested_loops_phiable(n->body) || !nested_loops_phiable(n->orelse))
                    return false;
            } else if (const Try* n = std::get_if<Try>(&s.v)) {
                if (!nested_loops_phiable(n->body) || !nested_loops_phiable(n->orelse)
                    || !nested_loops_phiable(n->finalbody))
                    return false;
                for (const excepthandler& h : n->handlers) {
                    const ExceptHandler* eh = std::get_if<ExceptHandler>(&h.v);
                    if (eh && !nested_loops_phiable(eh->body)) return false;
                }
            } else if (const With* n = std::get_if<With>(&s.v)) {
                if (!nested_loops_phiable(n->body)) return false;
            }
        }
        return true;
    }

    bool can_i64_phis(const std::vector<stmt>& body) const {
        return !force_boxed_ints_ && !int_locals_.empty()
            && !stmts_have_def(body) && !stmts_have_cfg_join(body)
            && nested_loops_phiable(body);
    }

    void rejoin_outer_live(std::map<std::string, ir::Value> outer,
                           const SourceLoc& loc) {
        auto inner = live_i64_;
        std::uint32_t deopt = loop_boxed_head();
        if (inner.empty()) {
            live_i64_ = std::move(outer);
            return;
        }
        if (!deopt) {
            // Loop-head phis do not dominate the boxed clone's exit, which
            // joins here. Drop them; a later use IntLoads from the slot.
            live_i64_.clear();
            return;
        }
        live_i64_ = std::move(outer);
        for (const auto& [name, _] : inner) {
            if (!int_locals_.count(name) || cells_.count(name)) continue;
            auto it = locals_.find(name);
            if (it == locals_.end()) continue;
            ir::Value iv = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            std::uint32_t okb = new_block("int.rejoin");
            // Restoring a live i64 after a loop is internal bookkeeping with no
            // source line of its own. Stamping it with the loop's header line
            // re-fires that line after a break (lasti was the break's line, and
            // CPython's "after the loop" point carries no line). Line-0 emits
            // no location update, so lasti is kept exactly where the break or
            // the natural exit left it; the unbound-error pad keeps the real
            // line for a traceback.
            ir::Instr in{ir::Op::IntLoad, {}, iv, Ownership::NotAnObject,
                         name, 0, 0, SourceLoc{}, make_landing_pad(loc)};
            in.has_imm = true;
            in.imm = it->second;
            in.target = okb;
            in.target_else = deopt;
            emit(std::move(in));
            set_block(okb);
            live_i64_[name] = iv;
        }
    }

    void reload_live_i64_from_slots(const std::map<std::string, ir::Value>& names,
                                    const SourceLoc& loc) {
        std::uint32_t deopt = loop_boxed_head();
        live_i64_.clear();
        if (!deopt) return;
        for (const auto& [name, _] : names) {
            if (!int_locals_.count(name) || cells_.count(name)) continue;
            auto it = locals_.find(name);
            if (it == locals_.end()) continue;
            ir::Value iv = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            std::uint32_t okb = new_block("int.reload");
            ir::Instr in{ir::Op::IntLoad, {}, iv, Ownership::NotAnObject,
                         name, 0, 0, loc, make_landing_pad(loc)};
            in.has_imm = true;
            in.imm = it->second;
            in.target = okb;
            in.target_else = deopt;
            emit(std::move(in));
            set_block(okb);
            live_i64_[name] = iv;
        }
    }

    std::uint32_t loop_boxed_head() const {
        return loops_.empty() ? 0 : loops_.back().boxed_head;
    }

    bool is_param(const std::string& name) const {
        for (const std::string& p : cur()->params) if (p == name) return true;
        return false;
    }

    // Names an int expression will load. A bare name is not one: call
    // arguments and subscript bases stay objects, and a header IntLoad of
    // a list parameter would abandon the i64 loop before the body runs.
    void collect_i64_expr_names(const expr& e, std::set<std::string>* out) {
        if (const Name* n = std::get_if<Name>(&e.v)) {
            if (int_locals_.count(n->id) || live_i64_.count(n->id))
                out->insert(n->id);
            return;
        }
        if (const UnaryOp* u = std::get_if<UnaryOp>(&e.v)) {
            if (u->operand) collect_i64_expr_names(*u->operand, out);
            return;
        }
        if (const BinOp* b = std::get_if<BinOp>(&e.v)) {
            if (b->left) collect_i64_expr_names(*b->left, out);
            if (b->right) collect_i64_expr_names(*b->right, out);
        }
    }

    void note_i64_expr(const expr& e, std::set<std::string>* out) {
        if (std::holds_alternative<Lambda>(e.v)
            || std::holds_alternative<ListComp>(e.v)
            || std::holds_alternative<SetComp>(e.v)
            || std::holds_alternative<DictComp>(e.v)
            || std::holds_alternative<GeneratorExp>(e.v))
            return;
        if (is_int_expr(e)) {
            if (!std::holds_alternative<Name>(e.v))
                collect_i64_expr_names(e, out);
            return;
        }
        if (const Compare* c = std::get_if<Compare>(&e.v)) {
            if (can_int_compare(*c)) {
                if (c->left) collect_i64_expr_names(*c->left, out);
                for (const expr& v : c->comparators)
                    collect_i64_expr_names(v, out);
                return;
            }
        }
        each_subexpr(e, [&](const expr& c) { note_i64_expr(c, out); });
    }

    void note_i64_stmts(const std::vector<stmt>& body, std::set<std::string>* out) {
        for (const stmt& s : body) note_i64_stmt(s, out);
    }

    void note_i64_stmt(const stmt& s, std::set<std::string>* out) {
        std::visit(ov{
            [&](const Assign& n) {
                if (n.value && n.targets.size() == 1) {
                    const Name* nm = std::get_if<Name>(&n.targets[0].v);
                    if (nm && int_locals_.count(nm->id) && is_int_expr(*n.value)) {
                        collect_i64_expr_names(*n.value, out);
                        return;
                    }
                }
                for (const expr& t : n.targets) note_i64_expr(t, out);
                if (n.value) note_i64_expr(*n.value, out);
            },
            [&](const AnnAssign& n) {
                if (n.target) note_i64_expr(*n.target, out);
                if (n.value && n.target) {
                    const Name* nm = std::get_if<Name>(&n.target->v);
                    if (nm && int_locals_.count(nm->id) && is_int_expr(**n.value)) {
                        collect_i64_expr_names(**n.value, out);
                        return;
                    }
                }
                if (n.value) note_i64_expr(**n.value, out);
            },
            [&](const AugAssign& n) {
                if (!n.target || !n.value) return;
                const Name* nm = std::get_if<Name>(&n.target->v);
                bool int_aug = nm && int_locals_.count(nm->id)
                    && (std::holds_alternative<Add>(n.op.v)
                        || std::holds_alternative<Sub>(n.op.v)
                        || std::holds_alternative<Mult>(n.op.v))
                    && is_int_expr(*n.value);
                if (int_aug) {
                    out->insert(nm->id);
                    collect_i64_expr_names(*n.value, out);
                    return;
                }
                note_i64_expr(*n.target, out);
                note_i64_expr(*n.value, out);
            },
            [&](const For& n) {
                if (n.target) note_i64_expr(*n.target, out);
                if (n.iter) note_i64_expr(*n.iter, out);
                note_i64_stmts(n.body, out);
                note_i64_stmts(n.orelse, out);
            },
            [&](const AsyncFor& n) {
                if (n.target) note_i64_expr(*n.target, out);
                if (n.iter) note_i64_expr(*n.iter, out);
                note_i64_stmts(n.body, out);
                note_i64_stmts(n.orelse, out);
            },
            [&](const While& n) {
                if (n.test) note_i64_expr(*n.test, out);
                note_i64_stmts(n.body, out);
                note_i64_stmts(n.orelse, out);
            },
            [&](const If& n) {
                if (n.test) note_i64_expr(*n.test, out);
                note_i64_stmts(n.body, out);
                note_i64_stmts(n.orelse, out);
            },
            [&](const With& n) {
                for (const withitem& w : n.items) {
                    if (w.context_expr) note_i64_expr(*w.context_expr, out);
                    if (w.optional_vars) note_i64_expr(**w.optional_vars, out);
                }
                note_i64_stmts(n.body, out);
            },
            [&](const AsyncWith& n) {
                for (const withitem& w : n.items) {
                    if (w.context_expr) note_i64_expr(*w.context_expr, out);
                    if (w.optional_vars) note_i64_expr(**w.optional_vars, out);
                }
                note_i64_stmts(n.body, out);
            },
            [&](const Try& n) {
                note_i64_stmts(n.body, out);
                note_i64_stmts(n.orelse, out);
                note_i64_stmts(n.finalbody, out);
                for (const excepthandler& h : n.handlers) {
                    const ExceptHandler* eh = std::get_if<ExceptHandler>(&h.v);
                    if (!eh) continue;
                    if (eh->type) note_i64_expr(**eh->type, out);
                    note_i64_stmts(eh->body, out);
                }
            },
            [&](const TryStar& n) {
                note_i64_stmts(n.body, out);
                note_i64_stmts(n.orelse, out);
                note_i64_stmts(n.finalbody, out);
                for (const excepthandler& h : n.handlers) {
                    const ExceptHandler* eh = std::get_if<ExceptHandler>(&h.v);
                    if (!eh) continue;
                    if (eh->type) note_i64_expr(**eh->type, out);
                    note_i64_stmts(eh->body, out);
                }
            },
            [&](const Match& n) {
                if (n.subject) note_i64_expr(*n.subject, out);
                for (const match_case& c : n.cases) {
                    if (c.guard) note_i64_expr(**c.guard, out);
                    note_i64_stmts(c.body, out);
                }
            },
            [&](const Expr& n) { if (n.value) note_i64_expr(*n.value, out); },
            [&](const Return& n) { if (n.value) note_i64_expr(**n.value, out); },
            [&](const Assert& n) {
                if (n.test) note_i64_expr(*n.test, out);
                if (n.msg) note_i64_expr(**n.msg, out);
            },
            [&](const Raise& n) {
                if (n.exc) note_i64_expr(**n.exc, out);
                if (n.cause) note_i64_expr(**n.cause, out);
            },
            [&](const Delete& n) {
                for (const expr& t : n.targets) note_i64_expr(t, out);
            },
            [&](const FunctionDef&) {},
            [&](const AsyncFunctionDef&) {},
            [&](const ClassDef&) {},
            [&](const Import&) {},
            [&](const ImportFrom&) {},
            [&](const Global&) {},
            [&](const Nonlocal&) {},
            [&](const Pass&) {},
            [&](const Break&) {},
            [&](const Continue&) {},
            [&](const TypeAlias& n) {
                if (n.value) note_i64_expr(*n.value, out);
            },
        }, s.v);
    }

    std::set<std::string> i64_operand_names(const std::vector<stmt>& body) {
        std::set<std::string> out;
        note_i64_stmts(body, &out);
        return out;
    }

    std::uint32_t prepare_i64_loop(const std::vector<stmt>& body,
                                   const SourceLoc& loc,
                                   const std::string& skip = {},
                                   std::set<std::string> extra = {},
                                   std::set<std::string> extra_writes = {}) {
        if (!can_i64_phis(body)) {
            live_i64_.clear();
            return 0;
        }
        std::uint32_t boxed = new_block("loop.boxed");
        std::set<std::string> names = all_reads(body);
        std::set<std::string> writes = all_writes(body);
        writes.insert(extra_writes.begin(), extra_writes.end());
        std::set<std::string> i64_ops = i64_operand_names(body);
        for (const std::string& name : names) {
            if (!int_locals_.count(name) || live_i64_.count(name)) continue;
            if (!skip.empty() && name == skip) continue;
            if (writes.count(name)) continue;
            if (!i64_ops.count(name)) continue;
            auto it = locals_.find(name);
            if (it == locals_.end() || cells_.count(name)) continue;
            ir::Value iv = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            std::uint32_t okb = new_block("int.preload");
            ir::Instr in{ir::Op::IntLoad, {}, iv, Ownership::NotAnObject,
                         name, 0, 0, loc, make_landing_pad(loc)};
            in.has_imm = true;
            in.imm = it->second;
            in.target = okb;
            in.target_else = boxed;
            emit(std::move(in));
            set_block(okb);
            live_i64_[name] = iv;
        }
        names.insert(extra.begin(), extra.end());
        for (const std::string& name : names) {
            if (live_i64_.count(name) || int_locals_.count(name)) continue;
            if (!skip.empty() && name == skip) continue;
            auto it = locals_.find(name);
            if (it == locals_.end() || cells_.count(name)) continue;
            if (!is_param(name) || writes.count(name)) continue;
            ir::Value obj = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, obj, Ownership::Owned, name,
                           it->second, 0, loc, make_landing_pad(loc)});
            mark_owned(obj);
            ir::Value iv = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            std::uint32_t okb = new_block("int.unbox");
            std::uint32_t fail = new_block("int.unbox.fail");
            emit(ir::Instr{ir::Op::IntUnbox, {obj}, iv, Ownership::NotAnObject,
                           name, okb, fail, loc, std::nullopt});
            set_block(fail);
            emit_decref(obj, loc);
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", boxed, 0, loc, std::nullopt});
            set_block(okb);
            release(obj, loc);
            live_i64_[name] = iv;
        }
        return boxed;
    }

    void begin_i64_loop(std::uint32_t head, std::uint32_t pre, std::uint32_t brk,
                        const std::vector<stmt>& body, std::uint32_t boxed,
                        const SourceLoc& loc) {
        if (boxed) open_i64_phis(head, pre, loc);
        loops_.push_back({head, brk, boxed});
        body_stk_.push_back(&body);
        stmt_idx_.push_back(0);
    }

    void finish_i64_loop_body(std::uint32_t head) {
        body_stk_.pop_back();
        stmt_idx_.pop_back();
        std::uint32_t boxed = loops_.empty() ? 0 : loops_.back().boxed_head;
        if (!loops_.empty()) loops_.pop_back();
        if (!boxed) return;
        if (!terminated()) close_i64_phis(head);
        else {
            while (!i64_phis_.empty() && i64_phis_.back().head == head)
                i64_phis_.pop_back();
        }
    }

    void open_i64_phis(std::uint32_t head, std::uint32_t pre, const SourceLoc& loc) {
        std::map<std::string, ir::Value> next;
        std::size_t idx = 0;
        for (const auto& [name, val] : live_i64_) {
            ir::Value phi = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            ir::Instr in{ir::Op::Phi, {val}, phi, Ownership::NotAnObject, "",
                         0, 0, loc, std::nullopt};
            in.phi_blocks = {pre};
            cur()->blocks[head].instrs.insert(
                cur()->blocks[head].instrs.begin() + (long)idx, std::move(in));
            i64_phis_.push_back(I64Phi{head, name, idx, phi});
            next[name] = phi;
            ++idx;
        }
        live_i64_ = std::move(next);
    }

    void add_i64_phi_incoming(std::uint32_t head, std::uint32_t from) {
        if (!range_ctr_.empty()) {
            auto lv = live_i64_.find(range_ctr_);
            if (lv != live_i64_.end()) {
                ir::Type ty{ir::Type::Kind::Int64, {}};
                ir::Value one = cur()->fresh(ty);
                emit(ir::Instr{ir::Op::I64Const, {}, one, Ownership::NotAnObject,
                               "1", 0, 0, {}, std::nullopt});
                ir::Value nxt = cur()->fresh(ty);
                std::uint32_t okb = new_block("range.inc");
                ir::Instr ad{ir::Op::IntAddOvf, {lv->second, one}, nxt,
                             Ownership::NotAnObject, "nsw", 0, 0, {},
                             std::nullopt};
                ad.target = okb;
                ad.target_else = okb;
                emit(std::move(ad));
                set_block(okb);
                live_i64_[range_ctr_] = nxt;
                from = okb;
            }
        }
        for (auto it = i64_phis_.rbegin(); it != i64_phis_.rend(); ++it) {
            if (it->head != head) break;
            ir::Value inc = it->phi;
            auto lv = live_i64_.find(it->name);
            if (lv != live_i64_.end()) inc = lv->second;
            ir::Instr& phi = cur()->blocks[head].instrs[it->instr_idx];
            phi.args.push_back(inc);
            phi.phi_blocks.push_back(from);
        }
    }

    void close_i64_phis(std::uint32_t head) {
        add_i64_phi_incoming(head, (std::uint32_t)blk_);
        while (!i64_phis_.empty() && i64_phis_.back().head == head)
            i64_phis_.pop_back();
    }

    bool deopt_to_boxed_loop(const SourceLoc& loc) {
        std::uint32_t bh = loop_boxed_head();
        if (!bh) return false;
        {
            bool gok = true;
            call_capi("pyc_rt_gil_acquire", {}, loc, &gok);
            if (!gok) return false;
        }
        bool saved_fb = force_boxed_ints_;
        auto saved_live = live_i64_;
        force_boxed_ints_ = true;
        live_i64_.clear();
        {
            BoundSave keep_bounds{*this};
            for (std::size_t fi = body_stk_.size(); fi > 0; --fi) {
                const auto& body = *body_stk_[fi - 1];
                for (std::size_t k = stmt_idx_[fi - 1] + 1; k < body.size(); ++k)
                    if (!lower_stmt(body[k])) {
                        force_boxed_ints_ = saved_fb;
                        live_i64_ = saved_live;
                        return false;
                    }
            }
        }
        force_boxed_ints_ = saved_fb;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", bh, 0, loc, std::nullopt});
        live_i64_ = std::move(saved_live);
        return true;
    }

    bool finish_boxed_clone(std::uint32_t boxed, std::uint32_t after,
                            const SourceLoc& loc, const auto& lower_boxed) {
        if (!boxed) return true;
        set_block(boxed);
        force_boxed_ints_ = true;
        auto saved = live_i64_;
        auto saved_fo = frame_owned_;
        auto saved_own = owned_;
        live_i64_.clear();
        {
            BoundSave keep_bounds{*this};
            if (!lower_boxed()) return false;
        }
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", after, 0, loc, std::nullopt});
        force_boxed_ints_ = false;
        live_i64_ = std::move(saved);
        frame_owned_ = std::move(saved_fo);
        owned_ = std::move(saved_own);
        set_block(after);
        return true;
    }

    // Emit an i64 rvalue. On deopt (overflow, boxed slot) branch to deopt.
    // Returns false if the shape is not unboxable (caller uses boxed path).
    // deopt_armed is set when some edge actually branches at deopt.
    bool emit_int_rvalue(const expr& e, ir::Value* out, std::uint32_t deopt,
                         const SourceLoc& loc, bool* deopt_armed = nullptr) {
        ir::Type ty{ir::Type::Kind::Int64, {}};
        return std::visit(ov{
            [&](const Constant& c) -> bool {
                const ConstBigInt* i = std::get_if<ConstBigInt>(&c.value.v);
                std::int64_t v;
                if (!i || !parse_i64(i->digits, &v)) return false;
                *out = cur()->fresh(ty);
                emit(ir::Instr{ir::Op::I64Const, {}, *out, Ownership::NotAnObject,
                               i->digits, 0, 0, loc, std::nullopt});
                return true;
            },
            [&](const Name& n) -> bool {
                auto it = locals_.find(n.id);
                if (it == locals_.end()) return false;
                auto lv = live_i64_.find(n.id);
                if (lv != live_i64_.end()) { *out = lv->second; return true; }
                if (!int_locals_.count(n.id)) return false;
                *out = cur()->fresh(ty);
                std::uint32_t okb = new_block("int.load.ok");
                ir::Instr in{ir::Op::IntLoad, {}, *out, Ownership::NotAnObject,
                             n.id, 0, 0, loc, make_landing_pad(loc)};
                in.has_imm = true;
                in.imm = it->second;
                in.target = okb;
                in.target_else = deopt;
                if (deopt_armed) *deopt_armed = true;
                emit(std::move(in));
                set_block(okb);
                return true;
            },
            [&](const BinOp& n) -> bool {
                ir::Op op;
                if (std::holds_alternative<Add>(n.op.v)) op = ir::Op::IntAddOvf;
                else if (std::holds_alternative<Sub>(n.op.v)) op = ir::Op::IntSubOvf;
                else if (std::holds_alternative<Mult>(n.op.v)) op = ir::Op::IntMulOvf;
                else return false;
                auto as_i64 = [&](const expr& e, std::int64_t* v) {
                    const Constant* c = std::get_if<Constant>(&e.v);
                    if (!c) return false;
                    const ConstBigInt* i = std::get_if<ConstBigInt>(&c->value.v);
                    return i && parse_i64(i->digits, v);
                };
                std::int64_t lv, rv, ovv;
                if (as_i64(*n.left, &lv) && as_i64(*n.right, &rv)) {
                    bool overflow = false;
                    if (op == ir::Op::IntAddOvf)
                        overflow = __builtin_add_overflow(lv, rv, &ovv);
                    else if (op == ir::Op::IntSubOvf)
                        overflow = __builtin_sub_overflow(lv, rv, &ovv);
                    else
                        overflow = __builtin_mul_overflow(lv, rv, &ovv);
                    if (!overflow) {
                        *out = cur()->fresh(ty);
                        emit(ir::Instr{ir::Op::I64Const, {}, *out, Ownership::NotAnObject,
                                       std::to_string(ovv), 0, 0, loc, std::nullopt});
                        return true;
                    }
                }
                ir::Value l, r;
                if (!emit_int_rvalue(*n.left, &l, deopt, loc, deopt_armed)) return false;
                if (!emit_int_rvalue(*n.right, &r, deopt, loc, deopt_armed)) return false;
                *out = cur()->fresh(ty);
                std::uint32_t okb = new_block("int.op.ok");
                ir::Instr in{op, {l, r}, *out, Ownership::NotAnObject,
                             "", 0, 0, loc, std::nullopt};
                in.target = okb;
                in.target_else = deopt;
                if (deopt_armed) *deopt_armed = true;
                std::int64_t blo, bhi;
                if (expr_i64_bounds(e, &blo, &bhi)) in.text = "nsw";
                emit(std::move(in));
                set_block(okb);
                return true;
            },
            [&](const UnaryOp& n) -> bool {
                if (std::holds_alternative<UAdd>(n.op.v))
                    return emit_int_rvalue(*n.operand, out, deopt, loc, deopt_armed);
                if (!std::holds_alternative<USub>(n.op.v)) return false;
                ir::Value x;
                if (!emit_int_rvalue(*n.operand, &x, deopt, loc, deopt_armed)) return false;
                *out = cur()->fresh(ty);
                std::uint32_t okb = new_block("int.neg.ok");
                ir::Instr in{ir::Op::IntNegOvf, {x}, *out, Ownership::NotAnObject,
                             "", 0, 0, loc, std::nullopt};
                in.target = okb;
                in.target_else = deopt;
                if (deopt_armed) *deopt_armed = true;
                emit(std::move(in));
                set_block(okb);
                return true;
            },
            [&](const auto&) -> bool { return false; },
        }, e.v);
    }

    // Overflow and a failed unbox re-lower this expression with the protocol.
    // The shape has no calls and no subscripts, so evaluating it again is the
    // same operation. force_boxed keeps that re-lower off the i64 path.
    ir::Value lower_int_expr_boxed(const expr& e, const SourceLoc& loc, bool* ok) {
        {
            bool gok = true;
            call_capi("pyc_rt_gil_acquire", {}, loc, &gok);
            if (!gok) { *ok = false; return {}; }
        }
        bool saved = force_boxed_ints_;
        force_boxed_ints_ = true;
        ir::Value obj = lower_expr(e, ok);
        force_boxed_ints_ = saved;
        return obj;
    }

    // i64 expression feeding `/` or float + − *. sitofp only inside
    // [-2**53, 2**53], inclusive. Outside that range, and on i64 overflow,
    // the object is the PyNumber_* result — not a sitofp of wrapped bits.
    bool emit_int_expr_fval(const expr& e, FVal* out, const SourceLoc& loc) {
        std::uint32_t deopt = new_block("iexpr.deopt");
        ir::Value iv;
        bool fast = emit_int_rvalue(e, &iv, deopt, loc, nullptr);
        out->pure = false;
        out->always_obj = false;
        out->from_int = true;
        out->int_ready = false;
        std::uint32_t inb = 0, outb = 0, done = 0;
        ir::Value dbl, ok1, h0, n0, ok0, h0b, zd, n1;
        if (!fast) {
            emit_br(deopt, loc);
        } else {
            done = new_block("iexpr.done");
            std::uint32_t mid = new_block("iexpr.hi");
            inb = new_block("iexpr.in");
            outb = new_block("iexpr.out");
            ir::Value lo = emit_i64(-kI64ExactDouble, loc);
            ir::Value hi = emit_i64(kI64ExactDouble, loc);
            ir::Value ge = emit_i64_cmp(iv, lo, /*sge*/ 5, loc);
            emit_condbr(ge, mid, outb, loc);
            set_block(mid);
            ir::Value le = emit_i64_cmp(iv, hi, /*sle*/ 1, loc);
            emit_condbr(le, inb, outb, loc);
            set_block(inb);
            dbl = emit_float_from_i64(iv, loc);
            ok1 = emit_i32(1, loc);
            h0 = emit_i32(0, loc);
            n0 = emit_null(loc);
            emit_br(done, loc);
            set_block(outb);
            ok0 = emit_i32(0, loc);
            h0b = emit_i32(0, loc);
            zd = emit_f64(0.0, loc);
            n1 = emit_null(loc);
            emit_br(done, loc);
        }
        set_block(deopt);
        bool bok = true;
        ir::Value obj = lower_int_expr_boxed(e, loc, &bok);
        if (!bok || !obj.valid()) return false;
        ir::Value okm = emit_i32(0, loc);
        ir::Value hm = emit_i32(1, loc);
        ir::Value zm = emit_f64(0.0, loc);
        ir::Value zim = emit_i64(0, loc);
        if (!fast) {
            out->ok = okm;
            out->has_obj = hm;
            out->dbl = zm;
            out->i64 = zim;
            out->obj = obj;
            return true;
        }
        std::uint32_t slow_from = static_cast<std::uint32_t>(blk_);
        emit_br(done, loc);
        forget(obj);
        set_block(done);
        out->ok = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                {ok1, ok0, okm}, {inb, outb, slow_from}, loc);
        out->has_obj = emit_kind_phi(ir::Type::Kind::Bool, Ownership::NotAnObject,
                                     {h0, h0b, hm}, {inb, outb, slow_from}, loc);
        out->dbl = emit_kind_phi(ir::Type::Kind::Float64, Ownership::NotAnObject,
                                 {dbl, zd, zm}, {inb, outb, slow_from}, loc);
        out->obj = emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                                 {n0, n1, obj}, {inb, outb, slow_from}, loc);
        out->i64 = emit_kind_phi(ir::Type::Kind::Int64, Ownership::NotAnObject,
                                 {iv, iv, zim}, {inb, outb, slow_from}, loc);
        return true;
    }

    // Int expression, or whatever emit_fval already accepts. A const i64
    // already inside the exact-double range has no ok bit. Under a boxed
    // re-lower the int stays an object so the float op takes PyNumber_*.
    bool emit_num_operand(const expr& e, FVal* out, const SourceLoc& loc) {
        if (is_int_expr(e) && !is_float_expr(e)) {
            if (force_boxed_ints_) {
                bool ok = true;
                ir::Value obj = lower_expr(e, &ok);
                if (!ok || !obj.valid()) return false;
                out->pure = false;
                out->always_obj = false;
                out->from_int = true;
                out->int_ready = false;
                out->ok = emit_i32(0, loc);
                out->has_obj = emit_i32(1, loc);
                out->dbl = emit_f64(0.0, loc);
                out->i64 = emit_i64(0, loc);
                out->obj = obj;
                return true;
            }
            std::int64_t cv = 0;
            if (const_int_exact(e, &cv))
                return emit_const_int_fval(cv, out, loc);
            if (const Name* n = std::get_if<Name>(&e.v))
                return emit_int_name_fval(n->id, out, loc);
            return emit_int_expr_fval(e, out, loc);
        }
        return emit_fval(e, out, loc);
    }

    bool try_store_int(const std::string& name, const expr& value,
                       const SourceLoc& loc) {
        if (force_boxed_ints_) return false;
        if (!int_locals_.count(name) || !class_ns_.empty()) return false;
        if (!is_int_expr(value)) return false;
        auto it = locals_.find(name);
        if (it == locals_.end()) return false;
        std::uint32_t deopt = new_block("int.deopt");
        ir::Value iv;
        if (!emit_int_rvalue(value, &iv, deopt, loc)) {
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", deopt, 0, loc, std::nullopt});
        } else {
            emit(ir::Instr{ir::Op::IntStore, {iv}, std::nullopt, Ownership::NotAnObject,
                           name, it->second, 0, loc, std::nullopt});
            if (loop_boxed_head()) {
                std::uint32_t fast_blk = (std::uint32_t)blk_;
                set_block(deopt);
                if (!redo_store_boxed(name, value, it->second, loc)) return false;
                if (!deopt_to_boxed_loop(loc)) return false;
                set_block(fast_blk);
                live_i64_[name] = iv;
                {
                    std::int64_t blo, bhi;
                    if (expr_i64_bounds(value, &blo, &bhi))
                        int_bounds_[name] = {blo, bhi};
                    else
                        int_bounds_.erase(name);
                }
                return true;
            }
        }
        std::uint32_t done = new_block("int.done");
        if (iv.valid()) {
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", done, 0, loc, std::nullopt});
        }
        set_block(deopt);
        if (!redo_store_boxed(name, value, it->second, loc)) return false;
        if (deopt_to_boxed_loop(loc)) {
            set_block(done);
            return true;
        }
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", done, 0, loc, std::nullopt});
        set_block(done);
        live_i64_.erase(name);
        return true;
    }

    bool redo_store_boxed(const std::string& name, const expr& value,
                          std::uint32_t slot, const SourceLoc& loc) {
        bool saved_fb = force_boxed_ints_;
        auto saved_live = live_i64_;
        force_boxed_ints_ = true;
        live_i64_.clear();
        bool ok = true;
        ir::Value boxed = lower_expr(value, &ok);
        force_boxed_ints_ = saved_fb;
        live_i64_ = std::move(saved_live);
        if (!ok) return false;
        emit(ir::Instr{ir::Op::StoreLocal, {boxed}, std::nullopt,
                       Ownership::NotAnObject, name, slot, 0, loc, std::nullopt});
        if (owns(boxed)) release(boxed, loc);
        return true;
    }

    bool lower_assign(const Assign& a) {
        if (a.targets.size() == 1) {
            if (const Name* nm = std::get_if<Name>(&a.targets[0].v)) {
                if (try_store_int(nm->id, *a.value, a.loc)) return true;
                if (can_store_float(nm->id, *a.value))
                    return try_store_float(nm->id, *a.value, a.loc);
            }
            // Value forwarding for a fixed-shape tuple unpack: `a, b = e1, e2`
            // with bare-name int-local targets and pure int-expression
            // elements stores each value straight into its slot -- the same
            // IR as `a = e1; b = e2`, with no tuple built and unpacked.
            // CPython evaluates every element before the first store; that
            // order is unobservable here because int expressions are pure
            // and no element reads a target -- the aliasing check keeps the
            // swap shape (`a, b = b, a`) on the tuple path, where
            // simultaneity is the semantics. The deopt paths below re-lower
            // pure expressions only. Stars, nested targets, non-int elements,
            // and non-int-local targets keep the build+unpack path.
            if (const Tuple* t = std::get_if<Tuple>(&a.targets[0].v)) {
                const Tuple* v = std::get_if<Tuple>(&a.value->v);
                if (v && t->elts.size() == v->elts.size()
                    && !force_boxed_ints_ && class_ns_.empty()) {
                    std::set<std::string> targets;
                    bool forward = true;
                    for (const expr& x : t->elts) {
                        const Name* nm = std::get_if<Name>(&x.v);
                        if (!nm || !int_locals_.count(nm->id)
                            || !locals_.count(nm->id)) { forward = false; break; }
                        targets.insert(nm->id);
                    }
                    if (forward) {
                        for (const expr& x : v->elts)
                            if (!is_int_expr(x)) { forward = false; break; }
                    }
                    if (forward) {
                        // No element may read a target name: a store must not
                        // feed a later element's value.
                        std::function<bool(const expr&)> hits =
                            [&](const expr& e) {
                                return std::visit(ov{
                                    [&](const Name& n) {
                                        return targets.count(n.id) > 0;
                                    },
                                    [&](const BinOp& b) {
                                        return b.left && b.right
                                            ? hits(*b.left) || hits(*b.right)
                                            : true;
                                    },
                                    [&](const UnaryOp& u) {
                                        return u.operand ? hits(*u.operand)
                                                         : true;
                                    },
                                    [&](const auto&) { return false; },
                                }, e.v);
                            };
                        for (const expr& x : v->elts)
                            if (hits(x)) { forward = false; break; }
                    }
                    if (forward) {
                        for (std::size_t i = 0; i < t->elts.size(); ++i) {
                            const Name* nm = std::get_if<Name>(&t->elts[i].v);
                            if (!nm || !try_store_int(nm->id, v->elts[i], a.loc))
                                return false;
                        }
                        return true;
                    }
                }
            }
        }
        bool ok = true;
        ir::Value v = lower_expr(*a.value, &ok);
        if (!ok) return false;
        // `a = b = 1` binds every target to the SAME object, left to right.
        for (std::size_t i = 0; i + 1 < a.targets.size(); ++i) {
            bool ok2 = true;
            store_target_keep(a.targets[i], v, a.loc, &ok2);
            if (!ok2) return false;
        }
        return store_target(a.targets.back(), v, a.loc);
    }

    // --- expressions -------------------------------------------------------

    std::vector<ir::Value> owned_;
    bool owns(const ir::Value& v) const {
        for (const ir::Value& o : owned_) if (o.id == v.id) return true;
        return false;
    }
    void mark_owned(const ir::Value& v) { owned_.push_back(v); }
    void emit_decref(const ir::Value& v, const SourceLoc& loc) {
        emit(ir::Instr{ir::Op::DecRef, {v}, std::nullopt,
                       Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
    }
    // Release and forget: a value released twice is a double free, so
    // ownership is dropped from the live set at the same moment.
    // Ownership transferred elsewhere: leave the live set with no decref.
    void forget(const ir::Value& v) {
        for (std::size_t i = 0; i < owned_.size(); ++i)
            if (owned_[i].id == v.id) { owned_.erase(owned_.begin() + (long)i); break; }
    }
    void release(const ir::Value& v, const SourceLoc& loc) {
        emit_decref(v, loc);
        for (std::size_t i = 0; i < owned_.size(); ++i)
            if (owned_[i].id == v.id) { owned_.erase(owned_.begin() + (long)i); break; }
    }

    // Value position: one IntBox, or PyNumber_* when the unbox or the i64
    // op fails. A bare name is not this shape; the caller leaves it a load.
    ir::Value lower_int_expr_value(const expr& e, bool* ok) {
        const SourceLoc loc = expr_loc(e);
        std::uint32_t deopt = new_block("ival.deopt");
        ir::Value iv;
        bool fast = emit_int_rvalue(e, &iv, deopt, loc, nullptr);
        if (!fast) {
            emit_br(deopt, loc);
            set_block(deopt);
            return lower_int_expr_boxed(e, loc, ok);
        }
        ir::Value boxed = emit_int_box(iv, loc);
        mark_owned(boxed);
        std::uint32_t done = new_block("ival.done");
        std::uint32_t fast_end = static_cast<std::uint32_t>(blk_);
        emit_br(done, loc);
        // The box does not exist on the protocol edge. Drop it from the pad
        // set before that edge builds one.
        forget(boxed);
        set_block(deopt);
        ir::Value obj = lower_int_expr_boxed(e, loc, ok);
        if (!*ok || !obj.valid()) { *ok = false; return {}; }
        std::uint32_t slow_end = static_cast<std::uint32_t>(blk_);
        emit_br(done, loc);
        forget(obj);
        set_block(done);
        return emit_kind_phi(ir::Type::Kind::Boxed, Ownership::Owned,
                             {boxed, obj}, {fast_end, slow_end}, loc);
    }

    // Value position of a float expression: one PyFloat_FromDouble on the
    // fast edge. The slow edge is the object PyNumber_* already produced.
    ir::Value lower_float_expr_value(const expr& e, bool* ok) {
        const SourceLoc loc = expr_loc(e);
        FVal v;
        if (!emit_fval(e, &v, loc)) {
            if (!diags_.had_error())
                *ok = err("internal: float expression did not lower",
                          "expression", loc);
            else
                *ok = false;
            return {};
        }
        return materialize(v, loc, ok);
    }

    ir::Value lower_expr(const expr& e, bool* ok) {
        ir::Value out;
        std::visit(ov{
            [&](const Constant& c) { out = lower_const(c, ok); },
            [&](const Name& n)     { out = lower_name(n, ok); },
            [&](const Call& c)     { out = lower_call(c, ok); },
            [&](const BinOp& b) {
                // Int before float: `i + j` is an int, not a sitofp.
                // A boxed re-lower must take the protocol, or the deopt
                // of `i + j` calls itself.
                if (!force_boxed_ints_ && is_int_expr(e)) {
                    out = lower_int_expr_value(e, ok);
                    return;
                }
                if (!force_boxed_ints_ && is_float_expr(e)) {
                    out = lower_float_expr_value(e, ok);
                    return;
                }
                out = lower_binop(b, ok);
            },
            [&](const BoolOp& n)        { out = lower_boolop(n, ok); },
            [&](const NamedExpr& n)     {
                out = lower_expr(*n.value, ok);
                if (!*ok) return;
                if (!std::holds_alternative<Name>(n.target->v)) {
                    *ok = unsupported("walrus with a non-name target", n.loc);
                    return;
                }
                // The value is BOTH bound and yielded, so the store must not
                // consume our reference -- the expression still evaluates to it.
                store_name_keep(std::get<Name>(n.target->v).id, out, n.loc);
            },
            [&](const UnaryOp& n) {
                if (!force_boxed_ints_ && is_int_expr(e)) {
                    out = lower_int_expr_value(e, ok);
                    return;
                }
                if (!force_boxed_ints_ && is_float_expr(e)) {
                    out = lower_float_expr_value(e, ok);
                    return;
                }
                out = lower_unaryop(n, ok);
            },
            [&](const Lambda& n)        { out = lower_lambda(n, ok); },
            [&](const IfExp& n)         { out = lower_ifexp(n, ok); },
            [&](const Dict& n)          { out = lower_dict(n, ok); },
            [&](const Set& n)           { out = lower_set(n, ok); },
            [&](const ListComp& n)      { out = lower_comp(n.generators, &*n.elt, nullptr, "list", n.loc, ok); },
            [&](const SetComp& n)       { out = lower_comp(n.generators, &*n.elt, nullptr, "set", n.loc, ok); },
            [&](const DictComp& n)      { out = lower_comp(n.generators, &*n.value, &*n.key, "dict", n.loc, ok); },
            [&](const GeneratorExp& n)  { out = lower_genexp(n, ok); },
            [&](const Await& n)         { *ok = unsupported("await", n.loc); },
            [&](const Yield& n)         { *ok = unsupported("yield", n.loc); },
            [&](const YieldFrom& n)     { *ok = unsupported("yield from", n.loc); },
            [&](const Compare& n)       { out = lower_compare(n, ok); },
            [&](const FormattedValue& n){ out = lower_formatted(n, ok); },
            [&](const JoinedStr& n)     { out = lower_joined(n, ok); },
            [&](const TemplateStr& n)   { out = lower_template(n, ok); },
            [&](const Interpolation& n) { out = lower_interpolation(n, ok); },
            [&](const Attribute& n)     { out = lower_attribute(n, ok); },
            [&](const Subscript& n)     { out = lower_subscript(n, ok); },
            [&](const Starred& n) {
                ir::Value v = lower_expr(*n.value, ok);
                if (!*ok) return;
                out = call_capi("pyc_rt_star_annotation", {v}, n.loc, ok, {v});
                if (*ok) mark_owned(out);
            },
            [&](const List& n)          { out = lower_sequence(n.elts, "PyList", n.loc, ok); },
            [&](const Tuple& n)         { out = lower_sequence(n.elts, "PyTuple", n.loc, ok); },
            [&](const Slice& n)         { out = lower_slice(n, ok); },
        }, e.v);
        return out;
    }

    ir::Value lower_const_tuple(const std::vector<ConstantValue>& items,
                                const SourceLoc& loc, bool* ok) {
        ir::Value seq = call_capi_imm("PyTuple_New", {},
                                      (std::int64_t)items.size(), 0, loc, ok);
        if (!*ok) return {};
        mark_owned(seq);
        for (std::size_t i = 0; i < items.size(); ++i) {
            ir::Value v = lower_const_value(items[i], loc, ok);
            if (!*ok) return {};
            call_capi_imm("PyTuple_SetItem", {seq, v}, (std::int64_t)i, 1, loc, ok);
            if (!*ok) return {};
        }
        return seq;
    }

    ir::Value lower_const_value(const ConstantValue& cv, const SourceLoc& loc,
                                bool* ok) {
        if (const ConstTuple* t = std::get_if<ConstTuple>(&cv.v))
            return lower_const_tuple(t->items, loc, ok);
        if (const ConstFrozenSet* f = std::get_if<ConstFrozenSet>(&cv.v)) {
            ir::Value tup = lower_const_tuple(f->items, loc, ok);
            if (!*ok) return {};
            ir::Value out = call_capi("PyFrozenSet_New", {tup}, loc, ok, {tup});
            if (*ok) mark_owned(out);
            return out;
        }
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        ir::Instr in{ir::Op::ConstNone, {}, out, Ownership::Owned, "", 0, 0,
                     loc, std::nullopt};
        std::visit(ov{
            [&](const ConstBigInt& v) { in.op = ir::Op::ConstInt;   in.text = v.digits; },
            [&](const ConstFloat& v)  {
                in.op = ir::Op::ConstFloat;
                char buf[64];
                std::snprintf(buf, sizeof buf, "%.17g", v.value);
                in.text = buf;
            },
            [&](const ConstStr& v)    { in.op = ir::Op::ConstStr;   in.text = v.value; },
            [&](const ConstBytes& v)  { in.op = ir::Op::ConstBytes; in.text = v.value; },
            [&](const ConstBool& v)   { in.op = ir::Op::ConstBool;  in.text = v.value ? "True" : "False"; },
            [&](const ConstNone&)     { in.op = ir::Op::ConstNone; },
            [&](const ConstEllipsis&) { in.op = ir::Op::ConstEllipsis; },
            [&](const ConstComplex& v) {
                in.op = ir::Op::ConstComplex;
                char buf[80];
                std::snprintf(buf, sizeof buf, "%.17g %.17g", v.real, v.imag);
                in.text = buf;
            },
            [&](const ConstTuple&) {},
            [&](const ConstFrozenSet&) {},
        }, cv.v);
        emit(std::move(in));
        mark_owned(out);
        return out;
    }

    ir::Value lower_const(const Constant& c, bool* ok) {
        return lower_const_value(c.value, c.loc, ok);
    }

    ir::Value lower_name(const Name& n, bool* ok) {
        // __debug__ is a compile-time constant, not a builtins lookup.
        if (n.id == "__debug__" && !locals_.count(n.id) && !cells_.count(n.id)) {
            ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstBool, {}, out, Ownership::Owned, "True",
                           0, 0, n.loc, std::nullopt});
            mark_owned(out);
            *ok = true;
            return out;
        }
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        const std::string id = (locals_.count(n.id) || cells_.count(n.id))
                                   ? n.id : mangle_ident(n.id);
        ir::Value tp_val;
        for (auto eit = type_param_env_.rbegin(); eit != type_param_env_.rend(); ++eit) {
            auto fit = eit->find(n.id);
            if (fit != eit->end()) { tp_val = fit->second; break; }
        }
        if (tp_val.valid() && class_ns_.empty()) {
            out = call_capi("pyc_rt_newref", {tp_val}, n.loc, ok);
            if (*ok) mark_owned(out);
            return out;
        }
        // comp-only names are fast slots for the comprehension and globals
        // everywhere else. A load here must not see the slot.
        const bool comp_slot = comp_fast_.count(id) > 0;
        if (comp_only_.count(id) && !comp_slot) {
            if (!class_ns_.empty()) {
                emit(ir::Instr{ir::Op::LoadClassName, {class_ns_.back()}, out,
                               Ownership::Owned, id, 0, 0, n.loc,
                               make_landing_pad(n.loc)});
            } else {
                emit(ir::Instr{ir::Op::LoadGlobal, {}, out, Ownership::Owned,
                               id, 0, 0, n.loc, make_landing_pad(n.loc)});
            }
            mark_owned(out);
            *ok = true;
            return out;
        }
        auto cit = cells_.find(id);
        if (cit != cells_.end() && class_ns_.empty()) {
            ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned, id,
                           cit->second, 0, n.loc, make_landing_pad(n.loc)});
            mark_owned(cell);
            // Compare against the RESOLVED spelling: the freevar table carries
            // the published (possibly mangled) name, and the body spells the
            // raw one. Comparing raw against mangled read the cell without
            // dereferencing it -- the raw cell leaked to the caller.
            bool is_free = false;
            for (const std::string& fv : cur()->freevars)
                if (fv == id) { is_free = true; break; }
            ir::Instr cg{ir::Op::CellGet, {cell}, out, Ownership::Owned, id,
                         0, 0, n.loc, make_landing_pad(n.loc)};
            cg.imm = is_free ? 1 : 0;
            cg.has_imm = true;
            emit(std::move(cg));
            release(cell, n.loc);
            mark_owned(out);
            *ok = true;
            return out;
        }
        auto it = locals_.find(id);
        if (it != locals_.end() && cit == cells_.end()) {
            // May raise UnboundLocalError: a local read before assignment is
            // an error, not a fallback to the global of the same name.
            emit(ir::Instr{ir::Op::LoadLocal, {}, out, Ownership::Owned,
                           id, it->second, 0, n.loc, make_landing_pad(n.loc)});
        } else if (!class_ns_.empty()) {
            if (tp_val.valid()) {
                ir::Value key = const_str(id, n.loc);
                out = call_capi("pyc_rt_ns_or", {class_ns_.back(), key, tp_val},
                                n.loc, ok, {key});
                if (*ok) mark_owned(out);
                return out;
            }
            if (!class_nonlocals_.empty() && class_nonlocals_.back().count(n.id)
                && cit != cells_.end()) {
                ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned, n.id,
                               cit->second, 0, n.loc, make_landing_pad(n.loc)});
                mark_owned(cell);
                ir::Instr cg{ir::Op::CellGet, {cell}, out, Ownership::Owned, n.id,
                             0, 0, n.loc, make_landing_pad(n.loc)};
                cg.imm = 1;
                cg.has_imm = true;
                emit(std::move(cg));
                release(cell, n.loc);
                mark_owned(out);
                *ok = true;
                return out;
            }
            if (!class_globals_.empty() && class_globals_.back().count(n.id)) {
                emit(ir::Instr{ir::Op::LoadGlobal, {}, out, Ownership::Owned,
                               id, 0, 0, n.loc, make_landing_pad(n.loc)});
                mark_owned(out);
                *ok = true;
                return out;
            }
            // LOAD_FROM_DICT_OR_DEREF: class namespace first, then the
            // enclosing cell, then globals. locals()["x"]=43 must win over
            // the closure (issue 17853).
            std::vector<ir::Value> args{class_ns_.back()};
            if (cit != cells_.end()) {
                ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned, n.id,
                               cit->second, 0, n.loc, make_landing_pad(n.loc)});
                mark_owned(cell);
                args.push_back(cell);
            }
            emit(ir::Instr{ir::Op::LoadClassName, args, out,
                           Ownership::Owned, id, 0, 0, n.loc,
                           make_landing_pad(n.loc)});
            if (args.size() > 1 && owns(args[1])) release(args[1], n.loc);
            mark_owned(out);
            *ok = true;
            return out;
        } else {
            emit(ir::Instr{ir::Op::LoadGlobal, {}, out, Ownership::Owned,
                           id, 0, 0, n.loc, make_landing_pad(n.loc)});
        }
        mark_owned(out);
        *ok = true;
        return out;
    }

    // super(__class__, self): __class__ from the implicit closure cell, self
    // from local slot 0 -- the first parameter of the enclosing method.
    ir::Value lower_super_zero(const Call& c, bool* ok) {
        ir::Value fn = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::LoadGlobal, {}, fn, Ownership::Owned, "super",
                       0, 0, c.loc, make_landing_pad(c.loc)});
        mark_owned(fn);
        std::uint32_t cslot = cells_["__class__"];
        ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned, "__class__",
                       cslot, 0, c.loc, make_landing_pad(c.loc)});
        mark_owned(cell);
        ir::Value klass = call_capi("pyc_rt_super_classcell", {cell}, c.loc, ok, {cell});
        if (!*ok) return {};
        mark_owned(klass);
        if (cur()->params.empty()) { *ok = true; return {}; }
        Name selfn{cur()->params[0], Load{}, c.loc};
        ir::Value self = lower_name(selfn, ok);
        if (!*ok) return {};
        ir::Value out = call_capi("pyc_rt_call_super0", {fn, klass, self}, c.loc, ok,
                                  {fn, klass, self});
        if (!*ok) return {};
        mark_owned(out);
        *ok = true;
        return out;
    }

    // Single-clause non-async `sum(<genexpr>)` becomes a native accumulator
    // (`lower_genexp_sum`) when the callee really is the builtin. The name
    // alone is not enough: a local, a cell, a class-body binding, or a
    // global rebound to something else is a normal call (I1). The check is
    // runtime identity against builtins['sum'], after the callee load, so
    // evaluation order matches CPython.
    //
    // A boxed accumulator was slower than warmup bytecode (sum of
    // range(2e7), -O2, 3.86s versus CPython 1.21s), so the default stays
    // the two-call ceval warmup. The i64 range sum is faster than that
    // bytecode (once-called, -O2, N=20_000_000: 0.63–0.66s versus
    // CPython 1.19s). Only that shape sets Function::direct_native, so
    // a once-called function runs the native body on call 1. Every
    // other function still warms up.
    ir::Value try_lower_fused_genexp(const Call& c, bool* ok) {
        if (c.args.size() != 1 || !c.keywords.empty()) return {};
        const GeneratorExp* g = std::get_if<GeneratorExp>(&c.args[0].v);
        if (!g || g->generators.size() != 1) return {};
        for (const auto& cl : g->generators) if (cl.is_async) return {};
        const Name* nm = std::get_if<Name>(&c.func->v);
        if (!nm || nm->id != "sum") return {};
        // Nested inside an outer fused sum: a second synthetic function in
        // that loop's unwind pads does not dominate. Real generator.
        if (in_fused_loop_) return {};
        // A local or closure cell named sum is not the builtin, and a class
        // body looks the name up in the namespace under construction first.
        if (locals_.count("sum") || cells_.count("sum") || !class_ns_.empty())
            return {};

        ir::Value fn = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::LoadGlobal, {}, fn, Ownership::Owned, "sum",
                       0, 0, c.loc, make_landing_pad(c.loc)});
        mark_owned(fn);
        ir::Value is_sum = call_capi("pyc_rt_is_builtin_sum", {fn}, c.loc, ok);
        if (!*ok) return {};

        std::uint32_t fuse_b = new_block("sum.fuse");
        std::uint32_t slow_b = new_block("sum.slow");
        std::uint32_t join_b = new_block("sum.join");
        emit(ir::Instr{ir::Op::CondBr, {is_sum}, std::nullopt,
                       Ownership::NotAnObject, "", fuse_b, slow_b, c.loc,
                       std::nullopt});
        auto at_branch = owned_;

        set_block(fuse_b);
        release(fn, c.loc);
        ir::Value fused = lower_genexp_sum(*g, ok);
        if (!*ok) return {};
        if (!fused.valid()) {
            *ok = err("fused sum produced no value", "generator expressions", c.loc);
            return {};
        }
        std::uint32_t fe = (std::uint32_t)blk_;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", join_b, 0, c.loc, std::nullopt});

        owned_ = at_branch;
        set_block(slow_b);
        ir::Value gen = lower_genexp(*g, ok);
        if (!*ok) return {};
        ir::Value slow = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> args{fn, gen};
        std::vector<ir::Value> saved = args;
        emit(ir::Instr{ir::Op::CallObject, std::move(args), slow, Ownership::Owned,
                       "", 0, 0, c.loc, make_landing_pad(c.loc)});
        for (const ir::Value& a : saved) if (owns(a)) release(a, c.loc);
        mark_owned(slow);
        std::uint32_t se = (std::uint32_t)blk_;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", join_b, 0, c.loc, std::nullopt});

        set_block(join_b);
        owned_ = at_branch;
        forget(fn);
        return emit_phi({fused, slow}, {fe, se}, c.loc);
    }

    // Draining a genexpr into a native list/set, then applying the consumer.
    // "list"/"set" return the materialised object; everything else drives the
    // builtin (looked up by name, so a shadowed builtin still works) on it.
    ir::Value lower_genexp_collect(const GeneratorExp& n, const std::string& consumer,
                                   const ir::Value& sep, bool* ok) {
        const char* kind = (consumer == "set") ? "set" : "list";
        // The outermost iterable is evaluated HERE (this frame), eagerly, so its
        // exception fires at the call site -- exactly as CPython does for the
        // sync GET_ITER before any element is taken (I1).
        ir::Value colv = lower_comp(n.generators, &*n.elt, nullptr, kind, n.loc, ok,
                                   /*allow_inline=*/false);
        if (!*ok) return {};
        if (consumer == "list" || consumer == "set") {
            mark_owned(colv);
            return colv;
        }
        if (consumer == "join") {
            // sep.join(genexpr): PyUnicode_Join does not steal, so sep and the
            // materialised list are released via the consume list below.
            // call_capi returns the result it just defined -- use it, not a
            // fresh value (returning an unassigned fresh value is how a
            // generator would silently produce garbage).
            ir::Value out = call_capi("PyUnicode_Join", {sep, colv}, n.loc, ok, {sep, colv});
            mark_owned(out);
            return out;
        }
        // Any other consumer: drive the builtin on the materialised collection.
        ir::Value fn = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::LoadGlobal, {}, fn, Ownership::Owned, consumer,
                       0, 0, n.loc, make_landing_pad(n.loc)});
        mark_owned(fn);
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> args{fn, colv};
        std::vector<ir::Value> saved = args;
        emit(ir::Instr{ir::Op::CallObject, std::move(args), out, Ownership::Owned, "",
                       0, 0, n.loc, make_landing_pad(n.loc)});
        for (const auto& a : saved) if (owns(a)) release(a, n.loc);
        mark_owned(out);
        return out;
    }

    // any/all over a genexpr: a running short-circuit accumulator. No list can be
    // built first (short-circuit must stop advancing), so the for/if nest is
    // lowered as its own synthetic-frame loop. `found`/`val` record the first
    // deciding element; on loop exhaustion the init value (False for any, True
    // for all) is returned, matching CPython's all()/any() on an empty.
    ir::Value lower_genexp_anyall(const GeneratorExp& n, bool is_any, bool* ok) {
        const comprehension& g = n.generators[0];
        std::vector<std::string> vars;
        for (const comprehension& c : n.generators) {
            if (c.is_async) { *ok = err("async generators", "generator expressions", n.loc); return {}; }
            collect_target_names(*c.target, vars);
        }
        std::set<std::string> bound(vars.begin(), vars.end());
        std::set<std::string> captured;
        free_locals(*n.elt, bound, captured);
        for (const comprehension& c : n.generators) {
            for (const expr& cond : c.ifs) free_locals(cond, bound, captured);
            free_locals(*c.target, bound, captured);
            if (&c != &n.generators[0]) free_locals(*c.iter, bound, captured);
        }
        std::vector<std::string> caps(captured.begin(), captured.end());

        ir::Value seq = lower_expr(*g.iter, ok);
        if (!*ok) return {};
        ir::Value it = call_capi("PyObject_GetIter", {seq}, n.loc, ok, {seq});
        if (!*ok) return {};
        mark_owned(it);

        std::vector<ir::Value> capvals;
        std::vector<std::string> cell_caps;
        for (const std::string& c : caps) {
            ir::Value v = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            auto it2 = locals_.find(c);
            emit(ir::Instr{ir::Op::LoadLocal, {}, v, Ownership::Owned, c,
                           it2->second, 0, n.loc, make_landing_pad(n.loc)});
            mark_owned(v);
            capvals.push_back(v);
            if (cells_.count(c)) cell_caps.push_back(c);
        }

        std::vector<std::string> params{".0"};
        for (const std::string& c : caps) params.push_back(c);
        // Loop vars get their OWN fast-local slots (exactly like lower_comp),
        // so a loop-var cell lands at ITS slot and can never collide with the
        // iterator .0 -- which is what made a later boxed short-circuit return
        // (a tuple) corrupt the frame's iterator slot and crash. Only the vars
        // the element or a guard actually reads late become cells.
        std::vector<std::string> locals = params;
        for (const std::string& x : vars) locals.push_back(x);
        locals.push_back(".val");
        std::string fname = std::string("<anyallcomp>");
        FnScope sc = begin_function(fname, params, locals);
        quiet_locs_ = true;
        for (const std::string& c : cell_caps) cells_[c] = locals_[c];
        std::set<std::string> nested;
        for (const std::string& r : nested_reads_expr(*n.elt)) nested.insert(r);
        for (const comprehension& c : n.generators)
            for (const expr& cond : c.ifs)
                for (const std::string& r : nested_reads_expr(cond)) nested.insert(r);
        for (const std::string& x : vars) {
            if (!nested.count(x) || cells_.count(x)) continue;
            cells_[x] = locals_[x];
            ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::CellNew, {}, cell, Ownership::Owned, x,
                           0, 0, n.loc, make_landing_pad(n.loc)});
            mark_owned(cell);
            emit(ir::Instr{ir::Op::StoreLocal, {cell}, std::nullopt,
                           Ownership::NotAnObject, x, locals_[x], 0, n.loc,
                           std::nullopt});
            release(cell, n.loc);
        }
        bool bok = true;
        // .val starts as the empty-consumer result: the True/False singleton
        // (PyBool_FromLong returns the singleton, so all()/any() on an empty
        // prints exactly as CPython does -- never "1"/"0").
        ir::Value init_val = call_capi_imm("PyBool_FromLong", {}, is_any ? 0 : 1,
                                           0, n.loc, &bok);
        // store_name releases an owned value. A second release double-frees
        // it. True/False are immortal, so the extra decref used to hide here,
        // the same way the fused sum's initial zero did.
        if (bok) {
            mark_owned(init_val);
            store_name(".val", init_val, n.loc);
        }
        if (bok) {
            ir::Value it0 = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, it0, Ownership::Owned, ".0",
                           0, 0, n.loc, make_landing_pad(n.loc)});
            mark_owned(it0); forget(it0);
            frame_owned_.push_back(it0);
            quiet_locs_ = false;

            std::function<bool(std::size_t, const ir::Value&)> nest =
                [&](std::size_t gi, const ir::Value& iter_v) -> bool {
                    const comprehension& gg = n.generators[gi];
                    std::uint32_t head = new_block("anyall.head");
                    std::uint32_t body = new_block("anyall.body");
                    std::uint32_t done = new_block("anyall.done");
                    std::uint32_t back = new_block("anyall.back");
                    std::uint32_t taken = new_block("anyall.taken");
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                                   "", head, 0, n.loc, std::nullopt});
                    set_block(head);
                    ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                    emit(ir::Instr{ir::Op::IterNext, {iter_v}, item, Ownership::Owned,
                                   "", body, done, expr_loc(*gg.iter),
                                   make_landing_pad(expr_loc(*gg.iter))});
                    set_block(body);
                    mark_owned(item);
                    if (!store_target(*gg.target, item, n.loc)) return false;
                    for (const expr& cond : gg.ifs) {
                        ir::Value t = lower_predicate(cond, &bok);
                        if (!bok) return false;
                        std::uint32_t keep = new_block("anyall.keep");
                        emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt,
                                       Ownership::NotAnObject, "", keep, back, n.loc,
                                       std::nullopt});
                        set_block(keep);
                    }
                    if (gi + 1 < n.generators.size()) {
                        ir::Value sub = lower_expr(*n.generators[gi + 1].iter, &bok);
                        if (!bok) return false;
                        ir::Value subit = call_capi("PyObject_GetIter", {sub}, n.loc,
                                                    &bok, {sub});
                        if (!bok) return false;
                        mark_owned(subit); forget(subit);
                        frame_owned_.push_back(subit);
                        if (!nest(gi + 1, subit)) return false;
                        frame_owned_.pop_back();
                        emit_decref(subit, n.loc);
                    } else {
                         // leaf: short-circuit on the first deciding element.
                         // Evaluate the elt value ONCE, then test its
                         // truthiness. CPython's any()/all() return the
                         // TRUE/FALSE singleton that decided -- never the
                         // element's own value -- so we box that test (t),
                         // not elt_val, into .val.
                         ir::Value elt_val = lower_expr(*n.elt, &bok);
                         if (!bok) return false;
                         ir::Value t = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
                         emit(ir::Instr{ir::Op::IsTrue, {elt_val}, t,
                                      Ownership::NotAnObject, "PyObject_IsTrue",
                                      0, 0, n.loc, make_landing_pad(n.loc)});
                         // any: take on truthy; all: take on falsy (swap edges).
                         emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt,
                                      Ownership::NotAnObject, "",
                                      is_any ? taken : back,
                                      is_any ? back : taken, n.loc,
                                      std::nullopt});
                         set_block(taken);
                         // .val = the deciding TRUE/FALSE singleton.
                         // any() short-circuits on a truthy elt -> True;
                         // all() short-circuits on a falsy elt -> False.
                         // box_bool(t) yields True when t=1, False when
                         // t=0; store_name releases rb, and we release
                         // elt_val once below (mirroring the old store).
                         ir::Value rb = box_bool(t, n.loc, &bok);
                         if (!bok) return false;
                         store_name(".val", rb, n.loc);
                         if (owns(elt_val)) release(elt_val, n.loc);
                         emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                                      "", done, 0, n.loc, std::nullopt});
                    }
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                                   "", back, 0, n.loc, std::nullopt});
                    set_block(back);
                    emit_backedge(head, n.loc);
                    set_block(done);
                    return true;
                };

            bok = nest(0, it0);
            if (bok) {
                frame_owned_.pop_back();
                emit_decref(it0, n.loc);
                // .val holds the result on every path: the init singleton when
                // the loop exhausted, or the deciding TRUE/FALSE singleton
                // when one element short-circuited. LoadLocal returns it as an
                // owned ref.
                ir::Value val = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::LoadLocal, {}, val, Ownership::Owned,
                               ".val", (std::uint32_t)(locals.size() - 1), 0, n.loc,
                               make_landing_pad(n.loc)});
                emit(ir::Instr{ir::Op::Return, {val}, std::nullopt,
                               Ownership::NotAnObject, "", 0, 0, n.loc, std::nullopt});
            }
        }
        std::size_t idx = end_function(sc);
        if (!bok) { *ok = false; return {}; }

        ir::Value fnv = make_function_value(idx, fname, n.loc);
        std::vector<ir::Value> args{fnv, it};
        for (const ir::Value& c : capvals) args.push_back(c);
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> saved = args;
        emit(ir::Instr{ir::Op::CallObject, args, out, Ownership::Owned, "",
                       0, 0, n.loc, make_landing_pad(n.loc)});
        for (const ir::Value& a : saved) if (owns(a)) release(a, n.loc);
        mark_owned(out);
        *ok = true;
        return out;
    }

    // `sum(<int> for <name> in range(...))` with no filter: the index and the
    // accumulator stay i64, and the only PyLong is the returned total (or the
    // overflow tail). Anything else keeps the boxed `<sumcomp>` drain.
    // `range` is still guarded; a failed guard calls `range` in THIS frame so
    // the exception stays at the sum. Bounds that do not fit, and a zero
    // step, fail the guard and take that call.
    bool sum_range_i64_elt(const GeneratorExp& n,
                           const std::set<std::string>& lambda_captured,
                           std::string* tvar, bool* elt_const,
                           std::int64_t* elt_k) const {
        if (n.generators.size() != 1) return false;
        const comprehension& g = n.generators[0];
        if (!g.ifs.empty() || g.is_async || !g.target || !g.iter) return false;
        const Name* tn = std::get_if<Name>(&g.target->v);
        if (!tn || lambda_captured.count(tn->id)) return false;
        const Call* c = std::get_if<Call>(&g.iter->v);
        if (!c || c->args.empty() || c->args.size() > 3 || !c->keywords.empty())
            return false;
        const Name* f = std::get_if<Name>(&c->func->v);
        if (!f || f->id != "range") return false;
        for (const expr& a : c->args)
            if (std::holds_alternative<Starred>(a.v)) return false;
        *tvar = tn->id;
        if (const Name* e = std::get_if<Name>(&n.elt->v)) {
            if (e->id != tn->id) return false;
            *elt_const = false;
            return true;
        }
        if (const Constant* k = std::get_if<Constant>(&n.elt->v)) {
            const ConstBigInt* i = std::get_if<ConstBigInt>(&k->value.v);
            if (!i || !parse_i64(i->digits, elt_k)) return false;
            *elt_const = true;
            return true;
        }
        return false;
    }

    // Syntactic float-element predicate for the float-fusion gate (Stage A).
    // Purely structural -- no type inference. An arith tree of */+/- over
    // subscripts, names, and constants. It decides WHICH shapes to attempt;
    // correctness comes from build_float_sumcomp's runtime checks + boxed
    // fallback (I2), never from this predicate.
    bool is_float_elt_syntax(const expr& e) const {
        if (std::holds_alternative<Subscript>(e.v)
            || std::holds_alternative<Name>(e.v)
            || std::holds_alternative<Constant>(e.v))
            return true;
        if (const UnaryOp* u = std::get_if<UnaryOp>(&e.v)) {
            if (!u->operand) return false;
            if (!std::holds_alternative<UAdd>(u->op.v)
                && !std::holds_alternative<USub>(u->op.v))
                return false;
            return is_float_elt_syntax(*u->operand);
        }
        if (const BinOp* b = std::get_if<BinOp>(&e.v)) {
            if (!b->left || !b->right) return false;
            if (!std::holds_alternative<Add>(b->op.v)
                && !std::holds_alternative<Sub>(b->op.v)
                && !std::holds_alternative<Mult>(b->op.v))
                return false;
            return is_float_elt_syntax(*b->left) && is_float_elt_syntax(*b->right);
        }
        return false;
    }

    // True if the element tree reads through at least one Subscript. Required
    // by the float gate for I2: a pure int/const element would lower through
    // emit_fval's int-ready path to a double with NO runtime check, silently
    // diverging from CPython's int sum. A Subscript leaf forces FloatUnbox,
    // whose miss edge drains to the boxed path, so the element's float-ness is
    // decided at runtime, not here.
    bool contains_subscript(const expr& e) const {
        if (std::holds_alternative<Subscript>(e.v)) return true;
        if (const UnaryOp* u = std::get_if<UnaryOp>(&e.v))
            return u->operand && contains_subscript(*u->operand);
        if (const BinOp* b = std::get_if<BinOp>(&e.v))
            return (b->left && contains_subscript(*b->left))
                || (b->right && contains_subscript(*b->right));
        return false;
    }

    // Float element gate: the float sibling of sum_range_i64_elt. Same shape
    // gate (one clause, no ifs, not async, Name target, range(...) iter); the
    // element must be a */+/- BinOp over arith leaves with at least one
    // Subscript (see contains_subscript). Returns the loop-var name. The i64
    // fusion takes precedence in the dispatch, so a loop-var/const element
    // never reaches here. See notes/float-fusion-c-design.md.
    bool sum_range_float_elt(const GeneratorExp& n,
                             const std::set<std::string>& lambda_captured,
                             std::string* tvar) const {
        if (n.generators.size() != 1) return false;
        const comprehension& g = n.generators[0];
        if (!g.ifs.empty() || g.is_async || !g.target || !g.iter) return false;
        const Name* tn = std::get_if<Name>(&g.target->v);
        if (!tn || lambda_captured.count(tn->id)) return false;
        const Call* c = std::get_if<Call>(&g.iter->v);
        if (!c || c->args.empty() || c->args.size() > 3 || !c->keywords.empty())
            return false;
        const Name* f = std::get_if<Name>(&c->func->v);
        if (!f || f->id != "range") return false;
        for (const expr& a : c->args)
            if (std::holds_alternative<Starred>(a.v)) return false;
        const BinOp* b = std::get_if<BinOp>(&n.elt->v);
        if (!b || !b->left || !b->right) return false;
        if (!std::holds_alternative<Add>(b->op.v)
            && !std::holds_alternative<Sub>(b->op.v)
            && !std::holds_alternative<Mult>(b->op.v))
            return false;
        if (!is_float_elt_syntax(*b->left) || !is_float_elt_syntax(*b->right))
            return false;
        if (!contains_subscript(*n.elt)) return false;
        *tvar = tn->id;
        return true;
    }

    // Native i64 `<sumcomp>` for the shape above. `rfn` / `rargs` were
    // evaluated in the caller; RangeGuard here only fills this function's
    // range slots. On overflow the total so far is boxed and the rest of
    // the range is drained with PyNumber_Add, from the next index, so the
    // sum does not wrap and does not restart.
    ir::Value build_i64_sumcomp(const GeneratorExp& n, const std::string& tvar,
                                bool elt_const, std::int64_t elt_k,
                                const std::vector<std::string>& caps,
                                const std::vector<ir::Value>& capvals,
                                const std::vector<std::string>& cell_caps,
                                ir::Value rfn, const std::vector<ir::Value>& rargs,
                                bool* ok) {
        std::vector<std::string> params{".rf"};
        for (std::size_t i = 0; i < rargs.size(); ++i)
            params.push_back(".r" + std::to_string(i));
        for (const std::string& c : caps) params.push_back(c);
        std::vector<std::string> locals = params;
        locals.push_back(tvar);
        locals.push_back(".acc");
        locals.push_back(".box");
        FnScope sc = begin_function("<sumcomp>", params, locals);
        quiet_locs_ = true;
        int_locals_.insert(".box");
        cur()->int_locals.insert(".box");
        for (const std::string& c : cell_caps) cells_[c] = locals_[c];
        const std::uint32_t box_slot = locals_[".box"];
        const std::uint32_t acc_slot = locals_[".acc"];
        const SourceLoc loc = n.loc;
        const SourceLoc iterloc = expr_loc(*n.generators[0].iter);
        bool saved_fused = in_fused_loop_;
        in_fused_loop_ = true;

        auto load_p = [&](const std::string& name, bool* bok) -> ir::Value {
            auto it = locals_.find(name);
            ir::Value v = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, v, Ownership::Owned, name,
                           it->second, 0, loc, make_landing_pad(loc)});
            mark_owned(v);
            *bok = true;
            return v;
        };
        auto box_i64 = [&](ir::Value iv, bool* bok) -> ir::Value {
            emit(ir::Instr{ir::Op::IntStore, {iv}, std::nullopt,
                           Ownership::NotAnObject, ".box", box_slot, 0, loc,
                           std::nullopt});
            ir::Value b = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, b, Ownership::Owned, ".box",
                           box_slot, 0, loc, make_landing_pad(loc)});
            mark_owned(b);
            *bok = true;
            return b;
        };
        auto ret_boxed = [&](ir::Value v) {
            emit(ir::Instr{ir::Op::Return, {v}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
        };

        bool bok = true;
        ir::Value fn = load_p(".rf", &bok);
        std::vector<ir::Value> argsv;
        for (std::size_t i = 0; i < rargs.size() && bok; ++i)
            argsv.push_back(load_p(".r" + std::to_string(i), &bok));
        std::uint32_t rid = range_n_++;
        ir::Value g = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        if (bok) {
            std::vector<ir::Value> ga{fn};
            ga.insert(ga.end(), argsv.begin(), argsv.end());
            ir::Instr rg{ir::Op::RangeGuard, std::move(ga), g,
                         Ownership::NotAnObject, "", rid, 0, iterloc, std::nullopt};
            rg.has_imm = true;
            rg.imm = (std::int64_t)rargs.size();
            emit(std::move(rg));
        }
        std::uint32_t native_b = new_block("sum.i64.n");
        std::uint32_t boxed_b = new_block("sum.i64.b");
        if (bok) {
            emit(ir::Instr{ir::Op::CondBr, {g}, std::nullopt,
                           Ownership::NotAnObject, "", native_b, boxed_b,
                           iterloc, std::nullopt});
        }
        auto held = owned_;
        auto held_frame = frame_owned_;

        // Failed guard: the same callee and arguments, in this frame only as
        // a backstop. The caller already took this path when the guard failed
        // there, so this arm is the rebound-during-call case.
        set_block(boxed_b);
        owned_ = held;
        if (bok) {
            ir::Value seq = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            std::vector<ir::Value> cargs{fn};
            cargs.insert(cargs.end(), argsv.begin(), argsv.end());
            std::vector<ir::Value> saved = cargs;
            emit(ir::Instr{ir::Op::CallObject, std::move(cargs), seq,
                           Ownership::Owned, "", 0, 0, iterloc,
                           make_landing_pad(iterloc)});
            mark_owned(seq);
            for (const ir::Value& a : saved) if (owns(a)) release(a, iterloc);
            ir::Value it = call_capi("PyObject_GetIter", {seq}, iterloc, &bok, {seq});
            if (bok) {
                mark_owned(it); forget(it);
                frame_owned_.push_back(it);
                quiet_locs_ = false;
                ir::Value acc0 = call_capi_imm("PyLong_FromLong", {}, 0, 0, loc, &bok);
                if (bok) {
                    mark_owned(acc0);
                    store_name(".acc", acc0, loc);
                }
                std::uint32_t head = new_block("sum.i64.bh");
                std::uint32_t body = new_block("sum.i64.bb");
                std::uint32_t done = new_block("sum.i64.bd");
                std::uint32_t back = new_block("sum.i64.bback");
                if (bok) {
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                   Ownership::NotAnObject, "", head, 0, iterloc,
                                   std::nullopt});
                    set_block(head);
                    { bool pok = true;
                      call_capi("pyc_rt_periodic", {}, iterloc, &pok);
                      if (!pok) bok = false; }
                    ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                    emit(ir::Instr{ir::Op::IterNext, {it}, item, Ownership::Owned,
                                   "", body, done, iterloc, make_landing_pad(iterloc)});
                    set_block(body);
                    mark_owned(item);
                    if (bok && !store_target(*n.generators[0].target, item, loc))
                        bok = false;
                    ir::Value elt = bok ? lower_expr(*n.elt, &bok) : ir::Value{};
                    ir::Value acc;
                    if (bok) {
                        acc = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                        emit(ir::Instr{ir::Op::LoadLocal, {}, acc, Ownership::Owned,
                                       ".acc", acc_slot, 0, loc, make_landing_pad(loc)});
                        mark_owned(acc);
                        ir::Value sum = call_capi("PyNumber_Add", {acc, elt}, loc,
                                                  &bok, {acc, elt});
                        if (bok) { mark_owned(sum); store_name(".acc", sum, loc); }
                    }
                    if (bok) {
                        emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                       Ownership::NotAnObject, "", back, 0, loc,
                                       std::nullopt});
                        set_block(back);
                        emit_backedge(head, iterloc);
                        set_block(done);
                        if (!frame_owned_.empty()) frame_owned_.pop_back();
                        emit_decref(it, iterloc);
                        ir::Value ret = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                        emit(ir::Instr{ir::Op::LoadLocal, {}, ret, Ownership::Owned,
                                       ".acc", acc_slot, 0, loc, make_landing_pad(loc)});
                        ret_boxed(ret);
                    }
                }
            }
        }

        set_block(native_b);
        owned_ = held;
        frame_owned_ = held_frame;
        quiet_locs_ = false;
        if (bok) {
            for (const ir::Value& a : argsv) if (owns(a)) release(a, iterloc);
            if (owns(fn)) release(fn, iterloc);
            ir::Type i64ty{ir::Type::Kind::Int64, {}};
            ir::Value stop = cur()->fresh(i64ty);
            ir::Instr rbe{ir::Op::RangeBound, {}, stop, Ownership::NotAnObject,
                          "e", 0, 0, iterloc, std::nullopt};
            rbe.has_imm = true;
            rbe.imm = (std::int64_t)rid;
            emit(std::move(rbe));
            // The guard already stored the start into this function's range
            // slot. RangeNext loads that slot; it is not an SSA value here.
            ir::Value acc0 = cur()->fresh(i64ty);
            emit(ir::Instr{ir::Op::I64Const, {}, acc0, Ownership::NotAnObject,
                           "0", 0, 0, loc, std::nullopt});
            std::uint32_t pre = (std::uint32_t)blk_;
            std::uint32_t head = new_block("sum.i64.h");
            std::uint32_t body = new_block("sum.i64.body");
            std::uint32_t okb = new_block("sum.i64.ok");
            std::uint32_t deopt = new_block("sum.i64.deopt");
            std::uint32_t done = new_block("sum.i64.done");
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", head, 0, iterloc, std::nullopt});
            set_block(head);
            ir::Value acc = cur()->fresh(i64ty);
            { bool pok = true;
              call_capi("pyc_rt_periodic", {}, iterloc, &pok);
              if (!pok) bok = false; }
            ir::Value iv = cur()->fresh(i64ty);
            ir::Instr nxt{ir::Op::RangeNext, {stop}, iv, Ownership::NotAnObject,
                          "", body, done, iterloc, std::nullopt};
            nxt.has_imm = true;
            nxt.imm = (std::int64_t)rid;
            emit(std::move(nxt));
            set_block(body);
            ir::Value elt = iv;
            if (elt_const) {
                elt = cur()->fresh(i64ty);
                emit(ir::Instr{ir::Op::I64Const, {}, elt, Ownership::NotAnObject,
                               std::to_string(elt_k), 0, 0, loc, std::nullopt});
            }
            ir::Value sumv = cur()->fresh(i64ty);
            ir::Instr ad{ir::Op::IntAddOvf, {acc, elt}, sumv,
                         Ownership::NotAnObject, "", 0, 0, loc, std::nullopt};
            ad.target = okb;
            ad.target_else = deopt;
            emit(std::move(ad));
            set_block(okb);
            std::uint32_t ok_end = (std::uint32_t)blk_;
            emit_backedge(head, iterloc);
            {
                ir::Instr sp{ir::Op::Phi, {acc0, sumv}, acc, Ownership::NotAnObject,
                             "", 0, 0, loc, std::nullopt};
                sp.phi_blocks = {pre, ok_end};
                cur()->blocks[head].instrs.insert(cur()->blocks[head].instrs.begin(),
                                                  std::move(sp));
            }
            // box_i64 mark_owns the PyLong. ret_boxed leaves it in owned_, and
            // every later loud instruction builds a pad from that set. The
            // overflow arm does not flow through `done`, so a pad there would
            // decref a phi that does not dominate it ("Instruction does not
            // dominate all uses").
            auto owned_at_done = owned_;
            auto frame_at_done = frame_owned_;
            set_block(done);
            ir::Value boxed = box_i64(acc, &bok);
            if (bok) ret_boxed(boxed);

            // acc is the total BEFORE this index. Add this element as a
            // PyLong, then drain range(next, stop, step).
            owned_ = owned_at_done;
            frame_owned_ = frame_at_done;
            set_block(deopt);
            if (bok) {
                ir::Value ba = box_i64(acc, &bok);
                ir::Value be = bok ? box_i64(elt, &bok) : ir::Value{};
                ir::Value bsum;
                if (bok) {
                    bsum = call_capi("PyNumber_Add", {ba, be}, loc, &bok, {ba, be});
                    if (bok) {
                        mark_owned(bsum);
                        store_name(".acc", bsum, loc);
                    }
                }
                ir::Value nxt_i = cur()->fresh(i64ty);
                ir::Value stp = cur()->fresh(i64ty);
                ir::Value ste = cur()->fresh(i64ty);
                if (bok) {
                    ir::Instr a{ir::Op::RangeBound, {}, nxt_i, Ownership::NotAnObject,
                                "i", 0, 0, loc, std::nullopt};
                    a.has_imm = true; a.imm = (std::int64_t)rid; emit(std::move(a));
                    ir::Instr b{ir::Op::RangeBound, {}, stp, Ownership::NotAnObject,
                                "e", 0, 0, loc, std::nullopt};
                    b.has_imm = true; b.imm = (std::int64_t)rid; emit(std::move(b));
                    ir::Instr c{ir::Op::RangeBound, {}, ste, Ownership::NotAnObject,
                                "p", 0, 0, loc, std::nullopt};
                    c.has_imm = true; c.imm = (std::int64_t)rid; emit(std::move(c));
                }
                ir::Value nb, sb, pb, rf;
                if (bok) {
                    nb = box_i64(nxt_i, &bok);
                    sb = bok ? box_i64(stp, &bok) : ir::Value{};
                    pb = bok ? box_i64(ste, &bok) : ir::Value{};
                    rf = bok ? load_p(".rf", &bok) : ir::Value{};
                }
                if (bok) {
                    ir::Value seq = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                    std::vector<ir::Value> cargs{rf, nb, sb, pb};
                    std::vector<ir::Value> saved = cargs;
                    emit(ir::Instr{ir::Op::CallObject, std::move(cargs), seq,
                                   Ownership::Owned, "", 0, 0, loc,
                                   make_landing_pad(loc)});
                    mark_owned(seq);
                    for (const ir::Value& a : saved) if (owns(a)) release(a, loc);
                    ir::Value it = call_capi("PyObject_GetIter", {seq}, loc, &bok, {seq});
                    if (bok) {
                        mark_owned(it); forget(it);
                        frame_owned_.push_back(it);
                        std::uint32_t h2 = new_block("sum.i64.th");
                        std::uint32_t b2 = new_block("sum.i64.tb");
                        std::uint32_t d2 = new_block("sum.i64.td");
                        std::uint32_t k2 = new_block("sum.i64.tk");
                        emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                       Ownership::NotAnObject, "", h2, 0, loc,
                                       std::nullopt});
                        set_block(h2);
                        { bool pok = true;
                          call_capi("pyc_rt_periodic", {}, loc, &pok);
                          if (!pok) bok = false; }
                        ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                        emit(ir::Instr{ir::Op::IterNext, {it}, item, Ownership::Owned,
                                       "", b2, d2, loc, make_landing_pad(loc)});
                        set_block(b2);
                        mark_owned(item);
                        if (bok && !store_target(*n.generators[0].target, item, loc))
                            bok = false;
                        ir::Value ev = bok ? lower_expr(*n.elt, &bok) : ir::Value{};
                        if (bok) {
                            ir::Value cur_a = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                            emit(ir::Instr{ir::Op::LoadLocal, {}, cur_a, Ownership::Owned,
                                           ".acc", acc_slot, 0, loc, make_landing_pad(loc)});
                            mark_owned(cur_a);
                            ir::Value ns = call_capi("PyNumber_Add", {cur_a, ev}, loc,
                                                     &bok, {cur_a, ev});
                            if (bok) { mark_owned(ns); store_name(".acc", ns, loc); }
                            emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                           Ownership::NotAnObject, "", k2, 0, loc,
                                           std::nullopt});
                            set_block(k2);
                            emit_backedge(h2, iterloc);
                            set_block(d2);
                            if (!frame_owned_.empty()) frame_owned_.pop_back();
                            emit_decref(it, loc);
                            ir::Value ret = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                            emit(ir::Instr{ir::Op::LoadLocal, {}, ret, Ownership::Owned,
                                           ".acc", acc_slot, 0, loc, make_landing_pad(loc)});
                            ret_boxed(ret);
                        }
                    }
                }
            }
        }

        in_fused_loop_ = saved_fused;
        if (bok) cur()->direct_native = true;
        std::size_t idx = end_function(sc);
        if (!bok) { *ok = false; return {}; }
        ir::Value fnv = make_function_value(idx, "<sumcomp>", n.loc);
        std::vector<ir::Value> call{fnv, rfn};
        call.insert(call.end(), rargs.begin(), rargs.end());
        for (const ir::Value& c : capvals) call.push_back(c);
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> saved = call;
        emit(ir::Instr{ir::Op::CallObject, std::move(call), out, Ownership::Owned,
                       "", 0, 0, n.loc, make_landing_pad(n.loc)});
        for (const ir::Value& a : saved) if (owns(a)) release(a, n.loc);
        mark_owned(out);
        *ok = true;
        return out;
    }

    // --- Stage B prototype: specialized matmul element-read -------------
    //
    // The float fusion's general element path (emit_fval -> lower_expr for
    // the subscripts) boxes the loop var per element, chases four
    // pyc_rt_load_local calls, four ListGet ops and two FloatUnbox ops
    // through the owned-temporary machinery. Measured on the N=1000
    // matmul pin: 3202B instr / 133s, 3.9x the baseline -- the profile
    // puts the cost in this inline codegen, not the helper calls. A
    // matmul element is structurally fixed: a BinOp over two
    // nested-subscript sides, one level of each side keyed by the loop
    // var. These helpers lower exactly that shape to two ListGet2Float
    // ops: the loop-var level keyed by the raw i64 (no IntBox, no store),
    // the other level by the captured boxed object, every level
    // exact-checked by one runtime call each, no intermediate reference,
    // and the bases/boxed keys hoisted out of the loop.
    //
    // I2: the shape match is syntactic; correctness comes from the
    // helper's runtime checks -- any miss branches to the boxed drain,
    // which re-lowers the element and restores CPython semantics. Any
    // shape that does not match exactly falls back to the general
    // emit_fval path (never a wrong value).

    struct MmSide {
        std::string base;     // Name of the outer list (a plain local)
        std::string boxed;    // Name of the non-loop-var key (a plain local)
        bool k_first = false; // true: L[k][boxed]; false: L[boxed][k]
    };

    // Subscript(Subscript(base, keyA), keyB) with all three Names and
    // exactly one of keyA/keyB the loop var. No slices, no starred, no
    // deeper chains: anything else is a miss (the general path takes it).
    bool match_mm_side(const expr& e, const std::string& tvar,
                       MmSide* s) const {
        const Subscript* outer = std::get_if<Subscript>(&e.v);
        if (!outer || !outer->value || !outer->slice) return false;
        const Subscript* inner = std::get_if<Subscript>(&outer->value->v);
        if (!inner || !inner->value || !inner->slice) return false;
        const Name* base = std::get_if<Name>(&inner->value->v);
        const Name* ka = std::get_if<Name>(&inner->slice->v);
        const Name* kb = std::get_if<Name>(&outer->slice->v);
        if (!base || !ka || !kb) return false;
        const bool a_tvar = (ka->id == tvar);
        const bool b_tvar = (kb->id == tvar);
        if (a_tvar == b_tvar) return false;
        s->base = base->id;
        if (a_tvar) { s->boxed = kb->id; s->k_first = true; }
        else        { s->boxed = ka->id; s->k_first = false; }
        return true;
    }

    // The full matmul element: BinOp(Mult/Add/Sub) over two
    // match_mm_side operands. Every name must be a plain local of the
    // current function -- a cell capture needs CellGet per access, which
    // the general path handles. Fills the two sides and the element's
    // float op.
    bool match_mm_shape(const expr& elt, const std::string& tvar,
                        MmSide* ls, MmSide* rs, ir::Op* fop) const {
        const BinOp* b = std::get_if<BinOp>(&elt.v);
        if (!b || !b->left || !b->right) return false;
        if (std::holds_alternative<Mult>(b->op.v))      *fop = ir::Op::FloatMul;
        else if (std::holds_alternative<Add>(b->op.v))  *fop = ir::Op::FloatAdd;
        else if (std::holds_alternative<Sub>(b->op.v))  *fop = ir::Op::FloatSub;
        else return false;
        if (!match_mm_side(*b->left, tvar, ls)) return false;
        if (!match_mm_side(*b->right, tvar, rs)) return false;
        auto plain = [&](const std::string& name) {
            return locals_.count(name) != 0 && !cells_.count(name);
        };
        return plain(ls->base) && plain(ls->boxed)
            && plain(rs->base) && plain(rs->boxed);
    }

    // One side: Subscript(Subscript(base, kA), kB) -> one ListGet2Float.
    // base_v/boxed_v are the hoisted loads; k is the raw i64 loop counter.
    // *dbl is the op result (defined on the hit edge, loaded from
    // %float.scratch by codegen). A miss branches to `miss` -- the boxed
    // drain; the helper sets no exception (I2).
    void emit_mm_side_read(const MmSide& s, const ir::Value& base_v,
                           const ir::Value& boxed_v, const ir::Value& k,
                           std::uint32_t target, std::uint32_t miss,
                           const SourceLoc& loc, ir::Value* dbl) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Float64, {}});
        ir::Instr op{ir::Op::ListGet2Float,
                     s.k_first ? std::vector<ir::Value>{base_v, k, boxed_v}
                               : std::vector<ir::Value>{base_v, boxed_v, k},
                     out, Ownership::NotAnObject, "", 0, 0, loc, std::nullopt};
        op.has_imm = true;
        op.imm = s.k_first ? 1 : 0;
        op.target = target;
        op.target_else = miss;
        emit(std::move(op));
        *dbl = out;
    }

    // The specialized element-read: the two side reads plus the element
    // op. On success blk_ is `okb` and *elt_dbl is the element's double;
    // every miss edge goes to `deopt`. Emits nothing and returns false
    // when a hoisted value is missing (defensive: the hoist and the match
    // are driven by the same syntactic decision, so this cannot happen in
    // practice); the caller then lowers through the general path.
    bool emit_mm_elt(const MmSide& ls, const MmSide& rs, ir::Op fop,
                     const std::vector<std::pair<std::string, ir::Value>>& hoisted,
                     const ir::Value& k, std::uint32_t okb,
                     std::uint32_t deopt, const SourceLoc& loc,
                     ir::Value* elt_dbl) {
        auto find = [&](const std::string& name) -> ir::Value {
            for (const auto& [hn, hv] : hoisted)
                if (hn == name) return hv;
            return {};
        };
        ir::Value ab = find(ls.base), ak = find(ls.boxed);
        ir::Value bb = find(rs.base), bk = find(rs.boxed);
        if (!ab.valid() || !ak.valid() || !bb.valid() || !bk.valid())
            return false;
        // FloatUnbox/ListGet2Float write through %float.scratch; codegen
        // allocates that alloca only when float_locals is non-empty. The
        // sentinel is an alloca flag, not a frame local (same insert the
        // general path makes).
        if (cur()->float_locals.empty())
            cur()->float_locals.insert(".pyc.float.scratch");
        // Side 1 in the body block; its hit edge is h1. Side 2 in h1; its
        // hit edge is okb. Each result is used one edge after its block,
        // mirroring FloatUnbox's target-edge load.
        std::uint32_t h1 = new_block("flt.mm.h1");
        ir::Value d1;
        emit_mm_side_read(ls, ab, ak, k, h1, deopt, loc, &d1);
        set_block(h1);
        ir::Value d2;
        emit_mm_side_read(rs, bb, bk, k, okb, deopt, loc, &d2);
        set_block(okb);
        *elt_dbl = emit_f64_op(fop, {d1, d2}, loc);
        return true;
    }

    // Native float `<sumcomp>` for the float-fusion shape (Stage A). `rfn` /
    // `rargs` were evaluated in the caller; RangeGuard here only fills this
    // function's range slots. The accumulator is a scalar double; each element
    // is read through the gated direct load (ListGet + FloatUnbox) via
    // emit_fval. A failed guard or a read miss drains the rest of the range
    // with boxed PyNumber_Add, and an empty range returns the int 0 that
    // CPython's sum() seed is -- so the result is CPython's `sum` for every
    // input, never a wrong value (I2). FloatAdd is not a terminator: there is
    // no overflow edge, only the element-read miss. See
    // notes/float-fusion-c-design.md.
    ir::Value build_float_sumcomp(const GeneratorExp& n, const std::string& tvar,
                                  const std::vector<std::string>& caps,
                                  const std::vector<ir::Value>& capvals,
                                  const std::vector<std::string>& cell_caps,
                                  ir::Value rfn, const std::vector<ir::Value>& rargs,
                                  bool* ok) {
        std::vector<std::string> params{".rf"};
        for (std::size_t i = 0; i < rargs.size(); ++i)
            params.push_back(".r" + std::to_string(i));
        for (const std::string& c : caps) params.push_back(c);
        std::vector<std::string> locals = params;
        locals.push_back(tvar);
        locals.push_back(".acc");
        FnScope sc = begin_function("<sumcomp>", params, locals);
        quiet_locs_ = true;
        // FloatUnbox writes through %float.scratch. Codegen allocates that
        // alloca only when float_locals is non-empty. The sentinel is an
        // alloca flag, not a frame local, so leaf rules and co_varnames stay
        // put -- the same insert try_aug_subscript_float / emit_unbox_val make.
        if (cur()->float_locals.empty())
            cur()->float_locals.insert(".pyc.float.scratch");
        for (const std::string& c : cell_caps) cells_[c] = locals_[c];
        const std::uint32_t acc_slot = locals_[".acc"];
        const SourceLoc loc = n.loc;
        const SourceLoc iterloc = expr_loc(*n.generators[0].iter);
        bool saved_fused = in_fused_loop_;
        in_fused_loop_ = true;

        // Stage B prototype: decide up front (purely syntactic + name
        // resolution, so deterministic) whether the element takes the
        // specialized matmul read. The hoisted loads in the native arm and
        // the body emission both follow this one decision. mm_hoisted is
        // filled there: the loop-invariant base/key loads the two
        // ListGet2Float ops read instead of chasing pyc_rt_load_local per
        // element.
        MmSide mm_l, mm_r;
        ir::Op mm_fop{};
        const bool mm_shape =
            match_mm_shape(*n.elt, tvar, &mm_l, &mm_r, &mm_fop);
        std::vector<std::pair<std::string, ir::Value>> mm_hoisted;

        auto load_p = [&](const std::string& name, bool* bok) -> ir::Value {
            auto it = locals_.find(name);
            ir::Value v = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, v, Ownership::Owned, name,
                           it->second, 0, loc, make_landing_pad(loc)});
            mark_owned(v);
            *bok = true;
            return v;
        };
        auto ret_boxed = [&](ir::Value v) {
            emit(ir::Instr{ir::Op::Return, {v}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
        };

        bool bok = true;
        ir::Value fn = load_p(".rf", &bok);
        std::vector<ir::Value> argsv;
        for (std::size_t i = 0; i < rargs.size() && bok; ++i)
            argsv.push_back(load_p(".r" + std::to_string(i), &bok));
        std::uint32_t rid = range_n_++;
        ir::Value g = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
        if (bok) {
            std::vector<ir::Value> ga{fn};
            ga.insert(ga.end(), argsv.begin(), argsv.end());
            ir::Instr rg{ir::Op::RangeGuard, std::move(ga), g,
                         Ownership::NotAnObject, "", rid, 0, iterloc, std::nullopt};
            rg.has_imm = true;
            rg.imm = (std::int64_t)rargs.size();
            emit(std::move(rg));
        }
        std::uint32_t native_b = new_block("sum.flt.n");
        std::uint32_t boxed_b = new_block("sum.flt.b");
        if (bok) {
            emit(ir::Instr{ir::Op::CondBr, {g}, std::nullopt,
                           Ownership::NotAnObject, "", native_b, boxed_b,
                           iterloc, std::nullopt});
        }
        auto held = owned_;
        auto held_frame = frame_owned_;

        // Failed guard: the same callee and arguments, in this frame only as
        // a backstop. The caller already took this path when the guard failed
        // there, so this arm is the rebound-during-call case. .acc is seeded
        // with the int 0 CPython's sum() starts from and advanced with
        // PyNumber_Add, so an empty range returns 0 and the first step is
        // 0 + e0, bit-for-bit CPython.
        set_block(boxed_b);
        owned_ = held;
        if (bok) {
            ir::Value seq = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            std::vector<ir::Value> cargs{fn};
            cargs.insert(cargs.end(), argsv.begin(), argsv.end());
            std::vector<ir::Value> saved = cargs;
            emit(ir::Instr{ir::Op::CallObject, std::move(cargs), seq,
                           Ownership::Owned, "", 0, 0, iterloc,
                           make_landing_pad(iterloc)});
            mark_owned(seq);
            for (const ir::Value& a : saved) if (owns(a)) release(a, iterloc);
            ir::Value it = call_capi("PyObject_GetIter", {seq}, iterloc, &bok, {seq});
            if (bok) {
                mark_owned(it); forget(it);
                frame_owned_.push_back(it);
                quiet_locs_ = false;
                ir::Value acc0 = call_capi_imm("PyLong_FromLong", {}, 0, 0, loc, &bok);
                if (bok) {
                    mark_owned(acc0);
                    store_name(".acc", acc0, loc);
                }
                std::uint32_t head = new_block("sum.flt.bh");
                std::uint32_t body = new_block("sum.flt.bb");
                std::uint32_t done = new_block("sum.flt.bd");
                std::uint32_t back = new_block("sum.flt.bback");
                if (bok) {
                    emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                   Ownership::NotAnObject, "", head, 0, iterloc,
                                   std::nullopt});
                    set_block(head);
                    { bool pok = true;
                      call_capi("pyc_rt_periodic", {}, iterloc, &pok);
                      if (!pok) bok = false; }
                    ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                    emit(ir::Instr{ir::Op::IterNext, {it}, item, Ownership::Owned,
                                   "", body, done, iterloc, make_landing_pad(iterloc)});
                    set_block(body);
                    mark_owned(item);
                    if (bok && !store_target(*n.generators[0].target, item, loc))
                        bok = false;
                    ir::Value elt = bok ? lower_expr(*n.elt, &bok) : ir::Value{};
                    ir::Value acc;
                    if (bok) {
                        acc = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                        emit(ir::Instr{ir::Op::LoadLocal, {}, acc, Ownership::Owned,
                                       ".acc", acc_slot, 0, loc, make_landing_pad(loc)});
                        mark_owned(acc);
                        ir::Value sum = call_capi("PyNumber_Add", {acc, elt}, loc,
                                                  &bok, {acc, elt});
                        if (bok) { mark_owned(sum); store_name(".acc", sum, loc); }
                    }
                    if (bok) {
                        emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                       Ownership::NotAnObject, "", back, 0, loc,
                                       std::nullopt});
                        set_block(back);
                        emit_backedge(head, iterloc);
                        set_block(done);
                        if (!frame_owned_.empty()) frame_owned_.pop_back();
                        emit_decref(it, iterloc);
                        ir::Value ret = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                        emit(ir::Instr{ir::Op::LoadLocal, {}, ret, Ownership::Owned,
                                       ".acc", acc_slot, 0, loc, make_landing_pad(loc)});
                        ret_boxed(ret);
                    }
                }
            }
        }

        set_block(native_b);
        owned_ = held;
        frame_owned_ = held_frame;
        quiet_locs_ = false;
        if (bok) {
            for (const ir::Value& a : argsv) if (owns(a)) release(a, iterloc);
            if (owns(fn)) release(fn, iterloc);
            ir::Type f64ty{ir::Type::Kind::Float64, {}};
            ir::Value stop = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            ir::Instr rbe{ir::Op::RangeBound, {}, stop, Ownership::NotAnObject,
                          "e", 0, 0, iterloc, std::nullopt};
            rbe.has_imm = true;
            rbe.imm = (std::int64_t)rid;
            emit(std::move(rbe));
            // The guard already stored the start into this function's range
            // slot. RangeNext loads that slot; it is not an SSA value here.
            ir::Value acc0 = emit_f64(0.0, loc);
            ir::Value ran0 = emit_i32(0, loc);
            // Stage B prototype: hoist the loop-invariant base/key loads
            // out of the loop. The specialized element-read needs the two
            // list bases and their boxed keys as SSA values; loading them
            // per element would cost four pyc_rt_load_local calls plus
            // their ownership churn per iteration. Each is owned here and
            // released on EVERY loop exit (done entry, deopt entry); the
            // owned_at_done snapshot below strips them so a pad built
            // after that restore cannot re-release an already-released
            // reference.
            if (bok && mm_shape) {
                const std::string names[4] = {mm_l.base, mm_l.boxed,
                                              mm_r.base, mm_r.boxed};
                for (const std::string& nm : names) {
                    bool seen = false;
                    for (const auto& [hn, hv] : mm_hoisted)
                        if (hn == nm) { seen = true; break; }
                    if (seen) continue;
                    auto lit = locals_.find(nm);
                    ir::Value hv =
                        cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                    emit(ir::Instr{ir::Op::LoadLocal, {}, hv, Ownership::Owned,
                                   nm, lit->second, 0, loc,
                                   make_landing_pad(loc)});
                    mark_owned(hv);
                    mm_hoisted.emplace_back(nm, hv);
                }
            }
            std::uint32_t pre = (std::uint32_t)blk_;
            std::uint32_t head = new_block("sum.flt.h");
            std::uint32_t body = new_block("sum.flt.body");
            std::uint32_t okb = new_block("sum.flt.ok");
            std::uint32_t deopt = new_block("sum.flt.deopt");
            std::uint32_t done = new_block("sum.flt.done");
            std::uint32_t full = new_block("sum.flt.full");
            std::uint32_t empty = new_block("sum.flt.empty");
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", head, 0, iterloc, std::nullopt});
            set_block(head);
            ir::Value acc = cur()->fresh(f64ty);
            // ran: whether the body ever executed. An empty range must return
            // the int 0 CPython's sum() seed is, not FloatBox(0.0): 0.0 and 0
            // print differently and sum([]) is an int.
            ir::Value ran = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
            { bool pok = true;
              call_capi("pyc_rt_periodic", {}, iterloc, &pok);
              if (!pok) bok = false; }
            ir::Value iv = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            ir::Instr nxt{ir::Op::RangeNext, {stop}, iv, Ownership::NotAnObject,
                          "", body, done, iterloc, std::nullopt};
            nxt.has_imm = true;
            nxt.imm = (std::int64_t)rid;
            // Same condition as the plain for-loop path: a range call with
            // <= 2 arguments has step 1 by syntax, and RangeGuard has
            // already rejected anything but the builtin range with int
            // args at runtime, so codegen may emit the plain +1 step
            // (icmp/expect/br + add nsw) instead of the generic
            // step-sign/overflow-clamp path that reloads .p per element.
            // With 3 args the step is runtime data and the generic path
            // stays. Overflow cannot occur on the step-1 path: taking
            // requires c < e <= INT64_MAX, so c + 1 <= INT64_MAX.
            if (rargs.size() <= 2) nxt.text = "1";
            emit(std::move(nxt));
            set_block(body);
            // Stage B prototype: try the specialized matmul element-read
            // first. It bypasses emit_fval entirely -- no IntBox(k), no
            // per-element store, no general lower_expr: two ListGet2Float
            // ops (one per side) branch straight to okb (hit) / deopt
            // (miss), keyed by the raw i64 loop counter. Any other shape
            // takes the general path below, unchanged.
            FVal ev;
            ir::Value elt_dbl;
            bool spec = false;
            if (bok && mm_shape)
                spec = emit_mm_elt(mm_l, mm_r, mm_fop, mm_hoisted, iv,
                                   okb, deopt, loc, &elt_dbl);
            if (!spec && bok) {
                // The elt reads the loop var by name: box k once and store
                // it so emit_fval / lower_expr can resolve it. store_name
                // consumes kb.
                ir::Value kb = emit_int_box(iv, loc);
                mark_owned(kb);
                store_name(tvar, kb, loc);
                if (!emit_fval(*n.elt, &ev, loc)) {
                    if (!diags_.had_error())
                        err("internal: float element did not lower", "sum", loc);
                    bok = false;
                }
                if (bok) {
                    branch_all_ok({ev.ok}, okb, deopt, loc);
                    elt_dbl = ev.dbl;
                }
            }
            if (bok) {
                set_block(okb);
                std::uint32_t ok_end = (std::uint32_t)blk_;
                ir::Value newacc =
                    emit_f64_op(ir::Op::FloatAdd, {acc, elt_dbl}, loc);
                ir::Value ran1 = emit_i32(1, loc);
                // ev.always_obj is false for the gated BinOp shape, so this is
                // a no-op; ev.obj is null on this edge regardless.
                fast_drop(ev, loc);
                emit_backedge(head, iterloc);
                {
                    ir::Instr sp{ir::Op::Phi, {acc0, newacc}, acc,
                                 Ownership::NotAnObject, "", 0, 0, loc, std::nullopt};
                    sp.phi_blocks = {pre, ok_end};
                    cur()->blocks[head].instrs.insert(
                        cur()->blocks[head].instrs.begin(), std::move(sp));
                    ir::Instr rp{ir::Op::Phi, {ran0, ran1}, ran,
                                 Ownership::NotAnObject, "", 0, 0, loc, std::nullopt};
                    rp.phi_blocks = {pre, ok_end};
                    cur()->blocks[head].instrs.insert(
                        cur()->blocks[head].instrs.begin(), std::move(rp));
                }
                // box/ret discipline as the i64 builder: ret_boxed leaves the
                // box in owned_, and the drain arm does not flow through done,
                // so a pad built after set_block(deopt) would decref a value
                // that does not dominate it. Save and restore around the arms.
                auto owned_at_done = owned_;
                auto frame_at_done = frame_owned_;
                // Stage B: the hoisted loads are released on EVERY loop exit
                // (done entry, deopt entry), so strip them from the snapshot
                // the arms restore -- a pad built after that restore would
                // otherwise re-release an already-released reference.
                for (const auto& [hn, hv] : mm_hoisted)
                    for (std::size_t i = 0; i < owned_at_done.size(); ++i)
                        if (owned_at_done[i].id == hv.id) {
                            owned_at_done.erase(owned_at_done.begin()
                                                + (long)i);
                            break;
                        }
                // ev.obj is null on the fast edge and not defined on the empty
                // path; the done-side pads must not reference it.
                forget(ev.obj);
                set_block(done);
                // Stage B: release the hoisted loads on the loop-exit path.
                // owned_ still lists them here (the strip was on the copy),
                // so release() emits the decrefs and drops them from the live
                // set; the full/empty arms' pads then cannot see them.
                for (const auto& [hn, hv] : mm_hoisted)
                    if (owns(hv)) release(hv, loc);
                emit_condbr(ran, full, empty, loc);
                set_block(full);
                ir::Value boxed = emit_float_box(acc, loc);
                mark_owned(boxed);
                ret_boxed(boxed);

                owned_ = owned_at_done;
                frame_owned_ = frame_at_done;
                forget(ev.obj);
                set_block(empty);
                ir::Value zero =
                    call_capi_imm("PyLong_FromLong", {}, 0, 0, loc, &bok);
                if (bok) { mark_owned(zero); ret_boxed(zero); }

                // Read miss: acc is the total BEFORE this index and this
                // element was never accumulated. Drop the slow-path product
                // emit_fval captured, add this element re-lowered boxed, then
                // drain range(next, stop, step) -- next is the slot RangeNext
                // already advanced past, so the current index is not re-yielded.
                owned_ = owned_at_done;
                frame_owned_ = frame_at_done;
                set_block(deopt);
                if (bok) {
                    if (ev.obj.valid() && owns(ev.obj)) release(ev.obj, loc);
                    // Stage B: release the hoisted loads. owned_ was just
                    // restored from the stripped snapshot, so they are not in
                    // the live set; emit the decrefs directly.
                    for (const auto& [hn, hv] : mm_hoisted)
                        emit_decref(hv, loc);
                    // Stage B: the specialized path never bound the loop var
                    // into its slot (no per-element IntBox/store). The boxed
                    // re-lowering below reads it by name, so bind k here --
                    // cold path, once per deopt. store_name consumes kb.
                    if (mm_shape) {
                        ir::Value kb = emit_int_box(iv, loc);
                        mark_owned(kb);
                        store_name(tvar, kb, loc);
                    }
                    // Seed .acc the way CPython's sum() would have it at this
                    // index. An empty prefix (ran=0 -- this is the first index)
                    // is the int 0 seed; a non-empty prefix is the accumulated
                    // double (every element before this one was an exact float,
                    // or an earlier miss would have drained here). Seeding via
                    // the .acc slot per branch avoids merging two differently
                    // typed seeds through a phi: boxing the double for the int
                    // case would turn 0 + e0 into 0.0 + e0 and a float sum
                    // where CPython keeps an exact int (mm_int regression).
                    std::uint32_t seed_box = new_block("sum.flt.seed.b");
                    std::uint32_t seed_int = new_block("sum.flt.seed.i");
                    std::uint32_t seed_done = new_block("sum.flt.seed.d");
                    emit_condbr(ran, seed_box, seed_int, loc);
                    set_block(seed_box);
                    {
                        ir::Value bd = emit_float_box(acc, loc);
                        mark_owned(bd);
                        store_name(".acc", bd, loc);
                    }
                    emit_br(seed_done, loc);
                    set_block(seed_int);
                    {
                        ir::Value bi =
                            call_capi_imm("PyLong_FromLong", {}, 0, 0, loc, &bok);
                        if (bok) { mark_owned(bi); store_name(".acc", bi, loc); }
                    }
                    emit_br(seed_done, loc);
                    set_block(seed_done);
                    // Add this element (re-lowered boxed), then drain.
                    ir::Value elt_b = bok ? lower_expr(*n.elt, &bok) : ir::Value{};
                    if (bok) {
                        ir::Value cur_a =
                            cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                        emit(ir::Instr{ir::Op::LoadLocal, {}, cur_a,
                                       Ownership::Owned, ".acc", acc_slot, 0, loc,
                                       make_landing_pad(loc)});
                        mark_owned(cur_a);
                        ir::Value bsum = call_capi("PyNumber_Add", {cur_a, elt_b},
                                                   loc, &bok, {cur_a, elt_b});
                        if (bok) { mark_owned(bsum); store_name(".acc", bsum, loc); }
                    }
                    ir::Value nxt_i = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
                    ir::Value stp = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
                    ir::Value ste = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
                    if (bok) {
                        ir::Instr a{ir::Op::RangeBound, {}, nxt_i, Ownership::NotAnObject,
                                    "i", 0, 0, loc, std::nullopt};
                        a.has_imm = true; a.imm = (std::int64_t)rid; emit(std::move(a));
                        ir::Instr b{ir::Op::RangeBound, {}, stp, Ownership::NotAnObject,
                                    "e", 0, 0, loc, std::nullopt};
                        b.has_imm = true; b.imm = (std::int64_t)rid; emit(std::move(b));
                        ir::Instr c{ir::Op::RangeBound, {}, ste, Ownership::NotAnObject,
                                    "p", 0, 0, loc, std::nullopt};
                        c.has_imm = true; c.imm = (std::int64_t)rid; emit(std::move(c));
                    }
                    ir::Value nb, sb, pb, rf;
                    if (bok) {
                        nb = emit_int_box(nxt_i, loc); mark_owned(nb);
                        sb = bok ? emit_int_box(stp, loc) : ir::Value{};
                        if (bok) mark_owned(sb);
                        pb = bok ? emit_int_box(ste, loc) : ir::Value{};
                        if (bok) mark_owned(pb);
                        rf = bok ? load_p(".rf", &bok) : ir::Value{};
                    }
                    if (bok) {
                        ir::Value seq = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                        std::vector<ir::Value> cargs{rf, nb, sb, pb};
                        std::vector<ir::Value> saved = cargs;
                        emit(ir::Instr{ir::Op::CallObject, std::move(cargs), seq,
                                       Ownership::Owned, "", 0, 0, loc,
                                       make_landing_pad(loc)});
                        mark_owned(seq);
                        for (const ir::Value& a : saved) if (owns(a)) release(a, loc);
                        ir::Value it = call_capi("PyObject_GetIter", {seq}, loc, &bok, {seq});
                        if (bok) {
                            mark_owned(it); forget(it);
                            frame_owned_.push_back(it);
                            std::uint32_t h2 = new_block("sum.flt.th");
                            std::uint32_t b2 = new_block("sum.flt.tb");
                            std::uint32_t d2 = new_block("sum.flt.td");
                            std::uint32_t k2 = new_block("sum.flt.tk");
                            emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                           Ownership::NotAnObject, "", h2, 0, loc,
                                           std::nullopt});
                            set_block(h2);
                            { bool pok = true;
                              call_capi("pyc_rt_periodic", {}, loc, &pok);
                              if (!pok) bok = false; }
                            ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                            emit(ir::Instr{ir::Op::IterNext, {it}, item, Ownership::Owned,
                                           "", b2, d2, loc, make_landing_pad(loc)});
                            set_block(b2);
                            mark_owned(item);
                            if (bok && !store_target(*n.generators[0].target, item, loc))
                                bok = false;
                            ir::Value ev2 = bok ? lower_expr(*n.elt, &bok) : ir::Value{};
                            if (bok) {
                                ir::Value cur_a = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                                emit(ir::Instr{ir::Op::LoadLocal, {}, cur_a, Ownership::Owned,
                                               ".acc", acc_slot, 0, loc, make_landing_pad(loc)});
                                mark_owned(cur_a);
                                ir::Value ns = call_capi("PyNumber_Add", {cur_a, ev2}, loc,
                                                         &bok, {cur_a, ev2});
                                if (bok) { mark_owned(ns); store_name(".acc", ns, loc); }
                                emit(ir::Instr{ir::Op::Br, {}, std::nullopt,
                                               Ownership::NotAnObject, "", k2, 0, loc,
                                               std::nullopt});
                                set_block(k2);
                                emit_backedge(h2, iterloc);
                                set_block(d2);
                                if (!frame_owned_.empty()) frame_owned_.pop_back();
                                emit_decref(it, loc);
                                ir::Value ret = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                                emit(ir::Instr{ir::Op::LoadLocal, {}, ret, Ownership::Owned,
                                               ".acc", acc_slot, 0, loc, make_landing_pad(loc)});
                                ret_boxed(ret);
                            }
                        }
                    }
                }
            }
        }

        in_fused_loop_ = saved_fused;
        if (bok) cur()->direct_native = true;
        std::size_t idx = end_function(sc);
        if (!bok) { *ok = false; return {}; }
        ir::Value fnv = make_function_value(idx, "<sumcomp>", n.loc);
        std::vector<ir::Value> call{fnv, rfn};
        call.insert(call.end(), rargs.begin(), rargs.end());
        for (const ir::Value& c : capvals) call.push_back(c);
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> saved = call;
        emit(ir::Instr{ir::Op::CallObject, std::move(call), out, Ownership::Owned,
                       "", 0, 0, n.loc, make_landing_pad(n.loc)});
        for (const ir::Value& a : saved) if (owns(a)) release(a, n.loc);
        mark_owned(out);
        *ok = true;
        return out;
    }

    // Inline reduction of a single-clause genexpr fed to `sum`. Building a
    // list first (the collect path) is a loss: it appends every element only
    // to be drained by the builtin, trading the genexpr's YIELD/PyIter_Next
    // frame swap for a list append -- matmul measured flat doing so. Folding in
    // one native loop over the for/if nest keeps a single accumulator with no
    // intermediate object, removing BOTH costs. The accumulator is seeded with
    // 0 and advanced left-to-right (0 + e0 + e1 + ...), so it matches
    // CPython's builtin `sum(start=0)` bit-for-bit. `sum(expr)` on an empty
    // generator returns the seed 0, exactly as CPython does.
    ir::Value lower_genexp_sum(const GeneratorExp& n, bool* ok) {
        // A nested `sum` -- an inner genexpr inside an OUTER fused-sum loop
        // body -- cannot get its own synthetic function created inside the
        // outer loop's unwind pads without a dominator violation. Fall back
        // to the real generator; the single-clause perf targets (matmul) are
        // never nested, so this path is only for the fallback cases.
        if (in_fused_loop_) return {};
        if (n.generators.size() != 1) { *ok = err("a generator expression with more than one for-clause", "generator expressions", n.loc); return {}; }
        const comprehension& g = n.generators[0];
        std::vector<std::string> vars;
        for (const comprehension& c : n.generators) collect_target_names(*c.target, vars);
        std::set<std::string> bound(vars.begin(), vars.end());
        std::set<std::string> captured;
        free_locals(*n.elt, bound, captured);
        for (const std::string& id : vars) free_locals(*g.target, bound, captured);
        std::vector<std::string> caps(captured.begin(), captured.end());

        // The genexpr's READ captures are stable for the whole drain: sum()
        // runs the geniterator to completion inside its own C stack, so the
        // enclosing frame cannot rebind a free variable while the genexpr is
        // suspended between iterations. The one exception is a capture the
        // genexpr WRITES via walrus -- that write must stay observable by the
        // enclosing frame after sum() returns, so it stays a cell. snap =
        // read-only captures, deref'd to a value once at the call site and
        // handed to the synthetic loop as a plain value local. That is what
        // lets the loop read them via load.local instead of cell.get per
        // element -- the matmul fusion regression, 2026-11-18.
        std::set<std::string> gen_writes;
        for (const auto& cl : n.generators) {
            std::set<std::string> w = walrus_writes(*cl.target);
            gen_writes.insert(w.begin(), w.end());
            for (const expr& cond : cl.ifs) {
                std::set<std::string> w2 = walrus_writes(cond);
                gen_writes.insert(w2.begin(), w2.end());
            }
        }
        std::set<std::string> nested = nested_reads_expr(*n.elt);
        std::set<std::string> snap;
        for (const std::string& c : caps)
            if (nested.count(c) && !gen_writes.count(c)) snap.insert(c);

        // A genexpr LOOP var (k) needs a closure cell only when a nested
        // lambda/def inside the genexpr CAPTURES it -- the closure then shares
        // that cell, so the read observes the live per-iteration binding
        // (I2). A loop var read only directly in the genexpr body needs no cell
        // at all; a plain local is what lets the fused sum loop match the loop
        // sibling (no per-iter cell.set/cell.get for k) -- the matmul fusion
        // gap, 2026-11-18. The walker collects every name that appears inside
        // a nested lambda body; over-approx (it also counts a lambda's own
        // params, which the loop var may shadow) -- sound: never misses a real
        // capture.
        std::set<std::string> lambda_captured;
        {
            bool in_lambda = false;
            std::function<void(const expr&)> go = [&](const expr& x) {
                std::visit(ov{
                    [&](const Lambda& l){
                        bool prev = in_lambda;
                        in_lambda = true;
                        go(*l.body);
                        in_lambda = prev;
                    },
                    [&](const Name& nm){ if (in_lambda) lambda_captured.insert(nm.id); },
                    [&](const BinOp& z){ go(*z.left); go(*z.right); },
                    [&](const BoolOp& z){ for (const expr& v : z.values) go(v); },
                    [&](const UnaryOp& z){ go(*z.operand); },
                    [&](const Compare& z){ go(*z.left); for (const expr& v : z.comparators) go(v); },
                    [&](const Call& z){ go(*z.func); for (const expr& v : z.args) go(v); for (const keyword& k : z.keywords) go(*k.value); },
                    [&](const Attribute& z){ go(*z.value); },
                    [&](const Subscript& z){ go(*z.value); go(*z.slice); },
                    [&](const IfExp& z){ go(*z.test); go(*z.body); go(*z.orelse); },
                    [&](const Tuple& z){ for (const expr& v : z.elts) go(v); },
                    [&](const List& z){ for (const expr& v : z.elts) go(v); },
                    [&](const Set& z){ for (const expr& v : z.elts) go(v); },
                    [&](const Dict& z){ for (const auto& k : z.keys) if (k && *k) go(**k); for (const expr& v : z.values) go(v); },
                    [&](const Starred& z){ go(*z.value); },
                    [&](const Slice& z){ if (z.lower && *z.lower) go(**z.lower); if (z.upper && *z.upper) go(**z.upper); if (z.step && *z.step) go(**z.step); },
                    [&](const NamedExpr& z){ go(*z.value); go(*z.target); },
                    [&](const ListComp& z){ go(*z.elt); for (const comprehension& c : z.generators) { go(*c.iter); for (const expr& ife : c.ifs) go(ife); } },
                    [&](const SetComp& z){ go(*z.elt); for (const comprehension& c : z.generators) { go(*c.iter); for (const expr& ife : c.ifs) go(ife); } },
                    [&](const DictComp& z){ go(*z.key); go(*z.value); for (const comprehension& c : z.generators) { go(*c.iter); for (const expr& ife : c.ifs) go(ife); } },
                    [&](const GeneratorExp& z){ go(*z.elt); for (const comprehension& c : z.generators) { go(*c.iter); for (const expr& ife : c.ifs) go(ife); } },
                    [&](const Await& z){ go(*z.value); },
                    [&](const FormattedValue& z){ go(*z.value); if (z.format_spec) go(**z.format_spec); },
                    [&](const Interpolation& z){ go(*z.value); if (z.format_spec) go(**z.format_spec); },
                    [&](const JoinedStr& z){ for (const expr& v : z.values) go(v); },
                    [&](const TemplateStr& z){ for (const expr& v : z.values) go(v); },
                    [&](const Yield& z){ if (z.value) go(**z.value); },
                    [&](const YieldFrom& z){ go(*z.value); },
                    [&](const Constant&){},
                }, x.v);
            };
            for (const auto& cl : n.generators) { go(*cl.iter); for (const expr& cond : cl.ifs) go(cond); }
            go(*n.elt);
        }

        std::string i64_var;
        bool i64_const = false;
        std::int64_t i64_k = 0;
        const bool use_i64 = sum_range_i64_elt(n, lambda_captured, &i64_var,
                                               &i64_const, &i64_k);
        // Float fusion (Stage A): the i64 gate takes precedence; a float
        // element gate sibling decides the rest. The guard below is on the
        // range bounds, not the element, so both shapes share it.
        std::string float_var;
        const bool use_float =
            !use_i64 && sum_range_float_elt(n, lambda_captured, &float_var);
        ir::Value rfn;
        std::vector<ir::Value> rargs;
        std::vector<ir::Value> owned_at_i64;
        std::uint32_t i64_fast_b = 0, i64_join_b = 0;
        ir::Value it;
        if (use_i64 || use_float) {
            const Call& rc = std::get<Call>(g.iter->v);
            rfn = lower_expr(*rc.func, ok);
            if (!*ok) return {};
            for (const expr& a : rc.args) {
                ir::Value v = lower_expr(a, ok);
                if (!*ok) return {};
                rargs.push_back(v);
            }
            std::uint32_t rid = range_n_++;
            ir::Value guard = cur()->fresh(ir::Type{ir::Type::Kind::Int64, {}});
            std::vector<ir::Value> ga{rfn};
            ga.insert(ga.end(), rargs.begin(), rargs.end());
            ir::Instr rg{ir::Op::RangeGuard, std::move(ga), guard,
                         Ownership::NotAnObject, "", rid, 0, expr_loc(*g.iter),
                         std::nullopt};
            rg.has_imm = true;
            rg.imm = (std::int64_t)rc.args.size();
            emit(std::move(rg));
            i64_fast_b = new_block("sum.fast");
            std::uint32_t slow_b = new_block("sum.slowiter");
            i64_join_b = new_block("sum.both");
            emit(ir::Instr{ir::Op::CondBr, {guard}, std::nullopt,
                           Ownership::NotAnObject, "", i64_fast_b, slow_b,
                           n.loc, std::nullopt});
            owned_at_i64 = owned_;
            set_block(slow_b);
            owned_ = owned_at_i64;
            ir::Value seq = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            std::vector<ir::Value> cargs{rfn};
            cargs.insert(cargs.end(), rargs.begin(), rargs.end());
            std::vector<ir::Value> saved_c = cargs;
            emit(ir::Instr{ir::Op::CallObject, std::move(cargs), seq,
                           Ownership::Owned, "", 0, 0, expr_loc(*g.iter),
                           make_landing_pad(expr_loc(*g.iter))});
            mark_owned(seq);
            for (const ir::Value& a : saved_c) if (owns(a)) release(a, n.loc);
            it = call_capi("PyObject_GetIter", {seq}, n.loc, ok, {seq});
            if (!*ok) return {};
            mark_owned(it);
        } else {
            ir::Value seq = lower_expr(*g.iter, ok);
            if (!*ok) return {};
            it = call_capi("PyObject_GetIter", {seq}, n.loc, ok, {seq});
            if (!*ok) return {};
            mark_owned(it);
        }

        std::vector<ir::Value> capvals;
        std::vector<std::string> cell_caps;
        for (const std::string& c : caps) {
            ir::Value v = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            auto it2 = locals_.find(c);
            emit(ir::Instr{ir::Op::LoadLocal, {}, v, Ownership::Owned, c,
                           it2->second, 0, n.loc, make_landing_pad(n.loc)});
            if (snap.count(c) && cells_.count(c)) {
                // Deref the captured cell to a value once, at the call site.
                // The enclosing frame is parked inside sum()'s C stack for the
                // whole drain, so this value cannot change; handing the value
                // in (not the cell) is what lets the synthetic loop read the
                // capture via load.local instead of cell.get per element
                // (matmul fusion regression, 2026-11-18). pyc_rt_cell_get
                // raises NameError on an unbound freevar -- the same error the
                // per-access path raised.
                ir::Value dv = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                ir::Instr cg{ir::Op::CellGet, {v}, dv, Ownership::Owned, c,
                             0, 0, n.loc, make_landing_pad(n.loc)};
                cg.imm = 1; cg.has_imm = true;
                emit(std::move(cg));
                release(v, n.loc);
                v = dv;
            }
            mark_owned(v);
            capvals.push_back(v);
            if (cells_.count(c) && !snap.count(c)) cell_caps.push_back(c);
        }

        std::vector<std::string> params{".0"};
        for (const std::string& c : caps) params.push_back(c);
        std::vector<std::string> locals = params;
        for (const std::string& x : vars) locals.push_back(x);
        locals.push_back(".acc");
        FnScope sc = begin_function("<sumcomp>", params, locals);
        quiet_locs_ = true;
        for (const std::string& c : cell_caps) cells_[c] = locals_[c];
        for (const std::string& x : vars) {
            if (!lambda_captured.count(x) || cells_.count(x)) continue;
            cells_[x] = locals_[x];
            ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::CellNew, {}, cell, Ownership::Owned, x,
                           0, 0, n.loc, make_landing_pad(n.loc)});
            mark_owned(cell);
            emit(ir::Instr{ir::Op::StoreLocal, {cell}, std::nullopt,
                           Ownership::NotAnObject, x, locals_[x], 0, n.loc,
                           std::nullopt});
            release(cell, n.loc);
        }
        bool bok = true;
        // .acc = 0 (sum's start).
        ir::Value acc0 = call_capi_imm("PyLong_FromLong", {}, 0, 0, n.loc, &bok);
        // store_name releases an owned value. A second release double-frees
        // it. Zero is immortal, so the extra decref used to hide here; a
        // later non-interned total does not.
        if (bok) { mark_owned(acc0); store_name(".acc", acc0, n.loc); }
        if (bok) {
            ir::Value it0 = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, it0, Ownership::Owned, ".0",
                           0, 0, n.loc, make_landing_pad(n.loc)});
            // pyc_rt_load_local returns a new reference. The parameter slot
            // is a different reference, owned by the caller, and the caller
            // drops that one after this call returns. Move the new reference
            // onto the frame: a pad drops it once, and the done path drops
            // it once. Leaving it unreleased leaked one iterator per call.
            // Decref'ing the slot as well was the old double-free.
            mark_owned(it0); forget(it0);
            frame_owned_.push_back(it0);
            quiet_locs_ = false;
            const std::uint32_t acc_slot = locals_.find(".acc")->second;

             // A nested C++ function definition is illegal here; a capture
             // lambda plays the same role. `nest` recurses over the (single)
             // for-clause.
             std::function<bool(const comprehension&, const ir::Value&)> nest =
                 [&](const comprehension& gg,
                     const ir::Value& iter_v) -> bool {
                std::uint32_t head = new_block("sum.head");
                std::uint32_t body = new_block("sum.body");
                std::uint32_t done = new_block("sum.done");
                std::uint32_t back = new_block("sum.back");
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", head, 0, n.loc, std::nullopt});
                set_block(head);
                ir::Value item = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::IterNext, {iter_v}, item, Ownership::Owned,
                               "", body, done, expr_loc(*gg.iter),
                               make_landing_pad(expr_loc(*gg.iter))});
                set_block(body);
                // IterNext returns a new reference. store.local increfs
                // into the slot and does not consume that reference.
                mark_owned(item);
                if (!store_target(*gg.target, item, n.loc)) return false;
                for (const expr& cond : gg.ifs) {
                    ir::Value t = lower_predicate(cond, &bok);
                    if (!bok) return false;
                    std::uint32_t keep = new_block("sum.keep");
                    emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt,
                                   Ownership::NotAnObject, "", keep, back, n.loc,
                                   std::nullopt});
                    set_block(keep);
                }
                // leaf: .acc = .acc + elt
                ir::Value elt_val = lower_expr(*n.elt, &bok);
                if (!bok) return false;
                ir::Value acc = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::LoadLocal, {}, acc, Ownership::Owned,
                               ".acc", acc_slot, 0, n.loc, make_landing_pad(n.loc)});
                ir::Value sum = call_capi("PyNumber_Add", {acc, elt_val}, n.loc,
                                          &bok, {acc, elt_val});
                // consume already decref'd elt_val. Releasing it again frees
                // a live int (`sum(2**62 for _ in range(4))` aborted in
                // PyStackRef_AsPyObjectBorrow). acc was not mark_owned, so
                // this release is its one decref. The add result is owned
                // so store_name drops the temporary after the slot increfs.
                if (bok) mark_owned(sum);
                store_name(".acc", sum, n.loc);
                release(acc, n.loc);
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", back, 0, n.loc, std::nullopt});
                set_block(back);
                emit_backedge(head, n.loc);
                set_block(done);
                return true;
            };

            in_fused_loop_ = true;
            if (!nest(g, it0)) return {};
            in_fused_loop_ = false;
            // nest leaves the cursor in sum.done. Drop the load's reference
            // here, after taking it off the frame so the return's pad does
            // not drop it a second time.
            if (!frame_owned_.empty()) frame_owned_.pop_back();
            emit_decref(it0, n.loc);
            ir::Value ret = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, ret, Ownership::Owned,
                           ".acc", (std::uint32_t)(locals.size() - 1), 0, n.loc,
                           make_landing_pad(n.loc)});
            emit(ir::Instr{ir::Op::Return, {ret}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, n.loc, std::nullopt});
        }
        std::size_t idx = end_function(sc);
        if (!bok) { *ok = false; return {}; }

        ir::Value fnv = make_function_value(idx, "<sumcomp>", n.loc);
        std::vector<ir::Value> args{fnv, it};
        for (const ir::Value& c : capvals) args.push_back(c);
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> saved = args;
        // Move `args` (not `saved`) into the call: `saved` is the copy the
        // release loop below must still see. Moving `saved` emptied it, so the
        // CallObject args were never decref'd on the success path -- that was
        // the "Instruction does not dominate all uses" compile failure when the
        // sum was nested in a comprehension loop (their only SSA def was in the
        // loop body, their only decref the now-missing release loop). Identical
        // pattern to lower_comp below.
        emit(ir::Instr{ir::Op::CallObject, args, out, Ownership::Owned, "",
                       0, 0, n.loc, make_landing_pad(n.loc)});
        for (const auto& a : saved) if (owns(a)) release(a, n.loc);
        mark_owned(out);
        if (!use_i64 && !use_float) {
            *ok = true;
            return out;
        }
        std::uint32_t slow_end = (std::uint32_t)blk_;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", i64_join_b, 0, n.loc, std::nullopt});
        owned_ = owned_at_i64;
        set_block(i64_fast_b);
        // Captures were loaded on the slow arm. Load them again here so the
        // fast arm's values dominate the fast call. The i64 shape's element
        // does not read them (the loads keep the call signature honest if a
        // capture is only in the iterable analysis); the float shape's element
        // does, so there they are essential.
        std::vector<ir::Value> fast_caps;
        for (const std::string& c : caps) {
            ir::Value v = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            auto it2 = locals_.find(c);
            emit(ir::Instr{ir::Op::LoadLocal, {}, v, Ownership::Owned, c,
                           it2->second, 0, n.loc, make_landing_pad(n.loc)});
            if (snap.count(c) && cells_.count(c)) {
                ir::Value dv = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                ir::Instr cg{ir::Op::CellGet, {v}, dv, Ownership::Owned, c,
                             0, 0, n.loc, make_landing_pad(n.loc)};
                cg.imm = 1; cg.has_imm = true;
                emit(std::move(cg));
                release(v, n.loc);
                v = dv;
            }
            mark_owned(v);
            fast_caps.push_back(v);
        }
        std::vector<std::string> fast_cells;
        for (const std::string& c : caps)
            if (cells_.count(c) && !snap.count(c)) fast_cells.push_back(c);
        ir::Value fast;
        if (use_i64)
            fast = build_i64_sumcomp(n, i64_var, i64_const, i64_k, caps,
                                     fast_caps, fast_cells, rfn, rargs, ok);
        else
            fast = build_float_sumcomp(n, float_var, caps, fast_caps,
                                       fast_cells, rfn, rargs, ok);
        if (!*ok) return {};
        // The enclosing function's first call has to be this native body.
        // <sumcomp> itself was marked above; a fresh function object would
        // otherwise spend its only call in the eval stub.
        cur()->direct_native = true;
        std::uint32_t fast_end = (std::uint32_t)blk_;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", i64_join_b, 0, n.loc, std::nullopt});
        set_block(i64_join_b);
        owned_ = owned_at_i64;
        forget(rfn);
        for (const ir::Value& a : rargs) forget(a);
        *ok = true;
        return emit_phi({out, fast}, {slow_end, fast_end}, n.loc);
    }

    ir::Value lower_call(const Call& c, bool* ok) {
        // Zero-argument super() reads the calling frame for the class cell
        // and the first argument. A method compiled inside a class has that
        // cell at a known slot. A function that does not is still super():
        // code.replace can add the cell later, and CPython finds it on the
        // frame that is running.
        if (std::holds_alternative<Name>(c.func->v)
            && std::get<Name>(c.func->v).id == "super"
            && c.args.empty() && c.keywords.empty()
            && !locals_.count("super") && !cells_.count("super")) {
            auto cit = cells_.find("__class__");
            if (cit != cells_.end() && !cur()->params.empty() && class_ns_.empty()) {
                ir::Value out = lower_super_zero(c, ok);
                if (out.valid() || !*ok) return out;
            }
            if (class_ns_.empty() && fn_idx_ != 0) {
                ir::Value out = call_capi("pyc_rt_super_from_frame", {}, c.loc, ok);
                if (!*ok) return {};
                mark_owned(out);
                return out;
            }
        }
        // C18: id() on a float candidate. `id` must resolve to the builtin,
        // not a local/parameter/cell of that name -- the same name-level
        // static detection limit is/is not has. One positional arg, no kwargs.
        if (std::holds_alternative<Name>(c.func->v)
            && std::get<Name>(c.func->v).id == "id"
            && !locals_.count("id") && !cells_.count("id")
            && c.args.size() == 1 && c.keywords.empty()) {
            const Name* cand = float_cand(c.args[0]);
            if (cand) warn_float_identity_op("id()", cand->id, c.loc);
        }
        bool starred = false;
        for (const expr& a : c.args)
            if (std::holds_alternative<Starred>(a.v)) starred = true;
        // The callee (for a method call, the attribute lookup) MUST be
        // evaluated before the arguments: CPython runs LOAD_ATTR before the
        // argument expressions, so a __getattr__ or a property with side
        // effects fires in that order. A fast path that deferred the lookup
        // to call time (VectorcallMethod) reversed the observable order and
        // was a silent wrong answer (verify/corpus/language/deco_eval_order.py,
        // Lib/test/test_decorators.py test_eval_order).
        //
        // A direct call `obj.meth(args)` or `obj.meth(args, k=v)` is CPython's
        // LOAD_ATTR NULL|self form: the lookup happens now, and a function or
        // method descriptor is called with self prepended instead of via a
        // bound method. `obj.meth` as a value, and any `*` / `**` call, still
        // go through PyObject_GetAttr — that is the bytecode CPython emits
        // for those shapes (CALL_FUNCTION_EX), and `f(*xs)` must keep the
        // tuple identity.
        bool kw_splat = false;
        for (const keyword& k : c.keywords)
            if (!k.arg) kw_splat = true;
        if (!starred && !kw_splat) {
            if (auto fused = try_lower_fused_genexp(c, ok); fused.valid())
                return fused;
            if (const Attribute* attr = std::get_if<Attribute>(&c.func->v))
                return lower_method_call(c, *attr, ok);
        }
        ir::Value fn = lower_expr(*c.func, ok);
        if (!*ok) return {};
        if (starred) return lower_call_starred(c, fn, ok);

        std::vector<ir::Value> args{fn};
        for (const expr& a : c.args) {
            ir::Value v = lower_expr(a, ok);
            if (!*ok) return {};
            args.push_back(v);
        }
        if (!c.keywords.empty()) return lower_call_kw(c, fn, args, ok);
        if (const Name* nm = std::get_if<Name>(&c.func->v)) {
            auto iit = int_fn_.find(nm->id);
            if (iit != int_fn_.end() && iit->second < mod_.functions.size()) {
                const ir::Function& cf = mod_.functions[iit->second];
                if (cf.int_direct
                    && (int)c.args.size() == (int)cf.params.size()) {
                    std::string csv;
                    for (std::size_t i = 0; i < cf.int_free_idx.size(); ++i) {
                        if (i) csv.push_back(',');
                        csv += std::to_string(cf.int_free_idx[i]);
                    }
                    ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                    std::vector<ir::Value> saved = args;
                    ir::Instr call;
                    call.op = ir::Op::CallInt;
                    call.args = std::move(args);
                    call.result = out;
                    call.result_ownership = Ownership::Owned;
                    call.text = std::move(csv);
                    call.loc = c.loc;
                    call.on_error = make_landing_pad(c.loc);
                    call.imm = (std::int64_t)iit->second;
                    call.has_imm = true;
                    emit(std::move(call));
                    for (const ir::Value& a : saved) if (owns(a)) release(a, c.loc);
                    mark_owned(out);
                    return out;
                }
            }
        }
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> saved = args;
        emit(ir::Instr{ir::Op::CallObject, std::move(args), out,
                       Ownership::Owned, "", 0, 0, c.loc, make_landing_pad(c.loc)});
        for (const ir::Value& a : saved) if (owns(a)) release(a, c.loc);
        mark_owned(out);
        return out;
    }

    // Attribute and subscript go through the object PROTOCOL -- GetAttr and
    // GetItem -- never a type test. That is what makes them work identically
    // on a dict, a list, a numpy array and a user class with __getitem__ (I3).
    SourceLoc attribute_loc(const Attribute& n) {
        SourceLoc attr_loc = n.loc;
        SourceLoc value_loc = expr_loc(*n.value);
        bool single_line = n.loc.line > 0 && n.loc.line == n.loc.end_line &&
                           value_loc.line == n.loc.line &&
                           value_loc.end_line == n.loc.line;
        if (!single_line && attr_loc.end_line > 0) {
            attr_loc.line = attr_loc.end_line;
            attr_loc.end_line = attr_loc.line;
            attr_loc.col = attr_loc.end_col - (int)n.attr.size();
            if (attr_loc.col < 0) attr_loc.col = 0;
            attr_loc.end_col = n.loc.end_col;
        }
        return attr_loc;
    }

    // obj.meth(args) / obj.meth(k=v). Lookup before the arguments. The runtime
    // prepends obj only when the attribute is an unbound method descriptor.
    ir::Value lower_method_call(const Call& c, const Attribute& attr, bool* ok) {
        ir::Value obj = lower_expr(*attr.value, ok);
        if (!*ok) return {};
        SourceLoc attr_loc = attribute_loc(attr);
        ir::Value name = const_str(mangle_ident(attr.attr), attr_loc);
        ir::Value callable = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::LookupMethod, {obj, name}, callable,
                       Ownership::Owned, "", 0, 0, attr_loc,
                       make_landing_pad(attr_loc)});
        mark_owned(callable);
        if (owns(name)) release(name, attr_loc);

        if (!c.keywords.empty()) {
            std::vector<ir::Value> args{callable};
            for (const expr& a : c.args) {
                ir::Value v = lower_expr(a, ok);
                if (!*ok) return {};
                args.push_back(v);
            }
            ir::Value out = lower_call_kw(c, callable, args, ok, true);
            if (*ok && owns(obj)) release(obj, c.loc);
            return out;
        }
        std::vector<ir::Value> args{callable};
        for (const expr& a : c.args) {
            ir::Value v = lower_expr(a, ok);
            if (!*ok) return {};
            args.push_back(v);
        }
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        std::vector<ir::Value> saved = args;
        emit(ir::Instr{ir::Op::CallObject, std::move(args), out,
                       Ownership::Owned, "meth", 0, 0, c.loc,
                       make_landing_pad(c.loc)});
        for (const ir::Value& a : saved) if (owns(a)) release(a, c.loc);
        if (owns(obj)) release(obj, c.loc);
        mark_owned(out);
        return out;
    }

    ir::Value lower_attribute(const Attribute& n, bool* ok) {
        ir::Value obj = lower_expr(*n.value, ok);
        if (!*ok) return {};
        SourceLoc attr_loc = attribute_loc(n);
        ir::Value name = const_str(mangle_ident(n.attr), attr_loc);
        ir::Value out = call_capi("PyObject_GetAttr", {obj, name}, attr_loc, ok, {obj, name});
        if (*ok) mark_owned(out);
        return out;
    }

    ir::Value lower_subscript(const Subscript& n, bool* ok) {
        ir::Value obj = lower_expr(*n.value, ok);
        if (!*ok) return {};
        ir::Value key;
        if (const Starred* st = std::get_if<Starred>(&n.slice->v)) {
            ir::Value v = lower_expr(*st->value, ok);
            if (!*ok) return {};
            key = call_capi("PySequence_Tuple", {v}, n.loc, ok, {v});
            if (*ok) mark_owned(key);
        } else {
            key = lower_expr(*n.slice, ok);
        }
        if (!*ok) return {};
        ir::Value out = emit_list_get(obj, key, n.loc, ok, {obj, key});
        if (*ok) mark_owned(out);
        return out;
    }

    // A slice is an ordinary object built by PySlice_New; omitted bounds are
    // None, exactly as CPython represents them.
    ir::Value lower_slice(const Slice& n, bool* ok) {
        auto part = [&](const std::optional<Box<expr>>& e) -> ir::Value {
            if (e && *e) return lower_expr(**e, ok);
            ir::Value v = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstNone, {}, v, Ownership::Owned, "",
                           0, 0, n.loc, std::nullopt});
            mark_owned(v);
            return v;
        };
        ir::Value lo = part(n.lower);   if (!*ok) return {};
        ir::Value hi = part(n.upper);   if (!*ok) return {};
        ir::Value st = part(n.step);    if (!*ok) return {};
        ir::Value out = call_capi("PySlice_New", {lo, hi, st}, n.loc, ok, {lo, hi, st});
        if (*ok) mark_owned(out);
        return out;
    }

    // List and tuple share a shape: allocate, then SetItem each slot.
    //
    // PyList_SetItem and PyTuple_SetItem both STEAL the item reference, which
    // §4's table records -- so call_capi does NOT emit a decref for the
    // element afterwards. Emitting one would be a double free, and it is the
    // exact entry my curated steal list got wrong the first time.
    // `[*a, b]` splices a's contents rather than nesting it, so the size is
    // not known until run time: build a list, then convert.
    ir::Value lower_spliced(const std::vector<expr>& elts, const char* kind,
                            const SourceLoc& loc, bool* ok) {
        ir::Value lst = call_capi_imm("PyList_New", {}, 0, 0, loc, ok);
        if (!*ok) return {};
        mark_owned(lst);
        for (const expr& e : elts) {
            if (const Starred* st = std::get_if<Starred>(&e.v)) {
                ir::Value v = lower_expr(*st->value, ok);
                if (!*ok) return {};
                call_capi("pyc_rt_extend", {lst, v}, loc, ok, {v});
            } else {
                ir::Value v = lower_expr(e, ok);
                if (!*ok) return {};
                call_capi("PyList_Append", {lst, v}, loc, ok, {v});
            }
            if (!*ok) return {};
        }
        std::string k(kind);
        if (k == "PyList") return lst;             // already a list
        const char* conv = (k == "PyTuple") ? "PySequence_Tuple" : "PySet_New";
        ir::Value out = call_capi(conv, {lst}, loc, ok, {lst});
        if (*ok) mark_owned(out);
        return out;
    }

    ir::Value lower_sequence(const std::vector<expr>& elts, const char* prefix,
                             const SourceLoc& loc, bool* ok) {
        for (const expr& e : elts)
            if (std::holds_alternative<Starred>(e.v))
                return lower_spliced(elts, prefix, loc, ok);
        std::string mk = std::string(prefix) + "_New";
        std::string set = std::string(prefix) + "_SetItem";
        ir::Value seq = call_capi_imm(mk.c_str(), {}, (std::int64_t)elts.size(), 0, loc, ok);
        if (!*ok) return {};
        mark_owned(seq);
        for (std::size_t i = 0; i < elts.size(); ++i) {
            ir::Value v = lower_expr(elts[i], ok);
            if (!*ok) return {};
            // index is C parameter 1; item is parameter 2 and IS stolen.
            call_capi_imm(set.c_str(), {seq, v}, (std::int64_t)i, 1, loc, ok);
            if (!*ok) return {};
        }
        if (std::string(prefix) == "PyTuple")
            call_capi("pyc_rt_tuple_maybe_untrack", {seq}, loc, ok);
        return seq;
    }

    ir::Value lower_set(const Set& n, bool* ok) {
        for (const expr& e : n.elts)
            if (std::holds_alternative<Starred>(e.v))
                return lower_spliced(n.elts, "PySet", n.loc, ok);
        // PySet_New takes a nullable iterable; NULL means empty. The arity
        // check rejects the zero-argument form, which is how this was found.
        ir::Value s2 = call_capi("PySet_New", {ir::Value{}}, n.loc, ok);
        if (!*ok) return {};
        mark_owned(s2);
        for (const expr& e : n.elts) {
            ir::Value v = lower_expr(e, ok);
            if (!*ok) return {};
            // PySet_Add does NOT steal, so the element reference is ours to
            // release -- which call_capi does, from the same table.
            call_capi("PySet_Add", {s2, v}, n.loc, ok, {v});
            if (!*ok) return {};
        }
        return s2;
    }

    ir::Value lower_dict(const Dict& n, bool* ok) {
        if (n.keys.size() != n.values.size()) {
            *ok = err("dict literal has mismatched keys and values", "Dict", n.loc);
            return {};
        }
        ir::Value d = call_capi("PyDict_New", {}, n.loc, ok);
        if (!*ok) return {};
        mark_owned(d);
        for (std::size_t i = 0; i < n.keys.size(); ++i) {
            // A null key marks `**mapping` (INTERFACES §2.3): merge rather
            // than insert.
            if (!n.keys[i] || !*n.keys[i]) {
                ir::Value m = lower_expr(n.values[i], ok);
                if (!*ok) return {};
                call_capi("PyDict_Update", {d, m}, n.loc, ok, {m});
                if (!*ok) return {};
                continue;
            }
            ir::Value k = lower_expr(**n.keys[i], ok);
            if (!*ok) return {};
            ir::Value v = lower_expr(n.values[i], ok);
            if (!*ok) return {};
            call_capi("PyDict_SetItem", {d, k, v}, n.loc, ok, {k, v});
            if (!*ok) return {};
        }
        return d;
    }

    // Box a machine int (0/1) as a Python bool.
    ir::Value box_bool(const ir::Value& i, const SourceLoc& loc, bool* ok) {
        ir::Value out = call_capi("PyBool_FromLong", {i}, loc, ok);
        if (*ok) mark_owned(out);
        return out;
    }

    ir::Value int_not(const ir::Value& i, const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        emit(ir::Instr{ir::Op::IntNot, {i}, out, Ownership::NotAnObject, "",
                       0, 0, loc, std::nullopt});
        return out;
    }

    void collect_target_names(const expr& e, std::vector<std::string>& out) {
        std::visit(ov{
            [&](const Name& n){ out.push_back(n.id); },
            [&](const Tuple& t){ for (const expr& x : t.elts) collect_target_names(x, out); },
            [&](const List& l){ for (const expr& x : l.elts) collect_target_names(x, out); },
            [&](const Starred& s2){ if (s2.value) collect_target_names(*s2.value, out); },
            [&](const Attribute&){}, [&](const Subscript&){},
            [&](const BinOp&){}, [&](const BoolOp&){}, [&](const NamedExpr&){},
            [&](const UnaryOp&){}, [&](const Lambda&){}, [&](const IfExp&){},
            [&](const Dict&){}, [&](const Set&){}, [&](const ListComp&){},
            [&](const SetComp&){}, [&](const DictComp&){}, [&](const GeneratorExp&){},
            [&](const Await&){}, [&](const Yield&){}, [&](const YieldFrom&){},
            [&](const Compare&){}, [&](const Call&){}, [&](const FormattedValue&){},
            [&](const JoinedStr&){}, [&](const TemplateStr&){}, [&](const Interpolation&){},
            [&](const Constant&){}, [&](const Slice&){},
        }, e.v);
    }

    ir::Value emit_phi(const std::vector<ir::Value>& vals,
                       const std::vector<std::uint32_t>& blocks,
                       const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        ir::Instr in{ir::Op::Phi, vals, out, Ownership::Owned, "",
                     0, 0, loc, std::nullopt};
        in.phi_blocks = blocks;
        // A phi must lead its block, so it is inserted rather than appended.
        cur()->blocks[blk_].instrs.insert(cur()->blocks[blk_].instrs.begin(),
                                          std::move(in));
        mark_owned(out);
        return out;
    }

    ir::Value emit_bool_phi(const std::vector<ir::Value>& vals,
                            const std::vector<std::uint32_t>& blocks,
                            const SourceLoc& loc) {
        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        ir::Instr in{ir::Op::Phi, vals, out, Ownership::NotAnObject, "",
                     0, 0, loc, std::nullopt};
        in.phi_blocks = blocks;
        cur()->blocks[blk_].instrs.insert(cur()->blocks[blk_].instrs.begin(),
                                          std::move(in));
        return out;
    }

    // `a and b` yields a if a is falsy, else b -- the VALUE, not a bool, and
    // b is not evaluated when a decides the answer. Both are observable, so
    // neither can be approximated with PyObject_IsTrue on the result.
    //
    // Mixed chains share one truth test (gh-124285). `(a and b) or c` with
    // a falsy must call __bool__ on a once: that test already proved the
    // `and` result is falsy, so the `or` continues to c without asking
    // again. Lowering each BoolOp on its own, then testing the phi, asks
    // twice. Same-operator nesting (`(a and b) and c`) keeps the deciding
    // value; opposite-operator nesting drops it and continues.
    struct BoolIn {
        std::vector<ir::Value> vals;
        std::vector<std::uint32_t> froms;
        void add(const ir::Value& v, std::uint32_t b) {
            vals.push_back(v);
            froms.push_back(b);
        }
    };

    void emit_br(std::uint32_t target, const SourceLoc& loc) {
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", target, 0, loc, std::nullopt});
    }

    void emit_condbr(const ir::Value& t, std::uint32_t if_true, std::uint32_t if_false,
                     const SourceLoc& loc) {
        emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt, Ownership::NotAnObject,
                       "", if_true, if_false, loc, std::nullopt});
    }

    // IsTrue while v is still owned, so a raising __bool__ releases it.
    // Forget afterwards: the drop edges decref, a kept edge transfers the
    // reference to the result phi. owned_ is not per-path, so the decrefs
    // are emitted explicitly and the forget happens once.
    ir::Value truth_test(const ir::Value& v, const SourceLoc& loc) {
        ir::Value t = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        emit(ir::Instr{ir::Op::IsTrue, {v}, t, Ownership::NotAnObject,
                       "PyObject_IsTrue", 0, 0, loc, make_landing_pad(loc)});
        return t;
    }

    void drop_edge(const ir::Value& v, bool owned, std::uint32_t target,
                   const SourceLoc& loc) {
        if (owned) emit_decref(v, loc);
        emit_br(target, loc);
    }

    // Test v once for operator is_and.
    // Deciding edge (and+falsy, or+truthy): keep v into `done`, or drop it
    // and go to `on_decide` when keep is false.
    // Continuing edge: always drop v and go to `on_cont`.
    //
    // The edge that reaches `done` is its own block with nothing but a
    // branch. The join is allocated before these blocks, and codegen resolves
    // a phi predecessor through tail_label_, which a split block only gets
    // once that block has been emitted. IsTrue splits its block, so naming
    // the test block itself would record bbN while the branch leaves the
    // continuation. A block that does not raise is not split, and bbN is the
    // predecessor either way.
    void split_truth(const ir::Value& v, bool is_and, bool keep, BoolIn* in,
                     std::uint32_t done, std::uint32_t on_decide, std::uint32_t on_cont,
                     const SourceLoc& loc) {
        ir::Value t = truth_test(v, loc);
        std::uint32_t cont_b = new_block(is_and ? "and.cont" : "or.cont");
        std::uint32_t decide_b = new_block(keep ? "bool.keep" : "bool.drop");
        if (is_and) emit_condbr(t, cont_b, decide_b, loc);
        else        emit_condbr(t, decide_b, cont_b, loc);
        bool owned = owns(v);
        if (owned) forget(v);
        set_block(cont_b);
        drop_edge(v, owned, on_cont, loc);
        set_block(decide_b);
        if (keep) {
            in->add(v, decide_b);
            emit_br(done, loc);
        } else {
            drop_edge(v, owned, on_decide, loc);
        }
    }

    void emit_chain_result(const BoolOp& n, BoolIn* in, std::uint32_t done, bool* ok) {
        if (n.values.size() < 2) {
            *ok = err("degenerate boolean operator", "BoolOp", n.loc);
            return;
        }
        bool is_and = std::holds_alternative<And>(n.op.v);
        for (std::size_t i = 0; i + 1 < n.values.size(); ++i) {
            if (!*ok) return;
            std::uint32_t cont = new_block(is_and ? "and.rhs" : "or.rhs");
            emit_bool_tested(n.values[i], is_and, true, in, done, 0, cont, ok);
            set_block(cont);
        }
        if (*ok) emit_bool_result(n.values.back(), in, done, ok);
    }

    void emit_bool_result(const expr& e, BoolIn* in, std::uint32_t done, bool* ok) {
        if (const BoolOp* inner = std::get_if<BoolOp>(&e.v)) {
            emit_chain_result(*inner, in, done, ok);
            return;
        }
        ir::Value v = lower_expr(e, ok);
        if (!*ok) return;
        // Same constraint as split_truth: the yield block must not be one
        // codegen splits, or the phi names the wrong predecessor.
        std::uint32_t edge = new_block("bool.yield");
        emit_br(edge, expr_loc(e));
        in->add(v, edge);
        set_block(edge);
        emit_br(done, expr_loc(e));
    }

    void emit_bool_tested(const expr& e, bool is_and, bool keep, BoolIn* in,
                          std::uint32_t done, std::uint32_t on_decide,
                          std::uint32_t on_cont, bool* ok) {
        if (const BoolOp* inner = std::get_if<BoolOp>(&e.v)) {
            if (inner->values.size() < 2) {
                *ok = err("degenerate boolean operator", "BoolOp", inner->loc);
                return;
            }
            bool inner_and = std::holds_alternative<And>(inner->op.v);
            if (inner_and == is_and) {
                for (std::size_t i = 0; i + 1 < inner->values.size(); ++i) {
                    if (!*ok) return;
                    std::uint32_t nxt = new_block(is_and ? "and.rhs" : "or.rhs");
                    emit_bool_tested(inner->values[i], is_and, keep, in, done,
                                     on_decide, nxt, ok);
                    set_block(nxt);
                }
                if (*ok)
                    emit_bool_tested(inner->values.back(), is_and, keep, in, done,
                                     on_decide, on_cont, ok);
                return;
            }
            // Opposite operator: a short-circuit already has the truth value
            // that makes the outer operator CONTINUE, so drop it and go to
            // the outer continuation. Do not test that object again.
            for (std::size_t i = 0; i + 1 < inner->values.size(); ++i) {
                if (!*ok) return;
                std::uint32_t nxt = new_block(inner_and ? "and.rhs" : "or.rhs");
                emit_bool_tested(inner->values[i], inner_and, false, in, 0,
                                 on_cont, nxt, ok);
                set_block(nxt);
            }
            if (*ok)
                emit_bool_tested(inner->values.back(), is_and, keep, in, done,
                                 on_decide, on_cont, ok);
            return;
        }
        ir::Value v = lower_expr(e, ok);
        if (!*ok) return;
        split_truth(v, is_and, keep, in, done, on_decide, on_cont, expr_loc(e));
    }

    ir::Value lower_boolop(const BoolOp& n, bool* ok) {
        if (n.values.size() < 2) { *ok = err("degenerate boolean operator", "BoolOp", n.loc); return {}; }
        BoolIn in;
        std::uint32_t done = new_block("bool.join");
        emit_chain_result(n, &in, done, ok);
        if (!*ok) return {};
        if (in.vals.empty()) {
            *ok = err("boolean operator produced no value", "BoolOp", n.loc);
            return {};
        }
        set_block(done);
        for (const ir::Value& v : in.vals) forget(v);
        return emit_phi(in.vals, in.froms, n.loc);
    }

    // `not` wrapped around a BoolOp, in a condition. Zero `not`s is not this
    // helper: the caller already dispatched a bare BoolOp. Value position is
    // not this helper either: `x = not (a or b)` goes through PyObject_Not,
    // and that second test is what CPython does.
    bool pred_inverted_boolop(const expr& e, ir::Value* out, bool* ok) {
        int flips = 0;
        const expr* cur = &e;
        while (const UnaryOp* u = std::get_if<UnaryOp>(&cur->v)) {
            if (!std::holds_alternative<Not>(u->op.v)) break;
            ++flips;
            cur = &(*u->operand);
        }
        if (flips == 0) return false;
        const BoolOp* b = std::get_if<BoolOp>(&cur->v);
        if (!b) return false;
        ir::Value t = lower_boolop_predicate(*b, ok);
        if (!*ok) return true;
        if (flips % 2) t = int_not(t, expr_loc(e));
        *out = t;
        return true;
    }

    // Predicate form of the same chain. The deciding edge jumps to then/else
    // with the truth already known; only a value that has not been tested
    // (the tail of the chain) calls __bool__.
    void branch_pred_value(const ir::Value& v, std::uint32_t if_true,
                           std::uint32_t if_false, const SourceLoc& loc) {
        ir::Value t = truth_test(v, loc);
        bool owned = owns(v);
        if (owned) forget(v);
        std::uint32_t tb = new_block("pred.true");
        std::uint32_t fb = new_block("pred.false");
        emit_condbr(t, tb, fb, loc);
        set_block(tb);
        drop_edge(v, owned, if_true, loc);
        set_block(fb);
        drop_edge(v, owned, if_false, loc);
    }

    void emit_pred_chain(const BoolOp& n, std::uint32_t then_b, std::uint32_t else_b,
                         bool* ok) {
        if (n.values.size() < 2) {
            *ok = err("degenerate boolean operator", "BoolOp", n.loc);
            return;
        }
        bool is_and = std::holds_alternative<And>(n.op.v);
        std::uint32_t decide = is_and ? else_b : then_b;
        for (std::size_t i = 0; i + 1 < n.values.size(); ++i) {
            if (!*ok) return;
            std::uint32_t cont = new_block(is_and ? "and.rhs" : "or.rhs");
            emit_pred_operand(n.values[i], is_and, decide, cont, ok);
            set_block(cont);
        }
        if (*ok) emit_pred_result(n.values.back(), then_b, else_b, ok);
    }

    void emit_pred_result(const expr& e, std::uint32_t then_b, std::uint32_t else_b,
                          bool* ok) {
        ir::Value inv;
        if (pred_inverted_boolop(e, &inv, ok)) {
            if (*ok) emit_condbr(inv, then_b, else_b, expr_loc(e));
            return;
        }
        if (const BoolOp* inner = std::get_if<BoolOp>(&e.v)) {
            emit_pred_chain(*inner, then_b, else_b, ok);
            return;
        }
        ir::Value v = lower_expr(e, ok);
        if (!*ok) return;
        branch_pred_value(v, then_b, else_b, expr_loc(e));
    }

    void emit_pred_operand(const expr& e, bool is_and, std::uint32_t on_decide,
                           std::uint32_t on_cont, bool* ok) {
        ir::Value inv;
        if (pred_inverted_boolop(e, &inv, ok)) {
            if (!*ok) return;
            if (is_and) emit_condbr(inv, on_cont, on_decide, expr_loc(e));
            else        emit_condbr(inv, on_decide, on_cont, expr_loc(e));
            return;
        }
        if (const BoolOp* inner = std::get_if<BoolOp>(&e.v)) {
            if (inner->values.size() < 2) {
                *ok = err("degenerate boolean operator", "BoolOp", inner->loc);
                return;
            }
            bool inner_and = std::holds_alternative<And>(inner->op.v);
            if (inner_and == is_and) {
                for (std::size_t i = 0; i + 1 < inner->values.size(); ++i) {
                    if (!*ok) return;
                    std::uint32_t nxt = new_block(is_and ? "and.rhs" : "or.rhs");
                    emit_pred_operand(inner->values[i], is_and, on_decide, nxt, ok);
                    set_block(nxt);
                }
                if (*ok) emit_pred_operand(inner->values.back(), is_and, on_decide, on_cont, ok);
                return;
            }
            for (std::size_t i = 0; i + 1 < inner->values.size(); ++i) {
                if (!*ok) return;
                std::uint32_t nxt = new_block(inner_and ? "and.rhs" : "or.rhs");
                emit_pred_operand(inner->values[i], inner_and, on_cont, nxt, ok);
                set_block(nxt);
            }
            if (*ok) emit_pred_operand(inner->values.back(), is_and, on_decide, on_cont, ok);
            return;
        }
        ir::Value v = lower_expr(e, ok);
        if (!*ok) return;
        split_truth(v, is_and, false, nullptr, 0, on_decide, on_cont, expr_loc(e));
    }

    ir::Value lower_boolop_predicate(const BoolOp& n, bool* ok) {
        std::uint32_t then_b = new_block("pred.then");
        std::uint32_t else_b = new_block("pred.else");
        std::uint32_t join = new_block("pred.join");
        emit_pred_chain(n, then_b, else_b, ok);
        if (!*ok) return {};
        set_block(then_b);
        ir::Value one = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        emit(ir::Instr{ir::Op::IntConst, {}, one, Ownership::NotAnObject,
                       "1", 0, 0, n.loc, std::nullopt});
        std::uint32_t tb = (std::uint32_t)blk_;
        emit_br(join, n.loc);
        set_block(else_b);
        ir::Value zero = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        emit(ir::Instr{ir::Op::IntConst, {}, zero, Ownership::NotAnObject,
                       "0", 0, 0, n.loc, std::nullopt});
        std::uint32_t fb = (std::uint32_t)blk_;
        emit_br(join, n.loc);
        set_block(join);
        return emit_bool_phi({one, zero}, {tb, fb}, n.loc);
    }

    // A generator expression. pyc evaluates the outer iterable eagerly -- as
    // CPython does, so an exception in it surfaces at CREATION -- collects a
    // cell per free variable, and hands both to the interpreter along with the
    // code object built at compile time.
    ir::Value lower_genexp(const GeneratorExp& n, bool* ok) {
        const GenexpEntry* gx = find_genexp(n.loc);
        if (!gx) {
            *ok = err("no compiled code object for this generator expression",
                      "generator expressions", n.loc);
            return {};
        }
        if (n.generators.empty()) {
            *ok = err("generator expression with no for-clause", "generator expressions", n.loc);
            return {};
        }
        // 1. The OUTERMOST iterable, eagerly. An ASYNC generator expression
        //    takes __aiter__ rather than __iter__ -- CPython emits GET_AITER
        //    where it emits GET_ITER for the sync form -- and its `.0` is the
        //    async iterator. Only the first clause is evaluated here; the rest
        //    are inside the compiled body.
        const bool is_async = n.generators[0].is_async;
        ir::Value seq = lower_expr(*n.generators[0].iter, ok);
        if (!*ok) return {};
        ir::Value it = call_capi(is_async ? "PyObject_GetAIter" : "PyObject_GetIter",
                                 {seq}, n.loc, ok, {seq});
        if (!*ok) return {};
        mark_owned(it);

        // 2. A cell per free variable, in co_freevars order. pyc's closure
        //    analysis already forces a local read by a nested scope into a
        //    cell, and it counts generator expressions as nested reads. A
        //    freevar with no cell is a compile error, never a guess.
        ir::Value closure;
        if (!gx->freevars.empty()) {
            closure = call_capi_imm("PyTuple_New", {},
                                    (std::int64_t)gx->freevars.size(), 0, n.loc, ok);
            if (!*ok) return {};
            mark_owned(closure);
            for (std::size_t i = 0; i < gx->freevars.size(); ++i) {
                const std::string& name = gx->freevars[i];
                auto cit = cells_.find(name);
                if (cit == cells_.end()) {
                    *ok = err("generator expression captures '" + name +
                              "', which has no closure cell here",
                              "generator expressions", n.loc);
                    return {};
                }
                ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned, name,
                               cit->second, 0, n.loc, make_landing_pad(n.loc)});
                mark_owned(cell);
                call_capi_imm("PyTuple_SetItem", {closure, cell},
                              (std::int64_t)i, 1, n.loc, ok);   // steals cell
                if (!*ok) return {};
            }
        }

        ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        ir::Instr mk{ir::Op::MakeGenexp,
                     {closure.valid() ? closure : ir::Value{}, it},
                     out, Ownership::Owned, gx->code, 0, 0, n.loc,
                     make_landing_pad(n.loc)};
        emit(std::move(mk));
        mark_owned(out);
        if (closure.valid() && owns(closure)) release(closure, n.loc);
        if (owns(it)) release(it, n.loc);
        *ok = true;
        return out;
    }

    ir::Value lower_ifexp(const IfExp& n, bool* ok) {
        ir::Value t = lower_predicate(*n.test, ok);
        if (!*ok) return {};
        std::uint32_t tb = new_block("ifexp.then");
        std::uint32_t fb = new_block("ifexp.else");
        std::uint32_t jb = new_block("ifexp.join");
        emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt, Ownership::NotAnObject,
                       "", tb, fb, n.loc, std::nullopt});
        // Each arm must be lowered against the owned set as it stands at the
        // BRANCH, not as the other arm left it. Carrying the then-value into
        // the else arm put it in that arm's landing pads, which then decref a
        // value defined only on the path not taken -- LLVM rejects it as
        // "does not dominate all uses", and without that check it would be a
        // double free on the error path.
        auto at_branch = owned_;
        set_block(tb);
        ir::Value a = lower_expr(*n.body, ok);   if (!*ok) return {};
        std::uint32_t ae = (std::uint32_t)blk_;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", jb, 0, n.loc, std::nullopt});
        owned_ = at_branch;
        set_block(fb);
        ir::Value b = lower_expr(*n.orelse, ok); if (!*ok) return {};
        std::uint32_t be = (std::uint32_t)blk_;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", jb, 0, n.loc, std::nullopt});
        set_block(jb);
        // Past the join only the phi is live, on top of what was live before.
        owned_ = at_branch;
        return emit_phi({a, b}, {ae, be}, n.loc);
    }

    int rich_opid(const cmpop& op) const {
        int id = -1;
        std::visit(ov{
            [&](const Lt&)    { id = 0; },
            [&](const LtE&)   { id = 1; },
            [&](const Eq&)    { id = 2; },
            [&](const NotEq&) { id = 3; },
            [&](const Gt&)    { id = 4; },
            [&](const GtE&)   { id = 5; },
            [&](const Is&)    {},
            [&](const IsNot&) {},
            [&](const In&)    {},
            [&](const NotIn&) {},
        }, op.v);
        return id;
    }

    bool can_int_compare(const Compare& n) const {
        if (!class_ns_.empty()) return false;
        if (n.ops.size() != n.comparators.size() || n.ops.empty()) return false;
        if (!is_int_expr(*n.left)) return false;
        for (std::size_t i = 0; i < n.ops.size(); ++i) {
            if (rich_opid(n.ops[i]) < 0) return false;
            if (!is_int_expr(n.comparators[i])) return false;
        }
        return true;
    }

    bool emit_int_cmp_i32(const Compare& n, ir::Value* out, std::uint32_t deopt,
                          const SourceLoc& loc) {
        ir::Value left;
        if (!emit_int_rvalue(*n.left, &left, deopt, loc)) return false;
        if (n.ops.size() == 1) {
            ir::Value right;
            if (!emit_int_rvalue(n.comparators[0], &right, deopt, loc)) return false;
            *out = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
            ir::Instr in{ir::Op::IntCmp, {left, right}, *out, Ownership::NotAnObject,
                         "", 0, 0, loc, std::nullopt};
            in.has_imm = true;
            in.imm = rich_opid(n.ops[0]);
            emit(std::move(in));
            return true;
        }
        std::uint32_t false_b = new_block("icmp.false");
        std::uint32_t join = new_block("icmp.join");
        ir::Value last;
        std::uint32_t last_end = 0;
        for (std::size_t i = 0; i < n.ops.size(); ++i) {
            ir::Value right;
            if (!emit_int_rvalue(n.comparators[i], &right, deopt, loc)) return false;
            ir::Value c = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
            ir::Instr in{ir::Op::IntCmp, {left, right}, c, Ownership::NotAnObject,
                         "", 0, 0, loc, std::nullopt};
            in.has_imm = true;
            in.imm = rich_opid(n.ops[i]);
            emit(std::move(in));
            if (i + 1 == n.ops.size()) {
                last = c;
                last_end = (std::uint32_t)blk_;
                emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                               "", join, 0, loc, std::nullopt});
            } else {
                std::uint32_t next = new_block("icmp.next");
                emit(ir::Instr{ir::Op::CondBr, {c}, std::nullopt, Ownership::NotAnObject,
                               "", next, false_b, loc, std::nullopt});
                set_block(next);
                left = right;
            }
        }
        set_block(false_b);
        ir::Value z = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        emit(ir::Instr{ir::Op::IntConst, {}, z, Ownership::NotAnObject,
                       "0", 0, 0, loc, std::nullopt});
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", join, 0, loc, std::nullopt});
        std::uint32_t false_end = (std::uint32_t)blk_;
        set_block(join);
        *out = emit_bool_phi({last, z}, {last_end, false_end}, loc);
        return true;
    }

    bool try_int_predicate(const expr& e, ir::Value* out, bool* ok) {
        if (force_boxed_ints_) return false;
        const Compare* n = std::get_if<Compare>(&e.v);
        if (!n || !can_int_compare(*n)) return false;
        std::uint32_t deopt = new_block("icmp.deopt");
        ir::Value fast;
        if (!emit_int_cmp_i32(*n, &fast, deopt, n->loc)) {
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", deopt, 0, n->loc, std::nullopt});
            set_block(deopt);
            return false;
        }
        std::uint32_t done = new_block("icmp.done");
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", done, 0, n->loc, std::nullopt});
        std::uint32_t fast_end = (std::uint32_t)blk_;
        set_block(deopt);
        ir::Value boxed = lower_predicate_boxed(e, ok);
        if (!*ok) return false;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", done, 0, n->loc, std::nullopt});
        std::uint32_t deopt_end = (std::uint32_t)blk_;
        set_block(done);
        *out = emit_bool_phi({fast, boxed}, {fast_end, deopt_end}, n->loc);
        return true;
    }

    ir::Value lower_compare_boxed(const Compare& n, bool* ok) {
        if (n.ops.size() > 1) return lower_chained_compare(n, ok);
        ir::Value l = lower_expr(*n.left, ok);        if (!*ok) return {};
        ir::Value r = lower_expr(n.comparators[0], ok); if (!*ok) return {};
        return compare_one(l, r, n.ops[0], n.loc, ok);
    }

    bool try_int_compare_box(const Compare& n, ir::Value* out, bool* ok) {
        if (force_boxed_ints_ || !can_int_compare(n)) return false;
        std::uint32_t deopt = new_block("icmp.box.deopt");
        ir::Value pred;
        if (!emit_int_cmp_i32(n, &pred, deopt, n.loc)) {
            emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                           "", deopt, 0, n.loc, std::nullopt});
            set_block(deopt);
            return false;
        }
        std::uint32_t done = new_block("icmp.box.done");
        ir::Value fast_b = box_bool(pred, n.loc, ok);
        if (!*ok) return false;
        // Leave owned_ before the deopt arm is lowered: a pad built there
        // that decrefs fast_b would not dominate (the ifexp scar).
        forget(fast_b);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", done, 0, n.loc, std::nullopt});
        std::uint32_t fast_end = (std::uint32_t)blk_;
        set_block(deopt);
        ir::Value boxed = lower_compare_boxed(n, ok);
        if (!*ok) return false;
        forget(boxed);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", done, 0, n.loc, std::nullopt});
        std::uint32_t deopt_end = (std::uint32_t)blk_;
        set_block(done);
        *out = emit_phi({fast_b, boxed}, {fast_end, deopt_end}, n.loc);
        return true;
    }

    ir::Value lower_compare(const Compare& n, bool* ok) {
        if (n.ops.size() != n.comparators.size() || n.ops.empty()) {
            *ok = err("malformed comparison", "Compare", n.loc);
            return {};
        }
        // C18: warn on is / is not over a float candidate. One pass over the
        // comparison positions covers a single test and a chained `x is y is
        // z`; each position i compares (i==0 ? left : comparators[i-1]) with
        // comparators[i]. warn_float_identity drops the None-check idiom.
        for (std::size_t i = 0; i < n.ops.size(); ++i) {
            if (!std::holds_alternative<Is>(n.ops[i].v)
                && !std::holds_alternative<IsNot>(n.ops[i].v))
                continue;
            const expr& lhs = (i == 0) ? *n.left : n.comparators[i - 1];
            warn_float_identity(lhs, n.comparators[i], n.loc);
        }
        ir::Value boxed;
        if (try_int_compare_box(n, &boxed, ok)) return boxed;
        if (!*ok) return {};
        // `a < b < c` is `a < b and b < c` with b evaluated ONCE and c not
        // evaluated at all when the first test fails. Both are observable, so
        // it gets the same short-circuit shape as `and` -- never
        // `(a < b) < c`, which is a different program.
        if (n.ops.size() > 1) return lower_chained_compare(n, ok);
        ir::Value l = lower_expr(*n.left, ok);        if (!*ok) return {};
        ir::Value r = lower_expr(n.comparators[0], ok); if (!*ok) return {};

        ir::Value out;
        std::visit(ov{
            // Py_LT=0 Py_LE=1 Py_EQ=2 Py_NE=3 Py_GT=4 Py_GE=5
            [&](const Lt&)    { out = rich(l, r, 0, n.loc, ok); },
            [&](const LtE&)   { out = rich(l, r, 1, n.loc, ok); },
            [&](const Eq&)    { out = rich(l, r, 2, n.loc, ok); },
            [&](const NotEq&) { out = rich(l, r, 3, n.loc, ok); },
            [&](const Gt&)    { out = rich(l, r, 4, n.loc, ok); },
            [&](const GtE&)   { out = rich(l, r, 5, n.loc, ok); },
            [&](const Is&)    { out = identity(l, r, false, n.loc, ok); },
            [&](const IsNot&) { out = identity(l, r, true,  n.loc, ok); },
            // `x in y` is PySequence_Contains(y, x): the container first.
            [&](const In&)    { out = contains(r, l, false, n.loc, ok); },
            [&](const NotIn&) { out = contains(r, l, true,  n.loc, ok); },
        }, n.ops[0].v);
        return out;
    }

    ir::Value compare_one(const ir::Value& l, const ir::Value& r,
                          const cmpop& op, const SourceLoc& loc, bool* ok) {
        ir::Value out;
        std::visit(ov{
            [&](const Lt&)    { out = rich(l, r, 0, loc, ok); },
            [&](const LtE&)   { out = rich(l, r, 1, loc, ok); },
            [&](const Eq&)    { out = rich(l, r, 2, loc, ok); },
            [&](const NotEq&) { out = rich(l, r, 3, loc, ok); },
            [&](const Gt&)    { out = rich(l, r, 4, loc, ok); },
            [&](const GtE&)   { out = rich(l, r, 5, loc, ok); },
            [&](const Is&)    { out = identity(l, r, false, loc, ok); },
            [&](const IsNot&) { out = identity(l, r, true,  loc, ok); },
            [&](const In&)    { out = contains(r, l, false, loc, ok); },
            [&](const NotIn&) { out = contains(r, l, true,  loc, ok); },
        }, op.v);
        return out;
    }

    // Chained comparisons, built NESTED rather than as a loop.
    //
    // `a < b < c` is `a < b and b < c` with b evaluated once and c not
    // evaluated when the first test fails. The obvious loop shape is wrong:
    // the comparand is defined inside the branch that evaluates it, so
    // releasing it after the join reaches a path where it was never defined.
    // LLVM's verifier says so as "Instruction does not dominate all uses".
    //
    // Nesting fixes it structurally -- every release sits in a block dominated
    // by the definition, and the short-circuit path gets its own block so it
    // can release the comparand it is abandoning.
    ir::Value lower_chained_compare(const Compare& n, bool* ok) {
        ir::Value left = lower_expr(*n.left, ok);
        if (!*ok) return {};
        ir::Value r = chain_step(n, 0, left, ok);
        if (*ok && owns(left)) release(left, n.loc);
        return r;
    }

    ir::Value chain_step(const Compare& n, std::size_t i, const ir::Value& left,
                         bool* ok) {
        ir::Value rhs = lower_expr(n.comparators[i], ok);
        if (!*ok) return {};
        ir::Value r = compare_one_keep(left, rhs, n.ops[i], n.loc, ok);
        if (!*ok) return {};
        if (i + 1 == n.ops.size()) {
            if (owns(rhs)) release(rhs, n.loc);
            return r;
        }
        ir::Value t = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        emit(ir::Instr{ir::Op::IsTrue, {r}, t, Ownership::NotAnObject,
                       "PyObject_IsTrue", 0, 0, n.loc, make_landing_pad(n.loc)});
        std::uint32_t next_b  = new_block("cmp.next");
        std::uint32_t short_b = new_block("cmp.short");
        std::uint32_t join    = new_block("cmp.join");
        emit(ir::Instr{ir::Op::CondBr, {t}, std::nullopt, Ownership::NotAnObject,
                       "", next_b, short_b, n.loc, std::nullopt});

        // Short-circuit: the result is r, and the comparand is abandoned here.
        set_block(short_b);
        if (owns(rhs)) emit_decref(rhs, n.loc);
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", join, 0, n.loc, std::nullopt});

        set_block(next_b);
        if (owns(r)) emit_decref(r, n.loc);
        ir::Value inner = chain_step(n, i + 1, rhs, ok);
        if (!*ok) return {};
        if (owns(rhs)) release(rhs, n.loc);
        std::uint32_t inner_end = (std::uint32_t)blk_;
        emit(ir::Instr{ir::Op::Br, {}, std::nullopt, Ownership::NotAnObject,
                       "", join, 0, n.loc, std::nullopt});

        set_block(join);
        forget(r); forget(inner);
        return emit_phi({r, inner}, {short_b, inner_end}, n.loc);
    }

    // Like compare_one but does not consume its operands.
    ir::Value compare_one_keep(const ir::Value& l, const ir::Value& r,
                               const cmpop& op, const SourceLoc& loc, bool* ok) {
        bool lo = owns(l), ro = owns(r);
        if (lo) forget(l);
        if (ro) forget(r);
        ir::Value out = compare_one(l, r, op, loc, ok);
        if (lo) mark_owned(l);
        if (ro) mark_owned(r);
        return out;
    }

    ir::Value rich(const ir::Value& l, const ir::Value& r, std::int64_t opid,
                   const SourceLoc& loc, bool* ok) {
        ir::Value out = call_capi("PyObject_RichCompare", {l, r}, loc, ok,
                                  {l, r}, opid, 2);
        if (*ok) mark_owned(out);
        return out;
    }

    ir::Value identity(const ir::Value& l, const ir::Value& r, bool negate,
                       const SourceLoc& loc, bool* ok) {
        ir::Value b = cur()->fresh(ir::Type{ir::Type::Kind::Bool, {}});
        emit(ir::Instr{ir::Op::Is, {l, r}, b, Ownership::NotAnObject, "",
                       0, 0, loc, std::nullopt});
        if (owns(l)) release(l, loc);
        if (owns(r)) release(r, loc);
        if (negate) b = int_not(b, loc);
        return box_bool(b, loc, ok);
    }

    ir::Value contains(const ir::Value& seq, const ir::Value& item, bool negate,
                       const SourceLoc& loc, bool* ok) {
        ir::Value i = call_capi("PySequence_Contains", {seq, item}, loc, ok,
                                {seq, item});
        if (!*ok) return {};
        if (negate) i = int_not(i, loc);
        return box_bool(i, loc, ok);
    }

    ir::Value lower_unaryop(const UnaryOp& n, bool* ok) {
        ir::Value v = lower_expr(*n.operand, ok);
        if (!*ok) return {};
        ir::Value out;
        std::visit(ov{
            [&](const USub&)   { out = call_capi("PyNumber_Negative", {v}, n.loc, ok, {v});
                                 if (*ok) mark_owned(out); },
            [&](const UAdd&)   { out = call_capi("PyNumber_Positive", {v}, n.loc, ok, {v});
                                 if (*ok) mark_owned(out); },
            [&](const Invert&) { out = call_capi("PyNumber_Invert", {v}, n.loc, ok, {v});
                                 if (*ok) mark_owned(out); },
            // `not x` is truthiness-based, so it goes through the protocol and
            // yields a real bool -- never a bitwise trick on the operand.
            [&](const Not&)    { ir::Value i = call_capi("PyObject_Not", {v}, n.loc, ok, {v});
                                 if (*ok) out = box_bool(i, n.loc, ok); },
        }, n.op.v);
        return out;
    }

    // One interpolation: conversion (!r/!s/!a) first, then format spec.
    // The order matters -- `f"{x!r:>10}"` pads the repr, not the value.
    bool emit_type_params(const std::vector<type_param>& tps, const SourceLoc& loc,
                          ir::Value* tup,
                          std::vector<std::pair<std::string, ir::Value>>* binds) {
        bool ok = true;
        type_param_env_.emplace_back();
        *tup = call_capi_imm("PyTuple_New", {}, (std::int64_t)tps.size(), 0, loc, &ok);
        if (!ok) { type_param_env_.pop_back(); return false; }
        mark_owned(*tup);
        for (std::size_t i = 0; i < tps.size(); ++i) {
            std::string nm;
            int kind = 0;
            const expr* bound = nullptr;
            const expr* deflt = nullptr;
            std::visit(ov{
                [&](const TypeVar& t) {
                    nm = t.name; kind = 0;
                    if (t.bound) bound = &**t.bound;
                    if (t.default_value) deflt = &**t.default_value;
                },
                [&](const TypeVarTuple& t) {
                    nm = t.name; kind = 1;
                    if (t.default_value) deflt = &**t.default_value;
                },
                [&](const ParamSpec& t) {
                    nm = t.name; kind = 2;
                    if (t.default_value) deflt = &**t.default_value;
                },
            }, tps[i].v);
            ir::Value kn = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstInt, {}, kn, Ownership::Owned,
                           std::to_string(kind), 0, 0, loc, std::nullopt});
            mark_owned(kn);
            ir::Value namestr = const_str(nm, loc);
            ir::Value b, d;
            if (bound) {
                b = lower_expr(*bound, &ok);
                if (!ok) { type_param_env_.pop_back(); return false; }
            } else {
                b = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::ConstNone, {}, b, Ownership::Owned, "",
                               0, 0, loc, std::nullopt});
                mark_owned(b);
            }
            if (deflt) {
                d = lower_expr(*deflt, &ok);
                if (!ok) { type_param_env_.pop_back(); return false; }
            } else {
                d = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
                emit(ir::Instr{ir::Op::ConstNone, {}, d, Ownership::Owned, "",
                               0, 0, loc, std::nullopt});
                mark_owned(d);
            }
            ir::Value tv = call_capi("pyc_rt_type_param", {kn, namestr, b, d},
                                     loc, &ok, {kn, namestr, b, d});
            if (!ok) { type_param_env_.pop_back(); return false; }
            mark_owned(tv);
            emit(ir::Instr{ir::Op::IncRef, {tv}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, loc, std::nullopt});
            call_capi_imm("PyTuple_SetItem", {*tup, tv}, (std::int64_t)i, 1, loc, &ok);
            if (!ok) { type_param_env_.pop_back(); return false; }
            binds->push_back({nm, tv});
            type_param_env_.back()[nm] = tv;
        }
        return true;
    }

    bool lower_type_alias(const TypeAlias& n) {
        const Name* nm = n.name ? std::get_if<Name>(&n.name->v) : nullptr;
        if (!nm) return unsupported("type alias target", n.loc);
        bool ok = true;
        ir::Value namestr = const_str(nm->id, n.loc);
        ir::Value params;
        std::vector<std::pair<std::string, ir::Value>> bindings;
        const bool in_class = !class_ns_.empty();
        if (n.type_params.empty()) {
            params = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstNone, {}, params, Ownership::Owned, "",
                           0, 0, n.loc, std::nullopt});
            mark_owned(params);
        } else {
            if (!emit_type_params(n.type_params, n.loc, &params, &bindings))
                return false;
            if (in_class) {
                for (auto& [k, v] : bindings) store_name_keep(k, v, n.loc);
            }
        }
        std::map<std::string, ir::Value> tp_cells;
        for (auto& [k, v] : bindings) {
            ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::CellNew, {}, cell, Ownership::Owned, k,
                           0, 0, n.loc, make_landing_pad(n.loc)});
            mark_owned(cell);
            emit(ir::Instr{ir::Op::CellSet, {cell, v}, std::nullopt,
                           Ownership::NotAnObject, k, 0, 0, n.loc, std::nullopt});
            tp_cells[k] = cell;
        }
        std::set<std::string> reads = nested_reads_expr(*n.value);
        std::vector<std::string> freevars;
        std::vector<ir::Value> closure_cells;
        auto add_free = [&](const std::string& r, ir::Value cell, bool incref) {
            for (const std::string& f2 : freevars) if (f2 == r) return;
            freevars.push_back(r);
            if (incref)
                emit(ir::Instr{ir::Op::IncRef, {cell}, std::nullopt,
                               Ownership::NotAnObject, "", 0, 0, n.loc, std::nullopt});
            closure_cells.push_back(cell);
        };
        for (auto& [k, cell] : tp_cells) add_free(k, cell, true);
        if (!class_dict_cells_.empty())
            add_free("__classdict__", class_dict_cells_.back(), true);
        for (const std::string& r : reads) {
            if (tp_cells.count(r) || r == "__classdict__") continue;
            auto cit = cells_.find(r);
            if (cit == cells_.end()) continue;
            ir::Value c = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, c, Ownership::Owned, r,
                           cit->second, 0, n.loc, make_landing_pad(n.loc)});
            mark_owned(c);
            add_free(r, c, false);
        }
        std::vector<std::string> thunk_locals = freevars;
        FnScope sc = begin_function(nm->id, {}, thunk_locals);
        cur()->freevars = freevars;
        for (const std::string& f2 : freevars) cells_[f2] = locals_[f2];
        ir::Value classdict;
        if (cells_.count("__classdict__")) {
            ir::Value cell = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::LoadLocal, {}, cell, Ownership::Owned,
                           "__classdict__", cells_["__classdict__"], 0, n.loc,
                           make_landing_pad(n.loc)});
            mark_owned(cell);
            classdict = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            ir::Instr cg{ir::Op::CellGet, {cell}, classdict, Ownership::Owned,
                         "__classdict__", 0, 0, n.loc, make_landing_pad(n.loc)};
            cg.imm = 1;
            cg.has_imm = true;
            emit(std::move(cg));
            release(cell, n.loc);
            mark_owned(classdict);
            class_ns_.push_back(classdict);
        }
        ir::Value val = lower_expr(*n.value, &ok);
        if (classdict.valid()) {
            class_ns_.pop_back();
            if (owns(classdict)) release(classdict, n.loc);
        }
        if (ok)
            emit(ir::Instr{ir::Op::Return, {val}, std::nullopt,
                           Ownership::NotAnObject, "", 0, 0, n.loc, std::nullopt});
        std::size_t idx = end_function(sc);
        if (!n.type_params.empty()) {
            if (in_class) {
                for (auto& [k, v] : bindings) {
                    ir::Value key = const_str(k, n.loc);
                    call_capi("pyc_rt_del_if_same", {class_ns_.back(), key, v},
                              n.loc, &ok, {key});
                    if (!ok) return false;
                }
            }
            type_param_env_.pop_back();
        }
        if (!ok) return false;
        ir::Value thunk = make_function_value(idx, nm->id, n.loc, closure_cells);
        for (const ir::Value& c : closure_cells) if (owns(c)) release(c, n.loc);
        ir::Value ta = call_capi("pyc_rt_type_alias", {namestr, thunk, params},
                                 n.loc, &ok, {namestr, thunk, params});
        if (!ok) return false;
        mark_owned(ta);
        store_name(nm->id, ta, n.loc);
        for (auto& [k, v] : tp_cells) if (owns(v)) release(v, n.loc);
        for (auto& [k, v] : bindings) if (owns(v)) release(v, n.loc);
        return true;
    }

    ir::Value lower_interpolation(const Interpolation& n, bool* ok) {
        ir::Value val = lower_expr(*n.value, ok);
        if (!*ok) return {};
        ir::Value expr = const_str(n.str, n.loc);
        ir::Value conv;
        if (n.conversion == 's' || n.conversion == 'r' || n.conversion == 'a') {
            conv = const_str(std::string(1, (char)n.conversion), n.loc);
        } else {
            conv = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstNone, {}, conv, Ownership::Owned, "",
                           0, 0, n.loc, std::nullopt});
            mark_owned(conv);
        }
        ir::Value spec;
        if (n.format_spec && *n.format_spec) {
            spec = lower_expr(**n.format_spec, ok);
            if (!*ok) return {};
        } else {
            spec = const_str("", n.loc);
        }
        ir::Value out = call_capi("pyc_rt_interpolation", {val, expr, conv, spec},
                                  n.loc, ok, {val, expr, conv, spec});
        if (*ok) mark_owned(out);
        return out;
    }

    ir::Value lower_template(const TemplateStr& n, bool* ok) {
        ir::Value parts = call_capi_imm("PyList_New", {}, 0, 0, n.loc, ok);
        if (!*ok) return {};
        mark_owned(parts);
        for (const expr& e : n.values) {
            ir::Value v = lower_expr(e, ok);
            if (!*ok) return {};
            call_capi("PyList_Append", {parts, v}, n.loc, ok, {v});
            if (!*ok) return {};
        }
        ir::Value out = call_capi("pyc_rt_template", {parts}, n.loc, ok, {parts});
        if (*ok) mark_owned(out);
        return out;
    }

    ir::Value lower_formatted(const FormattedValue& n, bool* ok) {
        ir::Value v = lower_expr(*n.value, ok);
        if (!*ok) return {};
        // conversion is -1 when absent; otherwise the ASCII code of r/s/a.
        if (n.conversion == 's' || n.conversion == 'r' || n.conversion == 'a') {
            const char* sym = n.conversion == 'r' ? "PyObject_Repr"
                            : n.conversion == 's' ? "PyObject_Str"
                                                  : "PyObject_ASCII";
            v = call_capi(sym, {v}, n.loc, ok, {v});
            if (!*ok) return {};
            mark_owned(v);
        }
        ir::Value spec;
        if (n.format_spec && *n.format_spec) {
            spec = lower_expr(**n.format_spec, ok);
            if (!*ok) return {};
        }
        // A null spec means "no spec", which is not the same as an empty one
        // for objects with a custom __format__.
        ir::Value out = call_capi("PyObject_Format", {v, spec}, n.loc, ok,
                                  spec.valid() ? std::vector<ir::Value>{v, spec}
                                               : std::vector<ir::Value>{v});
        if (*ok) mark_owned(out);
        return out;
    }

    // f"a{b}c" is the concatenation of its parts. Built with a list and
    // PyUnicode_Join so the cost is one allocation rather than one per piece.
    ir::Value lower_joined(const JoinedStr& n, bool* ok) {
        if (n.values.empty()) return const_str("", n.loc);
        if (n.values.size() == 1) {
            ir::Value only = lower_expr(n.values[0], ok);
            if (!*ok) return {};
            // A lone literal part is already a str; a lone interpolation was
            // formatted above, so both are strings already.
            return only;
        }
        ir::Value parts = call_capi_imm("PyList_New", {}, 0, 0, n.loc, ok);
        if (!*ok) return {};
        mark_owned(parts);
        for (const expr& e : n.values) {
            ir::Value v = lower_expr(e, ok);
            if (!*ok) return {};
            call_capi("PyList_Append", {parts, v}, n.loc, ok, {v});
            if (!*ok) return {};
        }
        ir::Value sep = const_str("", n.loc);
        ir::Value out = call_capi("PyUnicode_Join", {sep, parts}, n.loc, ok,
                                  {sep, parts});
        if (*ok) mark_owned(out);
        return out;
    }

    // Building a str ALLOCATES, so it can fail, and an unchecked failure is a
    // null passed straight into the next C-API call.
    //
    // CPython never hits this: its name constants are interned into co_names
    // at compile time, so an attribute access allocates nothing. pyc creates a
    // fresh str per access at run time, which makes every one of them a
    // failure point that CPython does not have.
    //
    // It is reachable. Lib/test/test_pyexpat's test_error_path_no_crash
    // deliberately installs a no-memory hook, and the very next attribute name
    // came back null and went into PyObject_GetAttr as the name -- SIGSEGV
    // where CPython raises MemoryError. codegen's check() was already there and
    // did nothing, because it returns early without an error edge and this site
    // never attached one.
    ir::Value const_str(const std::string& text, const SourceLoc& loc) {
        ir::Value v = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
        emit(ir::Instr{ir::Op::ConstStr, {}, v, Ownership::Owned, text,
                       0, 0, loc, make_landing_pad(loc)});
        mark_owned(v);
        return v;
    }

    // A call with keywords goes through PyObject_Call(callable, args, kwargs)
    // rather than the vectorcall fast path: building the tuple and dict is the
    // straightforward form, and correctness comes first (CHARTER §1).
    // f(*xs, k=v): the positional count is only known at run time, so the
    // argument tuple is built by splicing and the call goes through
    // PyObject_Call rather than the vectorcall fast path.
    // Build the keyword dict, splicing any `**mapping` with PyDict_Update.
    // A later key wins, which is the order Python specifies.
    ir::Value build_kwargs(const std::vector<keyword>& kws,
                           const SourceLoc& loc, bool* ok) {
        ir::Value kw = call_capi("PyDict_New", {}, loc, ok);
        if (!*ok) return {};
        mark_owned(kw);
        for (const keyword& k : kws) {
            ir::Value val = lower_expr(*k.value, ok);
            if (!*ok) return {};
            if (k.arg) {
                ir::Value key = const_str(*k.arg, loc);
                call_capi("PyDict_SetItem", {kw, key, val}, loc, ok, {key, val});
            } else {
                call_capi("PyDict_Update", {kw, val}, loc, ok, {val});
            }
            if (!*ok) return {};
        }
        return kw;
    }

    ir::Value lower_call_starred(const Call& c, const ir::Value& fn, bool* ok) {
        // f(*args) must pass that tuple through to tp_call so identity is
        // preserved (PEP 590). Splicing into a new tuple broke assertIs.
        if (c.args.size() == 1 && std::holds_alternative<Starred>(c.args[0].v)) {
            ir::Value v = lower_expr(*std::get<Starred>(c.args[0].v).value, ok);
            if (!*ok) return {};
            ir::Value kw = const_null(c.loc);
            if (!c.keywords.empty()) {
                kw = build_kwargs(c.keywords, c.loc, ok);
                if (!*ok) return {};
            }
            ir::Value out = call_capi("pyc_rt_call_ex", {fn, v, kw}, c.loc, ok,
                                      {fn, v, kw});
            if (*ok) mark_owned(out);
            return out;
        }
        ir::Value tup = lower_spliced(c.args, "PyTuple", c.loc, ok);
        if (!*ok) return {};
        ir::Value kw;
        if (!c.keywords.empty()) {
            kw = build_kwargs(c.keywords, c.loc, ok);
            if (!*ok) return {};
        }
        std::vector<ir::Value> consume{fn, tup};
        if (kw.valid()) consume.push_back(kw);
        ir::Value out = call_capi("pyc_rt_call_ex", {fn, tup, kw}, c.loc, ok, consume);
        if (*ok) mark_owned(out);
        return out;
    }

    ir::Value lower_call_kw(const Call& c, const ir::Value& fn,
                            const std::vector<ir::Value>& all, bool* ok,
                            bool method_form = false) {
        bool splat = false;
        for (const keyword& k : c.keywords) if (!k.arg) splat = true;
        if (!splat) {
            std::string csv;
            std::vector<ir::Value> args = all;
            for (const keyword& k : c.keywords) {
                if (!csv.empty()) csv += ',';
                csv += *k.arg;
                ir::Value v = lower_expr(*k.value, ok);
                if (!*ok) return {};
                args.push_back(v);
            }
            ir::Value out = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            std::vector<ir::Value> saved = args;
            std::string tag = (method_form ? "methkw:" : "kw:") + csv;
            emit(ir::Instr{ir::Op::CallObject, std::move(args), out,
                           Ownership::Owned, std::move(tag), 0, 0, c.loc,
                           make_landing_pad(c.loc)});
            for (const ir::Value& a : saved) if (owns(a)) release(a, c.loc);
            mark_owned(out);
            return out;
        }
        std::size_t npos = all.size() - 1;
        ir::Value tup = call_capi_imm("PyTuple_New", {}, (std::int64_t)npos, 0, c.loc, ok);
        if (!*ok) return {};
        mark_owned(tup);
        for (std::size_t i = 0; i < npos; ++i) {
            call_capi_imm("PyTuple_SetItem", {tup, all[i + 1]},
                          (std::int64_t)i, 1, c.loc, ok);
            if (!*ok) return {};
        }
        ir::Value kw = build_kwargs(c.keywords, c.loc, ok);
        if (!*ok) return {};
        ir::Value out = call_capi("pyc_rt_call_ex", {fn, tup, kw}, c.loc, ok,
                                  {fn, tup, kw});
        if (*ok) mark_owned(out);
        return out;
    }

    ir::Value lower_binop(const BinOp& b, bool* ok) {
        ir::Value l = lower_expr(*b.left, ok);   if (!*ok) return {};
        ir::Value r = lower_expr(*b.right, ok);  if (!*ok) return {};
        const char* sym = nullptr;
        std::visit(ov{
            [&](const Add&)      { sym = "PyNumber_Add"; },
            [&](const Sub&)      { sym = "PyNumber_Subtract"; },
            [&](const Mult&)     { sym = "PyNumber_Multiply"; },
            [&](const Div&)      { sym = "PyNumber_TrueDivide"; },
            [&](const FloorDiv&) { sym = "PyNumber_FloorDivide"; },
            [&](const Mod&)      { sym = "PyNumber_Remainder"; },
            [&](const Pow&)      { sym = "PyNumber_Power"; },
            [&](const LShift&)   { sym = "PyNumber_Lshift"; },
            [&](const RShift&)   { sym = "PyNumber_Rshift"; },
            [&](const BitOr&)    { sym = "PyNumber_Or"; },
            [&](const BitXor&)   { sym = "PyNumber_Xor"; },
            [&](const BitAnd&)   { sym = "PyNumber_And"; },
            [&](const MatMult&)  { sym = "PyNumber_MatrixMultiply"; },
        }, b.op.v);
        if (!sym) { *ok = unsupported("this binary operator", b.loc); return {}; }
        // PyNumber_Power is ternary: `a ** b` is pow(a, b, None).
        if (std::string(sym) == "PyNumber_Power") {
            ir::Value none = cur()->fresh(ir::Type{ir::Type::Kind::Boxed, {}});
            emit(ir::Instr{ir::Op::ConstNone, {}, none, Ownership::Owned, "",
                           0, 0, b.loc, std::nullopt});
            mark_owned(none);
            ir::Value out2 = call_capi(sym, {l, r, none}, b.loc, ok, {l, r, none});
            if (*ok) mark_owned(out2);
            return out2;
        }
        ir::Value out = call_capi(sym, {l, r}, b.loc, ok, {l, r});
        if (*ok) mark_owned(out);
        if (*ok && std::string(sym) == "PyNumber_Multiply")
            call_capi("pyc_rt_tuple_maybe_untrack", {out}, b.loc, ok);
        return out;
    }
};

}  // namespace

bool lower_to_ir(const ast::mod& tree, const std::string& file,
                 ir::Module& out, DiagnosticSink& diags,
                 const std::vector<GenexpEntry>& genexps,
                 const std::vector<FuncCodeEntry>& func_codes,
                 const std::vector<AnnotationEntry>& annotations) {
    out.source_file = file;
    Lowerer l(out, diags, genexps, func_codes, annotations);
    return l.lower_module(tree);
}

}  // namespace pyc
