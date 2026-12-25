# P2 shape 1: float accumulator loop (the native_probe / bar shape).
def hot(x):
    s = 0.0
    for i in range(2000000):
        s += x * 1.0000001
        x = x * 0.9999999
    return s

r = 0.0
for _ in range(6):
    r += hot(2.0)
print("%.6f" % r)