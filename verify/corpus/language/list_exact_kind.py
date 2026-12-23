class Box(list):
    def __init__(self, items, log):
        super().__init__(items)
        self.log = log

    def __getitem__(self, i):
        self.log.append("get")
        return list.__getitem__(self, i)

    def __setitem__(self, i, value):
        self.log.append("set")
        list.__setitem__(self, i, value)


class Key:
    def __index__(self):
        return 1


class Gone:
    def __init__(self, log):
        self.log = log

    def __del__(self):
        self.log.append("del")


def go():
    log = []
    box = Box([2.0], log)

    def base():
        log.append("base")
        return box

    def key():
        log.append("key")
        return 0

    def rhs():
        log.append("rhs")
        return 0.25

    base()[key()] -= rhs()
    aug = (tuple(log), box[0].hex())

    a = [10, 20, 30]
    a[1:3] = [7]
    sl = (tuple(a), a[Key()])
    d = {"k": "v"}
    d["k"] = "w"
    dead = []
    holder = [Gone(dead)]
    holder[0] = "x"
    return aug, sl, d["k"], tuple(dead)


print(go())
print(go())
print(go())
