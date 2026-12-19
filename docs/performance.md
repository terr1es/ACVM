# Dispatch performance

How fast the interpreter runs a program, what was measured, and what is still on the table.

The goal set for this work was CPython 3.13. Twenty benchmarks now, and the answer has two
shapes. Interpreted, the language is ahead on two (`empty` 1.99×, `bits` 1.21×), level on four
(`arith` 1.12×, `switch` 1.05×, `array` 1.03×, `sort` 0.88×), and behind on the other fourteen.
Compiled, it is ahead on nineteen and level on one: `strbuild` at 1.20×, which has read 1.03×,
1.12× and 1.15× in earlier runs of the same harness with no code change, so it is a tie that
happened to land above the band. The summary is in "Where it stands", measured in five
configurations so that each marginal change is attributable to one of them: `-O0` (pure
interpreter, no IR optimization), `-O2` (the default IR optimizer, still interpreted), `-O2
--jit` (c1), `-O2 --jit-c2` (c2, the aggressive backend over the same IR), and `-O4 --jit`.

Two things in this document are worth knowing before reading a number in it. **`-O2` is the
default**, so a column labelled "interpreter" is `-O2` interpreted unless it says otherwise --
an earlier revision conflated the two and charged the optimizer's cost to the interpreter. And
**the startup baseline drifts by 50% with machine load**, so it is resampled per benchmark rather
than measured once; subtracting a stale one made `b_array` read as 1 ms against a real 10 ms.

## Method

Twenty programs, each available in both languages, in `bench/` beside this file. The harness is
`bench/compare.py`; it regenerates every number below from `acvm` and the local CPython, and the
raw output of the run the tables quote is kept as `bench/results-2026-12-12c.txt`.

| benchmark | shape |
|---|---|
| `empty` | `for (int i = 0; i < 50'000'000; i++) { }` |
| `arith` | 5M iterations of two moduli, a multiply, a subtract |
| `branch` | 5M calls of an if-chain classifier on `i % 1000` |
| `switch` | 3M eight-way `switch` dispatches on `i & 7` |
| `array` | 2 000 × 1 000 reads from a 1 000 element array |
| `strings` | 20 000 substring searches over a ~180 character string |
| `hashmap` | 200 000 inserts and 200 000 lookups in a hash set |
| `double` | 2M multiply-adds on doubles |
| `bits` | 4M rounds of `<<`, `>>`, `^` and `&` on a `uint32` |
| `calls` | `fib(10)` called 300 000 times — 53.1M calls |
| `funcs` | 4M calls through a `Func<int, int>` parameter, four callees |
| `objects` | 200 000 three-field structs, ten read/write passes (2.4 MB) |
| `vecgrow` | 2M appends to a `Vec<int>`, then one walk |
| `sort` | 1 000 000 integers through each language's standard library sort |
| `wordcount` · `sieve` · `matrix` · `nqueens` · `strbuild` · `quicksort` | whole programs; their shapes are in "A whole program" below |

Wall-clock is the minimum of eleven runs. **Each benchmark alternates with its own startup
baseline inside the sampling loop**, so a load spike lands on both and cancels in the subtraction
instead of being attributed to the work. That is not a refinement: measuring the baseline once at
the top of the script made several rows wrong, and one of them -- `b_array`, reported as 1 ms
against a real 10 ms -- wrong by 10× in the direction that flatters.

CPython is 3.13.14, run with `-I` so a `sitecustomize` on this machine cannot be timed as part of
the program. Instruction counts come from `--stats` and are exact and reproducible; where the two
disagree about a change, the counts are the ones to believe — the wall-clock numbers move by
±10% between sessions.

A compiled column under 3 ms is marked `?` and should be read as an order of magnitude: five
independent eleven-run minimums of one program spread by 2.2 ms on this machine, so anything
smaller than that is the estimator's own wobble rather than the program's cost.

## Where it stands

Twenty benchmarks: twelve one-construct loops and eight whole programs. `quicksort` is a whole
program rather than a loop but sits in the first group, because it is the one benchmark with a
hand-written C++ twin to give the numbers a scale. Times are milliseconds of work, startup
subtracted.

### One construct in a loop

| benchmark | `-O0` | `-O2` | `-O2 --jit` | `-O2 --jit-c2` | `-O4 --jit` | CPython 3.13 | best vs CPython |
|---|---:|---:|---:|---:|---:|---:|---:|
| `empty` | 2391.2 | 444.7 | 99.4 | 98.1 | 97.8 | 886.5 | **9.07× faster** |
| `arith` | 710.1 | 486.7 | 23.9 | 22.7 | 23.5 | 432.8 | **19.06× faster** |
| `branch` | 1341.2 | 872.5 | 59.2 | 64.4 | 60.7 | 673.9 | **11.39× faster** |
| `switch` | 1194.3 | 454.7 | 37.0 | 37.6 | 36.3 | 434.5 | **11.96× faster** |
| `array` | 237.2 | 119.6 | 10.8 | 7.9 | 10.0 | 116.4 | **14.75× faster** |
| `strings` | 662.8 | 457.4 | 18.9 | 18.9 | 19.6 | 45.1 | **2.39× faster** |
| `hashmap` | 112.8 | 88.4 | 18.5 | 18.5 | 16.9 | 40.5 | **2.40× faster** |
| `double` | 318.1 | 233.0 | 10.6 | 13.2 | 11.7 | 150.3 | **14.20× faster** |
| `bits` | 825.6 | 641.6 | 24.7 | 20.3 | 25.8 | 778.5 | **38.28× faster** |
| `calls` | 6176.5 | 2874.7 | 409.1 | 402.1 | 409.2 | 1808.4 | **4.50× faster** |
| `funcs` | 888.1 | 660.7 | 103.1 | 98.2 | 104.2 | 200.7 | **2.04× faster** |
| `quicksort` | 112.1 | 102.2 | 18.4 | 19.4 | 18.2 | 46.2 | **2.53× faster** |

### A whole program

| benchmark | `-O0` | `-O2` | `-O2 --jit` | `-O2 --jit-c2` | `-O4 --jit` | CPython 3.13 | best vs CPython |
|---|---:|---:|---:|---:|---:|---:|---:|
| `wordcount` | 190.8 | 144.2 | 12.9 | 12.9 | 10.5 | 36.0 | **3.43× faster** |
| `sieve` | 1030.9 | 928.2 | 80.1 | 72.3 | 79.3 | 174.9 | **2.42× faster** |
| `matrix` | 1720.8 | 1595.6 | 90.2 | 81.4 | 88.2 | 274.7 | **3.37× faster** |
| `nqueens` | 8639.7 | 7108.0 | 463.3 | 395.8 | 463.4 | 2256.4 | **5.70× faster** |
| `strbuild` | 485.2 | 348.0 | 42.9 | 39.5 | 42.6 | 47.4 | **1.20× faster** |
| `objects` | 926.5 | 812.6 | 42.2 | 38.6 | 42.9 | 154.2 | **4.00× faster** |
| `vecgrow` | 1908.7 | 1617.4 | 119.3 | 120.4 | 124.0 | 246.2 | **2.06× faster** |
| `sort` | 366.8 | 332.2 | 31.4 | 28.0 | 30.8 | 378.1 | **13.50× faster** |

**Compiled, nineteen of twenty are clearly ahead and one is level.** The level row is `strbuild`:
1.20× in this run, 1.15× an hour earlier, 1.12× and 1.03× before that, all with the same code —
a round trip through `itoa` and the arena, both of which compile and neither of which gets
faster, so the only thing being measured is the loop around them. The harness counts it as a
win because 1.20 is outside its 15% band; three earlier runs put the same row inside it. Read
the count of twenty as a tally, and this row as the tie it is.

Two of the new rows measure something the suite previously had no way to see. `funcs` is the only
row where the callee is a variable, so nothing can be inlined: fully compiled, an indirect call
costs **24.6 ns** (98.2 ms for 4M calls) against CPython's 50 ns. A native indirect call is two or
three nanoseconds, so most of that is a VM frame built per call rather than the call itself —
the same cost `calls` pays, visible here without a 53M-call confound. `bits` is the widest
compiled win at 38×, and it is not a subtlety: CPython's `int` is arbitrary precision, so every
shift and xor on a 32-bit value allocates unless the result lands in the small-int cache.

`strings` at 2.39× is a different reason for a modest number: CPython calls a C `str.find` while
`b_strings.ax` is user-level code, deliberately, because that benchmark measures the language
rather than the library. `hashmap` is the same asymmetry — `stdlib/hash.ax` is Axiom, `set` is C.

### Summary

| group | n | `-O2` interpreted | best compiled | wins | ties | losses |
|---|---:|---:|---:|---:|---:|---:|
| one construct in a loop | 12 | 0.63× | 7.36× | 12 | 0 | 0 |
| a whole program | 8 | 0.24× | 3.48× | 8 | 0 | 0 |
| all | 20 | 0.43× | 5.45× | 20 | 0 | 0 |

Geometric means, because the ratios run from 0.88× to 38× and an arithmetic mean of ratios is
dominated by the largest, which is also the least reproducible. A tie is anything within 15% of
1.0×, judged at the two decimals the tables print. The `all` row is the honest headline and it is
not flattering: **interpreted, Axiom is 2.3× slower than CPython across this suite; compiled, it
is 5.4× faster.** The gap between the two group means says where the remaining work is — whole
programs gain 3.48× compiled against the loops' 7.36×, because they spend their time in calls,
allocation and library code. Every row under 3× is either a whole program, a library call
(`strings`, `hashmap`) or a call-bound loop (`funcs`); no row that is a bare loop over scalars is
anywhere near it.

### The interpreter, like for like

`-O2` interpreted is the comparison that means something, since CPython 3.13 is also a bytecode
interpreter with no compilation tier. Against it:

| benchmark | Axiom `-O2` | CPython | ratio |
|---|---:|---:|---|
| `strings` | 457.4 | 45.1 | 10.14× slower |
| `strbuild` | 348.0 | 47.4 | 7.34× slower |
| `vecgrow` | 1617.4 | 246.2 | 6.57× slower |
| `matrix` | 1595.6 | 274.7 | 5.81× slower |
| `sieve` | 928.2 | 174.9 | 5.31× slower |
| `objects` | 812.6 | 154.2 | 5.27× slower |
| `wordcount` | 144.2 | 36.0 | 4.01× slower |
| `funcs` | 660.7 | 200.7 | 3.29× slower |
| `nqueens` | 7108.0 | 2256.4 | 3.15× slower |
| `quicksort` | 102.2 | 46.2 | 2.21× slower |
| `hashmap` | 88.4 | 40.5 | 2.18× slower |
| `calls` | 2874.7 | 1808.4 | 1.59× slower |
| `double` | 233.0 | 150.3 | 1.55× slower |
| `branch` | 872.5 | 673.9 | 1.29× slower |
| `arith` | 486.7 | 432.8 | 1.12× level |
| `switch` | 454.7 | 434.5 | 1.05× level |
| `array` | 119.6 | 116.4 | 1.03× level |
| `sort` | 332.2 | 378.1 | 0.88× level |
| `bits` | 641.6 | 778.5 | 1.21× **faster** |
| `empty` | 444.7 | 886.5 | 1.99× **faster** |


**Two of twenty ahead, four level, fourteen behind.** `arith` at 1.12×, `switch` at 1.05×,
`array` at 1.03× and `sort` at 0.88× are not separations a single run can support: an earlier
revision of this section listed `arith` and `array` as *wins* at 1.09× and 1.23×, because the
CPython column moves by 5-15% between sessions on this machine (886.5 ms and 1011.7 ms for
`empty` in two runs an hour apart) while the Axiom column moves by 2%. Treat anything within
about 15% of 1.0× as a tie and say so. The real deficits are structural and large: `strings`
10.14×, `strbuild` 7.34×, `vecgrow` 6.57×, `matrix` 5.81×, `sieve` 5.31×.

`sort` is level interpreted, and that is the whole point of the change to that row: Axiom's
side of it is one call into a native sort, so what the interpreter is executing is a
million-element loop that fills an array and another that checksums it, and CPython is doing the
same thing with its own bytecode. Neither number is about sorting. See "`sort`: the library call,
and the hole the old row found".

`bits` is the newest win and the cleanest one: CPython's `int` is arbitrary precision, so a
32-bit shift or xor allocates a heap object unless the result stays inside the small-int cache,
and this loop leaves that cache immediately. The Axiom side is one instruction per operator on a
register. That is a language-design difference rather than an implementation one, and it is worth
naming as such: the same code in C would not be 2× faster than Axiom, it would be the same code.

### What each axis is worth

Five configurations exist so that each of the four changes has a ratio of its own. Multiplying
them out is a mistake worth naming: `-O4 --jit` against `-O0` is not "the JIT's speedup", and
`-O2` against `-O0` is not "compiling".

| benchmark | IR opt `-O0`→`-O2` | JIT `-O2`→`+JIT` | JIT c1→c2 | IR opt on top of JIT | CPython ÷ best |
|---|---:|---:|---:|---:|---:|
| `empty` | 5.38× | 4.47× | 1.01× | 1.02× | 9.07× |
| `arith` | 1.46× | 20.36× | 1.05× | 1.02× | 19.06× |
| `branch` | 1.54× | 14.74× | 0.92× | 0.98× | 11.39× |
| `switch` | 2.63× | 12.29× | 0.98× | 1.02× | 11.96× |
| `array` | 1.98× | 11.07× | 1.37× | 1.08× | 14.75× |
| `strings` | 1.45× | 24.20× | 1.00× | 0.96× | 2.39× |
| `hashmap` | 1.28× | 4.78× | 1.00× | 1.09× | 2.40× |
| `double` | 1.37× | 21.98× | 0.80× | 0.91× | 14.20× |
| `bits` | 1.29× | 25.98× | 1.22× | 0.96× | 38.28× |
| `calls` | 2.15× | 7.03× | 1.02× | 1.00× | 4.50× |
| `funcs` | 1.34× | 6.41× | 1.05× | 0.99× | 2.04× |
| `quicksort` | 1.10× | 5.55× | 0.95× | 1.01× | 2.53× |
| `wordcount` | 1.32× | 11.18× | 1.00× | 1.23× | 3.43× |
| `sieve` | 1.11× | 11.59× | 1.11× | 1.01× | 2.42× |
| `matrix` | 1.08× | 17.69× | 1.11× | 1.02× | 3.37× |
| `nqueens` | 1.22× | 15.34× | 1.17× | 1.00× | 5.70× |
| `strbuild` | 1.39× | 8.11× | 1.09× | 1.01× | 1.20× |
| `objects` | 1.14× | 19.26× | 1.09× | 0.98× | 4.00× |
| `vecgrow` | 1.18× | 13.56× | 0.99× | 0.96× | 2.06× |
| `sort` | 1.10× | 10.58× | 1.12× | 1.02× | 13.50× |

