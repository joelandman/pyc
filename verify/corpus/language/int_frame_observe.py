# A call inside an int loop must see the locals the stores have produced.
# The callee reads the caller's frame. Three calls: the last is native.

import sys

def see():
    loc = sys._getframe(1).f_locals
    return (loc["i"], loc["s"])

def kern():
    s = 0
    i = 0
    seen = []
    while i < 5:
        s += i * i
        seen.append(see())
        i += 1
    return seen

print(kern())
print(kern())
print(kern())
