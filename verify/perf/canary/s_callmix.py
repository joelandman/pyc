# P2f control: the SAME callee called with both int and float args
# (alternating). The I1 hard case for callee param typing: a param
# typed for one caller type must stay sound for the other — the value
# that is not the expected type takes the boxed path transparently.
# Oracle-compared; a wrong value here rejects any param-typing change.
def helper(v):
    return v * 1.0000001

def hot(x):
    s = 0.0
    for i in range(200000):
        if i & 1:
            s += helper(i)
        else:
            s += helper(x)
        x = x * 0.9999999
    return s

r = 0.0
for _ in range(6):
    r += hot(2.0)
print("%.6f" % r)