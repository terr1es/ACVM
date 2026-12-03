#!/usr/bin/env python3
"""Checks the `->eof` annotation on allocation sites.

    python tools/check_eof_annotations.py [--report] [paths...]

A function's `eof` block is where a cleanup is supposed to end up -- it is the only exit, so a
`free` there runs on every return path. That is a long distance from the `alloc` it pairs with:
in `stdlib/algorithm.ax` the two are 904 lines apart, and reading either one tells you nothing
about the other.

So an allocation that is released by the function's exit is marked at the allocation:

    ptr int scratch = alloc(count * sizeof(int)) as ptr int;   // ->eof

The mark is a comment. Nothing parses it, nothing depends on it, and removing every mark
changes no behaviour. What it buys is that a reader at the allocation knows where to look.

**What Tier 1 enforces.** A mark has to be true: the function must release that variable from
its `eof` block. A mark whose variable is never released, or released somewhere else, is a lie
-- and a lying comment is worse than none, because it stops the next reader from checking.

That rule is why some `free` calls move: a release sitting on the last line of the body, one
line above `eof: pass;`, runs today but leaks the moment somebody adds a `return` above it.
Moving it into the block is what makes the mark true rather than merely accurate for now.

**What Tier 2 reports.** Every `alloc` in the given paths and how it is released: from `eof`, at
the end of the body, immediately (a temporary), or not at all. It does not fail. The point is
the shape of the problem -- how many long-distance pairs there are -- which is the question that
decides whether a `defer` statement would be worth having.
"""

from __future__ import annotations

import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

MARK = "->eof"

#  `free(x)`, `hashIntDestroy(h)`, `setIntFree(#s)` -- every release the library uses. The
#  common shape is a call whose name ends in these, taking the variable somewhere inside.
RELEASE_NAMES = (
    "free", "Free", "destroy", "Destroy", "release", "Release",
    "destro",  # defensive: a truncated spelling would otherwise pass silently
)

#  `function import (return:(io));` is a module declaration, not a definition -- and it looks
#  enough like one that matching it makes the brace search swallow the next real function whole,
#  which silently loses every allocation inside it.
#  `private` sits between `function` and the name -- `function private dNew(...)` -- not in
#  front of the keyword.
FUNC_RE = re.compile(
    r"^\s*function\s+(?:private\s+)?(?!import\b)([A-Za-z_][A-Za-z0-9_]*)"
    r"\s*(?:<[^>]*>)?\s*\(")
