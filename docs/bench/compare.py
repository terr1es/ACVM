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
import math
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


def best_interleaved(cmd, base_cmd, runs):
    """`(work, total, base)` in milliseconds, with the baseline sampled *beside* the run.

    This exists because measuring the startup baseline once, at the top of the script, made
    several rows wrong by an order of magnitude. The baseline is not a constant: on this
    machine the fastest of eleven runs of a print-one-character program is anywhere from 20 ms
    to 31 ms depending on what else is running, and the harness used to take that single number
    and subtract it from every benchmark for the rest of the session.

    `b_array` is where it showed. Its compiled run is 30 ms total against a 20 ms baseline, so
    about 10 ms of work -- but the baseline had been measured at 31 ms during a busy moment, and
    30 - 31 clamped to the 1 ms floor. It was reported as 1 ms, and against CPython's 109 ms that
    is a 100x headline where the honest figure is about 11x. A result that is off by 10x in the
    flattering direction is worse than no result: nobody re-checks it.

    Alternating the two programs inside one loop means a load spike lands on both, so it cancels
    in the subtraction instead of being attributed to the work. `min` of each is kept separately,
    so one bad sample in either column costs nothing.
    """
    best_work = float("inf")
    best_base = float("inf")
    best_total = float("inf")
    for _ in range(runs):
        start = time.perf_counter()
        base = subprocess.run(base_cmd, capture_output=True)
        base_ms = (time.perf_counter() - start) * 1000.0
        start = time.perf_counter()
        result = subprocess.run(cmd, capture_output=True)
        total_ms = (time.perf_counter() - start) * 1000.0
        if base.returncode != 0:
            raise SystemExit(f"startup baseline failed: {' '.join(map(str, base_cmd))}\n"
                             f"{base.stderr.decode()}")
        if result.returncode != 0 or b"runtime error" in result.stderr:
            raise SystemExit(f"failed: {' '.join(map(str, cmd))}\n{result.stderr.decode()}")
        best_base = min(best_base, base_ms)
        best_total = min(best_total, total_ms)
        best_work = max(best_total - best_base, 0.001)
    return best_work, best_total, best_base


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
    #
    # Between them the twenty cover: scalar arithmetic and bitwise work, branches and multi-way
    # dispatch, direct and indirect calls, fixed arrays and growable ones, hashing, strings and
    # number formatting, floating point and matrices, structs in memory, recursion, and a library
    # sort. Deliberately absent: `process` (a comparison against CPython threads would price the
    # scheduler and the GIL, not the language), exceptions (Axiom traps rather than unwinds, so
    # there is no counterpart to price), and peak memory (the harness times processes, and a
    # working-set figure from `GetProcessMemoryInfo` would be a second measurement scheme).
    ("empty", "b_empty.ax", "p_empty.py", "micro"),
    ("arith", "b_arith.ax", "p_arith.py", "micro"),
    ("branch", "b_branch.ax", "p_branch.py", "micro"),
    ("switch", "b_switch.ax", "p_switch.py", "micro"),
    ("array", "b_array.ax", "p_array.py", "micro"),
    ("strings", "b_strings.ax", "p_strings.py", "micro"),
    ("hashmap", "b_hashmap.ax", "p_hashmap.py", "micro"),
    ("double", "b_double.ax", "p_double.py", "micro"),
    ("bits", "b_bits.ax", "p_bits.py", "micro"),
    ("calls", "b_calls.ax", "p_calls.py", "micro"),
    ("funcs", "b_funcs.ax", "p_funcs.py", "micro"),
    ("quicksort", None, "qs.py", "micro"),  # None: use the real example, not a copy
    ("wordcount", "b_wordcount.ax", "p_wordcount.py", "real"),
    ("sieve", "b_sieve.ax", "p_sieve.py", "real"),
    ("matrix", "b_matrix.ax", "p_matrix.py", "real"),
    ("nqueens", "b_nqueens.ax", "p_nqueens.py", "real"),
    ("strbuild", "b_strbuild.ax", "p_strbuild.py", "real"),
    ("objects", "b_objects.ax", "p_objects.py", "real"),
    ("vecgrow", "b_vecgrow.ax", "p_vecgrow.py", "real"),
    ("sort", "b_sort.ax", "p_sort.py", "real"),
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


def import_baseline(source, directory):
    """A program with `source`'s imports and an empty body, or None when it imports nothing.

    Returns the *path*, not a time: the baseline has to be sampled beside the benchmark it is
    subtracted from, not once at the top of the script. See `best_interleaved`.

    `import "io";` loads a shared library before `main` runs, which the empty startup program
    does not, so this cost used to be counted as work -- about 16 ms for `io`, 20 ms for `io`
    plus `hash`, which was most of what `b_double` and `b_hashmap` were reporting.
    """
    text = Path(source).read_text(encoding="utf-8")
    imports = [line for line in text.splitlines() if line.strip().startswith("function import")]
    if not imports:
        return None
    scratch = directory / ("_base_" + Path(source).stem + ".ax")
    scratch.write_text("\n".join(imports) + "\nfunction main():void { eof: pass; }\n",
                       encoding="utf-8")
    return scratch


