#!/usr/bin/env python3
"""Checks that the JIT still generates the same machine code.

`--jit-fingerprint` compiles every reachable function, replaces each embedded absolute
address with a stable id (order of first appearance) and hashes the final bytes. The
golden file records those hashes for a corpus of benchmarks, examples and language
checks at both tiers (`--jit` and `--jit-c2`).

Why this exists: `compileFunction` in `src/VM/Jit.cpp` is one function of about 3,900
lines. Splitting it -- or moving a pass -- must not change a single emitted instruction,
and the behavioural tests cannot prove that: they only prove two programs agree on their
inputs. This check can. Any change to an instruction, a register, a branch offset, an
operand or a constant changes the hash; ASLR and helper addresses do not, because the
absolute-address immediates are normalised away.

An intentional codegen change shows up here as a diff. Accept it with

    python tools/check_jit_fingerprints.py --update

and review the changed lines in the commit.

The golden assumes the default contiguous VM memory (a machine where the reservation
fails and the paged fallback is used generates different code and will not match) and
the Win64 target -- the only target the JIT runs on.

Run: python tools/check_jit_fingerprints.py [<acvm>] [--update]
"""

import difflib
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GOLDEN = ROOT / "tests" / "jit_fingerprints.golden"

# Benchmarks carry the loop shapes the JIT was tuned on; the language checks carry the
# opcodes and traps they do not reach; the examples carry whole programs with recursion,
# structs and calls. Each is compiled only -- the program never runs in this mode.
PROGRAMS = [
    "docs/bench/b_arith.ax",
    "docs/bench/b_array.ax",
    "docs/bench/b_bits.ax",
    "docs/bench/b_branch.ax",
    "docs/bench/b_calls.ax",
    "docs/bench/b_double.ax",
    "docs/bench/b_empty.ax",
    "docs/bench/b_funcs.ax",
    "docs/bench/b_hashmap.ax",
    "docs/bench/b_matrix.ax",
    "docs/bench/b_nqueens.ax",
    "docs/bench/b_objects.ax",
    "docs/bench/b_sieve.ax",
    "docs/bench/b_sort.ax",
    "docs/bench/b_strbuild.ax",
    "docs/bench/b_strings.ax",
    "docs/bench/b_switch.ax",
    "docs/bench/b_vecgrow.ax",
    "docs/bench/b_wordcount.ax",
    "examples/algorithm.ax",
    "examples/quicksort_max.ax",
    "examples/shapes.ax",
    "examples/tour.ax",
    "tests/address_assign_check.ax",
    "tests/compare_branch_check.ax",
    "tests/func_check.ax",
    "tests/generic_struct_check.ax",
    "tests/generic_variant_check.ax",
    "tests/generics_check.ax",
    "tests/global_index_check.ax",
    "tests/int128_check.ax",
    "tests/methods_check.ax",
    "tests/scalar_fastpath_check.ax",
    "tests/string_append_check.ax",
    "tests/testcases_check.ax",
    "tests/union_check.ax",
]

TIERS = [
    ("c1", "--jit"),
    ("c2", "--jit-c2"),
]


def collect(acvm):
    actual = {}
    for tier, flag in TIERS:
        for program in PROGRAMS:
            completed = subprocess.run(
                [str(acvm), "run", program, "-O2", flag, "--jit-fingerprint"],
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            if completed.returncode != 0:
                raise SystemExit(
                    "acvm --jit-fingerprint failed for %s (%s):\n%s"
                    % (program, tier, completed.stderr)
                )
            lines = [
                line
                for line in completed.stderr.splitlines()
                if line.startswith("jit-fingerprint ")
            ]
            if not lines:
                raise SystemExit(
                    "no fingerprint lines for %s (%s):\n%s"
                    % (program, tier, completed.stderr)
                )
            actual[(tier, program)] = lines
    return actual


def format_golden(actual):
    out = [
        "# Machine-code fingerprints of the JIT lowering; see tools/check_jit_fingerprints.py.",
        "# Regenerate after an intentional codegen change with:",
        "#     python tools/check_jit_fingerprints.py --update",
        "# Format: <tier> <program> :: <the exact jit-fingerprint line>",
    ]
    for tier, _ in TIERS:
        for program in PROGRAMS:
            for line in actual[(tier, program)]:
                out.append("%s %s :: %s" % (tier, program, line))
    return "\n".join(out) + "\n"


def parse_golden(text):
    expected = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        head, sep, body = line.partition(" :: ")
        if not sep:
            raise SystemExit("malformed golden line: " + raw)
        tier, _, program = head.partition(" ")
        expected.setdefault((tier, program), []).append(body)
    return expected


def main():
    args = [arg for arg in sys.argv[1:] if arg != "--update"]
    update = "--update" in sys.argv[1:]
    acvm = Path(args[0]) if args else ROOT / "build" / "bin" / "acvm.exe"
    if not acvm.exists():
        raise SystemExit("acvm not found: " + str(acvm))

    actual = collect(acvm)
    if update:
        GOLDEN.write_text(format_golden(actual), encoding="utf-8")
        total = sum(len(lines) for lines in actual.values())
        print("wrote %s (%d rows)" % (GOLDEN.relative_to(ROOT), total))
        return 0

    if not GOLDEN.exists():
        raise SystemExit("missing golden file; run with --update first")
    expected = parse_golden(GOLDEN.read_text(encoding="utf-8"))

    problems = 0
    for tier, _ in TIERS:
        for program in PROGRAMS:
            key = (tier, program)
            want = expected.get(key, [])
            got = actual.get(key, [])
            if want == got:
                continue
            problems += 1
            diff = difflib.unified_diff(
                want, got, fromfile="golden " + tier + " " + program, tofile="actual", lineterm=""
            )
            print("\n".join(diff))

    extra = sorted(set(expected) - set(actual))
    for key in extra:
        print("golden has a row for an unknown program/tier: %s %s" % key)
        problems += 1

    if problems:
        print(
            "jit fingerprints: %d program(s) changed; if the codegen change is intended, "
            "rerun with --update" % problems,
            file=sys.stderr,
        )
        return 1
    rows = sum(len(lines) for lines in actual.values())
    print(
        "jit fingerprints: %d rows across %d programs x %d tiers match"
        % (rows, len(PROGRAMS), len(TIERS))
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
