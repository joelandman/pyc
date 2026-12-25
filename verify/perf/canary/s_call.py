# P2 shape 6: nested function call in loop (the quiet-call / direct-float
# path). helper is called once per iteration from native code.
def helper(v):
    return v * 1.0000001

def hot(x):
    s = 0.0
    for i in range(200000):
        s += helper(x)
        x = x * 0.9999999
    return s

r = 0.0
for _ in range(6):
    r += hot(2.0)
print("%.6f" % r)