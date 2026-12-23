# A bare return stays that object. A keyword call, a rebound name, and
# a non-float return stay on the object protocol. Three calls: the last
# is native.

def ident(s):
    return s


def addstr():
    return "ab"


def step(s):
    s += addstr()
    return s


def kw(i, j):
    return 1.0 / (i + j + 1)


def quot(i, j):
    return 1.0 / (i + j + 1)


def go():
    x = "z"
    print(ident(x) is x, type(ident(x)).__name__)
    try:
        print(step(0.0))
    except TypeError as e:
        print(type(e).__name__, str(e))
    print(type(kw(1, j=2)).__name__, kw(1, j=2).hex())
    fn = quot
    s = 0.0
    s += fn(1, 2) * 1.0
    print(type(s).__name__, s.hex())


go()
go()
go()