**The JIT is worth 4.5× to 26×; the IR optimizer is worth 1.08× to 5.38×; the aggressive backend
is worth 0.80× to 1.37×; and `-O4` on top of the JIT is worth nothing measurable.** The last one
is not a rounding artefact — five of twenty rows come out *slower* at `-O4` than at `-O2 --jit`,
eleven are unchanged at the printed precision, and the four that claim a gain are `wordcount` at
1.23×, `hashmap` at 1.09×, `array` at 1.08× and `matrix` at 1.02×. The outlier moves between
runs: `hashmap` read 1.25× last time and 1.02× before that, and `double` measured 1.24× in one
run and 0.84× in the next, an hour apart, with no code change. If a 48% swing is possible, the
axis is not being measured, only sampled. `-O4` deletes safe points and assertions, which should
strictly remove work; that it does not appear as a gain means the front-end passes it enables
are paying for themselves in code shape rather than saving instructions. Anyone reaching for
`-O4` should reach for it last, and check the answer still prints: it is not flow-preserving (a
program with `process`es cannot use it), which is why the harness compares its output rather
than assuming it.

**c2 is a real effect and a small one.** Ten rows are faster by more than 2% (`array` 1.37×,
`bits` 1.22×, `nqueens` 1.17×, `sort` 1.12×, `sieve` and `matrix` 1.11×), seven are unchanged,
and three are *slower*: `double` 0.80×, `branch` 0.92×, `quicksort` 0.95×. A backend that wins
on ten rows and loses on three is worth having, and it is not worth a headline: the geometric
mean over the twenty is about 1.05× either way. What it is not is noise — the seven unchanged
rows land within 2% of 1.00×, which is what a row would look like if the two backends produced
the same code, and they do not (c2 promotes three slots where c1 promotes one).

**The three rows c2 loses, and why.** They are three different effects, not one:

* `double` is not a c2 effect at all. `main` has one eligible int32 slot (`i`; `acc` is f64) and
  both tiers promote it; c2 finds no second candidate, so the generated code is identical. The
  0.80× is the same row this document already records swinging from 1.24× to 0.84× an hour
  apart with no code change.
* `branch` is the prologue. `classify` has one counted access under c1's fused-form count, so
  c1 promotes nothing; c2's wider count sees five stores to the return slot (one on each of
  five mutually exclusive return paths) and four accesses to the parameter, and promotes two
  slots. Five million calls to a 20-instruction function pay the two-slot prologue (push,
  address resolution and pop per slot) more often than the promoted accesses save; `main` also
  gains a second slot it did not have in c1.
* `quicksort` is the wrong slots and the fourth-slot price. In `quicksort` c1 promotes slot 48,
  the left-scan pointer stepped in the inner loops (its LOAD/DEREF uses are not counted because
  it is a `ptr` slot). c2 promotes four int32 slots -- the chosen pivot and the three
  median-of-three candidates (44, 40, 32, 36) -- whose static counts come from mutually
  exclusive branches of the pivot selection, and drops 48. Four slots also evict `r15`, the page-offset register, so every unpromoted slot access
  pays `mov`+`and` instead of one `lea` -- including the inner scan loops' `DEREF_LOCAL` and
  `STEP_LOCAL` on 48 and 56. `insertionSort`, `countInversions` and `fillPseudoRandom` also get
  two-slot prologues c1 never paid.

The common cause is static counting: it treats mutually exclusive branches as if all execute,
and c2's `LOAD_LOCAL`/`STORE_LOCAL` count admits only 4-byte integers, so pointer slots that
dominate a loop lose to int32 temporaries used once per call.

`empty` is the one row where the IR optimizer is worth more than the JIT is on anything else,
5.38×. A bare loop has nothing but dispatch in it, and the fused-instruction peepholes cut its
body from an interpreter loop to four instructions -- so there is very little left for the JIT
to remove, and its 4.47× is the smallest on the suite but one.

`switch` gets 2.63× from the IR optimizer, the largest front-end gain in the suite, and it is one
of the few places where instruction count still predicts time: `--stats` gives 157.5M
instructions at `-O0` and 70.5M at `-O2` for the same 3M dispatches (52 an iteration against 23),
a 2.23× drop against a 2.63× speedup. The reason is visible in `acvm ir`: the switch is a chain
of seven compare-and-branch instructions, not a jump table, so the dispatch *is* the loop body.
`CMP_LOCAL_IMM` collapses each `LOAD_LOCAL; CONST; CMP` into one, which is two instructions saved
seven times over. Elsewhere in this document a big drop in instructions buys little time, because
the cost is in the dispatch loop around the body; here the removed instructions were the body.

`quicksort` is the one benchmark here that is a program rather than a loop -- 50 000 integers
through an insertion-sorted, median-of-three Hoare quicksort. It is worth reading as the answer
to "how much faster in practice": 2.53× wall clock with the JIT, not the 10-20× the tight loops
show.

Two numbers for this benchmark are in circulation and they measure different things. The table's
2.53× is wall clock for the whole program: generate, count inversions, sort, count again. The
1.94× quoted in earlier revisions is the *sort phase alone*, from a run where both sides printed
their own elapsed time -- `qs.py` still does, which is why this pair is the one entry the harness
does not compare output for. Neither number is wrong; taking one for the other is.

`sort` is the other exception, and for the opposite reason to the one that used to apply: it gets
10.58× from the JIT because almost all of it was already native, and what the JIT is speeding up
is the two bytecode loops around the call. That is the next section.

### `sort`: the library call, and the hole the old row found

The row now sorts a million integers through each language's own standard library sort: `sort`
from `stdlib/algorithm.ax`, which is the native `timSortInts` in `algorithm.dll`, against
CPython's `list.sort`. That is the question a program actually asks — what does the library do
for me — and it is a different question from the one this row used to ask.

**Both sides are native, and they are not the same algorithm.** The Axiom library probes the
array, finds no long natural run, and takes its LSD radix path; CPython has no such dispatch and
always runs TimSort. So this is not "Axiom's TimSort against C's TimSort": it is two C sorts by
different methods, and choosing between methods is part of what a library is for. Read it as
which standard library sorts faster, which is what the row is named.

**The old row's finding is still true, and still recorded.** Until this change the Axiom side was
`stdlib/timsort.ax`, a TimSort written in Axiom, and the row was **11.8× slower** than CPython
(629.0 ms against 53.3 ms at `-O2 --jit`, both at 200 000 integers). `--stats-jit` said why:

    timMergeLo  refused   (the first instruction needs the interpreter
                           (BUILTIN at 11, builtin 'memcpy'))
    timMergeHi  refused   (same)
    timMergeAt  116/158  bail  115

Two opcodes put the merge loop outside the compiler.

**A builtin in the first instruction refuses the whole function.** `timMergeLo` and `timMergeHi`
open with `memcpy` of the smaller run into scratch space, and a function whose first instruction
the baseline tier cannot lower is not compiled at all — the same refusal that used to make
`sieve` and `strbuild` run at interpreter speed. Hoisting the copy into a one-instruction helper
is enough to get both functions compiled (`timMergeLo` 45/72, `timMergeHi` 90/106), and it was
measured: **666 ms → 530 ms**. A fifth, not a factor, which is the second finding.

**The element copy is a hand-off point.** With the `memcpy` out of the way, `timMergeLo` lowers
45 of its 72 instructions and hands over at 44 — the `COPY_STEP` inside the merge loop, which the
baseline tier has no lowering for (`src/VM/Jit.cpp` lists it under `needsInterpreter`). A
hand-off is one-way for the duration of the call, so the loop that copies elements runs
interpreted however the function was entered. TimSort spends most of its time doing exactly that
copy, which is why 530 ms remained 10× off CPython's C sort.

That is a gap in the compiler rather than in the library, and using the library for the benchmark
does not close it: any Axiom program that writes its own merge still hits both opcodes. It is
also the clearest evidence for a rule this document keeps arriving at from different directions:
**a benchmark whose hot function cannot be compiled does not measure the JIT, it measures the
interpreter plus a compilation pause.** `sieve` and `strbuild` were the first two examples; this
was the third, and the first one where the cause is in a *hot loop* rather than a prologue. The
measurement stays in `bench/results-2026-12-12b.txt` and in git history, because whoever teaches
the baseline tier `COPY_STEP` will want a before.

**What the new row says, and what it is made of.** Compiled, 31.4 ms against CPython's 378.1 ms.
Running the same program with the `sort` call removed splits it: about **12 ms** of the Axiom
figure is the sort and about **20 ms** is the two bytecode loops that fill the array and later
checksum it; CPython splits as about **222 ms** and **128 ms**. So the library call is 18× ahead
and the loops are 6.5× ahead, and the whole row's 13.50× is the two added together. That is worth
knowing before quoting the number: a third of what this row measures is iteration, not sorting.

**Why a million rather than two hundred thousand.** Importing `algorithm` loads a shared library,
which lifts this row's startup baseline from 18 ms to 45 ms. At 200 000 the compiled columns came
out anywhere between 4.5 ms and 10.1 ms across four independent eleven-run minimums — a 2× spread,
because 5 ms of work against a 45 ms baseline is inside the jitter the subtraction leaves behind,
and the estimator's minimum picks whichever end it likes. At a million the same four repeats land
within 5% of each other. A row that cannot resolve its own columns is not a row, it is a slot
machine.


### `array`: the fragmented access, and what fusing it left behind

It was the largest deficit in the suite and the only one where the loss was structural rather
than per-instruction. One `buf[i]` read used to be 18 bytecode instructions:

    STORE_LOCAL   idx, i64       ; stage the index in a 64-bit slot
    CONST_INT     0              ; lower bound
    CMP_BRANCH    i64 <
    TRAP
    LOAD_LOCAL    idx
    CONST_INT     1000           ; upper bound
    CMP_BRANCH    i64 >=
    TRAP
    GLOBAL_ADDR   buf
    LOAD_LOCAL    idx
    CONST_INT     4              ; element size
    MUL           i64
    ADD           ptr
    LOAD          i32

Twelve of those eighteen were address computation, and four were the two constant loads.
CPython runs the same expression as one `BINARY_OP` with the list, its length and its element
pointer already in registers. The deficit was granularity, not implementation quality -- which
is why a bare loop wins 2.1× (fused forms, four-instruction body) while array access lost 2.4×.

`LOAD_GLOBAL_INDEXED` is that sequence in one instruction. `a` is the global; `b` carries the
frame slot holding the index, the element's memory type, and a width bit:

  * the width bit is not cosmetic. Pointer arithmetic is 64-bit, so the front end stages the
    index into an `i64` slot and the sequence this fuses reads `LOAD_LOCAL frame+32 i64`, not
    the `i32` variable it came from. Reading four bytes of that slot is right for every small
    index and wrong for a large one -- the worst kind of wrong -- so the width is carried and
    the load reads what the slot holds.
  * the bounds check is kept inside the instruction rather than assumed from the front end's
    two checks. A fused instruction has to be safe on its own, or it is a bounds check that
    exists only when the optimiser happened to run.

Worth **214.0 ms from 277.0 ms** on the array benchmark, and 18 → 13 instructions per read. The JIT
was taught the same instruction in the same change: without it the loop fell back to the
interpreter and the compiled array benchmark went from 30 ms to 236 ms, which is how a new
fused instruction becomes a *regression* if only one tier learns it.

**What the change left behind.** The front end still emits its two bounds checks, so an array
read is now checked twice: 6 of the 13 remaining instructions are redundant, 46% of the loop
body. Removing them is a real optimisation and not a tweak -- the checks are separate basic
blocks with `TRAP` between them, other branches can target them, and dropping them means
retargeting jumps. It is the next thing worth doing here, and it is measured rather than
guessed.

### A correction

Every CPython number in this document used to be measured with a bare `python`, which on this
machine runs a `sitecustomize` that imports `platform` and costs **320 ms** before the first
line of the program. That is 320 ms added to every CPython run and to nothing else, and it
inflated every ratio in Axiom's favour -- by 8.8× against 1.9× on `quicksort`, and enough to
turn "one of five ahead" into "three of four ahead".

`docs/bench/compare.py` now runs CPython with `-I` and subtracts each side's measured startup,
so the ratios describe the work. CPython's own interpreter startup is still counted; only the
environment's is not. The script also refuses a run that traps, because a benchmark that
returns early measures nothing.

Per-instruction cost, from the `-O2` column of this run and the matching `--stats` counts:

| benchmark | instructions | ns/instruction |
|---|---|---|
| `empty` | 100 000 006 | 4.5 (two per iteration) |
| `arith` | 70 000 010 | 6.8 |
| `array` | 16 026 013 | 7.6 |
| `calls` | 399 900 010 | 7.2 |

CPython 3.13 spends 3.0 ns per bytecode on `calls` in the same run (1.797 s for 589M bytecodes).
The two are not directly comparable — an Axiom instruction is finer-grained, so it takes more of
them — but the shape is the same on both sides: a bare loop is the cheapest thing the interpreter
does (4.5 ns an instruction) and anything that changes frames costs half again as much (7.2 ns),
so the deficit is not uniform dispatch overhead. `array` at 7.6 ns is the memory row among these
four: eight instructions an iteration, one of them a bounds-checked read, and the loop is the only
one of the four whose work includes touching an array at all.

## What closed the gap

Two changes, and both of them were about memory rather than instructions.

### Three fusions

`CMP_LOCAL_IMM` is `LOAD_LOCAL slot; CONST c; CMP_BRANCH` in one instruction — the shape of
every loop bound and every `if (n < 2)`. `ADD_SUB_LOCAL_IMM` is the same for
`LOAD_LOCAL; CONST c; ADD|SUB`, which `fib` emits twice per call. `COPY_LOCAL` is
`LOAD_LOCAL src; STORE_LOCAL dst keep`, which is how every scalar `return` writes its value to
the return slot. Together they took `fib` from 665M instructions to 453M.

The instruction count is not the larger half of the gain. The fused forms also stop calling
`computeBinary` — a function with arms for float, pointer, native-width int and generic
128-bit — and stop pushing two 32-byte `Value`s through the stack to compare them. `empty`
went from 1.09× behind CPython to 2.84× ahead on this alone.

### The page lookup

`residentInt32` returns a pointer into a page, and to find that page it called
`PageStore::get`: a modulo, a cache-index compare and a load, on **every local access**. A
frame is one allocation of a few hundred bytes, so every access in a function hits the same
64 KB page — the lookup was answering the same question thousands of times in a row.

It now remembers the last page and compares indices before asking again. Keeping that cache
across a `CALL` rather than dropping it with the frame was worth another 15%, because frames
are contiguous VM memory and consecutive calls usually land in the same page. `PageStore` only
ever `find`s or `emplace`s, so a page is never moved and never freed, which is what makes the
retained pointer safe.

`calls` went from 5.31 s to 3.37 s across the two changes.

## Why `calls` is still 1.39× behind

The numbers in this section are from the session that wrote it — 3.37 s interpreted, 1.39× behind
CPython. This session's run puts the same row at 2875.4 ms and 1.60×, so the size of the gap has
moved; the reason it exists has not.

