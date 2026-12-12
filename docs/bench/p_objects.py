#!/usr/bin/env python3
"""Two hundred thousand three-field objects, as b_objects.ax does."""


class Point:
    __slots__ = ("x", "y", "z")


COUNT = 200000
ROUNDS = 10


def main():
    points = []
    for i in range(COUNT):
        p = Point()
        p.x = i
        p.y = i * 2
        p.z = i % 7
        points.append(p)

    total = 0
    for _ in range(ROUNDS):
        for p in points:
            p.x = p.x + p.z
            total += p.x + p.y
    print(total)


if __name__ == "__main__":
    main()
