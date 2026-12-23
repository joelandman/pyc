# A value-position sum of subscripts or calls is a float expression.
# Ints and strs miss the exact-float unbox and use the number protocol.
# The scratch alloca is not a local. Three calls: the last is native.

def staradd(*a):
    return a[0] + a[1]


def calladd(f, g):
    return f() + g()


def go():
    print(staradd(8, 9), staradd("a", "b"))
    print(calladd(lambda: 1, lambda: 2), calladd(lambda: "a", lambda: "b"))
    print(staradd.__code__.co_varnames)
    print(calladd.__code__.co_varnames)


go()
go()
go()