#  The identifier immediately before `=`, wherever it sits: a plain local
#  (`ptr int scratch = alloc`), a struct field (`out->data = alloc`) or an indexed element.
#  That is the name a release has to mention, so `out->data` records `data`.
ALLOC_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)\s*=\s*alloc\s*\(")
EOF_RE = re.compile(r"^\s*eof\s*:")


@dataclass
class Allocation:
    name: str
    line: int            # 1-based
    marked: bool
    release: str = "none"   # "eof" | "body-end" | "inline" | "none"
    release_line: int = 0


@dataclass
class Function:
    name: str
    start: int
    body_end: int
    eof_start: int = 0      # line of the `eof:` label, 0 when absent
    allocations: list[Allocation] = field(default_factory=list)


def strip_line_comment(line: str) -> str:
    """Drops a `//` comment, respecting string literals."""
    out = []
    in_string = False
    i = 0
    while i < len(line):
        c = line[i]
        if c == '"' and (i == 0 or line[i - 1] != "\\"):
            in_string = not in_string
        if not in_string and c == "/" and i + 1 < len(line) and line[i + 1] == "/":
            break
        out.append(c)
        i += 1
    return "".join(out)


def releases(code: str, name: str) -> bool:
    """True when `code` releases `name`."""
    for match in re.finditer(r"([A-Za-z_][A-Za-z0-9_]*)\s*\(", code):
        callee = match.group(1)
        if not any(callee.endswith(suffix) for suffix in RELEASE_NAMES):
            continue
        #  The argument list, up to the matching paren.
        depth = 1
        i = match.end()
        while i < len(code) and depth > 0:
            if code[i] == "(":
                depth += 1
            elif code[i] == ")":
                depth -= 1
            i += 1
        arguments = code[match.end():i - 1]
        if re.search(r"\b" + re.escape(name) + r"\b", arguments):
            return True
    return False


def scan(path: Path) -> list[Function]:
    """Every function in `path`, with the allocations inside it.

    One pass over the lines with a running brace depth, rather than a brace search per
    declaration: a declaration that has no body (`function import (return:(io));`) must not be
    able to reach forward and claim the next function's braces, and a per-declaration search
    cannot tell the difference without this same global depth.
    """
    lines = path.read_text(encoding="utf-8").splitlines()
    functions: list[Function] = []

    depth = 0
    current: Function | None = None
    pending: str | None = None      # a top-level `function` seen at depth 0, body not open yet

    for number, raw in enumerate(lines, 1):
        code = strip_line_comment(raw)

        match = FUNC_RE.match(code)
        if match is not None and depth == 0:
            pending = match.group(1)

        for c in code:
            if c == "{":
                depth += 1
                if depth == 1 and pending is not None:
                    current = Function(pending, number, number)
                    pending = None
            elif c == "}":
                depth -= 1
                if depth == 0 and current is not None:
                    current.body_end = number
                    functions.append(current)
                    current = None
        if depth < 0:
            depth = 0
            pending = None

        if current is not None:
            if current.eof_start == 0 and EOF_RE.match(code):
                current.eof_start = number
            found = ALLOC_RE.search(code)
            if found is not None:
                current.allocations.append(
                    Allocation(found.group(1), number, MARK in raw))

    for function in functions:
        for allocation in function.allocations:
            for number in range(allocation.line, function.body_end + 1):
                code = strip_line_comment(lines[number - 1])
                if not releases(code, allocation.name):
                    continue
                allocation.release_line = number
                if function.eof_start and number >= function.eof_start:
                    allocation.release = "eof"
                    break
                #  "body-end" means nothing but blank lines and the `eof` label follow, so the
                #  release runs on the fall-through path and only on that path.
                stop = function.eof_start - 1 if function.eof_start else function.body_end
                trailing = [strip_line_comment(k) for k in lines[number:stop]]
                allocation.release = (
                    "body-end" if all(not t.strip() for t in trailing) else "inline")
                break

    return functions


def display(path: Path, root: Path) -> str:
    """A path relative to the repository when it is inside it, else as given."""
    try:
        return str(path.resolve().relative_to(root))
    except ValueError:
        return str(path)


def main() -> int:
    arguments = [a for a in sys.argv[1:] if not a.startswith("--")]
    report = "--report" in sys.argv[1:]
    root = Path(__file__).resolve().parent.parent
    targets = [Path(a) for a in arguments] or [root / "stdlib", root / "extralib"]

    files: list[Path] = []
    for target in targets:
        if target.is_dir():
            files.extend(sorted(target.rglob("*.ax")))
        elif target.exists():
            files.append(target)

    problems: list[str] = []
    counts = {"eof": 0, "body-end": 0, "inline": 0, "none": 0}
    marked = 0
    long_distance: list[tuple[Path, Allocation]] = []

    for path in files:
        for function in scan(path):
            for allocation in function.allocations:
                counts[allocation.release] += 1
                if allocation.marked:
                    marked += 1
                    if allocation.release != "eof":
                        where = {"body-end": "at the end of the body, not in `eof`",
                                 "inline": "immediately, before the exit",
                                 "none": "nowhere"}[allocation.release]
                        problems.append(
                            f"{display(path, root)}:{allocation.line}: "
                            f"'{allocation.name}' is marked ->eof but is released {where}")
                if allocation.release in ("eof", "body-end"):
                    span = function.eof_start - allocation.line if function.eof_start else 0
                    if span > 40:
                        long_distance.append((path, allocation))

    if report:
        print(f"allocations: {sum(counts.values())}")
        for key in ("eof", "body-end", "inline", "none"):
            print(f"  released from {key:9}: {counts[key]}")
        print(f"  marked ->eof    : {marked}")
        print()
        if long_distance:
            print("long distance (reply at the exit, allocation >40 lines above):")
            for path, allocation in sorted(long_distance, key=lambda p: p[1].line):
                print(f"  {display(path, root)}:{allocation.line} "
                      f"'{allocation.name}' -> {allocation.release}")
            print()

    for problem in problems:
        print(f"error: {problem}", file=sys.stderr)
    if problems:
        print(f"\n{len(problems)} annotation(s) do not hold.", file=sys.stderr)
        return 1

    if not report:
        print(f"ok: {marked} ->eof annotation(s) verified across {len(files)} file(s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
