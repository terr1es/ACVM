//===--- VM.h - ACVM bytecode interpreter -------------------------------===//
#pragma once

#include "acvm/IR/Bytecode.h"
#include "acvm/VM/Jit.h"
#include "acvm/VM/DebugApi.h"

#include <cassert>
#include <atomic>
#include <functional>
#include <cstdint>
#include <memory>
#include <iosfwd>
#include <string>
#include <vector>

namespace acvm {

//===----------------------------------------------------------------------===//
// Dynamic loading
//===----------------------------------------------------------------------===//
//
// Exposed because the debugger is loaded the same way a native library module is,
// and there must be exactly one implementation of "open a .dll on this platform":
// a second copy in the driver would be a second set of #ifdefs to get wrong.

/// Opens a shared library by file name. Returns null on failure.
void* vmOpenLibrary(const std::string& name);
/// Resolves a symbol, or null.
void* vmLookupSymbol(void* handle, const std::string& symbol);
void vmCloseLibrary(void* handle);

/// Handle for the running executable, for looking up symbols in itself.
///
/// A statically linked build has no `io.dll` to open: the standard library is part of the
/// executable and exported from it. Symbol resolution falls back to this handle so that
/// such a build needs no separate code path -- the same `GetProcAddress` finds the same
/// function, one module earlier.
void* vmMainModule();

/// Absolute path of the running executable, or "" when the platform will not say.
///
/// Declared here rather than in a utility header because this is the one file that
/// already includes the platform's loader headers; a second copy elsewhere would be
/// a second set of `#ifdef`s to get wrong. The driver uses it to find the module
/// directory that sits beside an installed `acvm`, so that a copy of the tool outside
/// its build tree still resolves `import` against its own stdlib rather than against
/// whichever tree happened to be present when it was compiled.
std::string vmExecutablePath();

/// The file names a `library "name"` could have on this platform, in the order to try:
/// `name.dll` on Windows, `libname.so` then `name.so` on Linux, `libname.dylib` then
/// `name.dylib` on macOS. A name that already carries one of those extensions comes back
/// unchanged.
///
/// Shared with the driver, which loads `adb` by name for `--adb`. That call site used to
/// spell the names itself -- `adb.dll` twice and `libadb.so` once -- which was wrong on
/// every platform but Windows: the first looked for a `.dll` under a POSIX lib directory,
/// and the second named a file the build does not produce, because the modules set
/// `PREFIX ""` and come out as `adb.so`.
std::vector<std::string> libraryFileNames(const std::string& name);

/// The recursion limit generated code checks on entry. Defined in VM.cpp; set through
/// `VM::setMaxCallDepth`.
///
/// A global because the compiled tier needs its address at code-generation time, and an offset
/// into a non-standard-layout class is a number that is correct until somebody adds a member.
extern std::size_t g_maxCallDepth;

class VM {
public:
    VM(std::ostream& out, std::ostream& err);
    ~VM();
    VM(const VM&) = delete;
    VM& operator=(const VM&) = delete;

    /// Loads the module, runs the global initialiser, then `main` together with
    /// every `process` function. Returns false and fills `error` on a trap.
    bool run(const Module& module, std::string& error);

    void setAssertionsEnabled(bool enabled) { m_assertions = enabled; }

    /// Turns code generation on. `Compare` runs both implementations and traps on any
    /// difference, which is how the lowering is validated.
    void setJitMode(JitMode mode) { m_jit.mode = mode; }
    /// The compilation tier: 1 baseline, 2 aggressive. Set alongside the mode, because a
    /// level without a mode means nothing and a mode without a level would have to default.
    void setJitLevel(int level) { m_jit.level = level; }
    [[nodiscard]] int jitLevel() const { return m_jit.level; }
    [[nodiscard]] JitMode jitMode() const { return m_jit.mode; }
    /// Functions that produced machine code, and functions that were refused.
    [[nodiscard]] std::size_t jitCompiledCount() const { return m_jit.compiledCount(); }
    /// Per-function JIT facts for `--stats-jit`. Empty unless `setJitReport(true)` ran first.
    void setJitReport(bool on, const Module& module) {
        if (on) {
            m_jit.enableReport(module);
        }
    }
    [[nodiscard]] const std::vector<JitCache::FunctionReport>& jitReports() const {
        return m_jit.reports();
    }
    /// Machine-code fingerprints of every function compiled or refused so far, in module
    /// order. Used by `--jit-fingerprint`; independent of `setJitReport`, so asking for
    /// fingerprints does not add entry counters to the code being fingerprinted.
    [[nodiscard]] std::vector<JitCache::Fingerprint> jitFingerprints(
        const Module& module) const {
        return m_jit.fingerprints(module);
    }
    /// Entry count for the function at `functionIndex`, read from the counter compiled into
    /// its entry. Zero when the report was never armed.
    [[nodiscard]] std::uint64_t jitEntryCount(std::size_t functionIndex) const;
    [[nodiscard]] std::size_t jitRefusedCount() const { return m_jit.refusedCount(); }
    /// Compiles every function ahead of the first call; see `JitCache::precompile`.
    ///
    /// A no-op when the JIT is off, which is what makes `--jit-precompile` safe to pass
    /// alongside anything: without a mode there is nothing to precompile and the call
    /// reports zero rather than refusing.
    JitCache::PrecompileReport precompile(const Module& module) {
        //  `prepare` sets this, and `run` calls `prepare` -- but a precompile pass runs
        //  before both, on purpose. Without it `resolveExternal` answers "no module loaded",
        //  every `library` call looks unemittable, and the hand-off analysis refuses a whole
        //  wrapper function whose first instruction happens to be that call. Measured: the
        //  same `hashSetIntAdd` compiled under the lazy policy and was refused here, which
        //  is the sort of difference that makes a precompile pass quietly worse than none.
        //
        //  Set rather than saved and restored: `prepare` assigns it unconditionally to the
        //  same module a moment later, so there is nothing to restore to.
        m_module = &module;
        return m_jit.precompile(module);
    }
    /// Why the most recently refused function was refused. Empty when none was.
    [[nodiscard]] const std::string& jitRefusal() const { return m_jitRefusal; }

    /// Command-line arguments the host passes to the program, i.e. everything
    /// after `--`. Held here rather than read from the process because the
    /// bytecode can also be executed by an embedder with no command line.
    void setProgramArgs(std::vector<std::string> args) { m_programArgs = std::move(args); }

    /// Where to look for shared libraries named by `library "x";`, in order.
    /// The module's own directory comes first so a program and its .dll can
    /// travel together; the toolchain's library directory follows, so anything
    /// built with the compiler is found from any working directory. The
    /// platform loader path is always tried last.
    void setLibrarySearchPath(std::vector<std::string> directories) {
        m_libraryPath = std::move(directories);
    }

