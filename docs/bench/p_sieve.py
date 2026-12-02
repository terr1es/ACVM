#!/usr/bin/env python3
"""Sieve of Eratosthenes, the same two million limit as b_sieve.ax."""

LIMIT = 2000000


def main():
    composite = bytearray(LIMIT + 1)
    primes = 0
    for i in range(2, LIMIT + 1):
        if not composite[i]:
            primes += 1
            for j in range(i + i, LIMIT + 1, i):
                composite[j] = 1
    print("primes %d" % primes)


if __name__ == "__main__":
    main()
