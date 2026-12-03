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
  allocation, single-exit functions via `eof`, and cooperative scheduling with
  compiler-inserted safe points.
- **Two execution tiers.** An interpreter that defines the semantics, and an optional
  x86-64 baseline compiler (`--jit`) that is validated against it differentially.

## Implementation size

| Layer | Lines |
|---|---:|
| Compiler and VM (`src/`, `include/`) | 28,994 C++ |
| Standard library and extra modules (`stdlib/`, `extralib/`) | 21,132 Axiom, 7,692 C |
| Tests (`tests/`) | 10,247 Axiom, 3,192 C++ |
| Examples (`examples/`) | 3,599 Axiom |
| Tooling and editor support | 229 Axiom, 1,147 C/C++ |
| **Axiom total** | **35,207** |
| **C/C++ total** | **41,025** |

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

# A GUI program, packaged into one self-contained executable:
acvm run examples/logview.ax                          # the log viewer, from source
apack examples/logview.ax -o dist/LogView --name LogView --single
acvm run   examples/quicksort_max.ax --jit            # compile functions to machine code
acvm run   examples/quicksort_max.ax --stats-detail   # per-opcode instruction counts
acvm ir    examples/tour.ax -O2                       # disassemble after optimizing
```

### Inspection and scaffolding

```bash
acvm size examples/tour.ax          # bytecode size per function, largest first
acvm doc  stdlib -o docs/api.md     # Markdown reference from comments
acvm test tests                     # run every *_check.ax in a directory
acvm init myproject                 # project skeleton
```

`size` ranks functions by bytecode size. `doc` parses the source rather than the syntax tree,
so it operates on files that do not compile. `test` runs each file in a separate process, so a
trapping test does not terminate the suite. `init` writes a program and a test that pass.

### Optimization levels

| Level | Effect |
|---|---|
| `-O0` | None. The instructions IRGen emitted. |
| `-O1` | Local peepholes, unreachable-code removal, jump threading. |
| `-O2` | Default. Also constant propagation and folding, branch resolution. |
| `-O3` | Also store/load forwarding and dead-store removal. |
| `-O4` | Also removes safe points and assertions. **Not semantics-preserving.** |

`-O0` through `-O3` preserve observable behaviour. `-O4` removes safety checks and scheduler
safe points, so programs that depend on preemption or on an assertion firing behave
differently. This is a documented contract, not a defect.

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
| Implicit numeric conversion | none; narrower operands are widened to the wider type | implicit promotions |
| Function body terminator | `eof: pass;` | `}` |
| Statement terminator | `;` required; function bodies do not end with one | both |
| Aggregate comparison | `==`/`!=` only; `<` on an aggregate is a compile error | not applicable |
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
| ACVM interpreter | 101.0 ms | 2.3× slower | 33× slower |
| ACVM `-O2 --jit` | 12.6 ms | 3.6× faster | 4.1× slower |
| CPython 3.13 | 44.9 ms | — | 14.5× slower |
| C++ `-O0` (clang) | 4.2 ms | 10.7× faster | 1.35× slower |
| C++ `-O2` (clang) | 3.1 ms | 14.5× faster | — |

Run-to-run variation is 2–5%; ratios are accurate to two significant figures.

The interpreter is within 2.3× of CPython on a pointer-heavy program. `--jit` places it 3.6×
ahead of CPython and 4.1× behind unoptimized C++. The remaining gap to C++ follows from absent
inlining, from register allocation limited to a few pinned slots, and from a call that traverses
one C++ frame per invocation.

### Primitives

Each is one construct in a loop, which is what makes them useful for judging a change to the
compiler: the instruction count is the workload.

| Benchmark | Interpreter | `-O2 --jit` | `-O4 --jit` | CPython 3.13 | `-O2` vs CPython |
|---|---:|---:|---:|---:|---:|
| empty loop | 396.0 ms | 97.1 ms | 91.9 ms | 973.8 ms | 10.0× faster |
| integer arithmetic | 490.6 ms | 23.2 ms | 22.3 ms | 463.3 ms | 20.0× faster |
| branch-dense | 889.7 ms | 68.1 ms | 70.4 ms | 756.8 ms | 11.1× faster |
| array walk | 125.6 ms | 19.9 ms | 18.8 ms | 128.1 ms | 6.4× faster |
| string search | 490.1 ms | 21.8 ms | 22.3 ms | 51.1 ms | 2.3× faster |
| hash set | 99.6 ms | 24.6 ms | 21.1 ms | 48.2 ms | 2.0× faster |
| double accumulation | 245.2 ms | 12.4 ms | 12.6 ms | 157.1 ms | 12.7× faster |
| recursion (`fib 10` × 300,000) | 2784.6 ms | 1025.8 ms | 1052.5 ms | 1871.3 ms | 1.8× faster |
| quicksort (50,000 ints) | 101.0 ms | 12.6 ms | 13.8 ms | 44.9 ms | 3.6× faster |

### Whole programs

The nine above are each one construct repeated, and they all fit in L1 and print after the work.
These five do a program's work, and two of them exist because they caught what the others could
not.

| Benchmark | Interpreter | `-O2 --jit` | CPython 3.13 | `-O2` vs CPython | What it does |
|---|---:|---:|---:|---:|---|
| wordcount | 154.8 ms | 12.8 ms | 41.1 ms | 3.2× faster | scan text into a hash map |
| sieve | 930.4 ms | 991.7 ms | 175.1 ms | **0.18× — 5.6× slower** | 2M-flag Sieve of Eratosthenes |
| matrix | 1586.6 ms | 96.6 ms | 275.7 ms | 2.9× faster | three 120×120 multiplies |
| nqueens | 7099.0 ms | 642.6 ms | 2332.6 ms | 3.6× faster | backtracking over shared state |
| strbuild | 348.3 ms | 345.5 ms | 46.4 ms | **0.13× — 7.5× slower** | 200,000 integers formatted and read back |

**`sieve` and `strbuild` do not measure Axiom's speed. They measure a gap in what can be
compiled, and they are in the table because that gap is real.** `alloc` and `itoa` are hand-off
points, and a hand-off needs an empty expression stack. `sieve` keeps everything in `main` and
opens with `alloc(...)`, so nothing compiles: 112.9M instructions at interpreter speed. Moving
the allocation into a one-line helper makes `main` compilable and takes it from 1025 ms to
171 ms — against 175 ms for CPython. `strbuild` is the other half: `main` compiles, reaches the
`itoa` inside the loop, bails, and the remaining 200,000 iterations run interpreted.

Fixing this means lowering `alloc` and `itoa`, which needs an argument-type table the bytecode
does not carry for them — the same problem `print` did not have, because `IRGen` records a
memType for `print` and nothing for these. Until then the honest reading is that Axiom is fast
on code the compiler accepts and interpreter-speed on the rest, and `sieve` shows which shape
of program falls on the wrong side.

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
| empty loop | 396.0 ms | 97.1 ms | 4.1× |
| integer arithmetic | 490.6 ms | 23.2 ms | 21.1× |
| array walk | 125.6 ms | 19.9 ms | 6.3× |
| recursion (`fib 10` × 300,000) | 2784.6 ms | 1025.8 ms | 2.7× |
| `examples/quicksort_max.ax` | 101.0 ms | 12.6 ms | 8.0× |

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

| Directory | Contents |
|---|---|
| `stdlib/` | `algorithm`, `container`, `map`, `hash`, `sync`, `time`, `str`, `set`, `vec`, `astl`, `random`, `test` |
| `extralib/` | `json`, `xml`, `yaml`, `toml`, `ini`, `csv`, `http`, `net`, `inflate`, `deflate`, `url`, `regex`, `lemma`, `sha256`, `glob`, `cli`, `value` |

Three modules changed shape once `Func<...>` existed, each having a gap that only a function
value could close:

| Module | Previously impossible |
|---|---|
| `algorithm` | `sortBy(ptr T, int, Func<int, T>)` orders structs by one field, stably. `sort()` knows only the built-in rules, so struct sorting had to be written by hand. Also `minByIndex`/`maxByIndex` and the predicate family `findIf`/`findLastIf`/`countIf`/`anyOf`/`allOf`/`noneOf`. |
| `test` | `testCase(name, body)` registers a case; `testRunAll()` runs the table. A test file no longer ends in a hand-maintained call list where adding a group required editing two places. |
| `cli` | `cliDispatch(a, names, handlers, n, fallback)` matches `cliCommand(a)` against a name table and invokes the handler. |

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

128 tests. Four categories:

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
tools/        verify_tutorial.py and the acvm wrapper
editors/      A TextMate grammar for syntax highlighting, and sample files
brand/        The logo as SVG
```

