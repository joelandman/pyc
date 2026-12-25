# P2 shape 3: loop var unused. Float accumulator with a constant addend;
# i is written by the range iterator but never read.
def hot(x):
    s = 0.0
    for i in range(2000000):
        s += 1.0
    return s

r = 0.0
for _ in range(6):
    r += hot(2.0)
print("%.6f" % r)