    /// Lowers the resident-memory cap. Tests use a tiny one so the trap can be
    /// reached in a few pages instead of allocating the full default.
    void setMemoryLimit(std::uint64_t bytes);

    /// Installs or removes the debugger. Pass nullptr to remove.
    ///
    /// The VM copies the struct, so the caller may let it go after the call --
    /// but the `user` pointer and the function pointers must outlive the run.
    void setDebugHooks(const DebugHooks* hooks);

    /// The info table a debugger reads the program through. Filled in by the VM;
    /// valid between `prepare` and the end of the run.
    [[nodiscard]] const DebugInfo& debugInfo() const { return m_debugInfo; }

    /// Builds the info table for the module currently loaded. Called from
    /// `prepare`, so a debugger can read the program *before* it starts --
    /// attaching after the first instruction would make breakpoint resolution
    /// depend on execution order.
    void refreshDebugInfo();

    /// Instructions retired by the last run(). Useful when optimising a
    /// program: on a dispatch loop the count is close to a linear predictor of
    /// wall-clock time, and unlike timing it is perfectly reproducible.
    [[nodiscard]] std::uint64_t instructionCount() const { return m_instructions; }

    /// Per-opcode retired counts, indexed by OpCode.
    ///
    /// Both this and `instructionCount` are only maintained after
    /// `setProfile(true)` -- see `m_countInstructions`. The comment that used to
    /// stand here said the update was "below the noise floor" because it is one
    /// increment into a 384 byte table that stays in cache. That was wrong, and
    /// measurably so: the increment is a read-modify-write to the VM object plus
    /// an indexed store, on the critical path of every instruction, and the
    /// second counter next to it was another. See the benchmark table in
    /// `docs/performance.md`.
    [[nodiscard]] const std::uint64_t* opcodeHistogram() const { return m_opcodeCounts; }

    /// Turns the retired-instruction counters on. Called by `--stats`, and by the
    /// debugger, which reports a retired count with every step.
    void setProfile(bool on) { m_countInstructions = on; }

    // Address space layout (sparse, page backed).
    //
    //   0x0001'0000  globals
    //   0x0004'0000  string literals
    //   0x1000'0000  stacks of `main` and the declared processes   -- 512 MB, divided evenly
    //   0x3000'0000  worker (parallelFor) stacks                   -- 16 x 16 MB
    //   0x4000'0000  heap
    //   0x8000'0000  arenas of `main` and the declared processes    -- 32 x 16 MB
    //   0xA000'0000  worker arenas
    //   0xB000'0000  scratch stacks for event/`parallelFor` bodies  -- 3 x 16 MB
    //   0xB300'0000  scratch arenas
    //   0xC000'0000  end of the region
    //
    //  The declared-process half is fixed at 512 MB and divided by the number of slots, so a
    //  program that declares no `process` gives `main` the whole half. Before this the gap
    //  between processes and the bound on one process were the same constant, which made
    //  "divide the region" impossible and left two silent overlaps in the layout: process 3
    //  started exactly at `kWorkerStackBase`, and the three scratch stacks sat on workers 9,
    //  10 and 11. `sync_check.ax` declares twenty processes and had been running on top of
    //  the worker region for as long as that test has existed.
    static constexpr std::uint64_t kGlobalBase = 0x0001'0000;
    static constexpr std::uint64_t kStringBase = 0x0004'0000;
    static constexpr std::uint64_t kStackBase = 0x1000'0000;
    /// The span reserved for `main` and every declared `process`, divided evenly between them.
    static constexpr std::uint64_t kDeclaredStackRegion = 0x2000'0000;

    /// Fixed slot size inside the worker and scratch regions.
    static constexpr std::uint64_t kStackStride = 0x0100'0000;

    /// How many `process` declarations fit in `kDeclaredStackRegion` at that slot size.
    ///
    /// 512 MB / 16 MB, less one for `main`. The floor is the old fixed size, deliberately: the
    /// point of dividing the region is to give small programs more, and a program that declares
    /// the maximum must still get what it used to.
    static constexpr std::size_t kMaxDeclaredProcesses = 31;

    /// Stack bytes one process owns, given how many slots share `kDeclaredStackRegion`.
    ///
    /// `slots` is the declarations plus `main`. Rounded **down** to a page: a slot boundary
    /// inside a page would have two processes sharing one page's commit state, and the page
    /// store commits by page.
    [[nodiscard]] static constexpr std::uint64_t stackBytesFor(std::size_t slots) {
        constexpr std::uint64_t kPage = 0x1'0000;
        const std::uint64_t count = slots == 0 ? 1 : slots;
        return (kDeclaredStackRegion / count / kPage) * kPage;
    }

    static constexpr std::uint64_t kHeapBase = 0x4000'0000;
    static constexpr std::uint64_t kArenaBase = 0x8000'0000;
    static constexpr std::uint64_t kArenaStride = 0x0100'0000;

    /// Resolves a function that lives in a shared library (`library "x";` in
    /// the .ax file). The library is loaded on first use and kept for the
    /// lifetime of the VM; symbols are looked up once and cached. Returns null
    /// and fills `error` when the library or symbol cannot be found.
    /// Resolves (and caches) the native symbol for `functionIndex`. Caching
    /// matters: `GetProcAddress` / `dlsym` costs microseconds, which dwarfed the
    /// actual work of a small library call.
    [[nodiscard]] void* resolveExternal(const Function& function, std::size_t functionIndex,
                                        std::string& error);


    /// Recursion limit, as a compiled-in ceiling and a run-time setting.
    ///
    /// Two numbers rather than one because they answer two different questions.
    /// `kMaxCallDepth` is how long the frame array can be, so it is the most a program can ever
    /// ask for; it is compiled in because the array is allocated once and generated code
    /// addresses it by pointer. `maxCallDepth()` is how deep *this* run is allowed to go, which
    /// is what `--max-depth` sets, and it is never above the ceiling.
    ///
    /// The ceiling is high because the limit was never about the frame array -- 24 bytes a frame
    /// is 1.5 MB at 65 536 -- but about the native stack, which the compiled tier also consumes.
    /// That part is handled by the link-time reserve (see CMakeLists.txt) and by
    /// `nativeStackLimit()` below, so this number only has to be a bound on what a caller can
    /// ask for. Was 10 000, which is a quicksort recursion depth * 1000 -- useful for spotting a
    /// runaway recursion, useless for a program that legitimately recurses N deep over its input.
    static constexpr std::size_t kMaxCallDepth = 65'536;

