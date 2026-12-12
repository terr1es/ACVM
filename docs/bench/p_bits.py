state = 12345
acc = 0
for i in range(4000000):
    # Masked to 32 bits, because Python's int is unbounded and the Axiom side is a uint32.
    state = ((state << 5) ^ (state >> 3) ^ i) & 0xFFFFFFFF
    acc += state & 0xFF
print(acc)
