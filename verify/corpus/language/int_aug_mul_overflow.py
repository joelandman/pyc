# i starts at 0 and only grows by int-closed adds. The product does not fit
# in i64. The first two calls run in the adaptive warmup; the third is the
# first native call. All three results are printed.

def kern():
    s = 0
    i = 0
    n = 0
    while n < 40:
        i += i + 1
        n += 1
    s += i * i
    return s

print(kern())
print(kern())
print(kern())
