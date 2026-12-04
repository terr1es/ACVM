#!/usr/bin/env python3
"""Compares Axiom against CPython and C++ on the benchmarks beside this file.

    python docs/bench/compare.py [path/to/acvm] [--build]

`--build` compiles the C++ quicksort and an empty program for its startup baseline. Without
it the C++ columns are omitted rather than filled from a previous run.

Two things this does that a plain `time` does not, both of which changed the
answer when they were added.

**It subtracts process startup.** A run of a 40 ms program is mostly the
process. Both sides are timed on a program that does nothing and the difference
is removed, so the ratio describes the work rather than the loader.

**And it subtracts the program's own imports, per program.** `import "io";` loads a DLL
before `main` runs, and the empty program used as the startup baseline imports nothing -- so
that cost used to be counted as work. It is not small: `io` is about 16 ms and `io` plus `hash`
about 20 ms on this machine, which is most of what `b_double` (24 ms) and `b_hashmap` (40 ms)
were reporting. Each benchmark now gets a baseline generated from its own `import` lines, so the
subtraction is per program. CPython needs no counterpart because none of the `p_*.py` files
imports anything.

**It runs CPython isolated (`-I`).** Without that flag a `sitecustomize` on this
machine imports `platform` and costs 320 ms before the first line of the
program runs -- which made an earlier version of this comparison report Axiom
as 8.8x ahead on quicksort when the honest figure is 1.9x. `-I` also skips the
user site directory, so the numbers describe the interpreter rather than
whatever is installed beside it. CPython's own startup is still counted, since
a program cannot run without it.

**C++ is compiled beside this file, not quoted from elsewhere.** `qs.cpp` is
the same algorithm as `examples/quicksort_max.ax` -- same PRNG, same threshold,
same partition scheme, same recursion order -- and prints the same inversion
counts, which is what makes the two times comparable. `./compare.py --build`
compiles it; without the flag the column is omitted rather than filled from
memory. Numbers from a different machine are not comparable and are not put in
the same table.

Only one size is measured: 50 000 elements. Axiom has no command-line argument
mechanism, so `quicksort_max.ax` is fixed at its tuned size, and a multi-size
table would mean three engines at three sizes measured three different ways.
"""
import os
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent


def best_ms(cmd, runs):
    """Fastest of `runs` wall-clock samples, in milliseconds."""
    fastest = float("inf")
    for _ in range(runs):
        start = time.perf_counter()
        result = subprocess.run(cmd, capture_output=True)
        elapsed = time.perf_counter() - start
        if result.returncode != 0 or b"runtime error" in result.stderr:
            raise SystemExit(f"failed: {' '.join(map(str, cmd))}\n{result.stderr.decode()}")
        fastest = min(fastest, elapsed)
    return fastest * 1000.0


BENCHMARKS = [
    # name, Axiom source, CPython source, kind
    #
    # `micro` is one construct in a loop -- dispatch, or one operator, or one container call.
    # Those answer "how fast is this instruction", which is what a JIT change is judged on, and
    # they all fit in L1 and print after the work.
    #
    # `real` is a whole program doing something a program does: scanning text into a container,
    # sieving, multiplying matrices, backtracking, formatting numbers. They have larger working
    # sets, they allocate, they recurse over shared state, and they exist because the micro set
    # turned out to hide two whole classes of problem -- a function that cannot be compiled end
    # to end, and anything that touches a cache line more than once.
    ("empty", "b_empty.ax", "p_empty.py", "micro"),
    ("arith", "b_arith.ax", "p_arith.py", "micro"),
    ("branch", "b_branch.ax", "p_branch.py", "micro"),
    ("array", "b_array.ax", "p_array.py", "micro"),
    ("strings", "b_strings.ax", "p_strings.py", "micro"),
    ("hashmap", "b_hashmap.ax", "p_hashmap.py", "micro"),
    ("double", "b_double.ax", "p_double.py", "micro"),
    ("calls", "b_calls.ax", "p_calls.py", "micro"),
    ("quicksort", None, "qs.py", "micro"),  # None: use the real example, not a copy
    ("wordcount", "b_wordcount.ax", "p_wordcount.py", "real"),
    ("sieve", "b_sieve.ax", "p_sieve.py", "real"),
    ("matrix", "b_matrix.ax", "p_matrix.py", "real"),
    ("nqueens", "b_nqueens.ax", "p_nqueens.py", "real"),
    ("strbuild", "b_strbuild.ax", "p_strbuild.py", "real"),
]

# `qs.py` prints its own sort time, which is a different number every run -- so this pair can
# never agree on its text even though both sort the same array. The rest are checked, because a
# benchmark whose two sides compute different answers would be timing different work.
NO_OUTPUT_CHECK = {"quicksort"}

KIND_TITLES = {
    "micro": "one construct in a loop",
    "real": "a whole program doing a program's work",
}


