# A zero divisor is raised in the callee, and the traceback names it.
# Three calls: the last is native.

def mat(i, j):
    return 1.0 / j


def mul():
    s = 0.0
    a = [1.0]
    s += mat(1, 0) * a[0]
    return s


def names():
    try:
        mul()
    except ZeroDivisionError as e:
        found = []
        tb = e.__traceback__
        while tb is not None:
            found.append(tb.tb_frame.f_code.co_name)
            tb = tb.tb_next
        print(type(e).__name__, found)


names()
names()
names()
