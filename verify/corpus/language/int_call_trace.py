import sys


def down(n):
    if n == 0:
        return 0
    return down(n - 1) + 1


def go():
    seen = []

    def tr(frame, event, arg):
        if frame.f_code.co_name == "down" and event in ("call", "return"):
            seen.append(event)
        return tr

    sys.settrace(tr)
    try:
        v = down(3)
    finally:
        sys.settrace(None)
    return v, tuple(seen)


print(go())
print(go())
print(go())
