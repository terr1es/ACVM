#!/usr/bin/env python3
"""Sort a million integers with `list.sort`, as b_sort.ax sorts them with `sort`.

Both sides call the standard library's native sort, so the ratio is about the library entry
point rather than about a sort either language implements. The algorithms still differ: the
Axiom library probes the input and takes LSD radix here, while `list.sort` is always TimSort.
See the header of b_sort.ax.
"""

COUNT = 1000000


def main():
    data = [((i * 2654435761) & 0xFFFFFF) for i in range(COUNT)]
    data.sort()
    check = 0
    for value in data:
        check = (check * 31 + value) & 0xFFFFFFFF
    print(check)


if __name__ == "__main__":
    main()
