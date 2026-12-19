//===--- Jit.h - compiling bytecode to machine code ----------------------===//
#pragma once

#include "acvm/IR/Bytecode.h"
#include "acvm/JIT/ExecutableMemory.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace acvm {

class VM;

/// What the VM should do with compiled code.
/// Differential validation is not a mode here. The same program is run twice -- once
/// with the JIT off, once with it on -- and the two outputs are compared byte for byte,
/// which is the mechanism the optimizer's own O0-vs-O3 check already uses. Comparing
/// inside the VM would only cover the call sites it could rewind; running the program
/// twice covers everything, including state that leaks between calls.
enum class JitMode {
    Off,   ///< never compile; the interpreter is the only implementation
    On,    ///< compile a function when it qualifies, and run the result
};

/// True when this host can execute the code the lowering emits.
///
/// The backend targets x86-64 and nothing checks the CPU at run time -- there is no
/// CPUID probe, because a 64 bit x86 CPU missing the handful of instructions the
/// lowering uses does not exist. Everywhere else the *encoder* would still produce
/// bytes happily (it is portable C++), the block would be allocated executable, and the
/// process would immediately run something that is not its own program. The guard
/// therefore has to sit in front of `compileFunction`, not in the assembler.
///
/// Refusing to compile is what keeps the interpreter the whole implementation on those
/// hosts. The CLI turns an explicit `--jit` there into an error rather than a silent
/// fallback, because asking for the JIT and silently getting the interpreter reads as
/// "the JIT made no difference".
/// A second constraint sits on top of the architecture, and it is the one that is easy to
/// miss: the generated code uses the **Microsoft x64** convention -- arguments in
/// RCX, RDX, R8, R9, 32 bytes of shadow space reserved by every caller, and a return value
/// in RAX. System V, which is what Linux and macOS x86-64 use, passes arguments in RDI,
/// RSI, RDX, RCX, R8, R9 and reserves no shadow space.
///
/// So an x86-64 Linux or macOS host is *not* a target, even though the encoder would
/// produce bytes for it. Those bytes would call the VM's C++ entry points with the
/// arguments in registers the callee never reads, and the callee would return whatever
/// happened to be in RAX. That is worse than a refusal: the first differential test to
/// run found it, but only because `func_check_jitdiff` compares output.
///
/// `kTargetIsX64` was the old name and it was the reason this went unnoticed -- the check
/// answered a narrower question than the code required.
#if (defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)) && defined(_WIN32)
inline constexpr bool kJitSupported = true;
#else
inline constexpr bool kJitSupported = false;
#endif

/// The calling convention shared by the VM and generated code.
///
/// Four arguments, all in registers on the x64 ABI, and one boolean result: `false` means
/// a trap was raised and `*error` is set. The frame is already established by the caller
/// -- generated code takes over after `Call` has pushed a Frame, and returns with that
/// frame popped, exactly as the interpreter's `Ret` would. Generated code therefore owns
/// its own return, which keeps the interpreter out of the function body entirely.
///
/// `frameBase` is passed by value rather than re-read from the frame: it is invariant for
/// the whole function, and reading it would need another helper call.
/// `process` is opaque here on purpose: `VM::Process` is a private nested type and the
/// code generator has no business reading it. Everything it needs from the process goes
/// through the bridge helpers below.
/// Returns 0 for a trap, 1 for a normal finish, 2 for "yielded at a safe point". An int
/// rather than a bool because the third outcome exists and has to survive a nested call.
/// What the caller worked out about the frame before entering it.
///
/// Both fields are facts the callee would otherwise have to re-derive: the frame base it is
/// about to use, and -- when the frame fits inside one page, which is every frame that is not
/// a large local array -- the page that base lives in, already created.
///
/// The callee still verifies the base. A setup worked out for one frame must never be applied
/// to another, and the check is one compare.
struct CallSetup {
    std::uint64_t frameBase = 0;
    /// Null means "this frame spans more than one page, resolve them yourself".
    void* firstPage = nullptr;
    /// Where the compiled callee should write its result.
    ///
    /// Null means "leave it on the interpreter's value stack, as a return always has".
    /// Non-null is the compiled-caller case: the caller has a native slot for the value, so
    /// pushing a 32-byte `Value` onto the stack for the caller to pop again is work that only
    /// exists to satisfy the interpreter's calling convention.
    ///
    /// **When this is honoured the callee does not pop its own frame.** The caller does, which
    /// is the only place that can tell a normal return from a bail.
    std::int64_t* resultSlot = nullptr;
};

