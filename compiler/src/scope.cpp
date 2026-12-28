// Scope analysis: which names are LOCAL to a function.
//
// Python's rule is not "assigned before use" but "assigned anywhere in the
// body makes it local throughout", which is why
//
//     x = 1
//     def f():
//         print(x)     # UnboundLocalError, not 1
//         x = 2
//
// raises rather than printing. Getting this wrong does not crash -- it reads
// the global and returns a plausible wrong answer, which is the P0 class.
//
// Exhaustive over stmt by construction: a binding form CPython adds must break
// this build rather than silently not binding (I4).
#include <functional>
#include "pyc/ast/generated.hpp"

#include <cerrno>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

namespace pyc {

using namespace pyc::ast;

namespace {

struct Collector {
    std::set<std::string> bound;      // assigned somewhere in this scope
    std::set<std::string> declared_global;
    std::set<std::string> declared_nonlocal;
    // A valueless `a: int` marks the name local in the symbol table, but
    // CPython allocates no fast local unless the name is referenced. real_bound
    // is every binding that does allocate; ann_only is the rest.
    std::set<std::string> real_bound;
    std::set<std::string> ann_only;
    // Names bound by an inlined list/set/dict comprehension in this scope.
    // comp_only is that set minus every name that is also a real binding.
    std::set<std::string> comp_targets;
    std::set<std::string> comp_only;

    void bind_real(const std::string& id) {
        bound.insert(id);
        real_bound.insert(id);
        ann_only.erase(id);
        // A later real assignment wins: `i = 7` then `[i for i in ...]` is a
        // normal local, and the comprehension only borrows the slot.
        comp_only.erase(id);
    }