| | Axiom | CPython 3.13 |
|---|---|---|
| time per call | 63.5 ns | 45.5 ns |
| items per call | 8.5 instructions | 11.1 bytecodes |
| cost per item | 7.4 ns | 4.1 ns |

Axiom executes fewer operations per call and pays more for each. The gap is not uniform: a
tight loop runs at 2.4 ns per instruction, and a loop with a call in it at 7.4. So the cost is
in changing frames — the snapshot the interpreter rebuilds after every `CALL` and every `RET`
(`frames.back()`, the function, its code pointer and size, its constant pool, the base
address) plus whatever the call does to the branch predictor.

Four things were measured this round and did not help:

  * **A smaller `Value`.** 32 bytes to 24 (a `lo`/`hi`/tag struct instead of a 16-byte-aligned
    union) is worth 1.4% on `calls` and 7.6% on `arith`, while making `asInt()` two loads and
    a shift. Reverted. The copy was never the bottleneck.
  * **Deleting `SAFE_POINT`.** `-O4` removes all 53.1M of them, 11.7% of the program, for 0.6%
    of the time. They are the cheapest instruction in the VM.
  * **The JIT.** It refuses `fib` because the first instruction is `CMP_LOCAL_IMM`, and it does
    not know `CompareBranch` or `StepJump` at all — so every program compiled at `-O1` or above
    is invisible to it. On the `-O0` bytecode it *can* compile, it is 40% faster than the
    interpreter and still slower than `-O2` interpretation (4.20 s against 3.28 s), because the
    extra instructions cost more than the compiled code saves.
  * **Hoisting `module.memTypes` or the constant pool out of the dispatch loop.** The compiler
    had already done it; the versions that spelled it out explicitly were measurably slower,
    from register pressure.

And one that worked once its diagnosis was corrected: forwarding the return slot, which
rewrites `STORE_LOCAL 0; JUMP epilogue` / `epilogue: LOAD_LOCAL 0; RET` into one `RET_LOCAL 0`.
It is shipped now, worth 12% of `fib`'s instructions. The note that used to stand here blamed the
three failing `--jit` tests on a `keep` bit leaving a stack the compiled frame disagreed about.
That was wrong. The rewrite was correct; the JIT was silently dropping every instruction the
optimiser had fused (`effectOf` returned "unknown", the depth analysis skipped them rather than
refusing, and the lowering emitted the body up to them) and marking the function compiled
anyway. `chanTryPush` reported a missing return value because the instruction that produced it
had never been emitted.

## Why it was slow, and why the first answer was wrong

The first round of this work reduced instruction counts by 60% on `empty` and produced 11% of
time. That ratio — a big drop in instructions, a small drop in seconds — was the actual finding,
and it took a second round to read it correctly.

**Instruction count had stopped predicting time.** Fitting time against instruction count over six
variants of the same loop (0 to 5 extra statements in the body, 20M iterations each) gave:

| body statements | instructions | time | ns/instruction |
|---|---|---|---|
| 0 | 80 000 014 | 1.188 s | 14.85 |
| 1 | 160 000 014 | 1.893 s | 11.83 |
| 2 | 220 000 014 | 2.315 s | 10.52 |
| 3 | 280 000 014 | 2.863 s | 10.23 |
| 4 | 340 000 014 | 3.321 s | 9.77 |
| 5 | 400 000 014 | 3.760 s | 9.40 |

The marginal instruction costs **8.05 ns**. The four-instruction loop body cost **60.9 ns**, which
at the marginal rate would be 32 ns. Twenty-nine nanoseconds per iteration were unaccounted for,
and the amount did not change when the body grew — so it belonged to the control sequence, not to
instruction count.

Ablating that sequence opcode by opcode put **30 ns on `STEP_JUMP` alone**. A single `i++` and a
jump, at 90 cycles. And the confirmation: each fused opcode replaced three or four general ones
while costing three times as much as each of them —

| shape | instructions per iteration | time |
|---|---|---|
| `a++` at `-O0` (LOAD/ADD/STORE) | 7 | 90.2 ns |
| `a++` at `-O1` (fused `STEP_LOCAL`) | 5 | 96.7 ns |
| empty loop at `-O0` | 6 | 59.2 ns |
| empty loop at `-O1` (`CMP_BRANCH`+`STEP_JUMP`) | 4 | 57.0 ns |

Fusing `a++` made it **slower**. The fusions were hiding work from the instruction count, not from
the clock.

### What the opcodes were doing

`STEP_JUMP`, `STEP_LOCAL`, `LOAD_LOCAL` and `STORE_LOCAL` all went through the general scalar path:

```
memType (bounds check)
  -> loadScalar (page lookup, memcpy, mask, sign-extend)
    -> Value (32 bytes)
      -> computeBinary (a large non-inlined call, with float/pointer/int/native-width/generic arms)
        -> storeScalar (the mirror image)
```

Twenty-seven to thirty cycles to add one to an `int32`. Nothing there is wrong — every step is
needed for *some* type — but a loop counter is the one case that needs none of it.

`VM::residentInt32` now hands back a direct pointer when the slot is a 4-byte signed integer, in a
page that already exists, not straddling a page boundary and not misaligned. On that path
`STEP_JUMP` is an add, an overflow check and a store. Null means "take the general path", so the
shortcut is an optimisation and never the definition of the behaviour: a slot in a page that was
never written still reads as zeros, a misaligned slot still goes through `memcpy`, and a counter
that overflows still traps where it did before (verified: `int i = 2147483646; for (; i < INT32_MAX;
i++)` prints the last value then traps).

`STEP_JUMP` alone took `empty` from 2.653 s to 1.679 s. The same shortcut on `LOAD_LOCAL`,
`STORE_LOCAL` and parameter passing took the rest.

## Why `calls` is still 2.4× behind

This one is now almost entirely a per-instruction story, and the numbers separate cleanly.

| | Axiom | CPython 3.13 |
|---|---|---|
| time per call | 101 ns | 47.6 ns |
| items per call | 12.5 instructions | 11.1 bytecodes |
| cost per item | 8.05 ns | 4.3 ns |

**The call mechanism itself is faster in Axiom.** Measured against the same loop without a call:
Axiom pays 13 ns per call, CPython pays 21.9 ns — a frame push and pop against
`_PyEvalFramePushAndInit` with its freelist handling.

So the 2.4× is `12.5 × 8.05` against `11.1 × 4.3`. Axiom executes a comparable number of
operations and pays about twice as much for each. Two reasons remain:

1. **A `Value` is 32 bytes, CPython's stack slot is a pointer.** Every push and pop moves 32 bytes.
   `CONST_INT` is 16% of `fib`'s instructions and it is nothing but a 32-byte push.
2. **`computeBinary` is one large function** with arms for float, pointer, native-width int,
   generic 128-bit and the six comparisons. It cannot be specialised per call site, so every
   arithmetic instruction pays its branch ladder. CPython's specialised `BINARY_OP` variants are
   separate code paths chosen once, at the call site.

Both are addressable, and neither was attempted here. The first is the `Value` change this document
has been deferring; the second is specialization.

## What changed

### Instruction counts

| benchmark | before | after | change |
|---|---|---|---|
| `empty` | 500 000 009 | 200 000 008 | −60.0% |
| `arith` | 110 000 013 | 80 000 012 | −27.3% |
| `array` | 48 046 019 | 40 036 017 | −16.7% |
| `calls` | 906 000 013 | 665 400 012 | −26.6% |

A loop iteration went from ten instructions to four:

```
0002  LOAD_LOCAL   frame+0 i32
0003  CONST_INT    [1] = 50000000
0004  CMP_BRANCH   i32 < else goto 6
0005  STEP_JUMP    frame+0 i32 += 1 goto 2
```

Five separate causes, in the order they were found.

**1. The peephole pass was doing nothing.** `--stats` reported `0 rewrites` on every program,
including ones with obvious redundancies. The cause was one guard at the top of the pass:

```cpp
if (targets[i] || (i + 1 < n && targets[i + 1])) { ++i; continue; }
```

It rejected any position where a jump landed. That is right for a rule that *removes* an
instruction — the jump operand is an index, so the jump would arrive at whatever moved into its
place — and wrong for a rule that *rewrites in place*, which is what a fusion is. The epilogue of
every function is a jump target, so `LocalAddr slot; Load; Ret` was never fused, and neither was
anything downstream of that.

**2. `return` cost seven instructions.** The return value went through a frame slot: store it,
jump to the epilogue, load it back, return. Adding `LocalAddr x; Swap; Store` → `StoreLocal x`
and letting the existing address-then-dereference rule fire at a target brought it to four.

**3. Every loop paid five instructions for its own counter.** `for (...; ...; i++)` emitted the
increment through the expression path — `LoadLocal; ConstInt; Add; StoreLocal keep; Pop` —
because only `StmtKind::ExprStmt` knew the result was discarded. The third clause of a `for` has
no reader either. Both paths now share `emitDiscardedExpr`, which collapses to `StepLocal`.

**4. The loop header and the loop tail are now one instruction each.** `CMP_BRANCH` replaces a
comparison followed by a conditional jump, with the comparison and the direction packed into one
operand; `STEP_JUMP` replaces `STEP_LOCAL; JUMP` for a step of ±1. Both are appended at the end
of the `OpCode` enum, because the enum's values are what a serialized module stores.

**5. The retired-instruction counters are optional.** `m_instructions` and `m_opcodeCounts` were
maintained on every instruction so that `--stats` would have them. The comment above them said
the update was "below the noise floor". It was not: removing it from the default path is worth
9–11%. They are now maintained only after `setProfile(true)`.

### The call path

`calls` went from 11.1 s to 6.3 s — 44% off the largest remaining gap. Three causes, and none of
them was the one I expected.

**`zeroBytes` allocated on every call.** It built a `std::vector<uint8_t>` of zeros to copy from:
a heap allocation and a free for every frame a call created, to `memset` eight bytes. Measured by
ablation — an empty function called 20 000 000 times took 2.26 s, and removing only this
allocation took it to 1.48 s. **Thirty-four percent of every call in the program was an allocator
round trip spent preparing to write zeros.**

**The arguments were copied through a `std::vector<Value>`.** A second allocation and free per
call. They sit at the top of the value stack in order, and the frame they are copied into lives
in VM memory — a different address space, so writing the frame cannot disturb them. The copy now
reads them where they are.

**`RET` popped the result and pushed it back.** Two operations that cancel, the second of which
re-checks capacity. The result is already on top of the stack; only the frame stack has to change.

`MEM_COPY` and `MEM_EQ` had the same allocation shape and were rewritten the same way — page to
page, no staging buffer. `MEM_COPY` is how a struct is assigned, so `a = b` for two 40-byte
structs was two allocations, one read pass and one write pass.

### Per-instruction cost

**Link-time optimisation for release builds**, so the dispatch loop can see through to the memory
model it calls: 2.6–6%.

**A `SafePoint` no longer leaves the interpreter when nothing is watching.** With one process, no
events and no debugger, the scheduler had nothing to hand control to, but returning cost a frame
write, an unwind, a call to `evaluateEvents` that returned immediately, and a re-entry. About 3%
on `calls`.

**The arithmetic group reads its operands in place.** `Value` is 32 bytes — an `Int128` plus a
tag, rounded up by the 16-byte alignment the 128-bit type forces — so popping both operands into
locals was two 32-byte copies, and pushing the result a third. The result is now written over the
left operand. Worth 5–12% depending on the benchmark.

## The JIT after the comparison fix

The JIT used to be slower than the interpreter on every benchmark in this file, which made it
a demonstration rather than a tier. It now beats CPython 3.13 on every benchmark in it but one --
by 1.20× at the narrowest (`strbuild`, which is a tie whatever the arithmetic says) and 5× at the
widest among the whole programs, with the loops much further ahead. There is no longer a row
where it loses: `sort` used to be 11.8× behind, for a reason that had nothing to do with the JIT's
code quality and everything to do with its coverage, and the row now calls the standard library
instead of a sort written in the language. The coverage gap is still there and is still measured
-- see "`sort`: the library call, and the hole the old row found". CPython has no compilation
tier, so none of this is a like-for-like comparison; see "Where it stands".

The numbers are the `-O2 --jit` column under "Where it stands" and are not repeated here. What
follows is why they are what they are.

Five causes. The two largest were not missing opcodes at all -- they were instructions the
compiled body was still paying for on every call.

`CMP_LOCAL_IMM` read its frame slot from `a`. But `a` is the jump target -- this instruction is
a branch, like every other branch in this set -- and the slot is packed into `b` with the
constant and the comparison. So a compiled comparison read whatever local happened to live at
the *target index*. For `ternary_check` that was a neighbouring variable holding 5, so
`-1 > 0` evaluated true and the false arm was unreachable: `expected 5, got 3`. The bug had been
attributed to the value stack disagreeing between the interpreter and compiled code, which was
wrong; the disassembly showed `frame+4` and the lowering was reading `frame+12`.

With the slot correct, the loop header compiles, and that is where the first large gains came
from.

`calls` was *slower* than the interpreter at first -- 4.805 s against 3.305 s -- because every
`CALL` in compiled code went through three C++ bridges: `pushValue` per argument, then
`callFunction`, then `popResult`. Two changes took it to 2.702 s, which is 1.22× behind CPython
instead of 1.78× behind the interpreter:

  * **`callFunction` allocated a `std::vector<Value>` for the arguments on every call.** The
    same heap allocation that was removed from the interpreter's `CALL` two rounds ago had been
    left in the bridge -- the fix was written once and not applied to the second copy of the
    code. Removing it alone: 4.805 s to 2.802 s.
  * **One bridge instead of three.** `callFromSlots` takes a pointer to the caller's native
    argument slots and a bit mask of which ones hold addresses, sets up the frame from those,
    and writes the result into the slot the first argument came from. The arguments never touch
    the interpreter's value stack, and no 32-byte `Value` is constructed per argument.
    2.802 s to 2.702 s.

### The two instructions a call still paid for

After the bridge became one call instead of three, `calls` sat at 2.702 s. What closed the rest
was not a missing opcode but two instructions the compiled body still handed back to the
interpreter, or called out for, on every invocation.

**`SAFE_POINT` was a C++ call, twice per `fib` invocation.** `jitbridge::safePoint` exists to
record a resume ip, run `event` conditions and ask for a yield. All three are decidable at
compile time from the module: with no `event` declarations the condition phase returns
immediately, and with no `process` declarations `m_processes` holds only the entry process, so a
yield is never requested and the resume ip is never read -- a bail writes its own, and the
debugger is not attached when the JIT is on. Emitting nothing for those safe points took
`calls` from 2.148 s to 1.795 s, 16.4%. At 53.1M calls that is 106M C++ calls removed.

**`RET_LOCAL` was a hand-off.** Every compiled function ended by switching back to the
interpreter so it could execute one instruction and return. Lowering it is a load from the
return slot followed by the same `returnToCaller` call `RET` emits. 1.795 s to 1.504 s, another
16.2%.

