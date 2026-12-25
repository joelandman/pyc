# P2 shape 2: int accumulator loop (IntAddOvf machinery / overflow deopt path).
def hot(x):
    s = 0
    for i in range(2000000):
        s += i
    return s

r = 0
for _ in range(6):
    r += hot(2)
print(r)