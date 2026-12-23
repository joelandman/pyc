def solve(n):
    limit = (1 << n) - 1

    def rec(row, cols, ld, rd):
        if row == n:
            return 1
        avail = ~(cols | ld | rd) & limit
        total = 0
        while avail:
            bit = avail & -avail
            avail -= bit
            total += rec(row + 1, cols | bit,
                         (ld | bit) << 1, (rd | bit) >> 1)
        return total

    return rec(0, 0, 0, 0)


def go():
    return solve(4), solve(8)


print(go())
print(go())
print(go())
