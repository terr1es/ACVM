#!/usr/bin/env python3
"""Word frequency over the same fixed text as b_wordcount.ax.

Same algorithm, same key: FNV-1a over the word's bytes, taken from the UTF-8 encoding since
that is what the Axiom side hashes -- one byte per character for this text, so the two agree.
"""

TEXT = (
    "the quick brown fox jumps over the lazy dog and then the dog jumps back over the fox "
    "while the quick brown fox keeps running through the lazy afternoon sun and the dog sleeps "
    "under the old brown fence near the river where the quick fox once stopped to drink from "
    "the cold water before the sun went down over the lazy hills and the brown dog barked at "
    "the fox that ran through the tall grass past the old fence and down to the river where the "
    "water ran cold and clear under the wide sky of that long lazy afternoon"
)


def fnv_at(data, start, end):
    value = 2166136261
    for index in range(start, end):
        value = ((value ^ data[index]) * 16777619) & 0xFFFFFFFF
    return value & 0x7FFFFFFF


def count_words(data, length, counts):
    words = 0
    start = -1
    for i in range(length + 1):
        boundary = i == length or data[i] == 0x20
        if not boundary and start < 0:
            start = i
        elif boundary and start >= 0:
            key = fnv_at(data, start, i)
            counts[key] = counts.get(key, 0) + 1
            words += 1
            start = -1
    return words


def main():
    data = TEXT.encode("utf-8")
    length = len(data)
    counts = {}
    words = 0
    for _ in range(400):
        words += count_words(data, length, counts)
    print("words %d distinct %d" % (words, len(counts)))


if __name__ == "__main__":
    main()