    // PEP 709: the comprehension target occupies a fast slot, but a name that
    // is not otherwise assigned is not a local for loads. CPython emits
    // LOAD_GLOBAL / LOAD_NAME for it (NameError), not LOAD_FAST.
    void bind_comp(const expr& e) {
        std::visit(ov{
            [&](const Name& n) {
                bound.insert(n.id);
                comp_targets.insert(n.id);
                if (!real_bound.count(n.id)) comp_only.insert(n.id);
            },
            [&](const Tuple& t)   { for (const expr& x : t.elts) bind_comp(x); },
            [&](const List& l)    { for (const expr& x : l.elts) bind_comp(x); },
            [&](const Starred& s) { if (s.value) bind_comp(*s.value); },
            [&](const Attribute&) {}, [&](const Subscript&) {},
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

    // Only a bare Name binds. `a.b = 1` and `a[0] = 1` mutate an object; they
    // do not create a local.
    void target(const expr& e) {
        std::visit(ov{
            [&](const Name& n)    { bind_real(n.id); },
            [&](const Tuple& t)   { for (const expr& x : t.elts) target(x); },
            [&](const List& l)    { for (const expr& x : l.elts) target(x); },
            [&](const Starred& s) { if (s.value) target(*s.value); },
            [&](const Attribute&) {}, [&](const Subscript&) {},
            // Not binding forms; listed so the visitor stays exhaustive.
            [&](const BinOp&){}, [&](const BoolOp&){}, [&](const NamedExpr& n){
                if (n.target) target(*n.target); },
            [&](const UnaryOp&){}, [&](const Lambda&){}, [&](const IfExp&){},
            [&](const Dict&){}, [&](const Set&){}, [&](const ListComp&){},
            [&](const SetComp&){}, [&](const DictComp&){}, [&](const GeneratorExp&){},
            [&](const Await&){}, [&](const Yield&){}, [&](const YieldFrom&){},
            [&](const Compare&){}, [&](const Call&){}, [&](const FormattedValue&){},
            [&](const JoinedStr&){}, [&](const TemplateStr&){}, [&](const Interpolation&){},
            [&](const Constant&){}, [&](const Slice&){},
        }, e.v);
    }

    // PEP 572: a walrus binds in the CONTAINING scope, and inside a
    // comprehension that means the scope containing the comprehension -- which
    // is this one. `target()` already handles NamedExpr, but it is only ever
    // reached for an assignment TARGET, so a walrus buried in an expression
    // was never seen at all.
    //
    // Not descended into: def, class and lambda bodies are separate scopes and
    // a walrus there binds in THEM. Comprehensions and generator expressions
    // are descended into precisely because they are the case PEP 572 calls out.
    void walrus(const expr& e) {
        std::function<void(const expr&)> go = [&](const expr& x) {
            std::visit(ov{
                [&](const NamedExpr& n){ if (n.target) target(*n.target);
                                         go(*n.value); },
                [&](const BinOp& n){ go(*n.left); go(*n.right); },
                [&](const BoolOp& n){ for (const expr& v : n.values) go(v); },
                [&](const UnaryOp& n){ go(*n.operand); },
                [&](const Compare& n){ go(*n.left);
                                       for (const expr& v : n.comparators) go(v); },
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
                [&](const Await& n){ go(*n.value); },
                [&](const Yield& n){ if (n.value) go(**n.value); },
                [&](const YieldFrom& n){ go(*n.value); },
                [&](const FormattedValue& n){ go(*n.value); },
                [&](const JoinedStr& n){ for (const expr& v : n.values) go(v); },
                [&](const TemplateStr& n){ for (const expr& v : n.values) go(v); },
                [&](const Interpolation& n){ go(*n.value); },
                // CPython 3.12+ inlines sync comprehensions (PEP 709): the
                // loop target is a FAST LOCAL of the enclosing function, so it
                // must land in this scope's local set or the lowered layout
                // diverges from the adopted code object's co_varnames and the
                // function falls back to the eval stub. A generator expression
                // is NOT inlined (it is its own frame), so its target stays in
                // that frame.
                [&](const ListComp& n){ for (const comprehension& g : n.generators)
                                            bind_comp(*g.target);
                                        comp_walrus(n.generators, &*n.elt, nullptr, go); },
                [&](const SetComp& n){ for (const comprehension& g : n.generators)
                                          bind_comp(*g.target);
                                      comp_walrus(n.generators, &*n.elt, nullptr, go); },
                [&](const GeneratorExp& n){ comp_walrus(n.generators, &*n.elt, nullptr, go); },
                [&](const DictComp& n){ for (const comprehension& g : n.generators)
                                           bind_comp(*g.target);
                                       comp_walrus(n.generators, &*n.value, &*n.key, go); },
                [&](const Lambda&){},          // its own scope
                [&](const Name&){}, [&](const Constant&){},
            }, x.v);
        };
        go(e);
    }

    template <class F>
    void comp_walrus(const std::vector<comprehension>& gens, const expr* elt,
                     const expr* key, F&& go) {
        if (elt) go(*elt);
        if (key) go(*key);
        for (const comprehension& g : gens) {
            go(*g.iter);
            for (const expr& c : g.ifs) go(c);
        }
    }

    void block(const std::vector<stmt>& body) { for (const stmt& s : body) one(s); }

    void one(const stmt& s) {
        std::visit(ov{
            [&](const Assign& n)    { for (const expr& t : n.targets) target(t);
                                      walrus(*n.value); },
            [&](const AugAssign& n) { if (n.target) target(*n.target);
                                      walrus(*n.value); },
            [&](const AnnAssign& n) {
                // `a: int = 1` stores. `a: int` does not, and the annotation
                // expression itself is not a use (`a: a` allocates nothing).
                if (n.target && n.simple) {
                    if (const Name* nm = std::get_if<Name>(&n.target->v)) {
                        if (n.value) bind_real(nm->id);
                        else if (!real_bound.count(nm->id)) {
                            bound.insert(nm->id);
                            ann_only.insert(nm->id);
                        }
                    } else {
                        target(*n.target);
                    }
                }
                if (n.value) walrus(**n.value);
            },
            [&](const For& n)       { if (n.target) target(*n.target);
                                      walrus(*n.iter);
                                      block(n.body); block(n.orelse); },
            [&](const AsyncFor& n)  { if (n.target) target(*n.target);
                                      block(n.body); block(n.orelse); },
            [&](const While& n)     { walrus(*n.test);
                                      block(n.body); block(n.orelse); },
            [&](const If& n)        { walrus(*n.test);
                                      block(n.body); block(n.orelse); },
            [&](const With& n)      { for (const withitem& w : n.items)
                                          if (w.optional_vars) target(**w.optional_vars);
                                      block(n.body); },
            [&](const AsyncWith& n) { for (const withitem& w : n.items)
                                          if (w.optional_vars) target(**w.optional_vars);
                                      block(n.body); },
            [&](const Try& n)       { block(n.body); block(n.orelse); block(n.finalbody);
                                      for (const excepthandler& h : n.handlers) handler(h); },
            [&](const TryStar& n)   { block(n.body); block(n.orelse); block(n.finalbody);
                                      for (const excepthandler& h : n.handlers) handler(h); },
            [&](const Match& n)     { for (const match_case& c : n.cases) block(c.body); },
            // A def or class binds ITS OWN NAME here, but its body is a
            // separate scope and must not be descended into.
            [&](const FunctionDef& n)      { bind_real(n.name); },
            [&](const AsyncFunctionDef& n) { bind_real(n.name); },
            [&](const ClassDef& n)         { bind_real(n.name); },
            [&](const Import& n)      { for (const alias& a : n.names)
                                            bind_real(a.asname ? *a.asname
                                                              : a.name.substr(0, a.name.find('.'))); },
            [&](const ImportFrom& n)  { for (const alias& a : n.names)
                                            bind_real(a.asname ? *a.asname : a.name); },
            [&](const Global& n)      { for (const std::string& x : n.names) declared_global.insert(x); },
            [&](const Nonlocal& n)    { for (const std::string& x : n.names) declared_nonlocal.insert(x); },
            [&](const TypeAlias& n)   { if (n.name) target(*n.name); },
            [&](const Delete& n)      { for (const expr& t : n.targets) target(t); },
            [&](const Return& n){ if (n.value) walrus(**n.value); },
            [&](const Expr& n){ walrus(*n.value); },
            [&](const Pass&){},
            [&](const Break&){}, [&](const Continue&){}, [&](const Raise&){},
            [&](const Assert&){},
        }, s.v);
    }

    void handler(const excepthandler& h) {
        std::visit(ov{
            [&](const ExceptHandler& eh) {
                if (eh.name) bind_real(*eh.name);
                block(eh.body);
            },
        }, h.v);
    }
};

}  // namespace

// Names a function body references, for the annotation-only filter below.
// Defined after this declaration; it calls function_locals on nested bodies.
std::set<std::string> annotation_uses(const std::vector<stmt>& body);
std::set<std::string> all_writes(const std::vector<stmt>& body);

// Locals = everything bound in the body, plus the parameters, minus anything
// explicitly declared global or nonlocal. A valueless annotation whose name
// nothing reads is not a slot: CPython's symbol table marks it local and
// then the compiler drops it (`def f(): a: int` has empty co_varnames).
std::vector<std::string> function_locals(const std::vector<std::string>& params,
                                         const std::vector<stmt>& body) {
    Collector c;
    c.block(body);
    if (!c.ann_only.empty()) {
        std::set<std::string> uses = annotation_uses(body);
        for (const std::string& n : c.ann_only)
            if (!uses.count(n)) c.bound.erase(n);
    }
    std::vector<std::string> out = params;
    for (const std::string& n : c.bound) {
        if (c.declared_global.count(n) || c.declared_nonlocal.count(n)) continue;
        bool dup = false;
        for (const std::string& p : out) if (p == n) { dup = true; break; }
        if (!dup) out.push_back(n);
    }
    return out;
}

// References that force CPython to keep a slot for an annotation-only name.
// The function's own `a: int` annotation is not one (`a: a` allocates nothing);
// a nested parameter annotation, a class body, a lambda, and a comprehension
// are. Nested locals shadow. This is not NestedReads: that walker feeds
// closure analysis and deliberately counts annotation targets.
namespace {

struct AnnUses {
    std::set<std::string> out;
    std::vector<std::set<std::string>> shadow;
    std::set<std::string> class_shadow;
    bool use_class_shadow = false;
    // Comprehension targets and match bindings leak into THIS function only.
    // Inside a nested function or a class they belong to that scope.
    bool leak_bindings = true;

    bool hidden(const std::string& id) const {
        if (use_class_shadow && class_shadow.count(id)) return true;
        for (const std::set<std::string>& s : shadow)
            if (s.count(id)) return true;
        return false;
    }

    void use(const std::string& id) {
        if (!hidden(id)) out.insert(id);
    }

    void note(const Name& n) {
        if (std::holds_alternative<Load>(n.ctx.v) || std::holds_alternative<Del>(n.ctx.v))
            use(n.id);
    }

    std::set<std::string> param_names(const arguments& a) const {
        std::set<std::string> names;
        for (const arg& p : a.posonlyargs) names.insert(p.arg);
        for (const arg& p : a.args) names.insert(p.arg);
        for (const arg& p : a.kwonlyargs) names.insert(p.arg);
        if (a.vararg) names.insert((*a.vararg)->arg);
        if (a.kwarg) names.insert((*a.kwarg)->arg);
        return names;
    }

    void binding_names(const expr& e, std::set<std::string>& names) {
        std::visit(ov{
            [&](const Name& n)    { names.insert(n.id); },
            [&](const Tuple& t)   { for (const expr& x : t.elts) binding_names(x, names); },
            [&](const List& t)    { for (const expr& x : t.elts) binding_names(x, names); },
            [&](const Starred& s) { if (s.value) binding_names(*s.value, names); },
            [&](const Attribute&) {}, [&](const Subscript&) {},
            [&](const BinOp&) {}, [&](const BoolOp&) {}, [&](const NamedExpr&) {},
            [&](const UnaryOp&) {}, [&](const Lambda&) {}, [&](const IfExp&) {},
            [&](const Dict&) {}, [&](const Set&) {}, [&](const ListComp&) {},
            [&](const SetComp&) {}, [&](const DictComp&) {}, [&](const GeneratorExp&) {},
            [&](const Await&) {}, [&](const Yield&) {}, [&](const YieldFrom&) {},
            [&](const Compare&) {}, [&](const Call&) {}, [&](const FormattedValue&) {},
            [&](const JoinedStr&) {}, [&](const TemplateStr&) {}, [&](const Interpolation&) {},
            [&](const Constant&) {}, [&](const Slice&) {},
        }, e.v);
    }

    void expr_(const expr& e) {
        std::visit(ov{
            [&](const Name& n) { note(n); },
            [&](const Lambda& n) { walk_lambda(n); },
            [&](const ListComp& n) { comp(n.generators, &*n.elt, nullptr); },
            [&](const SetComp& n) { comp(n.generators, &*n.elt, nullptr); },
            [&](const DictComp& n) { comp(n.generators, &*n.value, &*n.key); },
            [&](const GeneratorExp& n) { comp(n.generators, &*n.elt, nullptr); },
            [&](const BinOp& n) { expr_(*n.left); expr_(*n.right); },
            [&](const BoolOp& n) { for (const expr& v : n.values) expr_(v); },
            [&](const UnaryOp& n) { expr_(*n.operand); },
            [&](const Compare& n) { expr_(*n.left);
                                    for (const expr& v : n.comparators) expr_(v); },
            [&](const Call& n) { expr_(*n.func);
                                 for (const expr& v : n.args) expr_(v);
                                 for (const keyword& k : n.keywords) expr_(*k.value); },
            [&](const Attribute& n) { expr_(*n.value); },
            [&](const Subscript& n) { expr_(*n.value); expr_(*n.slice); },
            [&](const IfExp& n) { expr_(*n.test); expr_(*n.body); expr_(*n.orelse); },
            [&](const Tuple& n) { for (const expr& v : n.elts) expr_(v); },
            [&](const List& n) { for (const expr& v : n.elts) expr_(v); },
            [&](const Set& n) { for (const expr& v : n.elts) expr_(v); },
            [&](const Dict& n) { for (const auto& k : n.keys) if (k && *k) expr_(**k);
                                 for (const expr& v : n.values) expr_(v); },
            [&](const Starred& n) { expr_(*n.value); },
            [&](const Slice& n) { if (n.lower && *n.lower) expr_(**n.lower);
                                  if (n.upper && *n.upper) expr_(**n.upper);
                                  if (n.step && *n.step) expr_(**n.step); },
            [&](const NamedExpr& n) { expr_(*n.value);
                                      if (n.target) expr_(*n.target); },
            [&](const Await& n) { expr_(*n.value); },
            [&](const Yield& n) { if (n.value) expr_(**n.value); },
            [&](const YieldFrom& n) { expr_(*n.value); },
            [&](const FormattedValue& n) { expr_(*n.value);
                                           if (n.format_spec && *n.format_spec)
                                               expr_(**n.format_spec); },
            [&](const JoinedStr& n) { for (const expr& v : n.values) expr_(v); },
            [&](const TemplateStr& n) { for (const expr& v : n.values) expr_(v); },
            [&](const Interpolation& n) { expr_(*n.value);
                                          if (n.format_spec && *n.format_spec)
                                              expr_(**n.format_spec); },
            [&](const Constant&) {},
        }, e.v);
    }

    void comp(const std::vector<comprehension>& gens, const expr* elt, const expr* key) {
        if (!gens.empty()) expr_(*gens[0].iter);
        std::set<std::string> loops;
        for (const comprehension& g : gens) binding_names(*g.target, loops);
        if (leak_bindings)
            for (const std::string& id : loops) use(id);
        shadow.push_back(std::move(loops));
        if (elt) expr_(*elt);
        if (key) expr_(*key);
        for (const comprehension& g : gens) {
            expr_(*g.target);
            for (const expr& c : g.ifs) expr_(c);
        }
        for (std::size_t i = 1; i < gens.size(); ++i) expr_(*gens[i].iter);
        shadow.pop_back();
    }

    void annotate_arg(const arg& p) {
        if (p.annotation) expr_(**p.annotation);
    }

    void annotate_args(const arguments& a, const std::optional<Box<expr>>& returns) {
        for (const arg& p : a.posonlyargs) annotate_arg(p);
        for (const arg& p : a.args) annotate_arg(p);
        if (a.vararg) annotate_arg(**a.vararg);
        for (const arg& p : a.kwonlyargs) annotate_arg(p);
        if (a.kwarg) annotate_arg(**a.kwarg);
        if (returns && *returns) expr_(**returns);
    }

    std::set<std::string> type_param_names(const std::vector<type_param>& tps) const {
        std::set<std::string> names;
        for (const type_param& tp : tps) {
            std::visit(ov{
                [&](const TypeVar& t) { names.insert(t.name); },
                [&](const ParamSpec& t) { names.insert(t.name); },
                [&](const TypeVarTuple& t) { names.insert(t.name); },
            }, tp.v);
        }
        return names;
    }

    void type_param_exprs(const std::vector<type_param>& tps) {
        // Bounds and defaults see the type parameters (`def g[a: a]` does not
        // close over an outer `a`). Parameter defaults do not: those are
        // walked by the caller, outside this shadow.
        std::set<std::string> names = type_param_names(tps);
        shadow.push_back(names);
        for (const type_param& tp : tps) {
            std::visit(ov{
                [&](const TypeVar& t) {
                    if (t.bound) expr_(**t.bound);
                    if (t.default_value) expr_(**t.default_value);
                },
                [&](const ParamSpec& t) {
                    if (t.default_value) expr_(**t.default_value);
                },
                [&](const TypeVarTuple& t) {
                    if (t.default_value) expr_(**t.default_value);
                },
            }, tp.v);
        }
        shadow.pop_back();
    }

    template <class Fn>
    void walk_func(const Fn& n) {
        bool saved_leak = leak_bindings;
        bool saved_class = use_class_shadow;
        leak_bindings = false;
        use_class_shadow = false;
        for (const expr& d : n.decorator_list) expr_(d);
        for (const expr& d : n.args->defaults) expr_(d);
        for (const auto& kd : n.args->kw_defaults)
            if (kd && *kd) expr_(**kd);
        type_param_exprs(n.type_params);
        // Parameter annotations are not shadowed by the parameters
        // (`def g(a: a)` reads the outer `a`) but type parameters are.
        shadow.push_back(type_param_names(n.type_params));
        annotate_args(*n.args, n.returns);
        std::set<std::string> sh = param_names(*n.args);
        for (const std::string& loc : function_locals({}, n.body)) sh.insert(loc);
        shadow.push_back(std::move(sh));
        for (const stmt& y : n.body) stmt_(y, true);
        shadow.pop_back();
        shadow.pop_back();
        leak_bindings = saved_leak;
        use_class_shadow = saved_class;
    }

    void walk_lambda(const Lambda& n) {
        bool saved_leak = leak_bindings;
        bool saved_class = use_class_shadow;
        leak_bindings = false;
        use_class_shadow = false;
        for (const expr& d : n.args->defaults) expr_(d);
        for (const auto& kd : n.args->kw_defaults)
            if (kd && *kd) expr_(**kd);
        shadow.push_back(param_names(*n.args));
        annotate_args(*n.args, std::nullopt);
        expr_(*n.body);
        shadow.pop_back();
        leak_bindings = saved_leak;
        use_class_shadow = saved_class;
    }

    void walk_class(const ClassDef& n) {
        for (const expr& d : n.decorator_list) expr_(d);
        for (const expr& b : n.bases) expr_(b);
        for (const keyword& k : n.keywords) expr_(*k.value);
        type_param_exprs(n.type_params);
        std::set<std::string> saved_shadow = class_shadow;
        bool saved_use = use_class_shadow;
        bool saved_leak = leak_bindings;
        class_shadow = all_writes(n.body);
        use_class_shadow = true;
        leak_bindings = false;
        for (const stmt& y : n.body) stmt_(y, false);
        class_shadow = std::move(saved_shadow);
        use_class_shadow = saved_use;
        leak_bindings = saved_leak;
    }

    void pattern_names(const pattern& p, std::set<std::string>& names) {
        std::visit(ov{
            [&](const MatchAs& m) {
                if (m.name) names.insert(*m.name);
                if (m.pattern) pattern_names(**m.pattern, names);
            },
            [&](const MatchStar& m) { if (m.name) names.insert(*m.name); },
            [&](const MatchMapping& m) {
                if (m.rest) names.insert(*m.rest);
                for (const pattern& x : m.patterns) pattern_names(x, names);
            },
            [&](const MatchClass& m) {
                for (const pattern& x : m.patterns) pattern_names(x, names);
                for (const pattern& x : m.kwd_patterns) pattern_names(x, names);
            },
            [&](const MatchSequence& m) {
                for (const pattern& x : m.patterns) pattern_names(x, names);
            },
            [&](const MatchOr& m) {
                for (const pattern& x : m.patterns) pattern_names(x, names);
            },
            [&](const MatchValue&) {},
            [&](const MatchSingleton&) {},
        }, p.v);
    }

    void pattern_loads(const pattern& p) {
        std::visit(ov{
            [&](const MatchAs& m) { if (m.pattern) pattern_loads(**m.pattern); },
            [&](const MatchClass& m) {
                expr_(*m.cls);
                for (const pattern& x : m.patterns) pattern_loads(x);
                for (const pattern& x : m.kwd_patterns) pattern_loads(x);
            },
            [&](const MatchMapping& m) {
                for (const expr& k : m.keys) pattern_loads_key(k);
                for (const pattern& x : m.patterns) pattern_loads(x);
            },
            [&](const MatchSequence& m) {
                for (const pattern& x : m.patterns) pattern_loads(x);
            },
            [&](const MatchOr& m) {
                for (const pattern& x : m.patterns) pattern_loads(x);
            },
            [&](const MatchValue& m) { expr_(*m.value); },
            [&](const MatchStar&) {},
            [&](const MatchSingleton&) {},
        }, p.v);
    }

    void pattern_loads_key(const expr& k) { expr_(k); }

    void walk_match(const Match& n, bool skip_ann) {
        expr_(*n.subject);
        for (const match_case& c : n.cases) {
            std::set<std::string> bound;
            pattern_names(*c.pattern, bound);
            pattern_loads(*c.pattern);
            if (leak_bindings)
                for (const std::string& id : bound) use(id);
            shadow.push_back(std::move(bound));
            if (c.guard) expr_(**c.guard);
            for (const stmt& y : c.body) stmt_(y, skip_ann);
            shadow.pop_back();
        }
    }

    // skip_ann: a function body's `b: a` does not read `a`. A class body's does.
    void stmt_(const stmt& s, bool skip_ann) {
        std::visit(ov{
            [&](const FunctionDef& n) { walk_func(n); },
            [&](const AsyncFunctionDef& n) { walk_func(n); },
            [&](const ClassDef& n) { walk_class(n); },
            [&](const Expr& n) { expr_(*n.value); },
            [&](const Return& n) { if (n.value) expr_(**n.value); },
            [&](const Assign& n) { expr_(*n.value);
                                   for (const expr& t : n.targets) expr_(t); },
            [&](const AugAssign& n) { expr_(*n.value); expr_(*n.target); },
            [&](const AnnAssign& n) {
                if (n.value) expr_(**n.value);
                expr_(*n.target);
                if (!skip_ann) expr_(*n.annotation);
            },
            [&](const If& n) { expr_(*n.test);
                               for (const stmt& y : n.body) stmt_(y, skip_ann);
                               for (const stmt& y : n.orelse) stmt_(y, skip_ann); },
            [&](const While& n) { expr_(*n.test);
                                  for (const stmt& y : n.body) stmt_(y, skip_ann);
                                  for (const stmt& y : n.orelse) stmt_(y, skip_ann); },
            [&](const For& n) { expr_(*n.iter); expr_(*n.target);
                                for (const stmt& y : n.body) stmt_(y, skip_ann);
                                for (const stmt& y : n.orelse) stmt_(y, skip_ann); },
            [&](const AsyncFor& n) { expr_(*n.iter); expr_(*n.target);
                                     for (const stmt& y : n.body) stmt_(y, skip_ann);
                                     for (const stmt& y : n.orelse) stmt_(y, skip_ann); },
            [&](const With& n) {
                for (const withitem& w : n.items) {
                    expr_(*w.context_expr);
                    if (w.optional_vars) expr_(**w.optional_vars);
                }
                for (const stmt& y : n.body) stmt_(y, skip_ann);
            },
            [&](const AsyncWith& n) {
                for (const withitem& w : n.items) {
                    expr_(*w.context_expr);
                    if (w.optional_vars) expr_(**w.optional_vars);
                }
                for (const stmt& y : n.body) stmt_(y, skip_ann);
            },
            [&](const Try& n) { try_(n.body, n.orelse, n.finalbody, n.handlers, skip_ann); },
            [&](const TryStar& n) { try_(n.body, n.orelse, n.finalbody, n.handlers, skip_ann); },
            [&](const Match& n) { walk_match(n, skip_ann); },
            [&](const Raise& n) { if (n.exc) expr_(**n.exc);
                                  if (n.cause) expr_(**n.cause); },
            [&](const Assert& n) { expr_(*n.test);
                                   if (n.msg) expr_(**n.msg); },
            [&](const Delete& n) { for (const expr& t : n.targets) expr_(t); },
            [&](const Import&) {},
            [&](const ImportFrom&) {},
            [&](const Global&) {},
            [&](const Nonlocal& n) {
                // Inside a nested function this names the enclosing binding.
                if (!leak_bindings)
                    for (const std::string& x : n.names) use(x);
            },
            [&](const Pass&) {},
            [&](const Break&) {},
            [&](const Continue&) {},
            [&](const TypeAlias& n) { if (n.value) expr_(*n.value); },
        }, s.v);
    }

    void try_(const std::vector<stmt>& body, const std::vector<stmt>& orelse,
              const std::vector<stmt>& finalbody, const std::vector<excepthandler>& handlers,
              bool skip_ann) {
        for (const stmt& y : body) stmt_(y, skip_ann);
        for (const stmt& y : orelse) stmt_(y, skip_ann);
        for (const stmt& y : finalbody) stmt_(y, skip_ann);
        for (const excepthandler& h : handlers) {
            const ExceptHandler& eh = std::get<ExceptHandler>(h.v);
            if (eh.type) expr_(**eh.type);
            for (const stmt& y : eh.body) stmt_(y, skip_ann);
        }
    }
};

}  // namespace

std::set<std::string> annotation_uses(const std::vector<stmt>& body) {
    AnnUses u;
    for (const stmt& s : body) u.stmt_(s, true);
    return u.out;
}

// Names this body explicitly declares `nonlocal`. These are free by
// declaration, NOT by being read: `nonlocal x` followed only by `x = 3` reads
// x nowhere, so a reads-based analysis classifies it as neither local nor free
// and the store silently falls through to the global of the same name. That is
// exactly the silent-wrong-answer shape I1 exists to forbid, so the
// declaration itself has to feed the free-variable set.
std::set<std::string> declared_nonlocals(const std::vector<stmt>& body) {
    Collector c;
    c.block(body);
    return c.declared_nonlocal;
}

// Names this body explicitly declares `global`. Such a name must never be
// captured from an enclosing cell even when one exists under that name: the
// declaration says module scope, and reading the cell instead would silently
// read a different variable.
std::set<std::string> declared_globals(const std::vector<stmt>& body) {
    Collector c;
    c.block(body);
    return c.declared_global;
}

std::set<std::string> walrus_writes(const expr& e) {
    Collector c;
    c.walrus(e);
    return c.bound;
}

// Locals that provably hold nothing but a Python int, and can therefore be
// kept in a machine register instead of on the heap.
//
// The prize is large and measured. Modelling one iteration of `s += i * 3`:
//
//     boxed, refcounts inlined (what pyc emits)   46.3 ns
//     fused expression, one allocation            22.1 ns
//     accumulator never becomes an object          0.3 ns
//
// So the win is not in avoiding dispatch, it is in the value never reaching
// the heap at all -- which is only sound if the value is REALLY always an int.
//
// This analysis is deliberately over-restrictive, on the same reasoning the
// cell analysis above states: a name it misses costs speed, a name it takes
// wrongly is a silent wrong answer. Every rule below therefore rejects on
// anything it cannot see through, and the fixpoint SHRINKS a candidate set.
//
// The scar this has to answer to is on ir::Op::ConstInt: materialising a
// literal into a machine word is how the old tree wrapped factorial(25).
// Overflow is not handled here -- it is handled at the operation, which keeps
// a boxed fallback -- but a name is only offered up if its every binding is
// arithmetic whose overflow the lowering knows how to catch.
namespace {
struct IntCandidates {
    std::set<std::string> cand;
    bool changed = false;

    // `True` is an int by inheritance and must stay a bool: `type(True + 0)`
    // is int but `type(True & True)` is bool, and unboxing would erase that.
    static bool int_literal(const expr& e) {
        const Constant* c = std::get_if<Constant>(&e.v);
        // ConstBool is a SEPARATE alternative from ConstBigInt, which is
        // exactly the distinction needed: `True` must not be unboxed to 1.
        return c && std::holds_alternative<ConstBigInt>(c->value.v);
    }

    // Is this expression certainly an int, given the current candidate set?
    bool is_int(const expr& e) const {
        return std::visit(ov{
            [&](const Constant&) { return int_literal(e); },
            [&](const Name& n)   { return cand.count(n.id) > 0; },
            [&](const BinOp& n)  {
                return int_closed(n.op) && is_int(*n.left) && is_int(*n.right);
            },
            [&](const UnaryOp& n) {
                // `not x` is a bool, not an int, so Not is absent here.
                return (std::holds_alternative<USub>(n.op.v) ||
                        std::holds_alternative<UAdd>(n.op.v) ||
                        std::holds_alternative<Invert>(n.op.v)) && is_int(*n.operand);
            },
            [&](const auto&) { return false; },
        }, e.v);
    }

    // Operators closed over the ints, each with an overflow form the lowering
    // can check. Deliberately absent: `/` is float division whatever its
    // operands, `**` can yield a float (2 ** -1) or an unbounded value from a
    // tiny input, and `@` is not an int operator at all.
    static bool int_closed(const operator_& op) {
        return std::holds_alternative<Add>(op.v)      || std::holds_alternative<Sub>(op.v) ||
               std::holds_alternative<Mult>(op.v)     || std::holds_alternative<FloorDiv>(op.v) ||
               std::holds_alternative<Mod>(op.v)      || std::holds_alternative<LShift>(op.v) ||
               std::holds_alternative<RShift>(op.v)   || std::holds_alternative<BitAnd>(op.v) ||
               std::holds_alternative<BitOr>(op.v)    || std::holds_alternative<BitXor>(op.v);
    }

    // Syntactically `range(a[, b[, c]])`. Says nothing about what `range`
    // resolves to -- see the obligation recorded at the For arm.
    static bool is_range_call(const expr& e) {
        const Call* c = std::get_if<Call>(&e.v);
        if (!c || c->args.empty() || c->args.size() > 3 || !c->keywords.empty())
            return false;
        const Name* f = std::get_if<Name>(&c->func->v);
        return f && f->id == "range";
    }

    // A binding known to produce an int without a value expression to check.
    void bind_int(const expr& target) {
        // Only a bare name. `for a, b in ...` unpacks, and range does not
        // yield tuples anyway.
        if (!std::get_if<Name>(&target.v)) { bind(target, nullptr); return; }
    }

    void drop(const std::string& n) {
        if (cand.erase(n)) changed = true;
    }

    // Any binding of a candidate that is not provably an int disqualifies it.
    // Non-Name targets (a.b, a[0], tuple unpacking, star targets) bind nothing
    // relevant, or bind something whose value this cannot see -- both are
    // handled by dropping every Name they mention.
    void bind(const expr& target, const expr* value) {
        std::visit(ov{
            [&](const Name& n) {
                if (!cand.count(n.id)) return;
                if (!value || !is_int(*value)) drop(n.id);
            },
            [&](const Tuple& t)   {
                // A tuple-literal RHS of matching arity, bare-name targets,
                // and no stars types each element from its counterpart:
                // `a, b = i, i + 1` binds a from i, b from i + 1. The
                // lowering forwards those stores without building a tuple;
                // the i64 slot guards fail closed at runtime, so a wrong
                // prediction costs speed, never correctness.
                if (value && std::holds_alternative<Tuple>(value->v)
                    && std::get<Tuple>(value->v).elts.size() == t.elts.size()) {
                    const Tuple& v = std::get<Tuple>(value->v);
                    bool plain = true;
                    for (const expr& x : t.elts)
                        if (!std::get_if<Name>(&x.v)) { plain = false; break; }
                    for (const expr& x : v.elts)
                        if (std::holds_alternative<Starred>(x.v)) { plain = false; break; }
                    if (plain) {
                        for (std::size_t i = 0; i < t.elts.size(); ++i)
                            bind(t.elts[i], &v.elts[i]);
                        return;
                    }
                }
                // Unpacking yields elements this cannot type. Reject outright.
                for (const expr& x : t.elts) bind(x, nullptr);
            },
            [&](const List& l)    { for (const expr& x : l.elts) bind(x, nullptr); },
            [&](const Starred& x) { if (x.value) bind(*x.value, nullptr); },
            [&](const auto&)      {},
        }, target.v);
    }

    void block(const std::vector<stmt>& body) { for (const stmt& s : body) one(s); }

    void one(const stmt& s) {
        std::visit(ov{
            [&](const Assign& n)    { for (const expr& t : n.targets) bind(t, &*n.value); },
            [&](const AugAssign& n) {
                // `x += e` is `x = x + e` for typing purposes, and x must
                // already be a candidate for the result to be one.
                if (!n.target) return;
                const Name* nm = std::get_if<Name>(&n.target->v);
                if (!nm) return;
                if (!cand.count(nm->id)) return;
                if (!int_closed(n.op) || !is_int(*n.value)) drop(nm->id);
            },
            [&](const AnnAssign& n) { if (n.target) bind(*n.target,
                                          n.value ? &**n.value : nullptr); },
            // `for i in range(...)` is the linchpin, not a nicety. Excluding
            // it left 6 candidates in 1192 locals across the language corpus
            // (0.5%): rejecting the induction variable cascades, because
            // `s += i * 3` cannot type s once i is untyped, so the accumulator
            // goes too and the loops this whole exercise is about select
            // nothing.
            //
            // Whether `range` here IS the builtin is not a static question --
            // the name can be rebound at runtime, including between two
            // executions of the same loop. So this types the target on the
            // syntactic shape and hands the LOWERING an obligation: guard that
            // the callee is the builtin range at loop entry, and run the loop
            // boxed when it is not. An unguarded lowering of this would be a
            // silent wrong answer, which is why the obligation is written here
            // rather than assumed.
            [&](const For& n)       { if (n.target) {
                                          if (is_range_call(*n.iter))
                                              bind_int(*n.target);
                                          else bind(*n.target, nullptr); }
                                      block(n.body); block(n.orelse); },
            [&](const AsyncFor& n)  { if (n.target) bind(*n.target, nullptr);
                                      block(n.body); block(n.orelse); },
            [&](const While& n)     { block(n.body); block(n.orelse); },
            [&](const If& n)        { block(n.body); block(n.orelse); },
            [&](const With& n)      { for (const withitem& w : n.items)
                                          if (w.optional_vars) bind(**w.optional_vars, nullptr);
                                      block(n.body); },
            [&](const AsyncWith& n) { for (const withitem& w : n.items)
                                          if (w.optional_vars) bind(**w.optional_vars, nullptr);
                                      block(n.body); },
            [&](const Try& n)       { block(n.body); block(n.orelse); block(n.finalbody);
                                      for (const excepthandler& h : n.handlers) handler(h); },
            [&](const TryStar& n)   { block(n.body); block(n.orelse); block(n.finalbody);
                                      for (const excepthandler& h : n.handlers) handler(h); },
            // A match capture binds the subject, which this cannot type.
            [&](const Match& n)     { for (const match_case& c : n.cases) {
                                          for (const std::string& b : match_captures(*c.pattern))
                                              drop(b);
                                          block(c.body); } },
            [&](const FunctionDef& n)      { drop(n.name); },
            [&](const AsyncFunctionDef& n) { drop(n.name); },
            [&](const ClassDef& n)         { drop(n.name); },
            [&](const Import& n)      { for (const alias& a : n.names)
                                            drop(a.asname ? *a.asname
                                                          : a.name.substr(0, a.name.find('.'))); },
            [&](const ImportFrom& n)  { for (const alias& a : n.names)
                                            drop(a.asname ? *a.asname : a.name); },
            // `del x` on an unboxed local would need an unbound state this
            // does not model. Cheap to reject, rare in arithmetic code.
            [&](const Delete& n)      { for (const expr& t : n.targets)
                                            if (const Name* nm = std::get_if<Name>(&t.v)) drop(nm->id); },
            [&](const Global& n)      { for (const std::string& x : n.names) drop(x); },
            [&](const Nonlocal& n)    { for (const std::string& x : n.names) drop(x); },
            [&](const TypeAlias& n)   { if (n.name) bind(*n.name, nullptr); },
            [&](const Return&){}, [&](const Expr&){}, [&](const Pass&){},
            [&](const Break&){}, [&](const Continue&){}, [&](const Raise&){},
            [&](const Assert&){},
        }, s.v);
    }

    void handler(const excepthandler& h) {
        std::visit(ov{
            [&](const ExceptHandler& eh) {
                if (eh.name) drop(*eh.name);
                block(eh.body);
            },
        }, h.v);
    }

    // Every name a match case can bind. Over-approximate on purpose.
    static std::vector<std::string> match_captures(const pattern& p) {
        std::vector<std::string> out;
        std::function<void(const pattern&)> go = [&](const pattern& q) {
            std::visit(ov{
                [&](const MatchAs& m)      { if (m.name) out.push_back(*m.name);
                                             if (m.pattern) go(**m.pattern); },
                [&](const MatchStar& m)    { if (m.name) out.push_back(*m.name); },
                [&](const MatchMapping& m) { if (m.rest) out.push_back(*m.rest);
                                             for (const pattern& x : m.patterns) go(x); },
                [&](const MatchSequence& m){ for (const pattern& x : m.patterns) go(x); },
                [&](const MatchOr& m)      { for (const pattern& x : m.patterns) go(x); },
                [&](const MatchClass& m)   { for (const pattern& x : m.patterns) go(x);
                                             for (const pattern& x : m.kwd_patterns) go(x); },
                [&](const MatchValue&){}, [&](const MatchSingleton&){},
            }, q.v);
        };
        go(p);
        return out;
    }
};
}  // namespace

std::set<std::string> all_reads(const std::vector<stmt>& body);
std::set<std::string> comp_only_locals(const std::vector<std::string>& params,
                                      const std::vector<stmt>& body);

// P2h-ii work item 2(a): the float-PARAM typing rule (notes/p2h-ii-findings.md
// B1). A parameter that is a DIRECT operand of a float op forcing it to double
// -- an operand of `/`, or of + - * whose other operand is a const float -- is
// typed float, not int: CPython converts the param to double at exactly those
// operands, so the re-typing is value-preserving and the range-checked int
// path (emit_int_name_fval) is never bypassed. Every other position -- an int
// sub-expression, a float-local other operand, an ambiguous form -- leaves the
// param int (fail closed, I1a).
//
// The scan walks the function's OWN scope only. A param read inside a nested
// function, lambda body, class body, or comprehension is a cell and is already
// erased from both the int and the float sets, so skipping those bodies loses
// nothing; a nested-def decorator/annotation/default/base IS visited because
// it evaluates in this scope. Comprehensions are skipped whole: the only
// enclosing-scope piece (the outermost iterable, `[x for x in p/2]`) missing
// here costs typing, never correctness -- an un-typed p takes the range-checked
// int path exactly as today.
namespace {
struct ForcedFloatParams {
    const std::vector<std::string>& params;
    std::set<std::string> out;

    static bool is_const_float(const expr& e) {
        const Constant* c = std::get_if<Constant>(&e.v);
        return c && std::holds_alternative<ConstFloat>(c->value.v);
    }
    void note(const expr& e) {
        const Name* n = std::get_if<Name>(&e.v);
        if (!n) return;
        for (const std::string& p : params)
            if (p == n->id) { out.insert(n->id); return; }
    }

    // The B1 positions, at the BinOp only. UnaryOp is deliberately absent:
    // `-p / 2` parses as (-p)/2, and the conservative miss keeps p on the
    // range-checked int path. Sound, just not float-typed.
    void binop(const BinOp& b) {
        if (!b.left || !b.right) return;
        if (std::holds_alternative<Div>(b.op.v)) {
            note(*b.left);
            note(*b.right);
        } else if (std::holds_alternative<Add>(b.op.v)
                   || std::holds_alternative<Sub>(b.op.v)
                   || std::holds_alternative<Mult>(b.op.v)) {
            if (is_const_float(*b.right)) note(*b.left);
            if (is_const_float(*b.left)) note(*b.right);
        }
    }

    void expr_(const expr& e);
    void anns(const arguments& a);
    void stmt_(const stmt& s);
};

void ForcedFloatParams::expr_(const expr& e) {
    std::visit(ov{
        [&](const BinOp& n) {
            binop(n);
            if (n.left) expr_(*n.left);
            if (n.right) expr_(*n.right);
        },
        // A lambda's defaults evaluate in THIS scope; its body is the lambda's.
        [&](const Lambda& n) {
            for (const expr& d : n.args->defaults) expr_(d);
            for (const auto& kd : n.args->kw_defaults)
                if (kd.has_value()) expr_(**kd);
        },
        // Comprehensions are skipped whole (see the comment above).
        [&](const ListComp& n)   {(void)n;},
        [&](const SetComp& n)    {(void)n;},
        [&](const DictComp& n)   {(void)n;},
        [&](const GeneratorExp& n){(void)n;},
        [&](const BoolOp& n)   { for (const expr& v : n.values) expr_(v); },
        [&](const UnaryOp& n)  { if (n.operand) expr_(*n.operand); },
        [&](const Compare& n)  { if (n.left) expr_(*n.left);
                                 for (const expr& v : n.comparators) expr_(v); },
        [&](const Call& n)     { if (n.func) expr_(*n.func);
                                 for (const expr& v : n.args) expr_(v);
                                 for (const keyword& k : n.keywords)
                                     if (k.value) expr_(*k.value); },
        [&](const Attribute& n){ if (n.value) expr_(*n.value); },
        [&](const Subscript& n){ if (n.value) expr_(*n.value);
                                 if (n.slice) expr_(*n.slice); },
        [&](const IfExp& n)    { if (n.test) expr_(*n.test);
                                 if (n.body) expr_(*n.body);
                                 if (n.orelse) expr_(*n.orelse); },
        [&](const Tuple& n)    { for (const expr& v : n.elts) expr_(v); },
        [&](const List& n)     { for (const expr& v : n.elts) expr_(v); },
        [&](const Set& n)      { for (const expr& v : n.elts) expr_(v); },
        [&](const Dict& n)     { for (const auto& k : n.keys)
                                     if (k && *k) expr_(**k);
                                 for (const expr& v : n.values) expr_(v); },
        [&](const Starred& n)  { if (n.value) expr_(*n.value); },
        [&](const Slice& n)    { if (n.lower && *n.lower) expr_(**n.lower);
                                 if (n.upper && *n.upper) expr_(**n.upper);
                                 if (n.step && *n.step) expr_(**n.step); },
        // The walrus target binds here; it is not a float operand position,
        // but its name may be a param being rebound -- nothing to note.
        [&](const NamedExpr& n){ if (n.value) expr_(*n.value); },
        [&](const Await& n)     { if (n.value) expr_(*n.value); },
        [&](const Yield& n)     { if (n.value) expr_(**n.value); },
        [&](const YieldFrom& n) { if (n.value) expr_(*n.value); },
        [&](const FormattedValue& n){ if (n.value) expr_(*n.value); },
        [&](const JoinedStr& n){ for (const expr& v : n.values) expr_(v); },
        [&](const TemplateStr& n){ for (const expr& v : n.values) expr_(v); },
        [&](const Interpolation& n){ if (n.value) expr_(*n.value);
                                     if (n.format_spec) expr_(**n.format_spec); },
        [&](const Name&){}, [&](const Constant&){},
    }, e.v);
}

void ForcedFloatParams::anns(const arguments& a) {
    auto arg_ann = [&](const arg& p) {
        if (p.annotation) expr_(**p.annotation);
    };
    for (const arg& p : a.posonlyargs) arg_ann(p);
    for (const arg& p : a.args) arg_ann(p);
    for (const arg& p : a.kwonlyargs) arg_ann(p);
    for (const expr& d : a.defaults) expr_(d);
    for (const auto& kd : a.kw_defaults)
        if (kd.has_value()) expr_(**kd);
}

void ForcedFloatParams::stmt_(const stmt& s) {
    std::visit(ov{
        // Nested scopes: decorators/annotations/defaults/bases/keywords
        // evaluate HERE; the body belongs to the nested scope.
        [&](const FunctionDef& n) {
            for (const expr& d : n.decorator_list) expr_(d);
            anns(*n.args);
            if (n.returns) expr_(**n.returns);
        },
        [&](const AsyncFunctionDef& n) {
            for (const expr& d : n.decorator_list) expr_(d);
            anns(*n.args);
            if (n.returns) expr_(**n.returns);
        },
        [&](const ClassDef& n) {
            for (const expr& d : n.decorator_list) expr_(d);
            for (const expr& b : n.bases) expr_(b);
            for (const keyword& k : n.keywords)
                if (k.value) expr_(*k.value);
        },
        [&](const Expr& n){ expr_(*n.value); },
        [&](const Return& n){ if (n.value) expr_(**n.value); },
        [&](const Assign& n){ if (n.value) expr_(*n.value);
                              for (const expr& t : n.targets) expr_(t); },
        [&](const AugAssign& n){ if (n.value) expr_(*n.value);
                                 if (n.target) expr_(*n.target); },
        [&](const AnnAssign& n){ if (n.value) expr_(**n.value);
                                 expr_(*n.target);
                                 expr_(*n.annotation); },
        [&](const If& n){ if (n.test) expr_(*n.test);
                          for (const stmt& y : n.body) stmt_(y);
                          for (const stmt& y : n.orelse) stmt_(y); },
        [&](const While& n){ if (n.test) expr_(*n.test);
                             for (const stmt& y : n.body) stmt_(y);
                             for (const stmt& y : n.orelse) stmt_(y); },
        [&](const For& n){ if (n.iter) expr_(*n.iter);
                           if (n.target) expr_(*n.target);
                           for (const stmt& y : n.body) stmt_(y);
                           for (const stmt& y : n.orelse) stmt_(y); },
        [&](const AsyncFor& n){ if (n.iter) expr_(*n.iter);
                                if (n.target) expr_(*n.target);
                                for (const stmt& y : n.body) stmt_(y);
                                for (const stmt& y : n.orelse) stmt_(y); },
        [&](const With& n){ for (const withitem& w : n.items) {
                                expr_(*w.context_expr);
                                if (w.optional_vars) expr_(**w.optional_vars);
                            }
                            for (const stmt& y : n.body) stmt_(y); },
        [&](const AsyncWith& n){ for (const withitem& w : n.items) {
                                     expr_(*w.context_expr);
                                     if (w.optional_vars) expr_(**w.optional_vars);
                                 }
                                 for (const stmt& y : n.body) stmt_(y); },
        [&](const Try& n){ for (const stmt& y : n.body) stmt_(y);
                           for (const stmt& y : n.orelse) stmt_(y);
                           for (const stmt& y : n.finalbody) stmt_(y);
                           for (const excepthandler& h : n.handlers) {
                               const ExceptHandler& eh = std::get<ExceptHandler>(h.v);
                               if (eh.type) expr_(**eh.type);
                               for (const stmt& y : eh.body) stmt_(y);
                           } },
        [&](const TryStar& n){ for (const stmt& y : n.body) stmt_(y);
                               for (const stmt& y : n.orelse) stmt_(y);
                               for (const stmt& y : n.finalbody) stmt_(y);
                               for (const excepthandler& h : n.handlers) {
                                   const ExceptHandler& eh = std::get<ExceptHandler>(h.v);
                                   if (eh.type) expr_(**eh.type);
                                   for (const stmt& y : eh.body) stmt_(y);
                               } },
        [&](const Match& n){ expr_(*n.subject);
                             for (const match_case& c : n.cases) {
                                 if (c.guard) expr_(**c.guard);
                                 for (const stmt& y : c.body) stmt_(y);
                             } },
        [&](const Raise& n){ if (n.exc) expr_(**n.exc);
                             if (n.cause) expr_(**n.cause); },
        [&](const Assert& n){ expr_(*n.test);
                              if (n.msg) expr_(**n.msg); },
        [&](const Delete& n){ for (const expr& t : n.targets) expr_(t); },
        [&](const TypeAlias& n){ expr_(*n.value); },
        [&](const Import&){}, [&](const ImportFrom&){}, [&](const Global&){},
        [&](const Nonlocal&){}, [&](const Pass&){}, [&](const Break&){},
        [&](const Continue&){},
    }, s.v);
}
}  // namespace

// The candidate set for one function body. A named parameter stays: the
// argument object remains in the frame slot, and IntLoad fails closed when
// that object is not an exact i64. *args and **kwargs are not ints. The
// full slot list, stars included, is still what function_locals sees.
//
// P2h-ii 2(a): a parameter forced to double by a direct float operand (the
// B1 rule above) is NOT an int candidate -- it becomes a float candidate
// instead, which is what gives a direct-eligible function its 'd' spec.
//
// Iterated to a fixpoint because candidacy is mutually recursive -- `a = b + 1`
// is only int if b is -- and because dropping a name can invalidate a binding
// that depended on it. It shrinks monotonically, so it terminates. A name
// erased below is not put back.
std::set<std::string> int_locals(const std::vector<std::string>& params,
                                const std::vector<stmt>& body,
                                const std::set<std::string>& captured,
                                const std::set<std::string>& stars) {
    IntCandidates c;
    for (const std::string& n : function_locals(params, body)) c.cand.insert(n);
    // A comprehension stores whatever the iterator yields into the target
    // slot, then puts the previous object back. That slot cannot be an i64
    // side-channel: the saved value is an arbitrary object (or NULL).
    {
        Collector binds;
        binds.block(body);
        for (const std::string& n : binds.comp_targets) c.cand.erase(n);
    }
    // A captured name lives in a cell that an inner scope reads through; it
    // cannot also live in a register.
    for (const std::string& n : captured) c.cand.erase(n);
    for (const std::string& s : stars) c.cand.erase(s);
    // locals()/vars()/eval/exec/dir read the frame. Unboxed values live in
    // tagged allocas, not the frame, so a function that mentions any of these
    // would silently omit them from locals() -- CHARTER I1.
    {
        std::set<std::string> reads = all_reads(body);
        for (const char* n : {"locals", "vars", "eval", "exec", "dir"})
            if (reads.count(n)) return {};
    }
    // P2h-ii 2(a): a param forced to double by a direct float operand (B1)
    // leaves the int set BEFORE the fixpoint, so it never regains candidacy
    // and float_locals -- which erases exactly this set -- keeps it as a
    // float candidate. Erasure only ever removes; the float side stays
    // fail-closed for every other param shape.
    {
        ForcedFloatParams ffp{params};
        for (const stmt& s : body) ffp.stmt_(s);
        for (const std::string& n : ffp.out) c.cand.erase(n);
    }
    do { c.changed = false; c.block(body); } while (c.changed);
    return c.cand;
}

// Float locals: every binding is a float expression, and the name is not a
// parameter, a cell, a comprehension target, or an int local. A float
// expression is a ConstFloat, a float-local name, unary +/− of one, + − *
// of arith leaves, `/` of div operands, or `**` of two power leaves. A power
// leaf is a const float, a float local, a call, a subscript, or any other
// local slot of this function. An int expression (const i64, int local,
// + − * of those, unary +/−) is a div operand and an arith leaf, not a power
// leaf. A const i64 already inside [-2**53, 2**53] is therefore a leaf of
// those three float ops, so `+ 1` does not drop the expression. Both sides
// being that int shape keeps the `+` `−` `*` an int, not a float. `//` and
// `%` drop the name. A function that reads locals/vars/eval/exec/dir gets none.
namespace {
struct FloatCandidates {
    std::set<std::string> cand;
    // Local slots that load as this function's locals, minus cells, int
    // locals, and comp-only names. Does not shrink when cand does: an unpack
    // target stays an object, but it is still a leaf of + − * and `/`.
    std::set<std::string> slots;
    const std::set<std::string>* ints = nullptr;
    bool changed = false;

    static bool is_const_float(const expr& e) {
        const Constant* c = std::get_if<Constant>(&e.v);
        return c && std::holds_alternative<ConstFloat>(c->value.v);
    }

    // Same shape lowering treats as an i64 expression. Any i64, not only the
    // exact-double subset: the range check happens when the value feeds `/`
    // or a float `+` `−` `*`. Empty digit text parses as 0, matching strtoll.
    static bool is_i64_const(const expr& e) {
        const Constant* c = std::get_if<Constant>(&e.v);
        if (!c) return false;
        const ConstBigInt* i = std::get_if<ConstBigInt>(&c->value.v);
        if (!i) return false;
        errno = 0;
        char* end = nullptr;
        std::strtoll(i->digits.c_str(), &end, 10);
        return !(errno == ERANGE || !end || *end);
    }

    bool is_int_shape(const expr& e) const {
        if (is_i64_const(e)) return true;
        if (const Name* n = std::get_if<Name>(&e.v))
            return ints && ints->count(n->id) > 0;
        if (const UnaryOp* u = std::get_if<UnaryOp>(&e.v)) {
            if (!u->operand) return false;
            if (!std::holds_alternative<UAdd>(u->op.v)
                && !std::holds_alternative<USub>(u->op.v))
                return false;
            return is_int_shape(*u->operand);
        }
        if (const BinOp* b = std::get_if<BinOp>(&e.v)) {
            if (!b->left || !b->right) return false;
            if (!std::holds_alternative<Add>(b->op.v)
                && !std::holds_alternative<Sub>(b->op.v)
                && !std::holds_alternative<Mult>(b->op.v))
                return false;
            return is_int_shape(*b->left) && is_int_shape(*b->right);
        }
        return false;
    }

    bool is_float(const expr& e) const {
        if (is_const_float(e)) return true;
        if (const Name* n = std::get_if<Name>(&e.v)) return cand.count(n->id) > 0;
        if (const UnaryOp* u = std::get_if<UnaryOp>(&e.v)) {
            if (!std::holds_alternative<UAdd>(u->op.v)
                && !std::holds_alternative<USub>(u->op.v))
                return false;
            return u->operand && is_float(*u->operand);
        }
        if (const BinOp* b = std::get_if<BinOp>(&e.v)) {
            if (!b->left || !b->right) return false;
            if (std::holds_alternative<Div>(b->op.v))
                return is_div_operand(*b->left) && is_div_operand(*b->right);
            if (std::holds_alternative<Pow>(b->op.v))
                return is_leaf(*b->left) && is_leaf(*b->right);
            if (std::holds_alternative<Add>(b->op.v)
                || std::holds_alternative<Sub>(b->op.v)
                || std::holds_alternative<Mult>(b->op.v)) {
                // Two int shapes stay an int. One int shape next to a float
                // leaf is a float op, which is what keeps `f + 1`.
                if (is_int_shape(*b->left) && is_int_shape(*b->right)) return false;
                return is_arith_leaf(*b->left) && is_arith_leaf(*b->right);
            }
            return false;
        }
        return false;
    }

    // Call and Subscript unbox with PyFloat_CheckExact. A slot name unboxes
    // the same way. An int expression may sitofp after a range check.
    bool is_div_operand(const expr& e) const {
        if (std::holds_alternative<Call>(e.v) || std::holds_alternative<Subscript>(e.v))
            return true;
        if (is_int_shape(e)) return true;
        if (const Name* n = std::get_if<Name>(&e.v))
            if (slots.count(n->id)) return true;
        return is_float(e);
    }

    // Call, Subscript, and a local slot are power leaves. A bare slot name
    // is not a float expression. An int expression is not a power operand.
    bool is_leaf(const expr& e) const {
        if (std::holds_alternative<Call>(e.v) || std::holds_alternative<Subscript>(e.v))
            return true;
        if (const Name* n = std::get_if<Name>(&e.v))
            if (slots.count(n->id)) return true;
        return is_float(e);
    }

    // Power leaf, or the int-expression shape. Used by float + − * only.
    bool is_arith_leaf(const expr& e) const {
        if (is_int_shape(e)) return true;
        return is_leaf(e);
    }

    static bool float_aug(const operator_& op) {
        return std::holds_alternative<Add>(op.v) || std::holds_alternative<Sub>(op.v)
            || std::holds_alternative<Mult>(op.v);
    }

    void drop(const std::string& n) {
        if (cand.erase(n)) changed = true;
    }

    void bind(const expr& target, const expr* value) {
        if (const Name* n = std::get_if<Name>(&target.v)) {
            if (!cand.count(n->id)) return;
            if (!value || !is_float(*value)) drop(n->id);
            return;
        }
        if (const Tuple* t = std::get_if<Tuple>(&target.v)) {
            for (const expr& x : t->elts) bind(x, nullptr);
            return;
        }
        if (const List* l = std::get_if<List>(&target.v)) {
            for (const expr& x : l->elts) bind(x, nullptr);
            return;
        }
        if (const Starred* s = std::get_if<Starred>(&target.v)) {
            if (s->value) bind(*s->value, nullptr);
        }
    }

    void block(const std::vector<stmt>& body) { for (const stmt& s : body) one(s); }

    void one(const stmt& s) {
        std::visit(ov{
            [&](const Assign& n)    { for (const expr& t : n.targets) bind(t, &*n.value); },
            [&](const AugAssign& n) {
                if (!n.target) return;
                const Name* nm = std::get_if<Name>(&n.target->v);
                if (!nm || !cand.count(nm->id)) return;
                if (std::holds_alternative<Div>(n.op.v)) {
                    if (!n.value || !is_div_operand(*n.value)) drop(nm->id);
                    return;
                }
                if (std::holds_alternative<Pow>(n.op.v)) {
                    if (!n.value || !is_leaf(*n.value)) drop(nm->id);
                    return;
                }
                if (!float_aug(n.op) || !n.value || !is_float(*n.value)) drop(nm->id);
            },
            [&](const AnnAssign& n) { if (n.target) bind(*n.target,
                                          n.value ? &**n.value : nullptr); },
            [&](const For& n)       { if (n.target) bind(*n.target, nullptr);
                                      block(n.body); block(n.orelse); },
            [&](const AsyncFor& n)  { if (n.target) bind(*n.target, nullptr);
                                      block(n.body); block(n.orelse); },
            [&](const While& n)     { block(n.body); block(n.orelse); },
            [&](const If& n)        { block(n.body); block(n.orelse); },
            [&](const With& n)      { for (const withitem& w : n.items)
                                          if (w.optional_vars) bind(**w.optional_vars, nullptr);
                                      block(n.body); },
            [&](const AsyncWith& n) { for (const withitem& w : n.items)
                                          if (w.optional_vars) bind(**w.optional_vars, nullptr);
                                      block(n.body); },
            [&](const Try& n)       { block(n.body); block(n.orelse); block(n.finalbody);
                                      for (const excepthandler& h : n.handlers) handler(h); },
            [&](const TryStar& n)   { block(n.body); block(n.orelse); block(n.finalbody);
                                      for (const excepthandler& h : n.handlers) handler(h); },
            [&](const Match& n)     { for (const match_case& c : n.cases) {
                                          for (const std::string& b : IntCandidates::match_captures(*c.pattern))
                                              drop(b);
                                          block(c.body); } },
            [&](const FunctionDef& n)      { drop(n.name); },
            [&](const AsyncFunctionDef& n) { drop(n.name); },
            [&](const ClassDef& n)         { drop(n.name); },
            [&](const Import& n)      { for (const alias& a : n.names)
                                            drop(a.asname ? *a.asname
                                                          : a.name.substr(0, a.name.find('.'))); },
            [&](const ImportFrom& n)  { for (const alias& a : n.names)
                                            drop(a.asname ? *a.asname : a.name); },
            [&](const Delete& n)      { for (const expr& t : n.targets)
                                            if (const Name* nm = std::get_if<Name>(&t.v)) drop(nm->id); },
            [&](const Global& n)      { for (const std::string& x : n.names) drop(x); },
            [&](const Nonlocal& n)    { for (const std::string& x : n.names) drop(x); },
            [&](const TypeAlias& n)   { if (n.name) bind(*n.name, nullptr); },
            [&](const Return&){}, [&](const Expr&){}, [&](const Pass&){},
            [&](const Break&){}, [&](const Continue&){}, [&](const Raise&){},
            [&](const Assert&){},
        }, s.v);
    }

    void handler(const excepthandler& h) {
        std::visit(ov{
            [&](const ExceptHandler& eh) {
                if (eh.name) drop(*eh.name);
                block(eh.body);
            },
        }, h.v);
    }
};
}  // namespace

// Named parameters MAY stay float candidates (P2b). The argument object
// stays in the frame slot and the slot's `.s` state byte fails closed: an
// entry init copies the argument in (pyc_rt_unbox_float, PyFloat_CheckExact),
// a non-exact argument lands in state 2 and takes the boxed path
// transparently. This mirrors int_locals (C11, e75fc2d): "*args and **kwargs
// are not ints. Named parameters do not." *args/**kwargs stay out of the
// float set too -- they are tuples. The full slot list, stars included, is
// still what function_locals sees.
std::set<std::string> float_locals(const std::vector<std::string>& params,
                                  const std::vector<stmt>& body,
                                  const std::set<std::string>& captured,
                                  const std::set<std::string>& ints,
                                  const std::set<std::string>& stars) {
    FloatCandidates c;
    c.ints = &ints;
    std::set<std::string> comp_only = comp_only_locals(params, body);
    for (const std::string& n : function_locals(params, body)) {
        c.cand.insert(n);
        // function_locals includes every slot name. Captured names are cells.
        if (!captured.count(n) && !ints.count(n) && !comp_only.count(n))
            c.slots.insert(n);
    }
    {
        Collector binds;
        binds.block(body);
        for (const std::string& n : binds.comp_targets) c.cand.erase(n);
    }
    for (const std::string& n : captured) c.cand.erase(n);
    for (const std::string& s : stars) c.cand.erase(s);
    for (const std::string& n : ints) c.cand.erase(n);
    {
        std::set<std::string> reads = all_reads(body);
        for (const char* n : {"locals", "vars", "eval", "exec", "dir"})
            if (reads.count(n)) return {};
    }
    do { c.changed = false; c.block(body); } while (c.changed);
    return c.cand;
}

// Names read anywhere inside NESTED functions/lambdas/comprehensions of this
// body. Intersected with the enclosing function's locals, this is exactly the
// set that must live in cells: a variable is only a cell variable because
// something inner reads it.
//
// Deliberately over-approximate -- it collects every Name, ignoring whether an
// inner scope rebinds it. An extra cell costs an indirection; a missing one
// silently reads the wrong variable.
namespace {
struct NestedReads {
    std::set<std::string>& out;
    bool enter_class_body = true;

    // Names bound by the innermost enclosing scope's parameters / comprehension
    // loop variables. A read of one of these resolves to THAT binding, never to
    // a variable in an enclosing function -- but only when the scope actually
    // declares the name. Without this, a nested parameter silently shadowing an
    // outer name (e.g. `def inner(f=6)` inside a function `f`) was collected as
    // a free variable of the outer function, which is exactly the wrong answer
    // I1 exists to forbid: it made the shadowed name a closure cell where
    // CPython has none, so `f` inside `inner` read outer's `f` instead of its
    // own parameter. Over-approximation protects against MISSING a cell; a
    // wrong shadow is no more wrong than the unsound default, but the rule
    // below is itself sound, so keeping it is strictly more precise.
    std::vector<std::set<std::string>> shadow_params;

    bool in_shadow(const std::string& id) const {
        for (const std::set<std::string>& names : shadow_params)
            if (names.count(id)) return true;
        return false;
    }

    void push_shadow(std::set<std::string> names) {
        shadow_params.push_back(std::move(names));
    }
    void pop_shadow() { shadow_params.pop_back(); }

    // The plain names a scope binds as parameters. *args/**kwargs are tuples,
    // so they never shadow a single Name read, and are omitted here.
    std::set<std::string> param_names(const arguments& a) {
        std::set<std::string> names;
        for (const arg& p : a.posonlyargs) names.insert(p.arg);
        for (const arg& p : a.args) names.insert(p.arg);
        for (const arg& p : a.kwonlyargs) names.insert(p.arg);
        return names;
    }

    void anns(const arguments& a, const std::optional<Box<expr>>& returns, bool inside) {
        auto arg_ann = [&](const arg& p) {
            if (p.annotation) expr_(**p.annotation, true);
        };
        for (const arg& p : a.posonlyargs) arg_ann(p);
        for (const arg& p : a.args) arg_ann(p);
        if (a.vararg) arg_ann(**a.vararg);
        for (const arg& p : a.kwonlyargs) arg_ann(p);
        if (a.kwarg) arg_ann(**a.kwarg);
        if (returns) expr_(**returns, true);
        for (const expr& d : a.defaults) expr_(d, inside);
        for (const auto& kd : a.kw_defaults)
            if (kd.has_value()) expr_(**kd, inside);
    }

    void expr_(const expr& e, bool inside) {
        std::visit(ov{
            [&](const Name& n){ if (inside && !in_shadow(n.id)) out.insert(n.id); },
            [&](const Lambda& n){
                push_shadow(param_names(*n.args));
                expr_(*n.body, true);
                pop_shadow();
            },
            [&](const ListComp& n){ comp(n.generators, &*n.elt, nullptr); },
            [&](const SetComp& n){ comp(n.generators, &*n.elt, nullptr); },
            [&](const DictComp& n){ comp(n.generators, &*n.value, &*n.key); },
            [&](const GeneratorExp& n){ comp(n.generators, &*n.elt, nullptr); },
            [&](const BinOp& n){ expr_(*n.left, inside); expr_(*n.right, inside); },
            [&](const BoolOp& n){ for (const expr& v : n.values) expr_(v, inside); },
            [&](const UnaryOp& n){ expr_(*n.operand, inside); },
            [&](const Compare& n){ expr_(*n.left, inside);
                                   for (const expr& v : n.comparators) expr_(v, inside); },
            [&](const Call& n){ expr_(*n.func, inside);
                                for (const expr& v : n.args) expr_(v, inside);
                                for (const keyword& k : n.keywords) expr_(*k.value, inside); },
            [&](const Attribute& n){ expr_(*n.value, inside); },
            [&](const Subscript& n){ expr_(*n.value, inside); expr_(*n.slice, inside); },
            [&](const IfExp& n){ expr_(*n.test, inside); expr_(*n.body, inside);
                                 expr_(*n.orelse, inside); },
            [&](const Tuple& n){ for (const expr& v : n.elts) expr_(v, inside); },
            [&](const List& n){ for (const expr& v : n.elts) expr_(v, inside); },
            [&](const Set& n){ for (const expr& v : n.elts) expr_(v, inside); },
            [&](const Dict& n){ for (const auto& k : n.keys) if (k && *k) expr_(**k, inside);
                                for (const expr& v : n.values) expr_(v, inside); },
            [&](const Starred& n){ expr_(*n.value, inside); },
            [&](const Slice& n){ if (n.lower && *n.lower) expr_(**n.lower, inside);
                                 if (n.upper && *n.upper) expr_(**n.upper, inside);
                                 if (n.step && *n.step) expr_(**n.step, inside); },
            // The TARGET counts too, and only when nested. A walrus inside a
            // comprehension binds in the ENCLOSING scope (PEP 572) while
            // executing in the comprehension's, so the enclosing function has
            // to hold it in a cell for the write to be visible. Reads were
            // already collected here; the write was not, so
            // `any((lastNum := num) == 1 for num in ...)` gave the genexp a
            // freevar with no cell to bind it to.
            [&](const NamedExpr& n){ expr_(*n.value, inside);
                                     if (inside && n.target) expr_(*n.target, inside); },
            [&](const Await& n){ expr_(*n.value, inside); },
            [&](const Yield& n){ if (n.value) expr_(**n.value, inside); },
            [&](const YieldFrom& n){ expr_(*n.value, inside); },
            [&](const FormattedValue& n){ expr_(*n.value, inside); },
            [&](const JoinedStr& n){ for (const expr& v : n.values) expr_(v, inside); },
            [&](const TemplateStr& n){ for (const expr& v : n.values) expr_(v, inside); },
            [&](const Interpolation& n){ expr_(*n.value, inside); },
            [&](const Constant&){},
        }, e.v);
    }

    void comp(const std::vector<comprehension>& gens, const expr* elt, const expr* key) {
        // A comprehension's loop variables are bound inside the comprehension and
        // shadow any same name in an enclosing function. They leak into the
        // enclosing scope's locals (see function_locals), but a read of one of
        // them here is the loop variable, not a free variable of that scope.
        std::set<std::string> loopvars;
        for (const comprehension& g : gens)
            if (const Name* t = std::get_if<Name>(&g.target->v)) loopvars.insert(t->id);
        push_shadow(std::move(loopvars));
        if (elt) expr_(*elt, true);
        if (key) expr_(*key, true);
        for (const comprehension& g : gens) {
            expr_(*g.iter, true);
            for (const expr& c : g.ifs) expr_(c, true);
        }
        pop_shadow();
    }

    void stmt_(const stmt& s, bool inside) {
        std::visit(ov{
            // Entering a nested function: everything below is "inside".
            // Its parameters (and, for a comprehension, its loop variables)
            // shadow any same name in an enclosing function -- a read of one of
            // them inside the body binds to this scope, so it is not a free
            // variable of the function we are analysing.
            [&](const FunctionDef& n){
                push_shadow(param_names(*n.args));
                for (const stmt& y : n.body) stmt_(y, true);
                pop_shadow();
                for (const expr& d : n.decorator_list) expr_(d, inside);
                anns(*n.args, n.returns, inside);
            },
            [&](const AsyncFunctionDef& n){
                push_shadow(param_names(*n.args));
                for (const stmt& y : n.body) stmt_(y, true);
                pop_shadow();
                for (const expr& d : n.decorator_list) expr_(d, inside);
                anns(*n.args, n.returns, inside);
            },
            [&](const ClassDef& n){
                                    if (enter_class_body)
                                        for (const stmt& y : n.body) stmt_(y, true);
                                    for (const expr& b : n.bases) expr_(b, inside);
                                    for (const keyword& k : n.keywords) expr_(*k.value, inside);
                                    for (const expr& d : n.decorator_list) expr_(d, inside); },
            [&](const Expr& n){ expr_(*n.value, inside); },
            [&](const Return& n){ if (n.value) expr_(**n.value, inside); },
            [&](const Assign& n){ expr_(*n.value, inside);
                                  for (const expr& t : n.targets) expr_(t, inside); },
            [&](const AugAssign& n){ expr_(*n.value, inside); expr_(*n.target, inside); },
            [&](const AnnAssign& n){ if (n.value) expr_(**n.value, inside);
                                     expr_(*n.target, inside);
                                     expr_(*n.annotation, inside); },
            [&](const If& n){ expr_(*n.test, inside);
                              for (const stmt& y : n.body) stmt_(y, inside);
                              for (const stmt& y : n.orelse) stmt_(y, inside); },
            [&](const While& n){ expr_(*n.test, inside);
                                 for (const stmt& y : n.body) stmt_(y, inside);
                                 for (const stmt& y : n.orelse) stmt_(y, inside); },
            [&](const For& n){ expr_(*n.iter, inside); expr_(*n.target, inside);
                               for (const stmt& y : n.body) stmt_(y, inside);
                               for (const stmt& y : n.orelse) stmt_(y, inside); },
            [&](const AsyncFor& n){ expr_(*n.iter, inside); expr_(*n.target, inside);
                                    for (const stmt& y : n.body) stmt_(y, inside);
                                    for (const stmt& y : n.orelse) stmt_(y, inside); },
            [&](const With& n){ for (const withitem& w : n.items) {
                                    expr_(*w.context_expr, inside);
                                    if (w.optional_vars) expr_(**w.optional_vars, inside);
                                }
                                for (const stmt& y : n.body) stmt_(y, inside); },
            [&](const AsyncWith& n){ for (const withitem& w : n.items) {
                                         expr_(*w.context_expr, inside);
                                         if (w.optional_vars) expr_(**w.optional_vars, inside);
                                     }
                                     for (const stmt& y : n.body) stmt_(y, inside); },
            [&](const Try& n){ for (const stmt& y : n.body) stmt_(y, inside);
                               for (const stmt& y : n.orelse) stmt_(y, inside);
                               for (const stmt& y : n.finalbody) stmt_(y, inside);
                               for (const excepthandler& h : n.handlers) {
                                   const ExceptHandler& eh = std::get<ExceptHandler>(h.v);
                                   // The caught TYPE is a name read like any
                                   // other, and it was being skipped. Inside a
                                   // nested scope that made the difference
                                   // between a cell and no cell: `except E:`
                                   // in a generator, with E a local of the
                                   // enclosing function, gave the generator's
                                   // code object a freevar that pyc had
                                   // nothing to bind it to.
                                   if (eh.type) expr_(**eh.type, inside);
                                   for (const stmt& y : eh.body) stmt_(y, inside);
                               } },
            [&](const TryStar& n){ for (const stmt& y : n.body) stmt_(y, inside);
                                   for (const stmt& y : n.orelse) stmt_(y, inside);
                                   for (const stmt& y : n.finalbody) stmt_(y, inside);
                                   for (const excepthandler& h : n.handlers) {
                                       const ExceptHandler& eh = std::get<ExceptHandler>(h.v);
                                       if (eh.type) expr_(**eh.type, inside);
                                       for (const stmt& y : eh.body) stmt_(y, inside);
                                   } },
            [&](const Match& n){ expr_(*n.subject, inside);
                                 for (const match_case& c : n.cases) {
                                     if (c.guard) expr_(**c.guard, inside);
                                     for (const stmt& y : c.body) stmt_(y, inside);
                                 } },
            [&](const Raise& n){ if (n.exc) expr_(**n.exc, inside);
                                 if (n.cause) expr_(**n.cause, inside); },
            [&](const Assert& n){ expr_(*n.test, inside);
                                  if (n.msg) expr_(**n.msg, inside); },
            [&](const Delete& n){ for (const expr& t : n.targets) expr_(t, inside); },
            [&](const Import&){}, [&](const ImportFrom&){}, [&](const Global&){},
            [&](const Nonlocal& n){
                if (inside)
                    for (const std::string& x : n.names) out.insert(x);
            },
            [&](const Pass&){}, [&](const Break&){},
            [&](const Continue&){},
            // The value is a nested scope (lazy thunk), like a lambda.
            [&](const TypeAlias& n){ if (n.value) expr_(*n.value, true); },
        }, s.v);
    }
};
}  // namespace

// Every name mentioned anywhere in the body, nested scopes included and
// nothing filtered out. nested_reads() skips this scope's own statements and
// free_locals() keeps only names the enclosing function already has as locals,
// so neither can answer "is `super` mentioned here?" -- super is a builtin.
std::set<std::string> all_reads(const std::vector<stmt>& body) {
    std::set<std::string> out;
    NestedReads nr{out};
    for (const stmt& s : body) nr.stmt_(s, true);
    return out;
}

std::set<std::string> classcell_reads(const std::vector<stmt>& body) {
    std::set<std::string> out;
    NestedReads nr{out, false};
    for (const stmt& s : body) nr.stmt_(s, true);
    return out;
}

std::set<std::string> all_writes(const std::vector<stmt>& body) {
    Collector c;
    c.block(body);
    return c.bound;
}

std::set<std::string> nested_reads(const std::vector<stmt>& body) {
    std::set<std::string> out;
    NestedReads nr{out};
    for (const stmt& s : body) nr.stmt_(s, false);
    return out;
}

// Names a lambda/comprehension body reads, for the same purpose.
std::set<std::string> comp_only_locals(const std::vector<std::string>& params,
                                      const std::vector<stmt>& body) {
    Collector c;
    c.block(body);
    for (const std::string& p : params) c.comp_only.erase(p);
    return c.comp_only;
}

std::set<std::string> nested_reads_expr(const expr& e) {
    std::set<std::string> out;
    NestedReads nr{out};
    nr.expr_(e, true);
    return out;
}

}  // namespace pyc
