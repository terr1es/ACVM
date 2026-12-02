#!/usr/bin/env python3
"""Format two hundred thousand integers and sum their digits, as b_strbuild.ax does."""

COUNT = 200000


def main():
    digits = 0
    for i in range(COUNT):
        text = str(i)
        for character in text:
            digits += ord(character) - 48
    print("digits %d" % digits)


if __name__ == "__main__":
    main()
