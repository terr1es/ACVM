#!/usr/bin/env python3
"""Sort two hundred thousand integers, as b_sort.ax does.

`list.sort` is TimSort in C; `stdlib/timsort.ax` is TimSort in Axiom. Same algorithm on both
sides, so the ratio is about the implementation rather than the method.
"""

COUNT = 200000


def main():
    data = [((i * 2654435761) & 0xFFFFFF) for i in range(COUNT)]
    data.sort()
    check = 0
    for value in data:
        check = (check * 31 + value) & 0xFFFFFFFF
    print(check)


if __name__ == "__main__":
    main()