def native_startup_ms():
    """Process-creation cost for a native binary.

    Measured from an empty program, not from the benchmark binary: subtracting a binary from
    itself would remove the run rather than the loader. 16 ms on this machine, which is most of
    a 20 ms C++ quicksort -- quoting the raw wall clock would have made C++ look four times
    slower than it is.
    """
    empty = HERE / "_empty.exe"
    if not empty.exists():
        return 0.0
    return best_ms([str(empty)], 21)


def build_cxx() -> bool:
    """Compiles the C++ side. Returns False when there is no compiler to compile with."""
    compiler = os.environ.get("CXX", "clang++")
    sources = [("qs.exe", "-O2"), ("qs0.exe", "-O0")]
    try:
        for output, level in sources:
            result = subprocess.run(
                [compiler, level, "-std=c++20", str(HERE / "qs.cpp"), "-o", str(HERE / output)],
                capture_output=True)
            if result.returncode != 0:
                print(f"could not build {output}: {result.stderr.decode()[:200]}")
                return False
        (HERE / "_empty.cpp").write_text("int main(){return 0;}\n")
        result = subprocess.run(
            [compiler, "-O2", "-std=c++20", str(HERE / "_empty.cpp"),
             "-o", str(HERE / "_empty.exe")],
            capture_output=True)
        if result.returncode != 0:
            print("could not build the startup baseline")
            return False
    except FileNotFoundError:
        print(f"no C++ compiler named {compiler!r} (set CXX to change that)")
        return False
    return True


def same_output(left, right):
    """Whether two runs agree on the answer, allowing for a different float rendering.

    `b_double` prints `9.99997e+11` and `p_double.py` prints `999997000000.0`: the same binary64
    value in two formats, because the two languages render a float differently. Comparing the
    text would reject that pair, so a single number is compared by value -- exactly, not within
    a tolerance, since the point of that benchmark is that the formats agree bit for bit.
    """
    if left == right:
        return True
    try:
        return float(left.decode().strip()) == float(right.decode().strip())
    except (ValueError, UnicodeDecodeError):
        return False


def import_baseline(acvm, source, runs, directory):
    """Startup time for a program with `source`'s imports and an empty body.

    Returns the plain startup figure when the file imports nothing, which is most of them.
    """
    text = Path(source).read_text(encoding="utf-8")
    imports = [line for line in text.splitlines() if line.strip().startswith("function import")]
    if not imports:
        return None
    scratch = directory / ("_base_" + Path(source).stem + ".ax")
    scratch.write_text("\n".join(imports) + "\nfunction main():void { eof: pass; }\n",
                       encoding="utf-8")
    try:
        return best_ms([acvm, "run", str(scratch)], runs)
    finally:
        scratch.unlink()


