# Successive mat() results that are stored must stay distinct objects
# with the values of the calls that produced them. Three calls of kern:
# the last is native.

def mat(i, j):
    return 1.0 / ((i + j) * (i + j + 1) / 2 + i + 1)


def kern():
    xs = []
    for i in range(6):
        xs.append(mat(i, 1))
    return (xs[0], xs[5], xs[0] == xs[5], type(xs[0]).__name__, mat(3, 4))


print(kern())
print(kern())
print(kern())