That lowering had been written once before and withdrawn, on the evidence of "the assembler
could not produce executable code" for a function that used it. The cause was the unbound
`slow` labels in `AddSubLocalImm` and `CmpLocalImm`, not this -- the same "a created label must
be bound" mistake, read as a reason to remove an unrelated piece of code. Worth remembering:
a vague assembler error is not evidence about which lowering is at fault.

Together: 2.148 s to 1.504 s, 30% of the benchmark.

### The last C++ call per invocation

Each compiled call still ended by calling `jitbridge::returnToCaller`, which popped the frame
and pushed a 32-byte `Value` onto the interpreter's stack -- so that the caller, one instruction
later, could pop it again into a native slot. The value stack was being used as a mailbox
between two pieces of generated code that both had registers.

The setup a caller hands over (`CallSetup`, already used to pass the frame's page) now also
carries `resultSlot`: the caller's own native slot. A compiled callee writes its result there
instead of pushing it, and **stops popping its own frame** -- the caller pops, because only the
caller can tell a normal return from a bail into the interpreter. 1.504 s to 1.009 s, 33%.

Getting that wrong once is instructive: the flag was tied to `returnsValue`, so a `void` callee
took the old path and popped its own frame, and the caller popped again on the way out. The
symptom was `call depth exceeded in 'checkOtherContexts'` on a program with no deep recursion at
all -- the frame stack draining from a double pop, not from a leak. Delivery and ownership have
to be one decision, not two.

### The two things that were asked for, and what measuring them said

**Moving the frame zeroing into the prologue.** The estimate was 8.9% from an ablation two
rounds ago. Re-measured: **1.6%**. The ablation that produced 8.9% was against `zeroBytes`,
which built a vector of zeros before writing; a later round replaced it with a single `memset`
on a page the caller had already resolved, and took almost all of the cost with it. The number
was stale, not the analysis.

**Inlining the frame push.** The precondition is done: the frame array is a fixed 10 000-slot
allocation rather than a vector, so its address cannot move, and generated code can address it
at offsets 0 and 8. That alone is worth 27% on a benchmark that calls an empty function
20 000 000 times.

Finishing it -- having the caller push the frame, zero it, copy the arguments and jump to the
callee's entry, with no C++ call at all -- turns out to cost more instructions than it saves.
The callee's frame base is `callerBase + callerFrameSize`, which is a compile-time constant, so
the address is one `add`; but the fast path still needs an entry-table read, a capacity check, a
page-straddle check, the zeroing (one store per 8 bytes), a store per argument, eight
instructions to push the frame, the `stackTop` update, and a five-argument call setup built on
the stack. Measured in emitted instructions for `fib`: **about 39, against the 7 the current
path uses**, to skip a C++ function whose body is 30-50 instructions.

So the ceiling is roughly 10-15%, for a hundred instructions of assembler emitting a calling
convention that has to agree with `callFromSlots` exactly. Not worth it. The measured win was in
the data structure, and the data structure is done.

### The bounds checks an array access performs twice

`LOOK_GLOBAL_INDEXED` is one instruction for `buf[i]` -- it replaced eighteen, and the array
benchmark went from 298 ms to 201 ms when it landed. It checks `0 <= index < count` itself,
which it has to: a fused instruction that did not would be unsafe on its own.

The front end also emits that same pair of checks immediately before, from `emitBoundsCheck`,
because when it emitted them there was no fused form to do the job. So the check runs twice,
seven instructions per element, and on the array benchmark that is 7 of the 13 remaining.

**Not removed, and this is the third attempt.** The pattern is easy to match and the
replacement is obviously equivalent; what is hard is proving it in the optimizer's terms, and
each attempt failed differently:

  1. matched by shape alone and dropped the window -- including the `LOAD_LOCAL` that reloads
     the index -- so the fused load read a stale slot. `global_index_check` reported
     `expected 40, got 4`, which is the wrong value rather than a wrong trap, and that
     distinction is what made it findable.
  2. added the upper-bound-equals-element-count condition and the jump-target test, and the
     window stopped matching. The first comparison consumes a value already on the stack, so
     the window's real shape is `const; cmp; trap; load; const; cmp; trap` -- seven, not eight,
     and the second `load` is the only one that names the slot.
  3. with the shape right, `targets[window]` still refused every loop, because a loop's back
     edge targets the first instruction of the window. Excluding that one position fixed the
     refusal but not the match, and the remaining cause was not found.

Seven attempts, one optimizer pass, four distinct off-by-one errors in matching a window by
index. The work is worth about 5% of the array benchmark and none of the others. Left undone
deliberately, with the diagnosis above, rather than merged half-verified: attempt 1 passed the
benchmark and broke a correctness test, and that is the failure mode this pattern produces.

### What is actually left

`calls` is now 1.80× faster than CPython. Each invocation still costs one C++ call
(`callFromSlots`), one call back into generated code, and a frame zeroing that goes through the
page table -- measured at 8.9% by ablation. A direct call that inlines the frame setup and jumps
to the callee's entry would remove the first two; doing the zeroing in the callee's prologue,
where the page pointers are already pinned, would remove the third.

## Coverage, this round

The nine primitive benchmarks all print *after* the work, and that hid a whole class of problem:
a function that cannot be compiled end to end is either refused entirely or compiled up to the
first hand-off, and a hand-off needs an empty expression stack. Two opcodes turned out to be
responsible for most of it.

It was not fully closed by that round. Five whole-program benchmarks were added afterwards, and
two of them landed on exactly this gap: `sieve` opens `main` with `alloc(...)` and `strbuild`
reaches `itoa` inside its loop, so both sat at interpreter speed -- 0.18x and 0.13x against
CPython, where the matching work done from a helper function was 1.02x faster instead.

**That is now closed.** `alloc`, `alloc0`, `tryAlloc`, `tryAlloc0`, `free`, `itoa` and `ftoa`
are lowered, and the argument-type problem turned out to be smaller than it looked: these
builtins do not need a memType, because their operand types are fixed by the builtin. A size is
an integer, `free` takes a pointer, `ftoa` a double, and the output builtins keep their
`inst.b` memType. `runBuiltin` retags by name, and a builtin whose operand could be a string or
an aggregate stays out -- there is no table to consult for those.

Measured after: `sieve` 939 ms to 82.8 ms (2.1x ahead of CPython), `strbuild` 360 ms to 44.1 ms
(1.1x ahead). The nine primitives barely moved, as expected -- none of them allocates.

**A third instance turned up later, and it is not closed.** Not the same builtins: `memcpy` at the
head of `timMergeLo` and `timMergeHi`, plus `COPY_STEP` inside their merge loop, which put that
row at interpreter speed the same way `sieve` used to be. The shape of the problem is identical
and so is the fix; "`sort`: the library call, and the hole the old row found" has the measurement
and the measurement it cost. This one is worth keeping in view precisely because the benchmark
stopped showing it: the row now calls the native library, the opcodes are still unlowered, and any
Axiom code that writes its own merge pays for them.

**Two gaps the fix then exposed.** A recursive call could not name its own entry point: the
entry is produced by the compilation that is emitting the call. It now reads the entry from a
per-function slot at run time, with a null check that falls back to the general call path, which
took `fib` from 1025 ms to 436 ms. And a global array index called `loadThroughPointer` -- a
C++ call, a memType lookup and a `Value` round trip -- for every element, while `STORE_GLOBAL`
next door had been using a compile-time host address all along. Inlined, it took a 50M-element
walk from 444 ms to 320 ms.

**`BUILTIN`.** A hand-off there requires an empty stack, and a function that opens with
`print("x");` has `CONST_STR` on the stack at ip 0 with no earlier empty-stack point to hand
over at -- so the function was refused whole, the loop after the print included. Measured on the
same 20 million iteration loop: 133 ms compiled without the print, 456 ms with it, 460
interpreted. `print`, `eprint` and `log` are now lowered, and only those three: they are the only
builtins whose argument type the bytecode records, which is what makes the value's tag
reconstructible in the bridge. Five refusal sites in this file mention tags; this is where
getting one wrong would have produced an empty string instead of a number.

**`LOAD_GLOBAL` / `STORE_GLOBAL`.** Hand-off points, so a read-modify-write loop over a global
compiled three instructions, paid for a prologue and handed the rest back: 961 ms interpreted
against 975 compiled. They need no commit-map test because `prepare` zeroes the global region
before anything runs, so the address is an immediate and the access is one instruction. The odd
part is that `GLOBAL_ADDR` was already lowered, and the fused forms are the easier of the two.

Across `tests/` and `examples/`, refusals went 241 -> 222 and compiled functions 86.5% of
2437. The count understates it: what changed is *which* functions, not how many -- a function
that used to be refused is now a function whose loop runs compiled.

**Compile cost.** With more functions compiling, the cost of compiling them matters. A program of
300 straight-line functions called once each ran 172 ms compiled against 151 interpreted, so a
function is now compiled only when the bytecode says it will run more than once: the entry point,
one containing a back edge, one called from inside a caller's loop, one with several static call
sites, or one that recurses. Anything else runs interpreted, which is what it did before the JIT
existed. If the module has an indirect call the analysis is incomplete and everything compiles.

### A crash found while measuring this

A frame larger than a page segfaulted. Two separate causes, both invisible to the tests:

  * `frameHost` committed the frame's first and last page and assumed the middle followed. Pages
    are committed one at a time, so an 80 KB frame wrote into reserved-but-uncommitted memory.
  * The inline call sequence always filled `CallSetup::firstPage`, although the field is
    documented as "null means the frame spans more than one page" and `callFromSlots` honours
    that. The callee put that page alone into `pageTable[0]`, and the first access past the
    boundary loaded stack garbage and dereferenced it as a host pointer.

The second is worth a note on why it survived: the frame base is the same on every call from a
given site, so a call site either always straddles a boundary or never does. About one in a
hundred and ten should have crashed, and no test happened to be one. `tests/jit_coverage_check.ax`
now is.

## What did not work, this round

Two changes from the list, both implemented, measured and dropped.

Two more, from the round that shrank the prologue:

**Skipping the frame zeroing.** The callee's frame is zeroed on every call by the inline
sequence, and the bytecode emits `MEM_ZERO` for every local it declares -- so the zeroing looked
redundant. It is nearly redundant, but only nearly: the test suite passes without it (131 of
131), and `calls` improves by 1.6%. Not worth it. A program that reads a slot it never wrote is
undefined either way, and the two tiers disagreeing about *which* undefined value appears is
exactly the kind of difference the differential test exists to rule out. Reverted.

**Skipping the frame zeroing, again.** Tried a second time on the argument that the interpreter
does not zero either (`startProcess` is the only place that does), so removing it from the compiled
path would make the two engines agree *more* rather than less. It measures 1.1% on `calls` and
2.1% on `nqueens`, and the argument is not airtight in the direction that matters: what a frame
holds when the compiler is wrong about "every slot was written first" must not depend on which
engine is running. Reverted again, and the comment at the call site now says so, so a third
attempt starts from the measurement instead of from the idea.

**A high-water mark for committed stack pages.** Frames are carved from a stack that only grows,
and a committed page stays committed, so a counter in the process could answer "is this page
committed" in two instructions instead of six. Implemented; it hit on every call (a counter
proved it) and measured nothing at all -- the commit map is an L1 resident byte array, so the
probe was never the cost. Reverted rather than kept as complexity nothing asked for.

## A measurement trap worth recording

Chasing the above turned up something that had been quietly corrupting answers: `subprocess.run`
with a `/tmp/...` path. Under Git Bash `/tmp` resolves; from Python on Windows it does not, so
`acvm run /tmp/x.ax` failed immediately with `cannot open file`, exit status 1, and a
`perf_counter` around it reported **17 ms for a run that takes 2 868 ms**. Two minutes of
`date +%s%N` on the same command exposed it.

The lesson is not "use a different timer" -- `perf_counter` is exact -- but that a timing harness
has to prove the work happened. Every measurement in this document was taken either through
`docs/bench/compare.py`, which passes a real path and raises on a non-zero exit status, or
through a shell loop that reads `$?` before accepting a sample.

**Caching the frame's decoded state.** `VM::Frame` holds a `Function*`, and the interpreter
reaches `code.data()`, `code.size()` and `constants.data()` through it -- a five-deep dependent
load chain on every `CALL` and every `RET`. Caching all three in the frame (24 more bytes per
frame) measured **1.3% slower**, not faster: the chain was already resolved out of L1 by the
out-of-order engine. Reverted. What survived is `Frame::of`, because three sites were assembling
a frame by hand and a fourth would have got it wrong.

**Removing work from `CALL`'s body.** Ablating the argument store cost nothing (3.232 s to
3.251 s), ablating `zeroBytes(frameBase, frameSize)` cost nothing (3.253 s to 3.262 s), and
`-O4`, which deletes all 53.1M safe points, is worth 3.3%. Whatever the call path's cost is, it
is not in the work those functions do -- which is consistent with the bridge finding above: it is
in the transfer, not the setup.

## What is still on the table

This section used to open with "a direct call, without the C++ round trip". That was done, and
checking it before starting on it is the reason the list below is a third its old length. Two
entries were already finished and the document had not caught up; they are now recorded at the
bottom rather than proposed at the top. The habit worth keeping is the one that caught it:
measure the state of the art before adding to it.

**1. Nothing in the call path's instruction count, which is measured out.** See the entry below:
six instructions per call removed from that path changed nothing measurable, because the path is
not instruction-bound. What is left to try there is dependency-shaped rather than count-shaped --
the frame base is stored to its slot and loaded back a few instructions later at the call site,
which is a store-to-load forwarding round trip on the critical path, and every instruction
between the two is free to hide it but nothing does.

**2. Tail calls to an external function.** `library` calls are marshalled by the interpreter and
return into the caller's frame, so `IRGen` refuses to make one a tail call. That is correct and
cheap to keep; it is listed only so the omission is deliberate rather than an oversight.

**3. A compiled tail call with a literal argument, which used to crash.** Found while measuring
something else, in the shape a reader would never question:

```axiom
function body(int i):int { return helper(i + 41); }   // 43
function body(int i):int { return helper(41); }       // SIGSEGV, no output
```

The two compile to bytecode that differs in exactly one instruction -- `ADD_SUB_LOCAL_IMM` against
`CONST_INT` -- and everything the JIT reports about the `TAIL_CALL` itself is identical: `argc 1`,
expression depth 1, first argument slot 0, `frame=8`. So the lowering sees the same instruction and
the fault is in what the instruction before it left behind. That is as far as this got: a machine
code dump or a backtrace would say which, and this build has neither, so the shape is **diagnosed
and avoided rather than fixed**. `tryTailCall` now refuses a literal argument, which costs the
optimization there and keeps it for `return f(x + 1)`.

Worth recording for the next time: the parity test for tail calls used mutual recursion, which
takes the run-time-slot path. This is the compile-time-resolved path, and nothing exercised it with
a literal -- an `EXPECT_RC`-shaped gap of the same kind as the two above it, where a capability
exists and its failure path has no caller.

What used to be here -- frame zeroing, specialised arithmetic, self tail calls, mutual-recursion
tail calls, a second call entry point -- is below, done or measured out.