def main() -> int:
    arguments = [a for a in sys.argv[1:] if not a.startswith("--")]
    if "--build" in sys.argv[1:]:
        if not build_cxx():
            print("continuing without the C++ columns\n")
    acvm = arguments[0] if arguments else "acvm"
    python = [sys.executable, "-I"]
    runs = 11

    example = HERE.parent.parent / "examples" / "quicksort_max.ax"

    # C++ is optional: it needs a compiler, and a comparison that silently quotes a number
    # from somewhere else is worse than one that omits the column.
    cxx = {}
    if (HERE / "qs.exe").exists():
        cxx["-O2"] = [str(HERE / "qs.exe")]
    if (HERE / "qs0.exe").exists():
        cxx["-O0"] = [str(HERE / "qs0.exe")]

    # Startup baselines: a program that does nothing, on both sides.
    (HERE / "_tiny.ax").write_text('function main():void { print(1); eof: pass; }\n')
    (HERE / "_tiny.py").write_text("print(1)\n")
    axiom_base = best_ms([acvm, "run", str(HERE / "_tiny.ax")], runs)
    python_base = best_ms(python + [str(HERE / "_tiny.py")], runs)
    native_base = native_startup_ms() if cxx else 0.0
    print(f"startup: Axiom {axiom_base:.1f} ms (compile included), "
          f"CPython {python_base:.1f} ms\n")

    # `-O4` deletes safe points and assertions. That is not flow-preserving in general -- a
    # program with `process`es cannot use it -- so the answer is compared against `-O2`'s and a
    # disagreement is reported rather than tabulated. A timing of the wrong answer is worse
    # than no timing.
    def measure(source, base):
        #  Three compiled columns, not two, because there are three compilation tiers to
        #  compare and a tier that is not in the table is a tier nobody measures. `--jit` and
        #  `--jit-c1` are the same tier spelled two ways; c2 is the aggressive one.
        #
        #  The c2 timing is also compared against c1's answer rather than against `-O2`'s:
        #  `-O2` and `-O4` are optimization levels of the *front end* and may legitimately print
        #  different things (`-O4` deletes safe points), while c1 and c2 are two ways of
        #  compiling the same bytecode and must print the same thing. Conflating those two
        #  checks is how a tier change gets reported as a front-end difference.
        o2 = max(best_ms([acvm, "run", source, "-O2", "--jit"], runs) - base, 0.001)
        c2 = max(best_ms([acvm, "run", source, "-O2", "--jit-c2"], runs) - base, 0.001)
        o4 = max(best_ms([acvm, "run", source, "-O4", "--jit"], runs) - base, 0.001)
        interp = max(best_ms([acvm, "run", source], runs) - base, 0.001)
        left = subprocess.run([acvm, "run", source, "-O2", "--jit"], capture_output=True)
        aggressive = subprocess.run([acvm, "run", source, "-O2", "--jit-c2"],
                                    capture_output=True)
        right = subprocess.run([acvm, "run", source, "-O4", "--jit"], capture_output=True)
        agree = right.returncode == 0 and left.stdout == right.stdout
        tiers_agree = aggressive.returncode == 0 and left.stdout == aggressive.stdout
        return interp, o2, c2, o4, agree, tiers_agree, left.stdout

    jit_table = "--jit-table" in sys.argv[1:]
    rows = []
    for name, axiom_file, py_file, kind in BENCHMARKS:
        source = str(example) if axiom_file is None else str(HERE / axiom_file)
        # The program's own imports are not work; see the note at the top.
        own_base = import_baseline(acvm, source, runs, HERE)
        base = axiom_base if own_base is None else max(own_base, axiom_base)
        interp, o2, c2, o4, agree, tiers_agree, produced = measure(source, base)
        if not tiers_agree:
            raise SystemExit(
                f"{name}: c1 and c2 print different output. The tiers are two ways of compiling "
                f"the same bytecode, so a disagreement is a bug in c2 and its timing is not "
                f"worth recording.")
        cpy = max(best_ms(python + [str(HERE / py_file)], runs) - python_base, 0.001)
        # A benchmark whose two sides disagree is worse than useless: it would time different
        # work on each side and call the difference a result. Checked rather than assumed,
        # because every one of these pairs was written by hand.
        other = subprocess.run(python + [str(HERE / py_file)], capture_output=True)
        if name not in NO_OUTPUT_CHECK and not same_output(produced, other.stdout):
            raise SystemExit(
                f"{name}: the Axiom and CPython versions print different output, so their "
                f"times are not comparable.\n"
                f"  Axiom:   {produced[:120]!r}\n"
                f"  CPython: {other.stdout[:120]!r}")
        rows.append((name, kind, interp, o2, c2, o4, cpy, agree))

    def emit(group):
        if jit_table:
            header = (f"{'benchmark':12}{'-O2 c1':>11}{'-O2 c2':>11}{'-O4 c1':>11}"
                      f"{'CPython':>11}{'  c1 vs CPython':>17}{'  c2 vs CPython':>17}"
                      f"{'  c2/c1':>9}")
        else:
            header = (f"{'benchmark':12}{'interp':>10}{'-O2 c1':>11}{'-O2 c2':>11}{'-O4 c1':>11}"
                      f"{'CPython':>10}{'  c1 vs CPython':>17}{'  c2 vs CPython':>17}"
                      f"{'  c2/c1':>9}")
            if cxx:
                header += "".join(f"{'C++ ' + k:>11}" for k in cxx)
        print(header)
        print("-" * len(header))
        for name, kind, interp, o2, c2, o4, cpy, agree in rows:
            if kind != group:
                continue
            ratio1 = cpy / o2
            ratio2 = cpy / c2
            tier = o2 / c2
            if not agree:
                row = f"{name:12}  -O4 and -O2 disagree -- the answer differs, not timed"
                print(row)
                continue
            if jit_table:
                row = (f"{name:12}{o2:>10.1f}ms{c2:>10.1f}ms{o4:>10.1f}ms{cpy:>10.1f}ms"
                       f"{ratio1:>16.2f}x{ratio2:>16.2f}x{tier:>8.2f}x")
            else:
                row = (f"{name:12}{interp:>9.1f}ms{o2:>10.1f}ms{c2:>10.1f}ms{o4:>10.1f}ms"
                       f"{cpy:>9.1f}ms{ratio1:>16.2f}x{ratio2:>16.2f}x{tier:>8.2f}x")
                if cxx:
                    for label, command in cxx.items():
                        if name != "quicksort":
                            row += f"{'-':>11}"
                        else:
                            row += f"{max(best_ms(command, runs) - native_base, 0.001):>10.1f}ms"
            print(row)
        print()

    for group in ("micro", "real"):
        print(KIND_TITLES[group])
        print()
        emit(group)

    (HERE / "_tiny.ax").unlink()
    (HERE / "_tiny.py").unlink()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
