//  parallel.axd — the declaration half of true parallel computation.
//
//  `library "parallel"` means these functions are in parallel.dll / libparallel.so,
//  with the implementation in stdlib/parallel.c. OS threads over **pure data**, so cores.
//
//      function import (return:(parallel));
//
//      int data[1000000];
//      parallelSortInt(#data[0], 1000000, 0);  // 0 = use every core
//      print(parallelSumInt(#data[0], 1000000, 0));
//
//  ── how this splits the work with sync ───────────────────────────────────
//
//  `sync` (pure Axiom) solves **races**: when several `process`es share state, the
//  safe points break compound operations. That is correctness, and one thread needs it too.
//
//  `parallel` (this module) solves **speed**: `process` cannot use several cores,
//  as bytecode has one interpreter thread; these chunk pure work onto OS threads for real.
//
//  The two combine: `process` structures the concurrency (who waits, who produces),
//  and `parallel` pushes heavy computation onto the cores.
//
//  ── why *this module* has no callback form ───────────────────────────────
//
//  The C side cannot receive an Axiom function: `parallel.c` is a shared library reached
//  through the FFI, and the FFI passes integers and pointers, not function values. So each
//  function here hard-codes what it computes (sum, count, sort), and adding an operation
//  means adding a C entry point.
//
//  That limit is the FFI's, not the language's, and it no longer describes the whole story.
//  `parallelFor(lo, hi, body)` is a **VM builtin** -- it takes a `Func<int, int>` and calls
//  it on worker threads, so any body you can write works without new C:
//
//      int64 total = parallelFor(0, 1000000, compute);
//
//  Use it when the operation is not one of the fixed ones below, or when the body needs
//  the language (globals, aggregates, calls). Use this module when the operation *is* one
//  of them: a bare array sum is faster here because the loop stays in C and never crosses
//  into the VM. The two share a contract -- read what nobody writes, write what nobody
//  else writes -- and a thread pool; see `tests/parallel_for_check.ax` for the one that
//  documents the contract and the two races it caught.
//
//  ── parameter conventions ────────────────────────────────────────────────
//
//    * `threads <= 0`  → every core (`os.cpuCount()` of them)
//    * `threads == 1`  → one thread; results must match the parallel version value for value
//    * `threads` above the element count → drops to the element count
//    * thread creation fails → falls back to one thread, **no error** (same result, slower)
//
//  ── no Axiom fallback ────────────────────────────────────────────────────
//
//  These exist to "use every core"; an Axiom version cannot parallelise, so a fallback
//  is pointless — for a single-threaded version use `algorithm` (`sort` / `minIndex` etc.).
//  A missing dll reports `cannot load library 'parallel'`.

module "parallel" version "0.1.0";

library "parallel";

// ─── reductions ───────────────────────────────────────────────────────────
//
// These touch every element once, so the parallel gain is direct: no chunk depends
// on another, results merge by +/compare, so the two versions **must agree value for value**.

//  Sum, returning a 64-bit total (32-bit elements overflow). Empty array returns 0.
function parallelSumInt(ptr const int data, int count, int threads):int64;

//  The maximum itself. Empty array returns 0 — there is no "no maximum", so check length.
function parallelMaxInt(ptr const int data, int count, int threads):int;

//  The minimum itself. Empty array returns 0.
function parallelMinInt(ptr const int data, int count, int threads):int;

//  Count occurrences of `value`.
function parallelCountInt(ptr const int data, int count, int value, int threads):int64;

// ─── sorting ──────────────────────────────────────────────────────────────

//  In-place ascending sort: chunk-wise quicksort, then an ordered merge.
//
//  **The merge is not parallelised**: sorting is O(n log n) versus merging O(n), so
//  sorting dominates. A parallel merge needs several pairwise rounds, each with a
//  sync, doubling the complexity for limited gain.
//
//  Returns the thread count used (1 = fallback); it tells you if parallelism took effect.
function parallelSortInt(ptr int data, int count, int threads):int;

// ─── filling ──────────────────────────────────────────────────────────────

//  Fill `count` elements with `value`. Returns the number filled.
function parallelFillInt(ptr int data, int count, int value):int;
