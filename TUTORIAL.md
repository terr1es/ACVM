# Axiom — a tutorial

Axiom is a statically typed, compiled language with explicit integer widths, exact overflow
behaviour, value-semantic aggregates, and single-exit functions. This document proceeds from an
empty file through concurrency and the standard library.

Every complete program in this document is executed by `tools/verify_tutorial.py`, and each
stated output is compared line by line. A program that stops producing its documented output
fails that script.

```
python tools/verify_tutorial.py
```

## Contents

| | |
|---|---|
| [0](#0-setup-and-first-program) | Setup and first program |
| [1](#1-types-and-values) | Types and values |
| [2](#2-variables-constants-literals) | Variables, constants, literals |
| [3](#3-operators) | Operators |
| [4](#4-control-flow) | Control flow |
| [5](#5-functions-and-eof) | Functions and `eof` |
| [6](#6-pointers-and-memory) | Pointers and memory |
| [7](#7-aggregates) | Aggregates |
| [8](#8-methods) | Methods |
| [9](#9-generics) | Generics |
| [10](#10-modules-and-native-libraries) | Modules and native libraries |
| [11](#11-concurrency) | Concurrency |
| [12](#12-standard-library) | Standard library |
| [13](#13-errors-and-diagnostics) | Errors and diagnostics |
| [14](#14-writing-efficient-code) | Writing efficient code |
| [15](#15-conventions) | Conventions |
| [16](#16-common-errors) | Common errors |
| [17](#17-cheat-sheet) | Cheat sheet |

## 0. Setup and first program

### 0.1 Build and run

```bash
cmake -S . -B build
cmake --build build -j
acvm run examples/tour.ax
```

`acvm` is copied to `~/.local/bin` during the build, which is normally already on
`PATH`. Pass `-DACVM_INSTALL_COMMAND=OFF` to skip that step.

### 0.2 The smallest program

```axiom
function main():void {
    print("hello, axiom\n");
    eof: pass;
}
```

```
── output ──
hello, axiom
```

Three syntactic properties account for most of the difference from C at first reading:

1. **Statements and declarations end with `;`.**
2. **A function body does not end with `}`.** It ends with `eof: pass;`, which is its only exit
   (see [§5.2](#52-eof-single-exit)).
3. **The return type follows a colon**; there is no leading return-type keyword.

### 0.3 A larger program

```axiom
struct Point {
    int x;
    int y;
};

function distanceSquared(Point a, Point b):int {
    int dx = a.x - b.x;
    int dy = a.y - b.y;
    return dx * dx + dy * dy;
    eof: pass;
}

function main():void {
    Point origin = {0, 0};
    Point p = {3, 4};
    print(distanceSquared(origin, p));
    print("\n");
    eof: pass;
}
```

```
── output ──
25
```

`StructName = {…}` initialises positionally; `p.x` reads a field. The struct is a value:
passing `Point` to a function copies eight bytes.

## 1. Types and values

### 1.1 Integers: the width is in the name

```axiom
function main():void {
    int8   a = 127;                  // 1 byte
    int16  b = 32767;                // 2 bytes
    int    c = 2147483647;           // int32, the default
    int64  d = 9223372036854775807;  // 8 bytes
    int128 e = 1;                    // 16 bytes

    // sizeof takes a type, not a variable: sizeof(a) is an error.
    print(sizeof(int8));  print(" ");
    print(sizeof(int16)); print(" ");
    print(sizeof(int));   print(" ");
    print(sizeof(int64)); print(" ");
    print(sizeof(int128)); print("\n");
    eof: pass;
}
```

```
── output ──
1 2 4 8 16
```

- `int` is `int32`, always. It does not depend on the platform.
- Any width from 2 to 128 is legal, including widths that are not multiples of 8
  (`int4` occupies one byte and is masked on write).
- **All `intN` are signed**, so `int8` is −128..127.

```axiom
function main():void {
    unsigned int32 mask = 4294967295;   // 0 .. 2^32-1
    print(mask);
    print("\n");
    eof: pass;
}
```

```
── output ──
4294967295
```

`unsigned int128` is refused: its maximum (2^128−1) does not fit the signed 128-bit cell
the VM carries every scalar in. Use `int128` for the signed range, or `unsigned int127`
for up to 2^127−1.

### 1.2 Floats

`float` is `float32`, `double` is `float64`. `float16` exists. `doubleA.B` is accepted
syntactically but stored as binary64 — there is no custom exponent/mantissa encoding.

### 1.3 char and bool

`char` is **2 bytes** (UTF-16 code units, so it can hold a BMP code point). `bool` is
1 byte and holds `true` / `false`.

Neither is a number: `bool + int` is a type error, and `char` does not mix with integers
without a cast. This is deliberate — in C, `'a' + 1` quietly produces a number.

### 1.4 string

A `string` is an immutable byte string: a pointer plus a length. `length` is a property,
not a method, and concatenation with `+` allocates.

**Indexing yields the byte at that offset, as a `char`.** `s[0]` is `'a'` for ASCII text,
and the first byte of the encoding for anything else — `"中"[0] as int` is `0xE4`, not the
character. Elements are read-only: a string is a byte buffer, a `char` is two bytes wide,
so storing through `s[i]` would overwrite the neighbouring byte. Character access is
`str.charAt(s, i)`, and `str.codePointAt(s, i)` when the text may contain an emoji.

```axiom
function main():void {
    string s = "axiom";
    print(s.length);            // 5, in bytes
    print(" ");
    print(s[0] as int);         // 97, the byte 'a'
    print(" ");
    print(s[1] == 'x');         // true -- s[i] compares against a char literal
    print(" ");
    print(s + "!");             // axiom!
    print("\n");
    eof: pass;
}
```

```
── output ──
5 97 true axiom!
```

Comparing strings with `==` compares contents, not pointers. `String` values are
compared by bytes; `s == "axiom"` is true for any equal content.

`+=` appends, and takes anything `+` can render — another string, an `int`, a `char`, a
`bool`. It is the only compound operator defined for a string: `s -= "x"` is rejected.

```axiom
function main():void {
    string line = "";
    line += "count=";
    line += 3;
    line += ", first=";
    line += 'A';
    print(line);                // count=3, first=A
    print("\n");
    print(line.length);         // 16
    print("\n");
    eof: pass;
}
```

```
── output ──
count=3, first=A
16
```

For text built in a loop, `+=` allocates a new string each time. The builder in `str` is
private, so fill a `char` buffer and finish with `makeString` when the length is known in
advance — that is what `readLineInto` does. Write it through a byte view: a `char` buffer
holds two bytes per element and `makeString` reads them packed, so `buf[n] = c` is not the
same as writing byte `n`.

### 1.5 void and null

`void` is the absence of a value. `null` is a literal of its own type: convertible to any
`ptr T`, not dereferenceable, and not arithmetic. Comparisons against it are safe.

```axiom
function main():void {
    ptr int p = null;
    print(p == null);           // true
    print("\n");
    eof: pass;
}
```

```
── output ──
true
```

### 1.6 Type overview

| | Spelling |
|---|---|
| Integers | `int` (=`int32`), `int2`..`int128`, `unsigned intN` (N ≤ 127) |
| Floats | `float16`, `float32`, `float64`, `float`, `double`, `doubleA.B` |
| Others | `char`, `bool`, `void`, `string` |
| Pointers | `ptr T`, stackable: `ptr ptr int` |
| Arrays | `T[N]` |
| Tuples | `(T1, T2, …)` |
| Named | `struct`, `union`, `enum` |
| Missing | `vector T` — use the `vec` module instead |

## 2. Variables, constants, literals

### 2.1 Declarations put the type first

```axiom
function main():void {
    int count = 0;              // explicit type, initialiser
    int copy = count;           // a copy, always
    count = 5;
    print(count); print(" "); print(copy); print("\n");
    eof: pass;
}
```

```
── output ──
5 0
```

Reading a variable that may not have been assigned on every path is a **compile error**,
not undefined behaviour:

```axiom
int x;
print(x);       // error: variable 'x' may be used before initialisation
```

Give it a value at the declaration: `int x = 0;`.

### 2.2 const

`const` is runtime-immutable: assigned once, may depend on runtime values, cannot be
reassigned.

```axiom
function main():void {
    const int limit = 10;
    print(limit);
    print("\n");
    eof: pass;
}
```

```
── output ──
10
```

### 2.3 comptime

`comptime` is a compile-time constant: it must be evaluable during compilation, and it
can be used where a value is required at compile time.

```axiom
comptime int SCALE = 4;

function main():void {
    print(SCALE * 3);
    print("\n");
    eof: pass;
}
```

```
── output ──
12
```

### 2.4 Literal type inference

An integer literal takes the type its context requires, and is checked for range **for
that type**. There is no "everything is int until proven otherwise" phase.

```axiom
function main():void {
    int8 small = 100;          // fits, fine
    int64 big = 100;           // also fine, same literal
    print(small); print(" "); print(big); print("\n");
    eof: pass;
}
```

```
── output ──
100 100
```

A literal that fits nowhere in its context is an error, and the message quotes the value
in full — including values wider than 64 bits:

```axiom
int8 tooBig = 200;      // error: constant '200' is out of range for 'int8'
```

Suffixes pick a type explicitly: `42i64`, `0xFFu8`, `3.5f`, `1.5d`, and `…i128` for
values above 2^63−1 that a plain literal cannot express.

## 3. Operators

### 3.1 Overview

| Group | Operators |
|---|---|
| Arithmetic | `+ - * / %` |
| Comparison | `== != < <= > >=` |
| Logical | `&& \|\| !` |
| Bitwise | `& \| ^ ~ << >>` |
| Assignment | `= += -= *= /= %= &= \|= ^= <<= >>=` |
| Pointer | `#x` address-of, `@p` dereference |
| Cast | `as` |
| Other | `sizeof(T)`, `alignof(T)`, `?:`, `,` |

### 3.2 No implicit conversion, but width promotion

There is no implicit conversion between different types. There **is** widening inside a
binary operation when the two operand types differ: the narrower operand is promoted to the
wider one. Same-width operands are not promoted — `int8 + int8` stays `int8` (no C-style
integer promotion), so `100 + 100` traps as signed overflow (§4.6).

```axiom
function main():void {
    int32 a = 100;
    int64 b = 200;
    print(a + b);              // promoted to int64
    print("\n");
    eof: pass;
}
```

```
── output ──
300
```

Mixing signed and unsigned is refused rather than silently reinterpreted:

```axiom
int a = 1;
unsigned int b = 2;
print(a + b);       // error: mixed signed and unsigned operands
```

### 3.3 as: a checked conversion

`as` converts between numeric types and **checks the range at runtime**. A narrowing
conversion that does not fit traps instead of truncating.

```axiom
int64 big = 300;
int8 small = big as int8;     // traps: integer overflow, nothing is assigned
```

A conversion that fits is silent:

```axiom
function main():void {
    int64 big = 42;
    int8 small = big as int8;
    print(small);
    print("\n");
    eof: pass;
}
```

```
── output ──
42
```

Pointer casts (`p as ptr int8`, `p as int64`) are allowed and do not check anything.

### 3.4 Pointer arithmetic scales by element size

```axiom
function main():void {
    int a[4] = {10, 20, 30, 40};
    ptr int p = #a[0];
    print(@(p + 2));            // 30, not the third byte
    print("\n");
    eof: pass;
}
```

```
── output ──
30
```

`p + 1` advances by `sizeof(int)`. Pointer difference returns the number of elements, not
bytes.

### 3.5 Short circuit and side effects

`&&` and `||` evaluate left to right and stop as soon as the answer is known, so the
right operand may not run at all. That matters when it has side effects.

## 4. Control flow

### 4.1 if / else

```axiom
function main():void {
    int n = 7;
    if (n % 2 == 0) {
        print("even");
    } else if (n % 3 == 0) {
        print("divisible by 3");
    } else {
        print("other");
    }
    print("\n");
    eof: pass;
}
```

```
── output ──
other
```

The condition must be `bool`. An integer is not a condition — `if (n)` is a type error.

### 4.2 Four kinds of loop

```axiom
function main():void {
    // 1. while
    int i = 0;
    while (i < 2) { print("w"); i++; }

    // 2. three-part for
    for (int j = 0; j < 2; j++) { print("f"); }

    // 3. for-in over a range (half-open), or over an array (by element)
    for k in 0..3 { print(k); }
    int a[2] = {7, 8};
    for x in a { print(" "); print(x); }

    // 4. loop(n): repeat n times, no counter
    loop (2) { print("L"); }
    print("\n");
    eof: pass;
}
```

```
── output ──
wwff012 7 8LL
```

`for i in 0..3` runs with `i` equal to 0, 1, 2 — the upper bound is **exclusive**.

### 4.3 switch: no fallthrough, default last

```axiom
function main():void {
    int n = 2;
    switch (n) {
        case 1: print("one");
        case 2: print("two");
        default: print("other");
    }
    print("\n");
    eof: pass;
}
```

```
── output ──
two
```

There is no fallthrough: exactly one arm runs. `default` must come last, and the compiler
checks that. A missing `default` is allowed; then an unmatched value does nothing.

### 4.4 break, continue, labels

`break` leaves the innermost loop or switch, `continue` starts the next iteration. Both
accept a label to target an outer loop:

```axiom
function main():void {
    outer: for i in 0..3 {
        for j in 0..3 {
            if (j == 1) { continue outer; }
            if (i == 2) { break outer; }
            print(i); print(j); print(" ");
        }
    }
    print("\n");
    eof: pass;
}
```

```
── output ──
00 10 
```

### 4.5 Tuple destructuring

```axiom
function two(): (int, int) {
    return (1, 2);
    eof: pass;
}

function main():void {
    (int, int) t = two();
    print(t[0]); print(" "); print(t[1]); print("\n");

    int x = 0;
    int y = 0;
    (x, y) = two();
    print(x); print(" "); print(y); print("\n");
    eof: pass;
}
```

```
── output ──
1 2
1 2
```

### 4.6 wrapping: overflow that wraps

Signed overflow traps. `wrapping { ... }` is the region where `+`, `-` and `*` wrap at the
type's width instead, for hashing, checksums and any arithmetic that is defined modulo 2^N.

```axiom
function main():void {
    int8 top = 127;
    wrapping {
        int8 wrapped = top + 1;
        print(wrapped); print("\n");
    }

    int wide = 2147483647;
    wrapping {
        int overflowed = wide + 1;
        print(overflowed); print("\n");
    }
    eof: pass;
}
```

```
── output ──
-128
-2147483648
```

It is a region, not a scope: a variable declared inside stays visible after, exactly as in a
bare block. Three limits, each deliberate:

| | Why |
|---|---|
| `+`, `-`, `*` only | `/` and `%` have one overflow (`min / -1`), and answering `min` would hide a mistake |
| signed integers only | unsigned arithmetic already wraps, everywhere |
| not `-O4`-dependent | the wrapping is in the emitted code, not a property of the optimisation level |

Outside the block the same addition traps, which is what makes the block worth having:

```
$ acvm run overflow.ax
runtime error: integer overflow: signed overflow in 'main'
```

### 4.7 match: dispatch on a variant

`match` reads the tag of a `variant` (see [§7.7](#77-variant-tagged-unions)) and binds the
payload. It is checked for **exhaustiveness**: a case left out and no `default` is a compile
error, not a silent fall-through.

```axiom
variant Value {
    Int(int),
    Text(string),
    Nothing,
};

function describe(Value v):void {
    match (v) {
        case Int(n): print("int "); print(n);
        case Text(s): print("text "); print(s);
        case Nothing: print("nothing");
    }
    print("\n");
    eof: pass;
}

function main():void {
    describe(Value.Int(42));
    describe(Value.Text("hi"));
    describe(Value.Nothing());
    eof: pass;
}
```

```
── output ──
int 42
text hi
nothing
```

A `case` may omit the binding (`case Int:`), which is a warning when the case carries a
payload — nothing could read it. `default` is allowed and silences the exhaustiveness rule.

## 5. Functions and eof

### 5.1 Declaration and call

```axiom
function add(int a, int b):int {
    return a + b;
    eof: pass;
}

function greet(string name):void {
    print("hi, " + name + "\n");
    eof: pass;
}

function main():void {
    print(add(2, 3));
    print("\n");
    greet("ax");
    eof: pass;
}
```

```
── output ──
5
hi, ax
```

Parameters are `type name`. **Everything is passed by value**, including arrays and
structs — the whole object is copied. To avoid a copy, pass `ptr T`.

Functions may be called before their definition; declaration order does not matter.

### 5.2 eof: single exit

This is the part of Axiom with no C equivalent. **A function has exactly one exit: its
`eof` block.** A `return` writes the value into the return slot and jumps to `eof`.

```axiom
function find(ptr int data, int n, int target):int {
    for (int i = 0; i < n; i++) {
        if (@(data + i) == target) {
            return i;              // jumps to eof
        }
    }
    return -1;
    eof: pass;                     // the real exit
}

function main():void {
    int a[5] = {4, 8, 15, 16, 23};
    print(find(#a[0], 5, 15)); print(" ");
    print(find(#a[0], 5, 99)); print("\n");
    eof: pass;
}
```

```
── output ──
2 -1
```

Consequences, all of them enforced:

| Rule | Reason |
|---|---|
| No `return` inside `eof` | It is the return |
| No `import` inside `eof` | Nothing may begin after the exit |
| Omitting `eof` means `eof: pass;` | Convention for the common case |
| `eof` holds cleanup only | Other logic there runs on every path, including early returns |
| `eof` is **not** `finally` | A trap aborts the process and `eof` does not run |

`eof` executes when a function returns; it does not execute when the program traps. It is
consequently unsuitable for releasing a resource whose state has to survive a failure.

Because `eof` is the single exit, it is also where a release belongs -- `free` on the fall-through
path leaks the moment somebody adds a `return` above it. An allocation released there is marked
`// ->eof` at the allocation; see the conventions in [§15](#15-conventions).

### 5.3 Recursion

```axiom
function fib(int n):int {
    if (n < 2) { return n; }
    return fib(n - 1) + fib(n - 2);
    eof: pass;
}

function main():void {
    print(fib(10));
    print("\n");
    eof: pass;
}
```

```
── output ──
55
```

`fib` above is not one, because it does work after the calls return -- it adds the two results.
A recursion whose last action *is* the call is a **tail call**, and it runs in constant stack no
matter how deep it goes:

```axiom
function count(int n, int acc):int {
    if (n == 0) { return acc; }
    return count(n - 1, acc + 1);
    eof: pass;
}

function main():void {
    print(count(20000, 0));
    print("\n");
    eof: pass;
}
```

```
── output ──
20000
```

Twenty thousand stacked frames would be twice the default depth limit, so this only prints at
all because `return count(...)` reuses the frame instead of stacking on top of it -- the call
chain is one frame deep, and `--max-depth` is irrelevant to it.

The elimination needs everything to line up, and a `return` that does not qualify simply grows
the frame stack as before:

- the operand is a call and nothing else -- `return f(x) + 1` has work to do after `f` returns;
- every argument is a scalar passed by value, and none of them takes an address (`#local`),
  because the frame those would point into is the one being replaced;
- the callee returns neither an aggregate nor a different type than this function does;
- the function has no `eof` body and no `arena` scope, both of which have to run on the way out.

`eof: pass;` is still an empty cleanup and keeps the tail call; `eof: free(buf);` does not.

The call does **not** have to be to the same function. A tail call to a different one reuses the
frame too, which is what makes mutual recursion flat:

```axiom
function isEven(int n):bool { if (n == 0) { return true; }  return isOdd(n - 1); }
function isOdd(int n):bool  { if (n == 0) { return false; } return isEven(n - 1); }

print(isEven(1000000));   // one frame deep
```

A cross-function tail call is not a jump with a name known at compile time, because the callee
may not have been built yet -- a program can define its functions in any order, and one of them
may sit behind a refusal. So the bytecode carries the callee's index and the compiled code reads
the entry address from the compile cache at run time, falling back to a real call when the slot
is still zero. The first call into a chain therefore builds one frame; after that the whole
chain runs at one frame.

The one call that still keeps its frame is a tail call to a `library` function: the FFI
marshals the arguments and returns into the caller's frame, so there is no frame to reuse.

Recursion that is not in tail position grows the frame stack, and how far it may go is a run-time
setting: `--max-depth <n>`, default 10 000, at most 65 536. Running out is a trap that names the
depth, in both tiers. The stack is reserved for the maximum, so raising the setting costs nothing
until the recursion actually goes that deep.

## 6. Pointers and memory

### 6.1 Taking and using an address

```axiom
function main():void {
    int value = 41;
    ptr int p = #value;        // address of
    @p = @p + 1;               // dereference to read and write
    print(value);
    print("\n");
    eof: pass;
}
```

```
── output ──
42
```

`#x` is address-of; `@p` is dereference. There is no `&` / `*` pair as in C — the
characters were needed elsewhere, and `#` / `@` are visually distinct from multiplication.

### 6.2 Pointers into arrays

```axiom
function sumAll(ptr int data, int n):int {
    int total = 0;
    for (int i = 0; i < n; i++) {
        total += @(data + i);
    }
    return total;
    eof: pass;
}

function main():void {
    int a[5] = {1, 2, 3, 4, 5};
    print(sumAll(#a[0], a.length));
    print("\n");
    eof: pass;
}
```

```
── output ──
15
```

**Arrays do not decay.** Passing `a` copies the array; passing `#a[0]` plus a length
gives the callee a view of it. `@(p + i)` is not bounds-checked, `a[i]` is.

### 6.3 Heap allocation

`alloc` takes memory from the program's heap and `free` gives it back. The heap is a block list:
a freed block is reused when a later request fits it, and adjacent free blocks are merged.

```axiom
function main():void {
    ptr int buffer = alloc(10 * sizeof(int)) as ptr int;
    @(buffer + 0) = 7;
    print(@(buffer + 0));
    print("\n");
    free(buffer as ptr void);
    eof: pass;
}
```

```
── output ──
7
```

`alloc` returns `ptr void`, which must be cast to the element type. It does **not** zero what it
returns — a block reused from the free list still holds the previous owner's bytes. Use `alloc0`
when the contents have to start at zero:

```axiom
ptr int fresh = alloc0(10 * sizeof(int)) as ptr int;   // ten zeroed ints
```

Neither returns null: a heap that cannot satisfy the request traps, because there is nothing a
program can do about it (see [§13.1](#131-a-failed-allocation-traps)). `tryAlloc` is the form
that answers `null` instead, for sizes read out of a file.

There is no region allocator and `free` is never a no-op. For bulk memory that is released at
once, an arena built on top of the heap is the usual pattern — `extralib/value.ax` has one, and
its "one allocation, one free" shape is what a recursive-descent parser wants.

### 6.4 Prohibited operations

- Dereferencing `null` traps.
- Storing a pointer to a local in a longer-lived structure traps or dangles; the VM does not
  track lifetimes. Pointers are valid only to arena memory or to caller-owned data.
- `ptr` arithmetic on `void` is refused: there is no element size by which to scale.

## 7. Aggregates

### 7.1 struct: C layout, value semantics

```axiom
struct S {
    int a;
    int b;
    int c;
};

function main():void {
    S s = {1};                 // positional; the rest is zero
    print(s.a); print(s.b); print(s.c); print(" ");
    print(sizeof(S)); print("\n");
    eof: pass;
}
```

```
── output ──
100 12
```

- **C layout**: fields in declaration order, each naturally aligned, the whole padded to
  the largest alignment. So `{int8 a; int64 b; int8 c}` is 24 bytes, not 10.
- **Value semantics**: assignment, argument passing and return copy the bytes.
- **No self-containment**: `struct A { A a; };` is an error; `ptr A` is fine.
- **Partial initialisation zero-fills** the rest: `{1}` gives `{1, 0, 0}`.
- The initialiser is positional. There is no `{a: 1}` form.
- The declaration ends with `;`.

### 7.2 enum: weak

```axiom
enum Color { RED, GREEN = 5, BLUE };

function main():void {
    Color c = BLUE;
    print(c); print(" ");
    print(RED); print(" ");

    int raw = c;               // implicit both ways
    Color back = 6;
    print(raw); print(" "); print(back); print("\n");
    eof: pass;
}
```

```
── output ──
6 0 6 6
```

The underlying type is `int` and members are compile-time constants. It is **weak**: it
converts to and from `int` implicitly and `Color c = 99;` is legal. Member names live in
the global scope (`RED`, not `Color.RED`).

### 7.3 union: shared storage

```axiom
union U {
    int i;
    float f;
};

function main():void {
    U u;
    u.i = 65;
    print(u.i); print(" ");
    print(sizeof(U)); print("\n");
    eof: pass;
}
```

```
── output ──
65 4
```

Every member starts at offset 0 and the size is the largest member rounded up to the
widest alignment — the C layout, so a union can cross a native boundary unchanged.
Reading a member that was not the last one written is a reinterpretation of those bytes,
not an error; that is the point of the type.

### 7.4 Arrays

```axiom
function main():void {
    int a[4] = {10, 20, 30, 40};
    print(a.length); print(" ");
    print(a[2]); print(" ");

    for x in a { print(x); print(" "); }
    print("\n");

    a[1] = 99;
    print(a[1]); print("\n");
    eof: pass;
}
```

```
── output ──
4 30 10 20 30 40 
99
```

- The **length is part of the type**: `int[3]` and `int[4]` are different types and do not
  assign to each other.
- Indexing is bounds-checked; `@(p + i)` is not.
- Arrays do not decay to pointers.

The bounds check is part of the access, not something the compiler emits around it. When the
array is a global and the index a variable, `buf[i]` compiles to one instruction -- the load,
the check and the scaling folded together -- which is what keeps an array walk within a factor
of two of CPython instead of a factor of six. Pointer arithmetic has no check to fold, which is
why `@p` remains the faster form for a sequential walk: see [14](#14-writing-efficient-code).

### 7.5 Tuples

```axiom
function main():void {
    (int, string) pair = (7, "seven");
    print(pair[0]); print(" "); print(pair[1]); print("\n");
    eof: pass;
}
```

```
── output ──
7 seven
```

Access is by **index**, `t[0]`; `t.0` is not supported. Tuples suit returning two values
locally. They are a poor public API: in three months nobody remembers what `t[1]` means —
use a struct with named fields.

### 7.6 vector T: a growable array

`vector T` is sugar for `Vec<T>` in `container.ax`. It is the **same type**, not a built-in
one: importing the module is what makes the name resolvable, and the methods are that struct's.

```axiom
function import (return:(container));

function main():void {
    vector int squares;                 // declares an empty vector
    for (int i = 0; i < 5; i++) {
        vecPush(#squares, i * i);
    }
    print(squares.size()); print(" ");
    print(squares[3]); print("\n");

    squares[3] = 100;                   // writes through setAt
    for x in squares {                  // walks data[0..length)
        print(x); print(" ");
    }
    print("\n");
    vecFree(#squares);
    eof: pass;
}
```

```
── output ──
5 9
0 1 4 100 16 
```

The four pieces, and what each costs:

| Spelling | Becomes | Note |
|---|---|---|
| `vector int v;` | `Vec<int> v;` zeroed | the empty state is `{null, 0, 0}`, so no initialiser is needed |
| `v[i]` | `v.at(i)` | bounds-checked by `assert` |
| `v[i] = x` | `v.setAt(i, x)` | needs an addressable `v`; `setAt` takes `ptr self` |
| `for x in v` | `for` over `v.data[0..v.length)` | no call per element |

Indexing is a protocol, not a special case: **any** struct that declares `at` can be indexed,
and one that also declares `setAt` can be assigned through. `at` should take `self` (a copy is
what a read wants) and `setAt` `ptr self`.

`v.at(i)` costs 34 ns an element in compiled code against 6 for `v.data[i]`; that difference is
the `assert`. `Vec<T>::atUnchecked` is the same access without it — a promise, not a check.

### 7.7 variant: tagged unions

A `union` has no tag, so "one of several" means keeping `kind` and the payload in step by hand.
A `variant` is that, with the tag written by the language:

```axiom
variant Shape {
    Circle(int),
    Label(string),
    Empty,
};

function area(Shape s):int {
    match (s) {
        case Circle(r): return r * r;
        case Label(text): return 0;
        case Empty: return 0;
    }
    eof: pass;
}

function main():void {
    print(area(Shape.Circle(5))); print(" ");
    print(area(Shape.Label("x"))); print(" ");
    print(sizeof(Shape)); print("\n");
    eof: pass;
}
```

```
── output ──
25 0 24
```

What the declaration produces is an ordinary struct — `int tag` then a union of the payloads —
so `sizeof`, copying, passing by value and aggregate `==` all behave as they do for any struct.
`Shape` above is 24 bytes: 4 for the tag, 4 of padding, 16 for the payload.

The three things a hand-written struct cannot give you:

| | |
|---|---|
| Construction writes both halves | `Shape.Circle(5)` cannot leave the tag and the payload disagreeing |
| A `case` binds the payload at the case's own type | `case Circle(r)` makes `r` an `int`, not "whichever member was written last" |
| `match` is exhaustive | leaving out a case with no `default` is a compile error |

A case takes **at most one** payload type. Two values are a tuple or a struct:

```axiom
variant Event { Move((int, int)), Quit };
```

A variant takes type parameters the way a struct does, and each distinct argument list is an
independent type with its own tag and payload union:

```axiom
variant Option<T> {
    Some(T),
    None,
};

function show(Option<int> o):int {
    match (o) {
        case Some(v): return v;
        case None: return -1;
    }
    return -1;
}

function main():void {
    Option<int> a = Option<int>.Some(7);
    Option<string> b = Option<string>.Some("x");
    Option<int64> c = Option<int64>.Some(9i64);
    print(show(a)); print(" ");
    print(sizeof(Option<int>)); print(" ");
    print(sizeof(Option<int64>)); print(" ");
    print(sizeof(Option<string>)); print("\n");
    match (b) {
        case Some(v): print(v);
        case None: print("none");
    }
    print("\n");
    eof: pass;
}
```

```
── output ──
7 8 16 24
x
```

The three sizes follow the payload: `int` is 4 bytes and pads the 4-byte tag to 8, `int64` needs
8-byte alignment and comes to 16, and `string` is 16 bytes for 24. `Option<int>` and
`Option<string>` are not the same type, so a payload written into one is not readable through the
other. The reason this matters in practice is recursion — a node that holds a value and points at
the next one:

```axiom
struct ConsCell<T> {
    T head;
    ptr List<T> tail;
};

variant List<T> {
    Cons(ConsCell<T>),
    Nil,
};
```

`ConsCell` exists because a case takes one payload type; without it, `Cons(T, ptr List<T>)` would
need a tuple, which works but cannot be named for reading the two halves apart.

## 8. Methods

Methods are written inside the `struct` body. They take **no storage**: layout is
determined by fields alone, so a struct with methods still crosses a native boundary
unchanged.

```axiom
struct Counter {
    int value;

    // value receiver: works on a copy
    function get(self):int {
        return self.value;
    }

    // pointer receiver: may modify the caller's object
    function bump(ptr self):void {
        self->value = self->value + 1;
    }

    // no receiver: a static-like constructor
    function zero():Counter {
        Counter c = {0};
        return c;
    }
};

function main():void {
    Counter c = Counter.zero();
    c.bump();
    c.bump();
    print(c.get()); print(" ");
    print(sizeof(Counter)); print("\n");
    eof: pass;
}
```

```
── output ──
2 4
```

Rules:

| Rule | Detail |
|---|---|
| Receiver spelling | exactly `self` or `ptr self`; other names are rejected |
| Value receiver | writes are refused: they would modify a copy the caller does not observe |
| Pointer receiver | requires an addressable object; a temporary is rejected |
| Static methods | called as `Type.method(...)`; instance methods as `obj.method(...)` |
| Storage | none — `sizeof` is unaffected by methods |
| Generic methods | not supported; a method inside a **generic struct** is supported |

A struct whose methods mutate through `ptr self` requires initialisation before the first call:
`Counter c = {0};`. Definite assignment applies to methods as to any other write.

### 8.1 Operator overloading

A struct that declares a method named for an operator gets that operator. `a + b` becomes
`a.add(b)`, `a < b` becomes `a.lt(b)`. There is no `operator` keyword: the method name is the
spelling, which is why nothing in the grammar changed.

```axiom
struct Vec2 {
    int x;
    int y;

    function add(self, Vec2 o):Vec2 {
        Vec2 r = {self.x + o.x, self.y + o.y};
        return r;
    }
    function mul(self, int k):Vec2 {
        Vec2 r = {self.x * k, self.y * k};
        return r;
    }
    function eq(self, Vec2 o):bool { return self.x == o.x && self.y == o.y; eof: pass; }
    function lt(self, Vec2 o):bool {
        return self.x < o.x || (self.x == o.x && self.y < o.y);
        eof: pass;
    }
};

function main():void {
    Vec2 a = {1, 2};
    Vec2 b = {3, 4};
    Vec2 c = a + b;
    print(c.x); print(","); print(c.y); print(" ");
    Vec2 d = c * 2;
    print(d.x); print(","); print(d.y); print(" ");
    print(a == b); print(" "); print(a < b); print("\n");
    eof: pass;
}
```

```
── output ──
4,6 8,12 false true
```

The names are the lowercase operator words, and the list is closed:

| Operators | Methods |
|---|---|
| `+ - * / %` | `add` `sub` `mul` `div` `mod` |
| `& \| ^ << >>` | `band` `bor` `bxor` `shl` `shr` |
| `== != < <= > >=` | `eq` `ne` `lt` `le` `gt` `ge` |

Rules:

| Rule | Detail |
|---|---|
| Comparison must return `bool` | it is what the operator means; anything else is refused |
| The receiver may be `self` or `ptr self` | `ptr self` requires the left operand to be a variable |
| A literal on the right adopts the parameter's type | `v * 2` works for `mul(self, int8)` |
| No `eq` means byte equality | a struct compares as storage, as it always did |
| `&&` and `\|\|` are not overloadable | they short-circuit, which a call cannot |
| No reverse form | `2 * v` does not find `v.mul(2)`; write `v * 2` |

Because `>` and `<=` are now definable, a struct can be a sort key:

```axiom
struct Task {
    int priority;
    function gt(self, Task o):bool { return self.priority > o.priority; eof: pass; }
    function le(self, Task o):bool { return self.priority <= o.priority; eof: pass; }
};

sortIndicesByKeyOf(#order[0], #tasks[0], count);
```

## 9. Generics

### 9.1 Generic functions

```axiom
function maxOf<T>(T a, T b):T {
    if (a > b) { return a; }
    return b;
    eof: pass;
}

function main():void {
    print(maxOf(3, 9)); print(" ");
    print(maxOf(2.5, 1.5)); print("\n");
    eof: pass;
}
```

```
── output ──
9 2.5
```

Instantiation is per (template × type): one copy of the code per combination used. For
the handful of types a template is normally used with, that cost is far below the
repetition it saves.

### 9.2 Generic structs

```axiom
struct Pair<T> {
    T first;
    T second;

    function sum(self):T {
        return self.first + self.second;
    }
};

function main():void {
    Pair<int> pi = {10, 20};
    print(pi.sum()); print(" ");

    Pair<double> pd = {1.5, 2.5};
    print(pd.sum()); print(" ");
    print(sizeof(Pair<int>)); print("\n");
    eof: pass;
}
```

```
── output ──
30 4 8
```

### 9.3 A generic struct as a function parameter

A generic struct can be passed to a generic function, by value or through a pointer, and the type
arguments are inferred from it:

```axiom
struct Grow<T> {
    ptr T data;
    int length;
    int capacity;

    function at(self, int index):T {
        return self.data[index];
    }
};

function sumOf<T>(Grow<T> items, int count):int {
    int total = 0;
    for (int i = 0; i < count; i++) {
        total = total + (items.at(i) as int);
    }
    return total;
}
```

`T` is solved from the argument's instantiation: `Grow<int>` binds `T` to `int`. Nesting works
too — `Box<Box<T>>` binds `T` from the inner argument — and a parameter that appears both inside
the struct and on its own has to be the same type in both places.

This is what a typed container needs, and its absence is why `stdlib/map.ax` carries four
hand-written key/value combinations and `stdlib/vec.ax` is addressed by byte rather than by type.
Methods inside a generic struct always worked; it was the free function that could not take one.

### 9.4 Explicit type arguments

Inference reads a template's type parameters off its arguments. That leaves one shape it cannot
reach: a type parameter that appears only in the return type.

```axiom
function vecNew<T>(int capacity):Vec<T> { ... }
```

`capacity` says nothing about `T`, so `vecNew(8)` has nothing to infer from. The call site says
which instantiation it wants:

```axiom
Vec<int> numbers = vecNew::<int>(8);        // not `vecNew<int>(8)`
```

The `::` is required, and it is not decoration. `vecNew<int>(8)` is indistinguishable from
`vecNew < int > (8)` -- a comparison whose result is compared again -- and the parser has no
scope to ask which reading is meant. `::` makes the type-argument form start with a token
sequence that no expression begins with, so nothing has to be backtracked over and no legal
expression is rejected. Rust's `f::<T>(x)` is the same solution to the same problem.

A written type wins over inference: `sizeof(identity::<int64>(1))` is 8 while
`sizeof(identity(1))` is 4. Giving type arguments to a function that is not generic is an
error, as is the wrong number of them.

### 9.5 No constraints, so operators are checked per type

Axiom has no operator overloading, so what a generic body can do depends on the type it is
instantiated with. There is no `T: Comparable` syntax; the error appears at the operator,
pointing at the line in the template.

```axiom
function sumOf<T>(T a, T b):T {
    return a + b;      // for T = Point: '+' requires a numeric operand
    eof: pass;
}
```

The diagnostic is the design: reporting that a template does not apply to a type, at the operator
that fails, is more useful than requiring constraints to be declared in advance at this
language's current size. The failure names the operator and points into the template body, so a
note is added naming the instantiation the call needed: `while instantiating 'maxOf<Point>',
which this call requires`. A declared constraint (`T: Comparable`) would have caught it earlier
and said it in one place, which is the trade this language has not made yet.

### 9.4 Aggregate operations

`==` and `!=` on aggregates compare storage bytes. `<`, `<=`, `>`, `>=` are **compile errors
unless the type declares the comparison** -- field order is arbitrary, and byte order carries no
meaning for an aggregate, so the language refuses to guess:

```axiom
struct Point {
    int x;
    int y;
    function lt(self, Point o):bool {
        return self.x < o.x || (self.x == o.x && self.y < o.y);
        eof: pass;
    }
    function le(self, Point o):bool { return !(o < self); eof: pass; }
};

Point a = {1, 2};
Point b = {1, 3};
print(a < b);          // true, through lt
```

With `lt` and `le`, a struct also works as a sort key
(`sortIndicesByKeyOf`, [§8.1](#81-operator-overloading)). Without them, compare the field you
mean (`a.x < b.x`) or key the sort on a scalar.

## 10. Modules and native libraries

### 10.1 Importing a module

```axiom
function import (return:(json));

function main():void {
    Doc d = docNew(0);
    ptr Value root = jsonParse(#d, "{\"port\": 8080}");
    if (root == null) {
        print("parse failed\n");
    } else {
        print(valInt(valGet(root, "port"), 0));
        print("\n");
    }
    docFree(#d);
    eof: pass;
}
```

```
── output ──
8080
```

`import (name)` looks for `name.axd` (declarations for a shared library) then `name.ax`
(pure Axiom). Names imported this way are called unqualified.

The `function` keyword is noise for a module list, so the short form is accepted too. Both
normalise to the same declaration, so they can be mixed in one file:

```axiom
import (io, json);                    // short form: a module list
function import (return:(str));       // the long form, same meaning
```

### 10.2 Importing a file by path

```axiom
import "lib/sort.ax";              // statement form
import ("lib/sort.ax");            // parenthesised, also a path
function import (return:("lib/sort.ax"));   // equivalent
```

A quoted string is always a path and an identifier is always a module name, so one token
of lookahead tells the two apart: `import (io);` is a module, `import ("io.ax");` is a
file.

### 10.3 Declaring a module's identity

```axiom
module "json" version "0.1.0";
```

A file-level directive, sibling to `library`. The name must equal the file's own stem and the
version must be `MAJOR.MINOR.PATCH`; both are checked, because package tooling will trust this
string and a stale one would resolve the wrong module silently.

### 10.4 Name collisions across files

| Situation | Behaviour |
|---|---|
| Same signature twice in one file | **error** |
| Entry file vs an imported file | entry file wins (a library helper may be overridden) |
| Two imported files, same signature | **error** — neither is privileged |
| Either side `private`, different files | independent; `private` scopes the name |

The third row is load-bearing: before it was enforced, the winning definition depended on
`import` order, so an unrelated import could replace a function the program depended on, with
nothing at the call site to indicate it.

`private` is file-scoped in the strict sense: other files cannot see the name **and are not
affected by it**. Two libraries may each declare a `private helper` with the same signature.

### 10.5 Calling C

A `.axd` file declares library functions:

```axiom
library "ext";

function nativeSort(ptr int data, int64 count):int64;   // signature only
```

The VM resolves symbols with the platform loader; a call that cannot find its library
traps with `cannot load library`. Arguments and results cross the boundary as 64-bit
values, so widths above 64 bits are not meaningful there.

## 11. Concurrency

Three layers, often confused:

| Layer | Mechanism | Nature |
|---|---|---|
| Scheduling | `process`, `event`, `yield` | **cooperative**, single-threaded round robin |
| Synchronisation | `sync` module | atomics, mutexes, semaphores, channels |
| Real parallelism | `parallel`, `threadpool` | actual OS threads, pure computation only |

### 11.1 Safe points

The interpreter can switch processes only at a **safe point**: a loop back-edge, a
function call or return, or `yield()`. Two adjacent instructions are never interrupted.

This is cooperative, not preemptive. Races are rare and the implementation is simple; the
price is that a loop which never yields starves everything else.

### 11.2 process

```axiom
global int counter = 0;

function process worker():void {
    while (true) {
        counter = counter + 1;
        if (counter >= 6) {
            return;
        }
        yield();
    }
    eof: pass;
}

function main():void {
    loop (20) { yield(); }
    print("counter="); print(counter); print("\n");
    eof: pass;
}
```

```
── output ──
counter=6
```

A `process` has an implicit main loop, so it needs at least one reachable `return`.
Globals are shared. A single read or write of a scalar is atomic; a read-modify-write is
**not** — use `sync` for that.

### 11.3 event: edge triggered

```axiom
function event onThree()(counter == 3):void {
    print("[reached 3] ");
    eof: pass;
}
```

The condition sits in double parentheses and is evaluated at safe points. It fires once
when the condition goes from false to true — edge triggered, not level triggered. An event
body may not reference its own parameters, because the condition is evaluated outside that
scope.

### 11.4 sync

```axiom
function import (return:(sync));

global int counter = 0;

function process worker():void {
    for (int i = 0; i < 1000; i++) {
        atomicAdd(#counter, 1);      // read-modify-write, atomically
        yield();
    }
    eof: pass;
}
```

The core of the module is `atomicAdd`, an atomic load/store pair, `mutex` create/lock/unlock/
destroy, semaphores, and bounded channels.

### 11.5 parallel: OS threads

`parallel` runs a function on a pool of OS threads. It is intended for pure computation: the
body receives no VM services, so no allocation, no safely writable globals, and no printing.

## 12. Standard library

Imported by name; names are unqualified at the call site.

| Module | Contents |
|---|---|
| `algorithm` | `sort`, `sortInts`, `sortInt64s`, `sortFloats`, `binarySearch`, `reverseInts`, `sortIndicesByKey`, and generic forms -- plus `sortBy` / `minByIndex` / `findIf`, which take a key or a predicate as a `Func` |
| `container` | `Vec<T>`, `Map<K, V>`, `Set<T>` -- typed containers, any element and key type. `Vec<T>` is what `vector T` names |
| `map` | `MapIntInt`, `MapIntStr`, `MapStrInt`, `MapStrStr`, and pointer-keyed variants |
| `set` | sets over the same key types |
| `vec` | `ByteVec`: a growable array addressed by byte, which the two modules above are built on |
| `str` | `split`, `replace`, trim, find, case conversion, number formatting |
| `hash` | FNV-1a, CRC-32, xxHash-style hashing over both scalars and bytes |
| `time` | wall clock, monotonic clock, sleep, ISO-8601 parse and format, calendar arithmetic |
| `sync` | atomics, mutexes, semaphores, channels |
| `random` | seeded generator |
| `test` | `testGroup`, `check`, `checkInt`, `checkInt64`, `checkInt128`, `checkString`, `testFinish`, and `testCase` / `testRunAll` for a registered case table |

`container` is the module to reach for when the element type is known:

```axiom
function import (return:(container));

Vec<int> numbers = vecNew::<int>(8);
vecPush(#numbers, 42);
print(vecAt(#numbers, 0));
vecFree(#numbers);

Map<string, int> ages = mapNew::<string, int>(4);
mapPut(#ages, "ada", 36);
int age = 0;
if (mapGet(#ages, "ada", #age)) { print(age); }
mapFree(#ages);

Set<int> seen = setNew::<int>(4);
setAdd(#seen, 7);
print(setContains(#seen, 7));
setFree(#seen);
```

The constructors need `::<...>` because the element type appears only in the return type; see
[§9.4](#94-explicit-type-arguments). Every container owns its storage, so each one wants the
`Free` at the end. `Map` and `Set` keep their keys ascending and look them up by binary search,
which is why a key type has to be ordered rather than hashable -- and since `<` is now definable
for a struct, so is a struct key.

A `vector T` is the same thing under another name ([§7.6](#76-vector-t-a-growable-array)), and
the choice between the two spellings is only about which reads better at the declaration:

```axiom
vector int numbers;                 // empty; vecPush grows it
Vec<int> spelled = numbers;         // the same type, not a copy of a second one
```

`map` and `set` remain for the code that already uses them; both are now a thin façade over
`container`, so neither has its own copy of the search or the growth path. New code should
prefer `container`.

```axiom
function import (return:(algorithm, str));

function main():void {
    int a[5] = {5, 3, 1, 4, 2};
    sort(#a[0], 5);
    for x in a { print(x); }
    print("\n");

    // Splitting returns a list rather than an array: the number of parts is not
    // known until it runs, and array lengths are part of the type.
    SplitList parts = makeSplit("a,b,c", ",");
    print(splitAt(#parts, 1)); print(" ");
    print(splitCount(#parts)); print("\n");
    splitFree(#parts);          // the elements are alloc'd; release them
    eof: pass;
}
```

```
── output ──
12345
b 3
```

### 12.1 Writing tests with the test module

```axiom
function import (return:(test));

function main():void {
    testGroup("arithmetic");
    checkInt(2 + 2, 4, "addition");
    checkInt(6 * 7, 42, "multiplication");
    checkInt128(1, 1, "a 128-bit check");
    testFinish();
    eof: pass;
}
```

```
── output ──
-- arithmetic --
[PASS] addition
[PASS] multiplication
[PASS] a 128-bit check
== 3 passed, 0 failed ==
```

A failing check makes `testFinish` exit non-zero, which is what the test suite relies on.

`testFinish` prints the summary and exits non-zero if anything failed, which is what the
test suite relies on.

## 13. Errors and diagnostics

Axiom has no exceptions, and does not need them. Three mechanisms cover the ground, and the
split between them is a deliberate rule rather than three ways of saying the same thing:

1. **Traps** — an error that leaves the program with nothing valid to continue from. Arithmetic
   overflow, division by zero, an out-of-range `as`, a null dereference, a failed bounds check, an
   exhausted instruction budget, and **a failed `alloc`** all stop the process.
2. **Sentinel returns** — a failure the caller can actually act on: a parser answering `null` for
   a malformed document, a lookup answering `false` for a key that is not there, a file that
   could not be opened.
3. **`assert`** — a condition that must hold; compiled out under `--no-assert` and at `-O4`.

The line between 1 and 2 is not "severe versus mild". It is **whether the caller has a different
thing to do**. There is one heap and no way to compact it, so a program that cannot allocate
cannot continue — that is a trap. A document that does not parse is something a tool prints and
moves past — that is a `null`.

### 13.1 A failed allocation traps

`alloc` returns a pointer, never null. When the heap is exhausted it traps:

```axiom
ptr int8 buffer = alloc(size);      // traps if `size` does not fit
```

This is what keeps the standard library readable. `deflate` used to thread a `bool` back through
eight functions so that a failed `alloc` could surface as "out of memory"; the flag was checked in
about fifty places and no caller ever did anything different with it. With the trap there is
nothing to thread.

When the size comes from outside the program — a length read out of a file — answering instead of
dying is better, and `tryAlloc` is that:

```axiom
ptr int8 bytes = tryAlloc(length);      // null instead of a trap
if (bytes == 0) {
    print("that file is too large");
    return;
}
```

`tryAlloc0` is the zeroing form. A **negative** size traps under both spellings: that is a broken
computation, not a request that could not be met.

The heap occupies `0x4000_0000` up to the arena at `0x8000_0000`, so a single allocation cannot
exceed 1 GB.

```axiom
int a = 2147483647;
int b = a + 1;      // traps: signed overflow in 'main'
```

The trap message names the function and the operation, because locating the overflow only at
program level is not actionable.

`trap` takes an optional message, which replaces the kind in the report:

```axiom
if (index > limit) {
    trap("column index beyond the header");
}
```

```
runtime error: column index beyond the header (in 'parseRow')
```

The function name is appended rather than left out: a message on its own cannot be located in a
program that traps in several places. Write the message for the reader of a failed run, and put
the value that was wrong in it -- there is no formatting, so build the string with `itoa` and
`+` first if it has to carry a number.

Overflow is exact rather than wrapping: each `intN` traps at its own boundary. Unsigned
arithmetic wraps modulo 2^N, as the specification requires.

## 14. Writing efficient code

Axiom executes on an interpreter by default and on a compiler with `--jit`. The two tiers are
rewarded by different properties, so this section is divided accordingly.

### 14.1 Properties rewarded by both tiers

The cost model is instruction count plus per-instruction overhead, in approximate order of
impact:

1. **Move per-element work into C.** The standard library does this: `sort` and its relatives
   take `(ptr T, count)` and operate on the whole array in one call. A million-element loop in
   Axiom costs a million dispatches; the same loop in `stdlib/algorithm.c` costs one.
2. **Walk with a pointer rather than an index.** `@p` and `p++` are one instruction each;
   `data[i]` is a bounds check, a scale and an add. The optimizer fuses `buf[i]` into a single
   instruction when the index is a variable and `buf` a global, but a pointer walk has no
   bounds check to perform at all.
3. **Prefer arrays and pointers to `map`.** Hash lookup is a function call and a probe
   sequence; indexing is an add and a load.
4. **Keep frequently used values in locals.** A local resides in the frame and is loaded
   directly; a global is reached through the globals table.
5. **Avoid allocation inside loops.** `alloc` is cheap per call, but a region is not reclaimed
   until it ends, so a loop that allocates grows memory monotonically.
6. **Do not obstruct the optimizer.** At `-O2` it folds constants, propagates locals, removes
   dead stores and threads jumps. A `comptime` computation the program depends on should be
   confirmed eliminated with `--stats-detail`.

### 14.2 Behaviour of the two tiers

`--jit` compiles a whole function or refuses it; there is no partial compilation and no
re-profiling. What it cannot compile is handed to the interpreter at the instruction it
reached, so the program remains correct and loses only speed.

- **Loops over locals gain most from the JIT.** A loop body in registers is 4–18× faster than
  the same body dispatched.
- **Recursion is compiled, including the calls to itself.** A recursive call reads the callee's
  entry from a slot at run time, because the entry does not exist while the code that calls it
  is being generated. `fib(10)` costs 6.5× less compiled than interpreted.
- **Calls between compiled functions are inlined.** The frame, the argument copy and the
  dispatch are emitted rather than done by the runtime, so a call is a few instructions.

What it cannot compile is a whole function or nothing: there is no partial compilation, so one
unsupported instruction costs the function its compilation and the program its speed. `--jit`
reports the reason, naming the instruction at fault; `ACVM_JIT_DEBUG=1` reports every decision
per function. The remedy is usually to move that operation out of the hot function.

The operations that are lowerable are the arithmetic, comparisons, branches, locals, globals,
indexed loads, calls, and the builtins `print`/`ePrint`/`log`, `alloc`/`alloc0`/`tryAlloc`,
`free`, `itoa` and `ftoa`. Everything else -- string concatenation, the hashing and sorting
intrinsics, the string builtins -- is a hand-off point. That list is what `tests/jit_lowering_check.ax`
pins, because a construct that quietly stops being lowerable turns a benchmark into a slower
correct answer and nothing else notices.

Measured on `examples/quicksort_max.ax` (50 000 integers, one algorithm implemented for four
engines): the interpreter is 2.3× behind CPython 3.13, `--jit` is 3.6× ahead of it, and C++
`-O2` is 4.1× ahead of `--jit`. The measurements and their method are in
[`README.md`](README.md#performance) and [`docs/performance.md`](docs/performance.md).

**Measuring your own loop.** Starting `acvm run` costs about 90 ms -- process, parse, compile --
so timing a whole invocation with a shell timer reports that constant as if it were the loop.
A 2 000 000 iteration loop measures 105 ms that way and 8 ms in truth, which is a factor of ten
in the wrong direction. Take the time inside the program instead:

```axiom
function import (return:(time));

int64 start = timeMonotonicNs();
// ... the work ...
int64 elapsedMs = (timeMonotonicNs() - start) / 1000000;
```

`docs/bench/compare.py` subtracts startup from both sides, which is why its table can be
compared with CPython's. A one-off measurement cannot, and should use the clock above.

The residual gap to C++ is per-dispatch and per-call cost rather than algorithmic: the
quicksort executes a comparable number of operations per element to CPython's bytecode count.

## 15. Conventions

The conventions the codebase follows:

- **Comments state why, not what.** The code states what it does; a comment justifies itself by
  recording the alternative that was rejected, or the failure that forced the design.
- **Record the failure in the comment.** Where a rule exists because something broke, name what
  broke. `// do not merge these: it produced a wrong answer at O2` is more durable than any
  amount of `// careful!`.
- **One blank line between functions**, and a section banner before a group of related ones.
- **Prefer early returns**; they state the exit conditions first.
- **No abbreviations in public names**; `count`, not `cnt`. Loop counters may be `i`.
- **Test names describe behaviour**, not the function under test: `"the false arm when the
  condition is false"`.
- **Mark an allocation whose release waits for the exit.** `// ->eof` on the line that
  allocates, when the matching release is in the function's `eof` block:

  ```axiom
  ptr int temp = alloc((count / 2 + 1) * sizeof(int)) as ptr int;   // ->eof
  ```

  The mark is a comment and nothing reads it at run time; `tools/check_eof_annotations.py`
  does, and `eof_annotation_check` runs it in the test suite. Its only rule is that the mark be
  true: the function must release that variable from `eof`. A mark whose release sits inline, or
  is missing, fails the check -- a lying mark is worse than no mark, because it stops the next
  reader from tracing.

  It earns its keep on distance. In `stdlib/timsort.ax` the allocation and its release are 65
  lines apart, and `eof` is the only exit, so the pairing is real but invisible from either end.
  Most allocations do not need it: of 36 in `stdlib/` and `extralib/`, 22 release inline (a
  temporary used and freed in place) and 10 transfer ownership to the caller. Four wait for the
  exit, and those are marked.

## 16. Common errors

Recorded from observed mistakes:

| Error | Result |
|---|---|
| Omitting `;` after a `struct` | `expected ';' after the struct declaration` |
| Treating `a` as a pointer | The array is copied; pass `#a[0]` with a length |
| `s.length()` | `length` is a property: `s.length` |
| `if (n)` with an integer | The condition must be `bool` |
| Assuming `int` is 64-bit | `int` is `int32`; use `int64` explicitly |
| Assuming C-style promotion (`int8 + int8` → `int`) | Same-width operands stay that width: `int8 + int8` is `int8`, and `100 + 100` traps with `integer overflow`; only mixed-width operands widen (to the wider one) |
| `switch` with fallthrough | Exactly one arm executes |
| Assigning `a` to `b` expecting shared state | Aggregates are values; the copies are independent |
| `<` on a struct | Compile error; compare a field or sort by key |
| Depending on `eof` after a trap | `eof` is not `finally`; a trap skips it |
| Deep recursion | Grows the frame stack, unless the recursion ends in a tail call |
| Reading an uninitialised variable | Compile error, not garbage |

## 17. Cheat sheet

The sheet is a reference rather than a program, so it is fenced as text.

```text
// program
function main():void {
    eof: pass;
}

// types
int x = 1;              int8 a = 1;        int128 w = 1;
unsigned int32 u = 1;   float f = 1.5;     double d = 1.5;
char c = 'A';           bool b = true;     string s = "text";
bit1 flags[8];          bit256 digest = 0;   // packed bits, not a number
ptr int p = null;       int arr[3] = {1,2,3};   (int, string) t = (1, "a");
Func<int, int> f = twice;               // a function value: returns int, takes one

// declaration
int v = 0;              const int k = 1;    comptime int K = 1;
struct S { int a; };    union U { int i; float f; };
enum E { A, B = 5, C }; module "name" version "0.1.0";
variant V { A(int), B(string), C };   // a tagged union; C carries nothing
vector int growable;                  // sugar for Vec<int> (needs container)

// control
if (b) { } else { }
while (b) { }
for (int i = 0; i < n; i++) { }
for i in 0..n { }
for x in arr { }
loop (3) { }
switch (n) { case 1: ; default: ; }
match (v) { case A(x): ; case B(s): ; case C: ; }   // exhaustive over a variant
wrapping { a + b }                    // signed overflow wraps instead of trapping
break; continue; outer: for i in 0..2 { }

// operators
a + b   a % b   a == b   a && b   !b   a << 2   a & b   a ** 2
#value          // address of
@pointer        // dereference
value as int8   // checked conversion
sizeof(S)       alignof(S)      sizeof(T) in a generic

// functions
function f(int a, int b):int { return a + b; eof: pass; }
function g<T>(T a):T { return a; eof: pass; }
Func<int, int, int> op = f;   op(1, 2);      // named as a value, called through it
function h(Func<int, int> k):int { return k(3); }   // passed as a parameter

// struct with methods
struct P {
    int x;
    function get(self):int { return self.x; }
    function set(ptr self, int v):void { self->x = v; }
    function make():P { P p = {0}; return p; }
};

// operator overloading: the method name is the spelling
struct Q {
    int x;
    function add(self, Q o):Q { Q r = {self.x + o.x}; return r; }
    function eq(self, Q o):bool { return self.x == o.x; eof: pass; }
    function lt(self, Q o):bool { return self.x < o.x; eof: pass; }
};
// + - * / %  -> add sub mul div mod      == != < <= > >=  -> eq ne lt le gt ge

// modules
function import (return:(algorithm json str test sync));
import "path/to/file.ax";

// concurrency
global int shared = 0;
function process worker():void { yield(); eof: pass; }
function event onCond()(shared == 1):void { eof: pass; }
atomicAdd(#shared, 1);

// allocation
ptr int buf = alloc(64) as ptr int;
free(buf);

// output
print("text");  print(42);  print("\n");
```