What is **not** on the list, because it was measured and did not work: shrinking `Value`
(1.4%), deleting `SAFE_POINT` (0.6%), and hoisting the module-level tables by hand (the compiler
had already done it, and spelling it out was slower).

### Closed since an earlier revision, with the numbers

**`--jit-precompile`, and the version of it that was twice as slow.** The lazy policy compiles a
function at its first call, which is the right default: unreachable code is never built and the
cost lands where the need is. It cannot do one thing -- move the cost to a moment the author
chooses -- and a program with a frame budget or a deadline needs that.

The first implementation walked the function table. Measured on the benchmarks:

| | lazy | whole-table precompile |
|---|---:|---:|
| `b_hashmap` compiled | 5 | **91** |
| `b_hashmap` runtime | 57.8 ms | **119.2 ms** |

Twice as slow, and the compile time was 4.7 ms of it -- so 86 never-called `stdlib` bodies were
in the instruction cache in front of the 5 that run. The pass was building the wrong set.

The fix is a walk of the call graph from the entry point, which is a different question from the
static policy this file removed. That one asked *how often* a function would run, which needs a
model of the program's data and got `shapes.ax` wrong while it was being called from two loops.
This asks whether a *path* exists, which is a fact about the bytecode -- and the one way it can
be wrong is visible in that bytecode, so it is reported instead of guessed:

```
jit: precompiled 2 of 3 function(s) in 0.20 ms
note: the program calls through function values, so precompilation could not reach every
      function that may run; those still compile at first call
```

`CALL_INDIRECT` names no callee, so a `Func` value can reach a function no walk visits. The
promise is withdrawn out loud rather than silently broken, and `--stats` splits the count into
`(N before the run, M during)` so a miss is a number: on the benchmarks M is 0.

Two bugs on the way, and the first one is the reason this only works at all:

* **`m_module` is set by `prepare`, which `run` calls -- and a precompile pass runs before
  both.** Without it `resolveExternal` answers "no module loaded", every `library` call looks
  unemittable, and the hand-off analysis refuses a wrapper whose first instruction is that call.
  `hashSetIntAdd` compiled under the lazy policy and was refused here: the pass was quietly
  worse than doing nothing, and the counts said so before the timings did.
* **The refusal count moves.** A call-graph walk reaches functions the run never calls, so
  `--stats` reports more refusals than the lazy run does (`b_hashmap`: 0 against 4). Those
  functions were always uncompilable; nothing was looking.

`tests/check_precompile.cmake` holds both halves, and each assertion was verified by breaking
the code it guards: making the walk build everything fails on the count, and dropping the
`CALL_INDIRECT` report fails on the missing note.

**A fourth promoted slot, by evicting the page offset.** The note that used to sit on the work list
said a fourth slot "would have to be one of the five callee-saved registers that carry state, and
the page offset is the only one that could move". That was right, and the page offset is cheap to
recompute -- `frameBase & 0xFFFF`, a `mov` and an `and`, both at the point of use.

It is a smaller win than the third slot, and the difference between the two is the interesting
part. The third slot was worth 3-11% on the benchmark suite; the fourth is worth nothing there.
Two measurements explain why, and neither is a contradiction:

* **In isolation it works.** Four `int` locals, five accesses each in a loop, 20 000 calls, 31
  interleaved rounds inside one binary: `min` 75.1 -> 71.0 ms, `median` 93.8 -> 87.1. 5.4% and
  7.2%, both above the noise floor.
* **No benchmark has that shape.** `sieve`'s `main` promotes all four of its candidates, but at
  7/5/4/4 accesses -- the 36 instructions it saves are invisible against its inner loop, which is
  where the time is. `matrix`'s `multiply` is the only function in the suite with unpromoted
  accesses to pay the two-instruction cost, and its net is inside the spread.

The noise floor is worth recording because it was measured, not assumed: the same binary with the
slot switched off by an environment variable, run on `arith` -- which has **two** candidates and so
emits byte-identical code either way -- came out 3.8% apart. Anything smaller than 4% on this
machine is not a result.

So the fourth slot stays, documented as a win for a shape the suite does not contain. That is a
different verdict from the third slot's, and it is the honest one: the alternative is deleting a
measured 5-7% because no benchmark happens to exercise it.

**One compare instead of twenty instructions, and the verdict it contradicts.** The inline call
zeroed and filled its callee's frame in one go, so every page the frame touched had to be
committed -- not just the first. That took a 64 KB straddle test plus a lookup in the commit map:
twenty instructions, and the straddle test was the one that stopped an 80 KB frame from crashing.

A note in this file said a high-water mark for committed pages "hit on every call and measured
nothing", and it was honest about why: it replaced the probe's indexed load with a counter
compare, which is the same L1 access. The version now in the tree asks a bigger question of the
same number. `Process::stackCommitted` is one past the highest committed stack page, and frames
are carved in increasing addresses, so "everything below it is committed" is an invariant the slow
path maintains. `frameBase + frameSize <= stackCommitted` then answers *both* the straddle question
and the commit-map question at once, and does not touch `memory.base`.

Balanced against the earlier verdict, that is worth 6.4% on a call to a trivial function (25
interleaved rounds, min 205.7 -> 192.6 ms, distributions not overlapping), and on the benchmarks:

| benchmark | before | after | |
|---|---:|---:|---:|
| `calls` | 441.9 ms | 413.1 ms | **6.5%** |
| `nqueens` | 426.2 ms | 413.3 ms | **3.0%** |
| `branch` | — | — | 4.4% (best of eleven) |
| `array` / `sieve` / `strbuild` / `matrix` | — | — | -1 to -3% (layout, see below) |

The lesson is not that the earlier measurement was wrong -- it was right about the change it
measured. It is that a recorded verdict is about a *specific* formulation, and re-deriving the
change from the invariant rather than from the old code is what made it worth re-measuring.

One bug on the way, and it is the kind that hides: the first version raised the hint by loading
`CallSetup::host` from its frame slot, which is written *after* the helper returns. That clobbered
the host the helper had just returned with the previous call's value, and every frame after it was
built at address zero. The fix is to keep the whole block on `kTmp1` and leave `kRegA` alone; the
comment now says so.

**Mutual-recursion tail calls.** `isEven`/`isOdd` are the case neither function can resolve while
the other is being compiled, so the target had to become a run-time read. `JitCache` already had a
stable slot per function for exactly this reason -- self recursion uses it -- and it grew a second
word, `tailReady`, because "compiled" and "jumpable" are different questions: a body that can hand
control back to the interpreter returns through `failureExit`, which pops a frame the tail jump has
already unwound. That is not slow, it is a corrupted stack.

The lowering tries the compile-time route first and falls back to the slot only when it cannot:

* **resolved here** -- bake the address in, zero extra instructions. This is the acyclic case and
  the common one.
* **not resolved** -- read `tailReady`, and if it is zero do a real call for this invocation. That
  call goes through `callFromSlots`, which compiles what it calls, so the slot is filled by the
  next time the instruction runs.

The hybrid is not decoration. Reading the slot unconditionally measured `wordcount` 6% slower --
it tail-calls through a one-line wrapper 40 800 times, and four instructions in that path are not
free -- and the hybrid brought it back inside the noise (-0.3% against a 1.1% same-binary
baseline).

Measured: `isEven(65000)` at `--max-depth 5` prints 1 in all three tiers, which is only possible
if the whole chain is jumps; 500 calls of `isEven(20000)` run in 117.9 ms compiled against 278.6 ms
interpreted, 2.4x.

A fallback that is reached but wrong would be worse than a refusal, so it was tested by forcing
`tailReady` to zero: the same program then traps at the 10 000 frame default, which is what a real
call chain does, and the acyclic chain still returns the right answer.

**A second promoted slot.** `rdi` is callee-saved on Win64 and this file is built for nothing else
(`kJitSupported`), so after `rbp` took the hottest `int32` slot there was exactly one more register
to give. The analysis now runs before the prologue, because the prologue is what has to push the
second register: the promotion costs a push, a resolution and a pop, and the frame grows by eight
bytes to stay 16-aligned -- seven pushes leave rsp 0 mod 16 where six left it 8.

Two thresholds were needed, and both came from measurements that went the wrong way first.

*The second slot needs three accesses, not two.* With both at two, `fib` -- an eight byte frame
with exactly two `int32` slots -- promoted its *return* slot as well and paid a push, a resolution
and a pop on 53.1M calls for two accesses each: 436.3 -> 453.2 ms, **3.9% slower**. Three keeps
the loops, which is what a second slot is for, and drops the returns.

*Tier 2 only.* Tier 1 counts the fused forms alone, so its sample is small enough that the second
slot is a coin flip -- measured slightly negative on `arith`, `matrix` and `sieve` (1.0 to 1.6%),
which is what a register spent on a slot that turns out to be cold looks like. Tier 1 keeps the
tier it had; the second slot is part of what tier 2 means.

Measured on `-O2 --jit-c2`, best of eleven, interleaved, against the build before the change:

| benchmark | before | after | |
|---|---:|---:|---:|
| `matrix` | 122.7 ms | 113.2 ms | **7.7%** |
| `nqueens` | 470.7 ms | 447.0 ms | **5.3%** |
| `sieve` | 110.4 ms | 104.5 ms | **5.3%** |
| `arith` | 41.5 ms | 39.8 ms | **4.0%** |
| `wordcount` | 50.9 ms | 49.7 ms | 2.3% |
| `strings` | 52.3 ms | 51.5 ms | 1.5% |
| `calls` | 449.0 ms | 443.2 ms | 1.3% |
| `hashmap` | 56.6 ms | 57.1 ms | -0.8% (noise) |

Tier 1 is unchanged to within run-to-run spread, which is what "tier 2 only" should look like.

**One bug worth recording, because it was invisible in the code and obvious in the machine.**
Adding a seventh push moved the fifth argument by eight bytes, and `frameBytes` *also* grew by
eight to keep the stack aligned -- the two do not cancel, so the prologue read the `CallSetup`
from wherever the pushed register happened to be. It crashed reading address `0x1B`: the garbage
it took for a setup pointer, dereferenced. The fix is a named `arg5Offset` rather than
`frameBytes + 88`, with a comment saying why the two terms are not the same term.

**A direct call, without the C++ round trip.** The inline sequence is emitted, and it is the
single largest win the call path has had. Ablating it with `ACVM_NO_INLINE_CALLS` on `calls`,
best of seven, interleaved:

| | per call | total |
|---|---:|---:|
| bridge (`ACVM_NO_INLINE_CALLS=1`) | 18.72 ns | 994.2 ms |
| inline frame setup and direct entry | 8.06 ns | 428.0 ms |

57% of the call, and it moved `calls` from 1.22× *behind* CPython to 4.18× ahead of it. The
alternative reading -- that this is a 2.3× speedup on a benchmark nobody runs -- is wrong for the
reason the original entry gave: a call is the unit of work in a recursive program, so this is the
difference between compiling one and interpreting it.

**The frame zeroing, and why it stopped mattering.** It was 8.9% of `calls` when the bridge did
`zeroBytes(frameBase, frameSize)`, which resolved a page through the store's cache before
`memset`. The inline sequence has the host address already and the page committed, so the same
work is plain stores -- and `fib`'s frame is eight bytes, which is one store. There is nothing
left to move into the prologue.

**Specialised arithmetic.** `ADD`, `SUB`, `MUL`, `DIV`, `MOD`, `AND`, `OR`, `XOR`, `SHL` and
`SHR` are all emitted inline, with the width check, the `INT64_MIN / -1` guard and the
divide-by-zero trap that the interpreter's `computeBinary` performs. Two instructions still reach
a bridge on purpose: `POW`, because its loop has three trap kinds and a second implementation of
that rule is a second place to get it wrong, and `MEM_EQ`, because it reads the page table.

**`forwardReturnSlot`, in the form of `RET_LOCAL`** — 453M instructions to 400M on `fib`, 12% of
its time. The `keep`-bit version described in earlier revisions of this file is gone, replaced by
an instruction that says one thing instead of two.

## Two bugs found by the work itself

Both are kept as comments where they happened, because both are the kind that ships.

**A mis-packed operand type truncated `int64` to 32 bits.** The first `LocalAddr; Swap; Store`
fusion copied `Store`'s type from `b` instead of `a`. `Store` keeps its memType in `a`;
`StoreLocal` keeps it in `b`. Copying the wrong one left the type zero, which is a 32-bit store,
so `map_check` reported `expected 9000000000000, got 2043514880`. Same class of mistake as an
earlier attempt at fusing `LocalAddr; Store` directly, which stored a pointer over the value being
stored.

**`StepJump` was not registered as a branch.** It carries its target in `a` like every other
branch, so three separate places that ask "is this a jump" — `jumpTargets`, `compact`, and the
predecessor graph — all got it wrong. The symptom was not a wrong jump but a *deleted program*:
`removeUnreachable` walked from index 0, saw no branch out of the loop, and removed everything
after it. The fix put the question in one predicate (`isJump`) that every pass asks, and the same
for "which slot does this write" (`writesSlot`).

## Tests that were added

- `compare_branch_check.ax` — every comparison, at 32-bit, 64-bit and float, on both sides of
  equality, through the fused form: 18 fusions. Verified by breaking the operand packing and
  watching it fail.
- `optimize_check` — asserts the `-O2` disassembly contains `STEP_LOCAL`/`STEP_JUMP` and contains
  no `LOCAL_ADDR`/`SWAP`. Every other test compares what a program prints, and a pass that
  rewrites nothing keeps the output identical by construction.
- `size_check`, `doc_check`, `init_check`, `test_cmd_check` — the reporting and scaffolding
  commands.

## What not to conclude

**Instruction count is not a proxy for time, and this document has the receipts.** A 60% cut in
`empty`'s instructions bought 11% of its time, because the instructions that remained were the
expensive ones. A later round cut 0% of the instructions and took 37% of the time, by making the
same four instructions cheaper.

Both numbers are honest, and they answer different questions. Instruction count says how much work
the program asked for. Wall clock says how much it cost. A change can improve either without the
other, so a report that shows one and infers the other is not a measurement — it is a guess with a
number attached. Every claim in this document is one or the other, labelled, and where the two
disagreed the disagreement is written down rather than smoothed over.

The machine also drifts by ±10% between sessions, so the ratios are given as ranges across
consecutive runs. A single number would look more precise and mean less. One measurement trap
worth naming, because it happened here: a table of ratios was collected against a stale binary —
`build/` had been rebuilt and `build-lto/` had not — and reported `calls` at 1.55× when the
optimised build was at 1.39×. The tell was that a direct timing of the same program disagreed
with the table. When two measurements of the same thing disagree, one of them is measuring
something else.

## What the four new lowerings were worth, and what they were not

`assert` was the single largest refusal left, and it was invisible in the benchmark table because
no benchmark calls a container. Every accessor in `stdlib/container.ax` opens with `assert`, and a
builtin outside `builtinEffect` is a hand-off point -- so a function that called one ran
interpreted, whole.

