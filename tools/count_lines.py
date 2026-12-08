#!/usr/bin/env python3
"""Print the "Implementation size" table from README.md, computed from the tree.

The table used to be maintained by hand, and it drifted: by the time it was
checked, `src/` was 156 lines ahead of what it claimed and `tests/` was 673
behind. A number a reader can check in one command is worth more than a number
that was right once.

Run: python tools/count_lines.py           print the table
     python tools/count_lines.py --check   exit 1 if README does not match
"""

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# (label, directories, extensions, language column)
LAYERS = [
    ("Compiler and VM", ["src", "include"], [".cpp", ".h"], "C++"),
    ("Standard library", ["stdlib"], [".ax"], "Axiom"),
    ("Standard library", ["stdlib"], [".c", ".h"], "C"),
    ("Extra modules", ["extralib"], [".ax"], "Axiom"),
    ("Extra modules", ["extralib"], [".c", ".h"], "C"),
    ("Tests", ["tests"], [".ax"], "Axiom"),
    ("Tests", ["tests"], [".cpp", ".h"], "C++"),
    ("Examples", ["examples"], [".ax"], "Axiom"),
    ("Tooling", ["tools"], [".py"], "Python"),
    ("Tooling", ["tests"], [".py"], "Python"),
]


def count(directories, extensions):
    total = 0
    for directory in directories:
        for path in (ROOT / directory).rglob("*"):
            if path.is_file() and path.suffix in extensions:
                # `wc -l` semantics: count newlines, so a file without a final
                # newline counts one fewer line than it has lines of text.
                with path.open("rb") as handle:
                    total += handle.read().count(b"\n")
    return total


def main():
    rows = {}
    for label, directories, extensions, language in LAYERS:
        key = (label, language)
        rows[key] = rows.get(key, 0) + count(directories, extensions)

    axiom = sum(n for (_, language), n in rows.items() if language == "Axiom")
    native = sum(n for (_, language), n in rows.items() if language in ("C", "C++"))
    tooling = rows.get(("Tooling", "Python"), 0)

    def spread(label):
        parts = [f"{rows[(label, lang)]:,} {lang}"
                 for lang in ("Axiom", "C", "C++") if (label, lang) in rows]
        return ", ".join(parts)

    lines = [
        "| Layer | Lines |",
        "|---|---:|",
        f"| Compiler and VM (`src/`, `include/`) | {spread('Compiler and VM')} |",
        f"| Standard library (`stdlib/`) | {spread('Standard library')} |",
        f"| Extra modules (`extralib/`) | {spread('Extra modules')} |",
        f"| Tests (`tests/`) | {spread('Tests')} |",
        f"| Examples (`examples/`) | {spread('Examples')} |",
        f"| Tooling and editor support | {tooling:,} Python |",
        f"| **Axiom total** | **{axiom:,}** |",
        f"| **C/C++ total** | **{native:,}** |",
    ]
    text = "\n".join(lines)
    print(text)

    if "--check" not in sys.argv:
        return 0

    readme = (ROOT / "README.md").read_text(encoding="utf-8")
    missing = [line for line in lines if line not in readme]
    if missing:
        print("\nREADME.md does not contain these rows:", file=sys.stderr)
        for line in missing:
            print(f"  {line}", file=sys.stderr)
        return 1
    print("\nREADME.md matches.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
