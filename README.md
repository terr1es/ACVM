# ACVM — the Axiom compiler and virtual machine

ACVM compiles the Axiom language (`.ax`) to stack-based bytecode and executes it. Bytecode
can be emitted as a self-contained `.acvm` module that runs without the compiler.

```
source .ax ──► Lexer ──► Parser ──► Sema ──► IRGen ──► Optimizer ──► Module ──► VM
                                  (type check)                     (bytecode)    │
                                                                    ├──► .acvm file
                                                                    └──► disassembly
```

## Design properties

- **C++20, no third-party dependencies.** The only external symbol is the platform's dynamic
  loader.
- **Hand-written front end.** Lexer, recursive-descent parser with a Pratt expression parser,
  and two-pass semantic analysis. No parser generator.
- **Own bytecode and VM.** Paged memory, exact arithmetic at every width from `int2` to
  `int128`, element-scaled pointer arithmetic, value-semantic aggregates, region (arena)
  allocation, single-exit functions via `eof`, tail calls (constant stack for `return f(...)`
  recursion, including mutual recursion between functions), and cooperative scheduling with
  compiler-inserted safe points.
- **Two execution tiers.** An interpreter that defines the semantics, and an optional
  x86-64 baseline compiler (`--jit`) that is validated against it differentially.

## Implementation size

| Layer | Lines |
|---|---:|
| Compiler and VM (`src/`, `include/`) | 36,877 C++ |
| Standard library (`stdlib/`) | 8,673 Axiom, 8,001 C |
| Extra modules (`extralib/`) | 15,943 Axiom, 2,269 C |
| Tests (`tests/`) | 15,145 Axiom, 2,925 C++ |
| Examples (`examples/`) | 3,744 Axiom |
| Tooling and editor support | 3,152 Python |
| **Axiom total** | **43,505** |
| **C/C++ total** | **50,072** |

Counted with `wc -l` over the extensions each layer uses; `.axd` declarations are excluded,
which is why the totals are smaller than a raw `cloc` of the tree. "Tooling" is `tools/` and
`tests/*.py`; the benchmark harness under `docs/bench/` is measured separately there.