using JitFunction = std::int64_t (*)(VM* vm, void* process, std::uint64_t frameBase,
                                     std::string* error, const CallSetup* setup);

/// What generated code needs to know about the address space in order to dereference a
/// run-time address itself.
///
/// `base` is the value that turns a VM address into a host address: `host = base + vmAddr`.
/// `commitMap` has one byte per 64 KB page, non-zero when that page is committed -- so a
/// pointer into memory that was never written can be sent to the helper instead of faulting
/// the process, which is what makes an inline dereference safe rather than merely fast.
///
/// Both are stable for the VM's lifetime: the reservation is never moved and the map is sized
/// once. That is what lets generated code hold them in its frame for a whole function body.
///
/// Null when the address space was not reserved, in which case every access keeps going
/// through the bridge and the JIT is exactly as fast as it was.
struct MemoryView {
    const std::uint8_t* base = nullptr;
    const std::uint8_t* commitMap = nullptr;
    std::uint64_t commitMapSize = 0;

    [[nodiscard]] bool inlineLoads() const {
        return base != nullptr && commitMap != nullptr && commitMapSize > 0;
    }
};

class JitCache;

/// The stable, run-time-readable record of what a function compiled to.
///
/// A call site that cannot name its target at compile time -- recursion, and mutual recursion
/// after it -- names this instead and reads it at run time. Two words rather than one because
/// the answers are different questions: `entry` is where the code is, `tailReady` is whether
/// jumping to it with the current frame unwound is sound.
///
/// `tailReady` is false for a body that can hand control back to the interpreter. A tail jump
/// into one would be unsound in a way that is hard to see: the jump unwinds this frame, so the
/// bailing body would return into a stack that no longer has the frame it is returning from.
///
/// `entry` deliberately stays the first word: the self-recursion path reads it at offset 0 and
/// that path predates this struct.
struct EntrySlot {
    JitFunction entry = nullptr;
    std::uint64_t tailReady = 0;
};

/// What a caller needs to know about a callee to emit the call itself.
struct CompiledTarget {
    JitFunction entry = nullptr;
    /// Whether the callee can hand control back to the interpreter mid-body. If it can, the
    /// caller cannot simply pop the frame after the call: `callFromSlots` would have to run
    /// the interpreter to completion first. A target that cannot is the case worth inlining.
    bool hasBail = false;
};

/// What the compile-cost policy needs to know about a module's call graph.
///
/// Built once, on the first compile. See `worthCompiling` in Jit.cpp for the rules and why
/// they are conservative.

/// Per-module cache of compiled functions.
///
/// One entry per function index, and `failed` is sticky: a function that could not be
/// compiled is not retried, because the reason (an unsupported opcode) does not change.
/// The blocks are owned here, so a function's code lives exactly as long as the cache,
/// which is as long as the VM that uses it.
class JitCache {
public:
    /// Returns the native entry for `functionIndex`, compiling it on first use. Returns
    /// null when the function cannot be compiled, in which case `whyNot` says why on the
    /// first refusal and is left alone afterwards.
    ///
    /// `countInvocation` is false for a precompile pass. The counter behind it answers
    /// "how many times did the program call this", which is the question `--stats-jit` is
    /// read for, and building a function ahead of time is not one of those times.
    JitFunction entryFor(const Module& module, std::size_t functionIndex,
                         std::string& whyNot, bool countInvocation = true);

    /// The compiled entry for `functionIndex`, compiling it if needed, plus the facts a call
    /// site needs. Returns a null `entry` when it cannot be compiled.
    ///
    /// Re-entrant on purpose: compiling `A` asks for `B`, which asks for `A`. The `compiling`
    /// flag turns that cycle into a null answer, so the inner call site keeps the interpreter
    /// path while the outer compilation finishes.
    [[nodiscard]] CompiledTarget targetFor(const Module& module, std::size_t functionIndex,
                                          std::string& whyNot);

