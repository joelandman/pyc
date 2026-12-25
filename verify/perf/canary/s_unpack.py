# P2 shape 5: tuple unpack in loop. a, b = i, i + 1 builds and unpacks
# a tuple every iteration.
def hot(x):
    s = 0.0
    for i in range(1000000):
        a, b = i, i + 1
        s += a * 1.0000001 + b * 0.0000001
        x = x * 0.9999999
    return s

r = 0.0
for _ in range(6):
    r += hot(2.0)
print("%.6f" % r)