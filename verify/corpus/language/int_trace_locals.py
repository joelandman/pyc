# A line tracer must see the int locals the previous stores produced.
# Three calls: the last is native. Only kern's line events are printed.

import sys

RECORD = []

def tracer(frame, event, arg):
    if event == "line" and frame.f_code.co_name == "kern":
        loc = frame.f_locals
        i = loc["i"] if "i" in loc else "MISSING"
        s = loc["s"] if "s" in loc else "MISSING"
        RECORD.append(f"{frame.f_lineno} i={i} s={s}")
    return tracer

def kern():
    s = 0
    i = 0
    while i < 3:
        s += i
        i += 1
    return s

def run():
    RECORD.clear()
    sys.settrace(tracer)
    try:
        v = kern()
    finally:
        sys.settrace(None)
    print(v)
    for row in RECORD:
        print(row)

run()
run()
run()