Axiom is not in [linguist's language database](https://github.com/github-linguist/linguist/blob/main/lib/linguist/languages.yml),
so GitHub reports `.ax` files under no language. The TextMate grammar in [`editors/`](editors/)
provides syntax highlighting.

## Building

Requires CMake ≥ 3.20 and a C++20 compiler. Tested with clang 23 (llvm-mingw) on Windows and
GCC/Clang on Linux.

```bash
cmake -S . -B build
cmake --build build -j
```

The build installs the `acvm` binary to `~/.local/bin` (`%USERPROFILE%\.local\bin` on
Windows), which is normally on `PATH`. To disable installation:

```bash
cmake -S . -B build -DACVM_INSTALL_COMMAND=OFF
```

Where CMake is not on `PATH`, the full invocation is:

```bash
"/c/Program Files/CMake/bin/cmake.exe" -S . -B build -G "MinGW Makefiles" \
  -DCMAKE_CXX_COMPILER="C:/llvm-mingw/llvm-mingw-20261104-ucrt-x86_64/bin/clang++.exe"
"/c/Program Files/CMake/bin/cmake.exe" --build build -j 8
```

Artifacts are written to `build/bin/`.

## Command line

### Compilation and execution

```bash
acvm run   examples/tour.ax                           # compile and execute
acvm build examples/tour.ax                           # emit examples/tour.acvm
acvm exec  examples/tour.acvm                         # execute a compiled module
acvm check examples/tour.ax                           # lex, parse and type check
acvm run   examples/quicksort_max.ax --jit            # compile functions to machine code
acvm run   examples/quicksort_max.ax --stats-detail   # per-opcode instruction counts
acvm ir    examples/tour.ax -O2                       # disassemble after optimizing
```

### Inspection and scaffolding

```bash
acvm size examples/tour.ax          # bytecode size per function, largest first
acvm calls examples/tour.ax         # static call graph: who calls whom, at which line
acvm bench examples/tour.ax         # every -O level on interpreter and JIT tiers, timed
acvm doc  stdlib -o docs/api.md     # Markdown reference from comments
acvm test tests                     # run every *_check.ax in a directory
acvm init myproject                 # project skeleton
acvm lsp                            # language server on stdio (editors launch this)
acvm dap                            # debug adapter on stdio (editors launch this)
```

`size` ranks functions by bytecode size. `calls` lists every direct call site with its file and
line, marks tail calls, keeps indirect calls (a function value) as sites without inventing edges,
and reports the roots, the uncalled functions and the recursive ones. `bench` runs the program at
each of `-O0`..`-O4` on the interpreter and, where the platform has a JIT, `jit-c1` and `jit-c2`,
taking the best of `--runs` runs per cell. `size`, `ir`, `calls` and `bench` all take `--json`
for the same data in structured form. `doc` parses the source rather than the syntax tree, so it
operates on files that do not compile. `test` runs each file in a separate process, so a trapping
test does not terminate the suite. `init` writes a program and a test that pass.

`lsp` speaks JSON-RPC 2.0 over stdio and serves the same front end `check` runs: live
diagnostics on every edit, the document outline, go-to-definition, hover (types and
signatures), and completion for locals, parameters, functions, types and keywords. It lives
inside the compiler because every answer it gives is one Sema already computed -- a second
implementation outside would be a second answer that drifts. Positions use UTF-16 code units
per the LSP default. It is full-text sync (no incremental edits), imports are read from disk,
and references, rename, formatting and signature help are not implemented yet.

`dap` is the same shape on the debug side: editors launch it as their debug adapter, and it
drives `acvm run --adb` in a child process. Breakpoints are verified against the compiled line
table at the session's optimisation level, so a line with no instructions is reported unverified
rather than silently never firing. It serves breakpoints, source-line stepping (step over, step
in, step out), stack frames, named locals (scalar values, pointers in hex, aggregates by size),
`evaluate` by local name, and `pause` of a running program at its next instruction. To attach
instead of launch, start the program with `acvm run <file> --adb-listen <pipe>` (it waits at its
entry point on `\\.\pipe\<pipe>` on Windows or `/tmp/<pipe>.sock` elsewhere) and send `attach`
with `{ program, pipe }`. Variables come from the debug local table IRGen records per function
(name, frame slot, kind) and the frame memory reader in `DebugApi.h` (API version 2).

### Optimization levels

| Level | Effect |
|---|---|
| `-O0` | None. The instructions IRGen emitted. |
| `-O1` | Local peepholes, unreachable-code removal, jump threading. |
| `-O2` | Default. Also constant propagation and folding, branch resolution. |
| `-O3` | Also store/load forwarding and dead-store removal. |
| `-O4` | **Not an optimization level.** Removes safe points and assertions; changes what a program does. |

`-O0` through `-O3` are optimization levels: they preserve observable behaviour. `-O4` is not
one, despite the name (kept for the benchmark harness and existing scripts): it removes safety
checks and scheduler safe points, so a program that depends on preemption or on an assertion
firing behaves differently, and a program with `process`es cannot use it. Treat it as a separate
relaxed-semantics mode, not as "more optimization".

## Language overview

```axiom
struct Point {
    int x;
    int y;

    function lengthSquared(self):int {
        return self.x * self.x + self.y * self.y;
    }
};

function maxOf<T>(T a, T b):T {
    if (a > b) { return a; }
    return b;
    eof: pass;
}

function main():void {
    Point p = {3, 4};
    print(p.lengthSquared());        // 25
    print("\n");

    int8  small = 100;               // one byte, exact
    int128 wide = 1;                 // -2^127 .. 2^127-1
    wide = wide << 100;

    int values[5] = {5, 3, 1, 4, 2};
    sortInts(#values[0], 5);         // in place: 1 2 3 4 5

    string name = "axiom";
    print(name.length);              // 5
    print("\n");
    eof: pass;
}
```

### Differences from C

| Property | Axiom | C |
|---|---|---|
| Integer types | `int8`/`int16`/`int32`/`int64`/`int128`, any width 2–128 | `int8_t`… |
| `int` default | `int32` | platform-dependent |
| Implicit numeric conversion | none; mixed-width operands widen to the wider type, same-width ones do not (`int8 + int8` is `int8`) | implicit promotions |
| Function body terminator | `eof: pass;` | `}` |
| Statement terminator | `;` required; function bodies do not end with one | both |
| Aggregate comparison | `==`/`!=` compare storage; `<` needs an `lt` method (see operator overloading) | not applicable |
| Tagged unions | `variant` + `match`, with the tag written by the language and exhaustiveness checked | `union` + a tag the author keeps in step |
| Operator overloading | fixed method names (`add`, `lt`, …); no `operator` keyword | `operator+` |
| Growable array | `vector T`, which is `Vec<T>` from the standard library | none |
| Struct size | field layout only; methods occupy no storage | not applicable |
| Duplicate function definitions | error; `private` is file-scoped | tentative definitions |

[`TUTORIAL.md`](TUTORIAL.md) documents the complete language, including every deliberate
deviation from the specification.

## Performance

All figures are produced by `docs/bench/compare.py` on one machine, with process startup
measured and subtracted for each engine. Each value is the minimum of eleven runs.

`examples/quicksort_max.ax` is a quicksort reduced to a low instruction count: 50,000
integers, Hoare partitioning with median-of-three by comparison, insertion sort below 20
elements, recursion into the smaller side. `docs/bench/qs.cpp` implements the same algorithm
with the same generator, threshold and ordering, and prints identical inversion counts.

| Engine | Time | vs CPython 3.13 | vs C++ `-O2` |
|---|---:|---:|---:|
| ACVM interpreter (`-O2`) | 102.9 ms | 2.2× slower | 20× slower |
| ACVM `-O2 --jit` | 20.0 ms | 2.3× faster | 3.8× slower |
| CPython 3.13 | 46.7 ms | — | 9.0× slower |
| C++ `-O0` (clang) | 9.3 ms | 5.0× faster | 1.8× slower |
| C++ `-O2` (clang) | 5.2 ms | 9.0× faster | — |

Run-to-run variation is 2–5%; ratios are accurate to two significant figures.

The interpreter is within 2.2× of CPython on a pointer-heavy program. `--jit` places it 2.3×
ahead of CPython and 4× behind unoptimized C++. The remaining gap to C++ follows from absent
inlining, from register allocation limited to a few pinned slots, and from a call that traverses
one C++ frame per invocation.

An earlier revision of this table gave 12.6 ms for `-O2 --jit`. That number does not reproduce.
The program takes about 42 ms in total today and about 22 ms of that is startup, so its work is
20 ms; 12.6 would require subtracting a 30 ms baseline, which is what the startup measurement
returns on a loaded machine. The harness used to sample that baseline once per session and
subtract it from every row, and no row with a 20 ms workload can survive a 50% error in a 22 ms
subtrahend. It is now resampled beside each benchmark. The interpreter and CPython rows were
large enough not to be hurt.

The C++ numbers carry a warning of their own: 5 ms of work against 22 ms of startup is close to
this harness's resolution, and they have read 4.7 and 5.2 ms for `-O2` and 4.9 and 9.3 ms for
`-O0` in two sessions. Read them as "a few milliseconds", not as a benchmark.

### Twenty benchmarks, five configurations

Twelve of these are one construct in a loop, which is what makes them useful for judging a change
to the compiler: the instruction count is the workload. The other eight are whole programs that
allocate, recurse and touch memory more than once, and exist because the one-construct set hid
two classes of problem — a function that cannot be compiled end to end, and anything that touches
a cache line twice. Six were added last — `bits`, `switch`, `funcs`, `objects`, `vecgrow` and
`sort`: bitwise operators, multi-way dispatch, indirect calls, structs in memory, a growable
array, and a sort.

| Benchmark | `-O0` | `-O2` | `-O2 --jit` | `-O2 --jit-c2` | `-O4 --jit` | CPython 3.13 | best vs CPython |
|---|---:|---:|---:|---:|---:|---:|---:|
| empty loop | 2391.2 ms | 444.7 ms | 99.4 ms | 98.1 ms | 97.8 ms | 886.5 ms | 9.07× faster |
| integer arithmetic | 710.1 ms | 486.7 ms | 23.9 ms | 22.7 ms | 23.5 ms | 432.8 ms | 19.06× faster |
| branch-dense | 1341.2 ms | 872.5 ms | 59.2 ms | 64.4 ms | 60.7 ms | 673.9 ms | 11.39× faster |
| switch dispatch | 1194.3 ms | 454.7 ms | 37.0 ms | 37.6 ms | 36.3 ms | 434.5 ms | 11.96× faster |
| array walk | 237.2 ms | 119.6 ms | 10.8 ms | 7.9 ms | 10.0 ms | 116.4 ms | 14.75× faster |
| string search | 662.8 ms | 457.4 ms | 18.9 ms | 18.9 ms | 19.6 ms | 45.1 ms | 2.39× faster |
| hash set | 112.8 ms | 88.4 ms | 18.5 ms | 18.5 ms | 16.9 ms | 40.5 ms | 2.40× faster |
| double accumulation | 318.1 ms | 233.0 ms | 10.6 ms | 13.2 ms | 11.7 ms | 150.3 ms | 14.20× faster |
| bitwise mixing | 825.6 ms | 641.6 ms | 24.7 ms | 20.3 ms | 25.8 ms | 778.5 ms | 38.28× faster |
| recursion (`fib 10` × 300,000) | 6176.5 ms | 2874.7 ms | 409.1 ms | 402.1 ms | 409.2 ms | 1808.4 ms | 4.50× faster |
| indirect calls (`Func`) | 888.1 ms | 660.7 ms | 103.1 ms | 98.2 ms | 104.2 ms | 200.7 ms | 2.04× faster |
| quicksort (50,000 ints) | 112.1 ms | 102.2 ms | 18.4 ms | 19.4 ms | 18.2 ms | 46.2 ms | 2.53× faster |
| word count | 190.8 ms | 144.2 ms | 12.9 ms | 12.9 ms | 10.5 ms | 36.0 ms | 3.43× faster |
| sieve | 1030.9 ms | 928.2 ms | 80.1 ms | 72.3 ms | 79.3 ms | 174.9 ms | 2.42× faster |
| matrix multiply | 1720.8 ms | 1595.6 ms | 90.2 ms | 81.4 ms | 88.2 ms | 274.7 ms | 3.37× faster |
| n-queens | 8639.7 ms | 7108.0 ms | 463.3 ms | 395.8 ms | 463.4 ms | 2256.4 ms | 5.70× faster |
| string build | 485.2 ms | 348.0 ms | 42.9 ms | 39.5 ms | 42.6 ms | 47.4 ms | 1.20× level |
| structs in memory | 926.5 ms | 812.6 ms | 42.2 ms | 38.6 ms | 42.9 ms | 154.2 ms | 4.00× faster |
| growable array | 1908.7 ms | 1617.4 ms | 119.3 ms | 120.4 ms | 124.0 ms | 246.2 ms | 2.06× faster |
| standard library sort (1M ints) | 366.8 ms | 332.2 ms | 31.4 ms | 28.0 ms | 30.8 ms | 378.1 ms | 13.50× faster |


`-O2` is the default, so the second column is what `acvm run` does with no flags; `-O0` is the
same bytecode with no IR optimization at all. `--jit-c2` is the aggressive backend over the same
IR as `--jit` (c1), which is why the two sit beside each other rather than in a table of their
own. The IR optimizer is worth 1.08× to 5.38× on its own, the JIT a further 4.5× to 26×, the
aggressive backend 0.80× to 1.37×, and `-O4` on top of the JIT nothing measurable -- five of the
twenty come out slower at `-O4`, eleven are unchanged and the four that claim a gain top out at
1.23×, which is `word count` and reads 2.61× in the run before.

`string build` is at the tie boundary (1.20× here, having read 1.15×, 1.12× and 1.03× in earlier
runs of the same harness): it is `itoa` and the arena in a loop, both of which compile without
getting faster. The harness counts it as a win because 1.20 is outside its 15% band; three
earlier runs put it inside.

**The sort row changed what it measures, and that is worth stating plainly.** It now calls each
language's standard library sort — `sort` from `stdlib/algorithm.ax`, which is the native
`timSortInts` in `algorithm.dll`, against `list.sort` — so both sides are native C and the row
answers "which library sorts a million random ints faster". They are not the same algorithm:
Axiom's library probes the input and takes its LSD radix path, CPython always runs TimSort. Of
the 31.4 ms, about 12 ms is the sort and 20 ms is the two bytecode loops that fill and checksum
the array.

Before this change the row was a TimSort written in Axiom, and it was 11.8× *slower* than CPython
(632.0 ms against 53.3 ms at 200,000 integers). `--stats-jit` showed `timMergeLo` and `timMergeHi`
refused at entry because they open with `memcpy`, and the merge loop handing over at `COPY_STEP`,
which the baseline tier has no lowering for. Hoisting the `memcpy` alone was measured at
666 ms → 530 ms, so the rest is the `COPY_STEP` bail. That is a compiler gap, not a library one,
and the row no longer shows it because the row no longer contains a merge written in Axiom — the
gap is still open, and `docs/performance.md` keeps the measurement.

Across the twenty, the geometric mean of CPython ÷ Axiom is **5.45× compiled and 0.43×
interpreted** — twenty rows ahead compiled, of which `string build` is a tie whatever the count
says. `docs/performance.md` has all twenty with the per-axis ratios and the caveats.

### Two compilation tiers

`--jit-c1` is the baseline tier; `--jit` is another spelling of it. `--jit-c2` adds the passes
that need more analysis, and is a level rather than a separate flag so that the differential
test can prove all three agree at once.

| | c1 | c2 |
|---|---|---|
| Compiles | on first call, no prediction | same |
| Promoted slots | one: the hottest slot the fused forms touch | three: the hottest three a loop reads at all |
| Extra slots need | — | three accesses in the body, or a return gets promoted |
| `array` / `bits` / `nqueens` | — | 1.37× / 1.22× / 1.17× |
| `sort` / `sieve` / `matrix` / `objects` / `strbuild` | — | 1.09×–1.12× |
| `empty` / `strings` / `hashmap` / `calls` / `wordcount` / `vecgrow` / `switch` | — | 0.98×–1.02× |
| `quicksort` / `branch` / `double` | — | 0.95× / 0.92× / 0.80× |

Those are the `c1`→`c2` column of the table above, so they are measured on every row of the suite
rather than on a chosen pair, and they replace a set of percentages from a two-run comparison that
the full harness did not reproduce. The honest summary is the last three lines together: ten rows
gain more than 2%, seven are unchanged, and **three are slower**. A backend that wins on ten rows
and loses on three is worth having; it is not worth a headline. The geometric mean over the
twenty is about 1.05×.

The largest win is `array` at 1.37×, which is the case the tier was designed for: three promoted
slots is exactly what a loop reading an array, its length and its index wants. The three losses
are not one effect:

- `double` (0.80×) has **identical generated code** in both tiers. `main` has one eligible int32
  slot (`i`; `acc` is f64), both tiers promote it, and c2 finds no second candidate — the row is
  measurement noise, the same one `docs/performance.md` records swinging 1.24×↔0.84× an hour
  apart with no code change.
- `branch` (0.92×) is the prologue. `classify` has only one counted access under c1's fused-form
  count, so c1 promotes nothing; c2 also counts plain `LOAD_LOCAL`/`STORE_LOCAL`, sees five
  stores to the return slot (one on each of five mutually exclusive return paths — static
  counting treats them as if all executed) and four accesses to the parameter, and promotes two
  slots. On a 20-instruction function called 5M times the two-slot prologue costs more than the
  promoted accesses save; `main` also goes from one promoted slot to two.
- `quicksort` (0.95×) is the wrong slots plus the fourth-slot price. c1 promotes the left-scan
  pointer slot 48 (two `STEP_LOCAL`s in the inner loops; its `LOAD`/`DEREF` uses are not counted
  because it is a `ptr` slot). c2 promotes four int32 slots — the chosen pivot and the three
  median-of-three candidates (44, 40, 32, 36) — whose static counts come from the mutually
  exclusive branches of the pivot selection, and drops 48. Four slots also take `r15` from the page-offset register, so every unpromoted slot
  access — including the inner scan loops' `DEREF_LOCAL`/`STEP_LOCAL` on 48 and 56 — pays
  `mov`+`and` instead of one `lea`. `insertionSort`, `countInversions` and `fillPseudoRandom`
  also gain two-slot prologues c1 never paid.

The common cause is the static access count: it counts mutually exclusive branches as if all
execute, and c2's `LOAD_LOCAL`/`STORE_LOCAL` filter counts only 4-byte integers, so hot
pointer slots lose to cold temporaries. `docs/performance.md` has the measurements.

Both tiers must produce byte-identical output to the interpreter, and they do: the 28
differential programs are run all three ways and compared on stdout, stderr and exit status.
Tier 2 is not a different language, which is what makes it verifiable at all.

`--jit-precompile` builds every function reachable from the entry point before the program
runs, instead of at the first call to each: start-up time in exchange for a run that never
stalls on compilation. It walks the call graph rather than the function table, because the
table is the wrong set -- on `b_hashmap` a whole-table pass built 91 bodies against the 5 that
run, and the 86 never-called ones made the program twice as slow. A `CALL_INDIRECT` names no
callee, so a program that calls through function values can still compile during the run; the
pass says so rather than pretending otherwise, and `--stats` splits the count into what was
built before the run and what was built during it.

`--jit-fingerprint` is the refactoring oracle: it compiles every reachable function, replaces
each absolute-address immediate with a stable id, prints `jit-fingerprint <index> <name>
compiled <bytes> <hash>` (or `refused`) for each, and exits without running the program.
`tests/jit_fingerprints.golden` records the output for 36 programs at both tiers, and
`tools/check_jit_fingerprints.py` fails when any hash moves — the thing that makes splitting
`compileFunction` in `src/VM/Jit.cpp` verifiable instead of hopeful. Accept an intended codegen
change with `--update` and review the diff.

### Whole programs

The twelve above are each one construct repeated, and they all fit in L1 and print after the work.
These eight do a program's work, and two of them exist because they caught what the others could
not.

| Benchmark | Interpreter | `-O2 --jit` | CPython 3.13 | best vs CPython | What it does |
|---|---:|---:|---:|---:|---|
| wordcount | 144.2 ms | 12.9 ms | 36.0 ms | 3.4× faster | scan text into a hash map |
| sieve | 928.2 ms | 80.1 ms | 174.9 ms | 2.4× faster | 2M-flag Sieve of Eratosthenes |
| matrix | 1595.6 ms | 90.2 ms | 274.7 ms | 3.4× faster | three 120×120 multiplies |
| nqueens | 7108.0 ms | 463.3 ms | 2256.4 ms | 5.7× faster | backtracking over shared state |
| strbuild | 348.0 ms | 42.9 ms | 47.4 ms | 1.20× level | 200,000 integers formatted and read back |
| objects | 812.6 ms | 42.2 ms | 154.2 ms | 4.0× faster | 200,000 three-field structs, ten passes |
| vecgrow | 1617.4 ms | 119.3 ms | 246.2 ms | 2.1× faster | 2M appends to a `Vec<int>`, then one walk |
| sort | 332.2 ms | 31.4 ms | 378.1 ms | 13.5× faster | 1M ints through each language's stdlib sort |

**`sieve` and `strbuild` are in the table because they were the two that failed.** Both used to
run at interpreter speed under `--jit` — 5.6× and 7.5× *slower* than CPython — and both were
correct the whole time, which is why nothing caught it. Their problem was not arithmetic: an
instruction in the middle of the function was not lowerable, and a hand-off refuses the whole
function. `sieve` opens `main` with `alloc(...)` and `strbuild` has `itoa` inside its loop, so
in each case the compiler declined to compile anything at all.

**A third instance turned up in `sort`, and it is still open.** Same shape, different cause:
`memcpy` at entry refused both merge functions in the TimSort that `stdlib/timsort.ax` implements,
and `COPY_STEP` inside the merge loop is a hand-off point, so the 1.11× the JIT was worth there
was a compiler-coverage number rather than a code-quality one. `sieve` and `strbuild` were fixed
by teaching the tier the opcodes they needed; this one is waiting for the same treatment. The
benchmark now calls the native library and no longer shows the symptom — which makes it the one
case in this file where the suite stopped covering a defect while the defect stayed. The
`--stats-jit` report is in `docs/performance.md`.

Neither table calls a container, which is why `assert` survived as a refusal longer than it
should have: every accessor in `stdlib/container.ax` opens with one, and a builtin the compiler
cannot lower hands the whole function back to the interpreter. `Vec<int>::at` on a million
elements, `-O2 --jit`:

| | before | after | `-O4 --jit` |
|---|---:|---:|---:|
| `v.at(i)` | 214 ns | 34 ns | 34 ns |
| `v.size()` (no assert) | 28 ns | 25 ns | 30 ns |
| `v.data[i]` (no call) | 5 ns | 6 ns | 9 ns |

`-O4` reached 34 ns before this change too, by *deleting* the check -- an out-of-range index then
returns 0 instead of trapping. The lowering gets the same speed with the check intact, which is
the reason to prefer it to running at `-O4`.

Both are now 8–12× faster than before and ahead of CPython. What made the difference is
lowering `alloc`, `free`, `itoa` and `ftoa` — which needed the bridge to retag each operand,
because a compiled slot is eight bytes with no tag and a size, a pointer and a double are not
interchangeable bit patterns. The same change exposed a second gap: a recursive call could not
name its own entry point, because the code containing the call is what produces it. Reading the
entry from a slot at run time took `fib` from 1025 ms to 436 ms.

Two qualifications apply to these tables:

- **`--jit` is not a like-for-like comparison.** CPython 3.13 is a specializing interpreter
  with no compilation tier. Outperforming it with `--jit` measures the compiler, not the
  interpreter; the interpreter column is the appropriate comparison between interpreters.
- **One input size is measured.** Axiom has no command-line argument mechanism, so each example
  runs at its tuned size. A previous revision reported three sizes obtained by three different
  methods, which is less useful than one size measured consistently.
- **Each program's own imports are subtracted per program.** `import "io";` loads a DLL before
  `main` runs — about 16 ms, and 20 ms with `hash` — and the empty program used as the startup
  baseline imports nothing. Counting that as work made `hash set` read as level with CPython
  when it is twice as fast. No `p_*.py` imports anything, so CPython needs no counterpart.

Reproduce:

```bash
./docs/bench/compare.py path/to/acvm          # Axiom and CPython
./docs/bench/compare.py path/to/acvm --build  # also C++, compiled from docs/bench/qs.cpp
```

## The JIT

`--jit` compiles whole functions to x86-64 and executes them. There are no tiers and no
profiling: a function is compiled on first call or refused, and a refusal is permanent because
the cause is a property of the code rather than of the run.

```bash
acvm run  prog.ax   --jit
acvm exec prog.acvm --jit
```

Speedup relative to the interpreter, same run as the table above:

| Program | Interpreter | `--jit` | Ratio |
|---|---:|---:|---:|
| empty loop | 416.6 ms | 98.5 ms | 4.2× |
| integer arithmetic | 476.3 ms | 24.9 ms | 19.1× |
| array walk | 118.5 ms | 10.1 ms | 11.7× |
| recursion (`fib 10` × 300,000) | 2742.2 ms | 436.2 ms | 6.3× |
| `examples/quicksort_max.ax` | 102.8 ms | 17.5 ms | 5.9× |

The variation across benchmarks depends on which functions are compiled and on the ratio of
arithmetic to calls within each loop, not on code quality.

### Design decisions

**The entry function is compiled.** The interpreter reaches compiled code only through `CALL`,
so `main` previously ran interpreted regardless of its content, and `main` is where small
programs place their entire workload.

**Compilation halts at the first instruction the interpreter owns.** A partially compiled body
would have to spill every live register to memory at the unsupported instruction and reload
afterwards, which is the point at which a baseline compiler begins producing incorrect results
at the boundaries. Instead the body ends there: the frame returns to the interpreter at the
nearest preceding instruction that begins with an empty expression stack, and the remainder of
the function runs interpreted. An empty stack is the only state requiring no translation, since
a compiled body holds operands in untagged frame slots while the interpreter reads
`process.stack`.

That rule has a consequence worth stating, because `sieve` in the table above is what it looks
like: a function whose *first* instruction needs the interpreter has no empty-stack point to
hand over at, so it is refused whole. A `print` at the top of a hot function used to cost that
function its entire speedup; `print`, `eprint` and `log` are lowered now for exactly that
reason, and `alloc` and `itoa` are not, which is why `sieve` and `strbuild` sit where they do.

**A function is compiled only when it will run more than once.** The bytecode says which: the
entry point, a function containing a back edge, one called from inside a caller's loop, one with
several static call sites, or one that recurses. Compiling 300 straight-line functions that each
run once made a program 13% slower than interpreting it, so anything that cannot repay the
compile runs interpreted instead. If the module contains an indirect call the call graph is
incomplete and everything is compiled.

**A program declaring a `process` keeps its entry function interpreted.** Compiled code cannot
yield, and completion of `main` terminates the run, so a compiled `main` never yields to the
scheduler and no worker process executes. Callees remain compiled.

### Lowered instructions

String literals and aggregate copies are compiled. A string is a 16-byte `{ptr, len}`
descriptor rather than a register value, so `string s = "hi";` emits `LOCAL_ADDR`, `MEM_ZERO`,
`CONST_STR` and `MEM_COPY`. All four are lowered through three VM bridges
(`constantString`, `zeroThroughPointer`, `copyThroughPointers`), which keeps them consistent
with the interpreter about literal placement and slot extent.

This affects more than it appears to. Compilation is all-or-nothing per function, so a single
unused string literal previously caused the entire function to be refused:

| 20,000,000-iteration loop | Interpreter | `--jit` |
|---|---:|---:|
| without a string | 2681 ms | 170 ms |
| with one unused `string label = "...";` | 2676 ms | 165 ms |

Before string lowering, the second row measured 2865 ms — 8% slower than the interpreter,
because the tier paid to analyse a function it then refused. `tests/jit_string_check.ax`
covers this, including a literal passed to an interpreted callee.

Recursion and ordinary calls are compiled. Two defects previously obscured this, both now
covered by `tests/jit_call_check.ax`: `!x` was lowered as a bitwise complement, so every
negated condition took the wrong branch; and a safe point with call arguments already pushed
yielded, after which the interpreter resumed from a value stack that did not contain them.

Calls are covered in both directions. `tests/jit_mixed_call_check.ax` exercises a compiled
function calling a refused one, mutual recursion, and arguments beyond the fourth, where the
x64 ABI stops passing them in registers.

### Refusals

| Refusal | Cause |
|---|---|
| struct returned by value | the caller supplies a destination slot |
| return value wider than a register | `int128` has no single-register form |
| unsigned division | no single x86-64 instruction matches the interpreter's rules |
| `process` body | deliberate: compiled code cannot yield and therefore cannot be preempted |
| interpreter needed at the first instruction | the hand-off point would be the function's first instruction, leaving only a prologue |
| indirect call (`CALL_INDIRECT`) | the target is a run-time value |
| frame wider than eight pages | frame pages are pinned at entry and addressed through a table |

`--stats` reports the outcome:

```
jit: 4 compiled, 0 refused                                    (quicksort_max.ax)
jit: 4 compiled, 1 refused (first refusal: in 'printRun': unsupported opcode BUILTIN)
```

`ACVM_JIT_DEBUG=1` reports every compilation decision, which identifies why a specific
function remained interpreted.

Under `--jit` the instruction count in `--stats` is not comparable to an interpreted run: a
compiled body executes as one native block, so the count covers only the bytecode that ran.
Wall-clock time is the measure to compare.

### Backend and validation

The backend targets x86-64 without a run-time CPU probe. On any other architecture `--jit` is
an error rather than a silent fallback, because a silent fallback is indistinguishable from a
JIT that produced no improvement. The JIT tests are skipped on those hosts for the same reason.

Correctness rests on differential testing: fourteen programs run interpreted and compiled, with
byte-identical output required (`tests/compare_jit.cmake`). A fifteenth test covers the encoder
in isolation.

Two properties of the harness require emphasis, as both were initially absent and both made
the suite appear stronger than it was:

- **Matching output is insufficient.** A program whose assertions all fail exits non-zero in
  both modes, so the runs agree and a comparison-only test passes. The harness also requires
  the interpreted run to exit zero. `EXPECT_RC` overrides this for programs intended to fail.
- **A minimum compiled count is asserted.** A program in which every function is refused still
  matches the interpreter, so tests intended to exercise compiled code assert a floor on the
  number of functions compiled. `jit_mixed_call_check.ax` pins an exact count, since one of its
  functions exists only to be refused.

## Function values: `Func<...>`

A function can be stored, passed and invoked through a value:

```axiom
function import (return:(io));

function add(int a, int b):int { return a + b; }
function mul(int a, int b):int { return a * b; }
function twice(int a):int { return a * 2; }
function square(int a):int { return a * a; }

function apply(int value, Func<int, int> transform):int {
    return transform(value);
}

function main():void {
    Func<int, int, int> op = add;
    print(op(2, 3));          // 5

    op = mul;                 // the same slot, a different callee
    print(op(2, 3));          // 6

    Func<int, int> table[2] = {twice, square};
    print(table[1](4));       // 16
}
```

The signature uses the type-argument syntax already used by generics, with the return type
first, so `Func<int, int, int>` returns `int` and accepts two `int` arguments. `Func` is an
ordinary identifier, not a keyword.

**A function value is one word.** It holds the callee index plus one; zero denotes "never set",
so invoking one traps rather than calling the module's first function. There is no
environment, since Axiom has no closures to capture one (specification Q99), which is why
`sizeof(Func<int, int>)` is 8.

**Positions accepting a function name as a value:** an initialiser, an assignment, an array
element, a struct field, or an argument to a parameter of function type — including a generic
function's parameter, so `sortBy(points, n, byX)` infers `T` from the data and resolves the key
signature after instantiation. Not a call site: type arguments are not written at calls
(`f<int>(x)` parses as a comparison), so only the destination can indicate which overload is
intended. An ambiguous signature is a compile error, as is one matching nothing.

**A compiled function never contains an indirect call.** `CALL_INDIRECT` makes the function a
hand-off point for the JIT, so it runs interpreted from there: the call graph ceases to be
static, and everything derived from it — inlining, dead-code elimination, the debugger's frame
walk — would require a run-time lookup. Excluding it from compiled code keeps the compiled
portion static. The cost is bounded: `algorithm`'s `sortBy` compiles, and only the comparison
loop that invokes the key does not.

**A function value is permitted wherever a `Func` type can be written**, including a global, an
array element and a struct field. The following is a fragment, not a complete program:

```axiom
Func<int, int> table[2] = {twice, square};   // a dispatch table
Func<int, int> handler = twice;               // a global, initialised at startup

struct Cmd { string name; Func<int, int> run; };
Cmd cmd = {"double", twice};
print(cmd.run(21));                           // 42 -- a field, called as a method
```

Globals were the final gap: file-scope initialisers were not type-checked, so a global `Func`
was silently zeroed and `global int x = "hello";` compiled. Type checking now runs in a
dedicated pass after every declaration is in scope, because `Func<int, int> h = serve;` may
name a function declared later in the file.

## Standard library

The standard library and the extra modules are written in Axiom and tested.

### Modules and imports

There are two spellings, and they perform **two different searches**. This is the single most
common surprise in the language, so it is worth reading once:

```axiom
import (io);          // a module *name*  -- searched for in the library directories
import ("helper.ax"); // a file *path*    -- resolved against this file's own directory
```

| Form | Meaning | Appends `.ax` / `.axd`? | Searches the library directories? |
|---|---|---|---|
| `import (io)` | module name | yes | yes |
| `import ("io.ax")` | file path | **no** -- name the file | no |

So `import "io";` does **not** find the standard library: it looks for a file literally called
`io` next to the importing file. The compiler says which of the two you probably meant:

```
prog.ax:1:8: error: cannot find module 'io' (looked for './io')
prog.ax:1:8: note: help: 'io' is a module, not a file; write import (io) without quotes
```

and, when a sibling file is what you meant, the extension instead:

```
prog.ax:1:8: note: help: a quoted import names a file; write import "helper.ax" to include the extension
```

A module name is searched, in order, in the importing file's own directory, then
`<exe>/stdlib` and `<exe>/../share/acvm/stdlib` (`extralib` likewise), then the directory this
compiler was built with. `ACVM_STDLIB` and `ACVM_EXTRALIB` override the whole search, which is
what an installed toolchain and a relocated checkout both rely on.

Both spellings are legal in one file, and a program may mix them:

```axiom
import (io);
import (json);
import ("local/helpers.ax");
```

A module is imported once however many files name it, and a cycle is an error that names the
chain rather than recursing.

| Directory | Contents |
|---|---|
| `stdlib/` | `algorithm`, `codec`, `container`, `hash`, `io`, `map`, `set`, `str`, `strbyte`, `vec`, `stddec`, `os`, `time`, `random`, `sync`, `threadpool`, `parallel`, `test`, `adb`, `timsort`, `stdlib` |
| `extralib/` | `json`, `xml`, `yaml`, `toml`, `ini`, `csv`, `http`, `net`, `inflate`, `deflate`, `url`, `encoding`, `regex`, `glob`, `lemma`, `sha256`, `hmac`, `png`, `cli`, `value` |

Three modules changed shape once `Func<...>` existed, each having a gap that only a function
value could close:

| Module | Previously impossible |
|---|---|
| `algorithm` | `sortBy(ptr T, int, Func<int, T>)` orders structs by one field, stably. `sort()` knows only the built-in rules, so struct sorting had to be written by hand. Also `minByIndex`/`maxByIndex` and the predicate family `findIf`/`findLastIf`/`countIf`/`anyOf`/`allOf`/`noneOf`. |
| `test` | `testCase(name, body)` registers a case; `testRunAll()` runs the table. A test file no longer ends in a hand-maintained call list where adding a group required editing two places. |
| `cli` | `cliDispatch(a, names, handlers, n, fallback)` matches `cliCommand(a)` against a name table and invokes the handler. |
| `parallel` (builtin) | `parallelFor(lo, hi, body)` runs a `Func<int, int>` over a range on worker threads and returns the sum. `stdlib/parallel.c` has done real parallelism since before `Func` existed, but its header says why it could not be general: *"Axiom has no function pointers, so `ParallelFor(callback)` cannot be written."* Each operation -- sum, count, max, min, fill, sort -- had its own C entry point instead. |

### Parallelism, and what a function value changed about it

`stdlib/parallel.c` (with the pool in `stdlib/threadpoolImpl.h`) is a resident thread pool with
a fixed set of jobs, because a C module cannot call back into the VM. `parallelFor` is the
general case, and it lives in the VM for exactly that reason: only the VM can call an Axiom
function.

The shape it offers is one contract — **a pure `Func<int, int>` over a range**:

```axiom
int results[4096];

function compute(int i):int {
    results[i] = heavy(i);      // write only your own index
    return 0;
}

function main():void {
    parallelFor(0, 4096, compute);   // returns the sum of the returns
    eof: pass;
}
```

Each worker owns a `Process`, so it has its own stack and its own arena; what workers share is
the program's globals, which is why the contract says read what nobody writes and write what
nobody else writes. That is the same contract `stdlib/parallel.c` documents.

Measured on a body with 40 000 iterations of work, 4 000 items, on 12 cores: **630 ms serial
to 120 ms parallel, 5.3×**. On a body with no work at all it is 12× *slower*, and the reason
is worth knowing before using it: a region costs about 1 ms of fixed dispatch — waking twelve
threads — while each item costs about 40 ns of marshalling. A region therefore has to contain
roughly a millisecond of work before it pays, which is why the fixed-operation functions in
`stdlib/parallel.c` remain the right answer for a bare array sum.

`io` gained `readWholeFile` and `readLineList`, unrelated to `Func`: every parser in
`extralib` takes a `string`, and the only way to obtain one from a file was to guess a buffer
size. With `readTextFile` refusing rather than truncating, that guess bounded which files a
program could open.

`extralib/xml.ax` is an XML parser written in Axiom, `extralib/inflate.ax` a DEFLATE decoder
and `extralib/deflate.ax` the matching encoder, and `extralib/http.ax` an HTTP/1.1 client
with chunked decoding. Each declares its identity and version in a declaration that must
match the file name:

```text
module "json" version "0.1.0";
```

## Testing

```bash
ctest --test-dir build --output-on-failure
```

178 tests. Five categories:

- **`*_check.ax` programs** assert and report pass/fail, so a failure names a behaviour rather
  than a byte offset.
- **Differential tests** run each script at `-O0`, `-O3` and `-O4` and require byte-identical
  output. Single-level tests cannot detect an optimizer that computes a wrong result only
  after folding, because the `-O0` run succeeds and conceals it.
- **JIT differential tests** run each program interpreted and compiled and require identical
  output, with a floor on the compiled function count.
- **Diagnostic tests** require the compiler to reject a program with a specific message,
  because a silently accepted program that should have been an error is the most costly
  failure mode.
- **Protocol tests** drive `acvm lsp` with a raw Content-Length JSON-RPC client
  (`tests/check_lsp.py`) and `acvm dap` with a raw DAP client (`tests/check_dap.py`),
  asserting what an editor actually receives rather than calling the server's internals.
- **Tooling contract tests** (`tests/check_tooling.py`) assert the keys, types and
  invariants of `calls`, `size --json`, `ir --json` and `bench`, because those outputs are
  what an editor panel reads.

Source-derived checks (`tools/check_opcodes.py`, `tools/check_jit_fingerprints.py`,
`tools/count_lines.py`, `tools/check_eof_annotations.py`) keep the things written twice by hand
in step: the README line table, the `eof` marks, the opcode dispatch, and the JIT's generated
code. `check_opcodes.py` fails when an `OpCode` has no case in `VMStep.cpp`, or no case in
`Jit.cpp`'s lowering switch and no entry in its `HANDED_OFF` table with the reason it is handed
back to the interpreter (`ArenaMark`, `ArenaRelease`, `CopyStep` today).
`check_jit_fingerprints.py` compares `--jit-fingerprint` output against
`tests/jit_fingerprints.golden` (36 programs at both tiers): a refactor of the lowering that
changes one emitted instruction fails it, while ASLR and helper addresses do not.

`tools/verify_tutorial.py` extracts every complete program from `TUTORIAL.md`, executes it, and
compares the output against the document.

```bash
python tools/verify_tutorial.py
```

## Repository layout

```
src/          Lexer, Parser, Sema, IR, IRGen, Optimize, VM, Driver
include/      Headers, mirroring src/
stdlib/       Standard library (.ax), native declarations (.axd), C sources (.c)
extralib/     Modules built on the standard library
tests/        Script tests, C++ unit tests, differential harnesses, fixtures
examples/     Runnable programs
docs/         Performance analysis and the benchmark harness
tools/        the acvm command line (tools/acvm: driver, tooling, language server) and helper scripts
editors/      A TextMate grammar for syntax highlighting, and sample files
brand/        The logo as SVG
```

## Status and known limitations

The implementation follows the Axiom language specification with a documented list of
deviations. The most significant:

- `vector T` is sugar for `Vec<T>` from `container.ax`, not a built-in container: it needs the
  module imported, and its cost is that struct's. `vec.ax` is the older byte-addressed form,
  kept for the two jobs a typed container cannot do (see its header).
- `intN` is signed, so `int127` reaches 2^126−1. `int128` is supported as an extension so the
  specification's own example is valid. `unsigned int128` is refused because its maximum does
  not fit the VM's signed 128-bit cell. `wrapping { ... }` gives signed `+`, `-` and `*` the
  wrapping semantics that unsigned arithmetic has everywhere.
- `doubleA.B` is a naming leftover from the specification's custom-format floats: the parameters
  are validated (`A >= 1`, `B >= 2`, `A + B <= 126`) and kept in the type's identity, but storage
  and arithmetic are plain binary64 (64-bit IEEE double), not a 1+A+B bit format.
- Aggregate `<` needs an `lt` method; without one it is rejected, because field order is
  arbitrary and byte order is not what "smaller" means. `==` and `!=` compare storage bytes,
  unless the type declares `eq` and `ne`.
- VM memory is a reserved address range, not a lookup table. One region is reserved from the
  operating system at start-up and pages are committed inside it on first touch, so a VM
  address is a host address plus a fixed offset. `ACVM_DEBUG_MEMORY=1` reports which mode the
  run got: when the reservation fails -- an address already taken, a hardened runtime that
  refuses fixed mappings -- every access falls back to the paged store this replaced, which is
  correct but slower. `ACVM_FORCE_PAGED_MEMORY=1` selects the fallback deliberately, and the
  test suite is run both ways. `ACVM_NO_INLINE_CALLS=1` keeps a compiled call going through the
  C++ helper instead of the inline sequence, which is how the two were compared.
- The JIT compiles a subset. String literals, aggregate copies, `GLOBAL_ADDR`, `TRAP`, the
  fused array load, scalar `double` arithmetic, `LOAD`, the fused global access, and the
  builtins `print` / `eprint` / `log`, `alloc` / `alloc0` / `tryAlloc`, `free`, `itoa`,
  `ftoa` and `assert` are lowered, as are `CONCAT`, `POW` and `MEM_EQ` through bridge calls to
  the interpreter's own implementations. Other builtins, indirect calls and `library` calls
  whose arguments are not all scalars are hand-off points, so a function is compiled up to the
  first of these and interpreted from there.
- **A builtin's operands have to be retaggable, which is what sets that list.** The three
  output builtins carry their operand's memType in the instruction; `alloc` and `itoa` take
  integers, `free` a pointer, `ftoa` a double, and the bridge knows which by name. A builtin
  whose operand could be a string or a struct has no such table in the bytecode, and a wrongly
  tagged address reads as an empty string rather than failing -- so those stay handed over
  until the bytecode records the type.
- **A hand-off refuses the whole function.** That is deliberate -- see the note on partial
  compilation -- and it is why an unsupported instruction in the middle costs more than the
  instruction: `sieve` was 5.6× behind CPython because of one `alloc` in its first statement.
  The refusal message names the instruction and, for a builtin, which one.
- Aggregate returns are supported: a struct result is the address the caller supplied, passed to
  the callee as a hidden first parameter and handed back in a register.
- Scalar `double` covers load, store, add, subtract, multiply, divide, compare and conversion in
  both directions -- before it existed any function containing a float literal was refused
  outright, because the literal is usually the first instruction and a refusal at the first
  instruction refuses the function.
- The interpreter is the fallback and the definition of correct behaviour, which means a new
  fused instruction is a change to both tiers: if the JIT is not taught it, a compiled loop
  silently loses the fusion and runs interpreted.
- `--jit` is disabled while `--adb` is attached: compiled code has no instruction-level address
  mapping, so a breakpoint inside it cannot stop execution.
- A program declaring a `process` keeps its entry function interpreted, because compiled code
  cannot yield and completion of `main` terminates the run.

Not implemented:

- **constraints on generic type parameters** (`T: Comparable`). A generic function is checked
  per instantiation, so `maxOf<T>` used with a struct that has no `>` fails *at the call* --
  the error names the operator and a note names the instantiation (`while instantiating
  'maxOf<P>', which this call requires`) -- but the requirement is nowhere in `maxOf`'s
  declaration, so it cannot be read without trying.
- **operator overloading as a general protocol.** The fixed method names (`add`, `sub`, `mul`,
  `div`, `mod`, `band`, `bor`, `bxor`, `shl`, `shr`, `eq`, `ne`, `lt`, `le`, `gt`, `ge`) are
  the whole list; there is no `operator` spelling, no overloading for `int + T`, and `&&` / `||`
  are deliberately not overloadable.
- **tail calls to a `library` function.** An external call is marshalled by the interpreter and
  returns into the caller's frame, so `return ext(...)` keeps its frame. Everything else in tail
  position reuses one -- including mutual recursion, which reads the target from the compile
  cache at run time and falls back to a real call the first time a callee is still being built.

### Recursion depth

`--max-depth <n>` sets how deep a call chain may go. The default is 10 000, the ceiling is
65 536, and both tiers enforce the same number -- a program that runs out says so rather than
dying, and says the same thing whichever tier ran it.

That last clause is now tested rather than asserted, and getting there took five fixes. Two of
them were the promise itself being false:

- **The compiled tier refused one frame early.** Its count already includes the frame being
  entered, because the caller's inline call sequence increments it before the jump; comparing
  that against the limit with `>=` stopped at `limit - 1` where the interpreter stops at
  `limit`. Measured with `--max-depth 8` and a function printing its level on entry: the
  interpreter printed seven numbers, `--jit` printed six. Silent, in every program that
  recursed to the limit.
- **The two tiers described the same condition differently.** Compiled code carried a static
  string -- `call depth exceeded (unbounded recursion?)` -- where the interpreter named the
  limit and the function. Neither the count nor the name was there, so a reader could not tell
  a runaway recursion from a setting that was merely too low.

`tests/depth_trap_check.ax` and `tests/stack_trap_check.ax` pin both, as *failing* programs:
they are the first entries in the differential suite to set `EXPECT_RC`, which had existed for
this purpose and had no user. The depth case uses mutual recursion and prints its level,
because a message alone names the limit -- a number an off-by-one does not change -- and the
function name only varies with the parity of the frame reached.

The other three were about the limit never having been the frame array:

- **The native stack was the real limit.** Each active VM frame is also a native frame, about
  800 bytes of return address, saved registers and slots, so Windows' 1 MB default stack was
  gone at roughly 1 500 frames -- long before the 10 000 frame count. `--jit` died with
  `0xC00000FD` and no message. The executable now reserves 64 MB, which covers the ceiling;
  reserve is address space, and a program that recurses ten deep commits 4 KB of it.
- **A frame count that is no longer a constant.** Generated code compares against a value it
  loads, not an immediate, so `--max-depth` works in compiled code too.
- **A prologue check on the stack itself**, so a recursion the frame count allows but the stack
  does not is a trap that names the problem instead of an access violation.

Tail calls reuse one frame whether the callee is this function or another one, so
`count(1000000, 0)` and a mutual pair a million deep both run at one frame. This paragraph used
to say that mutual recursion grew both stacks and that "what is still missing is eliminating
those calls" -- that stopped being true when cross-function `TAIL_CALL` landed, and the note was
left behind. The one call that still keeps its frame is a tail call to a `library` function,
because the FFI marshals into the caller's frame.

### How much stack a process gets

`main` and the declared `process` functions divide one 512 MB region evenly, so the bound is a
property of the module rather than a constant:

| declarations | bytes each |
|---:|---:|
| 0 | 128 MB (capped at half the 256 MB page budget) |
| 1 | 256 MB, capped to 128 MB |
| 8 | 56.9 MB |
| 31 (the maximum) | 16 MB |

Before this, the bound and the gap between processes were the same 16 MB constant. That made
"divide the region" impossible and hid two real overlaps: declared process 3 started exactly at
the first worker's stack, and the three scratch stacks used by events and `parallelFor` were
worker slots 9, 10 and 11. `sync_check.ax` declares twenty processes and had been running on top
of the worker region for as long as that test has existed. The regions are now disjoint by
construction -- declared stacks `0x1000'0000..0x3000'0000`, workers `0x3000'0000..0x4000'0000`,
scratch `0xB000'0000` -- and more than 31 declarations is refused instead of silently overlapping.

The cap is half the page budget rather than all of it so that both limits stay reachable: a
program that recurses itself to the stack bound still has half the budget for heap and arena, and
a program that allocates past the budget still reports memory rather than recursion. A bound at
the full budget would never fire -- the memory cap would arrive first and the message would not
say the program recursed.

Growing it also uncovered a crash rather than causing one. `PageStore::get` substitutes a scratch
page once the budget is hit instead of returning null, which the interpreter tolerates because it
checks `memoryExhausted()`; `frameHost` now owns that decision too, because the compiled call
sequence writes through what it returns while the body it jumps into addresses locals from
`memory.base`. A 32 KB frame 8 192 deep is exactly 256 MB, and that shape used to exit with
`0xC0000005` and no message.

### `-mxm`: the budget, and the silence it exposed

`-mxm <size>` sets the page budget, with an optional `K`/`M`/`G` suffix: `-mxm 128M`. The default
is 256 MB, and the stack bound is half of whatever the budget is -- one number, so lowering one
lowers the other.

| `-mxm` | budget | stack per process (no `process` declared) |
|---|---:|---:|
| default | 256 MB | 128 MB |
| `128M` | 128 MB | 64 MB |
| `4M` | 4 MB | 2 MB |

Making the budget a run-time setting is what revealed that **the compiled tier never enforced
it**. `storeThroughPointer` and `readThroughPointer` return a bool, and the branch that handled
`false` exited without setting a message -- and worse, the write itself *succeeded*, because
`PageStore::get` hands back a scratch page once the cap is hit rather than returning null. So a
compiled program that walked a pointer past the budget wrote into that scratch page, printed
nothing, and exited 0:

```
$ acvm run write_past_budget.ax -mxm 1M
[interp] allocation failed: the program touched more than 1 MB of memory (...)
[--jit]  (no output, exit 0)
```

`writeBytes` and `readBytes` now report exhaustion as failure, so the helpers fail and the call
site names the reason. Two things follow from that, and both are tested: the budget is
enforceable compiled, and the trap message names the budget the run was started with. The text
lives in a fixed buffer because generated code bakes its *address*, so `-mxm` rewrites the
contents instead of reallocating -- a `std::string` there would have left every compiled trap
pointing at freed memory, and only after somebody used the option.

### A test that passed while asserting nothing

`tests/compare_jit.cmake` compares the two tiers with each other, which cannot tell *which*
limit fired: when the stack bound stopped following the budget, both tiers happily reported "the
program touched more than 4 MB of memory" for a program that was plainly recursing, agreed with
each other, and passed. `EXPECT_RC=1` was satisfied by any failure at all.

`-DEXPECT_ERR_CONTAINS=<substring>` now pins the failure the test exists for. It is checked
against the interpreter's stderr before the two-tier comparison runs, so a test named
`mxm_stack_check` can no longer be satisfied by the memory cap.

`vector T` is now implemented as sugar for `Vec<T>` from `container.ax`: it resolves to that
type, so it needs the module imported, and `v[i]`, `v[i] = x` and `for x in v` work through
`at` / `setAt` and the container's own layout.

## License

MIT. See [`LICENSE`](LICENSE).
