# A name leaf that is not an exact float takes the numeric operator.
# Three calls: the last is native.

class F(float):
    pass


def kern(kind):
    if kind == 0:
        a, b = 1.5, 2.5
    elif kind == 1:
        a, b = 4, 1.5
    else:
        a, b = F(1.25), 0.5
    s = a - b
    return (s, type(s).__name__, type(a).__name__)


print(kern(0))
print(kern(0))
print(kern(1))
print(kern(2))
