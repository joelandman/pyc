# spectralnorm's mat. Indexes that fit stay exact; a product that does
# not fit in i64 still takes the Python int path. Three calls: the last
# is native.

def mat(i, j):
    return 1.0 / ((i + j) * (i + j + 1) / 2 + i + 1)


def show(i, j):
    v = mat(i, j)
    print(type(v).__name__, v.hex())


def go():
    for i, j in (
        (0, 0),
        (1, 0),
        (2, 3),
        (499, 499),
        (-1, 4),
        (2**53, 0),
        (2**53, 1),
        (2**54, 1),
    ):
        show(i, j)


go()
go()
go()
