# A raise inside an int loop must show the stores so far on the traceback
# frame. Three calls: the last is native.

import sys

def kern():
    s = 0
    i = 0
    try:
        while i < 5:
            s += i * i
            if i == 3:
                raise RuntimeError("boom")
            i += 1
    except RuntimeError:
        loc = sys.exception().__traceback__.tb_frame.f_locals
        return (loc["i"], loc["s"])

print(kern())
print(kern())
print(kern())
