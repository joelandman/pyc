# nbody-shaped power. The sum of squares is the base of ** -1.5.


def kern(x1, y1, z1, x2, y2, z2, dt):
    dx = x1 - x2
    dy = y1 - y2
    dz = z1 - z2
    mag = dt * ((dx * dx + dy * dy + dz * dz) ** -1.5)
    return mag


def zero(dt):
    try:
        kern(0.0, 0.0, 0.0, 0.0, 0.0, 0.0, dt)
        return "no"
    except Exception as e:
        return type(e).__name__ + ":" + str(e)


def show():
    m = kern(1.25, 0.5, 0.25, 0.0, 0.0, 0.0, 0.01)
    return m.hex(), type(m).__name__, math_sign(m), zero(0.01)


def math_sign(v):
    return (v > 0.0) - (v < 0.0)


print(show())
print(show())
print(show())
