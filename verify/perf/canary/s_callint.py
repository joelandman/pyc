# P2f control: the s_call shape with INT args (the only difference
# from s_call.py is the argument type). The fail-closed contract of
# int-arg callers: if callee param typing (P2f H1) makes float-context
# params unbox as floats, callers passing ints must stay correct and
# must not regress. Compared against s_call before/after any H1 change.
def helper(v):
    return v * 1.0000001

def hot(x):
    s = 0.0
    for i in range(200000):
        s += helper(i)
        x = x * 0.9999999
    return s

r = 0.0
for _ in range(6):
    r += hot(2.0)
print("%.6f" % r)