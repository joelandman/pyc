# A parameter stays the object that was passed. An int use of a bool,
# an int subclass, or a str takes the number protocol. Three calls: the
# last is native.

class I(int):
    def __add__(self, other):
        return ("add", type(self).__name__, other)


def add(a, b):
    return a + b


def ident(i):
    return i


def step(i):
    i = i + 1
    return i


def neg(i):
    return -i


def go():
    s = "z"
    print(add(I(1), 2))
    print(type(add(True, 1)).__name__, add(True, 1))
    print(add("a", "b"))
    print(ident(s) is s, type(ident(5)).__name__, ident(5))
    got = ident(s)
    print(got is s)
    print(type(step(10)).__name__, step(10))
    print(type(step(True)).__name__, step(True))
    print(type(neg(3)).__name__, neg(3))
    print(type(neg(True)).__name__, neg(True))


go()
go()
go()