def main() -> int:
    #  Parsed as a list with known arity rather than filtered by prefix. `--runs 3` used to leave
    #  "3" in the positional list, which made the binary path "3" -- a harness bug that fails
    #  loudly but wastes a run to diagnose.
    positional = []
    flags = set()
    values = {}
    rest = sys.argv[1:]
    i = 0
    while i < len(rest):
        argument = rest[i]
        if argument == "--runs":
            if i + 1 >= len(rest):
                raise SystemExit("--runs needs a count")
            values["runs"] = int(rest[i + 1])
            i += 2
            continue
        if argument.startswith("--"):
            flags.add(argument)
        else:
            positional.append(argument)
        i += 1

    if "--build" in flags:
        if not build_cxx():
            print("continuing without the C++ columns\n")
    acvm = positional[0] if positional else "acvm"
    python = [sys.executable, "-I"]
    #  Eleven, and the fastest of them. A number produced with a different count is not
    #  comparable to the table in docs/performance.md, so `--runs` exists for smoke-testing the
    #  harness itself, not for producing figures -- anything below 5 is marked in the output.
    runs = values.get("runs", 11)
    if runs < 5:
        print(f"note: {runs} runs per configuration -- smoke test, figures are not comparable\n")

    example = HERE.parent.parent / "examples" / "quicksort_max.ax"

    # C++ is optional: it needs a compiler, and a comparison that silently quotes a number
    # from somewhere else is worse than one that omits the column.
    cxx = {}
    if (HERE / "qs.exe").exists():
        cxx["-O2"] = [str(HERE / "qs.exe")]
    if (HERE / "qs0.exe").exists():
        cxx["-O0"] = [str(HERE / "qs0.exe")]

    # Startup baselines: a program that does nothing, on both sides. These two numbers are
    # reported for context; they are *not* what gets subtracted. Each benchmark is timed against
    # a baseline sampled in the same loop, because a startup figure drifts by 50% with machine
    # load and subtracting a stale one is what made `b_array` read as 1 ms instead of 10 ms.
    (HERE / "_tiny.ax").write_text('function main():void { print(1); eof: pass; }\n')
    (HERE / "_tiny.py").write_text("print(1)\n")
    axiom_base = best_ms([acvm, "run", str(HERE / "_tiny.ax")], runs)
    python_base = best_ms(python + [str(HERE / "_tiny.py")], runs)
    native_base = native_startup_ms() if cxx else 0.0
    print(f"startup: Axiom ~{axiom_base:.1f} ms (compile included), "
          f"CPython ~{python_base:.1f} ms -- baselines are resampled per benchmark\n")

    # `-O4` deletes safe points and assertions. That is not flow-preserving in general -- a
    # program with `process`es cannot use it -- so the answer is compared against `-O2`'s and a
    # disagreement is reported rather than tabulated. A timing of the wrong answer is worse
    # than no timing.
    def measure(source, base):
        #  Five Axiom configurations, and the axis each one moves:
        #
        #    -O0          no IR optimization at all -- the instructions IRGen emitted, run by
        #                  the interpreter. This is "pure interpretation" and it used to be
        #                  missing from this table, which mattered: `-O2` is the *default*, so
        #                  the column labelled `interp` was `-O2` interpreted and the cost of the
        #                  optimizer was folded into the interpreter's number.
        #    -O2          the default: peepholes, constant propagation, folding, branch
        #                  resolution, still interpreted.
        #    -O2 --jit    the same bytecode compiled to machine code, baseline tier.
        #    -O2 --jit-c2 the same bytecode through the aggressive backend, c2. Same front end
        #                  as c1, so any difference between these two columns is the backend.
        #    -O4 --jit    the aggressive front end plus the baseline tier: `-O4` also deletes
        #                  safe points and assertions, which is why its answer is checked.
        #
        #  The two backends are columns of one table rather than a table of their own, because
        #  they compile identical IR: side by side is the only way to read what the aggressive
        #  backend is worth without flipping pages. `Axiom best` takes the minimum over every
        #  compiled column, so a row where c2 wins is not credited to c1.
        #
        #  c1 and c2 must print what the other prints -- two ways of compiling the same bytecode
        #  disagreeing is a c2 bug, and the run stops instead of tabulating the timing. `-O2`
        #  and `-O4` are front-end levels and may legitimately differ, so those two are compared
        #  separately and a disagreement is reported instead of tabulated.
        CONFIGS = (("-O0", ["-O0"]), ("-O2", ["-O2"]),
                   ("-O2+JIT", ["-O2", "--jit"]), ("-O2+C2", ["-O2", "--jit-c2"]),
                   ("-O4+JIT", ["-O4", "--jit"]))
        work = {}
        total = {}
        base_seen = 0.0
        for key, args in CONFIGS:
            w, t, b = best_interleaved([acvm, "run", source] + args, base_cmd, runs)
            work[key] = w
            total[key] = t
            base_seen = max(base_seen, b)
        left = subprocess.run([acvm, "run", source, "-O2", "--jit"], capture_output=True)
        aggressive = subprocess.run([acvm, "run", source, "-O2", "--jit-c2"],
                                    capture_output=True)
        right = subprocess.run([acvm, "run", source, "-O4", "--jit"], capture_output=True)
        agree = right.returncode == 0 and left.stdout == right.stdout
        tiers_agree = aggressive.returncode == 0 and left.stdout == aggressive.stdout
        return work, total, base_seen, agree, tiers_agree, left.stdout

    rows = []
    for name, axiom_file, py_file, kind in BENCHMARKS:
        source = str(example) if axiom_file is None else str(HERE / axiom_file)
        # The program's own imports are not work; see `import_baseline`. The baseline program
        # lives until this row is measured, because it is sampled beside it.
        own_base = import_baseline(source, HERE)
        base_cmd = [acvm, "run", str(own_base if own_base is not None else HERE / "_tiny.ax")]
        work, total, base_seen, agree, tiers_agree, produced = measure(source, base_cmd)
        if own_base is not None:
            own_base.unlink()
        o0, o2i, o2j, o4j, c2 = (work["-O0"], work["-O2"], work["-O2+JIT"],
                                 work["-O4+JIT"], work["-O2+C2"])
        if not tiers_agree:
            raise SystemExit(
                f"{name}: c1 and c2 print different output. The tiers are two ways of compiling "
                f"the same bytecode, so a disagreement is a bug in c2 and its timing is not "
                f"worth recording.")
        #  CPython is sampled against its own empty program in the same loop, for the same
        #  reason. Its startup is 44 ms, which is a fifth of `sieve` -- and `strings` runs in
        #  31 ms, so a stale baseline would make that row meaningless.
        cpy, cpy_total, _ = best_interleaved(python + [str(HERE / py_file)],
                                             python + [str(HERE / "_tiny.py")], runs)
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
        #  `signal` is whether the compiled column is big enough to resolve at all. The reported
        #  statistic is the fastest of `runs` samples, and on this machine five independent
        #  11-run minimums of the same program spread by 2.2 ms -- so a work time under about
        #  3 ms cannot be distinguished from the estimator's own wobble, whatever the baseline
        #  does. A fraction-of-the-run test was tried first and was worse: it moves with machine
        #  load, so the same benchmark is flagged or not depending on what else is running.
        #
        #  The minimum over the compiled columns, not `-O2+JIT` alone: `Axiom best` can now land
        #  on c2 or on `-O4`, and flagging the row by a different column's size would let a 2 ms
        #  `-O4` figure be quoted unmarked next to a 9 ms c1 figure that clears the threshold.
        signal = min(o2j, o4j, c2)
        rows.append((name, kind, o0, o2i, o2j, o4j, c2, cpy, agree, signal, base_seen,
                     total["-O2+JIT"], cpy_total))

    CONFIGS = (
        # label, index into a row
        ("-O0", 2),
        ("-O2", 3),
        ("-O2+JIT", 4),
        ("-O2+C2", 6),
        ("-O4+JIT", 5),
        ("CPython", 7),
    )

    def flag(row):
        """A marker when the compiled column is too small to resolve above the estimator's wobble."""
        return "" if row[9] >= 3.0 else " ?"

    def emit_times(group):
        header = f"{'benchmark':12}" + "".join(f"{label:>11}" for label, _ in CONFIGS)
        header += f"{'Axiom best':>12}{'best/CPython':>14}{'noise':>8}"
        print(header)
        print("-" * len(header))
        for row in rows:
            name, kind = row[0], row[1]
            if kind != group:
                continue
            if not row[8]:
                print(f"{name:12}  -O4 and -O2 disagree -- the answer differs, not timed")
                continue
            line = f"{name:12}" + "".join(f"{row[i]:>10.1f}ms" for _, i in CONFIGS)
            best = min(row[2], row[3], row[4], row[5], row[6])
            line += f"{best:>11.1f}ms{row[7] / best:>13.2f}x{flag(row):>8}"
            print(line)
        print()

    def emit_gains(group):
        #  One row per *marginal* change, so each ratio has exactly one explanation. Reading a
        #  single table of four configurations invites the mistake of calling "-O4+JIT vs -O0"
        #  the JIT's speedup and the mistake of calling "-O2 vs -O0" a compiled gain.
        #
        #  A gain above 1.00x means the change made the program faster.
        header = (f"{'benchmark':12}{'IR opt O0->O2':>16}{'JIT O2->O2+JIT':>18}"
                  f"{'JIT c1->c2':>13}{'IR opt +JIT O2->O4':>21}"
                  f"{'vs CPython (-O2+JIT)':>22}{'vs CPython (-O4+JIT)':>22}")
        print(header)
        print("-" * len(header))
        for row in rows:
            name, kind = row[0], row[1]
            if kind != group:
                continue
            if not row[8]:
                print(f"{name:12}  -O4 and -O2 disagree -- the answer differs, not timed")
                continue
            o0, o2i, o2j, o4j, cpy, c2 = row[2], row[3], row[4], row[5], row[7], row[6]
            ir = o0 / o2i
            jit = o2i / o2j
            tiers = o2j / c2
            ir_jit = o2j / o4j
            print(f"{name:12}{ir:>15.2f}x{jit:>17.2f}x{tiers:>12.2f}x{ir_jit:>20.2f}x"
                  f"{cpy / o2j:>21.2f}x{cpy / o4j:>21.2f}x{flag(row)}")
        print()

    # C++ is only meaningful for `quicksort`, which is the one program here with a hand-written
    # twin in another language, so it is reported separately rather than as a column that is
    # mostly dashes.
    if cxx:
        print("C++ quicksort, same algorithm and same PRNG (for scale, not a language comparison)")
        print()
        for label, command in cxx.items():
            #  Interleaved with the empty binary, like everything else. This column was left on
            #  the old scheme when the rest was fixed, and it reported `-O0` as faster than
            #  `-O2` (5.7 ms against 6.9 ms) because the startup figure it subtracted had been
            #  sampled once at the top. Measured beside the run, it is 4.4 ms against 3.5 ms --
            #  the order a compiled quicksort is supposed to have.
            ms, _, _ = best_interleaved(command, [str(HERE / "_empty.exe")], runs)
            print(f"  {label:<6}{ms:>10.1f}ms")
        print()

    def emit_summary():
        """One line per group: what twenty rows cannot show at a glance.

        A geometric mean rather than an arithmetic one. The ratios here run from 0.08x to 31x,
        and the arithmetic mean of ratios is dominated by the largest one -- which is also the
        one most sensitive to a 3 ms baseline. The geometric mean answers "by what factor,
        typically" instead of "how much is the total", which is the question a table like this
        is being read to answer.

        A tie is a ratio within 15% either way, the same threshold the prose uses, stated here
        so the three counts can be checked against the rows above them. Judged at the two
        decimals the table prints, not at full precision: `strbuild` read 1.153x in this run,
        which is a "win" by 0.3% and prints as 1.15x -- a number every reader calls level. A
        count that contradicts the column beside it is worse than no count.
        """
        print("summary, CPython time / Axiom time, so above 1.00x means Axiom is faster")
        print()
        header = (f"{'group':10}{'n':>3}{'-O2 interp':>13}{'best compiled':>15}"
                  f"{'wins':>7}{'ties':>6}{'losses':>8}")
        print(header)
        print("-" * len(header))
        for group in ("micro", "real", None):
            interpreted = []
            compiled = []
            for row in rows:
                if group is not None and row[1] != group:
                    continue
                if not row[8]:
                    continue
                interpreted.append(row[7] / row[3])
                compiled.append(row[7] / min(row[2], row[3], row[4], row[5], row[6]))
            if not interpreted:
                continue

            def geometric(values):
                return math.exp(sum(math.log(v) for v in values) / len(values))

            wins = sum(1 for ratio in compiled if round(ratio, 2) > 1.15)
            losses = sum(1 for ratio in compiled if round(ratio, 2) < 0.87)
            label = group if group is not None else "all"
            print(f"{label:10}{len(interpreted):>3}{geometric(interpreted):>12.2f}x"
                  f"{geometric(compiled):>14.2f}x{wins:>7}"
                  f"{len(interpreted) - wins - losses:>6}{losses:>8}")
        print()

    for group in ("micro", "real"):
        print(KIND_TITLES[group])
        print()
        emit_times(group)
        emit_gains(group)

    emit_summary()

    print("?  the compiled column is under 3 ms, which is below the resolution of this harness:")
    print("   five independent 11-run minimums of one program spread by 2.2 ms on this machine.")
    print("   Read it as an order of magnitude. The fix is more work in the benchmark, not more")
    print("   runs. `b_array` is the case that motivated resampling the baseline: it was reported")
    print("   as 1 ms against a real 10 ms, a 10x error in the flattering direction.")

    (HERE / "_tiny.ax").unlink()
    (HERE / "_tiny.py").unlink()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
