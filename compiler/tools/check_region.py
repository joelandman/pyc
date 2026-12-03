#!/usr/bin/env python3
"""@region strip, qualname tag, and trace filter.

The language corpus cannot print the tag: CPython's qualname does not
carry it, and a stdout difference is impactful. This check compiles
with pyc and reads the qualnames itself. It also refuses a malformed
marker with a file:line:col diagnostic, and checks that the trace
filter keeps only the tagged slices and a balanced B/E stack.
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile

DIAG_KIND = "GeneratorExpressionError"
DIAG_RE = re.compile(
    r"^[^:]+:(?P<line>\d+):(?P<col>\d+): error: .+ \[" + DIAG_KIND + r"\]$")

PROBE = """\
@region("checksum")
def tagged():
    g = (x for x in range(2))
    print("tagged", g.gi_code.co_qualname)
    return sum(g)

def plain():
    g = (x for x in range(2))
    print("plain", g.gi_code.co_qualname)
    return sum(g)

@region("outer")
def nested():
    @region("inner")
    def inner():
        g = (i for i in range(1))
        print("inner", g.gi_code.co_qualname)
        return sum(g)
    g = (i for i in range(1))
    print("outer", g.gi_code.co_qualname)
    return inner() + sum(g)

@region("gen")
def gen():
    yield 1

def run():
    print("values", plain(), tagged(), nested(), sum(gen()))
    print("genfn", gen.__qualname__)

run()
"""

EXPECT = [
    "plain plain.<locals>.<genexpr>",
    "tagged __region__:checksum.tagged.<locals>.<genexpr>",
    "outer __region__:outer.nested.<locals>.<genexpr>",
    "inner __region__:outer.nested.<locals>.__region__:inner.inner.<locals>.<genexpr>",
    "values 1 1 0 1",
    "genfn __region__:gen.gen",
]

BAD = [
    ("@region\ndef f():\n    yield 1\n", "missing its string-literal"),
    ("@region()\ndef f():\n    yield 1\n", "exactly one string-literal"),
    ("@region(x)\ndef f():\n    yield 1\n", "must be a string literal"),
    ("@region(1, 2)\ndef f():\n    yield 1\n", "exactly one string-literal"),
    ('@region("a.b")\ndef f():\n    yield 1\n', "one qualname component"),
    ('@region("a")\n@region("b")\ndef f():\n    yield 1\n', "multiple @region"),
    ('@region("alone")\ndef f():\n    return 1\n', "tags nothing"),
]

# Generator functions, not sum(i for i in range(...)). That genexp is the
# i64 sum shape and never runs as a Python generator, so it leaves no
# tagged slice in the trace. A yield does, and its qualname is tagged.
TRACE = """\
@region("keep")
def keep():
    yield 1
    yield 2

def drop():
    yield 1

print(sum(keep()), sum(drop()))
"""


def run(cmd, env=None):
    return subprocess.run(cmd, capture_output=True, text=True, env=env)


def main() -> int:
    pyc = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(__file__), "pyc")
    here = os.path.dirname(os.path.abspath(__file__))
    filt = os.path.join(here, "pyc_trace_filter.py")
    bad = 0

    with tempfile.TemporaryDirectory() as td:
        probe = os.path.join(td, "probe.py")
        with open(probe, "w") as fh:
            fh.write(PROBE)
        out = os.path.join(td, "probe")
        p = run([pyc, probe, "-o", out, "-O0"])
        if p.returncode != 0:
            print(f"  probe: FAIL compile\n{p.stderr}")
            return 1
        r = run([out])
        if r.returncode != 0:
            print(f"  probe: FAIL run {r.returncode}\n{r.stderr}\n{r.stdout}")
            return 1
        got = [ln.strip() for ln in r.stdout.splitlines() if ln.strip()]
        if got != EXPECT:
            print("  probe: FAIL qualnames")
            print("    got   ", got)
            print("    expect", EXPECT)
            bad += 1
        else:
            print("  probe: ok — tag, sibling, nesting, strip")

        for i, (src, needle) in enumerate(BAD):
            path = os.path.join(td, f"bad{i}.py")
            with open(path, "w") as fh:
                fh.write(src)
            p = run([pyc, path, "-o", os.path.join(td, f"bad{i}")])
            err = p.stderr.strip().splitlines()
            first = err[0] if err else ""
            m = DIAG_RE.match(first)
            if p.returncode == 0:
                print(f"  bad {i}: FAIL compiled")
                bad += 1
            elif m is None or int(m.group("line")) < 1 or int(m.group("col")) < 1:
                print(f"  bad {i}: FAIL diagnostic {first!r}")
                bad += 1
            elif needle not in first:
                print(f"  bad {i}: FAIL {first!r}")
                bad += 1
            else:
                print(f"  bad {i}: ok — {first}")

        # The second decorator's line is 2, not 1.
        src = '@region("a")\n@region("b")\ndef f():\n    yield 1\n'
        path = os.path.join(td, "badline.py")
        with open(path, "w") as fh:
            fh.write(src)
        p = run([pyc, path, "-o", os.path.join(td, "badline")])
        first = p.stderr.strip().splitlines()[0] if p.stderr.strip() else ""
        if ":2:" not in first:
            print(f"  line: FAIL expected line 2, got {first!r}")
            bad += 1
        else:
            print(f"  line: ok — {first}")

        trace_src = os.path.join(td, "trace_me.py")
        with open(trace_src, "w") as fh:
            fh.write(TRACE)
        traced = os.path.join(td, "traced")
        p = run([pyc, trace_src, "--trace", "-o", traced, "-O0"])
        if p.returncode != 0:
            print(f"  trace: FAIL compile\n{p.stderr}")
            bad += 1
        else:
            ndjson = os.path.join(td, "trace.ndjson")
            env = os.environ.copy()
            env["PYC_TRACE"] = ndjson
            r = run([traced], env=env)
            if r.returncode != 0 or r.stdout.strip() != "3 1":
                print(f"  trace: FAIL run {r.returncode} {r.stdout!r} {r.stderr}")
                bad += 1
            else:
                f = run([sys.executable, filt, "keep", ndjson])
                if f.returncode != 0:
                    print(f"  filter: FAIL {f.stderr}")
                    bad += 1
                else:
                    import json
                    rows = [json.loads(ln) for ln in f.stdout.splitlines() if ln.strip()]
                    names = {row.get("name", "") for row in rows}
                    stack = []
                    ok_bal = True
                    for row in rows:
                        if row.get("ph") == "B":
                            stack.append(row.get("name"))
                        elif row.get("ph") == "E":
                            if not stack or stack[-1] != row.get("name"):
                                ok_bal = False
                                break
                            stack.pop()
                    if stack:
                        ok_bal = False
                    stray = [n for n in names if "__region__:keep" not in n]
                    if not names or stray or not ok_bal:
                        print(f"  filter: FAIL names={names} balanced={ok_bal}")
                        bad += 1
                    else:
                        print(f"  filter: ok — {len(rows)} slices, balanced")

    if bad:
        print(f"\n{bad} region check(s) failed")
        return 1
    print("REGION ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
