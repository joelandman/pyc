# Fitting nested product, called three times so the last call is native.
# The sum of i*j for i,j in 0..n-1 fits in i64 for this n.

def kern(n):
    s = 0
    i = 0
    while i < n:
        j = 0
        while j < n:
            s += i * j
            j += 1
        i += 1
    return s

print(kern(30))
print(kern(30))
print(kern(30))
