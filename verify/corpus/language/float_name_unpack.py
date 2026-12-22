# Unpacked coordinates are objects. dx = x1 - x2 may be a float local.
# The source list is unchanged. Three calls: the last is native.

import math


def kern():
    row = [-0.0, 2.5, 3.0]
    other = [1.5, -4.0, 8.0]
    pairs = [((row, [0.0, 0.0, 0.0], 1.25), (other, [0.0, 0.0, 0.0], 2.5))]
    out = None
    for (([x1, y1, z1], v1, m1), ([x2, y2, z2], v2, m2)) in pairs:
        dx = x1 - x2
        dy = y1 - y2
        dz = z1 - z2
        out = (
            dx,
            dy,
            dz,
            math.copysign(1.0, dx),
            math.copysign(1.0, x1),
            dx * m2,
            type(dx).__name__,
            row,
            other,
        )
    return out


print(kern())
print(kern())
print(kern())
