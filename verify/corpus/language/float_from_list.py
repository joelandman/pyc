# The spectralnorm shape: a float accumulator updated from a list load
# and a call. The list stays boxed. Three calls: the last is native.

def scale(j):
    return 0.5 * (j + 1.0)

def kern():
    a = [0.5, 1.5, 2.5, -0.25]
    s = 0.0
    i = 0
    while i < len(a):
        s += scale(i) * a[i]
        i += 1
    return s

print(kern())
print(kern())
print(kern())
