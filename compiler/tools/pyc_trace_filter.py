#!/usr/bin/env python3
"""Keep one @region tag from a pyc --trace NDJSON file.

  ./compiler/tools/pyc_trace_filter.py TAG [TRACE]

TAG is the string passed to @region. A slice is kept when its name has
``__region__:TAG`` as a qualname component. Metadata and every other
slice are dropped. B/E pairs that are kept stay paired; an open B with
no E is closed so the output stack is balanced. Reads stdin when TRACE
is omitted.
"""

from __future__ import annotations

import json
import sys


def matches(name: str, tag: str) -> bool:
    """True when ``__region__:tag`` is one dot-separated component of name."""
    needle = "__region__:" + tag
    start = 0
    while True:
        i = name.find(needle, start)
        if i < 0:
            return False
        before = i == 0 or name[i - 1] == "."
        end = i + len(needle)
        after = end == len(name) or name[end] == "."
        if before and after:
            return True
        start = i + 1


def filter_events(events, tag: str):
    """Return the kept events, with a closing E for every unclosed B."""
    out = []
    stack = []
    for ev in events:
        name = ev.get("name") or ""
        if not isinstance(name, str) or not matches(name, tag):
            continue
        ph = ev.get("ph")
        if ph == "B":
            stack.append(ev)
        elif ph == "E" and stack and stack[-1].get("name") == name:
            stack.pop()
        out.append(ev)
    for ev in reversed(stack):
        out.append({
            "name": ev.get("name"),
            "ph": "E",
            "pid": ev.get("pid", 0),
            "tid": ev.get("tid", 0),
            "ts": ev.get("ts", 0),
        })
    return out


def balanced(events) -> bool:
    stack = []
    for ev in events:
        ph = ev.get("ph")
        if ph == "B":
            stack.append(ev.get("name"))
        elif ph == "E":
            if not stack or stack[-1] != ev.get("name"):
                return False
            stack.pop()
    return not stack


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if not args or args[0] in ("-h", "--help"):
        print(__doc__.strip(), file=sys.stderr)
        return 2 if not args else 0
    tag = args[0]
    if len(args) > 2:
        print("pyc_trace_filter: too many arguments", file=sys.stderr)
        return 2
    fh = open(args[1], encoding="utf-8") if len(args) == 2 else sys.stdin
    events = []
    try:
        for lineno, line in enumerate(fh, 1):
            if not line.strip():
                continue
            try:
                events.append(json.loads(line))
            except json.JSONDecodeError as e:
                print(f"pyc_trace_filter: line {lineno}: {e}", file=sys.stderr)
                return 1
    finally:
        if fh is not sys.stdin:
            fh.close()
    kept = filter_events(events, tag)
    if not balanced(kept):
        print("pyc_trace_filter: output B/E stack is not balanced",
              file=sys.stderr)
        return 1
    for ev in kept:
        sys.stdout.write(json.dumps(ev, separators=(",", ":")) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