    /// Address of the stable slot holding `functionIndex`'s entry, for code that has to read
    /// the entry at run time rather than name it at compile time.
    ///
    /// A recursive call needs this: the entry it must call is produced by the very compilation
    /// that is emitting the call. `std::deque` is what makes the address durable -- a vector
    /// may move its elements when it grows, and a compiled `mov` immediate cannot follow.
    EntrySlot* slotFor(std::size_t functionIndex) {
        if (functionIndex >= m_slots.size()) {
            m_slots.resize(functionIndex + 1);
        }
        return &m_slots[functionIndex];
    }

    [[nodiscard]] std::size_t compiledCount() const { return m_compiled; }
    [[nodiscard]] std::size_t refusedCount() const { return m_refused; }

    /// What a precompile pass did. Reported so the cost is a number rather than a claim:
    /// compilation is 34 us a function, and whether that belongs at start-up is a decision
    /// the program's author makes, not one to be taken on faith.
    struct PrecompileReport {
        /// Functions in the module, which is how many were considered.
        std::size_t considered = 0;
        /// Functions this pass itself turned into machine code. Lower than `considered`
        /// because compiling one function compiles what it calls, and because a function
        /// that cannot be compiled is counted in `refused`.
        std::size_t compiled = 0;
        std::size_t refused = 0;
        /// True when the walk met a `CALL_INDIRECT`, which means the call graph it followed
        /// is incomplete and some function that will run was left unbuilt. Not a failure --
        /// those compile at their first call, exactly as before -- but the caller should say
        /// so, because "no stalls" is then a claim the pass cannot make.
        bool indirect = false;
        /// Wall time for the pass, so "moved the stall to start-up" has a size.
        double milliseconds = 0.0;
    };

    /// Compiles every function reachable from the entry point, ahead of the first call.
    ///
    /// The lazy policy builds a function the first time it is asked for, which is right for
    /// the common case: unreachable functions are never built, and the cost is paid at the
    /// call that needs it. That policy has one thing it cannot do -- move the cost to a
    /// moment the program's author chooses -- and this is that, for the programs where a
    /// stall in the wrong place matters more than start-up time.
    ///
    /// **Reachable, not all.** The first version walked the whole function table and was
    /// actively harmful: `b_hashmap` compiled 91 functions where the lazy policy compiles 5,
    /// and ran twice as slow, because 86 bodies of never-called `stdlib` code were sitting in
    /// the instruction cache in front of the five that run. A precompile pass has to build
    /// what the program will use, and "what it will use" has an exact answer up to indirect
    /// calls: the call graph from the entry point.
    ///
    /// That is not the static policy this file removed. That one predicted *how often* a
    /// function would run, which needs a model of the program's data. This one asks whether a
    /// path exists, which is a fact about the call graph -- and the one way it can be wrong is
    /// visible in the bytecode, so `indirect` in the report says so instead of guessing.
    ///
    /// A function left out is not broken: the lazy path still builds it at its first call.
    /// The pass is an optimisation of *when*, never of *whether*.
    PrecompileReport precompile(const Module& module);

    /// What happened to one function, for `--stats-jit`.
    ///
    /// Recorded only when the report is asked for, because the alternative -- always counting
    /// -- puts a counter in the call path to answer a question that is asked once. A JIT that
    /// costs anything at run time to measure itself is a JIT that is slower than the one that
    /// was measured.
    struct FunctionReport {
        /// Index into `Module::functions`, which is what the entry counter is keyed by.
        std::size_t functionIndex = 0;
        std::string name;
        /// Bytecode instructions in the body.
        std::size_t instructions = 0;
        /// Instructions that produced machine code. Below `instructions` when the body was
        /// compiled up to a hand-off point and the rest left to the interpreter.
        std::size_t lowered = 0;
        /// Where the hand-off is, or `npos` when the whole body was compiled.
        std::size_t bailIp = std::string::npos;
        /// How many times the compiled entry was called. The number the prologue argument
        /// turns on: a body entered once does not care what its prologue costs.
        std::uint64_t calls = 0;
        /// True when the function was refused, in which case every call ran interpreted.
        bool refused = false;
        std::string reason;
    };

