# Float accumulator of a literal add. Three calls: the last is native.

def kern():
    s = 0.0
    i = 0
    while i < 20:
        s += 0.1
        i += 1
    return s

print(kern())
print(kern())
print(kern())