    /// The depth this run allows, set by `setMaxCallDepth`. Defaults to the old fixed 10 000 so
    /// that nothing about a program changes unless somebody asks.
    ///
    /// Not a `static` for the reason the frame array is per-process: two processes in one module
    /// should not disagree about how deep they are allowed to go.
    std::size_t maxCallDepth() const { return m_maxCallDepth; }
    void setMaxCallDepth(std::size_t depth) {
        m_maxCallDepth = std::min<std::size_t>(std::max<std::size_t>(depth, 1), kMaxCallDepth);
        //  The compiled tier reads this one, so the two must not drift. Set here rather than
        //  in two places: the interpreter consults `m_maxCallDepth` and generated code consults
        //  the global, and a program that traps at one depth when interpreted and another when
        //  compiled is exactly the disagreement the differential tests exist to catch.
        g_maxCallDepth = m_maxCallDepth;
    }

    /// The lowest native stack address this thread may touch, with a margin already subtracted,
    /// or 0 when the platform query is unavailable.
    ///
    /// The compiled tier uses about half a kilobyte of native stack per active VM frame -- return
    /// address, six saved registers, the frame's own locals and the outgoing shadow space -- so
    /// 20 000 frames of VM depth is 10 MB of native stack. A program can therefore overflow the
    /// native stack long before `maxCallDepth()` stops it, and it does so as an access violation
    /// with no diagnostic at all rather than as a trap.
    ///
    /// That is what this is for: generated code compares `rsp` against it on entry and traps when
    /// the next frame would cross it. A trap that names the problem is worth more than a limit
    /// that reports the wrong one.
    std::uint64_t nativeStackLimit() const { return m_nativeStackLimit; }

    /// Pages are handed out on first touch, so a program that walks a pointer
    /// across the address space would keep asking for 64 KB blocks until the
    /// machine swaps to death. Cap the total; the interpreter traps once this
    /// is crossed instead of taking the operating system down.
    /// The live page budget. `-mxm` sets it; tests lower it so a trap is a few pages away
    /// instead of 256 MB away.
    [[nodiscard]] std::uint64_t maxMemoryBytes() const { return m_maxMemoryBytes; }

    /// The default page budget, when the command line does not set one.
    static constexpr std::uint64_t kDefaultMemoryBytes = 256ull * 1024 * 1024;

    /// The most stack one process may have, whatever its slot allows.
    ///
    /// Half the *current* page budget, not half the default one. A stack bound at the full
    /// budget would be unreachable -- the memory cap would fire first and the report would name
    /// memory rather than recursion -- and a bound far below it would refuse a recursion the
    /// machine could have run. Half lets both limits fire, and each then describes a different
    /// mistake.
    ///
    /// Derived from `maxMemoryBytes()` rather than fixed because `-mxm` can lower the budget,
    /// and a stack bound above the budget is the bug this pairing exists to avoid: the program
    /// would hit the page cap while recursing and be told it allocated too much.
    [[nodiscard]] std::uint64_t maxStackBytes() const { return m_maxStackBytes; }

    [[nodiscard]] bool memoryExhausted() const;

    /// True when the address space was reserved from the operating system, so a VM address
    /// is a host address plus `memoryBase()`. False means the paged fallback is in use and
    /// no raw pointer exists for VM memory.
    ///
    /// Exposed because generated code needs the base, and because a test should assert
    /// which mode it got rather than silently measuring the fallback.
    [[nodiscard]] bool memoryIsContiguous() const;

    /// Host address of VM address 0. Valid only when `memoryIsContiguous()`.
    [[nodiscard]] const std::uint8_t* memoryBase() const;

    /// One byte per 64 KB page, indexed by page number: non-zero means committed. Valid
    /// only when `memoryIsContiguous()`.
    [[nodiscard]] const std::uint8_t* memoryCommitMap() const;

    /// Number of entries in the commit map; a page index at or past this is out of range.
    [[nodiscard]] std::uint64_t memoryCommitMapSize() const;

    /// Bridge for generated code: the entire surface the JIT is allowed to use. It is
    /// public because `Process` is a private nested type -- living here is what lets
    /// these three functions name it without making the whole process state public.
    ///
    /// Each one mirrors an interpreter path exactly. If they ever disagree, the
    /// differential test reports it as a difference in program output, which is the
    /// point of having it.
    struct JitBridge {
        // ── the process layout, as generated code addresses it ──
        //
        // A compiled call builds its callee's frame itself: advance `stackTop`, zero the
        // frame, push a `Frame`, call, pop. Doing that through a helper was one C++ call plus
        // a second call back into generated code -- about 42 ns, against 5 for the call
        // itself, on a boundary a hash set crosses twice per operation.
        //
        // These are the offsets that makes possible. `frames` is deliberately first in
        // `Process` and `FrameStackView` is two plain fields, which is what fixes these
        // numbers; the static assertions in VM.cpp hold them there.
        static constexpr std::size_t kFramesSlotsOffset = 0;
        static constexpr std::size_t kFramesCountOffset = 8;
        /// `sizeof(Frame)`: function pointer, resume ip, frame base.
        static constexpr std::size_t kFrameStride = 24;
        /// Offset of `Process::stackTop`. Not a constant expression -- `Process` is not
        /// standard-layout -- so it is read once, from `stackTopOffset()`.
        [[nodiscard]] static std::size_t stackTopOffset();

        /// Offset of `Process::frames`, for the same reason. Expected to be 0; the inline
        /// call sequence is only emitted when it is.
        [[nodiscard]] static std::size_t framesOffset();

        /// Offset of `VM::m_maxCallDepth`, read once because `VM` is not standard-layout
        /// either. The inline call sequence compares the frame count against it, which has to
        /// be a load rather than an immediate: `--max-depth` changes it per run.
        [[nodiscard]] static std::size_t maxCallDepthOffset();


        /// "Work out the pointer mask from the callee" -- passed by a call site that cannot
        /// name its target at compile time.
        ///
        /// A mask is one bit per argument, set when that argument has to be retagged as a
        /// pointer. A direct call site reads the bits off the callee's parameters, which it
        /// knows; an indirect one knows only the signature, and the signature may be satisfied
        /// by any function with it. So it passes this and the bridge reads the parameters it
        /// has in hand. Bit 31 is free for the purpose because the mask describes at most eight
        /// arguments.
        static constexpr std::uint32_t kDeriveMask = 0x8000'0000u;

        /// Offset of `Process::stackBase`. The inline call sequence needs it to compute
        /// `stackLimit(stackBase)`, the bound the frame it is about to build must fit inside.
        [[nodiscard]] static std::size_t stackBaseOffset();

