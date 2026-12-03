# Region-focus tooling

**Status (2026-12-03):** implemented. `compiler/pyc_parse/genexp.py`
prepends a `__region__:tag` qualname component, then `strip_regions()`
removes the marker from `decorator_list` after the qualname walk and
before `encode_node`. The lowered program does not call `region`.
Section 4 option 1, not a runtime builtin.

The filter is `compiler/tools/pyc_trace_filter.py TAG [TRACE]` (stdin
when TRACE is omitted). It keeps NDJSON events whose `name` has
`__region__:TAG` as one component and closes a leftover `B`. Section 5
option (a). There is no `--trace-filter` flag and `rt/trace.cpp` is
unchanged.

`compiler/tools/check_region.py` is the qualname, diagnostic, and filter
probe, and `.github/workflows/verify.yml` runs it. The language file
`verify/corpus/language/region_focus.py` only prints numbers: CPython
calls the identity `region` and pyc strips it, and both must agree.
Printing the tag would be an impactful stdout difference.

Measured qualnames (the spelling below, not `<region:tag>`):

- genexpr: `__region__:checksum.tagged.<locals>.<genexpr>`
- nested: `__region__:outer.nested.<locals>.__region__:inner.inner.<locals>.<genexpr>`
- generator function: `__region__:gen.gen`

An ordinary function's own qualname is not rewritten (`lower.cpp`
matches it by qualname). A generator function's own qualname is.
A well-formed `@region` whose subtree has no generator expression and
no generator function is an error, as are an empty tag, a tag
containing `.` or a newline, a bare `@region`, a non-literal, the
wrong arity, and two markers on one function. The diagnostic is
`file:line:col` on the decorator.

The flamegraph and the trace both key on `co_qualname`, so the tag
shows up in both.

The one concrete, already-measured motivation: two `main.<locals>.<genexpr>`
slices (matmul-core vs. the checksum `sum(sum(r) for r in C)`) are
indistinguishable in a `--trace` NDJSON, so neither can be isolated. This tag
makes them distinct.

> Read `FUSION_RUNTIME_FINDING.md` first — the matmul genexpr is drained by
> `C:sum`, so this tooling isolates the *genobject* that `C:sum` runs, by the
> qualname that genobject carries. That is exactly what the tag manipulates.

## 1. What it does

A compile-time marker decorator marks a function as a *region*. pyc
prepends `__region__:tag` to the `co_qualname` of every generator
expression and generator function in that subtree. The decorated
function's own qualname is rewritten only when that function is itself
a generator. The trace filter keeps slices whose `name` has that
component.

```python
@region("matmul-core")          # marker only; stripped before runtime
def build():
    ...

@region("checksum")
def main():
    ...
    print(sum(sum(r) for r in C))   # this <genexpr> inherits "checksum"
```

The checksum genexpr's qualname is
`__region__:checksum.main.<locals>.<genexpr>`. A matmul-core genexpr
under a different tag is a different component, so the filter can drop
it. The `<region:tag>` spelling in earlier notes is not what the
compiler emits.

## 2. Why this is cheap to build: what already exists

The hard part — *where the qualname path is assembled* — already lives in one
place:

- `compiler/pyc_parse/genexp.py` builds every genexpr and generator-function
  code object. Its `_genexp_nodes`/`collect_genfuncs` walk the AST with a
  `stack: list[str]` and call `_qualname_of(stack, name)` = `".".join(stack + [name])`.
  The `stack` is the enclosing-function path (`["main", "<locals>"]`), so the
  final `co_qualname` is already a **walk-derived path**.
- `collect()`/`collect_genfuncs(tree, source, filename)` receive the **full
  AST** (`tree`), including each function's `decorator_list`.
- **`genexp.py` is not a lock file** (locks are only `lower.cpp`,
  `codegen.cpp`, `support.cpp`), so the tag injection there is in-bounds
  without a SWE-compiler round-trip.
- The trace (`TRACING.md` §4) identifies each slice by `co->co_qualname`. No
  filter exists yet — adding one is a new mechanism, not a change to an
  existing contract.

### Injection point

The region tag is a **prefix component in the `stack`**. When the walk
encounters a decorated function, push a pseudo-component onto the stack
*before* descending, so every genexpr/genfunc/lambda/inner-func inside it
inherits the tag automatically — no per-descendant logic:

```python
# in _genexp_nodes / collect_genfuncs visit():
elif isinstance(ch, (ast.FunctionDef, ast.AsyncFunctionDef)):
    region = _region_of(ch)           # None, or "matmul-core"
    if region is not None:
        stack = stack + [f"__region__:{region}", ch.name, "<locals>"]
    else:
        stack = stack + [ch.name, "<locals>"]
    visit(ch, sub, stack)
```

Inheritance is free because `_qualname_of` joins the whole stack. A genexpr
two levels under a decorated function becomes
`main.__region__:checksum.<locals>.<listcomp>.<locals>.<genexpr>`.

`_region_of(ch)` inspects `ch.decorator_list` for exactly one call whose
`func` is the bare name `region` and whose single argument is a string
literal:

```python
def _region_of(fn):
    for d in getattr(fn, "decorator_list", []):
        if _is_region_call(d):
            return d.args[0].value
    return None
```

## 3. The decorated function's OWN qualname

The walk above tags *descendents*. To also rewrite the decorated function's
own slice, apply the same pseudo-component to the qualname used for the
function's own code object (`_compile_genfunc` / the genexp `collect` entry for
the enclosing function). Concretely, when compiling a function that carries a
region, prefix its `qualname` argument with `f"__region__:tag."`.

