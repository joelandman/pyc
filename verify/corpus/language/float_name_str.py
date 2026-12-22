# The same name addition concatenates strings when the values are
# strings. Three calls: the last two are native, and the last is strings.

def kern(strings):
    if strings:
        a, b = "ab", "cd"
    else:
        a, b = 1.5, 2.5
    s = a + b
    return (s, type(s).__name__)


print(kern(False))
print(kern(False))
print(kern(False))
print(kern(True))