        /// Offset of `Process::stackCommitted`, the "everything below this is committed" hint.
        [[nodiscard]] static std::size_t stackCommittedOffset();

        /// Offset of `Process::stackLimit`. The inline call sequence used to compute the bound
        /// as `stackBase + kStackBytes`, which is one extra `add` and, since the region is now
        /// divided between the declared processes, cannot be an immediate at all.
        [[nodiscard]] static std::size_t stackLimitOffset();

        /// Offset of `Process::nativeStackFloor`. Read by every compiled prologue that can
        /// call, once per entry, and 0 means "no check".
        [[nodiscard]] static std::size_t nativeStackFloorOffset();

        /// Host pointer for `frameBase`, committing the page if this frame is the first
        /// thing to touch it. Null when the address is not usable.
        ///
        /// The inline call sequence zeroes the frame and copies arguments straight into it,
        /// which needs a host address rather than a VM one -- and needs the page to exist,
        /// because a write to reserved-but-uncommitted memory faults the process rather than
        /// trapping the interpreter. That is the whole reason this helper exists.
        static void* frameHost(VM& vm, std::uint64_t frameBase, std::uint64_t frameSize);

        /// A compiled `print` / `eprint` / `log`.
        ///
        /// These three are the only builtins whose argument type is recorded in the bytecode
        /// (`inst.b` carries a memType index, or -1 for a string), which is what makes the
        /// value's tag reconstructible here. Every other builtin keeps the hand-off: the
        /// interpreter pops `Value`s that carry their own tags, and a native slot holds eight
        /// bytes with no tag at all.
        ///
        /// Runs one builtin on behalf of compiled code.
        ///
        /// `args` points at `argc` eight-byte slots in the caller's frame, in the order the
        /// source pushed them; `out`, when the builtin produces a value, is where it goes --
        /// the same slot as `args[0]`, so the expression stack shrinks by `pops` and grows by
        /// one. Whether a builtin pushes is decided at compile time and not reported here.
        ///
        /// The tag matters and cannot be inferred from the slot. A compiled slot is eight
        /// bytes with no tag, and `readString` accepts only `Addr` and `Ptr`; an address
        /// tagged as an integer reads as the empty string. So the builtin decides how each
        /// argument is retagged, which is why this is a switch and not a cast.
        static bool runBuiltin(VM& vm, void* process, int builtin, int operandType,
                              const std::int64_t* args, int argc, std::int64_t* out,
                              std::string* error);

        /// Compares two string descriptors by address: -1, 0 or 1, and whether they are equal.
        ///
        /// The addresses are those of the 16 byte `{ptr, len}` descriptors, which is what
        /// `STR_CMP` and `STR_EQ` have on their stack. A compiled function cannot compare
        /// strings itself -- the bytes live in VM memory and the comparison has to read two
        /// descriptors and then the data they point at -- so both go through here.
        ///
        /// Lowering these removed a hand-off. `STR_EQ` is the first instruction of the value
        /// comparison inside `if (a && b)` for strings, and the hand-off could not end the
        /// compiled prefix at a valid restart point because the enclosing `&&` had a jump
        /// crossing it -- the interpreter resumed at a conditional jump with an empty stack.
        static int compareStringsAt(VM& vm, std::uint64_t leftAddress,
                                    std::uint64_t rightAddress);

        /// Concatenates two operands the way `CONCAT` does, and returns the descriptor.
        ///
        /// `leftCode` / `rightCode` are the instruction's `b` and `a`: -1 (left: 0) for a
        /// string, otherwise a memType index describing how to render the value. Both
        /// operands arrive as raw eight-byte slots, so the code is the only thing that says
        /// whether a slot is an integer, a double's bits, or a descriptor address -- which
        /// is why this cannot be folded into a tag test at the call site.
        ///
        /// Returns 0 when the arena is exhausted; `error` is left alone in that case because
        /// the caller raises the same allocation-failed trap the interpreter raises.
        static std::uint64_t concatStrings(VM& vm, void* process, std::int64_t lhs,
                                           std::int64_t rhs, int leftCode, int rightCode);

        /// One arithmetic instruction, computed by the interpreter's own `computeBinary`.
        ///
        /// The JIT emits `add`, `mul` and the comparisons inline; `pow` is a loop whose
        /// overflow checks and three trap kinds would be a second implementation of a rule
        /// that only has to be written once. Everything this reaches is exact by
        /// construction, because it *is* the interpreter path.
        ///
        /// Returns false on trap, with `*error` set to a message naming the kind.
        static bool binaryOp(VM& vm, int opcode, int typeIndex, std::int64_t lhs,
                             std::int64_t rhs, std::int64_t* out, std::string* error);

        /// Byte equality of two ranges, for `MEM_EQ` on aggregates.
        static bool equalBytesAt(VM& vm, std::uint64_t lhs, std::uint64_t rhs,
                                 std::uint64_t size);

