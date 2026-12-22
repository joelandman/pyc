# int/int true division matches CPython, including integers that are
# not exact doubles. Three calls: the last is native.

def kern():
    a = 5
    b = 2
    q = a / b
    big = (1 << 54) + 1
    wide = big / 3
    mixed_l = 1.0 / b
    mixed_r = a / 2.0
    try:
        a / 0
        err = "no"
    except ZeroDivisionError as e:
        err = type(e).__name__ + ":" + str(e)
    return (q, type(q).__name__, wide, mixed_l, mixed_r, err)


print(kern())
print(kern())
print(kern())
