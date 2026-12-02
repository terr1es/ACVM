#!/usr/bin/env python3
"""N-Queens, eleven columns, four passes -- the same backtracking as b_nqueens.ax."""

WIDTH = 11
ROUNDS = 4
columns = [0] * 16


def safe(row, column):
    for i in range(row):
        placed = columns[i]
        if placed == column:
            return False
        gap = row - i
        if placed - column == gap or column - placed == gap:
            return False
    return True


def place(row, width):
    if row == width:
        return 1
    total = 0
    for column in range(width):
        if safe(row, column):
            columns[row] = column
            total += place(row + 1, width)
    return total


def main():
    solutions = 0
    for _ in range(ROUNDS):
        solutions += place(0, WIDTH)
    print("solutions %d" % solutions)


if __name__ == "__main__":
    main()