Measured on a million `Vec<int>::at` calls, `-O2 --jit`:

| | before | after |
|---|---:|---:|
| `v.at(i)` (asserts) | 214 ns | 34 ns |
| `v.size()` (no assert) | 28 ns | 25 ns |
| `v.data[i]` (no call) | 5 ns | 6 ns |

The `v.size()` column is the control: nothing about it changed, so the 180 ns is the hand-off and
not run-to-run drift. `-O4 --jit` had already been reaching 34 ns for `at`, by deleting the check
entirely -- which also turns an out-of-range index into a silent `0` where `-O2` raises
"assertion failed". The new lowering makes `-O2` match `-O4`'s speed *and* keep the check, which
is the point: `-O4` is a different program, not a faster one.

`CONCAT`, `POW` and `MEM_EQ` are all bridge calls to the interpreter's own implementation rather
than second implementations in the code generator. Each is one instruction instead of a hand-off:

| construct | interpreted | before | after |
|---|---:|---:|---:|
| `"ab" + "cd"`, 20 000 times | 172 ns | 148 ns | 99 ns |
| `2 ** 10`, 20 000 times | 129 ns | 48 ns | 29 ns |
| `a == b` on a 2-int struct, 500 000 times | 49 ns | 49 ns | 12 ns |

`POW`'s "before" column is misleading and worth explaining: the bridge was already there but wrote
its result to the wrong slot, so the value read back was the *flag* the bridge returned. `2 ** 10`
returned 1. The differential test would have caught it if any test used `**` inside a compiled
function with a non-trivial result; `pow_check` runs interpreted, and `arith` never reaches
`POW` because `-O2` folds a constant exponent. It was caught by running the program and reading
the output. Adding `feature_check` to the JIT differential list is the structural fix.

`POW` also produced a second finding: a bridge that writes through an out-pointer cannot be
lowered as "call, then push what the call returned" when the call returns a success flag. The
convention in this file is that `out` aliases the slot the first operand occupied, which is what
`runBuiltin` already did for `alloc` and `itoa`.

## What the language additions cost, and where they are free

`wrapping`, `variant`/`match`, operator overloading and `vector T` add no opcode, so the JIT, the
optimizer and the differential tests needed no teaching. Each is a rewrite in the front end:

| feature | mechanism | lines |
|---|---|---:|
| operator overloading | `checkBinary` rewrites `a + b` to `a.add(b)` | ~150 (Sema) |
| `vector T` | resolves to `Vec<T>`; `v[i]` → `at(i)`, `v[i]=x` → `setAt` | ~230 (Sema + IRGen) |
| `wrapping` | emit unsigned arithmetic, then `XOR`/`SUB` to restore the sign | ~40 (IRGen) |
| `variant` / `match` | a struct of `tag` + payload union, built and read directly | ~700 (Parser + Sema + IRGen) |

Two of these produced a lesson worth recording.

**The optimizer undid the first `wrapping` implementation.** The obvious encoding is "compute
unsigned, store into a slot of the signed width, load it back" -- the store truncates and the load
sign-extends. The store-to-load forwarding rule then folded the pair into a keeping store, which
keeps the *untruncated* value, and `127 + 1` printed `128`. That rule is sound only for values a
well-typed program would have stored; a wrapping result is deliberately not one. Measured at
`-O0` correct, `-O1` half correct, `-O2` and `-O4` wrong -- which is the signature of an
optimizer pass, not of a code generator.

The fix is arithmetic rather than a slot: `(v ^ 2^(N-1)) - 2^(N-1)` maps the unsigned range onto
the signed one, computed at 128 bits so neither step can trap at a narrow width. No store, nothing
to forward, and identical at every `-O` level.

**`vector T` is not a new type, and that is what made it cheap.** It resolves to `Vec<T>` by name,
so `sizeof`, copying, aggregate return and the native boundary all keep working, and
`vector int v` is assignable to `Vec<int>` because it *is* `Vec<int>`. The alternative -- a real
`TypeKind::Vector`, for which a stub already existed -- would have needed its own accessors, its
own growth policy and its own `free`. The stub was deleted instead: `TypeContext::getVector` and
`TypeKind::Vector` are gone, and what remains of the old path is the parse node, which is what
`vector` in a type position still needs.

## Two tiers, and the one number that decided the design

`--jit-c1` and `--jit-c2` differ in where a function's single promoted register points. That is
the whole of tier 2 so far, and getting there cost four measurements.

**Compilation costs 34 us a function.** 200 to 4000 generated functions, each with one small
loop, timed at `-O2` against `-O2 --jit`; the difference is linear to within 15%:

| functions | interpreter | `--jit` | difference | per function |
|---:|---:|---:|---:|---:|
| 200 | 51.9 ms | 59.7 ms | 7.8 ms | 39 us |
| 800 | 98.1 ms | 126.2 ms | 28.1 ms | 35 us |
| 2000 | 184.3 ms | 249.7 ms | 65.3 ms | 33 us |
| 4000 | 322.9 ms | 457.6 ms | 134.7 ms | 34 us |

For scale: HotSpot's C1 is 0.5 to 2 ms a method and C2 is 3 to 20 ms. This compiler is 15 to 60
times cheaper than C1, which is why tier 1 no longer predicts anything -- the static heuristic
was refusing work that would have repaid 34 us many times over, and `examples/shapes.ax` was
being told that an `add` called from inside two loops "runs too few times to repay it".

**The first tier-2 pass made `nqueens` slower, and the reason is the useful part.** Putting the
promoted slot's *value* in `rbp` instead of its address removes a guard, a branch and a memory
access from every use -- `mov rax, rbp` instead of `test; jz; mov rax, [rbp]`. Measured: 0.97x.
Priming the register needs the cell's contents, and that went through a bridge call, so a
function entered ten million times paid ten million calls to save three loads an iteration.

For a function that hot, **the prologue is the cost, not the loop body.** That is now the rule
any tier-2 pass is measured against, and it is why the pass that shipped changes *which* slot
gets the register rather than what the register holds: it adds nothing to the entry.

| | c1 | c2 |
|---|---|---|
| `nqueens` (min of 9, two interleaved runs) | 458.7 / 460.1 ms | 421.8 / 422.5 ms |
| ratio | | **1.09x** |

The other nine benchmarks land between 0.99x and 1.04x, which is the spread of the machine
rather than a result. The full harness disagrees with that sentence and is the better evidence:
across two runs it puts `c2/c1` anywhere from 0.84x to 1.33x depending on the row, and the same
row moves between runs -- `array` read 1.06x in one and 1.33x in the next, `arith` 1.22x and
1.11x. Only `nqueens` was measured carefully enough (two interleaved runs of nine, repeated) to
separate 1.09x from the noise, and it is the one c2 claim this document still makes.

**The harness now reports this axis as a column of its own.** Every table in "Where it stands"
carries a `c1`→`c2` ratio beside the others, so the question no longer needs a bespoke experiment:
across twenty rows it runs 0.80x to 1.37x, with ten rows faster by more than 2% (`array` 1.37x,
`bits` 1.22x, `nqueens` 1.17x, `sort` 1.12x, `sieve` and `matrix` 1.11x), seven unchanged and
three slower (`double` 0.80x, `branch` 0.92x, `quicksort` 0.95x). The geometric mean over the
suite is about 1.05x. That is a better answer than the two-run comparison above, and it says the
same thing: real, small, and not a headline.

**What is still on the table, and what it needs.** One register is what the ABI leaves: `rbx`,
`r12`-`r15` carry the VM, the frame base, the error buffer, the process and the page offset, and
`rbp` carries the promoted slot. A real allocator needs four or more, which means taking `rsi`
and `rdi` (callee-saved on Win64, argument registers on SysV -- so the pushes have to come after
the arguments are consumed, and the two ABIs disagree about which registers those are), and it
means spilling around every bridge call rather than only at the entry. The measurement above
says where the budget has to go: any saving in the body has to be larger than what the entry
pays for the extra registers.

## `--stats-jit`, and the three plans it cancelled before they were written

`--stats-jit` reports three facts per function: how many instructions produced machine code, where
the hand-off sits, and how many times the function was entered. It was built to choose between the
optimizations that were next on the list. It removed most of them.

```
safe          39/39  bail -   7226824 entries     nqueens
fib           13/13  bail -  53100000 entries     calls
hashSetIntAdd 11/11  bail -    200000 entries     hashmap
multiply      78/78  bail -         3 entries     matrix
fill        refused  bail -         0 entries     (unsigned division)
```

**On the fourteen benchmarks that were in the suite when this was written, every function lowers
completely. There is no hand-off anywhere, and the only refusal is a function that runs three
times.**

That cancelled OSR. OSR exists so a function that cannot be compiled whole can still have its hot
loop compiled; with zero bails there was nothing to compile, and the plan was costed at 400 lines
of state machine before anyone looked. The measurement that replaced it was 150 lines and took an
afternoon.

**The twenty-benchmark suite reopened it, and the row that reopened it has since been replaced.**
`sort` used to be refused twice at entry and bail at instruction 44 of 72 inside the merge loop
(see "`sort`: the library call, and the hole the old row found"); that row now calls the native
library and no longer shows either symptom, so the claim above stands true of *all twenty* again
at the level they are measured at -- and is false of the compiler, which still refuses those two
functions. The distinction matters: the suite stopped covering the case when the benchmark changed
its subject. The two cases want different answers, and neither is OSR as originally priced: the
entry refusal is a missing lowering for a builtin in the first instruction, and the bail is a
missing lowering for `COPY_STEP` -- an instruction whose stack effect `effectOf` already models,
which is why it becomes a clean hand-off instead of a refusal. Teaching the tier those two is a
much smaller change than compiling a loop out of an interpreted body, and it is the smaller change
that the measurement asks for.

**The prologue probe, priced rather than assumed.** 17 instructions per call decide whether the
frame's page is committed, and with 53.1M and 7.2M entry counts on the table they looked like the
obvious next target. Measured by stubbing the probe out on benchmarks whose frames already sit in
committed pages: `calls` -0.1%, `hashmap` 0.2%, `nqueens` -1.1%, `quicksort` 2.0%,
`wordcount` 2.5%. Nothing. The file already said so -- "the probe is an L1 access either way.
Reverted rather than kept as unmortgaged complexity" -- and the timing confirms it: seventeen
L1 instructions on a modern core retire in four cycles, and a call is not four cycles.

Two estimates died there, both by the same mistake: counting instructions instead of cycles.

## A 3.5x anomaly that was my own measurement script

For one session this document claimed a 3.5x gap between two equivalent programs, and then
claimed it was real-time scanning. Both claims were wrong, and the way they were wrong is worth
more than either would have been.

What actually happened: a scratch script measured programs with

    subprocess.run([acvm, "run", "/tmp/eoftest/x.ax", ...])

on Windows. `/tmp` is a Git Bash convention; a native Windows binary interprets it as
`<current drive>:\tmp\...`, and the file is not there. The binary printed

    error: cannot open file '/tmp/eoftest/x.ax'

and exited 1 after **21 ms of start-up**. The script reported that as the program's time, and
22 ms next to a real 84 ms run reads as a 4x speedup rather than as a failure.

Nothing caught it because:

* The comparison printed only the fastest sample, not the exit code. Three separate scripts all
  had the same hole, so re-running them reproduced the "result" with confidence.
* `cmp` and `ls` *did* find the file -- they were running under bash, which translates the path.
  So the evidence "the bytes are identical, therefore the difference must be environmental" was
  produced by the one tool that could read it and checked by the one tool that could not.
* The interpreter column was explained away. 388 ms against 23 ms looked like "the fast variant
  must be skipping work", and that story was convincing enough to justify an hour of hunting for
  a code-generation bug. It was the other way round: 388 ms was `-O2` *without* `--jit`, which
  really does run the loop, and 23 ms was a process that ran nothing.

Measured properly -- both files in `docs/bench/`, absolute Windows paths, exit codes checked --
the two variants are 84.8 and 85.1 ms, and every number in `compare.py`'s table reproduces to
within a millisecond of what this document already recorded.

**The lesson is not "verify your paths".** It is that `best_ms` in these scratch scripts returns
a float and throws the exit status away, so a failure is indistinguishable from a fast success.
`compare.py` does not have this hole -- it raises on a non-zero return code and on `runtime error`
in stderr -- which is why its table was right the whole time and the scratch scripts were not.
Anything that measures has to treat "did it run" as the first measurement, not an assumption.


## A redundant page test in the inline call, and how it was found

The inline call sequence resolves the callee frame's host address with a straddle test -- is the
whole frame inside one 64 KB page -- because the fast path then zeroes the frame with plain
stores, and a frame crossing a boundary would write into a page that test never looked at. That
is the test that made an 80 KB frame crash before it existed.

Seventy lines later, building the `CallSetup` the callee reads, the same test was made again,
on the host address this time rather than the frame base. It is the same test: `host` is
`memory.base + frameBase`, `memory.base` is page aligned, so `host & 0xFFFF == frameBase &
0xFFFF` and the two boundaries are the same boundary. The second copy could only ever produce
the answer the first one already had -- in the fast path. In the `frameHost` path it was doing
real work, because that path is reached for two different reasons (the frame straddles, or its
page was not committed yet) and only the first rules out a single page.

So the fix is not to delete the second test but to move the answer forward: the fast path knows
it, so it stores `firstPage` there and skips ahead; the helper path keeps the test, now with the
comment that says why it is still needed.

Measured on `calls`, best of fifteen, both binaries interleaved run by run:

| | c1 | c2 |
|---|---:|---:|
| before | 450.5 ms | 450.3 ms |
| after | 436.1 ms | 435.3 ms |
| | **3.2%** | **3.3%** |

`nqueens` gained 1.4% and `arith` 1.2%, both consistent with a call that got shorter.

The absolute numbers in this section are higher than the ones earlier in this file because the
machine was loaded while they were taken; the ratio is the measurement, and that is why the two
binaries were interleaved rather than timed one after the other. Seven instructions out of about
a hundred is not visible in a single pair of runs at this noise level -- it took fifteen
alternating pairs to see the same sign every time.

## Tail calls, and the frame stack the tutorial used to describe

`TUTORIAL.md` said, in as many words, "There is no tail-call elimination; deep recursion grows
the frame stack." That sentence is now wrong, and this is the change that made it wrong.

**What it was costing.** `count(20000, 0)`, whose recursion is bounded by its own argument in
every language that eliminates tail calls, trapped:

```
runtime error: allocation failed: call depth exceeded 10000 frames in 'count' (unbounded recursion?)
```

Nothing about the function is unbounded. What grows is the frame stack, because
`return count(n - 1, acc + 1)` compiles to `CALL` and the callee's frame goes on top of the
caller's -- and the caller has nothing left to do after the call returns except hand the value
on and die.

**The shape, and where it is recognised.** `return f(...)` generates:

```
    ADD_SUB_LOCAL_IMM ...
    SAFE_POINT
    CALL         count, argc 2
    STORE_LOCAL  frame+0 i32     <- the return slot
    RET_LOCAL    frame+0         <- the epilogue, shared with every other return
```

