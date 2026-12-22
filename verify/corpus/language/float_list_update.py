# nbody-shaped subscript updates. Three calls: the last is native.


def kern(v1, v2, r, dx, dy, dz, b1m, b2m, dt, vx, vy, vz):
    v1[0] -= dx * b2m
    v1[1] -= dy * b2m
    v1[2] -= dz * b2m
    v2[0] += dx * b1m
    v2[1] += dy * b1m
    v2[2] += dz * b1m
    r[0] += dt * vx
    r[1] += dt * vy
    r[2] += dt * vz


def show():
    v1 = [0.1, -0.2, 0.3]
    v2 = [0.4, 0.5, -0.6]
    r = [-0.0, 1.0, 2.5]
    old = r[0]
    kern(v1, v2, r, 0.25, -0.5, 0.125, 0.01, -0.02, 0.01, 3.0, -4.0, 0.5)
    return (
        [x.hex() for x in v1],
        [x.hex() for x in v2],
        [x.hex() for x in r],
        old.hex(),
        r[0] is old,
    )


print(show())
print(show())
print(show())
