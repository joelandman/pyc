# True division of parameter expressions. Past the 53-bit mantissa the
# quotient is not float(i) / float(j). Zero raises. Three calls: the
# last is native.

def q(i, j):
    return (i + j) / j


def wide(i):
    return i / 3


def prod(i, j):
    return (i * j) / 3


def nest(i, j):
    return (i + j) * (i + j + 1) / 2 + i + 1


def mix(i):
    return 1.0 + i


def show(label, fn):
    try:
        v = fn()
    except Exception as e:
        print(label, type(e).__name__, str(e))
        return
    if isinstance(v, float):
        print(label, type(v).__name__, v.hex())
    else:
        print(label, type(v).__name__, v)


def go():
    show("z", lambda: q(3, 0))
    show("s", lambda: q(3, 2))
    show("w", lambda: wide(2**53 + 1))
    show("p", lambda: prod(2**53 + 1, 1))
    show("o", lambda: prod(2**40, 2**40))
    show("n", lambda: nest(2, 3))
    show("b", lambda: wide(4))
    show("m", lambda: mix(2**53 + 1))


go()
go()
go()