    /// One row of the `--jit-fingerprint` report: the machine code a function produced,
    /// reduced to a size and a hash with absolute addresses normalised out. A refactor of
    /// the lowering is behaviour-preserving when every row stays identical.
    struct Fingerprint {
        std::size_t functionIndex = 0;
        std::string name;
        bool refused = false;
        std::size_t codeSize = 0;
        std::uint64_t hash = 0;
    };

    /// Every function that was compiled or refused so far, in module order. Functions
    /// never requested are absent; `--jit-precompile` before the run makes the set the
    /// whole reachable graph instead of whatever the run happened to call.
    [[nodiscard]] std::vector<Fingerprint> fingerprints(const Module& module) const;

    /// Enables per-function recording. Called before the first compile, from the driver, only
    /// when `--stats-jit` was given.
    ///
    /// Allocates the entry counters, whose addresses are baked into compiled code as
    /// immediates -- so they are allocated once, at full size, and never moved. A `vector`
    /// that grew would invalidate every immediate already emitted.
    void enableReport(const Module& module) {
        m_reporting = true;
        if (!m_counters) {
            m_counters = std::make_unique<std::uint64_t[]>(module.functions.size());
            m_counterCount = module.functions.size();
        }
    }
    /// Stable address of the entry counter for `functionIndex`, or null when not reporting.
    /// Compiled code increments this itself, which is why it is a raw slot rather than a
    /// field in a structure that could move.
    [[nodiscard]] std::uint64_t* counterSlot(std::size_t functionIndex) const {
        if (!m_counters || functionIndex >= m_counterCount) {
            return nullptr;
        }
        return &m_counters[functionIndex];
    }
    [[nodiscard]] bool reporting() const { return m_reporting; }
    /// The per-function records, in the order the functions were first reached.
    [[nodiscard]] const std::vector<FunctionReport>& reports() const { return m_reports; }
    /// The record for `functionIndex`, created on first use. Null unless `reporting()`.
    FunctionReport* reportFor(std::size_t functionIndex, const Module& module);
    /// Bumps the call count for `functionIndex`. A no-op unless reporting, which is what keeps
    /// the counter out of the call path when nobody asked for the report.
    void noteCall(std::size_t functionIndex) {
        if (!m_reporting || functionIndex >= m_reportIndex.size()) {
            return;
        }
        const std::size_t at = m_reportIndex[functionIndex];
        if (at != std::string::npos) {
            m_reports[at].calls += 1;
        }
    }

    JitMode mode = JitMode::Off;
    /// Compilation tier, consulted by the passes that only level 2
    /// runs. 1 unless the driver says otherwise; 0 never reaches here, because a level of 0
    /// leaves the mode Off.
    int level = 1;
    /// Set by the VM before the first compile; see `MemoryView`.
    MemoryView memory;

    /// Set by the VM before the first compile. Only used to resolve a `library` call's
    /// symbol at compile time, so the call can be emitted rather than handed over.
    VM* m_vm = nullptr;

private:
    struct Entry {
        JitFunction code = nullptr;
        bool refused = false;
        /// True while this function's own lowering is running.
        ///
        /// A call site now resolves its target at compile time, so compiling `A` can start
        /// compiling `B`, which can ask for `A` again. Without this flag a mutually recursive
        /// pair would recurse until the stack ran out; with it the inner request gets null
        /// and that call site keeps the interpreter path, which is correct either way.
        bool compiling = false;
        /// Set by the compilation: whether the body can hand control to the interpreter.
        bool hasBail = false;
        /// Instruction index of the hand-off, and how many instructions produced code.
        /// Recorded unconditionally -- two integers, written once per function -- because
        /// `--stats-jit` is what turns "the hand-off is somewhere in the middle" into a
        /// number that can be argued with.
        std::size_t bailIp = std::string::npos;
        std::size_t lowered = 0;
        /// Machine-code size and address-normalised fingerprint; see `Fingerprint`.
        std::size_t codeSize = 0;
        std::uint64_t fingerprint = 0;
    };
    std::vector<Entry> m_entries;
    std::deque<EntrySlot> m_slots;
    std::vector<std::unique_ptr<jit::ExecutableBlock>> m_blocks;
    std::size_t m_compiled = 0;
    std::size_t m_refused = 0;
    bool m_reporting = false;
    /// Entry counters, at stable addresses. Null unless reporting.
    std::unique_ptr<std::uint64_t[]> m_counters;
    std::size_t m_counterCount = 0;
    std::vector<FunctionReport> m_reports;
    /// Index into `m_reports` per function, or `npos`.
    std::vector<std::size_t> m_reportIndex;
};

