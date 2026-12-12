def add_one(x): return x + 1
def twice(x): return x * 2
def square(x): return x * x
def negate(x): return 0 - x


def apply(f, count):
    acc = 0
    for i in range(count):
        acc += f(i & 255)
    return acc


COUNT = 1000000
total = 0
total += apply(add_one, COUNT)
total += apply(twice, COUNT)
total += apply(square, COUNT)
total += apply(negate, COUNT)
print(total)
