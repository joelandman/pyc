#!/usr/bin/env python3
"""Specialization-state diff: pyc vs oracle, per program (PERF_PLAN P3 d1).

Runs the same program under the pyc binary and under the sysroot CPython,
dumps the adaptive specialization state of every code object reachable from
the module globals after execution, and reports divergences per program.
This is the instrument that decides P1's H2/H3 (direct_native vs
pre-specialize): it shows what adaptive state each side's code objects
actually reached.

State dumped per code object (the observable surface):
  * identity: qualname, firstlineno, arg counts, nlocals, flags
  * co_code (hex) -- specialization rewrites the instruction stream in place
  * dis(adaptive=True) text -- specialized opcode names (FOR_ITER_RANGE,
    BINARY_OP_ADD_FLOAT, ...) are the observable form of adaptive state

Event-stream parity (monitoring / settrace) is a separate instrument
(TRACING.md probes, the P2d mon probes); this tool covers code state.

Symmetric injection (I5a constraint 2): the SAME trailer code runs on both
sides. Oracle side: a wrapper runs the program via runpy.run_path(run_name=
"__main__") and then dumps the globals run_path returned. pyc side: the
trailer is appended to the program source and compiled; it dumps its own
globals. The trailer's own helpers are excluded from the walk by name on
both sides, so tool machinery never masquerades as a divergence.

Coverage limit (reported, not hidden): only code objects reachable from the
module globals at end of execution -- functions/classes in globals, their
co_consts recursively, class __dict__ recursively. Module objects are NOT
descended into (stdlib code is not the subject). Objects created and
dropped during the run are unreachable from either side.

One-sided code objects are reported, never failed: pyc's fused <sumcomp>
body has no oracle counterpart (the oracle runs a real <genexpr>), and
vice versa. Warmup-count differences surface as adaptive-state divergence
between matched pairs; explaining them is P1's job -- this tool measures.

Crashed/exited-early programs produce no dump on the side that exited
before its trailer ran; that absence is itself reported. Crashing programs
are the differential harness's subject, not this tool's.

I5: the oracle dump is generated at runtime, in the same invocation, from
the same source. No expected value is stored anywhere in this tool.

Usage:
  ./verify/spec_diff.py prog.py [--argv A B ...] [--oracle P] [--pyc P]
      [--pyc-flag=-O0]... [--out DIR] [--keep]
Exit: 0 = dumps + diff produced (divergences are reported, not fatal);
      2 = configuration error (missing oracle/pyc, compile failure).
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from verify.measure import child_env  # noqa: E402

# The trailer. Compiled/interpreted identically on both sides. Its helpers
# are named _pyc_spec_* and excluded from the walk, symmetrically.
TRAILER = r'''
# --- pyc spec-dump trailer (verify/spec_diff.py; tool-internal) ---
import dis as _pyc_spec_dis, io as _pyc_spec_io, json as _pyc_spec_json
import os as _pyc_spec_os, sys as _pyc_spec_sys, types as _pyc_spec_types

def _pyc_spec_collect(_g):
    _seen, _out = set(), []
    def _add(co):
        if id(co) in _seen:
            return
        _seen.add(id(co))
        _out.append(co)
        for _c in co.co_consts:
            if isinstance(_c, _pyc_spec_types.CodeType):
                _add(_c)
    def _visit(v, _d):
        if _d > 12:
            return
        if isinstance(v, _pyc_spec_types.CodeType):
            _add(v)
        elif isinstance(v, (_pyc_spec_types.FunctionType,)):
            _add(v.__code__)
        elif isinstance(v, type):
            for _k, _val in list(vars(v).items()):
                if not _k.startswith("_pyc_spec_"):
                    _visit(_val, _d + 1)
        elif isinstance(v, dict):
            for _val in list(v.values()):
                _visit(_val, _d + 1)
    for _v in list(_g.values()):
        _visit(_v, 0)
    return _out

def _pyc_spec_record(co):
    _buf = _pyc_spec_io.StringIO()
    try:
        _pyc_spec_dis.dis(co, file=_buf, adaptive=True)
        _dtext = _buf.getvalue()
    except Exception as _e:  # measure it, do not hide it
        _dtext = "<dis failed: %r>" % (_e,)
    return {
        "qualname": getattr(co, "co_qualname", co.co_name),
        "name": co.co_name,
        "filename": _pyc_spec_os.path.basename(co.co_filename),
        "firstlineno": co.co_firstlineno,
        "argcount": co.co_argcount,
        "posonly": co.co_posonlyargcount,
        "kwonly": co.co_kwonlyargcount,
        "nlocals": co.co_nlocals,
        "flags": co.co_flags,
        "code_len": len(co.co_code),
        "co_code_hex": co.co_code.hex(),
        "dis_adaptive": _dtext,
    }

def _pyc_spec_dump(_g, _path):
    _recs = [_pyc_spec_record(co) for co in _pyc_spec_collect(_g)
             if not str(getattr(co, "co_qualname", co.co_name))
             .startswith("_pyc_spec_")]
    with open(_path, "w") as _f:
        _pyc_spec_json.dump({"records": _recs}, _f, indent=1, sort_keys=True)
'''

TRAILER_CALL_PYC = (
    '\n_pyc_spec_dump(globals(), _pyc_spec_os.environ["PYC_SPEC_DUMP"])\n')

TRAILER_WRAPPER_ORACLE = TRAILER + '''
import runpy as _pyc_spec_runpy
_prog = _pyc_spec_sys.argv[1]
_pyc_spec_sys.argv = [_prog] + _pyc_spec_sys.argv[2:]
_g = None
try:
    _g = _pyc_spec_runpy.run_path(_prog, run_name="__main__")
finally:
    if _g is None:
        # Program raised or exited before run_path returned: no globals to
        # dump. The absence is reported by the tool, not papered over.
        pass
    else:
        _pyc_spec_dump(_g, _pyc_spec_os.environ["PYC_SPEC_DUMP"])
'''


def _find_pyc() -> Path:
    if (env := os.environ.get("PYC_BINARY")) and Path(env).exists():
        return Path(env)
    repo = Path(__file__).resolve().parent.parent
    for c in ("compiler/tools/pyc", repo / "compiler" / "tools" / "pyc"):
        if Path(c).exists():
            return Path(c).resolve()
    raise SystemExit("pyc driver not found (set $PYC_BINARY)")


def _find_oracle(args) -> Path:
    if args.oracle:
        return Path(args.oracle)
    root = args.sysroot or os.environ.get("PYC_SYSROOT")
    if root:
        p = Path(root) / "bin" / "python3"
        if p.exists():
            return p
        raise SystemExit(f"oracle not found at {p}")
    raise SystemExit("no oracle: pass --oracle/--sysroot or set $PYC_SYSROOT")


def _run(cmd, env, timeout, cwd=None):
    try:
        p = subprocess.run([str(c) for c in cmd], capture_output=True,
                           text=True, timeout=timeout, env=env, cwd=cwd)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -1, "", "TIMEOUT"


import re

# I5a shape collapsing, applied ONLY at diff time (raw dumps are preserved
# in pyc.json / oracle.json for audit): a heap address and a tool-written
# temp path cannot be stable between the two runs, and dis() embeds both in
# const reprs. Shapes, never values; symmetric; the genuine opcode
# differences below them are untouched.
_RE_ADDR = re.compile(r"0x[0-9a-fA-F]+")
_RE_PATH = re.compile(r'"[^"\n]*/([^"\n/]*)"')


def _norm_dis(text: str) -> list[str]:
    text = _RE_ADDR.sub("0x<addr>", text)
    text = _RE_PATH.sub(r'"\1"', text)
    return [ln.rstrip() for ln in text.splitlines() if ln.strip()]


def _key(rec: dict):
    """Structural identity: stable under specialization (specialization
    rewrites co_code, not metadata)."""
    return (rec["qualname"], rec["firstlineno"], rec["argcount"],
            rec["posonly"], rec["kwonly"], rec["nlocals"])


def _pair(records_p: list[dict], records_o: list[dict]):
    """Match by structural key; group collisions are paired in order and
    marked ambiguous. Returns (pairs, pyc_only, oracle_only)."""
    from collections import defaultdict
    gp, go = defaultdict(list), defaultdict(list)
    for r in records_p:
        gp[_key(r)].append(r)
    for r in records_o:
        go[_key(r)].append(r)
    pairs, p_only, o_only = [], [], []
    for k in sorted(set(gp) | set(go), key=str):
        pl, ol = gp.get(k, []), go.get(k, [])
        n = min(len(pl), len(ol))
        for i in range(n):
            pairs.append((pl[i], ol[i], len(pl[i]) > 1 or len(ol[i]) > 1))
        p_only.extend(pl[n:])
        o_only.extend(ol[n:])
    return pairs, p_only, o_only


def _diff_pair(rp: dict, ro: dict) -> dict:
    d = {"qualname": rp["qualname"], "firstlineno": rp["firstlineno"],
         "fields": []}
    if rp["co_code_hex"] != ro["co_code_hex"]:
        d["fields"].append("co_code")
    dp, do = _norm_dis(rp["dis_adaptive"]), _norm_dis(ro["dis_adaptive"])
    if dp != do:
        ndiff = sum(1 for a, b in zip(dp, do) if a != b)
        ndiff += abs(len(dp) - len(do))
        d["fields"].append(f"dis_adaptive ({ndiff} line-diffs, "
                           f"pyc {len(dp)}L vs oracle {len(do)}L)")
        d["dis_pyc"] = dp
        d["dis_oracle"] = do
    for f in ("code_len", "flags", "nlocals", "filename"):
        if rp[f] != ro[f]:
            d["fields"].append(f)
    return d


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("program", type=Path)
    ap.add_argument("--argv", nargs="*", default=[])
    ap.add_argument("--oracle", type=Path)
    ap.add_argument("--sysroot", type=Path)
    ap.add_argument("--pyc", type=Path)
    ap.add_argument("--pyc-flag", action="append", default=["-O0"])
    ap.add_argument("--out", type=Path,
                    default=Path("/tmp/opencode/p3/spec-diff"))
    ap.add_argument("--run-timeout", type=float, default=120.0)
    ap.add_argument("--compile-timeout", type=float, default=300.0)
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    prog = args.program.resolve()
    if not prog.is_file():
        raise SystemExit(f"no such program: {prog}")
    oracle = _find_oracle(args)
    pyc = args.pyc or _find_pyc()
    out = args.out / prog.stem
    out.mkdir(parents=True, exist_ok=True)

    env = child_env()
    # pyc side: source + trailer, same basename so co_filename matches.
    tmp = tempfile.mkdtemp(prefix="pyc-specdiff-")
    mod_src = Path(tmp) / prog.name
    mod_src.write_text(prog.read_text() + TRAILER + TRAILER_CALL_PYC)
    wrap = Path(tmp) / "_pyc_spec_wrap.py"
    wrap.write_text(TRAILER_WRAPPER_ORACLE)

    binp = Path(tmp) / "bin"
    rc, co, ce = _run([pyc, mod_src, "-o", binp, *args.pyc_flag], env,
                      args.compile_timeout)
    dump_p = out / "pyc.json"
    dump_o = out / "oracle.json"
    env_p = dict(env, PYC_SPEC_DUMP=str(dump_p))
    env_o = dict(env, PYC_SPEC_DUMP=str(dump_o))
    rc_p, out_p, err_p = _run([binp, *args.argv], env_p, args.run_timeout)
    rc_o, out_o, err_o = _run([oracle, wrap, prog, *args.argv], env_o,
                              args.run_timeout, cwd=tmp)

    report = {"program": str(prog), "argv": args.argv,
              "pyc_flags": args.pyc_flag, "oracle": str(oracle),
              "collapsing": "diff-time only, shapes: 0x<hex> -> 0x<addr>; "
                            "embedded file paths -> basename. Raw dumps "
                            "preserved in pyc.json / oracle.json (I5a.4)."}
    notes = []
    if rc != 0:
        notes.append(f"pyc COMPILE FAILED rc={rc}: {ce.strip()[:400]}")
    if not dump_p.exists():
        notes.append(f"pyc produced no dump (rc={rc_p}); program exited "
                     f"before the trailer ran, or the run failed. "
                     f"stderr: {err_p.strip()[:300]}")
    if not dump_o.exists():
        notes.append(f"oracle produced no dump (rc={rc_o}); program raised "
                     f"or exited before run_path returned. "
                     f"stderr: {err_o.strip()[:300]}")
    if out_p != out_o:
        notes.append("NOTE: pyc stdout != oracle stdout for this program "
                     "(state comparison still meaningful only if both "
                     "completed)")

    pairs, p_only, o_only = [], [], []
    if dump_p.exists() and dump_o.exists():
        rp = json.loads(dump_p.read_text())["records"]
        ro = json.loads(dump_o.read_text())["records"]
        pairs, p_only, o_only = _pair(rp, ro)
        diffs = []
        for a, b, _amb in pairs:
            d = _diff_pair(a, b)
            if d["fields"]:
                diffs.append(d)
        report.update(n_matched=len(pairs), n_diverged=len(diffs),
                      diffs=diffs,
                      pyc_only=[r["qualname"] for r in p_only],
                      oracle_only=[r["qualname"] for r in o_only])
        (out / "diff.json").write_text(json.dumps(report, indent=1))
        print(f"{prog.name}: matched={len(pairs)} diverged={len(diffs)} "
              f"pyc_only={len(p_only)} oracle_only={len(o_only)}")
        for d in diffs[:12]:
            print(f"  DIVERGES {d['qualname']}@{d['firstlineno']}: "
                  + ", ".join(d["fields"]))
        if len(diffs) > 12:
            print(f"  ... {len(diffs) - 12} more (see {out/'diff.json'})")
        for r in p_only[:6]:
            print(f"  PYC-ONLY   {r['qualname']}@{r['firstlineno']}")
        for r in o_only[:6]:
            print(f"  ORACLE-ONLY {r['qualname']}@{r['firstlineno']}")
    for n in notes:
        print(f"  NOTE: {n}")
    report["notes"] = notes
    (out / "report.json").write_text(json.dumps(report, indent=1))
    if not args.keep:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f"artefacts: {out}/ (pyc.json, oracle.json, diff.json, report.json)")
    return 0 if (rc == 0 and dump_p.exists() and dump_o.exists()) else 2

if __name__ == "__main__":
    sys.exit(main())