/// Where a compiled body stops lowering, for `--stats-jit`.
struct JitLayout {
    /// Instruction index of the hand-off, or `npos` when the whole body was compiled.
    std::size_t bailIp = std::string::npos;
    /// How many instructions produced machine code.
    std::size_t lowered = 0;
    /// Final machine-code size and address-normalised fingerprint; zero when the body
    /// was refused or never finalised. See `jit::codeFingerprint`.
    std::size_t codeSize = 0;
    std::uint64_t fingerprint = 0;
};

/// Lowers one function to machine code. Returns null and fills `whyNot` when the function
/// uses anything this level does not implement -- the caller then leaves it interpreted.
///
/// All or nothing per function is deliberate: a half-compiled function would need every
/// register value to be flushed back to memory at the point of the unsupported
/// instruction and re-read afterwards, which is where a JIT stops being simple and starts
/// producing wrong answers at the edges.
/// `vm` is used for one thing: resolving a `library` call's native symbol so the call can
/// be emitted directly instead of handed to the interpreter. Null disables that, which is
/// what a caller with no VM to resolve through gets.
std::unique_ptr<jit::ExecutableBlock> compileFunction(const Module& module,
                                                     const Function& function,
                                                     const MemoryView& memory,
                                                     VM* vm,
                                                     JitCache* cache,
                                                     bool* hasBail,
                                                     std::string& whyNot,
                                                     JitLayout* layout = nullptr);

