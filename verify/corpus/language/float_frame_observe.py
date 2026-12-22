# A call inside a float loop must see the locals the stores have produced.
# Three calls: the last is native.

import sys

def see():
    loc = sys._getframe(1).f_locals
    return (loc["i"], loc["s"], loc["x"])

def kern():
    s = 0.0
    x = 1.0
    i = 0
    seen = []
    while i < 4:
        s += x * 0.5
        x += 0.5
        seen.append(see())
        i += 1
    return seen

print(kern())
print(kern())
print(kern())
