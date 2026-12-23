def go():
    x = object()
    a = [x, "y", 3]
    p, q, r = a
    t = (p, q)
    u, v = t
    ((b, c), d) = ((1, 2), 3)
    try:
        e, f = [1]
        short = "no"
    except ValueError as eobj:
        short = str(eobj)
    try:
        e, f = (1, 2, 3)
        long = "no"
    except ValueError as eobj:
        long = str(eobj)

    class It:
        def __iter__(self):
            yield 4
            yield 5

    g, h = It()
    return p is x, u is x, q, r, b, c, d, short, long, g, h


print(go())
print(go())
print(go())