        static bool loadSlot(VM& vm, std::uint64_t address, int typeIndex,
                             std::int64_t& out);
        static bool storeSlot(VM& vm, std::uint64_t address, int typeIndex,
                              std::int64_t value);
        static bool loadThroughPointer(VM& vm, std::uint64_t address, int typeIndex,
                                       std::int64_t& out);
        static bool storeThroughPointer(VM& vm, std::uint64_t address, int typeIndex,
                                        std::int64_t value);
        /// Ends a compiled function's frame from the general exit, pushing the result
        /// onto the interpreter's stack for a caller that is interpreting.
        ///
        /// `kind` says how the eight bytes are tagged: 0 integer, 1 pointer, 2 double.
        /// A double has to arrive tagged as one -- `Value::fromInt` on the bit pattern
        /// makes `asFloat()` convert a number that was never a number, so a compiled
        /// method returning 4.0 left its interpreted caller holding 4.616e18.
        static void returnToCaller(void* process, bool hasResult, std::int64_t result,
                                   int kind);
        static bool readRaw64(VM& vm, std::uint64_t address, std::int64_t& out);
        static bool constantString(VM& vm, int index, std::int64_t& out);
        static void zeroThroughPointer(VM& vm, std::uint64_t address, std::uint64_t size);
        static void copyThroughPointers(VM& vm, std::uint64_t destination,
                                        std::uint64_t source, std::uint64_t size);
        static int pinFramePages(VM& vm, std::uint64_t frameBase, std::uint64_t frameSize,
                                 void** out, int maxPages);
        /// A CALL whose arguments arrive in the caller's native slots instead of on the value
        /// stack. See `jitbridge::callFromSlots` for what it replaces and what it measured.
        /// `aggregateDestination` is the caller's address for a struct result, or zero.
        ///
        /// A function returning an aggregate receives it as a hidden first parameter: the
        /// caller allocates the space and passes its address, which the callee both writes
        /// through and returns. That address has to be in the callee's frame at offset 0
        /// before the body runs, and only this side knows where the frame starts.
        static bool callFromSlots(VM& vm, void* process, int functionIndex, int argc,
                                  const std::int64_t* args, std::uint32_t pointerMask,
                                  std::int64_t* out, std::string* error,
                                  std::uint64_t aggregateDestination);
        static bool callFunction(VM& vm, void* process, int functionIndex, int argc,
                                 std::string* error);
        static bool popResult(void* process, std::int64_t* out, bool isPtr = false);
        static bool pushValue(void* process, std::int64_t value, bool isPtr = false);
        /// Runs the event phase of a safe point. Returns 0 to continue, 1 to yield
        /// (let the scheduler run another process), 2 when an event handler trapped --
        /// in which case `*error` is set and the compiled function must return a trap.
        ///
        /// Events are evaluated here rather than only at a yield: the interpreter runs
        /// them at every safe point, and a compiled function that skipped them because
        /// it had nothing to switch to would fire an event fewer times than the same
        /// program interpreted. Only the *yield* needs the expression stack empty, which
        /// is why the caller decides what to do with 1 and this always does the work.
        static int safePoint(VM& vm, void* process, std::uint64_t nextIp,
                             std::string* error);
        /// Leaves `ip` for the interpreter to resume at, and returns. Used when the
        /// compiled body reaches an instruction only the interpreter can execute: the
        /// frame and its slots stay exactly as they are, so the interpreter continues
        /// the same function from that instruction with nothing left to hand over.
        static void bailToInterpreter(void* process, std::uint64_t ip);
        static bool consumeBudget(VM& vm, std::uint64_t amount);
    };

private:
    struct Frame {
        const Function* function = nullptr;
        std::size_t ip = 0;
        std::uint64_t base = 0;

        /// The only way a frame is created. Three sites used to assemble one by hand.
        [[nodiscard]] static Frame of(const Function* callee, std::uint64_t frameBase) {
            Frame frame;
            frame.function = callee;
            frame.base = frameBase;
            return frame;
        }
    };

    /// The call stack, in a layout generated code can address.
    ///
    /// Two fields at fixed offsets from the start of `Process`, and nothing else: generated
    /// code pushes and pops frames inline, which means it has to know where the array is and
    /// how long it is without asking. Putting them in their own standard-layout struct at
    /// offset 0 is what makes the offsets 0 and 8 rather than something that depends on the
    /// rest of `Process`.
    ///
    /// **Not a `std::vector`.** A vector reallocates, and a reallocation would move the array
    /// out from under a `Frame*` the interpreter is holding across a compiled call. The
    /// capacity is `kMaxCallDepth` from the start -- 10 000 frames of 24 bytes is 240 KB per
    /// process, paid once.
    struct FrameStackView {
        Frame* slots = nullptr;
        std::size_t count = 0;

        // The interface the rest of the VM already used, so that replacing the vector did not
        // mean touching thirty call sites. `reserve` is the only one that does not translate:
        // the array is allocated at full depth up front, which is the point.
        [[nodiscard]] std::size_t size() const { return count; }
        [[nodiscard]] bool empty() const { return count == 0; }
        Frame& back() { return slots[count - 1]; }
        const Frame& back() const { return slots[count - 1]; }
        Frame& front() { return slots[0]; }
        const Frame& front() const { return slots[0]; }
        Frame& operator[](std::size_t index) { return slots[index]; }
        const Frame& operator[](std::size_t index) const { return slots[index]; }
        void pop_back() { --count; }
        void push_back(const Frame& frame) {
            // Every caller checks `size() >= kMaxCallDepth` first, and the array is that long;
            // an assertion here is the backstop for a future caller that does not.
            assert(count < kMaxCallDepth && "frame stack overflow");
            slots[count++] = frame;
        }
        void clear() { count = 0; }
    };

    struct Process {
        /// Offset 0, so generated code can address it: see `jitbridge::kFramesOffset`.
        FrameStackView frames;
        /// Owns the array `frames.slots` points at. After `frames` so the view's offsets stay
        /// fixed whatever this is.
        std::unique_ptr<Frame[]> frameStorage;
        std::vector<Value> stack;
        std::uint64_t stackTop = 0;
        std::uint64_t stackBase = 0;
        /// One past the highest address `stackTop` may reach, for **this** process.
        ///
        /// A field rather than `stackBase + kStackBytes`, because the size differs by kind:
        /// declared processes divide a 512 MB region between them, while workers and the three
        /// scratch processes take a fixed 16 MB. Generated code reads this where it used to add
        /// an immediate, which is one instruction shorter and the reason the check can follow
        /// the layout at all.
        std::uint64_t stackLimit = 0;
        /// The bottom of the native stack this process's frames grow on, or 0 when the platform
        /// query failed and no check should be made.
        ///
        /// Per process, not per VM, and for the same reason `frameFloor` is: a worker thread's
        /// native stack is a different stack from the one the program started on. `std::thread`
        /// on Windows inherits the executable's `--stack` reserve, so in this build the two
        /// happen to be the same size -- but not the same stack, and not the same base. A shared
        /// value made every compiled call in a `parallelFor` body read as an overflow.
        ///
        /// Kept here rather than thread-local so generated code can reach it as
        /// `[process + k]`. A thread-local cannot: it lives in the thread's own block, and
        /// getting there needs a call, which is what the prologue cannot afford -- the call
        /// pushes a return address and breaks the 16-byte alignment the prologue established,
        /// so the first C++ helper it reached died on an aligned move.
        std::uint64_t nativeStackFloor = 0;
        /// One past the highest stack page known to be committed, or `stackBase` when none is.
        ///
        /// A hint for generated code, not a fact the interpreter depends on: everything below it
        /// is definitely committed, and anything at or above it may or may not be. The JIT's
        /// inline call compares `frameBase + frameSize` against it, which is one branch in place
        /// of a 64 KB straddle test and a commit-map lookup -- the two together were twenty
        /// instructions of the sixty-three a call costs.
        ///
        /// Stale values are harmless (the slow path re-commits and raises it, and `get` is
        /// idempotent), so the interpreter never has to maintain it.
        std::uint64_t stackCommitted = 0;
        std::uint64_t arenaBase = 0;
        std::uint64_t arenaOffset = 0;
        std::vector<std::uint64_t> arenaMarks;
        /// How many frames this process must still have when the interpreter returns to its
        /// caller. Raised by `callFromSlots` while it runs an interpreted callee, so the
        /// interpreter stops the moment that frame returns instead of running on into the
        /// compiled caller's bytecode.
        ///
        /// Per process rather than per VM: two worker threads can each be inside a
        /// `callFromSlots` at the same time, and a shared floor makes one of them stop at the
        /// other's depth. It is a property of one call stack, which is what a process is.
        std::size_t frameFloor = 0;
        bool finished = false;
        bool isMain = false;
        /// Set once a compiled entry point has been tried for this process.
        ///
        /// A compiled function cannot be resumed in the middle -- it owns its own
        /// return -- so a process that yields out of one continues interpreted from
        /// then on. Without this flag the next quantum would re-enter the compiled
        /// entry from the top and re-run everything the process had already done.
        bool jitEntrySpent = false;
    };

