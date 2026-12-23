# The spectralnorm inner statement. The object call still returns a
# float. Three calls: the last is native.

def mat(i, j):
    return 1.0 / ((i + j) * (i + j + 1) / 2 + i + 1)


def mul(a):
    an = len(a)
    b = [0.0] * an
    for i in range(an):
        s = 0.0
        for j in range(an):
            s += mat(i, j) * a[j]
        b[i] = s
    return b


def go():
    v = mul([1.0, 2.0])
    one = mat(0, 0)
    edge = mat(499, 499)
    return (
        type(one).__name__,
        one.hex(),
        edge.hex(),
        tuple(x.hex() for x in v),
    )


print(go())
print(go())
print(go())
