# A name that later holds a non-float must come back as that object.
# Three calls: the last is native.

def kern(flag):
    s = 0.0
    s += 1.5
    if flag:
        s = "no"
    return s

print(kern(False))
print(kern(False))
print(kern(True))
print(kern(False))
