# Exact float **. Three calls of each: the last is native.
# Zero, overflow, a negative base, and ints stay on the boxed path.

import math


def values():
    pos = (1.25 * 1.25 + 0.5 * 0.5 + 0.25 * 0.25) ** -1.5
    und = 1e-300 ** 2
    zpos = 0.0 ** 2.0
    nzodd = (-0.0) ** 3.0
    nzeven = (-0.0) ** 2.0
    one_big = 1.0 ** 1e308
    half_inf = 0.5 ** float("inf")
    two_inf = 2.0 ** float("inf")
    inf_two = float("inf") ** 2.0
    neg_int = (-2.0) ** 3
    return (
        pos.hex(),
        math.copysign(1.0, pos),
        und.hex(),
        math.copysign(1.0, und),
        zpos.hex(),
        nzodd.hex(),
        math.copysign(1.0, nzodd),
        nzeven.hex(),
        one_big.hex(),
        half_inf.hex(),
        math.isinf(two_inf),
        math.isinf(inf_two),
        neg_int.hex(),
        (float("nan") ** 0).hex(),
        math.isnan(float("nan") ** 1.5),
        (1.0 ** float("nan")).hex(),
        math.isnan(2.0 ** float("nan")),
    )


def raises():
    out = []
    for fn in (
        lambda: 1e308 ** 2,
        lambda: 1e-300 ** -1.5,
        lambda: 0.0 ** -1.5,
        lambda: (-0.0) ** -1.5,
        lambda: 2.0 ** "a",
    ):
        try:
            fn()
            out.append("no")
        except Exception as e:
            out.append(type(e).__name__ + ":" + str(e))
    return tuple(out)


def identities():
    whole = 2 ** 10
    neg = (-2) ** 3
    comp = (-2.0) ** -1.5
    return (
        whole,
        type(whole).__name__,
        neg,
        type(neg).__name__,
        type(comp).__name__,
        comp.real.hex(),
        comp.imag.hex(),
        True ** 3,
        type(True ** 3).__name__,
    )


def aug():
    s = 4.0
    s **= -1.5
    return s.hex(), type(s).__name__


def loop():
    s = 1.25
    x = 1.5
    for _ in range(20):
        s = (s * x) ** -1.5
        x += 0.25
    return s.hex()


print(values())
print(raises())
print(identities())
print(aug())
print(loop())
print(values())
print(raises())
print(identities())
print(aug())
print(loop())
print(values())
print(raises())
print(identities())
print(aug())
print(loop())