The store and the load cancel: the value leaves the call, goes into a slot, and comes back out.
`IRGen` rewrites the `CALL` into a new `TAIL_CALL` opcode **after** the operand has been
evaluated, which is what keeps one implementation of the calling convention -- only the last
instruction's meaning changes.

The shared epilogue is why this lives in `IRGen` and not in the optimizer. A peephole sees
`CALL; STORE_LOCAL; RET_LOCAL` in a function whose other `return` jumps to the same
`RET_LOCAL`, and must refuse, because that slot is reachable from a path that did not call
anything. `IRGen` knows which `return` it is emitting, so the shared epilogue is not a problem
for it: the tail-called path simply never reaches it.

**Refused, in four cases, each for a reason the frame cannot express.**

- *An aggregate return*: the destination pointer is a hidden first parameter living in a slot of
  the frame being replaced.
- *A different return type*: the callee's result goes straight to this call's caller, so the
  width read has to be the width written.
- *An aggregate argument*. This one was a bug before it was a rule. An aggregate is passed as
  its address, and `emitBaseAddress` produces an address **inside this frame** -- which the tail
  call frees and then reuses for the callee. Measured: `b.gt(a)`, whose body is
  `return other < self`, answered `false` where `a.lt(b)` was `true`, because the second
  parameter was read from the slot the first one had just overwritten.
- *An argument that takes an address* -- `#value`. Same failure one level down, and the type
  cannot catch it: `ptr char` is the same type whether it came from `alloc` or from `#local`.
  Measured: `vecPushStr` passes `#value as ptr char` to `vecPush`, and the pushed string
  descriptor was read from memory the callee had already overwritten. `regex_check.ax` failed
  six assertions because of it. The test is on the expression (`UnOp::AddrOf`), not on the type.

**Only a self call.** `TAIL_CALL` is emitted only when the callee is the function being
generated. A tail call to a *different* function is left as `CALL; STORE_LOCAL; RET_LOCAL`, and
the reason is measured rather than assumed: lowering it costs the whole function its compiled
form. `hashMapIntGet` is a one-line wrapper -- `return takeValueOf(hashIntTake(...), out)` --
and `b_wordcount` calls it in its inner loop. With cross-function tail calls emitted, that
wrapper became a hand-off point, ran interpreted, and took `wordcount` from 47.6 to 60.4 ms,
**27% slower**. Restricting the rewrite to self calls gives the elimination where it matters and
leaves the wrappers compilable.

**In the compiled tier it is a loop, not a jump.** A self tail call has the frame already: same
`frameBase`, same pinned pages, same promoted slot addresses, same budget seed. So the compiled
form is "store the arguments over the old ones and jump back to the body" -- no prologue, no
frame push. Two things had to be right:

- **The loop label goes past the entry counter.** Bound first at the top of the body, it made
  `count(20000, 0)` report **20 001 entries** for a single call: every iteration was counting
  itself. The label now sits after the counter and after every prologue instruction.
- **Arguments live in native slots, parameters in VM memory**, so storing one cannot disturb the
  other, and the copies can be done one at a time. A parameter that straddles a page hands the
  whole instruction back to the interpreter, which re-reads the arguments from the value stack --
  untouched by the aborted sequence.

**Measured.** One million tail calls, `count(1000000, 0)`, best of nine:

| | interp | `--jit` | `--jit-c2` |
|---|---:|---:|---:|
| total | 50.3 ms | 20.9 ms | 21.6 ms |
| per call | 50.3 ns | 20.9 ns | 21.6 ns |

2.4× for the compiled tier. That is smaller than the 53 ns against 8 ns the *inline call* path
measures, and it should be: a self tail call does not pay a call at all, it pays a parameter
store and a jump, so what is left is the loop body -- `CMP_LOCAL_IMM` and two
`ADD_SUB_LOCAL_IMM` on `count` -- and control flow around it.

**The number that matters is not a ratio, though.** Before this change, `count(1000000, 0)` could
not run at all: interpreted it trapped at `kMaxCallDepth`, and `--jit` **crashed**. That second
half was an undocumented bug of its own, found while measuring this one.

It is not specific to tail recursion, and it is worse than it first looked. Measured on this
machine, `--jit` on a body that genuinely recurses:

| shape | interpreter | `--jit` |
|---|---|---|
| `deep(n-1) + 1`, depth 1 490 | ok | ok |
| `deep(n-1) + 1`, depth 1 495 | ok | **crash** |
| `isEven`/`isOdd`, depth 1 100 | ok | ok |
| `isEven`/`isOdd`, depth 1 200 | ok | **crash** |

The VM's limit is 10 000 frames, and the compiled path checks it before every inline call -- but
each VM frame is also a native stack frame (return address, six saved registers, the body's own
slots), so the 1 MB Windows default stack runs out at roughly **1 500 frames, a seventh of the
limit it advertises**. A trapping limit enforced above a limit that faults is worse than no limit:
the program dies with `0xC00000FD` and no diagnostic at all, while the *interpreter* handles the
same program correctly.

A self tail call reuses the frame, so it never grows either stack, and the crash is gone for the
one shape most likely to recurse deeply. Every other recursive program still hits it -- which is
why this is now a correctness item rather than an optimisation, and why the fix has to include
bounding the compiled path's own stack use, not only eliminating more tail calls.

The benchmarks move by nothing outside run-to-run spread, which is what "the elimination is only
reached by programs that recurse in tail position" should look like. The largest apparent change
is `quicksort` at 2.8% *slower*, and it is worth recording why that is not a regression: the
program contains no tail call, both builds compile the same five functions and refuse none, and
the bytecode the two produce is byte-identical -- same md5, empty `diff`. Two copies of the same
binary compare 1.1% apart on this machine, so 2.8% across two LTO builds is code layout, not
logic. Anything that did change would have shown up as a bytecode difference first.

**A correction.** This section used to end by saying that a tail call to *another* function kept
its frame, so mutual recursion still grew the stack. That stopped being true when `TAIL_CALL`
landed and the note was not updated. Measured:

```
isEven(1000000)                                     -> true
--jit --stats-jit: 3 compiled, 0 refused
  isOdd   9/9  bail  -  500000 entries
  isEven  9/9  bail  -  500001 entries
```

Two functions, a million alternating calls, and neither stack grows. The control case still
behaves: adding `+ 1` to the recursive return makes it a non-tail call, and `nonTailEven(20000)`
traps at 10 000 frames while `tailEven(20000)` completes. What really is not eliminated is a
tail call to a `library` function, where the FFI marshals into the caller's frame.

## Recursion depth is a run-time setting, because the stack was the limit

The limit used to be one number, `kMaxCallDepth = 10 000`, enforced by a compare against an
immediate in both tiers. It was wrong in three ways at once, and each one had to be fixed
before the other two mattered.

**It was not the limit.** The frame array is 24 bytes a frame; 10 000 of them is 240 KB, which
no machine has ever been short of. What runs out is the *native* stack: every active VM frame
in compiled code is also a native frame -- return address, six saved registers, the slot area --
at roughly 800 bytes. Windows reserves 1 MB by default, so compiled code reached the bottom at
about 1 500 frames and died with `0xC00000FD`, no message, long before the frame count could
stop it. The interpreter was correct throughout, which made it a case where `--jit` was *less
safe* than not compiling.

**It could not be changed.** A program that recurses once per input element needs to say how
much input it expects, and a constant cannot hear that.

**Its message was wrong.** The frame-count check jumped to the overflow trap limb, so a deep
recursion reported "integer overflow in compiled code" -- a cause the program never had.

### What replaced it

`--max-depth <n>` sets the depth, defaulting to 10 000 and capped at 65 536. The cap is the
frame array's capacity, which can be larger than the default because the array is now sized
from the run's setting rather than the ceiling:

- sizing it at 65 536 made `jit_event_check` go from 0.94 s to **18 s**, interpreted, with the
  instruction count unchanged at 3 960 135. That is 1.5 MB of allocation per process, paid on
  every process the event handler creates. Sizing it from `--max-depth` gives 240 KB at the
  default and removes the regression entirely.

The executable reserves 64 MB of stack (`-Wl,--stack,67108864`). Reserve is address space, not
memory: a program that recurses ten deep commits 4 KB and pays nothing for the rest. 64 MB is
what makes 65 536 frames fit, measured at 65 000 deep rather than estimated.

Generated code compares against a value it loads, not an immediate. Two ways to get that wrong
were tried and both worked, which is worth recording: a field on the VM read through a computed
offset, and a namespace-scope global whose address is baked in. The field form is the one that
should have been used and was not, because the offset comes from a non-standard-layout class --
the global is a number that cannot drift, and the setter writes both.

**A prologue check on the stack itself.** Every function that can call compares `rsp` against
the bottom of the thread's stack, found once at startup with `VirtualQuery` on a local. A
recursion the frame count allows but the stack does not is now a trap that names the problem.
Only functions that can call pay the three instructions: a leaf cannot deepen a call chain.

### Three bugs found on the way, all in the same call path

1. **Every trap inside a callee was reported as an integer overflow.** The inline call sequence
   checked the callee's outcome and jumped to the overflow trap limb on zero, overwriting the
   reason the callee had already written. `call depth exceeded` arrived as "integer overflow in
   compiled code". It now returns zero without touching `*error`.
2. **`frameHost` returning null was written through.** The helper returns null when the frame
   cannot be committed -- the 256 MB memory cap, or an address space that will not extend -- and
   the sequence stored the callee's parameters through it. A 40 000 deep recursion with an 8 KB
   frame took the process down while the interpreter reported the memory cap.
3. **A conditional jump to a far trap block did not survive the patch.** The depth check used
   `jcc` to a limb at the end of the function, several kilobytes away, and fell through: the
   check existed, trapped when made unconditional, and never fired when conditional. Both new
   traps set their message and leave in place instead. This is the one that cost the most time,
   and the way past it was to stop trusting the jump and inline the three instructions.

### What used to be wrong here, and is not any more

This section used to say that a deep recursion whose *frames are large* still died rather than
trapping: `int8 pad[8000]` at 40 000 deep wants 320 MB of VM stack against a 16 MB region, so
`stackTop` would walk out of the stack into the heap -- the interpreter stopping at the 256 MB
memory cap, and the compiled path not checking at all.

The bound was the first thing fixed and the *size* was the second. It is now a field on the
process, `Process::stackLimit`, because the size depends on the module: `main` and the declared
`process` functions divide one 512 MB region between them, so a program with no `process`
declaration gives `main` 128 MB (half the page budget -- see `kMaxStackBytes`) where it used to
get 16 MB, and a program with the maximum number of declarations gives each of them exactly
what the old constant did. Both tiers check it, and after the message fix they say the same
thing:

```
[interp] allocation failed: stack exhausted in 'pad': 131072 KB is the whole stack and this frame needs 8024 bytes
[--jit]  allocation failed: stack exhausted in 'pad': 131072 KB is the whole stack and this frame needs 8024 bytes
```

It traps at about 16 000 frames of 8 KB, which is 128 MB divided by 8 KB. Every ordinary deep
recursion -- the shape the limit was ever about -- still runs to 65 000.

### Two silent overlaps the fixed stride was hiding, and one crash

Making the size a field meant deciding where the slots are, and writing the layout down as
arithmetic rather than as three constants that happened to be far apart showed two collisions
that had been in the source for as long as the code has:

- **Declared process 3 started exactly at `kWorkerStackBase`.** The declared region was
  `kStackBase .. 0x1400'0000`, which is four strides; the fourth process began where the
  first worker's stack begins. `sync_check.ax` declares twenty processes, so it has been
  running on top of the whole worker region for as long as that test has existed.
- **The three scratch stacks were worker slots 9, 10 and 11.** `kStackBase + 0x0D/0E/0F00'0000`
  is spelled as an offset into the process region, but 0x0D strides is inside the worker
  region. A program that hit an event inside a parallel region had two live frames on one
  address range.

Neither was reproducible as a failure, because nothing in the suite runs events and
`parallelFor` at the same time. They are now separated by construction: declared stacks own
`0x1000'0000 .. 0x3000'0000`, workers `0x3000'0000 .. 0x4000'0000`, and the scratch processes
sit above the worker arenas at `0xB000'0000`.

**The crash was reachable as soon as the bound grew.** `PageStore::get` hands out a scratch page
once the 256 MB cap is hit rather than returning null -- the interpreter traps on
`memoryExhausted()` before the substitution can matter, so that is defensible there. It is not
defensible for `frameHost`, which the compiled call sequence *writes through*: the frame lands in
the scratch page while the body it jumps into addresses locals as `memory.base + frameBase +
offset`, which is not the scratch page. A 32 KB frame 8 192 deep is exactly 256 MB, and `--jit`
exited with `0xC0000005` and printed nothing while the interpreter reported the cap. `frameHost`
now treats `exhausted` as its own answer and returns null, so the compiled tier traps with the
same sentence the interpreter uses.

## A microbenchmark that measures code layout, not the change

Measured while adding cross-function tail calls, and recorded because it cost an hour and would
have cost more if it had been believed.

`b_branch` came out 11% slower. Reproducible: thirty-one alternating runs, `min` 94.0 against
104.4, the two distributions not overlapping. The obvious suspects were the new prologue checks,
so each was ablated with a switch -- the depth comparison as an immediate against a load, the
stack bound on and off -- and none of them moved it. `classify`, which is the whole benchmark at
5 000 000 calls, has `needs.calls == 0`, so neither check is even emitted for it.

The bytecode was byte-identical (`diff` empty, same md5). The generated code was the same size,
56 040 bytes. Dumping the machine code settled it: **the two versions emit byte-identical
instructions**, and the only difference is the absolute addresses baked in for helper calls --
`mov r11, <address>; call r11` at four sites, pointing at `setTrapMessage` and the slot helpers.
Those addresses moved because the surrounding C++ changed size, which is unavoidable.

So an 11% difference with identical machine code. That is not a logic regression and it is not
something the change can be made to un-do: the loop in `classify` is branch-dense and short
(93 ms), and where its code and the helpers it occasionally calls land relative to cache sets and
the branch target buffer is a property of the binary, not of the algorithm.

Two things worth keeping from this:

* **Compare generated code before believing a number.** A byte-identical dump turned a plausible
  "the new checks are slow" into "the addresses moved", which is a different fact and needs no
  fix. The same check is what ruled out the `quicksort` reading earlier.
* **A microbenchmark that is one branch-dense loop is a layout probe.** The whole-program
  benchmarks -- `quicksort_max`, `tour`, `generics_demo` -- moved by 1.7% or less across the same
  pair of binaries. When one primitive moves and the programs do not, believe the programs.

## A third promoted slot, and how the demand was counted before building it

`rsi` had never been used by this file -- only `rbx`, `rbp`, `r12`-`r15` and, since the second
slot, `rdi`. So the note that said "a third slot would have to come from `rsi` and past that it is
spilling" was right about the register and wrong about the cost: nothing had to be spilled to
reach three.