    enum class Step { Continue, SafePoint, Finished, Trap };

    // -- memory -----------------------------------------------------------
    bool readBytes(std::uint64_t addr, void* dst, std::size_t len) const;
    bool writeBytes(std::uint64_t addr, const void* src, std::size_t len);
    bool zeroBytes(std::uint64_t addr, std::size_t len);

    /// A direct pointer to a 4-byte slot, or nullptr when the general path is required.
    ///
    /// The scalar path a hot opcode takes is `loadScalar → memType (bounds check) → readBytes
    /// (page lookup, memcpy, mask, sign-extend) → Value (32 bytes)`, and the store side is the
    /// mirror image. That is 27–30 cycles to add one to a loop counter, measured; a plain
    /// `int32` in a resident page needs an add and a store.
    ///
    /// Null means "do not take the shortcut": the page has never been written (it reads as
    /// zeros rather than existing), or the slot straddles a page boundary. Both are rare and
    /// both fall back to the general path, so the shortcut is an optimisation and never the
    /// definition of the behaviour.
    ///
    /// Deliberately narrow — 4 bytes, signed integer, resident page. A caller must have already
    /// checked that its operand is that shape; this only answers "may I write here directly".
    [[nodiscard]] std::int32_t* residentInt32(std::uint64_t addr);
    [[nodiscard]] const std::int32_t* residentInt32(std::uint64_t addr) const;

    /// The last page `residentInt32` resolved, and a way to make it forget.
    ///
    /// A frame is one allocation of at most a few hundred bytes, so every local access in a
    /// function hits the same 64 KB page. `PageStore::get` was a modulo, an index compare and
    /// a load for each of them; one compare against the page index gets the same answer.
    ///
    /// The cache has to be dropped whenever the page table can change -- a new page allocated,
    /// memory reset, or a different frame -- so `forgetCachedPage()` is called from the
    /// interpreter's frame snapshot rather than being woven into the accessor.
    /// The last frame whose pages the JIT pinned, so a recursive call at the same depth does
    /// not resolve them again.
    ///
    /// A frame's pages are a function of (base, size) and nothing else: pages are allocated on
    /// first touch and never moved or freed. Recursion re-enters the same depth with the same
    /// base immediately after returning from it, so one entry is enough -- `fib` allocates its
    /// frame, calls, unwinds, and calls again at the same address.
    struct PinnedPages {
        std::uint64_t base = ~std::uint64_t{0};
        std::uint64_t size = ~std::uint64_t{0};
        int count = 0;
        void* pages[8] = {};
    };
    /// The pages of the frame a prologue last pinned out, per thread.
    ///
    /// Thread-local because a parallel region enters a function on several threads at once and
    /// each has its own frame: a shared entry keyed by `frameBase` would miss every time at
    /// best, and at worst hand one worker the pages of another's frame.
    static thread_local PinnedPages m_pinned;

    /// One page of the address space, per thread. See `residentInt32`.
    ///
    /// This is the interpreter's hot-path cache: `int` local loads and stores ask it whether
    /// the address sits in a committed page and use the pointer directly. Shared, two threads
    /// stepping their own processes overwrite each other's entry, and one dereferences the
    /// other's page believing it is its own -- a wrong answer that lands wherever the two
    /// chunks interleave, which is exactly what it produced under parallelism before this.
    ///
    /// Tagged by the store rather than only by page index: a thread can host more than one VM
    /// (the test runner does), and two address spaces share page numbers.
    struct PageCache {
        const void* store = nullptr;
        std::uint64_t index = ~std::uint64_t{0};
        std::int32_t* page = nullptr;
    };
    static thread_local PageCache m_cachedPage;
    void forgetCachedPage() const {
        m_cachedPage.index = ~std::uint64_t{0};
        m_cachedPage.store = nullptr;
        m_cachedPage.page = nullptr;
    }
    /// Copies within VM memory, memmove-style, without an intermediate buffer.
    bool copyBytes(std::uint64_t dst, std::uint64_t src, std::size_t len);
    /// Compares two ranges of VM memory without copying either out.
    bool equalBytes(std::uint64_t lhs, std::uint64_t rhs, std::size_t len) const;
    [[nodiscard]] bool loadScalar(std::uint64_t addr, int typeIndex, Value& out) const;
    bool storeScalar(std::uint64_t addr, int typeIndex, const Value& value);
    [[nodiscard]] const MemType& memType(int index) const;

    std::uint64_t heapAlloc(std::uint64_t size, bool zeroed);
    void heapFree(std::uint64_t addr);
    std::uint64_t arenaAlloc(Process& process, std::uint64_t size, std::uint64_t align);

    // -- strings ----------------------------------------------------------
    [[nodiscard]] std::string readString(Value value) const;

    /// Lexicographic comparison of two strings, negative / zero / positive.
    ///
    /// `readString` copies the content into a `std::string`, so comparing with it
    /// allocates twice per comparison -- every `s == t` in a loop paid for two heap
    /// allocations plus two memcpys. Sorting 20 000 strings took 79 ms that way,
    /// almost all of it in those allocations.
    ///
    /// This walks the bytes in chunks instead: no allocation, one `readBytes` per
    /// chunk, and the chunk size is picked to cover a whole short string in a single
    /// call. Ordering is by unsigned byte value, which is what `std::string` gives
    /// and what sorts UTF-8 correctly.
    [[nodiscard]] int compareStrings(Value lhs, Value rhs) const;

    /// True when the two strings have identical contents. Same reasoning as above;
    /// exists separately so the common predicate does not have to interpret a
    /// three-way result.
    [[nodiscard]] bool equalStrings(Value lhs, Value rhs) const;
    std::uint64_t makeStringInArena(Process& process, const std::string& text);
    std::uint64_t makeStringOnHeap(const std::string& text);

