#!/usr/bin/env python3
"""Checks that the interpreter and the JIT cover every opcode, or say why not.

`OpCode` is dispatched twice by hand: `VMStep.cpp` runs it, and `Jit.cpp` lowers
it to machine code (with a separate `effectOf` switch that models its stack
effect for the hand-off analysis). A new opcode the interpreter handles and the
JIT does not is *safe* -- the function is refused or handed back to the
interpreter -- but the cost is silent: a whole function stops compiling and the
only symptom is a benchmark getting slower. `timMergeLo`/`timMergeHi` stayed
refused for weeks because they open with `MEM_COPY` / `COPY_STEP`.

This check fails when an opcode from `include/acvm/IR/Bytecode.h`:

  * has no `case` in `src/VM/VMStep.cpp`, or
  * has no `case` anywhere in `src/VM/Jit.cpp` and is not listed in
    `HANDED_OFF` below with the reason it is not lowered.

Adding an opcode therefore forces a decision: lower it, or write down why it is
handed over. Removing an entry from `HANDED_OFF` when its lowering lands is
enforced too, so the list cannot quietly go stale.

Run: python tools/check_opcodes.py
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BYTECODE = ROOT / "include" / "acvm" / "IR" / "Bytecode.h"
VM_STEP = ROOT / "src" / "VM" / "VMStep.cpp"
JIT = ROOT / "src" / "VM" / "Jit.cpp"

# Opcodes the JIT deliberately does not lower. Each one is either handed over
# before it runs (the hand-off list in compileFunction) or, for ArenaRelease,
# not modelled by `effectOf` at all, so the function is refused or handed over
# at an empty-stack point before it. The reason is required; it is the thing a
# reader wants when a benchmark quietly stops compiling.
HANDED_OFF = {
    "ArenaMark": "modelled by effectOf; listed in the hand-off switch, no lowering",
    "ArenaRelease": "not modelled by effectOf (unknown stack effect): refused or handed over before it",
    "CopyStep": "modelled by effectOf; listed in the hand-off switch, no lowering",
}


def opcode_names():
    text = BYTECODE.read_text(encoding="utf-8")
    match = re.search(r"enum\s+class\s+OpCode[^{]*\{(.*?)\n\};", text, re.S)
    if not match:
        raise SystemExit("could not find `enum class OpCode` in " + str(BYTECODE))
    body = re.sub(r"/\*.*?\*/", "", match.group(1), flags=re.S)
    names = []
    for line in body.splitlines():
        line = line.split("//", 1)[0].strip()
        if not line:
            continue
        for token in line.split(","):
            token = token.strip()
            if re.fullmatch(r"[A-Z][A-Za-z0-9]*", token):
                names.append(token)
    return names


def cases_in(text):
    return set(re.findall(r"case\s+OpCode::(\w+)\s*:", text))


def switch_body(text, switch_marker):
    """Returns the text between `switch_marker` and its matching `}`.

    Scans with comments and string literals skipped, so a brace in a comment
    or a message does not end the switch early. The lowering switch is the one
    in compileFunction that follows `depth = static_cast<std::size_t>(depthAt[ip]);`.
    """
    start = text.find(switch_marker)
    if start < 0:
        raise SystemExit("could not find " + switch_marker + " in Jit.cpp")
    open_brace = text.find("{", start)
    if open_brace < 0:
        raise SystemExit("malformed switch after " + switch_marker)
    depth = 0
    i = open_brace
    length = len(text)
    while i < length:
        c = text[i]
        if c == "/" and i + 1 < length and text[i + 1] == "/":
            newline = text.find("\n", i)
            i = length if newline < 0 else newline + 1
            continue
        if c == "/" and i + 1 < length and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            i = length if end < 0 else end + 2
            continue
        if c in ('"', "'"):
            quote = c
            i += 1
            while i < length and text[i] != quote:
                if text[i] == "\\":
                    i += 1
                i += 1
            i += 1
            continue
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return text[open_brace + 1 : i]
        i += 1
    raise SystemExit("unterminated switch after " + switch_marker)


def lowering_cases(jit_text):
    marker = "depth = static_cast<std::size_t>(depthAt[ip]);"
    anchor = jit_text.find(marker)
    if anchor < 0:
        raise SystemExit("could not find the lowering loop in Jit.cpp")
    return cases_in(switch_body(jit_text[anchor:], "switch (inst.op)"))


def main():
    opcodes = opcode_names()
    vm_text = VM_STEP.read_text(encoding="utf-8")
    jit_text = JIT.read_text(encoding="utf-8")
    vm = cases_in(vm_text)
    lowered = lowering_cases(jit_text)
    any_jit_case = cases_in(jit_text)

    problems = []

    missing_vm = [name for name in opcodes if name not in vm]
    if missing_vm:
        problems.append("VMStep.cpp has no case for: " + ", ".join(missing_vm))

    unlowered = [name for name in opcodes if name not in lowered]
    unknown = [name for name in unlowered if name not in HANDED_OFF]
    if unknown:
        problems.append(
            "Jit.cpp's lowering switch has no case and HANDED_OFF has no reason for: "
            + ", ".join(unknown)
        )

    stale = [name for name in HANDED_OFF if name in lowered]
    if stale:
        problems.append(
            "HANDED_OFF lists opcodes the JIT lowering now handles (remove them): "
            + ", ".join(sorted(stale))
        )

    not_opcodes = [
        name for name in list(vm) + list(any_jit_case) if name not in opcodes
    ]
    if not_opcodes:
        problems.append(
            "cases name opcodes that are not in the enum: "
            + ", ".join(sorted(set(not_opcodes)))
        )

    if problems:
        for problem in problems:
            print("opcode coverage: " + problem, file=sys.stderr)
        return 1

    print(
        "opcode coverage: %d opcodes; VMStep handles %d; JIT lowers %d and hands off %d (%s)"
        % (
            len(opcodes),
            len(vm),
            len([name for name in opcodes if name in lowered]),
            len(HANDED_OFF),
            ", ".join(sorted(HANDED_OFF)),
        )
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
