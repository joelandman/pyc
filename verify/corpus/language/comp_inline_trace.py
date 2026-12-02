# PEP 709: a sync comprehension runs in the enclosing frame. The loop names
# are visible to a tracer while the loop runs, then the slots are put back.
# Call the functions three times so the native impl (after warmup) is what
# the diff compares. Oracle is the sysroot interpreter.

import sys

NAMES = ("i", "j", "y")


def tracer(frame, event, arg):
    if event == "line" and frame.f_code.co_name in TARGETS:
        loc = frame.f_locals
        bits = []
        for n in NAMES:
            if n in frame.f_code.co_varnames:
                bits.append(f"{n}={loc[n] if n in loc else 'MISSING'}")
        RECORD.append(
            f"{frame.f_code.co_name} {frame.f_lineno} {' '.join(bits)}"
        )
    return tracer


RECORD = []
TARGETS = set()


def run(fn):
    TARGETS.add(fn.__name__)
    RECORD.clear()
    sys.settrace(tracer)
    try:
        try:
            val = fn()
            err = ""
        except Exception as e:
            val = None
            err = f"{type(e).__name__}: {e}"
    finally:
        sys.settrace(None)
    print(f"== {fn.__name__} ==")
    for line in RECORD:
        print(line)
    if err:
        print("EXC", err)
    else:
        print("VAL", val)


def plain():
    xs = [i for i in range(3)]
    return xs


def prior():
    i = 7
    xs = [i for i in range(2)]
    return (i, xs)


def empty():
    i = 7
    xs = [i for i in range(0)]
    return (i, xs)


def bare():
    xs = [i for i in range(2)]
    return i


def raised():
    i = 7
    try:
        xs = [i for i in range(4) if (_ for _ in ()).throw(ValueError("boom"))]
        return xs
    except ValueError:
        return ("i", i)


def raised_multi():
    i = 7
    try:
        xs = [i
              for i in range(4)
              if (_ for _ in ()).throw(ValueError("boom"))]
        return xs
    except ValueError:
        return ("i", i)


def raised_nested():
    i = 9
    j = 8
    try:
        xs = [[(i, j) for j in range(2) if (_ for _ in ()).throw(ValueError("boom"))]
              for i in range(2)]
        return xs
    except ValueError:
        return (i, j)


def raised_flat():
    i = 9
    j = 8
    try:
        xs = [(i, j) for i in range(2) for j in range(2)
              if (_ for _ in ()).throw(ValueError("boom"))]
        return xs
    except ValueError:
        return (i, j)


def raised_iter():
    i = 7
    def bad():
        raise ValueError("iter")
    try:
        xs = [i for i in bad()]
        return xs
    except ValueError:
        return ("i", i)


def nested():
    i = 9
    j = 8
    xs = [[(i, j) for j in range(2)] for i in range(2)]
    return (i, j, xs)


def flat():
    i = 9
    j = 8
    xs = [(i, j) for i in range(2) for j in range(2)]
    return (i, j, xs)


def lams():
    i = 10
    def inner():
        return i
    xs = [(lambda: i) for i in range(3)]
    return (inner(), [f() for f in xs], i)


def sets():
    i = 4
    xs = {i for i in range(3)}
    return (i, xs)


def dicts():
    i = 4
    xs = {i: i + 1 for i in range(2)}
    return (i, xs)


def walrus():
    xs = [y for i in range(3) if (y := i) >= 0]
    return (xs, y)


def tuples():
    i = 1
    j = 2
    xs = [(i, j) for i, j in [(3, 4), (5, 6)]]
    return (i, j, xs)


def gen():
    i = 5
    xs = list(i for i in range(2))
    return (i, xs)


def nested_fn():
    def inner():
        return i
    xs = [i for i in range(3)]
    return (inner(), xs)


if __name__ == "__main__":
    for fn in (plain, prior, empty, bare, raised, raised_multi, raised_nested,
               raised_flat, raised_iter, nested, flat, lams,
               sets, dicts, walrus, tuples, gen, nested_fn):
        for _ in range(3):
            run(fn)