The demand was counted before the slot was built, because "promote more slots" had already been
guessed at twice. Walking the instruction histogram of every function in the benchmarks that
matter, at the threshold the second slot uses (three accesses):

| function | benchmark | extra candidates |
|---|---|---:|
| `place` | `nqueens` | 2 |
| `safe` | `nqueens` | 2 |
| `multiply` | `matrix` | 4 |
| everything else | — | 0 or 1 |

So three functions wanted a third slot and one of them wanted a fourth. That is enough to build
the third and not enough to build the fourth.

Measured, best of nineteen, `-O2 --jit-c2`, against the build before it:

| benchmark | before | after | |
|---|---:|---:|---:|
| `array` | 29.2 ms | 26.0 ms | **10.8%** |
| `sieve` | 108.2 ms | 102.8 ms | **5.0%** |
| `hashmap` | — | — | 4.7% (best of nine) |
| `wordcount` | — | — | 4.8% (best of nine) |
| `strbuild` | — | — | 3.4% (best of nine) |
| `nqueens` | — | — | 2.8% (best of nine) |
| `matrix` | 114.4 ms | 115.9 ms | -1.3% (noise) |
| `double` | 47.1 ms | 47.6 ms | -1.1% (noise) |

`matrix` is the interesting non-result: it has the most candidates and gains nothing, which means
`multiply` is not where its time goes -- the inner loop is already served by the first two slots
and the third saves address arithmetic that was not on the critical path.

The stack alignment had to be recomputed, and it is the kind of arithmetic that is wrong until it
is written down. With six pushes rsp sits 8 mod 16 and `kFrameBytes` is 8 mod 16; seven pushes
leave it 0 mod 16, so the frame has to be 0 as well (`kFrameBytes + 8`); eight pushes put it back
to 8 mod 16, so the frame goes back to `kFrameBytes`. `arg5Offset` moves by eight per push, which
means it is 88 plus eight for each of the two optional registers -- and getting that wrong reads a
saved register where the `CallSetup` pointer should be, which is the failure the second slot
already paid for once.

## `firstPage` was a promise, and tail calls broke it

Found by auditing the paths the tail-call work touched, not by a failing test -- which is worth
saying, because the bug had been in the tree for two commits and every one of 158 tests passed.

The inline call builds a `CallSetup` for its callee: frame base, the one page the frame lives in,
and the slot the result belongs in. The page is filled only when the whole frame fits in it, and
the prologue that reads it says, in as many words, "the check is not repeated here: a frame that
straddles a boundary arrives with `firstPage` null".

That is true of the two callers it was written for. A **tail call** broke it: it forwards the
setup it was given, unchanged, to a function whose frame may be larger. The page is still the
right page -- same base -- and the frame no longer fits in it, so the compiled body addressed
slots past the end of committed memory.

Measured with a sweep over frame positions, `int8 pad[N]` for N from 64 800 to 65 535, each
tail-calling a function with a 600-byte frame:

| | crashed or disagreed |
|---|---:|
| tail call into the larger frame | **79 of 92** |
| the same call, not in tail position | **0 of 34** |

So it was a tail-call bug and not a large-frame one, which is what pointed at the setup. The fix
is at the consumer, where the invariant is actually needed: the prologue verifies
`(frameBase & 0xFFFF) + frameSize <= 65536` before it uses `firstPage`, and falls to the general
page-resolving path otherwise. Three instructions, on a path that was going to trust the hint
anyway, and they make the field a hint instead of a promise -- which is what it is, now that a
third kind of caller exists.

Re-swept afterwards: 0 disagreements in 188 combinations of frame position and callee frame size.
`tests/tail_frame_check.ax` holds four of those positions permanently; it exits 139 on the build
before the fix and prints `8 8 8 8` after it.

**The lesson is about the audit, not the fix.** The setup is passed between three parties now --
the inline call, `callFromSlots`, and the tail jump -- and two of them were written against an
assumption the third did not satisfy. A comment that says "the check is not repeated here"
becomes wrong the moment a new caller appears, and nothing fails until the frame lands in the
wrong place.

## Six instructions removed from the call, and nothing changed

The work list said the call path spends eight `mov`s moving `vm`, `process`, `error` and the frame
base across a boundary that already preserves them: four at the call site, four in the callee's
prologue. Three of those four are the same value on both sides -- `rbx`, `r14` and `r13` are
callee-saved, so a compiled caller has them live and a compiled callee need not be told -- and only
the frame base genuinely differs.

So the plan was a second entry point: the callee emits its prologue twice, once reading the ABI's
four argument registers and once assuming the three are already set, and a compiled call site
enters at the second with just the frame base in `rcx`. Six instructions off a sixty-three
instruction sequence, plus four register dependencies.

It works, and it is worth nothing:

| 41 interleaved rounds, one binary, `-O2 --jit-c2`, 20M calls to a one-line function | min | median |
|---|---:|---:|
| four `mov`s | 197.1 ms | 206.7 ms |
| second entry, one `mov` | 199.9 ms | 208.6 ms |

Slightly *slower*, which is noise, which is the point: the change is not measurable in either
direction. Two facts explain it, and the second one is the useful one.

**Register-to-register moves are free.** `mov rbx, rcx` is eliminated at register rename on every
x86 core since Sandy Bridge -- it occupies a slot in the decoder and then costs no execution port
and no latency. Removing six of them removes six decode slots and nothing else.

**The call path is not instruction-bound.** That is consistent with the one call-path change that
*did* pay: replacing a 64 KB straddle test plus a commit-map lookup with one compare was worth
6.4%, and the thing it removed was a **dependent load**, not the seventeen instructions around it.
Put next to this measurement, the rule is: on this path, count the dependent memory operations,
not the instructions. The next candidate is therefore the frame base's store-to-load round trip --
written to its slot when the frame is pushed and read back at the call site -- with everything
between the two free to hide the latency and nothing arranged to.

Two bugs on the way, both worth recognising again:

* **A second entry point has to build its own frame.** The first version bound the label after the
  pushes and `sub rsp, frameBytes`, so a caller that entered there skipped both: `rsp` stayed at
  the caller's value, the frame was read from the wrong place, and the epilogue returned through
  whatever was on the caller's stack. The fix is to emit the saved registers and the frame
  allocation on both paths -- the code is emitted twice and runs once.
* **An ablation switch left set.** A `if (false)` from an earlier experiment stayed in the call
  site, so the "fast" caller passed the VM pointer where the frame base belonged. The symptom was
  a callee reading its parameters as zero, which looks like a slot-addressing bug and is not.
  Ablations should be reverted before the next experiment, not after the next one works.

## `parallelFor`, and two caches that were only correct with one thread

Real parallelism already existed: `stdlib/parallel.c` plus the pool in `stdlib/threadpoolImpl.h`.
Its header states the limit plainly — *"Axiom has no function pointers, so `ParallelFor(callback)`
cannot be written"* — so every operation got its own C entry point: sum, count, max, min, fill,
sort. `Func<int, int>` removes the reason, and `parallelFor` is the general case.

It lives in the VM rather than in a C module because that is the whole point: only the VM can
call an Axiom function. The pool is the same idea as `parallel.c`'s and for the same measured
reason (creating a thread costs 50-100 µs on Windows, so twelve of them are a millisecond before
any arithmetic), just with the dispatch target being a VM call instead of a fixed C function.

Each worker owns a `Process`, which is what makes this safe at all: a process already owns its
stack (a 16 MB stride) and its arena, so workers cannot write each other's locals or
allocations. What they share is the program's globals — the same contract `parallel.c` documents.

### The two bugs

Both were per-VM caches on the interpreter's hot path, and both produced **wrong answers rather
than crashes**, which is why the first parallel run "worked":

**`residentInt32`'s one-entry page cache.** `int` local loads and stores ask it whether the
address is in a committed page and use the pointer directly. Two threads stepping two processes
in different pages overwrote each other's entry, so one dereferenced the other's page believing
it was its own. Measured: 30 of 400 indices wrong, all in one contiguous run — and only under
the interpreter, because compiled code computes its addresses itself and never asks.

**`m_pinned`.** The prologue's pinned-page array is cached by frame base, on the same reasoning.
Two workers have two frame bases, so the entry missed at best and handed one worker the other's
pages at worst.

Both are `thread_local` now, the page cache tagged by the store as well as the index because a
thread can host more than one VM (the test runner does) and two address spaces share page
numbers. `tests/parallel_for_check.ax` asserts the property that would have caught them: the
same body run sequentially and in parallel must agree **index by index**, not just in total.

A third shared-state item needed a different fix: `callFromSlots` recorded its frame floor in the
VM, and two threads inside it at once made one of them stop at the other's depth. It is
`Process::frameFloor` now, with an atomic counter at the VM level for the one question that is
genuinely global ("is any sub-run active"). Same argument for the page-commit path: `pageCount`
and the "past the cap" decision are guarded by a mutex taken only when a page is actually
committed, never on the hit path.

### The numbers, including the one that says don't

12 cores, `-O2 --jit`:

| | serial | parallel | |
|---|---:|---:|---:|
| 4 000 items, 40 000 iterations of work each | 630 ms | 120 ms | **5.3×** |
| 200 regions of 1 000 trivial items | 19 ms | 230 ms | **0.08×** |

The second row is the useful one. A region costs about **1 ms of fixed dispatch** — waking
twelve blocked threads — and each item costs about **40 ns** of marshalling. Bracket the
dispatch cost directly: a region of one item takes 200 µs, the same region shape with twelve
workers takes 1 140 µs, and the thousand items between them account for 40 µs. So a region has
to contain roughly a millisecond of work before it can pay, and the fixed-operation functions in
`stdlib/parallel.c` stay the right answer for a bare array sum.

### What did not work

**Spinning before blocking.** The obvious fix for a 1 ms wake is to not sleep: workers spin on the
round counter for a few tens of microseconds before blocking. Measured: a region of 1 000 trivial
items went from 1 181 µs to 1 376 µs. The gap between regions in the benchmark was longer than
the spin window, so the spin was pure waste — twelve cores burning `pause` and then blocking
anyway. Reverted.

**Unsigned chunk arithmetic.** The first version cast the bounds to `uint64` for the chunk math.
A negative `lo` wrapped to something near 2^64, `end = min(hi, begin + chunk)` came out below
`begin`, and the loop body never ran: `[-3, 3)` returned 5 instead of 19. Signed throughout now,
and the test covers a range below zero.

## `parallelFor` claimed its chunks, and a race that had been there all along

Two changes to `VM::runParallelFor`, found by trying to break it rather than by reading it.

**Chunks are claimed now, not assigned.** Static division was the first version, on the argument
that neighbouring indices touch neighbouring memory and the division happens once. Both true, and
both outweighed: what an index costs is the body's, and nothing in `Func<int, int>` says that cost
is constant in `i`. Measured on twelve cores:

| body | static chunks | claimed chunks |
|---|---:|---:|
| uniform (`acc = acc * 37 + 11` 300 times) | 4.6x | **4.9x** |
| skewed, periodic (`rounds = 20 + (i & 63) * 20`) | 3.5x | **3.7x** |
| skewed, monotone (`rounds = 20 + i / 1000 * 20`) | **3.1x** | **3.8x** |

The monotone row is the one that made the case: with work growing 64-fold across the range, the
last statically assigned worker inherited the dense end and eleven cores sat idle. The uniform row
improved too, for a different reason — a worker that finishes its share early can now take another,
so the tail of the range is no longer bounded by the slowest single share.

Claiming costs one `lock xadd` per chunk, at eight chunks per worker: 96 atomic adds for a region
worth tens of milliseconds. Eight was chosen so the worst case — one item at the end costing as
much as a whole chunk — costs an eighth of the region rather than a whole share.

**The nested-region bug, which predates both of those.** `parallelFor` has a guard for a body that
itself opens a region: `g_insideParallelJob` is thread-local, so the inner call sees it and runs
inline instead of dispatching to a pool that is already busy. What it did *not* do was run inline
on the right process. The inner call allocated its own slots first — addressed by index,
`kWorkerStackBase + i * kStackStride` — so a nested `slots[0]` was the exact memory the outer
worker 0 was running in, and `resetProcess` zeroed that frame from underneath it.

The result was wrong answers, not a crash, and different wrong answers per tier — which is what
gave it away:

| | before | after |
|---|---:|---:|
| `parallelFor(0, 100, nested)`, interpreter | 5194 | 5550 |
| the same, `--jit` | 5095 | 5550 |
| the same, `--jit-c2` | 5194 | 5550 |

Expected 5550: 4950 from the 100 bodies plus 100 x 6 from the inner region. The old numbers agree
with nothing, and they change between runs.

It had been in the tree since `parallelFor` landed, and `tests/parallel_for_check.ax` did not catch
it because its "region inside a region" assertion called `parallelFor` from `main`, not from a
body — it proved the guard prevented a deadlock and never touched the process it chose. The test
now has a real nested body, and confirmed to catch this: with the fix reverted to `slots[0]` it
fails with 7143 on one run and 7537 on the next.

That is the shape worth remembering. A guard that prevents the *visible* failure (a deadlock) can
leave the *invisible* one (a wrong process) untouched, and the test written for the guard will
pass.

### Eight chunks per worker, measured instead of argued

The paragraph above justifies eight by arithmetic -- one item costing a whole chunk is an eighth of
the region -- and the number had never been swept. It has now, on twelve cores, five runs each,
minimum reported. `-mxm`-style flags do not reach it, so the sweep was a temporary environment
variable, since removed.

| chunks/worker | uniform | skewed (work grows with `i`) | one heavy item |
|---:|---:|---:|---:|
| 1 | 23.6 | 50.8 | 19.8 |
| 2 | 23.3 | 45.3 | 20.3 |
| 4 | 23.2 | 43.9 | 20.1 |
| **8** | 24.1 | **42.9** | 19.9 |
| 16 | 23.9 | 41.7 | 19.7 |
| 32 | 23.7 | 37.6 | 20.2 |
| 64 | 24.0 | 37.5 | 20.4 |

Two rows are flat and that is the expected result: when every item costs the same, chunk size only
changes how many `lock xadd`s there are, and 96 of them is nothing. The "one heavy item" row is flat
for a subtler reason -- claiming means the worker holding the expensive item does not block the
others, which is exactly what claiming was for.

The skewed row is where the answer lives, and it improves all the way to 32. **It also does not
reproduce.** A second sweep of the same four settings gave 39.9 / 39.7 / 38.9 / 38.9 -- a 2.5%
spread rather than the 12% the first sweep suggested. The first sweep was the unreliable one; the
only reason to prefer 32 over 8 is a few percent on a shape constructed to be adversarial, and a
body that does nothing at all shows no difference either way (20.2-23.2 across every setting).

So eight stays. What changed is the status of the claim: it is no longer "chosen so the worst case
costs an eighth", with nothing behind it, but a setting measured against the alternatives and found
to be within noise of the best one -- with a recorded reason not to spend a `lock xadd` budget on a
number the noise floor can hide.
