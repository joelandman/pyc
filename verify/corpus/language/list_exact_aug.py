def go():
    a = [1.0, 2.0]
    a[0] += 0.5
    a[1] -= 0.25
    try:
        a[3] += 1.0
        missing = "no"
    except IndexError as e:
        missing = type(e).__name__
    wide = [0.0]
    wide[0] += (2**53 + 1) / 3
    return a[0].hex(), a[1].hex(), missing, wide[0].hex()


print(go())
print(go())
print(go())
