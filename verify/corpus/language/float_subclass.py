# A float subclass is not an exact float. The arithmetic has to follow
# the real numeric method, and the stored result keeps the type CPython
# produces. Three calls: the last is native.

class F(float):
    pass

def kern():
    s = 0.0
    x = F(1.25)
    s += x * x
    return (s, type(s).__name__, type(x).__name__)

print(kern())
print(kern())
print(kern())
