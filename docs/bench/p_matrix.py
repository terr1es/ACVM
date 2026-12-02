#!/usr/bin/env python3
"""Matrix multiply, 120 by 120, the same values and loop order as b_matrix.ax.

The initialiser is the same 32-bit LCG, so both sides start from bit-identical matrices; the
arithmetic is IEEE binary64 on both, so the trace is expected to agree exactly rather than
approximately.
"""

SIZE = 120
COUNT = SIZE * SIZE


def fill(seed):
    data = [0.0] * COUNT
    state = seed
    for i in range(COUNT):
        state = (state * 1103515245 + 12345) & 0x7FFFFFFF
        data[i] = (state % 997) * 0.001
    return data


def multiply(left, right, n):
    product = [0.0] * (n * n)
    for i in range(n):
        for k in range(n):
            factor = left[i * n + k]
            base = i * n
            other = k * n
            for j in range(n):
                product[base + j] += factor * right[other + j]
    return product


def main():
    left = fill(12345)
    right = fill(67890)
    total = 0.0
    for _ in range(3):
        product = multiply(left, right, SIZE)
        for value in product:
            total += value
    print("trace %r" % total)


if __name__ == "__main__":
    main()
