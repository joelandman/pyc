# base, key, getitem, rhs, setitem. A missing index does not run the rhs.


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


def once():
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
    got = tuple(log)
    return got, box[0].hex()


def missing():
    log = []
    box = Box([2.0], log)

    def rhs():
        log.append("rhs")
        return 0.25

    try:
        box[3] -= rhs()
        return "no"
    except IndexError as e:
        return tuple(log), type(e).__name__


class Refuse(list):
    def __setitem__(self, i, value):
        self.log.append("set")
        raise RuntimeError("no")


class F(float):
    def __isub__(self, other):
        return "isub"


def refused():
    log = []
    item = F(1.0)
    box = Refuse([item])
    box.log = log
    try:
        box[0] -= 0.5
        return "no"
    except RuntimeError as e:
        return tuple(log), str(e), box[0] is item


print(once())
print(missing())
print(refused())
print(once())
print(missing())
print(refused())
print(once())
print(missing())
print(refused())
