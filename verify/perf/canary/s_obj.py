# P2 shape 4: loop var read as object. i is appended to a list each
# iteration, so it must be boxed (IntLoadBoxed) on the read path.
def hot(x):
    s = 0.0
    keep = []
    for i in range(200000):
        keep.append(i)
        s += x * 1.0000001
        x = x * 0.9999999
    return s + len(keep)

r = 0.0
for _ in range(6):
    r += hot(2.0)
print("%.6f" % r)