# P2 shape 7 (control): the fused i64 sum — the shape that wins today.
def f(n):
    return sum(i for i in range(n))

print(f(20000000))