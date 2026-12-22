# Exact float division: zero raises, overflow and NaN are values.
# Three calls of each: the last is native.

import math


def values():
    a = 4.0
    b = -2.0
    q = a / b
    big = 1e308 / 1e-308
    neg = (-1e308) / 1e-308
    nan = float("nan")
    inf = float("inf")
    s = 8.0
    s /= 2.0
    return (
        q,
        math.copysign(1.0, q),
        math.isinf(big),
        math.copysign(1.0, big),
        math.copysign(1.0, neg),
        math.isnan(inf / inf),
        math.isnan(1.0 / nan),
        math.isnan(nan / 1.0),
        s,
    )


def zeros():
    nan = float("nan")
    inf = float("inf")
    out = []
    for x, y in (
        (1.0, 0.0),
        (1.0, -0.0),
        (-1.0, 0.0),
        (0.0, 0.0),
        (nan, 0.0),
        (inf, 0.0),
    ):
        try:
            x / y
            out.append("no")
        except ZeroDivisionError as e:
            out.append(type(e).__name__ + ":" + str(e))
    return tuple(out)


def loop():
    s = 0.0
    x = 1.0
    for _ in range(20):
        s += x / (x + 1.0)
        x += 0.25
    return s


print(values())
print(zeros())
print(loop())
print(values())
print(zeros())
print(loop())
print(values())
print(zeros())
print(loop())
