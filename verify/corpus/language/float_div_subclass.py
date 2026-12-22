# A float subclass with its own division method stays on the numeric
# protocol. An exact subclass with no override follows float_div.
# Three calls: the last is native.

class F(float):
    pass


class G(float):
    def __truediv__(self, other):
        return ("g", type(other).__name__)

    def __rtruediv__(self, other):
        return ("rg", type(other).__name__)


def kern():
    exact = F(4.0) / F(2.0)
    try:
        F(1.0) / 0.0
        raised = "no"
    except ZeroDivisionError as e:
        raised = type(e).__name__ + ":" + str(e)
    return (
        exact,
        type(exact).__name__,
        G(4.0) / 2.0,
        8.0 / G(2.0),
        raised,
    )


print(kern())
print(kern())
print(kern())
