import sys


def mat(i, j):
    return 1.0 / ((i + j) * (i + j + 1) / 2 + i + 1)


def mul(a):
    s = 0.0
    s += mat(0, 0) * a[0]
    return s


def go():
    seen = []

    def tr(frame, event, arg):
        name = frame.f_code.co_name
        if event in ("call", "line", "return") and name in ("mul", "mat"):
            seen.append((name, event))
        return tr

    sys.settrace(tr)
    try:
        v = mul([1.0])
    finally:
        sys.settrace(None)
    return v.hex(), tuple(seen)


print(go())
print(go())
print(go())