    /// Renders both operands of a `CONCAT` and allocates the joined string.
    ///
    /// The one implementation, shared by the interpreter's `CONCAT` case and the JIT
    /// bridge: `leftCode` is the instruction's `b` (0 means a string, otherwise memType
    /// index + 1) and `rightCode` its `a` (-1 means a string). Returns 0 when the arena
    /// is exhausted.
    std::uint64_t concatValues(Process& process, const Value& lhs, const Value& rhs,
                               int leftCode, int rightCode);

    // -- execution --------------------------------------------------------
    /// Result of trying to call into a shared library.
    enum class ExternalOutcome {
        Called,        ///< the native call ran; its result is on the stack
        Unavailable,   ///< the library or symbol is missing; the stack is untouched
        Failed,        ///< a real error; a trap has been raised
    };

    /// Marshals the arguments on the stack, performs one native call, and pushes
    /// the result. `argc` is the Axiom argument count from the CALL instruction.
    ///
    /// Returns Unavailable *without consuming the arguments* when the library
    /// cannot be resolved, so the caller can fall back to the Axiom body of the
    /// same function (the .ax half of a library module).
    template <typename FailFn>
    ExternalOutcome callExternal(Process& process, const Function& function,
                                 std::size_t functionIndex, std::size_t argc,
                                 std::string& error, FailFn&& fail);
    bool prepare(const Module& module, std::string& error);
    bool startProcess(Process& process, const Function* entry, std::uint64_t stackBase,
                      std::uint64_t stackBytes, std::uint64_t arenaBase);
    /// Everything `startProcess` does except pushing the entry frame: the frame array, the
    /// emptied value stack, the stack base and bound, and the arena base. A worker starts here
    /// because the call it is about to make pushes its own frame.
    ///
    /// `stackBytes` is the slot this process owns, which is not a constant: declared processes
    /// share `kDeclaredStackRegion` between them.
    void resetProcess(Process& process, std::uint64_t stackBase, std::uint64_t stackBytes,
                      std::uint64_t arenaBase);

public:
    /// Where a worker's stack and arena live: above the declared-process stacks, so the two can
    /// never collide however many processes a module declares. `kMaxWorkers` slots of
    /// `kStackStride` each, which is why the declared half stops at `0x3000'0000`.
    static constexpr std::uint64_t kWorkerStackBase = 0x3000'0000;
    static constexpr std::uint64_t kWorkerArenaBase = 0xA000'0000;

    /// The three throws-away processes: `parallelFor`'s body, an event condition, and an event
    /// handler. They need their own stack because they run while the process that triggered them
    /// is suspended mid-frame.
    ///
    /// These used to be spelled `kStackBase + 0x0D/0E/0F00'0000`, which is worker slots 9, 10
    /// and 11 -- so a program that hit an event inside a parallel region had two live frames on
    /// one address range. Both are 16 MB slots, and three fit above the worker arenas.
    static constexpr std::uint64_t kScratchStackBase = 0xB000'0000;
    static constexpr std::uint64_t kScratchArenaBase = 0xB300'0000;
    static constexpr std::size_t kScratchSlots = 3;

    /// More threads than this has never helped a loop this shape, and each one costs 16 MB of
    /// address space plus a process-sized frame array.
    static constexpr std::size_t kMaxWorkers = 16;

    /// The threads a parallel region runs on, kept alive between regions.
    ///
    /// `stdlib/parallel.c` measured this and paid for the lesson: creating a thread on Windows
    /// costs 50-100 us, so twelve of them are close to a millisecond before any arithmetic
    /// happens, and its first version was slower than serial because of it. The same arithmetic
    /// applies here -- a parallel region over a small range would spend more time starting
    /// workers than working -- so the workers persist and a region only dispatches to them.
    ///
    /// Deliberately not shared with `stdlib/parallel.c`: that pool's jobs are a fixed set of C
    /// functions, because a C module has no way to call back into the VM. This one exists
    /// precisely to call back.
    class WorkerPool {
    public:
        WorkerPool() = default;
        ~WorkerPool();
        WorkerPool(const WorkerPool&) = delete;
        WorkerPool& operator=(const WorkerPool&) = delete;

        /// Runs `job(i)` on `workers` threads (indices `[0, workers)`) and returns when every
        /// one of them has finished. Must not be called from inside a job.
        void run(std::size_t workers, const std::function<void(std::size_t)>& job);

    private:
        void start(std::size_t count);
        struct State;
        std::unique_ptr<State> m_state;
    };

    /// Runs `body(i)` for every `i` in `[lo, hi)` on worker threads and returns the sum of the
    /// results. Sets `error` and returns what was completed when a worker traps.
    ///
    /// Each worker owns a `Process` -- its own stack and its own arena -- so workers cannot
    /// write each other's locals or allocations. What they *can* share is globals, which is the
    /// caller's contract: read what does not change, write what no other index writes.
    ///
    /// `caller` is the process that reached the builtin. A nested region -- a body that itself
    /// calls `parallelFor` -- runs its items serially on that process rather than allocating new
    /// workers, because a worker's stack and arena are addressed by *slot index*: a nested call
    /// that allocated `slots[0]` again would `resetProcess` over the very frame it is running
    /// in. Measured before the fix: a body calling `parallelFor(0, 4, id)` returned 5194 from one
    /// tier and 5095 from another for a region that always sums to 5541.
    std::int64_t runParallelFor(std::int64_t lo, std::int64_t hi, int bodyIndex,
                                Process& caller, std::string& error);

    /// Created on the first parallel region, destroyed with the VM.
    std::unique_ptr<WorkerPool> m_pool;

    Step step(Process& process, std::string& error);

    /// Pushes a frame for `callee` from the `argc` values on top of the value stack, trimming
    /// them off afterwards, and returns the frame base.
    ///
    /// Shared by `CALL` and `TAIL_CALL`, which differ in one thing only: a tail call pops the
    /// current frame first, so the callee's frame lands at the depth the caller's was. Doing
    /// the frame setup twice would be two places to get the aggregate-return convention or the
    /// parameter widths wrong, and the second copy would be the one that rots.
    ///
    /// Why `pushCalleeFrame` could not build a frame. Every one of these is a program the
    /// compiler accepts, so each has a message rather than an assertion.
    enum class PushOutcome {
        Ok,
        /// The value stack holds fewer values than the call passes. Bytecode this compiler
        /// produced cannot do it; a hand-built module could.
        ArgumentUnderflow,
        /// The frame would run past `stackLimit`. A deep recursion with large frames -- an
        /// `int8 pad[8000]` local, say -- reaches this long before `maxCallDepth()`, because
        /// the limit counts frames and this counts bytes.
        StackExhausted,
    };
    PushOutcome pushCalleeFrame(Process& process, const Function& callee, std::size_t argc,
                                std::uint64_t& frameBase);
    bool runQuantum(Process& process, std::string& error);
    bool runFunctionToCompletion(int functionIndex, std::string& error);
    bool evaluateEvents(Process& current, std::string& error);

