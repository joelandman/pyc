# Adding an int to a float is the real numeric add, not a machine add
# of two floats. Division and power stay on the boxed path as well.
# Three calls: the last is native.

def kern():
    s = 0.0
    s += 1
    q = 1.0 / 2.0
    p = 4.0 ** -0.5
    return (s, type(s).__name__, q, p)

print(kern())
print(kern())
print(kern())