## Status and known limitations

The implementation follows the Axiom language specification with a documented list of
deviations. The most significant:

- `vector T` is not implemented; `vec.ax` provides an equivalent container.
- `intN` is signed, so `int127` reaches 2^126−1. `int128` is supported as an extension so the
  specification's own example is valid. `unsigned int128` is refused because its maximum does
  not fit the VM's signed 128-bit cell.
- `doubleA.B` parses but is stored as binary64.
- Aggregate `<` is rejected. `==` and `!=` compare storage bytes.
- VM memory is a reserved address range, not a lookup table. One region is reserved from the
  operating system at start-up and pages are committed inside it on first touch, so a VM
  address is a host address plus a fixed offset. `ACVM_DEBUG_MEMORY=1` reports which mode the
  run got: when the reservation fails -- an address already taken, a hardened runtime that
  refuses fixed mappings -- every access falls back to the paged store this replaced, which is
  correct but slower. `ACVM_FORCE_PAGED_MEMORY=1` selects the fallback deliberately, and the
  test suite is run both ways. `ACVM_NO_INLINE_CALLS=1` keeps a compiled call going through the
  C++ helper instead of the inline sequence, which is how the two were compared.
- The JIT compiles a subset. String literals, aggregate copies, `GLOBAL_ADDR`, `TRAP`, the
  fused array load, scalar `double` arithmetic, `LOAD`, the fused global access and `print` /
  `eprint` / `log` are lowered; other builtins, indirect calls and `library` calls whose
  arguments are not all scalars are hand-off points, so a function is compiled up to the first
  of these and interpreted from there. Those three builtins are the only ones whose argument
  type the bytecode records, which is what makes the argument's tag recoverable in the bridge;
  every other builtin's arguments arrive as eight untagged bytes. `alloc` and `itoa` are among
  the ones still handed over, which is what `sieve` and `strbuild` in the table above are
  measuring.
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

Not implemented: tagged variants (`union` with an automatic tag and `match`), operator
overloading, and constraints on generic type parameters (`T: Comparable`).

## License

MIT. See [`LICENSE`](LICENSE).
