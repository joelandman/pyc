# A quiet loop still publishes the caller frame when a tracer reads it,
# and a zero divisor in that loop still names the callee and the call.

import sys


def mat(i, j):
    return 1.0 / j


def mul(a):
    s = 0.0
    for x in a:
        s += mat(1, x)
    return s


def go_trace():
    seen = []

    def tr(frame, event, arg):
        if frame.f_code.co_name == "mat" and event == "call":
            seen.append(frame.f_back.f_locals["s"])
        return tr

    sys.settrace(tr)
    try:
        v = mul([1, 2])
    finally:
        sys.settrace(None)
    return v.hex(), tuple(seen)


def go_raise():
    try:
        mul([1, 0])
    except ZeroDivisionError as e:
        found = []
        tb = e.__traceback__
        while tb is not None:
            found.append((tb.tb_frame.f_code.co_name, tb.tb_lineno))
            tb = tb.tb_next
        return type(e).__name__, tuple(found)
    return "no"


print(go_trace())
print(go_trace())
print(go_trace())
print(go_raise())
print(go_raise())
print(go_raise())