namespace jitbridge {

/// Generated code's entire view of the interpreter. Three helpers, deliberately: every
/// one of them is a place where a semantic mistake would be silent, so the surface is
/// kept small enough to review in one sitting.
///
/// Slot loads and stores go through the VM's `loadScalar` / `storeScalar` rather than
/// addressing the page table directly. That is slower than it needs to be and is the
/// first thing to replace, but it guarantees the compiled path applies the same width,
/// sign extension and range rules as the interpreted one -- which is the property the
/// differential test exists to check.
bool loadSlot(VM& vm, std::uint64_t address, int typeIndex, std::int64_t& out);
bool storeSlot(VM& vm, std::uint64_t address, int typeIndex, std::int64_t value);

/// Read and write through an address the program computed. Separate from the slot
/// helpers because these carry the null check the interpreter's LOAD and STORE perform:
/// a slot address is always valid by construction, a program's pointer is not.
bool loadThroughPointer(VM& vm, std::uint64_t address, int typeIndex,
                        std::int64_t& out);
bool storeThroughPointer(VM& vm, std::uint64_t address, int typeIndex,
                         std::int64_t value);

/// Pops the frame and pushes the result, exactly as the interpreter's `Ret` does.
/// `resultIsPtr` matters: a string and a pointer share the same 64 bit payload but not the
/// same tag, and printing a string that arrived as an integer prints nothing. The tag is
/// known at compile time from the function's return type, so it is carried here rather than
/// guessed.
void returnToCaller(void* process, bool hasResult, std::int64_t result,
                    bool resultIsPtr = false);

/// Host pointers for every memory page `[frameBase, frameBase + frameSize)` touches.
///
/// Pages are never reclaimed or moved once allocated, which is what makes this sound: a
/// compiled function can hold these for its whole lifetime. Returns the count written, or
/// 0 if the frame needs more than `maxPages` (or a page could not be created).
/// Reads eight raw bytes with no type interpretation. Needed for the rare frame slot that
/// straddles a page boundary and holds a pointer: the slot's type index describes what the
/// pointer points at, not the pointer itself, so passing it to `loadSlot` would interpret
/// the address as data.
bool readRaw64(VM& vm, std::uint64_t address, std::int64_t& out);

/// Address of the `{ptr,len}` descriptor for string literal number `index`.
///
/// A literal is not copied or allocated per execution: `VM::prepare` lays every one of
/// them out once and the address is stable for the life of the process. Returning that
/// address is therefore a lookup, and the tag is a pointer -- the same tag the
/// interpreter's `CONST_STR` pushes. A function containing a string literal used to be
/// refused outright, which is what kept most real programs out of the JIT entirely.
bool constantString(VM& vm, int index, std::int64_t& out);

/// Zeroes `size` bytes at a VM address. The null check is the caller's, because generated
/// code has to branch to its own trap exit rather than learn about failure through a
/// return value -- and because MEM_ZERO only traps when there is something to write.
void zeroThroughPointer(VM& vm, std::uint64_t address, std::uint64_t size);

/// Copies `size` bytes from one VM address to another. `MEM_COPY` is how a value type
/// larger than a register moves -- a string is a 16 byte `{ptr,len}` descriptor, so
/// `string s = "x";` is CONST_STR followed by a 16 byte copy into the local's slot.
void copyThroughPointers(VM& vm, std::uint64_t destination, std::uint64_t source,
                         std::uint64_t size);

int pinFramePages(VM& vm, std::uint64_t frameBase, std::uint64_t frameSize,
                  void** out, int maxPages);



/// Performs a CALL from compiled code, reading the arguments out of the caller's native
/// slots instead of pushing them onto the interpreter's value stack first.
///
/// `args` points at `argc` slots of 8 bytes, in the order the callee declares them, and
/// `pointerMask` carries a bit per argument: set means the slot holds an address rather than
/// an integer, which the callee's frame needs to know because it stores a tagged `Value`.
///
/// The result is written to `out` when the callee returns one. That is the same slot the
/// first argument came from -- the caller's expression stack shrinks by `argc` and grows by
/// one, and this way that slot is already in the right place.
///
/// This replaces three round trips per call (`pushValue` for each argument, then
/// `callFunction`, then `popResult`). Those three were measurable: at 53.1M calls, removing
/// the heap allocation inside `callFunction` alone took compiled `fib` from 4.81 s to 2.80 s.
bool callFromSlots(VM& vm, void* process, int functionIndex, int argc,
                   const std::int64_t* args, std::uint32_t pointerMask, std::int64_t* out,
                   std::string* error, std::uint64_t aggregateDestination);


/// A safe point from compiled code. Records where the interpreter should resume and says
/// whether the scheduler has to run now.
///
/// A safe point is where the interpreter hands control back so other processes can run.
/// With one process there is nothing to hand control to, so the compiled path continues --
/// which is why a single-process program never pays for this. With more than one it yields
/// exactly where the interpreter would.
int safePoint(VM& vm, void* process, std::uint64_t nextIp, std::string* error);
void bailToInterpreter(void* process, std::uint64_t ip);

/// Charges `amount` instructions against the runaway-loop budget and reports whether it is
/// exhausted. Called from compiled loop back edges, so an infinite loop still stops with a
/// diagnosable trap rather than hanging.
bool consumeBudget(VM& vm, std::uint64_t amount);

/// Rewrites the memory-cap trap text in place, for `-mxm`.
///
/// The text lives in a fixed buffer because generated code bakes its address; this only changes
/// the contents. Called from `VM::setMemoryLimit`, which is before any code is generated, so a
/// compiled trap always reads the budget the run was started with.
void setMemoryBudgetMessage(std::uint64_t budgetBytes);

/// Names why a memory helper failed, when the helper has nowhere to put the reason.
/// Called from the compiled call sites where `storeThroughPointer` / `loadThroughPointer`
/// returned false. Without it those branches fail with an empty message.
void nameMemoryFailure(VM& vm, std::string* error);

} // namespace jitbridge

} // namespace acvm
