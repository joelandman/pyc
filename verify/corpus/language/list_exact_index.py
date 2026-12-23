def go():
    x = object()
    y = object()
    z = "z"
    a = [x, y, z]
    a[1] = a[0]
    a[0] = y
    neg = a[-1]
    try:
        a[3]
        hi = "no"
    except IndexError as e:
        hi = type(e).__name__
    try:
        a[-4]
        lo = "no"
    except IndexError as e:
        lo = type(e).__name__
    b = []
    try:
        b[0] = 1
        empty = "no"
    except IndexError as e:
        empty = type(e).__name__
    same = [z]
    same[0] = same[0]
    t = (10, 20)
    return (
        a[0] is y,
        a[1] is x,
        neg == "z",
        same[0] is z,
        hi,
        lo,
        empty,
        t[1],
        a[True] is x,
    )


print(go())
print(go())
print(go())