    bool executeBuiltin(Process& process, const Instruction& inst, std::string& error, Step& step);


    bool trap(std::string& error, TrapKind kind, const std::string& detail);

    const Module* m_module = nullptr;

    /// True when a `SafePoint` has somewhere to go.
    ///
    /// A safe point exists for three reasons: the scheduler may have another process to run,
    /// an `event` condition may have become true, or a debugger may want to look at the
    /// program. When none of those is the case the instruction has no observer, and
    /// returning to the scheduler costs a full teardown and restart of the interpreter --
    /// snapshot the frame, write `ip` back, unwind to `runQuantum`, evaluate events that do
    /// not exist, and come back in.
    ///
    /// Measured on a call-heavy benchmark, where a `SafePoint` is emitted before every
    /// `Call`: 13.2 s against CPython's 2.3 s. The same benchmark's loop body, which has no
    /// `SafePoint` in it, was already within 12%. The whole difference was this exit.
    ///
    /// Deliberately computed rather than cached in a flag: the three answers change at
    /// different moments (a process is spawned, a debugger attaches, a JIT frame floor is
    /// raised) and a flag that was not updated at one of them is a bug that shows up as a
    /// missing event rather than as a crash. These are a handful of loads from one cache
    /// line, against a hundred cycles of leaving and re-entering.
    [[nodiscard]] bool safePointsMatter() const {
        return m_debugAttached || m_floorDepth.load(std::memory_order_relaxed) != 0 ||
               m_processes.size() > 1 ||
               (m_module != nullptr && !m_module->events.empty());
    }


    /// Resolves a debug local table entry; null when either index is out of range.
    static const LocalInfo* debugLocalAt(const VM& vm, std::int32_t functionIndex,
                                         std::int32_t localIndex);

    /// Debugger attachment. `m_debugHooks` is null unless someone installed one,
    /// and the step loop tests that pointer once per instruction.
    DebugHooks m_debugHooks{};
    bool m_debugAttached = false;
    bool m_debugAborted = false;
    DebugInfo m_debugInfo{};
    /// Set while the VM formats text for a callback, so the returned `const char*`
    /// stays alive until the next callback. A single buffer is enough because the
    /// debugger consumes each string before asking for the next.
    std::string m_debugScratch;
    /// The process whose instruction is about to run. Set around the debugger
    /// hook so the frame and local callbacks can reach the live frame stack.
    Process* m_debugProcess = nullptr;

    std::ostream& m_out;
    std::ostream& m_err;

    struct PageStore;
    PageStore* m_memory = nullptr;
    std::vector<std::uint64_t> m_stringAddresses;
    /// `argv` for the running program. Owned here rather than read from the
    /// process because the bytecode may be executed by an embedder that has no
    /// command line at all.
    std::vector<std::string> m_programArgs;

    struct HeapBlock {
        std::uint64_t addr = 0;
        std::uint64_t size = 0;
        bool free = false;
    };
    std::vector<HeapBlock> m_heapBlocks;
    std::uint64_t m_heapTop = kHeapBase;

    std::vector<Process> m_processes;
    Process m_scratch;
    /// Staging buffer for native helpers: the VM copies a range in, the C
    /// function works on contiguous memory, the result is copied back.
    std::vector<std::uint8_t> m_nativeBuffer;

    /// Shared library handles, keyed by Module::externalLibraries index, plus
    /// the resolved symbol for each external function. Both are opaque pointers
    /// so the header stays free of platform loader types.
    std::vector<std::string> m_libraryPath;
    std::vector<void*> m_libraryHandles;
    /// Resolved symbol per function index. Was declared and resized but never
    /// read or written; the lookup was redone on every call instead.
    std::vector<void*> m_externalSymbols;
    /// 1 when the entry above holds a resolved symbol.
    std::vector<char> m_externalResolved;

    /// Compiled code, per module. Kept here rather than in the module so the cache
    /// dies with the VM, which is the lifetime the executable blocks need.
    JitCache m_jit;
    /// Reason the last function refused to compile, for `--jit=compare` diagnostics.
    std::string m_jitRefusal;

    std::vector<bool> m_eventWasTrue;
    bool m_insideEvent = false;
    bool m_assertions = true;
    std::uint64_t m_budget = 0;
    /// `step()` returns as soon as the frame stack drops below this depth. Zero normally,
    /// which nothing can fall below; raised by the JIT while it runs an interpreted callee,
    /// so that the run stops when *that* frame returns instead of carrying on into the
    /// caller's bytecode -- which is compiled, so interpreting it would execute it twice.
    /// How many `callFromSlots` sub-runs are active across all processes. The step loop only
    /// needs to know whether any is, to decide whether safe points have a listener.
    std::atomic<std::uint32_t> m_floorDepth{0};
    std::uint64_t m_instructions = 0;
    std::uint64_t m_opcodeCounts[64] = {};

    /// Whether the two counters above are maintained.
    ///
    /// They exist for `--stats` and for the debugger's retired-instruction count, and both
    /// are optional -- yet maintaining them unconditionally costs a load, an add and a store
    /// to two members per instruction, plus an indexed access for the histogram. On a loop
    /// body of eleven instructions that was measurable, and the work is pure overhead unless
    /// someone asked for the numbers.
    ///
    /// Set once before the program runs, so the test is a predictable branch on a value that
    /// does not change during a run.
    bool m_countInstructions = false;

    /// How deep this run may recurse. See `maxCallDepth()`.
    std::size_t m_maxCallDepth = 10'000;
    /// The page budget, and the stack bound derived from it. Both live on the VM rather than at
    /// namespace scope because `-mxm` is a per-run setting and two VMs in one process must not
    /// disagree about how much memory they have.
    std::uint64_t m_maxMemoryBytes = kDefaultMemoryBytes;
    std::uint64_t m_maxStackBytes = kDefaultMemoryBytes / 2;
    /// Lowest native stack address generated code may use, with a margin subtracted. Zero means
    /// the query failed and no check is made. See `nativeStackLimit()`.
    ///
    /// Only the thread that started the run. Generated prologues do not read this -- they read
    /// `Process::nativeStackFloor`, which each thread installs for itself -- because a fresh
    /// worker's stack sits below this address and every compiled call in its body would look
    /// like an overflow if it did.
    std::uint64_t m_nativeStackLimit = 0;
};

} // namespace acvm
