def pick(n):
    match n:
        case 0: return 3
        case 1: return 7
        case 2: return 11
        case 3: return 13
        case 4: return 17
        case 5: return 19
        case 6: return 23
        case 7: return 29
        case _: return 0


acc = 0
for i in range(3000000):
    acc = (acc + pick(i & 7)) % 1000003
print(acc)