**RESOLVED (2026-11-30): the decorated function's own slice must NOT be
rewritten here — it would force a lock-file edit.** `lower.cpp:84-138`
dispatches ordinary functions by `(qual, line, end_col)` where `qual` is
`co_qualname` (`func_ix_` / `take_func_code`), and `collect_func_codes`
(`__main__.py:79`) reads that same qualname from CPython's `compile()`. For the
function's *own* slice to carry the tag, `lower.cpp`'s derivation and the
envelope's qual must both emit it — and `lower.cpp` is a lock file. genexprs and
generator-functions, by contrast, are matched by **source position**, not
qualname, so the genexp.py qualname is dispatch-safe to rewrite.

**So: tag only the genexpr/genfunc slices, via the `genexp.py` walk. The
decorated function's own slice keeps its plain qualname.** That is sufficient —
the diagnostic target is the `C:sum`-drained genexpr slice, which genexp.py
builds and tags. Leaving the function slice untagged is the deliberate choice
that keeps this entirely in `genexp.py` and out of every lock file.

**Granularity caveat:** a `@region` on a function tags the *whole* subtree, so
it cannot separate two genexprs living *inside the same function* (your
matmul-core vs. the checksum, both under `main.<locals>`). To separate them with
this design, the region must sit on a function whose subtree holds only one of
them — i.e. extract the matmul-core sum into its own decorated helper. A known
refactor constraint, not a design bug.

## 4. Stripping the decorator at runtime

A `@region` must not run at runtime as a real decorator (that would require
providing a `region` builtin and a name-collision surface). Two options:

1. **Strip it** from the code object / bytecode before CPython compiles the
   function body (remove it from `decorator_list` before `compile(...)`),
   keeping the bare function. Simplest; no runtime symbol. Risk: genexp.py
   currently compiles genexpr *shims*; the decorator on the *enclosing*
   function must be stripped from that function's compiled module, not from the
   genexpr shim.
2. **Provide a no-op `region`** in the runtime builtins that records the tag in
   a process registry keyed by the function object and returns it unchanged.
   More runtime surface (a new entry in the pyc runtime), and the tag is no
   longer in `co_qualname` (contradicts the "rewrite + inherit" decision).

**Recommend option 1 (strip).** It preserves the rewrite-and-inherit model and
adds nothing to the runtime.

## 5. The filter flag

Two mechanisms, in increasing order of risk:

- **(a) Post-process the NDJSON (recommended, lowest risk).** A small tool
  (`pyc --trace-filter=tag` or a standalone `tools/pyc_trace_filter.py`) reads
  the emitted NDJSON and keeps only lines whose `name` contains the tag (and
  balances the B/E stack). No runtime change; safe to iterate on.
- **(b) Baked compile-time filter.** A `--trace-region=tag` driver flag, mirroring
  `--trace`/`--flamegraph`, that links a filter into `rt/trace.cpp` and drops
  non-matching slices at emit time. In keeping with the existing flag
  contract (`INTERFACES §5`, dormancy-gated), but touches the runtime and
  would need the dormancy + well-formedness gates extended.

**Recommend (a) for v1.** It keeps this diagnostic tool out of the runtime and
out of the trace filter's gated contract until there is demand.

## 6. Decisions to confirm (for the SWE-compiler)

1. **Decorator form**: exactly one `@region("literal")` per function; the
   argument must be a compile-time string literal.
2. **Unknown shape → I1 compile error**: `@region()` / `@region(x)` /
   `@region("a", "b")` names the construct, line, and reason — never a wrong
   value. (`region` is a reserved diagnostic; other bare names pass through
   untouched.)
3. **Duplicate regions** in one function: last wins, or error? (draft: error.)
4. **Tag in `co_qualname`** is cosmetic for introspection (`__qualname__`);
   confirm existing corpus tests that assert exact qualnames (`func_qualname`,
   `genexp_qualname`) are updated or that the tag only appears under a
   decorated function.
5. **Nested regions compose into a path** (`outer` then `inner` → the subtree
   carries `outer`, and `inner`'s children carry `outer` then `inner`); two
   decorators on the *same* function is an **I1 error** (name it, don't guess).
6. **`region` is reserved**; `@region()` / `@region(x)` / `@region(1, 2)` are
   named compile errors, and a `@region("…")` that silently never tags is also
   an error (a silent no-op is worse than a loud one). Other decorators
   (`@staticmethod`, `@lru_cache`, user `@foo`) pass through untouched.

## 7. Verification plan

- **Corpus** (`verify/corpus/language/region_focus.py`):
  - decorated function + nested genexpr → emitted slice carries
    `__region__:tag`;
  - a sibling undecorated function's genexpr is **untouched** (still
    `main.<locals>.<genexpr>`);
  - nested `@region` composes (`outer` then `inner` → both components present);
  - I1 cases: `@region()`, `@region(x)`, `@region(1, 2)` → named compile error.
- **Filter smoke**: `--trace` run, then `pyc_trace_filter` on the tag → output
  contains only tagged slices and a balanced B/E stack.
- **Dormancy**: without the marker and without any new flag, output is
  byte-identical to the plain build (the tag is purely opt-in).
- **No divergence (I2)**: a decorated program and the same program with the
  decorator stripped produce byte-identical output and exit code — the tag
  touches only `co_qualname`, never execution.
