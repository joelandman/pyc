# Named float temporaries: mul and add of locals, including signed zero.
# Three calls: the last is native.

import math

def kern():
    s = -0.0
    x = 1.5
    i = 0
    while i < 8:
        s += x * x
        x += -0.25
        i += 1
    return (s, math.copysign(1.0, s), math.copysign(1.0, x))

print(kern())
print(kern())
print(kern())
