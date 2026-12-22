# A float subclass with its own power method must not take the libm path.


class Left(float):
    def __pow__(self, other, mod=None):
        return ("left", type(other).__name__)


class Right(float):
    def __rpow__(self, other, mod=None):
        return ("right", type(other).__name__)


def kern(kind):
    if kind == 0:
        return 4.0 ** -1.5
    if kind == 1:
        return Left(4.0) ** -1.5
    return 4.0 ** Right(-1.5)


for k in (0, 0, 1, 2):
    v = kern(k)
    if isinstance(v, tuple):
        print(v)
    else:
        print((v.hex(), type(v).__name__))
