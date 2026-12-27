//===--- Jit.cpp - lowering bytecode to x86-64 ---------------------------===//
//
// The JIT compiles a whole function or refuses it. Refusal is a normal outcome: the
// interpreter keeps running it and the program behaves identically either way. That
// all-or-nothing rule is what keeps this pass reviewable -- a half-compiled function would
// have to flush every live register back to memory at the unsupported instruction and
// reload afterwards, which is where a JIT stops being simple and starts producing wrong
// answers at the edges.
//
// Generated shape:
//
//   push  rbx, rbp, r12..r15     everything the ABI says is ours to save
//   sub   rsp, kFrameBytes
//   mov   rbx, rcx               VM*
//   mov   r14, rdx               Process*
//   mov   r12, r8                frame base, invariant for the call
//   mov   r13, r9                std::string* receiving a trap message
//   mov   r15, r8 & 0xFFFF       the frame's offset within its page
//
//   ... body; page hosts in the page table, values in 8 byte slots ...
//
//   add   rsp, kFrameBytes
//   pop   r15..rbx
//   ret
//
// Two decisions explain most of the code below.
//
// **Slot access does not call the interpreter.** The first version routed every local
// variable read through the VM's own `loadScalar`, which made the compiled path apply
// exactly the interpreter's width and sign rules -- good for reaching correctness, bad for
// speed, because that call re-derives the memory type, the access width and the sign
// extension on every access, none of which changes within a function. The type is known at
// compile time, so the width and the extension are emitted as instructions, and the page's
// host pointer is pinned once at entry. Pages are never reclaimed or moved, which is what
// makes holding that pointer for the function's lifetime sound.
//
// **Every access keeps a guard.** A frame slot can straddle a page boundary depending on
// where `stackTop` happened to be, which is not known at compile time. The fast path
// assumes it does not; a compare sends the rare straddling access to the helper call. That
// guard is the price of not being able to assume frames are page-relative, and they are
// not: a frame base is whatever the previous frame ended at.

#include "acvm/VM/Jit.h"

#include "acvm/JIT/X64Assembler.h"
#include "acvm/Sema/Builtin.h"
#include "acvm/VM/VM.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace acvm {

namespace jitbridge {

bool callFromSlots(VM& vm, void* process, int functionIndex, int argc,
                   const std::int64_t* args, std::uint32_t pointerMask, std::int64_t* out,
                   std::string* error, std::uint64_t aggregateDestination) {
    return VM::JitBridge::callFromSlots(vm, process, functionIndex, argc, args, pointerMask,
                                       out, error, aggregateDestination);
}

bool runBuiltin(VM& vm, void* process, int builtin, int operandType,
                const std::int64_t* args, int argc, std::int64_t* out, std::string* error) {
    return VM::JitBridge::runBuiltin(vm, process, builtin, operandType, args, argc, out, error);
}

int compareStringsAt(VM& vm, std::uint64_t leftAddress, std::uint64_t rightAddress) {
    return VM::JitBridge::compareStringsAt(vm, leftAddress, rightAddress);
}

std::uint64_t concatStrings(VM& vm, void* process, std::int64_t lhs, std::int64_t rhs,
                            int leftCode, int rightCode) {
    return VM::JitBridge::concatStrings(vm, process, lhs, rhs, leftCode, rightCode);
}

bool binaryOp(VM& vm, int opcode, int typeIndex, std::int64_t lhs, std::int64_t rhs,
              std::int64_t* out, std::string* error) {
    return VM::JitBridge::binaryOp(vm, opcode, typeIndex, lhs, rhs, out, error);
}

bool equalBytesAt(VM& vm, std::uint64_t lhs, std::uint64_t rhs, std::uint64_t size) {
    return VM::JitBridge::equalBytesAt(vm, lhs, rhs, size);
}

bool loadSlot(VM& vm, std::uint64_t address, int typeIndex, std::int64_t& out) {
    return VM::JitBridge::loadSlot(vm, address, typeIndex, out);
}

bool storeSlot(VM& vm, std::uint64_t address, int typeIndex, std::int64_t value) {
    return VM::JitBridge::storeSlot(vm, address, typeIndex, value);
}

bool loadThroughPointer(VM& vm, std::uint64_t address, int typeIndex,
                        std::int64_t& out) {
    return VM::JitBridge::loadThroughPointer(vm, address, typeIndex, out);
}

bool storeThroughPointer(VM& vm, std::uint64_t address, int typeIndex,
                         std::int64_t value) {
    return VM::JitBridge::storeThroughPointer(vm, address, typeIndex, value);
}

/// The address the generated code calls. A free function rather than the member
/// itself so that `reinterpret_cast` has one candidate to resolve: `JitBridge::
/// returnToCaller` is an overload set once the wrapper shares its name.
void pushReturnValue(void* process, bool hasResult, std::int64_t result, int kind) {
    VM::JitBridge::returnToCaller(process, hasResult, result, kind);
}

bool readRaw64(VM& vm, std::uint64_t address, std::int64_t& out) {
    return VM::JitBridge::readRaw64(vm, address, out);
}

int pinFramePages(VM& vm, std::uint64_t frameBase, std::uint64_t frameSize,
                  void** out, int maxPages) {
    return VM::JitBridge::pinFramePages(vm, frameBase, frameSize, out, maxPages);
}

bool constantString(VM& vm, int index, std::int64_t& out) {
    return VM::JitBridge::constantString(vm, index, out);
}

void zeroThroughPointer(VM& vm, std::uint64_t address, std::uint64_t size) {
    VM::JitBridge::zeroThroughPointer(vm, address, size);
}

void copyThroughPointers(VM& vm, std::uint64_t destination, std::uint64_t source,
                         std::uint64_t size) {
    VM::JitBridge::copyThroughPointers(vm, destination, source, size);
}



int safePoint(VM& vm, void* process, std::uint64_t nextIp, std::string* error) {
    return VM::JitBridge::safePoint(vm, process, nextIp, error);
}

void bailToInterpreter(void* process, std::uint64_t ip) {
    VM::JitBridge::bailToInterpreter(process, ip);
}

bool consumeBudget(VM& vm, std::uint64_t amount) {
    return VM::JitBridge::consumeBudget(vm, amount);
}


void setTrapMessage(std::string* error, const char* message) {
    if (error != nullptr) {
        *error = message;
    }
}

/// `call depth exceeded N frames in 'name' (unbounded recursion?)` -- the interpreter's exact
/// sentence, built here because it has to carry three things a static string cannot.
///
/// A static string was the previous shape and it said only `call depth exceeded (unbounded
/// recursion?)`. The intent recorded above that constant was "same wording as the
/// interpreter's", and the wording had drifted: the interpreter names the limit and the
/// function, which are the two facts a reader needs to tell a runaway recursion from a
/// setting that is merely too low. Nothing caught it, because no differential test compared a
/// *failing* program -- see `tests/compare_jit.cmake`, which compares stderr but had no case
/// with a non-zero exit.
///
/// The limit arrives in a register rather than being baked in: it is a run-time setting
/// (`--max-depth`), and baking it would make the message lie after the first change.
void raiseDepthTrap(const Function* function, std::string* error, std::int64_t limit) {
    if (error == nullptr) {
        return;
    }
    std::string message = "allocation failed: call depth exceeded ";
    message += std::to_string(limit);
    message += " frames in '";
    message += function->name;
    message += "' (unbounded recursion?)";
    *error = std::move(message);
}

/// `allocation failed: stack exhausted in 'name': N KB is the whole stack and this frame needs
/// M bytes`, matching the interpreter's sentence for the same condition.
///
/// The frame size is passed in rather than read from `function->frameSize`, because a tail
/// call reuses the frame with the *callee's* size and that callee is not necessarily the
/// function this block belongs to. The stack size is passed for the same reason the bound is a
/// field: it is the *process's* slot, which depends on how many `process` declarations the
/// module has.
void raiseStackTrap(const Function* function, std::string* error, std::int64_t frameBytes,
                    std::int64_t stackBytes) {
    if (error == nullptr) {
        return;
    }
    std::string message = "allocation failed: stack exhausted in '";
    message += function->name;
    message += "': ";
    message += std::to_string(stackBytes / 1024);
    message += " KB is the whole stack and this frame needs ";
    message += std::to_string(frameBytes);
    message += " bytes";
    *error = std::move(message);
}

/// Raises the trap an explicit `TRAP` instruction names, with the message the interpreter
/// would produce for the same instruction.
///
/// The interpreter formats `trapKindName(kind) + ": in '<function>'"` when the instruction
/// runs, and the differential tests compare trap messages, so a compiled trap has to produce
/// the same text. Building it here rather than at compile time means the code generator needs
/// no string storage of its own: the `Function` it points at is part of the module, which
/// outlives every call.
void raiseTrap(const Function* function, std::string* error, int kind) {
    std::string message = trapKindName(static_cast<TrapKind>(kind));
    message += ": in '";
    message += function->name;
    message += "'";
    if (error != nullptr) {
        *error = std::move(message);
    }
}

/// Rewrites the memory-cap trap text in place, for `-mxm`.
///
/// The text lives in a fixed buffer because generated code bakes its address; this only changes
/// the contents. Called from `VM::setMemoryLimit`, which runs before any code is generated, so a
/// compiled trap always reads the budget the run started with.
///
/// A fixed buffer rather than a `std::string`, and that is load-bearing: reallocating a
/// `std::string` invalidates `c_str()` and leaves every compiled function pointing at freed
/// memory -- a bug that would only appear once somebody used `-mxm`, which is exactly the kind of
/// latent hazard worth designing out. The interpreter renders the same number from
/// `maxMemoryBytes()`, so the two cannot disagree.
char kMemoryMessageBuffer[192] =
    "allocation failed: the program touched more than 256 MB of memory "
    "(runaway pointer or unbounded allocation)";

void setMemoryBudgetMessage(std::uint64_t budgetBytes) {
    const std::uint64_t megabytes = budgetBytes / (1024 * 1024);
    std::snprintf(kMemoryMessageBuffer, sizeof kMemoryMessageBuffer,
                  "allocation failed: the program touched more than %llu MB of memory "
                  "(runaway pointer or unbounded allocation)",
                  static_cast<unsigned long long>(megabytes));
}

/// Names why a memory helper failed, when the helper itself has nowhere to put the reason.
///
/// `storeThroughPointer` and `loadThroughPointer` return `bool` and take no error pointer -- the
/// four argument registers are already spent on the address, the type index and the out slot.
/// So the call site asks this instead, and the branch that used to be silent now says something.
///
/// This is not cosmetic. Before it, a compiled program that wrote through a pointer past the
/// page budget failed with **no message at all**: `PageStore::get` substitutes a scratch page
/// once the cap is hit, so the write landed in that page and the run continued. Measured with
/// `-mxm 1M` and a loop writing 400 pages: the interpreter trapped and said so, `--jit` printed
/// nothing and exited 0. The budget was unenforceable from compiled code, which is why `-mxm`
/// could not have been honest without this.
void nameMemoryFailure(VM& vm, std::string* error) {
    if (error == nullptr || !error->empty()) {
        return;
    }
    if (vm.memoryExhausted()) {
        *error = kMemoryMessageBuffer;
        return;
    }
    //  Not the budget, so it is an address the program computed and cannot legally read or
    //  write. The prefix is built from `trapKindName` rather than typed, so the two tiers agree
    //  on the part a reader matches on; the interpreter's detail names the operation, which
    //  this branch does not know.
    *error = std::string(trapKindName(TrapKind::InvalidPointer)) +
             ": a computed address is not readable or writable";
}

} // namespace jitbridge

namespace {

using jit::Cond;
using jit::mem;
using jit::memIndex;
using jit::Reg;
using jit::Width;
using jit::Xmm;
using jit::X64Assembler;
/// `Process` is private to the VM, so the layout constants generated code needs live on the
/// bridge; naming it once keeps the call lowering readable.
using Bridge = VM::JitBridge;

constexpr std::size_t kMaxValueSlots = 48;
constexpr std::size_t kMaxPinnedPages = 8;
constexpr std::size_t kSlotBytes = 8;
constexpr std::size_t kShadowSpace = 32;
constexpr std::size_t kPageTableOffset = kShadowSpace;

/// The native entry for a `library` call, when the whole call can be emitted instead of
/// handed to the interpreter -- or null when it cannot.
///
/// This is the difference between a native call that costs a register move and one that
/// costs an interpreter round trip: pushing every argument onto the value stack as a
/// `Value`, dispatching, popping the result back. Measured at about 52 ns against 5, and a
/// hash set makes two calls per operation.
///
/// Conditions, each of which has to hold:
///
///   * every parameter is a scalar. An array or a string is marshalled through a staging
///     buffer by the interpreter, and reproducing that here would mean reproducing the
///     buffer and both copies -- not the call.
///   * at most six, because the boundary passes them in six 64 bit registers and this
///     emits no more than that.
///   * no scalar `double`: the boundary cannot carry one, and the interpreter rejects it
///     with a message this path has no way to build.
///   * a `void` or integer result. A double result would arrive in an SSE register.
///   * the symbol resolves. A missing one is a deployment error, and the interpreter's
///     message names the library and the symbol -- refusing here leaves that path intact.
///
/// Resolving at compile time is safe because the interpreter resolves on first call anyway
/// and the answer is cached; it is also necessary, because the address becomes an immediate
/// in the emitted code.
void* inlineableExternal(const Module& module, int functionIndex, VM* vm) {
    if (vm == nullptr || functionIndex < 0 ||
        static_cast<std::size_t>(functionIndex) >= module.functions.size()) {
        return nullptr;
    }
    const Function& callee = module.functions[static_cast<std::size_t>(functionIndex)];
    // `params` is empty for an external function -- it has no body, so no frame and no
    // parameter slots were ever laid out. `externalParams` is the only description of the
    // call that exists, which is why the checks below read it and not `params`.
    if (!callee.isExternal() || callee.externalReturnKind == 2) {
        return nullptr;
    }
    if (callee.externalParams.size() > 6) {
        return nullptr;
    }
    for (const ExternalParam& param : callee.externalParams) {
        if (param.isArray || param.isString || param.isFloat) {
            return nullptr;
        }
    }
    // The reason is deliberately dropped: this is a decision about speed, and the paths
    // that report the failure -- the interpreter's first call, or the hand-off -- produce
    // the message a user needs. Repeating it here would report a deployment error from a
    // compilation that was only ever trying to save a call.
    std::string ignored;
    return vm->resolveExternal(callee, static_cast<std::size_t>(functionIndex), ignored);
}

/// What a function's body actually needs, so the prologue can leave out the rest.
///
/// The prologue used to be the same for every function: pin the frame's pages, set up the
/// promoted slot, seed the runaway-loop budget. For a five instruction body that was forty
/// instructions of setup -- measured, on a call to an empty function, at 9.1 ns per call
/// against 1.1 ns for a call whose body does `x + 1`.
///
/// Everything here is computed from the code alone and errs towards `true`: leaving work in
/// costs a few instructions, leaving it out when it was needed is a wrong answer.
struct FrameNeeds {
    /// Any instruction that reads or writes a frame slot through the page table.
    bool slots = false;
    /// Any back edge, which is where the runaway-loop budget is charged.
    bool budget = false;
    /// Anything that can reach an error path, so `kRegError` has to be live.
    bool errors = false;
    /// Any call, compiled or through the bridge.
    bool calls = false;
};

FrameNeeds frameNeedsOf(const Function& function) {
    FrameNeeds needs;
    // A back edge is a branch to an earlier instruction, and it is the only place the budget
    // is charged -- so it decides whether the budget slot needs seeding at all.
    for (std::size_t i = 0; i < function.code.size(); ++i) {
        const Instruction& ins = function.code[i];
        // The same six opcodes `isBranchTarget` lists. Named here rather than called because
        // that predicate is defined further down the file, and a forward declaration for six
        // cases would be more to keep in step than the cases themselves.
        const bool branch = ins.op == OpCode::Jump || ins.op == OpCode::JumpIfFalse ||
                            ins.op == OpCode::JumpIfTrue || ins.op == OpCode::CompareBranch ||
                            ins.op == OpCode::CmpLocalImm || ins.op == OpCode::StepJump;
        if (branch && ins.a >= 0 && static_cast<std::size_t>(ins.a) <= i) {
            needs.budget = true;
            break;
        }
    }
    for (const Instruction& ins : function.code) {
        switch (ins.op) {
        case OpCode::LoadLocal:
        case OpCode::StoreLocal:
        case OpCode::DerefLocal:
        case OpCode::CopyLocal:
        case OpCode::LocalAddr:
        case OpCode::StepLocal:
        case OpCode::CopyStep:
        case OpCode::StepJump:
        case OpCode::CmpLocalImm:
        case OpCode::AddSubLocalImm:
            needs.slots = true;
            break;
        // A global is a fixed address and does not go through the frame's page table, so it
        // is not listed. `LOAD`/`STORE` take their address from the stack and use the inline
        // path or the bridge; neither reads this frame's pages.
        case OpCode::Call:
        case OpCode::CallIndirect:
            needs.calls = true;
            needs.errors = true;
            break;
        case OpCode::Builtin:
        case OpCode::Load:
        case OpCode::Store:
        case OpCode::StoreKeep:
            needs.errors = true;
            break;
        default:
            break;
        }
    }
    return needs;
}

/// Whether a `BUILTIN` can be emitted rather than handed to the interpreter.
///
/// Only the three output builtins, because they are the only ones whose argument type the
/// bytecode records: `IRGen` sets `inst.b` to a memType index for `print`/`eprint`/`log`, or
/// to -1 for a string. That is what lets the bridge rebuild the tagged `Value` the
/// interpreter expects; every other builtin's arguments arrive as raw slot contents with no
/// tag at all, and guessing one is how `print(join(...))` printed nothing.
///
/// Returns false for anything else, which leaves it a hand-off point -- exactly what it was.
/// What a builtin does to the expression stack, when it can be lowered at all.
struct BuiltinEffect {
    int pops = 0;
    int pushes = 0;
    bool lowerable = false;
};

/// Which builtins compiled code can call, and what each does to the stack.
///
/// The set is chosen by what a compiled function needs to stay compiled, not by what would be
/// convenient. A builtin outside it is a hand-off point, and one inside a loop is a hand-off
/// per iteration -- `itoa` in a 200 000 iteration loop cost the whole function its compilation.
///
/// What is here is what `runBuiltin` can retag without guessing: sizes and indices are
/// integers, `free` takes a pointer, `ftoa` takes a double, and the output builtins carry
/// their operand's type in the instruction. A builtin whose operand type is not knowable from
/// the instruction alone stays out, because a wrongly tagged address reads as an empty string
/// rather than failing.
[[nodiscard]] BuiltinEffect builtinEffect(const Module& module, const Instruction& inst) {
    BuiltinEffect effect;
    const auto builtin = static_cast<Builtin>(inst.a);
    switch (builtin) {
    case Builtin::Print:
    case Builtin::EPrint:
    case Builtin::Log:
        if (inst.b < -1) {
            return effect;
        }
        if (inst.b >= 0 && static_cast<std::size_t>(inst.b) >= module.memTypes.size()) {
            return effect;
        }
        effect.pops = 1;
        effect.pushes = 0;
        effect.lowerable = true;
        return effect;

    case Builtin::ParallelFor:
        //  Never inlined, so a function containing one hands off to the interpreter at that
        //  instruction -- which is what the region is anyway: it may only be entered from the
        //  interpreter, because a compiled body cannot be suspended while four threads run
        //  inside a builtin that outlives its own frame.
        //
        //  The stack effect is still declared. The analysis walks the body to place the
        //  hand-off, and an instruction whose pops it cannot name makes the depth at every
        //  later instruction a guess.
        effect.pops = 3;
        effect.pushes = 1;
        return effect;

    case Builtin::Alloc:
    case Builtin::Alloc0:
    case Builtin::TryAlloc:
    case Builtin::TryAlloc0:
        //  Size in, pointer out. Lowering these is what lets a function that allocates in its
        //  first statement be compiled at all: the hand-off analysis refuses the whole
        //  function when its first instruction needs the interpreter, and `alloc` at the top
        //  of a function is the commonest way to write one.
        effect.pops = 1;
        effect.pushes = 1;
        effect.lowerable = true;
        return effect;

    case Builtin::Free:
        effect.pops = 1;
        effect.pushes = 0;
        effect.lowerable = true;
        return effect;

    case Builtin::Itoa:
        effect.pops = 2;   // value, base -- base pushed last, so popped first
        effect.pushes = 1;
        effect.lowerable = true;
        return effect;

    case Builtin::Ftoa:
        effect.pops = 1;
        effect.pushes = 1;
        effect.lowerable = true;
        return effect;

    case Builtin::Assert:
        //  One operand in, nothing out. This is the single largest refusal in real code:
        //  every `Vec<T>` accessor, every bounds-checked helper in `stdlib/` opens with
        //  `assert`, and a builtin outside this list is a hand-off point -- so the whole
        //  function ran interpreted. Measured on a million `at()` calls: 214 ns interpreted
        //  against 34 ns compiled, with `-O4` as the only way to get the fast one (by
        //  deleting the check entirely, which also turns an out-of-range index into a
        //  silent wrong answer).
        //
        //  `inst.b` carries the operand's memtype, which `runBuiltin` needs to retag a
        //  double; a slot with no tag would test the mantissa of `0.0` as an integer.
        if (inst.b < 0 || static_cast<std::size_t>(inst.b) >= module.memTypes.size()) {
            return effect;
        }
        effect.pops = 1;
        effect.pushes = 0;
        effect.lowerable = true;
        return effect;

    default:
        return effect;
    }
}

[[nodiscard]] bool lowerableBuiltin(const Module& module, const Instruction& inst) {
    return builtinEffect(module, inst).lowerable;
}

/// Host address of a global, for an immediate in generated code.
///
/// `VM::prepare` zeroes the global region before anything runs, so the page is committed and
/// the only translation left is the reserved region's bias -- a compile-time constant, which
/// is why this is a `mov` immediate rather than a page-table walk.
[[nodiscard]] std::int64_t globalHostAddress(const MemoryView& memory, const Module& module,
                                             std::int32_t index) {
    const std::uint64_t address =
        VM::kGlobalBase + module.globals[static_cast<std::size_t>(index)].offset;
    return static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(memory.base) + address);
}

/// The `int32` memory type, for the bridge calls that still need one.
///
/// The fused forms have `int32` baked into their encoding, so no memType is carried -- except
/// on the slow path, which goes through `storeSlot` and has to name one. -1 means the module
/// has no plain `int32`, in which case the optimizer could not have fused anything.
[[nodiscard]] int memTypeForInt32(const Module& module) {
    for (std::size_t i = 0; i < module.memTypes.size(); ++i) {
        const MemType& type = module.memTypes[i];
        if (type.kind == MemType::Kind::Int && type.size == 4 && type.bits == 32 &&
            !type.isUnsigned) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// The `int64` memory type, for the wide-index slow path of `LOAD_GLOBAL_INDEXED`.
///
/// Same shape as `memTypeForInt32` and for the same reason: the slow path names a type because
/// it goes through the generic helper. -1 means the module has no plain `int64`, in which case
/// no wide-index fusion exists and the call is unreachable.
[[nodiscard]] int memTypeForInt64(const Module& module) {
    for (std::size_t i = 0; i < module.memTypes.size(); ++i) {
        const MemType& type = module.memTypes[i];
        if (type.kind == MemType::Kind::Int && type.size == 8 && type.bits == 64 &&
            !type.isUnsigned) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// The branch condition for `lhs <cmp> rhs`, inverted when the branch is taken on *false*.
///
/// Both directions are emitted by the optimizer -- it does not normalise `JUMP_IF_TRUE` into
/// an inverted comparison, because the fused instruction is meant to be a faithful record of
/// the two it replaced -- so every comparison needs both a condition and its complement.
[[nodiscard]] Cond condFor(compareBranch::Comparison comparison, bool branchOnTrue,
                          bool isUnsigned) {
    using Comparison = compareBranch::Comparison;
    switch (comparison) {
    case Comparison::Eq: return branchOnTrue ? Cond::Equal : Cond::NotEqual;
    case Comparison::Ne: return branchOnTrue ? Cond::NotEqual : Cond::Equal;
    case Comparison::Lt:
        if (isUnsigned) { return branchOnTrue ? Cond::Below : Cond::AboveEqual; }
        return branchOnTrue ? Cond::Less : Cond::GreaterEqual;
    case Comparison::Le:
        if (isUnsigned) { return branchOnTrue ? Cond::BelowEqual : Cond::Above; }
        return branchOnTrue ? Cond::LessEqual : Cond::Greater;
    case Comparison::Gt:
        if (isUnsigned) { return branchOnTrue ? Cond::Above : Cond::BelowEqual; }
        return branchOnTrue ? Cond::Greater : Cond::LessEqual;
    case Comparison::Ge:
        if (isUnsigned) { return branchOnTrue ? Cond::AboveEqual : Cond::Below; }
        return branchOnTrue ? Cond::GreaterEqual : Cond::Less;
    }
    return Cond::Equal;
}

[[nodiscard]] Cond falseCcFor(compareBranch::Comparison comparison) {
    using Comparison = compareBranch::Comparison;
    switch (comparison) {
    case Comparison::Eq: return Cond::NotEqual;
    case Comparison::Ne: return Cond::Equal;
    case Comparison::Lt: return Cond::AboveEqual;
    case Comparison::Le: return Cond::Above;
    case Comparison::Gt: return Cond::BelowEqual;
    default: return Cond::Below;
    }
}

/// True for every instruction that carries a jump target in `a`.
///
/// One predicate, because this file used to answer the same question three times with three
/// explicit lists -- for back edges, for successors, and for "does control fall through" -- and
/// all three went stale the moment a branch was added. `CompareBranch`, `CmpLocalImm` and
/// `StepJump` were each missing from all three, which is how a function whose body the JIT
/// could not finish came to be marked as compiled.
///
/// Mirrors `isJump` in `Optimize.cpp`; the two are separate because they live in different
/// layers, but they answer one question and must not drift.
[[nodiscard]] bool isBranchTarget(OpCode op) {
    switch (op) {
    case OpCode::Jump:
    case OpCode::JumpIfFalse:
    case OpCode::JumpIfTrue:
    case OpCode::CompareBranch:
    case OpCode::CmpLocalImm:
    case OpCode::StepJump:
        return true;
    default:
        return false;
    }
}

/// True when control can continue at the following instruction.
[[nodiscard]] bool fallsThrough(OpCode op) {
    switch (op) {
    case OpCode::Jump:
    case OpCode::StepJump:
    case OpCode::Ret:
    case OpCode::RetLocal:
    case OpCode::TailCall:
    case OpCode::Halt:
    case OpCode::Trap:
        return false;
    default:
        return true;
    }
}
constexpr std::size_t kValueBase = kPageTableOffset + kMaxPinnedPages * 8;
/// One slot past the value stack, for parking a value across the address computation --
/// which clobbers every scratch register, so a value cannot be kept in one.
constexpr std::size_t kScratchSlot = kMaxValueSlots;
/// Counts down a chunk of the runaway-loop budget. Kept in the frame rather than in a
/// register so it survives the calls a loop body makes.
constexpr std::size_t kBudgetSlot = kMaxValueSlots + 1;
/// The `MemoryView` addresses, held in the frame rather than in registers -- every register
/// is spoken for -- and only read by the inline `LOAD` path.
constexpr std::size_t kMemBaseSlot = kMaxValueSlots + 2;
constexpr std::size_t kMemMapSlot = kMaxValueSlots + 3;
/// The inline call sequence's working storage: the callee's frame base, its host pointer, and
/// a `CallSetup` (frameBase, firstPage, resultSlot) built in place to hand to the callee.
constexpr std::size_t kCallFrameSlot = kMaxValueSlots + 4;
constexpr std::size_t kCallHostSlot = kMaxValueSlots + 5;
constexpr std::size_t kCallSetupSlot = kMaxValueSlots + 6;
/// The callee's entry, when it is read at run time rather than named at compile time -- the
/// recursive case, where the entry does not exist yet. Held in the frame because the inline
/// sequence calls `memset` in between, and that clobbers every register it can.
constexpr std::size_t kCallEntrySlot = kMaxValueSlots + 9;
/// Three slots for the setup, and one spare so the frame stays a multiple of eight.
constexpr std::size_t kExtraFrameSlots = 10;
constexpr std::int32_t kBudgetChunk = 4096;

/// The prologue pushes six registers, so rsp is 8 mod 16 when the frame is subtracted.
/// Subtracting a size that is also 8 mod 16 lands rsp on a 16 byte boundary, which the ABI
/// requires at every call site: a misaligned stack breaks SSE spills in unrelated code and
/// shows up as a crash far from here.
constexpr std::size_t kFrameBytes =
    ((kValueBase + (kMaxValueSlots + kExtraFrameSlots) * kSlotBytes + 8 + 15) / 16) * 16 + 8;
static_assert(kFrameBytes % 16 == 8, "the frame must leave rsp 16 byte aligned");

constexpr Reg kRegVm = Reg::Rbx;
constexpr Reg kRegProcess = Reg::R14;
constexpr Reg kRegBase = Reg::R12;
constexpr Reg kRegError = Reg::R13;
/// `frameBase & 0xFFFF`, needed by every slot access.
constexpr Reg kRegPageOffset = Reg::R15;

constexpr Reg kArg1 = Reg::Rcx;
constexpr Reg kArg2 = Reg::Rdx;
constexpr Reg kArg3 = Reg::R8;
constexpr Reg kArg4 = Reg::R9;

constexpr Reg kTmp1 = Reg::R10;
constexpr Reg kTmp2 = Reg::R11;
constexpr Reg kRegA = Reg::Rax;

std::int32_t slotOffset(std::size_t index) {
    return static_cast<std::int32_t>(kValueBase + index * kSlotBytes);
}

/// These four are the deliberate exception to "both tiers say the same thing", and the suffix is
/// the point: an arithmetic trap in compiled code is a different *observation* from the same trap
/// interpreted, because the compiled path cannot cheaply name the function or the operand width
/// the interpreter names (`integer overflow: signed overflow in 'main'`). Saying so is more useful
/// than pretending otherwise. Every other trap string in this file has to match the interpreter
/// character for character -- see `trapText` below, which exists because three of them did not.
constexpr const char kOverflowMessage[] = "integer overflow in compiled code";
constexpr const char kNullPointerMessage[] = "null pointer in compiled code";
constexpr const char kDivideByZeroMessage[] = "division by zero in compiled code";
constexpr const char kBoundsMessage[] = "index out of bounds in compiled code";

/// The interpreter's trap text is `trapKindName(kind) + ": " + detail`, built by `fail` and
/// `trap`. Deriving the prefix instead of typing it is not tidiness: three of the four strings
/// below were missing it entirely, and nothing caught them because no differential test ran a
/// program that traps. Measured, before this was fixed:
///
///     interpreter: null pointer dereference: calling a function value that was never set
///     --jit:       calling a function value that was never set
///
/// `TrapKind` is passed rather than the prefix because the kind is what the call site knows; a
/// reader checking the message has to look at one place, not two.
std::string trapText(TrapKind kind, std::string_view detail) {
    std::string text = trapKindName(kind);
    text += ": ";
    text += detail;
    return text;
}

/// The arena ran out inside a compiled `CONCAT`. The interpreter's wording names the operation,
/// and that is what a reader compares against the same program interpreted.
const std::string kArenaMessage =
    trapText(TrapKind::AllocationFailed, "arena exhausted while concatenating a string");
const std::string kBudgetMessage =
    trapText(TrapKind::Unreachable, "instruction budget exhausted (possible infinite loop)");
/// The native stack is about to run out, which the frame count cannot see: each VM frame is
/// also a native frame of about half a kilobyte, so a 1 MB stack is gone at roughly 2 000
/// frames against a 10 000 frame limit. Reported as recursion depth because that is what the
/// program did, and with the way out named because that is what a reader will want.
///
/// A static string is right here, unlike the two below, because there is nothing to interpolate:
/// this condition exists only in compiled code (the interpreter has no native frame per VM
/// frame), so there is no second wording to agree with.
constexpr const char kNativeStackMessage[] =
    "call depth exceeded: the native stack is exhausted in compiled code "
    "(raise it with --max-depth or a larger stack reserve)";


/// A `Func` value that was never assigned. The prefix matters: the interpreter reports this as a
/// null-pointer dereference, and a reader who sees only the sentence cannot tell whether the
/// handle was null or the call target was.
const std::string kNullHandleMessage =
    trapText(TrapKind::NullPointer, "calling a function value that was never set");

/// The integer properties the lowering needs, resolved once per memory type.
struct IntInfo {
    bool supported = false;
    bool isUnsigned = false;
    /// A scalar `float`/`double`, held in the same eight byte slot as an integer.
    ///
    /// `bits` is still 64 and `isUnsigned` is set, so every load, store and stack
    /// move goes through the integer path unchanged -- the bit pattern is what
    /// crosses a slot, and an eight byte copy does not care what it encodes. Only
    /// arithmetic, comparison and conversion read this flag, because those are the
    /// operations where the same bytes mean something different.
    bool isFloat = false;
    unsigned bits = 0;
};

IntInfo intInfoOf(const Module& module, int typeIndex) {
    IntInfo info;
    if (typeIndex < 0 || static_cast<std::size_t>(typeIndex) >= module.memTypes.size()) {
        return info;
    }
    const MemType& type = module.memTypes[static_cast<std::size_t>(typeIndex)];
    if (type.isPtr()) {
        // A pointer is a 64 bit unsigned value that never traps on arithmetic. Treating it
        // as its own kind would only add branches: pointer arithmetic in Axiom is
        // `base + index`, and the interpreter wraps it rather than trapping.
        info.bits = 64;
        info.isUnsigned = true;
        info.supported = true;
        return info;
    }
    if (type.isFloat()) {
        // `float` is promoted to `double` before any arithmetic in this language, and
        // a `double` slot is eight bytes, so both widths lower identically: one
        // scalar-double form covers them.
        info.bits = 64;
        info.isUnsigned = true;
        info.isFloat = true;
        info.supported = type.size == 8;
        return info;
    }
    if (!type.isInteger()) {
        return info;
    }
    info.bits = type.bits == 0 ? static_cast<unsigned>(type.size * 8) : type.bits;
    if (info.bits > 64 || info.bits == 0) {
        return info;
    }
    info.isUnsigned = type.isUnsigned;
    info.supported = true;
    return info;
}

/// True when values of this type carry the Ptr tag rather than the Int tag. Strings and
/// pointers share a payload but not a tag, and a string printed as an integer prints
/// nothing -- which is what a lost tag looks like from the outside.
bool isPointerType(const Module& module, int typeIndex) {
    if (typeIndex < 0 || static_cast<std::size_t>(typeIndex) >= module.memTypes.size()) {
        return false;
    }
    return module.memTypes[static_cast<std::size_t>(typeIndex)].isPtr();
}

Width widthOfBits(unsigned bits) {
    if (bits <= 8) {
        return Width::Byte;
    }
    if (bits <= 16) {
        return Width::Word;
    }
    if (bits <= 32) {
        return Width::Dword;
    }
    return Width::Qword;
}

/// Truncates rax to the declared width and extends it back out the way the type reads.
///
/// Signed narrow types hold their value sign-extended; unsigned ones hold it zero-extended.
/// Using the signed form for both turns an `unsigned int32` result of 0x80000000 into
/// 0xFFFFFFFF80000000, and the next comparison or shift is then wrong.
void emitTruncateToWidth(X64Assembler& assembler, unsigned bits, bool isUnsigned) {
    if (bits >= 64) {
        return;
    }
    if (isUnsigned) {
        assembler.movImm(Reg::R11, Width::Qword,
                         static_cast<std::int64_t>((static_cast<std::uint64_t>(1) << bits) - 1));
        assembler.and_(Reg::Rax, Reg::R11, Width::Qword);
        return;
    }
    assembler.shl(Reg::Rax, static_cast<std::uint8_t>(64 - bits));
    assembler.sar(Reg::Rax, static_cast<std::uint8_t>(64 - bits));
}

/// The range test the interpreter applies after every signed operation: the result must
/// survive sign extension from the declared width. A 64 bit overflow flag alone does not
/// notice an `int32` sum that left its type.
void emitWidthCheck(X64Assembler& assembler, X64Assembler::Label trapExit,
                    unsigned bits) {
    if (bits >= 64) {
        return;
    }
    if (bits == 32) {
        assembler.movsxd(Reg::R11, Reg::Rax);
    } else if (bits == 16) {
        assembler.movsx(Reg::R11, Reg::Rax, Width::Word);
    } else {
        assembler.movsx(Reg::R11, Reg::Rax, Width::Byte);
    }
    assembler.cmp(Reg::R11, Reg::Rax, Width::Qword);
    assembler.jcc(Cond::NotEqual, trapExit);
}

} // namespace

std::unique_ptr<jit::ExecutableBlock> compileFunction(const Module& module,
                                                     const Function& function,
                                                     const MemoryView& memory,
                                                     VM* vm,
                                                     JitCache* cache,
                                                     bool* hasBail,
                                                     std::string& whyNot,
                                                     JitLayout* layout) {
    if (!kJitSupported) {
        // First check, so the reason names the real cause on any host that cannot run the
        // output. Every other refusal below would be about the program, not the machine.
        whyNot = "no JIT for this platform (the backend emits x86-64 Microsoft ABI code)";
        return nullptr;
    }
    if (function.isExternal()) {
        whyNot = "function lives in a shared library";
        return nullptr;
    }
    if (function.code.empty()) {
        whyNot = "function has no code";
        return nullptr;
    }
    // A struct result is a pointer-sized value: the callee returns the destination address
    // its caller supplied. Nothing about the convention needs a register wider than the one
    // the epilogue already writes, which is why this is no longer a refusal -- the work was
    // in the *call*, not in the return.
    if (function.returnsValue && function.returnSize > 8 && !function.returnsAggregate) {
        whyNot = "return value wider than a register";
        return nullptr;
    }
    // A process body must yield at its safe point and compiled code does not yield, so
    // leaving these interpreted is what keeps the scheduler able to preempt them.
    if (function.isProcess) {
        whyNot = "process body (must remain preemptible)";
        return nullptr;
    }

    // Any function with a safe point in a program that runs more than one process, for the
    // same reason and one more.
    //
    // A safe point can yield. A yield from compiled code returns "2" to whoever entered the
    // function, and the interpreter's CALL turns that into `Step::SafePoint` so the scheduler
    // can switch. A *compiled* caller cannot do that -- it is mid-native-frame with nowhere to
    // hand control back from -- so the yield is dropped. That is a scheduling change, not an
    // optimisation: `sync_check` has two assertions that count how many workers are inside a
    // critical section, and they fail when the interleaving changes.
    //
    // These functions used to be refused for a different reason (an opcode the lowering did
    // not implement), so the policy was hidden behind a missing feature. Implementing `TRAP`
    // and `GLOBAL_ADDR` exposed it.
    if (module.processes.size() > 1) {
        for (const Instruction& ins : function.code) {
            if (ins.op == OpCode::SafePoint) {
                whyNot = "safe point in a program with more than one process "
                         "(must remain preemptible)";
                return nullptr;
            }
        }
    }
    // The frame's pages are pinned once, at entry, into a table the whole body addresses
    // through -- so the frame has to fit in the table. Worst case the frame starts one byte
    // before a page boundary, so a frame of N bytes spans at most N/65536 + 1 pages.
    //
    // A frame can span more pages than the page table holds. That used to refuse the whole
    // function, which is the wrong trade: a function with an enormous stack array is still
    // mostly ordinary code, and refusing it leaves *all* of it interpreted.
    //
    // Instead the page table is not used at all for such a frame -- no pinning, no promoted
    // slot -- and every slot access takes the bridge path, which resolves any address. Slower
    // per access, but compiled, and it keeps the arithmetic, the control flow and the calls
    // on the fast path.
    constexpr std::uint64_t kPageBytes = 65536;
    const bool pinPages = (function.frameSize / kPageBytes + 1) <= kMaxPinnedPages;


    // Whether a safe point in *compiled* code can be a no-op.
    //
    // `jitbridge::safePoint` exists to (a) record a resume ip, (b) run `event` conditions and
    // (c) ask for a yield when another process could run. All three are decidable at compile
    // time from the module alone: with no `event` declarations the condition phase returns
    // immediately, and with no `process` declarations `m_processes` holds only the entry
    // process, so a yield is never requested and the resume ip is never read -- a bail writes
    // its own, and the debugger is not attached when the JIT is on.
    //
    // Worth measuring before believing: at 53.1M calls `fib` reaches two safe points per
    // invocation, and emitting nothing for them took compiled recursion from 2.702 s to
    // 1.959 s -- 27.5% of the whole benchmark, on the instruction every call is obliged to
    // carry.
    const bool safePointsAreNoOps = module.events.empty() && module.processes.empty();

    const std::size_t codeSize = function.code.size();
    constexpr std::size_t kNoLabel = std::numeric_limits<std::size_t>::max();
    const FrameNeeds needs = frameNeedsOf(function);

    //  Which slots are worth a register, decided here rather than beside the code that
    //  resolves them: the prologue is what has to push the second register, and the frame
    //  size that keeps the stack aligned depends on whether it did.
    //
    //  Not a complete list of instructions that touch a frame slot, and it does not have to
    //  be: an instruction left out only means its slot is not promoted, never a wrong answer.
    //
    //  Tier 1 counts only the four fused forms -- the ones whose whole purpose is a hot
    //  `int32` local. That reads the loop counter and the accumulator but misses the slot a
    //  *loop body* reads over and over through plain loads: `nqueens::safe()` touches its
    //  loop counter through `STEP_JUMP` once an iteration and through `LOAD_LOCAL` twice, so
    //  counting only the fused form scored it 1 and promoted nothing. Counting plain loads
    //  and stores as well is the same mechanism with a better estimate of which slot the
    //  address computation is actually spent on, which is why it is a tier 2 change rather
    //  than a new one.
    const int level = cache != nullptr ? cache->level : 1;
    std::int32_t promotedOffset = -1;
    std::int32_t secondPromotedOffset = -1;
    std::int32_t thirdPromotedOffset = -1;
    std::int32_t fourthPromotedOffset = -1;
    {
        std::map<std::int32_t, int> counts;
        for (const Instruction& ins : function.code) {
            std::int32_t slot = -1;
            switch (ins.op) {
            case OpCode::StepJump: slot = stepJump::slotOf(ins.b); break;
            case OpCode::StepLocal: slot = ins.a; break;
            case OpCode::CmpLocalImm: slot = compareLocal::slotOf(ins.b); break;
            case OpCode::AddSubLocalImm: slot = ins.a; break;
            case OpCode::LoadLocal:
            case OpCode::StoreLocal:
                if (level < 2) {
                    break;
                }
                //  `int32` only: the register holds the *address*, and every accessor that
                //  consults it derives its width from the instruction, so a slot reached at
                //  two widths is still correct -- but a wider slot would be selected on a
                //  count that mixes widths, and the point is to pick the hottest, not the
                //  widest. Leaving the rest out keeps the estimate honest.
                if ((ins.b & 0xFF) >= 0 &&
                    static_cast<std::size_t>(ins.b & 0xFF) < module.memTypes.size()) {
                    const MemType& type =
                        module.memTypes[static_cast<std::size_t>(ins.b & 0xFF)];
                    if (type.isInteger() && type.size == 4) {
                        slot = ins.a;
                    }
                }
                break;
            default: break;
            }
            if (slot < 0 || static_cast<std::uint64_t>(slot) + 4 > function.frameSize) {
                continue;
            }
            counts[slot] += 1;
        }
        //  Three is what the ABI leaves: `rbx`/`r12`-`r15` carry the VM, the frame base, the
        //  error buffer, the process and the page offset, and `rdi`/`rsi` are the only
        //  callee-saved registers this file has never used -- on Win64, which is the only ABI
        //  it is built for (`kJitSupported`). Three, not two, and the third one is worth
        //  having: counting candidates in the benchmarks that matter, `place` and `safe` in
        //  `nqueens` reach two more slots at three accesses or more, and `multiply` in
        //  `matrix` reaches four. Past three there is nothing left to give but spills.
        //
        //  Each promotion has to pay for itself: the prologue resolves an address, which is
        //  nine instructions, and the entry is what a hot function pays for -- the rule tier 2
        //  was measured against. Two accesses clear that for the first slot, which a body only
        //  has if it has a loop.
        constexpr int kAccessesThatPay = 2;
        //  The second and third slots need one more each, and the number came from `fib`: an
        //  eight byte frame has exactly two `int32` slots, so `-O2 --jit-c2` promoted the
        //  return slot as well and paid a push, a resolution and a pop on 53.1M calls for two
        //  accesses a call. Measured: 436.3 -> 453.2 ms, 3.9% slower. Three keeps the loops --
        //  which is what a second slot is for -- and drops the returns.
        constexpr int kAccessesThatPayForExtra = 3;
        for (const auto& entry : counts) {
            if (entry.second < kAccessesThatPay) {
                continue;
            }
            if (promotedOffset < 0 || entry.second > counts[promotedOffset]) {
                fourthPromotedOffset = thirdPromotedOffset;
                thirdPromotedOffset = secondPromotedOffset;
                secondPromotedOffset = promotedOffset;
                promotedOffset = entry.first;
            } else if (secondPromotedOffset < 0 ||
                       entry.second > counts[secondPromotedOffset]) {
                fourthPromotedOffset = thirdPromotedOffset;
                thirdPromotedOffset = secondPromotedOffset;
                secondPromotedOffset = entry.first;
            } else if (thirdPromotedOffset < 0 ||
                       entry.second > counts[thirdPromotedOffset]) {
                fourthPromotedOffset = thirdPromotedOffset;
                thirdPromotedOffset = entry.first;
            } else if (fourthPromotedOffset < 0 ||
                       entry.second > counts[fourthPromotedOffset]) {
                fourthPromotedOffset = entry.first;
            }
        }
        //  The extra slots are only worth their prologue instructions when they are reached
        //  often enough to notice; `counts[promotedOffset]` is the standard they have to clear.
        //
        //  Tier 2 only. Tier 1 counts the fused forms alone, so an extra slot there would be
        //  chosen from a much smaller sample -- and measured, it was slightly negative on
        //  `arith`, `matrix` and `sieve` (1.0 to 1.6%), which is what a register spent on a
        //  slot that turns out to be cold looks like. Tier 1 keeps the tier it has.
        if (level < 2 || (secondPromotedOffset >= 0 && promotedOffset >= 0 &&
                          counts[secondPromotedOffset] < kAccessesThatPayForExtra)) {
            secondPromotedOffset = -1;
            thirdPromotedOffset = -1;
        }
        if (thirdPromotedOffset >= 0 &&
            counts[thirdPromotedOffset] < kAccessesThatPayForExtra) {
            thirdPromotedOffset = -1;
            fourthPromotedOffset = -1;
        }
        if (fourthPromotedOffset >= 0 &&
            counts[fourthPromotedOffset] < kAccessesThatPayForExtra) {
            fourthPromotedOffset = -1;
        }
    }
    const bool usesSecondSlot = secondPromotedOffset >= 0;
    const bool usesThirdSlot = usesSecondSlot && thirdPromotedOffset >= 0;
    /// A fourth slot takes `r15`, which held the frame's offset within its first page.
    ///
    /// All eight callee-saved registers are live -- `rbx` and `r12`-`r15` for the VM, the frame
    /// base, the error buffer, the process and that offset, `rbp`/`rdi`/`rsi` for the first
    /// three slots -- so the fourth has to evict something, and the page offset is the only
    /// occupant that can be recomputed rather than spilled: it is `frameBase & 0xFFFF`, one
    /// `mov` and one `and` at the point of use.
    ///
    /// That is two instructions per *unpromoted* slot access -- `mov` plus `and`, one of them
    /// an immediate -- against the whole nine-instruction resolution the fourth slot saves at
    /// each of its own. It pays only when the slot is hot, which is the same threshold the other
    /// extra slots clear.
    ///
    /// Measured on the shape it is for: four locals, five accesses each in a loop, 20 000 calls.
    /// 31 interleaved rounds in one binary, `min` 75.1 -> 71.0 ms and `median` 93.8 -> 87.1, so
    /// 5.4% and 7.2%. No benchmark in `docs/bench` shows it, and that is not a contradiction:
    /// `sieve`'s `main` has four candidates at 7/5/4/4 accesses, and the 36 instructions that
    /// saves are invisible against its inner loop, while `matrix`'s `multiply` is the only
    /// function with unpromoted accesses to pay for them.
    const bool usesFourthSlot = usesThirdSlot && fourthPromotedOffset >= 0;
    /// The frame size, chosen so that `rsp` is 16-byte aligned after it -- which the ABI
    /// requires at every call, and which a misaligned frame breaks far from here.
    ///
    /// Every push moves `rsp` by eight, so the frame has to alternate: six pushes leave it
    /// 8 mod 16 (`kFrameBytes` is 8 mod 16, so use it as is), seven leave it 0 so the frame
    /// must be 0, eight put it back to 8, and nine put it back to 0. Written as a parity of
    /// the extra pushes rather than as four cases, because four cases is how this was wrong
    /// the first time -- the fourth slot landed on an odd count and the formula did not know
    /// about it, so every function with four slots ran with a misaligned frame.
    const int extraPushes = (usesSecondSlot ? 1 : 0) + (usesThirdSlot ? 1 : 0) +
                            (usesFourthSlot ? 1 : 0);
    const std::int32_t frameBytes =
        static_cast<std::int32_t>(kFrameBytes) + (extraPushes % 2 == 1 ? 8 : 0);
    /// Where the fifth argument -- the `CallSetup` -- sits from `rsp` once the prologue is
    /// done. `frameBytes` is not enough on its own: it grew by eight to keep the stack
    /// aligned, but the seventh push moved the argument by eight as well, so the two do not
    /// cancel. Getting this wrong reads a saved register instead of the setup pointer, and
    /// the frame-base check below then compares against whatever that register held.
    //  88 is six pushes (48) plus the 40 from the return address; every extra push moves it
    //  by eight. Getting this wrong reads a saved register instead of the setup pointer.
    const std::int32_t arg5Offset = frameBytes + 88 + (usesSecondSlot ? 8 : 0) +
                                    (usesThirdSlot ? 8 : 0) + (usesFourthSlot ? 8 : 0);

    X64Assembler assembler;
    X64Assembler::Label trapExit = assembler.newLabel();
    X64Assembler::Label nullExit = assembler.newLabel();
    X64Assembler::Label boundsExit = assembler.newLabel();
    X64Assembler::Label divZeroExit = assembler.newLabel();
    X64Assembler::Label arenaExit = assembler.newLabel();
    X64Assembler::Label failureExit = assembler.newLabel();
    X64Assembler::Label budgetExit = assembler.newLabel();
    X64Assembler::Label nativeStackExit = assembler.newLabel();

    assembler.push(Reg::Rbx);
    assembler.push(Reg::Rbp);
    assembler.push(Reg::R12);
    assembler.push(Reg::R13);
    assembler.push(Reg::R14);
    assembler.push(Reg::R15);
    //  The second promoted slot's register, pushed only by a function that has one -- two
    //  instructions an entry is the whole cost of promoting, and a body with nothing to put
    //  in it should not pay them.
    if (usesSecondSlot) {
        assembler.push(Reg::Rdi);
    }
    if (usesThirdSlot) {
        assembler.push(Reg::Rsi);
    }
    if (usesFourthSlot) {
        assembler.push(Reg::R15);
    }
    assembler.subImm(Reg::Rsp, frameBytes);

    // All four unconditionally.
    //
    // Gating these on what the body appears to need was tried and was wrong twice over: a
    // trap block passes `kRegError` to `setTrapMessage`, and *any* function can trap -- an
    // overflow in a body that neither calls nor loads anything -- while the return path
    // passes `kRegProcess` when the caller is the interpreter, which any function can have.
    // Two instructions is not worth reasoning about which of those a given body rules out.
    assembler.mov(kRegVm, kArg1);
    assembler.mov(kRegProcess, kArg2);
    assembler.mov(kRegBase, kArg3);
    assembler.mov(kRegError, kArg4);
    //  Refuse to go deeper than the native stack allows, before touching anything.
    //
    //  The frame count is not enough to answer this. Every active VM frame also occupies a
    //  native frame -- return address, six saved registers, this body's slot area -- so a
    //  program reaches the bottom of a 1 MB stack at roughly 2 000 VM frames while its
    //  `--max-depth` may say 10 000. Without this check the outcome is an access violation
    //  with no message at all; with it, a trap that names the problem and the way out.
    //
    //  Only for functions that can call. A leaf cannot add a frame, so a call chain that
    //  exhausts the stack has to pass through a body that can -- and asking every leaf to pay
    //  four instructions for a check that cannot fire is how a prologue stops being free.
    //
    //  Three instructions on the hot path, and the first is a load from a field that does not
    //  change during a run, so the branch predicts perfectly. Skipped entirely when the
    //  platform query failed at startup (`m_nativeStackLimit == 0`).
    if (needs.calls) {
        //  Frame count first: it is the limit a program can name, and the one the interpreter
        //  reports, so a deep recursion that is merely too deep for its setting says so instead
        //  of blaming the stack.
        //
        //  `Above`, not `BelowEqual` in the pass test -- this is an off-by-one that made the
        //  compiled tier refuse a program the interpreter ran.
        //
        //  The count here already includes the frame being entered: the caller's inline call
        //  sequence increments `framesSize` before it jumps to this entry. The interpreter
        //  checks `frames.size() >= limit` *before* pushing, so it runs at depth `limit` and
        //  refuses `limit + 1`. Comparing this count with `<=` therefore matches it exactly.
        //
        //  Measured before the fix, `--max-depth 6`, a function printing its level on entry:
        //  the interpreter printed `20 19 18 17 16` and refused the sixth call; `--jit` printed
        //  `20 19 18 17` and refused the fifth. One frame short, in every program, silently.
        assembler.mov(kRegA, mem(kRegProcess,
                                 static_cast<std::int32_t>(VM::JitBridge::kFramesCountOffset)));
        assembler.movImmAddress(kTmp2, &g_maxCallDepth);
        assembler.mov(kTmp2, mem(kTmp2, 0), Width::Qword);
        assembler.cmp(kRegA, kTmp2, Width::Qword);
        //  Set the message and leave here rather than jumping to a trap block at the end of
        //  the block. The trap block sits after every limb, several kilobytes away, and a
        //  conditional jump that far is a patched 32-bit displacement -- which worked for the
        //  unconditioned form and silently fell through for this one. The trap block's whole
        //  body is three instructions, so inlining it costs nothing and cannot be patched
        //  wrongly.
        auto depthOk = assembler.newLabel();
        assembler.jcc(Cond::BelowEqual, depthOk);
        //  `kTmp2` still holds the limit from the compare two instructions ago, and none of
        //  the argument registers below aliases it, so it is handed straight to the formatter.
        assembler.movImmAddress(kArg1, &function);
        assembler.mov(kArg2, kRegError);
        assembler.mov(kArg3, kTmp2);
        assembler.callAbsolute(
            reinterpret_cast<const void*>(&jitbridge::raiseDepthTrap));
        assembler.movImm(kRegA, Width::Qword, 0);
        assembler.jmp(failureExit);
        assembler.bind(depthOk);
        //  The floor is read from the process, not from the VM, and it is not a call.
        //
        //  From the process because it describes *this thread's* native stack: a worker's stack
        //  is a different stack from the one the program started on, and one shared value made
        //  every compiled call in a `parallelFor` body read as an overflow.
        //
        //  Not a call because the prologue has just established 16-byte alignment: a `call`
        //  pushes a return address, and the C++ helper it reached died on an aligned move the
        //  first time this was tried. The value is one field away, so it is one load.
        assembler.mov(kTmp1, mem(kRegProcess,
                                 static_cast<std::int32_t>(
                                     VM::JitBridge::nativeStackFloorOffset())));
        assembler.test(kTmp1, kTmp1, Width::Qword);
        auto haveLimit = assembler.newLabel();
        assembler.jcc(Cond::Equal, haveLimit);
        assembler.cmp(Reg::Rsp, kTmp1, Width::Qword);
        assembler.jcc(Cond::Below, nativeStackExit);
        assembler.bind(haveLimit);
    }

    // Seeded only when a back edge exists to charge it. A straight-line body of five
    // instructions has nothing to count, and this was two instructions on every call.
    if (needs.budget) {
        assembler.movImm(kRegA, Width::Dword, kBudgetChunk);
        assembler.mov(mem(Reg::Rsp, slotOffset(kBudgetSlot)), kRegA);
    }

    // The address-space view, but only for a function that has a `LOAD` to inline.
    //
    // Two immediates and two stores is four instructions on every entry, and most functions
    // never touch them: `LOAD` is the only instruction that addresses memory through a
    // run-time pointer, everything else goes through a bridge. Scanning the code once at
    // compile time costs nothing and takes the four instructions off the rest.
    if (memory.inlineLoads()) {
        bool usesLoad = false;
        for (const Instruction& ins : function.code) {
            if (ins.op == OpCode::Load) {
                usesLoad = true;
                break;
            }
        }
        if (usesLoad) {
            assembler.movImmAddress(kRegA, memory.base);
            assembler.mov(mem(Reg::Rsp, slotOffset(kMemBaseSlot)), kRegA);
            assembler.movImmAddress(kRegA, memory.commitMap);
            assembler.mov(mem(Reg::Rsp, slotOffset(kMemMapSlot)), kRegA);
        }
    }

    //  `r15` carries the frame's offset within its first page, and is the fourth slot's home
    //  when there is one -- so it is set up only when the register is actually free.
    if (!usesFourthSlot) {
        assembler.mov(kRegPageOffset, kRegBase);
        assembler.andImm(kRegPageOffset, 0xFFFF);
    }

    // Resolve the frame's pages.
    //
    // The caller usually already knows them -- it just computed the frame base, and for
    // anything but a large local array the whole frame sits in one page that it had to touch
    // anyway. When it says so, the page goes straight into the page table and no helper is
    // called at all. Otherwise this asks the bridge, which is the general case: a frame that
    // spans pages, or an entry reached from somewhere that had nothing to say (the top-level
    // call, the interpreter's CALL).
    //
    // The setup is verified, not trusted: `setup->frameBase` has to be this frame's base.
    // A setup computed for a different frame would otherwise point this function at the wrong
    // page, which is a wrong answer rather than a slow one.
    if (needs.slots && pinPages) {
        auto resolved = assembler.newLabel();
        auto general = assembler.newLabel();
        // The fifth argument, after six pushes and the frame: 48 + 40 past the return address.
        assembler.mov(kTmp1, mem(Reg::Rsp, arg5Offset),
                      Width::Qword);
        assembler.test(kTmp1, kTmp1, Width::Qword);
        assembler.jcc(Cond::Equal, general);
        assembler.mov(kTmp2, mem(kTmp1, 0), Width::Qword);       // setup->frameBase
        assembler.cmp(kTmp2, kRegBase, Width::Qword);
        assembler.jcc(Cond::NotEqual, general);
        assembler.mov(kTmp2, mem(kTmp1, 8), Width::Qword);       // setup->firstPage
        assembler.test(kTmp2, kTmp2, Width::Qword);
        assembler.jcc(Cond::Equal, general);
        // `firstPage` is a hint, and this is where that has to be true rather than assumed.
        //
        // It is filled by whoever *called* this function, for the frame *they* were building --
        // which is this frame, so the page is the right one. But a tail call forwards the setup
        // it was given, unchanged, to a function whose frame may be larger. Then the page is
        // still the right page and the frame no longer fits in it, and the compiled body would
        // address slots past the end of committed memory.
        //
        // Measured before it was fixed: a 600-byte frame reached through a tail call from an
        // 8-byte one, at the end of a page, crashed with `0xC0000005` in 79 of 92 positions
        // tried -- and never crashed when the same call was not in tail position. The
        // verification below is what makes it safe: three instructions, only on the path that
        // was going to trust the hint anyway.
        assembler.mov(kRegA, kRegBase);
        assembler.andImm(kRegA, 0xFFFF);
        assembler.addImm(kRegA, static_cast<std::int32_t>(
                                    std::max<std::uint64_t>(function.frameSize, 8)));
        assembler.cmpImm(kRegA, 65536);
        assembler.jcc(Cond::Above, general);
        assembler.mov(mem(Reg::Rsp, static_cast<std::int32_t>(kPageTableOffset)), kTmp2);
        assembler.jmp(resolved);

        assembler.bind(general);
        assembler.mov(kArg1, kRegVm);
        assembler.mov(kArg2, kRegBase);
        assembler.movImm(kArg3, Width::Qword,
                         static_cast<std::int64_t>(function.frameSize));
        assembler.lea(kArg4, mem(Reg::Rsp, static_cast<std::int32_t>(kPageTableOffset)));
        assembler.movImm(kRegA, Width::Dword, static_cast<std::int32_t>(kMaxPinnedPages));
        // The fifth argument goes on the stack, at [rsp+32] from the callee's view: 32
        // bytes of shadow space first. 48 rather than 40 keeps rsp 16 byte aligned, which
        // the ABI requires at every call.
        assembler.subImm(Reg::Rsp, 48);
        assembler.mov(mem(Reg::Rsp, 32), kRegA);
        assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::pinFramePages));
        assembler.addImm(Reg::Rsp, 48);
        assembler.test(kRegA, kRegA, Width::Byte);
        assembler.jcc(Cond::Equal, failureExit);
        assembler.bind(resolved);
    }

    // -- the promoted slot ---------------------------------------------------
    //
    // A frame slot's address does not change while a function runs: `frameBase` is fixed for
    // the frame, pages are never moved or reclaimed, and the call above has resolved every
    // page the frame touches. Yet each access recomputes the address from scratch -- a `lea`,
    // a mask, a shift, an indexed load from the page table, a bounds compare and a branch,
    // nine instructions to reach a slot whose address was known at entry.
    //
    // `rbp` is pushed by the prologue, is callee-saved, and holds nothing else: the other five
    // saved registers carry the VM, the process, the frame base, the error buffer and the
    // frame's page offset. So it can keep the address of the one slot this function touches
    // most, computed once here with the same straddle test every access would have made.
    //
    // If that slot turns out to straddle a page boundary -- a few frames in 65536, depending
    // on where the frame landed -- the register holds zero and every access falls through to
    // the general path, which is what it would have done anyway. Correctness does not depend
    // on the frame's placement, only speed does.
    //  The two registers, resolved. `rbp` and `rdi` are both callee-saved on the only ABI
    //  this file is built for, and both are pushed above.
    //
    //  Resolution is per slot and identical in shape: mask the offset within its page, index
    //  the pinned-page table from the frame, and refuse -- leaving zero -- when the slot
    //  straddles a boundary. Zero is what the accessor reads as "not promoted".
    auto resolvePromoted = [&](std::int32_t offset, Reg target) {
        if (offset < 0) {
            // Nothing to promote; the register must still hold something the accessor can
            // recognise as "not promoted". Zero is that value.
            assembler.movImm(target, Width::Qword, 0);
            return;
        }
        auto straddles = assembler.newLabel();
        auto resolved = assembler.newLabel();
        if (usesFourthSlot) {
            //  `r15` is the fourth slot's home in this function, so the page offset has to be
            //  rebuilt rather than read. Two instructions, four times, in the prologue.
            assembler.mov(kTmp1, kRegBase);
            assembler.andImm(kTmp1, 0xFFFF);
            assembler.addImm(kTmp1, offset);
        } else {
            assembler.lea(kTmp1, mem(kRegPageOffset, offset));
        }
        assembler.mov(kTmp2, kTmp1);
        assembler.movImm(kRegA, Width::Qword, 0xFFFF);
        assembler.and_(kTmp2, kRegA, Width::Qword);   // offset within its page
        assembler.shr(kTmp1, 16, Width::Qword);       // page index within the frame
        assembler.mov(kTmp1, memIndex(Reg::Rsp, kTmp1, 8,
                                     static_cast<std::int32_t>(kPageTableOffset)));
        assembler.cmpImm(kTmp2, static_cast<std::int32_t>(65536 - 4));
        assembler.jcc(Cond::Above, straddles);
        assembler.lea(target, memIndex(kTmp1, kTmp2, 1, 0));
        assembler.jmp(resolved);
        assembler.bind(straddles);
        assembler.movImm(target, Width::Qword, 0);
        assembler.bind(resolved);
    };
    if (!needs.slots || !pinPages) {
        // Either no slot is ever read, or the page table is not in use and every access goes
        // to the bridge. Nothing consults a promoted register, so leaving it uninitialised
        // is safe for the same reason: no accessor runs.
    } else {
        resolvePromoted(promotedOffset, Reg::Rbp);
        if (usesSecondSlot) {
            resolvePromoted(secondPromotedOffset, Reg::Rdi);
        }
        if (usesThirdSlot) {
            resolvePromoted(thirdPromotedOffset, Reg::Rsi);
        }
        if (usesFourthSlot) {
            resolvePromoted(fourthPromotedOffset, Reg::R15);
        }
    }

    //  Where a tail call to this same function jumps: the first instruction of the body.
    //
    //  Everything the prologue establishes -- the frame base, the pinned pages, the two
    //  promoted slot addresses, the budget seed -- is still true on a self tail call, because
    //  the frame is the same frame at the same depth. Only the parameters change, so the loop
    //  back to this label is the whole of the elimination here.
    //
    //  Bound below rather than here: between this point and the first instruction the entry
    //  counter is emitted, and a loop back through it would count every iteration as an entry.
    //  Measured that way first: `count(20000, 0)` reported 20 001 entries for one call.
    X64Assembler::Label functionBody = assembler.newLabel();

    std::vector<X64Assembler::Label> labels(codeSize, kNoLabel);
    for (const Instruction& candidate : function.code) {
        // Every branch, not just the three that existed when this loop was written. A target
        // that never gets a label leaves `labels[a] == kNoLabel`, and `jcc` to that is a patch
        // against nothing -- which is how a `CMP_BRANCH` at 32 bits crashed the process instead
        // of merely being slow. This is the fourth place in this file that had to be told about
        // `CompareBranch` and `StepJump`; all four now ask `isBranchTarget`.
        if (!isBranchTarget(candidate.op)) {
            continue;
        }
        if (candidate.a < 0 || static_cast<std::size_t>(candidate.a) >= codeSize) {
            whyNot = "in '" + function.name + "': jump target outside the function";
            return nullptr;
        }
        const auto index = static_cast<std::size_t>(candidate.a);
        if (labels[index] == kNoLabel) {
            labels[index] = assembler.newLabel();
        }
    }

    // -- stack depth per instruction --------------------------------------
    //
    // Not trackable linearly. A ternary merges two arms, so walking instructions in order
    // counts both pushes and the merge point looks one deep too many. This is a forward
    // pass over the control flow graph; two edges disagreeing means the bytecode is not
    // something this level can compile, and it is refused rather than guessed.
    constexpr int kUnknown = -1;
    constexpr int kPoisoned = -2;
    // Back edges -- a jump to an earlier instruction -- are where unbounded execution
    // happens, so they are where the runaway-loop budget is charged.
    std::vector<bool> isBackEdge(codeSize, false);
    for (std::size_t i = 0; i < codeSize; ++i) {
        const Instruction& candidate = function.code[i];
        if (isBranchTarget(candidate.op) && candidate.a >= 0 &&
            static_cast<std::size_t>(candidate.a) <= i) {
            isBackEdge[i] = true;
        }
    }

    // Filled in by the hand-off analysis, which needs `effectOf` and therefore lives
    // inside the depth pass below.
    std::size_t bailIp = std::numeric_limits<std::size_t>::max();
    std::size_t firstBailInstruction = 0;

    std::vector<int> depthAt(codeSize, kUnknown);
    depthAt[0] = 0;
    {
        auto effectOf = [&](const Instruction& inst, int& pops, int& pushes) -> bool {
            pops = 0;
            pushes = 0;
            switch (inst.op) {
            case OpCode::ConstInt: case OpCode::ConstFloat: case OpCode::ConstStr:
            case OpCode::LocalAddr: case OpCode::GlobalAddr: case OpCode::LoadLocal:
            case OpCode::LoadGlobal: case OpCode::DerefLocal: case OpCode::ArenaMark:
                pushes = 1;
                return true;
            case OpCode::Load: pops = 1; pushes = 1; return true;
            case OpCode::MemZero: pops = 1; return true;
            case OpCode::MemCopy: pops = 2; return true;
            case OpCode::StrCmp: pops = 2; pushes = 1; return true;
            case OpCode::StrEq: pops = 2; pushes = 1; return true;
            case OpCode::Store: pops = 2; return true;
            case OpCode::StoreKeep: pops = 1; return true;
            case OpCode::StoreLocal: case OpCode::StoreGlobal:
                // `b` holds the memory type in the low byte and a keep bit at 0x100:
                // with the bit set the stored value stays on the stack, which is how
                // `i++` yields the old value. Modelling the two alike made valid
                // bytecode look like it underflowed.
                pops = 1;
                pushes = (inst.b & 0x100) != 0 ? 1 : 0;
                return true;
            case OpCode::Dup: pops = 1; pushes = 2; return true;
            case OpCode::Swap: pops = 2; pushes = 2; return true;
            case OpCode::Pop: pops = 1; return true;
            case OpCode::Add: case OpCode::Sub: case OpCode::Mul: case OpCode::Div:
            case OpCode::Mod: case OpCode::And: case OpCode::Or: case OpCode::Xor:
            case OpCode::Shl: case OpCode::Shr: case OpCode::Eq: case OpCode::Ne:
            case OpCode::Lt: case OpCode::Le: case OpCode::Gt: case OpCode::Ge:
            // These three reach a bridge rather than an instruction, but their stack
            // effect is the ordinary binary one; leaving them out made each a hand-off
            // point, which is what kept every `s + t` and every `x ** 2` interpreted.
            case OpCode::Pow: case OpCode::Concat: case OpCode::MemEq:
                pops = 2; pushes = 1; return true;
            case OpCode::Neg: case OpCode::BitNot: case OpCode::Not: case OpCode::Cast:
                pops = 1; pushes = 1; return true;
            case OpCode::StepLocal: case OpCode::CopyStep: return true;
            // The four fused forms. Each is `int32` only -- the optimizer refuses to fuse
            // anything else, so the widths here are not an assumption the JIT has to check.
            case OpCode::StepJump:
                // Read a slot, step it, jump. Nothing crosses the value stack.
                return true;
            case OpCode::CopyLocal:
                // Read one slot, write another, and leave the value on the stack.
                pushes = 1;
                return true;
            case OpCode::AddSubLocalImm:
                // Read a slot, add or subtract a constant, push the result.
                pushes = 1;
                return true;
            case OpCode::CmpLocalImm:
                // Read a slot, compare it with a constant, branch. Nothing is pushed.
                return true;
            case OpCode::LoadGlobalIndexed:
                // Read an index from a slot, load an element, push it.
                pushes = 1;
                return true;
            case OpCode::CompareBranch:
                // Pops two, branches on their comparison. Implemented for `int32` only, which
                // is refused in the lowering rather than here: the depth effect is the same at
                // every width, so reporting it here would refuse functions that could be
                // handed back to the interpreter at exactly this instruction instead.
                pops = 2;
                return true;
            case OpCode::JumpIfFalse: case OpCode::JumpIfTrue: pops = 1; return true;
            case OpCode::Jump: case OpCode::Halt: case OpCode::Trap: return true;
            // Returns from a frame slot. Nothing crosses the value stack.
            case OpCode::RetLocal: return true;
            // A tail call consumes its arguments and does not come back, so its effect on the
            // value stack is bounded by `argc` and nothing after it is reachable. Modelled as
            // "pops everything it can" so the depth analysis does not report an underflow on
            // the way to the refusal below.
            case OpCode::TailCall:
                pops = inst.b < 0 ? 0 : inst.b;
                return true;
            //  `CALL_INDIRECT` pops the handle above its arguments, and leaves a result only
            //  when `a` says so -- the target is a run-time value, so the callee's signature is
            //  not available here and IRGen records the one fact that is needed.
            case OpCode::CallIndirect: {
                //  `a`: 0 = no result, 1 = a scalar result, 2 = an aggregate one, which also
                //  consumes the destination slot below the arguments. See `IRGenExpr`.
                const int result = inst.a;
                pops = (inst.b < 0 ? 0 : inst.b) + 1 + (result == 2 ? 1 : 0);
                pushes = result == 0 ? 0 : 1;
                return true;
            }
            case OpCode::SafePoint:
                // No stack effect, and it *does* flow on. Leaving it out of this switch
                // made everything after the first safe point unreachable in the analysis
                // -- and IRGen emits a safe point before every call, so that was every
                // function containing a call: its epilogue stopped being emitted, and the
                // function fell off the end with a value on the stack.
                return true;
            case OpCode::Ret: pops = function.returnsValue ? 1 : 0; return true;
            case OpCode::Builtin: {
                // The effect is known per builtin, which is what lets the depth pass carry a
                // depth past one instead of treating it as a hand-off. It used to be the
                // constant "one in, none out" because only the output builtins were here;
                // `alloc` and `itoa` break that, and a wrong depth here is a wrong stack.
                const BuiltinEffect effect = builtinEffect(module, inst);
                if (!effect.lowerable) {
                    return false;
                }
                pops = effect.pops;
                pushes = effect.pushes;
                return true;
            }
            case OpCode::Call:
                pops = inst.b < 0 ? 0 : inst.b;
                if (inst.a >= 0 &&
                    static_cast<std::size_t>(inst.a) < module.functions.size()) {
                    const Function& callee =
                        module.functions[static_cast<std::size_t>(inst.a)];
                    if (callee.returnsAggregate) {
                        pops += 1;
                    }
                    // An aggregate return pops a destination *and* pushes a result: `Ret`
                    // pushes the returned value whatever its type, and the value it pushes
                    // for an aggregate is a pointer to that destination, which is what the
                    // MEM_COPY after the call copies from. Modelling the push as zero made
                    // every `T x = f();` where `f` returns a struct or string look like it
                    // underflowed two instructions later -- so the refusal named the wrong
                    // instruction, and the real reason (an aggregate return the lowering
                    // does not implement) was nowhere in the message.
                    pushes = callee.returnsValue ? 1 : 0;
                }
                return true;
            default:
                return false;
            }
        };

        std::vector<std::size_t> work{0};
        while (!work.empty()) {
            const std::size_t ip = work.back();
            work.pop_back();
            if (depthAt[ip] < 0) {
                continue;
            }
            const Instruction& inst = function.code[ip];
            int pops = 0;
            int pushes = 0;
            if (!effectOf(inst, pops, pushes)) {
                // No stack effect to model, so nothing propagates past this instruction. That
                // is not a refusal: the second pass below turns it into a hand-off point
                // (`bailIp`), and the interpreter executes this instruction and everything
                // after it with the frame untouched. Refusing the whole function here instead
                // moved every `print` -- a `BUILTIN`, which `effectOf` does not model -- from
                // a hand-off into a refusal, and took the compiled count of two tests to zero.
                continue;
            }
            const int after = depthAt[ip] - pops + pushes;
            if (after < 0) {
                whyNot = "in '" + function.name + "': expression stack underflow at " +
                         std::to_string(ip);
                return nullptr;
            }
            auto reach = [&](std::size_t target) {
                if (target >= codeSize) {
                    return;
                }
                if (depthAt[target] == kUnknown) {
                    depthAt[target] = after;
                    work.push_back(target);
                } else if (depthAt[target] != after) {
                    depthAt[target] = kPoisoned;
                    work.push_back(target);
                }
            };
            if (fallsThrough(inst.op) && ip + 1 < codeSize) {
                reach(ip + 1);
            }
            if (isBranchTarget(inst.op)) {
                reach(static_cast<std::size_t>(inst.a));
            }
        }
        for (std::size_t i = 0; i < codeSize; ++i) {
            if (depthAt[i] == kPoisoned) {
                whyNot = "in '" + function.name + "': control flow merges with two "
                         "different stack depths at " + std::to_string(i);
                return nullptr;
            }
        }

        // -- where to hand the frame back to the interpreter -------------------
        //
        // A builtin (`print`, `atoi`, ...) and a call into a shared library are executed
        // by the interpreter, which is the only implementation of them. Refusing the
        // whole function for that was the biggest reason real programs stayed
        // interpreted: across `examples/`, 146 of 381 functions compiled and `print` was
        // the most common refusal -- and the refusal counted functions whose hot loop had
        // nothing to do with it.
        //
        // Instead the body is compiled *up to* the first instruction the lowering cannot
        // emit, and execution falls back there with the frame untouched. The restart
        // point must have an empty expression stack: a compiled function keeps operands
        // in frame slots with no type tags, and the interpreter reads `process.stack`, so
        // an empty stack is the only state that needs no translation. That is a real
        // limit -- `print` in the middle of an expression is not a restart point -- and a
        // function with no empty-stack instruction before its first such instruction is
        // still refused, exactly as it was before.
        for (std::size_t i = 0; i < codeSize; ++i) {
            if (depthAt[i] < 0) {
                continue;
            }
            const Instruction& candidate = function.code[i];
            int pops = 0;
            int pushes = 0;
            bool needsInterpreter = !effectOf(candidate, pops, pushes);
            switch (candidate.op) {
            // `effectOf` knows these have a defined stack effect but the lowering has no
            // case for them, so without this they fall to the `default:` refusal instead
            // of becoming a hand-off point. Every one of them is safe to hand over
            // *before*: none has partially run by then, and the interpreter then does
            // exactly what it would have done in a fully interpreted programme -- which
            // is what keeps the differential test meaningful, trap messages included.
            //
            // This list has to stay in step with the lowering's switch. A new opcode that
            // `effectOf` models but the lowering does not emit belongs here, and the
            // symptom of forgetting is a refusal naming it rather than anything subtler.
            case OpCode::ArenaMark:
            case OpCode::CopyStep:
                needsInterpreter = true;
                break;
            // The fused global access needs real memory, because the address becomes an
            // immediate in the emitted code. The paged fallback keeps the hand-off.
            case OpCode::LoadGlobal:
            case OpCode::StoreGlobal:
                needsInterpreter = !memory.inlineLoads();
                break;
            default:
                break;
            }
            // A `CMP_BRANCH` at any width other than 32-bit signed is handed over before it
            // runs. The lowering implements one width; deciding it here rather than in the
            // lowering is what makes the rest of the function still compilable, because a
            // refusal inside the lowering rejects the whole function.
            // `RET_LOCAL` is lowered. It was withdrawn once, on the evidence of "the
            // assembler could not produce executable code" for a function that used it -- but
            // that turned out to be the unbound `slow` labels in `AddSubLocalImm` and
            // `CmpLocalImm`, not this. Leaving it as a hand-off costs a switch back to the
            // interpreter on every single return, which at 53.1M calls is one full interpreter
            // entry per call.
            if (!needsInterpreter && candidate.op == OpCode::Call && candidate.a >= 0 &&
                static_cast<std::size_t>(candidate.a) < module.functions.size()) {
                // An external call is a hand-off only when it cannot be emitted. When it
                // can, it is an ordinary call instruction and nothing here applies -- which
                // is what lets a wrapper like `hashSetIntAdd` compile at all.
                const Function& target =
                    module.functions[static_cast<std::size_t>(candidate.a)];
                needsInterpreter = target.isExternal() &&
                                   inlineableExternal(module, candidate.a, vm) == nullptr;
            }
            if (!needsInterpreter) {
                continue;
            }
            // Walk back to the nearest instruction that starts with an empty stack. A
            // jump target in between ends the search: another path arrives there, so
            // stepping over it would change what that path executes.
            std::size_t at = i;
            bool found = false;
            while (true) {
                if (depthAt[at] == 0) {
                    found = true;
                    break;
                }
                if (at == 0 || labels[at] != kNoLabel) {
                    break;
                }
                --at;
            }
            if (!found) {
                whyNot = "in '" + function.name + "': needs the interpreter at " +
                         std::to_string(i) +
                         " and no empty-stack instruction precedes it";
                return nullptr;
            }
            if (bailIp == std::numeric_limits<std::size_t>::max() || at < bailIp) {
                bailIp = at;
                //  `i`, not `at`: `at` is where the hand-off has to happen (an instruction
                //  that starts with an empty stack), and the reason it happens is `i`. Naming
                //  `at` reported "CONST_STR" for a function blocked by an `atoi` two
                //  instructions later, which is worse than no message.
                firstBailInstruction = i;
            }
        }
        // Handing over at the first instruction would compile a prologue and nothing
        // else, which is the interpreter's work plus the cost of compiling it.
        if (bailIp == 0) {
            // Name the instruction. "needs the interpreter at its first instruction" is true
            // of every refusal in this state and answers none of the question a reader has,
            // which is what to change. The opcode at ip 0 is the answer -- `CONCAT`, a
            // `BUILTIN` this level does not inline, a `CALL` to a `library` function.
            bailIp = std::numeric_limits<std::size_t>::max();
            std::string offender;
            if (firstBailInstruction < function.code.size()) {
                const Instruction& blocker = function.code[firstBailInstruction];
                offender = " (" + std::string(opCodeName(blocker.op)) + " at " +
                           std::to_string(firstBailInstruction);
                if (blocker.op == OpCode::Builtin) {
                    offender += ", builtin '" +
                                std::string(builtinName(static_cast<Builtin>(blocker.a))) + "'";
                }
                offender += ")";
            }
            whyNot = "in '" + function.name +
                     "': the first instruction needs the interpreter" + offender +
                     "; move it out of the function or after the hot code";
            return nullptr;
        }
    }

    // Reported so a caller can decide whether this function may be called inline: a body
    // that can hand over to the interpreter has to be finished by it, which the inline
    // sequence does not do.
    //  `--stats-jit`: one increment at the entry, so the report can say how many times a
    //  function was actually entered. This is the only way to count an inline call -- a
    //  compiled caller reaches the entry through an immediate, never through `entryFor` --
    //  and it is emitted only when the report was asked for, so a normal run pays nothing.
    if (cache != nullptr) {
        if (std::uint64_t* counter = cache->counterSlot(
                static_cast<std::size_t>(&function - module.functions.data()))) {
            assembler.movImmAddress(kTmp1, counter);
            assembler.mov(kTmp2, mem(kTmp1, 0), Width::Qword);
            assembler.addImm(kTmp2, 1, Width::Qword);
            assembler.mov(mem(kTmp1, 0), kTmp2, Width::Qword);
        }
    }
    if (hasBail != nullptr) {
        *hasBail = bailIp != std::numeric_limits<std::size_t>::max();
    }
    if (layout != nullptr) {
        layout->bailIp = bailIp;
        //  Instructions that produced code. The hand-off itself is lowered as a return, so it
        //  counts; everything from there on does not, which is the number the OSR argument
        //  turns on.
        layout->lowered = bailIp == std::numeric_limits<std::size_t>::max() ? codeSize
                                                                          : bailIp + 1;
    }

    std::size_t depth = 0;
    std::string refusal;
    bool emittedReturn = false;
    // Which jump targets have been bound. An early hand-off to the interpreter leaves
    // targets past it unbound, and `finalize` rejects a block with an unbound label.
    std::vector<bool> labelBound(codeSize, false);

    auto pushA = [&]() {
        if (depth >= kMaxValueSlots) {
            refusal = "expression stack deeper than the JIT supports";
            return false;
        }
        assembler.mov(mem(Reg::Rsp, slotOffset(depth)), kRegA);
        ++depth;
        return true;
    };

    /// Leaves the address of `frame + offset` in kTmp1, or jumps to `slow` when the slot
    /// straddles a page boundary and the address cannot be formed from a pinned page.
    ///
    /// Clobbers rax, r10 and r11 -- every scratch register there is. A caller that needs a
    /// value to survive has to park it in the scratch slot; keeping it in a register is
    /// what made `i++` store 0xFFFF, the mask this uses, instead of the value.
    ///
    /// The promoted slot skips all of it. `promotedOffset` is the one slot whose address the
    /// prologue resolved into `rbp` -- see the note there -- so reaching it is a test and a
    /// move, and the test fails only when that slot straddled a page boundary.
    auto emitSlotAddress = [&](std::int32_t offset, unsigned bits,
                               X64Assembler::Label slow) {
        if (!pinPages) {
            // No table to consult for this frame. The caller's `slow` path is the bridge,
            // which resolves the address the way the interpreter does.
            assembler.jmp(slow);
            return;
        }
        if (offset == promotedOffset) {
            assembler.test(Reg::Rbp, Reg::Rbp, Width::Qword);
            assembler.jcc(Cond::Equal, slow);
            assembler.mov(kTmp1, Reg::Rbp);
            return;
        }
        if (usesSecondSlot && offset == secondPromotedOffset) {
            assembler.test(Reg::Rdi, Reg::Rdi, Width::Qword);
            assembler.jcc(Cond::Equal, slow);
            assembler.mov(kTmp1, Reg::Rdi);
            return;
        }
        if (usesThirdSlot && offset == thirdPromotedOffset) {
            assembler.test(Reg::Rsi, Reg::Rsi, Width::Qword);
            assembler.jcc(Cond::Equal, slow);
            assembler.mov(kTmp1, Reg::Rsi);
            return;
        }
        if (usesFourthSlot && offset == fourthPromotedOffset) {
            assembler.test(Reg::R15, Reg::R15, Width::Qword);
            assembler.jcc(Cond::Equal, slow);
            assembler.mov(kTmp1, Reg::R15);
            return;
        }
        const unsigned bytes = (bits + 7) / 8;
        if (usesFourthSlot) {
            //  `r15` is a slot address here, not the page offset. Recomputing the offset is
            //  `mov` plus `and` -- two instructions, and the second is an immediate -- which is
            //  the whole price of the fourth slot.
            //
            //  `baseAddress` is a function of the frame, not of this instruction, so the value
            //  is the same one the prologue would have computed. `resolvePromoted` computes it
            //  for itself when a slot straddles a page; this is the same two instructions.
            assembler.mov(kTmp1, kRegBase);
            assembler.andImm(kTmp1, 0xFFFF);
            assembler.addImm(kTmp1, offset);
        } else {
            assembler.lea(kTmp1, mem(kRegPageOffset, offset));
        }
        assembler.mov(kTmp2, kTmp1);
        assembler.movImm(kRegA, Width::Qword, 0xFFFF);
        assembler.and_(kTmp2, kRegA, Width::Qword);
        assembler.shr(kTmp1, 16, Width::Qword);
        assembler.mov(kTmp1, memIndex(Reg::Rsp, kTmp1, 8,
                                     static_cast<std::int32_t>(kPageTableOffset)));
        assembler.cmpImm(kTmp2, static_cast<std::int32_t>(65536 - bytes));
        assembler.jcc(Cond::Above, slow);
        assembler.lea(kTmp1, memIndex(kTmp1, kTmp2, 1, 0));
    };

    /// Emits the function's return: the value in `valueSlot` (when `hasResult`) delivered to
    /// the caller.
    ///
    /// Two ways out, and the fast one is why this exists. A compiled caller passes a
    /// `resultSlot` in the setup it hands over -- a native slot of its own -- and then the
    /// return is one store. Without it the return goes through `jitbridge::returnToCaller`,
    /// which pops the frame and pushes a 32-byte `Value` onto the interpreter's stack so that
    /// the caller can immediately pop it again. At 53.1M calls that round trip is the last
    /// per-call C++ entry left.
    ///
    /// The setup is re-read here rather than kept in a register: it lives at a fixed offset in
    /// this frame for the whole body, and every register is spoken for.
    auto emitReturn = [&](bool hasResult, std::size_t valueSlot) {
        auto general = assembler.newLabel();
        assembler.mov(kTmp1, mem(Reg::Rsp, arg5Offset),
                      Width::Qword);
        assembler.test(kTmp1, kTmp1, Width::Qword);
        assembler.jcc(Cond::Equal, general);
        assembler.mov(kTmp2, mem(kTmp1, 16), Width::Qword);   // setup->resultSlot
        assembler.test(kTmp2, kTmp2, Width::Qword);
        assembler.jcc(Cond::Equal, general);
        if (hasResult) {
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(valueSlot)));
            assembler.mov(mem(kTmp2, 0), kRegA, Width::Qword);
        }
        // The frame stays: the caller pops it, because only it can tell a normal return from
        // a bail into the interpreter.
        assembler.movImm(kRegA, Width::Qword, 1);
        assembler.jmp(failureExit);

        assembler.bind(general);
        if (hasResult) {
            assembler.mov(kArg3, mem(Reg::Rsp, slotOffset(valueSlot)));
        } else {
            assembler.movImm(kArg3, Width::Qword, 0);
        }
        assembler.mov(kArg1, kRegProcess);
        assembler.movImm(kArg2, Width::Dword, hasResult ? 1 : 0);
        {
            // 0 integer, 1 pointer, 2 double. The last one is what keeps an interpreted
            // caller from reading a compiled method's `double` result as its bit pattern.
            int kind = 0;
            if (function.returnMemType >= 0 &&
                static_cast<std::size_t>(function.returnMemType) < module.memTypes.size()) {
                const MemType& returned =
                    module.memTypes[static_cast<std::size_t>(function.returnMemType)];
                if (returned.isFloat()) {
                    kind = 2;
                } else if (returned.isPtr()) {
                    kind = 1;
                }
            }
            // An aggregate result is an address, whatever the aggregate's own type is, and
            // has to arrive tagged as one. `readString` accepts only `Addr` and `Ptr` and
            // returns the empty string for anything else -- so `print(at(s, 2))` printed
            // nothing at all while `string t = at(s, 2); print(t);` worked, because the
            // second form's value came from a slot rather than from this return path.
            //
            // Not hypothetical: the comment on `readString` records the same failure from
            // when a call returning a string was mis-tagged the other way.
            if (function.returnsAggregate) {
                kind = 1;
            }
            assembler.movImm(kArg4, Width::Dword, kind);
        }
        assembler.callAbsolute(
            reinterpret_cast<const void*>(&jitbridge::pushReturnValue));
        assembler.movImm(kRegA, Width::Qword, 1);
        assembler.jmp(failureExit);
    };

    auto emitHelperLoad = [&](std::int32_t offset, int typeIndex,
                              std::size_t targetSlot) {
        assembler.mov(kArg1, kRegVm);
        assembler.lea(kArg2, mem(kRegBase, offset));
        assembler.movImm(kArg3, Width::Dword, typeIndex);
        assembler.lea(kArg4, mem(Reg::Rsp, slotOffset(targetSlot)));
        assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::loadSlot));
        assembler.test(kRegA, kRegA, Width::Byte);
        assembler.jcc(Cond::Equal, failureExit);
    };

    /// Charges the runaway-loop budget once per chunk instead of once per iteration: a
    /// decremented frame slot, one predictable branch, and a call only every 4096 loops.
    /// The interpreter charges one per instruction, which a compiled loop cannot afford;
    /// this keeps the same guard at a fixed cost per iteration.
    auto emitBudgetTick = [&]() {
        assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(kBudgetSlot)));
        assembler.subImm(kRegA, 1);
        assembler.mov(mem(Reg::Rsp, slotOffset(kBudgetSlot)), kRegA);
        auto enough = assembler.newLabel();
        assembler.test(kRegA, kRegA, Width::Byte);
        assembler.jcc(Cond::NotEqual, enough);
        assembler.movImm(kRegA, Width::Dword, kBudgetChunk);
        assembler.mov(mem(Reg::Rsp, slotOffset(kBudgetSlot)), kRegA);
        assembler.mov(kArg1, kRegVm);
        assembler.movImm(kArg2, Width::Qword, kBudgetChunk);
        assembler.callAbsolute(
            reinterpret_cast<const void*>(&jitbridge::consumeBudget));
        assembler.test(kRegA, kRegA, Width::Byte);
        assembler.jcc(Cond::NotEqual, budgetExit);
        assembler.bind(enough);
    };

    /// Loads `frame + offset` at the type's width into kRegA, honouring the declared sign.
    auto emitScalarLoad = [&](std::int32_t offset, unsigned bits, bool isUnsigned,
                              X64Assembler::Label slow) {
        emitSlotAddress(offset, bits, slow);
        const Width width = widthOfBits(bits);
        if (width == Width::Qword) {
            assembler.mov(kRegA, mem(kTmp1, 0), Width::Qword);
        } else if (isUnsigned) {
            assembler.movzx(kRegA, mem(kTmp1, 0), width);
        } else {
            assembler.movsx(kRegA, mem(kTmp1, 0), width);
        }
    };

    //  The loop target: past the entry counter and past every prologue instruction.
    assembler.bind(functionBody);

    for (std::size_t ip = 0; ip < codeSize && refusal.empty(); ++ip) {
        if (labels[ip] != kNoLabel) {
            assembler.bind(labels[ip]);
            labelBound[ip] = true;
        }
        // Everything from here on is the interpreter's, so this is a return as far as the
        // compiled body is concerned: emit the hand-off and stop lowering. Instructions
        // past this point may not even have a known stack depth, which is why they must
        // not be reached by falling through.
        if (ip == bailIp) {
            assembler.mov(kArg1, kRegProcess);
            assembler.movImm(kArg2, Width::Qword, static_cast<std::int64_t>(ip));
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::bailToInterpreter));
            assembler.movImm(kRegA, Width::Dword, 3);
            assembler.jmp(failureExit);
            emittedReturn = true;
            break;
        }
        if (depthAt[ip] < 0) {
            continue;   // unreachable, or past an instruction whose effect is unknown
        }
        depth = static_cast<std::size_t>(depthAt[ip]);

        const Instruction& inst = function.code[ip];
        switch (inst.op) {
        case OpCode::ConstInt: {
            if (inst.a < 0 ||
                static_cast<std::size_t>(inst.a) >= function.constants.size()) {
                refusal = "constant index out of range";
                break;
            }
            const Value& value = function.constants[static_cast<std::size_t>(inst.a)];
            if (value.tag() == Value::Tag::Float) {
                refusal = "floating point constant";
                break;
            }
            const Int128 raw = value.asInt();
            if (raw < std::numeric_limits<std::int64_t>::min() ||
                raw > std::numeric_limits<std::int64_t>::max()) {
                refusal = "constant wider than 64 bits";
                break;
            }
            assembler.movImm(kRegA, Width::Qword, static_cast<std::int64_t>(raw));
            pushA();
            break;
        }

        case OpCode::ConstFloat: {
            // A floating point constant, pushed as its bit pattern.
            //
            // The push is the same as `CONST_INT` at the same width: a slot is eight
            // bytes and an `f64` fills it exactly, so the double goes in as the integer
            // its bits spell. Copying rather than converting is what makes the tiers
            // agree -- converting to a narrower type and back would round, and a program
            // that prints a constant would then differ between interpreting and compiling.
            //
            // This was a hand-off point, which meant any function containing a float
            // literal ran interpreted from its first instruction. Since a literal is
            // usually the first thing a float loop touches, the whole function was
            // refused: the double benchmark measured 231 ms interpreted against 235 ms
            // compiled, which is not a slow path but an absent one.
            if (inst.a < 0 ||
                static_cast<std::size_t>(inst.a) >= function.constants.size()) {
                refusal = "constant index out of range";
                break;
            }
            const Value& value = function.constants[static_cast<std::size_t>(inst.a)];
            const double numeric = value.asFloat();
            std::uint64_t bits = 0;
            static_assert(sizeof(bits) == sizeof(numeric), "a value slot is eight bytes");
            std::memcpy(&bits, &numeric, sizeof(bits));
            assembler.movImm(kRegA, Width::Qword, static_cast<std::int64_t>(bits));
            if (!pushA()) {
                break;
            }
            break;
        }

        case OpCode::Trap: {
            // An explicit trap -- an out-of-bounds index, a failed assertion. The message has
            // to match the interpreter's character for character, so the bridge builds it from
            // the same two pieces the interpreter uses.
            assembler.movImmAddress(kArg1, &function);
            assembler.mov(kArg2, kRegError);
            assembler.movImm(kArg3, Width::Dword, inst.a);
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::raiseTrap));
            assembler.movImm(kRegA, Width::Qword, 0);
            assembler.jmp(failureExit);
            emittedReturn = true;
            break;
        }

        case OpCode::GlobalAddr: {
            // The address of a global. Both halves of it are compile-time constants -- the
            // globals live at a fixed base and each has a fixed offset -- so this is a
            // constant push, and the load that follows goes through the pointer path, which
            // creates the page on first touch exactly as the interpreter does.
            if (inst.a < 0 || static_cast<std::size_t>(inst.a) >= module.globals.size()) {
                refusal = "invalid global index";
                break;
            }
            assembler.movImm(kRegA, Width::Qword,
                             static_cast<std::int64_t>(
                                 VM::kGlobalBase +
                                 module.globals[static_cast<std::size_t>(inst.a)].offset));
            if (!pushA()) {
                break;
            }
            break;
        }

        case OpCode::ConstStr: {
            // The string table is laid out once, by `prepare()`, and never moves -- so
            // this is a lookup, not an allocation, and the address stays valid for as
            // long as the process runs. The helper returns the same descriptor address
            // the interpreter's CONST_STR pushes, which is what keeps the two paths from
            // disagreeing about where a literal lives.
            //
            // Refusing this opcode is what kept most real programs out of the JIT: a
            // single string in a function -- an unused label, a format for a message --
            // sent the whole function back to the interpreter, and compilation is all or
            // nothing per function. It was the most common refusal by a wide margin.
            if (inst.a < 0 ||
                static_cast<std::size_t>(inst.a) >= module.strings.size()) {
                refusal = "string index out of range";
                break;
            }
            if (depth >= kMaxValueSlots) {
                refusal = "expression stack deeper than the JIT supports";
                break;
            }
            assembler.mov(kArg1, kRegVm);
            assembler.movImm(kArg2, Width::Dword, inst.a);
            assembler.lea(kArg3, mem(Reg::Rsp, slotOffset(depth)));
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::constantString));
            assembler.test(kRegA, kRegA, Width::Byte);
            assembler.jcc(Cond::Equal, failureExit);
            ++depth;
            break;
        }

        case OpCode::MemZero: {
            // Pops a destination and zeroes `a` bytes through it, exactly as the
            // interpreter does -- including its null check, which applies only when there
            // is something to write. Zeroing nothing is a no-op, so that case emits no
            // code at all rather than a call that would return immediately.
            //
            // This matters more than it looks: declaring `string s = "...";` zeroes the
            // local's slot before storing, so a function whose only string is an unused
            // label needs both this and CONST_STR to compile. With CONST_STR done and this
            // missing, the refusal merely moved one opcode along.
            const std::int32_t bytes = inst.a > 0 ? inst.a : 0;
            if (depth < 1) {
                refusal = "stack underflow in MEM_ZERO";
                break;
            }
            --depth;
            if (bytes == 0) {
                break;
            }
            assembler.mov(kArg2, mem(Reg::Rsp, slotOffset(depth)));
            assembler.test(kArg2, kArg2, Width::Qword);
            assembler.jcc(Cond::Equal, nullExit);
            assembler.mov(kArg1, kRegVm);
            assembler.movImm(kArg3, Width::Qword, bytes);
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::zeroThroughPointer));
            break;
        }

        case OpCode::MemCopy: {
            // `destination` was pushed first, so it sits one slot below the top. Both
            // addresses get the interpreter's null check before anything is written --
            // order matters, because the interpreter rejects the pair before it copies.
            const std::int32_t bytes = inst.a > 0 ? inst.a : 0;
            if (depth < 2) {
                refusal = "stack underflow in MEM_COPY";
                break;
            }
            if (bytes == 0) {
                depth -= 2;
                break;
            }
            assembler.mov(kArg2, mem(Reg::Rsp, slotOffset(depth - 1)));
            assembler.mov(kArg3, mem(Reg::Rsp, slotOffset(depth - 2)));
            assembler.test(kArg2, kArg2, Width::Qword);
            assembler.jcc(Cond::Equal, nullExit);
            assembler.test(kArg3, kArg3, Width::Qword);
            assembler.jcc(Cond::Equal, nullExit);
            assembler.mov(kArg1, kRegVm);
            assembler.movImm(kArg4, Width::Qword, bytes);
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::copyThroughPointers));
            depth -= 2;
            break;
        }

        case OpCode::StrCmp:
        case OpCode::StrEq: {
            //  Both operands are addresses of 16 byte `{ptr, len}` descriptors. The comparison
            //  needs the bytes those point at, which live in VM memory, so it goes out to the
            //  bridge -- the interpreter's own definition, reached rather than reimplemented.
            if (depth < 2) {
                refusal = "stack underflow in STR_CMP";
                break;
            }
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, mem(Reg::Rsp, slotOffset(depth - 2)));
            assembler.mov(kArg3, mem(Reg::Rsp, slotOffset(depth - 1)));
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::compareStringsAt));
            --depth;
            if (inst.op == OpCode::StrEq) {
                //  (handled below)
                //  `STR_EQ` yields a bool, so the sign of the comparison is folded here
                //  rather than being another bridge call.
                assembler.test(kRegA, kRegA, Width::Dword);
                assembler.setcc(Cond::Equal, kRegA);
                assembler.movzx(kRegA, kRegA, Width::Byte);
            } else {
                //  The bridge returns an `int`, so only `eax` is defined; the slot is eight
                //  bytes. Without this the upper half is whatever the call left there, and a
                //  `-1` arrives as a large positive number -- `<` on two strings answered
                //  false for `"abc" < "abd"` while the interpreter answered true.
                assembler.movsxd(kRegA, kRegA);
            }
            assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
            break;
        }

        // `pow` is a loop with overflow checks and three trap kinds -- `IntegerOverflow`,
        // `DivisionByZero` is not one of them, `NegativeExponent` is. Emitting that here
        // would be a second implementation of a rule that must not have two, so the
        // instruction goes out to the interpreter's own `computeBinary` through a bridge.
        // Measured at 74 ns interpreted against 20 ns here, because the loop itself was
        // never the cost: the hand-off was.
        case OpCode::Pow: {
            const IntInfo info = intInfoOf(module, inst.a);
            if (!info.supported || info.isFloat) {
                refusal = "exponentiation on a type the JIT does not inline";
                break;
            }
            if (depth < 2) {
                refusal = "stack underflow in exponentiation";
                break;
            }
            //  Seven arguments: vm, opcode, type, lhs, rhs, out, error. Four in registers,
            //  three on the stack behind 32 bytes of shadow space; 64 keeps rsp 16-aligned.
            constexpr std::int32_t kPowBytes = 64;
            assembler.subImm(Reg::Rsp, kPowBytes);
            assembler.mov(kArg1, kRegVm);
            assembler.movImm(kArg2, Width::Dword, static_cast<int>(OpCode::Pow));
            assembler.movImm(kArg3, Width::Dword, inst.a);
            assembler.mov(kArg4, mem(Reg::Rsp, static_cast<std::int32_t>(
                                                 slotOffset(depth - 2)) + kPowBytes));
            assembler.mov(kRegA, mem(Reg::Rsp, static_cast<std::int32_t>(
                                                  slotOffset(depth - 1)) + kPowBytes));
            assembler.mov(mem(Reg::Rsp, 32), kRegA);
            //  `out` is the *merged* slot -- where the first operand was -- not the top: the
            //  instruction pops two and pushes one, so the result has to land one slot lower
            //  than the operand the bridge just read. Writing it through the pointer is what
            //  makes the result independent of the return value, which is only a flag here.
            assembler.lea(kRegA, mem(Reg::Rsp, static_cast<std::int32_t>(
                                                 slotOffset(depth - 2)) + kPowBytes));
            assembler.mov(mem(Reg::Rsp, 40), kRegA);
            assembler.mov(mem(Reg::Rsp, 48), kRegError);
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::binaryOp));
            assembler.addImm(Reg::Rsp, kPowBytes);
            assembler.test(kRegA, kRegA, Width::Byte);
            assembler.jcc(Cond::Equal, failureExit);
            --depth;
            break;
        }

        // Two addresses and a length, compared in VM memory. The interpreter's `equalBytes`
        // reads the page table, so this cannot be an inline `repe cmpsb` on the slots.
        case OpCode::MemEq: {
            if (depth < 2) {
                refusal = "stack underflow in MEM_EQ";
                break;
            }
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, mem(Reg::Rsp, slotOffset(depth - 2)));
            assembler.mov(kArg3, mem(Reg::Rsp, slotOffset(depth - 1)));
            assembler.movImm(kArg4, Width::Qword, inst.a);
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::equalBytesAt));
            assembler.movzx(kRegA, kRegA, Width::Byte);
            --depth;
            assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
            break;
        }

        // String concatenation: render both operands, join, allocate in the arena. The
        // rendering depends on the memtype codes in `b` and `a`, which is exactly what a
        // compiled slot does not carry, so the codes travel with the call and the work
        // happens in `concatValues` -- the interpreter's own implementation.
        case OpCode::Concat: {
            if (depth < 2) {
                refusal = "stack underflow in CONCAT";
                break;
            }
            constexpr std::int32_t kConcatBytes = 48;
            assembler.subImm(Reg::Rsp, kConcatBytes);
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kRegProcess);
            assembler.mov(kArg3, mem(Reg::Rsp, static_cast<std::int32_t>(
                                                 slotOffset(depth - 2)) + kConcatBytes));
            assembler.mov(kArg4, mem(Reg::Rsp, static_cast<std::int32_t>(
                                                 slotOffset(depth - 1)) + kConcatBytes));
            assembler.movImm(kRegA, Width::Dword, inst.b);
            assembler.mov(mem(Reg::Rsp, 32), kRegA);
            assembler.movImm(kRegA, Width::Dword, inst.a);
            assembler.mov(mem(Reg::Rsp, 40), kRegA);
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::concatStrings));
            assembler.addImm(Reg::Rsp, kConcatBytes);
            //  A zero descriptor is the arena running out, which the interpreter reports as
            //  an allocation failure. Zero is also a valid tag for nothing else here.
            assembler.test(kRegA, kRegA, Width::Qword);
            assembler.jcc(Cond::Equal, arenaExit);
            --depth;
            assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
            break;
        }

        case OpCode::LoadLocal: {
            const IntInfo info = intInfoOf(module, inst.b & 0xFF);
            if (!info.supported) {
                refusal = "local variable of a type the JIT does not inline";
                break;
            }
            if (depth >= kMaxValueSlots) {
                refusal = "expression stack deeper than the JIT supports";
                break;
            }
            auto slow = assembler.newLabel();
            auto done = assembler.newLabel();
            emitScalarLoad(inst.a, info.bits, info.isUnsigned, slow);
            assembler.mov(mem(Reg::Rsp, slotOffset(depth)), kRegA);
            assembler.jmp(done);
            assembler.bind(slow);
            emitHelperLoad(inst.a, inst.b & 0xFF, depth);
            assembler.bind(done);
            ++depth;
            break;
        }

        case OpCode::StoreLocal: {
            const IntInfo info = intInfoOf(module, inst.b & 0xFF);
            if (!info.supported) {
                refusal = "local variable of a type the JIT does not inline";
                break;
            }
            if (depth == 0) {
                refusal = "stack underflow in STORE_LOCAL";
                break;
            }
            // The value is always the top of stack. With the keep bit set it also stays
            // there afterwards, so only the bookkeeping differs -- reading from an
            // already-decremented slot instead stored an empty one, which is how `a++`
            // came out as 1 rather than 7.
            const bool keepValue = (inst.b & 0x100) != 0;
            const std::size_t valueSlot = depth - 1;
            if (!keepValue) {
                --depth;
            }
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(valueSlot)));
            assembler.mov(mem(Reg::Rsp, slotOffset(kScratchSlot)), kRegA);

            auto slow = assembler.newLabel();
            auto done = assembler.newLabel();
            emitSlotAddress(inst.a, info.bits, slow);
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(kScratchSlot)));
            assembler.mov(mem(kTmp1, 0), kRegA, widthOfBits(info.bits));
            assembler.jmp(done);
            assembler.bind(slow);
            assembler.mov(kArg1, kRegVm);
            assembler.lea(kArg2, mem(kRegBase, inst.a));
            assembler.movImm(kArg3, Width::Dword, inst.b & 0xFF);
            assembler.mov(kArg4, mem(Reg::Rsp, slotOffset(valueSlot)));
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::storeSlot));
            assembler.test(kRegA, kRegA, Width::Byte);
            assembler.jcc(Cond::Equal, failureExit);
            assembler.bind(done);
            break;
        }

        case OpCode::DerefLocal: {
            // A frame slot holding a pointer, then a load through it: how an array
            // element reaches its value, so it is on the hot path of anything indexing a
            // local array.
            const IntInfo info = intInfoOf(module, inst.b);
            if (!info.supported) {
                refusal = "array element of a type the JIT does not inline";
                break;
            }
            if (depth >= kMaxValueSlots) {
                refusal = "expression stack deeper than the JIT supports";
                break;
            }
            // The pointer itself lives in a frame slot, so it uses the pinned page path.
            auto slowPointer = assembler.newLabel();
            auto afterPointer = assembler.newLabel();
            emitSlotAddress(inst.a, 64, slowPointer);
            assembler.mov(kTmp2, mem(kTmp1, 0), Width::Qword);
            assembler.jmp(afterPointer);
            assembler.bind(slowPointer);
            assembler.mov(kArg1, kRegVm);
            assembler.lea(kArg2, mem(kRegBase, inst.a));
            assembler.lea(kArg3, mem(Reg::Rsp, slotOffset(depth)));
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::readRaw64));
            assembler.test(kRegA, kRegA, Width::Byte);
            assembler.jcc(Cond::Equal, failureExit);
            assembler.mov(kTmp2, mem(Reg::Rsp, slotOffset(depth)));
            assembler.bind(afterPointer);

            assembler.test(kTmp2, kTmp2);
            assembler.jcc(Cond::Equal, nullExit);
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kTmp2);
            assembler.movImm(kArg3, Width::Dword, inst.b);
            assembler.lea(kArg4, mem(Reg::Rsp, slotOffset(depth)));
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::loadThroughPointer));
            assembler.test(kRegA, kRegA, Width::Byte);
            //  The helper returns only a bool, so name the reason here; without this the
            //  branch exits with an empty message and the run looks like it succeeded.
            auto accessOk = assembler.newLabel();
            assembler.jcc(Cond::NotEqual, accessOk);
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kRegError);
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::nameMemoryFailure));
            assembler.jmp(failureExit);
            assembler.bind(accessOk);
            ++depth;
            break;
        }

        // -- the fused forms ------------------------------------------------
        //
        // Each is `int32` only, because that is all the optimizer fuses into them. The
        // lowering therefore does not carry a memType for the arithmetic: a 32-bit load, a
        // 32-bit width check, and a 32-bit store are what the interpreter does here too.
        //
        // These four exist because without them the JIT could not compile anything the
        // optimizer had touched, which is backwards -- `-O2` is what makes bytecode worth
        // compiling. `CompareBranch` is still handed to the interpreter: it carries any
        // memType, including floats and pointers, and getting its arithmetic right is a
        // separate piece of work from getting these four right.

        case OpCode::CopyLocal: {
            // `LOAD_LOCAL b; STORE_LOCAL a keep`: read a slot, write a slot, push the value.
            const std::int32_t source = inst.b;
            const std::int32_t destination = inst.a;
            auto slow = assembler.newLabel();
            auto done = assembler.newLabel();
            emitSlotAddress(source, 32, slow);
            assembler.mov(kRegA, mem(kTmp1, 0), Width::Dword);
            assembler.movsxd(kRegA, kRegA);
            assembler.mov(mem(Reg::Rsp, slotOffset(kScratchSlot)), kRegA);
            emitSlotAddress(destination, 32, slow);
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(kScratchSlot)));
            assembler.mov(mem(kTmp1, 0), kRegA, Width::Dword);
            assembler.jmp(done);
            assembler.bind(slow);
            assembler.mov(kArg1, kRegVm);
            assembler.lea(kArg2, mem(kRegBase, destination));
            assembler.movImm(kArg3, Width::Dword, memTypeForInt32(module));
            assembler.mov(kArg4, mem(Reg::Rsp, slotOffset(kScratchSlot)));
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::storeSlot));
            assembler.test(kRegA, kRegA, Width::Byte);
            assembler.jcc(Cond::Equal, failureExit);
            assembler.bind(done);
            if (!pushA()) {
                break;
            }
            break;
        }

        case OpCode::AddSubLocalImm: {
            const std::int32_t index = addSubLocal::constantOf(inst.b);
            if (index < 0 || static_cast<std::size_t>(index) >= function.constants.size()) {
                refusal = "constant index out of range";
                break;
            }
            const Int128 raw = function.constants[static_cast<std::size_t>(index)].asInt();
            if (raw < std::numeric_limits<std::int32_t>::min() ||
                raw > std::numeric_limits<std::int32_t>::max()) {
                refusal = "constant wider than the fused form can hold";
                break;
            }
            // Two paths, because a slot that straddles a page boundary cannot be addressed
            // directly. The fast path is a load, an add and a store; the slow one asks the
            // interpreter's own reader, and both converge before the push.
            //
            // The `slow` label must be bound even though the fast path is what nearly every
            // execution takes: `emitSlotAddress` emits a conditional jump to it, and an
            // unbound label makes the assembler refuse to finalise the whole function. That
            // is what "the assembler could not produce executable code" meant for three
            // functions in this suite -- a missing `bind`, not a missing instruction.
            auto slow = assembler.newLabel();
            auto done = assembler.newLabel();
            emitScalarLoad(inst.a, 32, /*isUnsigned=*/false, slow);
            assembler.movImm(kTmp1, Width::Qword, static_cast<std::int64_t>(raw));
            if (addSubLocal::isSubtract(inst.b)) {
                assembler.sub(kRegA, kTmp1, Width::Qword);
            } else {
                assembler.add(kRegA, kTmp1, Width::Qword);
            }
            // Two `int32` operands cannot overflow 64 bits, so the width check is the
            // overflow check: it traps exactly where `__builtin_add_overflow` would.
            emitWidthCheck(assembler, trapExit, 32);
            assembler.jmp(done);
            assembler.bind(slow);
            emitHelperLoad(inst.a, memTypeForInt32(module), depth);
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth)));
            assembler.movImm(kTmp1, Width::Qword, static_cast<std::int64_t>(raw));
            if (addSubLocal::isSubtract(inst.b)) {
                assembler.sub(kRegA, kTmp1, Width::Qword);
            } else {
                assembler.add(kRegA, kTmp1, Width::Qword);
            }
            emitWidthCheck(assembler, trapExit, 32);
            assembler.bind(done);
            if (!pushA()) {
                break;
            }
            break;
        }

        case OpCode::CmpLocalImm: {
            const std::int32_t index = compareLocal::constantOf(inst.b);
            if (index < 0 || static_cast<std::size_t>(index) >= function.constants.size()) {
                refusal = "constant index out of range";
                break;
            }
            const Int128 raw = function.constants[static_cast<std::size_t>(index)].asInt();
            if (raw < std::numeric_limits<std::int32_t>::min() ||
                raw > std::numeric_limits<std::int32_t>::max()) {
                refusal = "constant wider than the fused form can hold";
                break;
            }
            // Straddling slots take the interpreter's reader, then converge on the same
            // compare-and-branch. See the note in `AddSubLocalImm`: the `slow` label has to
            // be bound or nothing in the function can be finalised.
            // The slot comes out of `b`, not `a`: this instruction is a branch, so `a` is the
            // target like every other branch. Reading `a` as the slot compiled a comparison
            // against whatever local happened to live at the *target index* -- for
            // `ternary_check` that was a neighbouring variable holding 5, so `-1 > 0` came out
            // true and the false arm was unreachable.
            const std::int32_t slot = compareLocal::slotOf(inst.b);
            auto slow = assembler.newLabel();
            auto compared = assembler.newLabel();
            emitScalarLoad(slot, 32, /*isUnsigned=*/false, slow);
            assembler.movImm(kTmp1, Width::Qword, static_cast<std::int64_t>(raw));
            assembler.cmp(kRegA, kTmp1, Width::Qword);
            assembler.jmp(compared);
            assembler.bind(slow);
            // Into the scratch slot, not `depth`: a fused compare pushes nothing, so the slot
            // at `depth` is where a *different* path may be keeping a live value. Writing the
            // operand there clobbered one arm of a ternary, which is how `ternary_check` came
            // back with `expected 5, got 3`.
            emitHelperLoad(slot, memTypeForInt32(module), kScratchSlot);
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(kScratchSlot)));
            assembler.movImm(kTmp1, Width::Qword, static_cast<std::int64_t>(raw));
            assembler.cmp(kRegA, kTmp1, Width::Qword);
            assembler.bind(compared);
            const Cond cond = condFor(compareLocal::comparisonOf(inst.b),
                                      compareLocal::branchesOnTrue(inst.b),
                                      /*isUnsigned=*/false);
            assembler.jcc(cond, labels[static_cast<std::size_t>(inst.a)]);
            break;
        }

        case OpCode::CompareBranch: {
            const IntInfo info = intInfoOf(module, compareBranch::memTypeOf(inst.b));
            if (depth < 2) {
                refusal = "stack underflow in CMP_BRANCH";
                break;
            }
            const auto comparison = compareBranch::comparisonOf(inst.b);
            const bool onTrue = compareBranch::branchesOnTrue(inst.b);
            depth -= 2;
            if (info.isFloat) {
                // Scalar double comparison, with the interpreter's `computeBinary`
                // semantics: every ordered relation is false for an unordered pair, and
                // `!=` is true. `ucomisd` sets ZF=PF=CF=1 when unordered (and clears
                // OF/SF/AF), so `PF=1` is the unordered flag; `setno`/`jno` tests OF,
                // which is always clear here, and masked nothing.
                //
                // `!=` is the one relation that is true when unordered, so the parity
                // jump goes to the target instead of skipping it (on a true branch) and
                // is skipped before the ordered-false test (on a false branch).
                assembler.movsd(Xmm::Xmm0, mem(Reg::Rsp, slotOffset(depth)));
                assembler.movsd(Xmm::Xmm1, mem(Reg::Rsp, slotOffset(depth + 1)));
                assembler.ucomisd(Xmm::Xmm0, Xmm::Xmm1);
                const std::size_t target = labels[static_cast<std::size_t>(inst.a)];
                using Comparison = compareBranch::Comparison;
                Cond cc = Cond::Equal;
                switch (comparison) {
                case Comparison::Eq: cc = Cond::Equal; break;
                case Comparison::Ne: cc = Cond::NotEqual; break;
                case Comparison::Lt: cc = Cond::Below; break;
                case Comparison::Le: cc = Cond::BelowEqual; break;
                case Comparison::Gt: cc = Cond::Above; break;
                default: cc = Cond::AboveEqual; break;
                }
                const bool unorderedIsTrue = comparison == Comparison::Ne;
                if (onTrue) {
                    if (unorderedIsTrue) {
                        assembler.jcc(Cond::Parity, target);
                        assembler.jcc(cc, target);
                    } else {
                        auto skip = assembler.newLabel();
                        assembler.jcc(Cond::Parity, skip);
                        assembler.jcc(cc, target);
                        assembler.bind(skip);
                    }
                } else if (unorderedIsTrue) {
                    // Branching on false for `!=`: only an ordered equal pair is false.
                    auto skip = assembler.newLabel();
                    assembler.jcc(Cond::Parity, skip);
                    assembler.jcc(falseCcFor(comparison), target);
                    assembler.bind(skip);
                } else {
                    assembler.jcc(Cond::Parity, target);
                    assembler.jcc(falseCcFor(comparison), target);
                }
            } else {
                assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth)));
                assembler.mov(kTmp2, mem(Reg::Rsp, slotOffset(depth + 1)));
                assembler.cmp(kRegA, kTmp2, Width::Qword);
                assembler.jcc(condFor(comparison, onTrue, info.isUnsigned),
                              labels[static_cast<std::size_t>(inst.a)]);
            }
            break;
        }

        case OpCode::StepJump: {
            // `STEP_LOCAL; JUMP`: read a slot, step it by one, write it back, and branch --
            // the closing pair of every `for` loop.
            const std::int32_t slot = stepJump::slotOf(inst.b);
            const bool negative = stepJump::isNegative(inst.b);
            auto slow = assembler.newLabel();
            auto done = assembler.newLabel();
            emitScalarLoad(slot, 32, /*isUnsigned=*/false, slow);
            assembler.addImm(kRegA, negative ? -1 : 1, Width::Qword);
            emitWidthCheck(assembler, trapExit, 32);
            assembler.mov(mem(Reg::Rsp, slotOffset(kScratchSlot)), kRegA);
            emitSlotAddress(slot, 32, slow);
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(kScratchSlot)));
            assembler.mov(mem(kTmp1, 0), kRegA, Width::Dword);
            assembler.jmp(done);
            assembler.bind(slow);
            assembler.mov(kArg1, kRegVm);
            assembler.lea(kArg2, mem(kRegBase, slot));
            assembler.movImm(kArg3, Width::Dword, memTypeForInt32(module));
            assembler.mov(kArg4, mem(Reg::Rsp, slotOffset(kScratchSlot)));
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::storeSlot));
            assembler.test(kRegA, kRegA, Width::Byte);
            assembler.jcc(Cond::Equal, failureExit);
            assembler.bind(done);
            assembler.jmp(labels[static_cast<std::size_t>(inst.a)]);
            break;
        }

        case OpCode::StepLocal: {
            // `i++` as one instruction: read, add a small constant, write back.
            const int typeIndex = inst.b & 0xFF;
            const IntInfo info = intInfoOf(module, typeIndex);
            if (!info.supported) {
                refusal = "step on a type the JIT does not inline";
                break;
            }
            const std::int32_t delta = inst.b >> 8;
            auto slow = assembler.newLabel();
            auto done = assembler.newLabel();
            emitScalarLoad(inst.a, info.bits, info.isUnsigned, slow);
            assembler.addImm(kRegA, delta, Width::Qword);
            if (!info.isUnsigned) {
                assembler.jcc(Cond::Overflow, trapExit);
                emitWidthCheck(assembler, trapExit, info.bits);
            } else if (info.bits < 64) {
                assembler.movImm(kTmp1, Width::Qword,
                                 static_cast<std::int64_t>(
                                     (static_cast<std::uint64_t>(1) << info.bits) - 1));
                assembler.mov(kTmp2, kRegA);
                assembler.and_(kTmp2, kTmp1, Width::Qword);
                assembler.cmp(kTmp2, kRegA, Width::Qword);
                assembler.jcc(Cond::NotEqual, trapExit);
            }
            assembler.mov(mem(Reg::Rsp, slotOffset(kScratchSlot)), kRegA);
            emitSlotAddress(inst.a, info.bits, slow);
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(kScratchSlot)));
            assembler.mov(mem(kTmp1, 0), kRegA, widthOfBits(info.bits));
            assembler.jmp(done);
            assembler.bind(slow);
            // Straddling: let the interpreter do the whole step, then read it back.
            assembler.mov(kArg1, kRegVm);
            assembler.lea(kArg2, mem(kRegBase, inst.a));
            assembler.movImm(kArg3, Width::Dword, typeIndex);
            assembler.mov(kArg4, mem(Reg::Rsp, slotOffset(depth)));
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::loadSlot));
            assembler.bind(done);
            break;
        }

        case OpCode::Add: case OpCode::Sub: case OpCode::Mul:
        case OpCode::And: case OpCode::Or: case OpCode::Xor:
        case OpCode::Shl: case OpCode::Shr:
        case OpCode::Neg: case OpCode::Not: case OpCode::BitNot: {
            const IntInfo info = intInfoOf(module, inst.a);
            if (!info.supported) {
                refusal = "arithmetic on a type the JIT does not inline";
                break;
            }
            if (info.isFloat) {
                // Scalar double. One SSE instruction replaces what the interpreter does
                // through a helper: the two operands are already in stack slots as raw
                // bits, so they load into XMM registers, combine and store back.
                //
                // No width check follows. Every `double` is 64 bits and the arithmetic is
                // IEEE-754, so there is no range to enforce and no overflow to trap --
                // which is also why the result needs no truncation step.
                if (inst.op != OpCode::Add && inst.op != OpCode::Sub &&
                    inst.op != OpCode::Mul && inst.op != OpCode::Div) {
                    refusal = "floating point operation the JIT does not inline";
                    break;
                }
                if (depth < 2) {
                    refusal = "stack underflow in arithmetic";
                    break;
                }
                assembler.movsd(Xmm::Xmm0, mem(Reg::Rsp, slotOffset(depth - 2)));
                assembler.movsd(Xmm::Xmm1, mem(Reg::Rsp, slotOffset(depth - 1)));
                switch (inst.op) {
                case OpCode::Add: assembler.addsd(Xmm::Xmm0, Xmm::Xmm1); break;
                case OpCode::Sub: assembler.subsd(Xmm::Xmm0, Xmm::Xmm1); break;
                case OpCode::Mul: assembler.mulsd(Xmm::Xmm0, Xmm::Xmm1); break;
                default: assembler.divsd(Xmm::Xmm0, Xmm::Xmm1); break;
                }
                --depth;
                assembler.movsd(mem(Reg::Rsp, slotOffset(depth - 1)), Xmm::Xmm0);
                break;
            }
            if (depth == 0) {
                refusal = "stack underflow in arithmetic";
                break;
            }
            if (inst.op == OpCode::Neg || inst.op == OpCode::Not ||
                inst.op == OpCode::BitNot) {
                assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth - 1)));
                if (inst.op == OpCode::Neg) {
                    assembler.neg(kRegA, Width::Qword);
                    assembler.jcc(Cond::Overflow, trapExit);
                    if (!info.isUnsigned) {
                        emitWidthCheck(assembler, trapExit, info.bits);
                    }
                } else if (inst.op == OpCode::Not) {
                    // Logical negation, not a bitwise complement: the interpreter pushes
                    // `truthy ? 0 : 1`, so the result is always exactly 0 or 1. Sharing the
                    // BitNot path here made `!x` return ~x -- nonzero for every false x, so
                    // `if (!ok)` took the wrong branch and the JIT silently disagreed with
                    // the interpreter on every program that negated a condition.
                    assembler.test(kRegA, kRegA, Width::Qword);
                    assembler.setcc(Cond::Equal, kRegA);
                    assembler.movzx(kRegA, kRegA, Width::Byte);
                } else {
                    assembler.not_(kRegA, Width::Qword);
                    if (info.bits < 64) {
                        emitTruncateToWidth(assembler, info.bits, info.isUnsigned);
                    }
                }
                assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
                break;
            }
            if (depth < 2) {
                refusal = "stack underflow in arithmetic";
                break;
            }
            // lhs into rax, rhs into r11. Subtraction is order-sensitive, and swapping
            // these turns `a - b` into `b - a` -- invisible for `+` and `*`, wrong here.
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth - 2)));
            assembler.mov(kTmp2, mem(Reg::Rsp, slotOffset(depth - 1)));
            switch (inst.op) {
            case OpCode::Add: assembler.add(kRegA, kTmp2); break;
            case OpCode::Sub: assembler.sub(kRegA, kTmp2); break;
            case OpCode::Mul: assembler.imul(kRegA, kTmp2); break;
            case OpCode::And: assembler.and_(kRegA, kTmp2); break;
            case OpCode::Or: assembler.or_(kRegA, kTmp2); break;
            case OpCode::Xor: assembler.xor_(kRegA, kTmp2); break;
            case OpCode::Shl:
            case OpCode::Shr: {
                // A runtime shift count goes in cl -- the instruction names that register
                // implicitly, so the count has to be *moved* there. The first version put
                // it in r10 and the shift used whatever cl happened to hold, which is how
                // SHA-256 produced plausible-looking but wrong digests.
                assembler.mov(kArg1, kTmp2);
                if (inst.op == OpCode::Shl) {
                    assembler.shlCl(kRegA);
                } else if (info.isUnsigned) {
                    assembler.shrCl(kRegA);
                } else {
                    assembler.sarCl(kRegA);
                }
                break;
            }
            default: break;
            }
            if (inst.op == OpCode::Add || inst.op == OpCode::Sub ||
                inst.op == OpCode::Mul) {
                if (info.isUnsigned) {
                    // Unsigned arithmetic wraps at the declared width and never traps, so
                    // the result has to be truncated -- leaving the 64 bit sum in place is
                    // what made a 32 bit LCG produce a 64 bit state and a different
                    // sequence from the interpreter.
                    emitTruncateToWidth(assembler, info.bits, true);
                } else {
                    assembler.jcc(Cond::Overflow, trapExit);
                    emitWidthCheck(assembler, trapExit, info.bits);
                }
            } else if (info.bits < 64) {
                // Bitwise results and shifts have to stay inside the declared width, and
                // the interpreter masks them there. Without this an `int8` or `int32`
                // bitwise result keeps its high bits and later comparisons disagree.
                emitTruncateToWidth(assembler, info.bits, info.isUnsigned);
            }
            --depth;
            assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
            break;
        }

        case OpCode::Div:
        case OpCode::Mod: {
            const IntInfo info = intInfoOf(module, inst.a);
            if (info.supported && info.isFloat) {
                // Floating point division. `mod` has no counterpart: the language does not
                // define `%` on a double, so an interpreter that reached one would have
                // rejected the program at type check.
                if (inst.op == OpCode::Mod) {
                    refusal = "floating point remainder is not defined";
                    break;
                }
                if (depth < 2) {
                    refusal = "stack underflow in division";
                    break;
                }
                assembler.movsd(Xmm::Xmm0, mem(Reg::Rsp, slotOffset(depth - 2)));
                assembler.movsd(Xmm::Xmm1, mem(Reg::Rsp, slotOffset(depth - 1)));
                assembler.divsd(Xmm::Xmm0, Xmm::Xmm1);
                --depth;
                assembler.movsd(mem(Reg::Rsp, slotOffset(depth - 1)), Xmm::Xmm0);
                break;
            }
            if (!info.supported) {
                refusal = "division on a type the JIT does not inline";
                break;
            }
            if (info.isUnsigned) {
                refusal = "unsigned division";
                break;
            }
            if (depth < 2) {
                refusal = "stack underflow in division";
                break;
            }
            auto divDone = assembler.newLabel();
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth - 2)));
            // The divisor goes to r10, never rdx: `cqo` writes rdx and `idiv` reads
            // rax:rdx, so a divisor left there would divide by its own sign.
            assembler.mov(kTmp1, mem(Reg::Rsp, slotOffset(depth - 1)));
            assembler.test(kTmp1, kTmp1);
            assembler.jcc(Cond::Equal, divZeroExit);

            if (inst.op == OpCode::Mod) {
                // `x % -1` is 0 mathematically, and the interpreter returns 0 rather than
                // dividing -- which also avoids the one input `idiv` traps on.
                auto notMinusOne = assembler.newLabel();
                assembler.cmpImm(kTmp1, -1);
                assembler.jcc(Cond::NotEqual, notMinusOne);
                assembler.movImm(kRegA, Width::Qword, 0);
                assembler.jmp(divDone);
                assembler.bind(notMinusOne);
            } else if (info.bits == 64) {
                // `INT64_MIN / -1` raises #DE, which kills the process instead of
                // trapping through the VM. Checked before the divide for that reason.
                auto notMin = assembler.newLabel();
                assembler.movImm(kTmp2, Width::Qword,
                                 std::numeric_limits<std::int64_t>::min());
                assembler.cmp(kRegA, kTmp2, Width::Qword);
                assembler.jcc(Cond::NotEqual, notMin);
                assembler.cmpImm(kTmp1, -1);
                assembler.jcc(Cond::Equal, trapExit);
                assembler.bind(notMin);
            }

            if (info.bits == 32) {
                assembler.cdq();
                assembler.idiv(kTmp1, Width::Dword);
            } else {
                assembler.cqo();
                assembler.idiv(kTmp1, Width::Qword);
            }
            if (inst.op == OpCode::Mod) {
                assembler.mov(kRegA, Reg::Rdx);
                if (info.bits == 32) {
                    assembler.movsxd(kRegA, kRegA);
                }
            } else if (info.bits == 32) {
                assembler.movsxd(kRegA, kRegA);
            }
            emitWidthCheck(assembler, trapExit, info.bits);
            assembler.bind(divDone);
            --depth;
            assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
            break;
        }

        case OpCode::Eq: case OpCode::Ne: case OpCode::Lt:
        case OpCode::Le: case OpCode::Gt: case OpCode::Ge: {
            const IntInfo info = intInfoOf(module, inst.a);
            if (!info.supported) {
                refusal = "comparison on a type the JIT does not inline";
                break;
            }
            if (depth < 2) {
                refusal = "stack underflow in a comparison";
                break;
            }
            if (info.isFloat) {
                // Scalar double comparison, with the interpreter's semantics: every
                // ordered test is false when either operand is NaN, and `!=` is true.
                //
                // `ucomisd` sets ZF=PF=CF=1 for an unordered pair (and clears OF/SF/AF),
                // so `PF=0` is the ordered flag. `setno`/`setnp` are not interchangeable:
                // `setno` tests OF, which is always clear after `ucomisd`, so using it as
                // the guard left NaN leaking through `<`/`<=`. And `sete`/`setne` alone do
                // not give NaN the right answer either, because ZF is set when unordered:
                // `sete` would report `NaN == x` as true and `setne` would report
                // `NaN != x` as false. Eq therefore ANDs in `PF=0` like the ordered
                // relations, while Ne ORs in `PF=1`.
                assembler.movsd(Xmm::Xmm0, mem(Reg::Rsp, slotOffset(depth - 2)));
                assembler.movsd(Xmm::Xmm1, mem(Reg::Rsp, slotOffset(depth - 1)));
                assembler.ucomisd(Xmm::Xmm0, Xmm::Xmm1);
                Cond cond = Cond::Equal;
                switch (inst.op) {
                case OpCode::Eq: cond = Cond::Equal; break;
                case OpCode::Ne: cond = Cond::NotEqual; break;
                case OpCode::Lt: cond = Cond::Below; break;
                case OpCode::Le: cond = Cond::BelowEqual; break;
                case OpCode::Gt: cond = Cond::Above; break;
                case OpCode::Ge: cond = Cond::AboveEqual; break;
                default: break;
                }
                assembler.setcc(cond, kRegA);
                assembler.movzx(kRegA, kRegA, Width::Byte);
                if (inst.op == OpCode::Ne) {
                    assembler.setcc(Cond::Parity, kTmp2);
                    assembler.movzx(kTmp2, kTmp2, Width::Byte);
                    assembler.or_(kRegA, kTmp2, Width::Qword);
                } else {
                    assembler.setcc(Cond::NoParity, kTmp2);
                    assembler.movzx(kTmp2, kTmp2, Width::Byte);
                    assembler.and_(kRegA, kTmp2, Width::Qword);
                }
                --depth;
                assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
                break;
            }
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth - 2)));
            assembler.mov(kTmp2, mem(Reg::Rsp, slotOffset(depth - 1)));
            assembler.cmp(kRegA, kTmp2, Width::Qword);
            const bool u = info.isUnsigned;
            Cond cond = Cond::Equal;
            switch (inst.op) {
            case OpCode::Eq: cond = Cond::Equal; break;
            case OpCode::Ne: cond = Cond::NotEqual; break;
            case OpCode::Lt: cond = u ? Cond::Below : Cond::Less; break;
            case OpCode::Le: cond = u ? Cond::BelowEqual : Cond::LessEqual; break;
            case OpCode::Gt: cond = u ? Cond::Above : Cond::Greater; break;
            case OpCode::Ge: cond = u ? Cond::AboveEqual : Cond::GreaterEqual; break;
            default: break;
            }
            assembler.setcc(cond, Reg::Rax);
            assembler.movzx(kRegA, kRegA, Width::Byte);
            --depth;
            assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
            break;
        }

        case OpCode::Cast: {
            const IntInfo from = intInfoOf(module, inst.a);
            const IntInfo to = intInfoOf(module, inst.b);
            if (!from.supported || !to.supported) {
                refusal = "cast between types the JIT does not inline";
                break;
            }
            if (depth == 0) {
                refusal = "stack underflow in CAST";
                break;
            }
            if (from.isFloat != to.isFloat) {
                // Across the two representations. Both directions have exactly one
                // instruction, and both are the truncating form where a choice exists:
                // a C cast toward an integer discards the fraction rather than rounding,
                // and `cvttsd2si` is the encoding that does that.
                assembler.movsd(Xmm::Xmm0, mem(Reg::Rsp, slotOffset(depth - 1)));
                if (to.isFloat) {
                    // Integer to double. The integer is already held sign- or
                    // zero-extended in the register, so one 64 bit form covers every
                    // source width.
                    assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth - 1)));
                    assembler.cvtsi2sd(Xmm::Xmm0, kRegA);
                    assembler.movsd(mem(Reg::Rsp, slotOffset(depth - 1)), Xmm::Xmm0);
                } else {
                    // Double to integer, then the declared width has to be enforced:
                    // `cvttsd2si` produces a 64 bit result, and storing that into an
                    // `int32` slot without masking leaves bits the interpreter would
                    // have dropped.
                    assembler.cvttsd2si(kRegA, Xmm::Xmm0);
                    if (to.isUnsigned) {
                        if (to.bits < 64) {
                            assembler.movImm(kTmp1, Width::Qword,
                                             static_cast<std::int64_t>(
                                                 (static_cast<std::uint64_t>(1) << to.bits) - 1));
                            assembler.and_(kRegA, kTmp1, Width::Qword);
                        }
                    } else if (to.bits < 64) {
                        emitTruncateToWidth(assembler, to.bits, false);
                    }
                    assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
                }
                break;
            }
            // Widening is a no-op on a value already sign- or zero-extended into 64 bits;
            // narrowing keeps the low bits, which is what the interpreter's mask does.
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth - 1)));
            if (to.isUnsigned) {
                if (to.bits < 64) {
                    assembler.movImm(kTmp1, Width::Qword,
                                     static_cast<std::int64_t>(
                                         (static_cast<std::uint64_t>(1) << to.bits) - 1));
                    assembler.and_(kRegA, kTmp1, Width::Qword);
                }
            } else if (to.bits < 64) {
                emitTruncateToWidth(assembler, to.bits, false);
            }
            assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
            break;
        }

        case OpCode::LocalAddr: {
            // Fuse `LOCAL_ADDR k` with the access that consumes it.
            //
            // IRGen emits the *address* of a local for every store and for the generic
            // pointer load, and `for i in 0..n` is built almost entirely from those two
            // pairs -- 216 `LOCAL_ADDR; SWAP; STORE` and 112 `LOCAL_ADDR; LOAD` across
            // the example programs counted. Each one went through
            // `jitbridge::loadThroughPointer`, which is a C++ call, a memType lookup and
            // a 32 byte `Value` construction, per local variable access. Measured on a
            // 20 000 000 iteration range loop: 4.7x, against 21x for the same loop
            // written with LOAD_LOCAL. The whole difference was this.
            //
            // Safe because the address is dead the moment the access happens: nothing
            // can observe it between the two instructions, and a jump target in the
            // middle would be the only way another path could arrive there. A slot that
            // straddles a page still takes the bridge, so the page-boundary rule is
            // unchanged.
            if (ip + 1 < codeSize && labels[ip + 1] == kNoLabel) {
                const Instruction& next = function.code[ip + 1];
                if (next.op == OpCode::Load) {
                    const IntInfo info = intInfoOf(module, next.a);
                    if (info.supported && depth < kMaxValueSlots) {
                        auto slow = assembler.newLabel();
                        auto done = assembler.newLabel();
                        emitScalarLoad(inst.a, info.bits, info.isUnsigned, slow);
                        assembler.mov(mem(Reg::Rsp, slotOffset(depth)), kRegA);
                        assembler.jmp(done);
                        assembler.bind(slow);
                        emitHelperLoad(inst.a, next.a, depth);
                        assembler.bind(done);
                        ++depth;
                        ++ip;   // the LOAD has been emitted
                        break;
                    }
                } else if (next.op == OpCode::Swap && ip + 2 < codeSize &&
                           labels[ip + 2] == kNoLabel && depth >= 1) {
                    const Instruction& store = function.code[ip + 2];
                    if (store.op == OpCode::Store) {
                        const IntInfo info = intInfoOf(module, store.a);
                        if (info.supported) {
                            // The value being stored sits one slot below the address
                            // that SWAP would have moved it above; parking it in the
                            // scratch slot first is what `STORE_LOCAL` does too, because
                            // forming the address clobbers every scratch register.
                            const std::size_t valueSlot = depth - 1;
                            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(valueSlot)));
                            assembler.mov(mem(Reg::Rsp, slotOffset(kScratchSlot)), kRegA);

                            auto slow = assembler.newLabel();
                            auto done = assembler.newLabel();
                            emitSlotAddress(inst.a, info.bits, slow);
                            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(kScratchSlot)));
                            assembler.mov(mem(kTmp1, 0), kRegA, widthOfBits(info.bits));
                            assembler.jmp(done);
                            assembler.bind(slow);
                            assembler.mov(kArg1, kRegVm);
                            assembler.lea(kArg2, mem(kRegBase, inst.a));
                            assembler.movImm(kArg3, Width::Dword, store.a);
                            assembler.mov(kArg4, mem(Reg::Rsp, slotOffset(valueSlot)));
                            assembler.callAbsolute(
                                reinterpret_cast<const void*>(&jitbridge::storeSlot));
                            assembler.test(kRegA, kRegA, Width::Byte);
                            assembler.jcc(Cond::Equal, failureExit);
                            assembler.bind(done);

                            depth -= 1;   // the address and the value both go away
                            ip += 2;
                            break;
                        }
                    }
                }
            }
            assembler.lea(kRegA, mem(kRegBase, inst.a));
            pushA();
            break;
        }

        case OpCode::Dup: {
            if (depth == 0) {
                refusal = "stack underflow in DUP";
                break;
            }
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth - 1)));
            pushA();
            break;
        }

        case OpCode::Pop: {
            if (depth == 0) {
                refusal = "stack underflow in POP";
                break;
            }
            --depth;
            break;
        }

        case OpCode::Swap: {
            if (depth < 2) {
                refusal = "stack underflow in SWAP";
                break;
            }
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth - 1)));
            assembler.mov(kTmp1, mem(Reg::Rsp, slotOffset(depth - 2)));
            assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kTmp1);
            assembler.mov(mem(Reg::Rsp, slotOffset(depth - 2)), kRegA);
            break;
        }

        case OpCode::LoadGlobalIndexed: {
            // `global[slot]`, bounds checked and scaled, in one instruction -- the shape the
            // interpreter got when this was fused. Compiled code does the same work but in
            // registers, and the check is two compares rather than the pair of `CMP_BRANCH`
            // instructions the front end used to emit.
            if (inst.a < 0 || static_cast<std::size_t>(inst.a) >= module.globals.size()) {
                refusal = "invalid global index";
                break;
            }
            const std::int32_t indexSlot = loadGlobalIndexed::slotOf(inst.b);
            const int elementType = loadGlobalIndexed::memTypeOf(inst.b);
            if (elementType < 0 ||
                static_cast<std::size_t>(elementType) >= module.memTypes.size()) {
                refusal = "invalid element type in LOAD_GLOBAL_INDEXED";
                break;
            }
            const MemType& element = module.memTypes[static_cast<std::size_t>(elementType)];
            if (element.size == 0 || element.size > 8) {
                refusal = "element size the JIT does not inline";
                break;
            }
            const GlobalSlot& global = module.globals[static_cast<std::size_t>(inst.a)];
            if (global.size < element.size) {
                refusal = "global smaller than its element";
                break;
            }
            if (depth >= kMaxValueSlots) {
                refusal = "expression stack deeper than the JIT supports";
                break;
            }
            const std::uint64_t count = global.size / element.size;

            // The index, at the width the slot holds. Reading four bytes of an eight-byte
            // slot is right for small values and wrong for large ones, which is the failure
            // mode this width bit exists to avoid in the interpreter; here it decides the
            // width of the load.
            auto slowIndex = assembler.newLabel();
            auto indexReady = assembler.newLabel();
            const bool wide = loadGlobalIndexed::isWideIndex(inst.b);
            emitScalarLoad(indexSlot, wide ? 64u : 32u, /*isUnsigned=*/false, slowIndex);
            assembler.mov(kTmp2, kRegA);
            assembler.jmp(indexReady);
            assembler.bind(slowIndex);
            emitHelperLoad(indexSlot, wide ? memTypeForInt64(module) : memTypeForInt32(module),
                           kScratchSlot);
            assembler.mov(kTmp2, mem(Reg::Rsp, slotOffset(kScratchSlot)));
            assembler.bind(indexReady);

            // Signed on both ends: a negative index is a bug, not a request for the last
            // element. `cmp` against zero then `Count` treats the operand as unsigned, so a
            // negative value fails the upper test too -- the zero test is what keeps the
            // failure message honest rather than incidental.
            assembler.test(kTmp2, kTmp2, Width::Qword);
            assembler.jcc(Cond::Sign, boundsExit);
            assembler.movImm(kTmp1, Width::Qword, static_cast<std::int64_t>(count));
            assembler.cmp(kTmp2, kTmp1, Width::Qword);
            assembler.jcc(Cond::AboveEqual, boundsExit);

            // base + index * elementSize. A power-of-two element is an `lea` with a scale; the
            // odd sizes a struct can have are multiplied.
            const std::int64_t base =
                static_cast<std::int64_t>(VM::kGlobalBase + global.offset);
            const std::int64_t size = static_cast<std::int64_t>(element.size);
            if (size == 1 || size == 2 || size == 4 || size == 8) {
                assembler.movImm(kTmp1, Width::Qword, base);
                assembler.lea(kTmp1, memIndex(kTmp1, kTmp2, static_cast<int>(size), 0));
            } else {
                assembler.movImm(kTmp1, Width::Qword, size);
                assembler.imul(kTmp2, kTmp1, Width::Qword);
                assembler.movImm(kTmp1, Width::Qword, base);
                assembler.add(kTmp1, kTmp2, Width::Qword);
            }
            assembler.mov(mem(Reg::Rsp, slotOffset(depth)), kTmp1);

            // The load itself.
            //
            // A global's pages are committed before the program starts (`VM::prepare` zeroes
            // the whole region), so this needs no commit-map probe: the host address is a
            // compile-time constant plus the scaled index, and the value comes out in one
            // `movsx`. The bridge below was the whole cost of an array element -- a C++ call,
            // a memType lookup and a `Value` round trip to move four bytes -- and `STORE_GLOBAL`
            // next door has been reading its address from `globalHostAddress` all along.
            //
            // Paged mode has no stable host address, so there it stays a bridge call; the
            // hand-off analysis does not refuse the function for that because the bridge is
            // reachable at run time either way.
            if (memory.inlineLoads()) {
                const std::int64_t hostBase = globalHostAddress(memory, module, inst.a);
                const void* hostBasePointer =
                    reinterpret_cast<const void*>(static_cast<std::uintptr_t>(hostBase));
                if (size == 1 || size == 2 || size == 4 || size == 8) {
                    assembler.movImmAddress(kTmp1, hostBasePointer);
                    assembler.lea(kTmp1, memIndex(kTmp1, kTmp2, static_cast<int>(size), 0));
                } else {
                    assembler.movImm(kTmp1, Width::Qword, size);
                    assembler.imul(kTmp2, kTmp1, Width::Qword);
                    assembler.movImmAddress(kTmp1, hostBasePointer);
                    assembler.add(kTmp1, kTmp2, Width::Qword);
                }
                if (element.isFloat() || element.size == 8) {
                    assembler.mov(kRegA, mem(kTmp1, 0), Width::Qword);
                } else {
                    //  Four widths, and the element size is one of them: the check above
                    //  refused anything else.
                    const Width width = element.size == 1   ? Width::Byte
                                        : element.size == 2 ? Width::Word
                                                            : Width::Dword;
                    if (element.isUnsigned) {
                        assembler.movzx(kRegA, mem(kTmp1, 0), width);
                    } else {
                        assembler.movsx(kRegA, mem(kTmp1, 0), width);
                    }
                }
                assembler.mov(mem(Reg::Rsp, slotOffset(depth)), kRegA);
                ++depth;
                break;
            }

            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kTmp1);
            assembler.movImm(kArg3, Width::Dword, elementType);
            assembler.lea(kArg4, mem(Reg::Rsp, slotOffset(depth)));
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::loadThroughPointer));
            assembler.test(kRegA, kRegA, Width::Byte);
            //  The helper returns only a bool, so name the reason here; without this the
            //  branch exits with an empty message and the run looks like it succeeded.
            auto accessOk = assembler.newLabel();
            assembler.jcc(Cond::NotEqual, accessOk);
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kRegError);
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::nameMemoryFailure));
            assembler.jmp(failureExit);
            assembler.bind(accessOk);
            ++depth;
            break;
        }

        case OpCode::Load: {
            const IntInfo info = intInfoOf(module, inst.a);
            if (!info.supported) {
                refusal = "load of a type the JIT does not inline";
                break;
            }
            if (depth == 0) {
                refusal = "stack underflow in LOAD";
                break;
            }
            // An inlined dereference when the address space is real memory.
            //
            // The address comes from the stack, so it is only known at run time -- which is
            // why this used to be a call to `loadThroughPointer` for every one: a C++ call,
            // a memType lookup and a `Value` construction to move eight bytes. Every string
            // index, every struct field reached through a pointer and every `s->handle` in
            // the standard library paid it.
            //
            // The guard is the commit map, not the frame's page table. The page table holds
            // only the pages pinned at entry -- this function's own frame -- and a `LOAD`
            // address can point anywhere, so using it here read an entry that was never
            // filled; that mistake crashed on the first program with a heap string. The
            // commit map is one byte per page for the whole address space, which is what
            // makes this test possible, and a miss goes to the bridge rather than faulting.
            // Allocated only when the inline path is emitted: `finalize` refuses to hand
            // back code when a label it knows about was never bound -- because that means
            // the lowering forgot one -- so declaring them unconditionally tripped that
            // check in the paged fallback, where neither is used.
            const bool inlineLoad = memory.inlineLoads();
            X64Assembler::Label slowLoad = 0;
            X64Assembler::Label loadDone = 0;
            if (inlineLoad) {
                slowLoad = assembler.newLabel();
                loadDone = assembler.newLabel();
                assembler.mov(kTmp1, mem(Reg::Rsp, slotOffset(depth - 1)));
                assembler.test(kTmp1, kTmp1);
                assembler.jcc(Cond::Equal, nullExit);
                // Page index, bounded before it indexes the map: an arbitrary pointer must
                // not read past the end of it.
                assembler.mov(kRegA, kTmp1);
                assembler.shr(kRegA, 16, Width::Qword);
                assembler.cmpImm(kRegA, static_cast<std::int32_t>(memory.commitMapSize));
                assembler.jcc(Cond::AboveEqual, slowLoad);
                assembler.mov(kTmp2, mem(Reg::Rsp, slotOffset(kMemMapSlot)));
                assembler.movzx(kRegA, memIndex(kTmp2, kRegA, 1, 0), Width::Byte);
                assembler.test(kRegA, kRegA);
                assembler.jcc(Cond::Equal, slowLoad);
                // `base + address`, then the value at the declared width.
                assembler.mov(kTmp2, mem(Reg::Rsp, slotOffset(kMemBaseSlot)));
                assembler.add(kTmp2, kTmp1, Width::Qword);
                {
                    const Width width = widthOfBits(info.bits);
                    if (width == Width::Qword || info.isFloat) {
                        assembler.mov(kRegA, mem(kTmp2, 0), Width::Qword);
                    } else if (info.isUnsigned) {
                        assembler.movzx(kRegA, mem(kTmp2, 0), width);
                    } else {
                        assembler.movsx(kRegA, mem(kTmp2, 0), width);
                    }
                }
                assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
                assembler.jmp(loadDone);
                assembler.bind(slowLoad);
            }
            assembler.mov(kTmp1, mem(Reg::Rsp, slotOffset(depth - 1)));
            assembler.test(kTmp1, kTmp1);
            assembler.jcc(Cond::Equal, nullExit);
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kTmp1);
            assembler.movImm(kArg3, Width::Dword, inst.a);
            assembler.lea(kArg4, mem(Reg::Rsp, slotOffset(depth - 1)));
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::loadThroughPointer));
            assembler.test(kRegA, kRegA, Width::Byte);
            //  The helper returns only a bool, so name the reason here; without this the
            //  branch exits with an empty message and the run looks like it succeeded.
            auto accessOk = assembler.newLabel();
            assembler.jcc(Cond::NotEqual, accessOk);
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kRegError);
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::nameMemoryFailure));
            assembler.jmp(failureExit);
            assembler.bind(accessOk);
            if (inlineLoad) {
                assembler.bind(loadDone);
            }
            break;
        }

        // `print` and its two siblings, as a bridge call.
        //
        // They were hand-off points, and a hand-off needs an empty expression stack. A
        // function that begins `print("x");` and then runs a hot loop has `CONST_STR` on the
        // stack at ip 0, no earlier empty-stack point to hand over at, and so was refused
        // whole -- the loop included. Measured: the same 20M-iteration loop took 133 ms
        // compiled without the print and 456 ms with it, against 460 interpreted.
        //
        // The bridge rebuilds the tagged `Value` from `inst.b` before calling in, which is
        // why only these three builtins qualify: see `lowerableBuiltin`.
        case OpCode::Builtin: {
            const BuiltinEffect effect = builtinEffect(module, inst);
            if (!effect.lowerable) {
                refusal = "builtin the JIT does not inline";
                break;
            }
            if (depth < static_cast<std::size_t>(effect.pops)) {
                refusal = "stack underflow in BUILTIN";
                break;
            }
            const std::size_t first = depth - static_cast<std::size_t>(effect.pops);
            // Eight arguments: vm, process, builtin, operandType, args, argc, out, error.
            // Four in registers, four on the stack behind 32 bytes of shadow space; 64 keeps
            // rsp 16-byte aligned at the call, which the ABI requires.
            constexpr std::int32_t kBuiltinBytes = 64;
            assembler.subImm(Reg::Rsp, kBuiltinBytes);
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kRegProcess);
            assembler.movImm(kArg3, Width::Dword, inst.a);
            assembler.movImm(kArg4, Width::Dword, inst.b);
            //  The arguments are already contiguous in this frame, so the bridge reads them
            //  where they lie rather than through a copy. `out` is the same address: the
            //  result belongs in the slot the first argument came from, which is where the
            //  expression stack ends up after a pop-and-push.
            assembler.lea(kRegA, mem(Reg::Rsp, static_cast<std::int32_t>(slotOffset(first)) +
                                                   kBuiltinBytes));
            assembler.mov(mem(Reg::Rsp, 32), kRegA);
            assembler.movImm(kRegA, Width::Dword, effect.pops);
            assembler.mov(mem(Reg::Rsp, 40), kRegA);
            assembler.lea(kRegA, mem(Reg::Rsp, static_cast<std::int32_t>(slotOffset(first)) +
                                                   kBuiltinBytes));
            assembler.mov(mem(Reg::Rsp, 48), kRegA);
            assembler.mov(mem(Reg::Rsp, 56), kRegError);
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::runBuiltin));
            assembler.addImm(Reg::Rsp, kBuiltinBytes);
            assembler.test(kRegA, kRegA, Width::Byte);
            assembler.jcc(Cond::Equal, failureExit);
            depth = first + static_cast<std::size_t>(effect.pushes);
            break;
        }

        // A global is a compile-time address, and its pages are already committed.
        //
        // `VM::prepare` zeroes the whole global region before anything runs, and a page once
        // committed stays committed, so unlike `LOAD` and `STORE` this needs no commit-map
        // test and no bridge: address and width are both known here.
        //
        // Both used to be hand-off points, which made a read-modify-write loop over a global
        // *slower* compiled than interpreted -- the function compiled three instructions, hit
        // the first `LOAD_GLOBAL` and handed the rest back, having paid for the prologue.
        // Measured on `for (i...) total = total + 1;`: 961 ms interpreted against 975
        // compiled. `GLOBAL_ADDR` was already lowered; only these fused forms were missing,
        // which is the odd part -- the simpler case was the one left out.
        //
        // Needs the address space to be real memory, since the address is baked in as an
        // immediate. The paged fallback keeps the hand-off, which is correct if slow.
        case OpCode::LoadGlobal: {
            if (inst.a < 0 || static_cast<std::size_t>(inst.a) >= module.globals.size()) {
                refusal = "invalid global index";
                break;
            }
            const IntInfo info = intInfoOf(module, inst.b & 0xFF);
            if (!info.supported) {
                refusal = "global of a type the JIT does not inline";
                break;
            }
            if (depth >= kMaxValueSlots) {
                refusal = "expression stack deeper than the JIT supports";
                break;
            }
            assembler.movImmAddress(kTmp1, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(
                                                       globalHostAddress(memory, module, inst.a))));
            if (info.isFloat || info.bits == 64) {
                assembler.mov(kRegA, mem(kTmp1, 0), Width::Qword);
            } else if (info.isUnsigned) {
                assembler.movzx(kRegA, mem(kTmp1, 0), widthOfBits(info.bits));
            } else {
                assembler.movsx(kRegA, mem(kTmp1, 0), widthOfBits(info.bits));
            }
            assembler.mov(mem(Reg::Rsp, slotOffset(depth)), kRegA);
            ++depth;
            break;
        }

        case OpCode::StoreGlobal: {
            if (inst.a < 0 || static_cast<std::size_t>(inst.a) >= module.globals.size()) {
                refusal = "invalid global index";
                break;
            }
            const IntInfo info = intInfoOf(module, inst.b & 0xFF);
            if (!info.supported) {
                refusal = "global of a type the JIT does not inline";
                break;
            }
            if (depth == 0) {
                refusal = "stack underflow in STORE_GLOBAL";
                break;
            }
            // The keep bit mirrors `STORE_LOCAL`: with it set the value stays on the stack,
            // which is how `g++` yields the old value.
            const bool keepValue = (inst.b & 0x100) != 0;
            assembler.movImmAddress(kTmp1, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(
                                                       globalHostAddress(memory, module, inst.a))));
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth - 1)));
            if (info.isFloat || info.bits == 64) {
                assembler.mov(mem(kTmp1, 0), kRegA, Width::Qword);
            } else {
                assembler.mov(mem(kTmp1, 0), kRegA, widthOfBits(info.bits));
            }
            if (!keepValue) {
                --depth;
            }
            break;
        }

        case OpCode::Store:
        case OpCode::StoreKeep: {
            const IntInfo info = intInfoOf(module, inst.a);
            if (!info.supported) {
                refusal = "store of a type the JIT does not inline";
                break;
            }
            if (depth < 2) {
                refusal = "stack underflow in STORE";
                break;
            }
            assembler.mov(kArg4, mem(Reg::Rsp, slotOffset(depth - 1)));
            assembler.mov(kTmp1, mem(Reg::Rsp, slotOffset(depth - 2)));
            assembler.test(kTmp1, kTmp1);
            assembler.jcc(Cond::Equal, nullExit);
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kTmp1);
            assembler.movImm(kArg3, Width::Dword, inst.a);
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::storeThroughPointer));
            assembler.test(kRegA, kRegA, Width::Byte);
            //  The helper returns only a bool, so name the reason here; without this the
            //  branch exits with an empty message and the run looks like it succeeded.
            auto accessOk = assembler.newLabel();
            assembler.jcc(Cond::NotEqual, accessOk);
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kRegError);
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::nameMemoryFailure));
            assembler.jmp(failureExit);
            assembler.bind(accessOk);
            if (inst.op == OpCode::StoreKeep) {
                // Both operands leave the stack and the value is pushed back, so the net
                // effect is one slot still holding it.
                assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth - 1)));
                --depth;
                assembler.mov(mem(Reg::Rsp, slotOffset(depth - 1)), kRegA);
            } else {
                depth -= 2;
            }
            break;
        }

        case OpCode::Call: {
            if (inst.a < 0 ||
                static_cast<std::size_t>(inst.a) >= module.functions.size()) {
                refusal = "invalid call target";
                break;
            }
            const Function& callee = module.functions[static_cast<std::size_t>(inst.a)];
            // Arguments cross through the interpreter's value stack: recorded here into
            // a native slot, read by `callFromSlots`, which sets up the frame and dispatches
            // to the callee's compiled entry when it has one and to `step()` when it does not.
            // The interop carries aggregates (a string arrives as the address of its
            // descriptor, which is why the pointer mask tags it) -- getting that tag wrong
            // is what made a callee read an empty string.
            //
            // A `library` call never reaches here: its arguments are marshalled by the
            // interpreter's external-call path, which the bridge does not reproduce, so the
            // hand-off analysis makes it a bail point before lowering gets this far.
            // A `library` call whose arguments are all scalars, emitted as the call it is.
            //
            // The interpreter's path pushes every argument onto the value stack as a
            // `Value`, dispatches, and pops the result -- about 52 ns against 5 for the
            // call itself. Nothing in that path is needed here: the arguments are already
            // eight byte values in this frame's slots, and the ABI wants them in the same
            // registers either way.
            //
            // The 48 bytes subtracted below are the shadow space plus room for the fifth
            // and sixth arguments, which the ABI puts on the stack rather than in
            // registers. Forty-eight keeps rsp 16 byte aligned, which the ABI requires at
            // every call -- and a misaligned call breaks SSE spills in the callee, far from
            // here.
            if (void* symbol = inlineableExternal(module, inst.a, vm)) {
                const int argc = inst.b < 0 ? 0 : inst.b;
                if (argc > 6) {
                    refusal = "library call with more than six arguments";
                    break;
                }
                if (depth < static_cast<std::size_t>(argc)) {
                    refusal = "stack underflow in CALL";
                    break;
                }
                const std::size_t first = depth - static_cast<std::size_t>(argc);
                constexpr std::int32_t kOutgoing = 48;
                assembler.subImm(Reg::Rsp, kOutgoing);
                const Reg valueRegs[4] = {kArg1, kArg2, kArg3, kArg4};
                for (int i = 0; i < argc && i < 4; ++i) {
                    assembler.mov(valueRegs[i],
                                  mem(Reg::Rsp, slotOffset(first +
                                                           static_cast<std::size_t>(i)) +
                                                     kOutgoing));
                }
                if (argc > 4) {
                    assembler.mov(kRegA, mem(Reg::Rsp,
                                             slotOffset(first + 4) + kOutgoing));
                    assembler.mov(mem(Reg::Rsp, 32), kRegA);
                }
                if (argc > 5) {
                    assembler.mov(kRegA, mem(Reg::Rsp,
                                             slotOffset(first + 5) + kOutgoing));
                    assembler.mov(mem(Reg::Rsp, 40), kRegA);
                }
                assembler.callAbsolute(symbol);
                assembler.addImm(Reg::Rsp, kOutgoing);
                depth = first;
                if (callee.returnsValue) {
                    assembler.mov(mem(Reg::Rsp, slotOffset(depth)), kRegA);
                    ++depth;
                }
                break;
            }

            // A struct result needs the caller's destination, which the interpreter's
            // convention puts on the stack *below* the arguments. That address is handed to
            // the bridge, which writes it into the callee's frame at offset 0 before the body
            // runs -- the callee reads it from there and copies its result through it.
            const int argc = inst.b < 0 ? 0 : inst.b;
            const std::size_t aggregateSlots = callee.returnsAggregate ? 1 : 0;
            if (depth < static_cast<std::size_t>(argc) + aggregateSlots) {
                refusal = "stack underflow in CALL";
                break;
            }
            // One call, not three. The arguments stay in the caller's native slots and the
            // result lands in the slot the first argument came from -- the expression stack
            // shrinks by `argc` and grows by one, and that is exactly where it ends up.
            //
            // Before this, each call was three trips through a C++ helper (`pushValue` per
            // argument, `callFunction`, `popResult`), each with its own register setup, plus a
            // 32 byte `Value` built per argument and a value stack push and pop around it. At
            // 53.1M calls that is the whole reason compiled code used to be slower than
            // interpreted code on a recursive program.
            const std::size_t firstArgument = depth - static_cast<std::size_t>(argc);
            std::uint32_t pointerMask = 0;
            for (int i = 0; i < argc; ++i) {
                const ParamInfo* param =
                    i < static_cast<int>(callee.params.size())
                        ? &callee.params[static_cast<std::size_t>(i)]
                        : nullptr;
                if (param != nullptr &&
                    (param->aggregate || isPointerType(module, param->memType))) {
                    pointerMask |= 1u << i;
                }
            }
            // Eight arguments at most: four beyond the registers would already have been
            // pushed by the caller of this function, and a bit mask carries the tags.
            if (argc > 8) {
                refusal = "call with more than eight arguments";
                break;
            }
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kRegProcess);
            assembler.movImm(kArg3, Width::Dword, inst.a);
            assembler.movImm(kArg4, Width::Dword, argc);
            // ── the inline call ──
            //
            // Everything `callFromSlots` does, emitted: advance `stackTop`, push a `Frame`,
            // resolve the frame's host address, zero it, copy the arguments in, build the
            // `CallSetup` the callee reads, call, pop. It replaces two C++ calls and a
            // general-purpose argument loop with about thirty instructions.
            //
            // Emitted only when nothing can go wrong in a way this sequence cannot express:
            //
            //   * the address space is real memory, so the frame has a host pointer;
            //   * `frames` is at offset 0 of `Process`, which `framesOffset()` proves;
            //   * the callee compiled, and its body cannot hand back to the interpreter --
            //     a bail has to be finished by the interpreter, frame and all;
            //   * no process or event exists, so a compiled body cannot yield mid-call;
            //   * every argument is a scalar, so a copy is a store and not a memcpy;
            //   * the callee returns no aggregate and takes none.
            //
            // Anything else keeps the general path below, which is correct for every case and
            // is what the fallback memory mode uses too.
            bool inlined = false;
            //  Declared here rather than inside the eligibility block: the general path below
            //  is shared with the run-time-entry case, so both labels and the flag have to
            //  outlive the `if` that decides to emit the inline sequence.
            bool runtimeEntry = false;
            X64Assembler::Label slowCall = 0;
            X64Assembler::Label afterCall = 0;
            if (memory.inlineLoads() && std::getenv("ACVM_NO_INLINE_CALLS") == nullptr &&
                VM::JitBridge::framesOffset() == 0 && cache != nullptr &&
                module.events.empty() && module.processes.empty() && !callee.returnsAggregate &&
                argc <= 8) {
                bool scalars = true;
                for (const ParamInfo& param : callee.params) {
                    if (param.aggregate) {
                        scalars = false;
                        break;
                    }
                }
                CompiledTarget target;
                //  A call to the function being compiled: its entry does not exist yet, so it
                //  is read from a slot at run time instead of named at compile time. That is
                //  the only way a recursive call can take the inline path -- and for `fib(10)`
                //  177 of the 178 calls in an invocation are exactly this.
                const bool isSelfCall =
                    &module.functions[static_cast<std::size_t>(inst.a)] == &function;
                runtimeEntry = isSelfCall && hasBail != nullptr && !*hasBail;
                if (scalars && !runtimeEntry) {
                    std::string ignored;
                    target = cache->targetFor(module, static_cast<std::size_t>(inst.a), ignored);
                }
                if (scalars && (runtimeEntry || (target.entry != nullptr && !target.hasBail))) {
                    inlined = true;
                    if (runtimeEntry) {
                        slowCall = assembler.newLabel();
                        afterCall = assembler.newLabel();
                        //  The entry slot is null until this function finishes compiling, so a
                        //  read of it can see null -- during a re-entrant compile, or if this
                        //  body is later refused and the slot never filled. Either way the
                        //  answer is the general path, not a call to zero.
                        EntrySlot* slot =
                            cache->slotFor(static_cast<std::size_t>(inst.a));
                        assembler.movImmAddress(kTmp1, slot);
                        assembler.mov(kTmp2, mem(kTmp1, 0), Width::Qword);
                        assembler.test(kTmp2, kTmp2, Width::Qword);
                        assembler.jcc(Cond::Equal, slowCall);
                        assembler.mov(mem(Reg::Rsp, slotOffset(kCallEntrySlot)), kTmp2);
                    }
                    const std::int32_t stackTopAt = static_cast<std::int32_t>(
                        VM::JitBridge::stackTopOffset());
                    const std::uint64_t frameSize = std::max<std::uint64_t>(callee.frameSize, 8);
                    const std::uint64_t frameBytes = (frameSize + 7) & ~std::uint64_t{7};
                    const std::size_t resultSlotI = firstArgument - aggregateSlots;

                    // frameBase, then advance the stack past it -- after checking it fits.
                    //
                    // The recursion limit counts frames and this counts bytes, and a program can
                    // exhaust the stack without coming close to the frame limit: `int8 pad[8000]`
                    // is 8 KB a frame, so the 16 MB stack is full at 2 000 deep against a
                    // `--max-depth` of 65 536. Without this the sequence walked `stackTop` past
                    // the stride, into address space reserved for the next process, and wrote
                    // frames there -- sparse memory commits on touch, so nothing objected until
                    // the 256 MB page cap, and the compiled tier did not check even that.
                    //
                    // Set the message and leave in place rather than jumping to a trap block at
                    // the end of the function: a conditional jump that far does not survive the
                    // patch, which is recorded where the depth check does the same thing.
                    assembler.mov(kTmp1, mem(kRegProcess, stackTopAt));
                    assembler.mov(kTmp2, kTmp1);
                    assembler.addImm(kTmp2, static_cast<std::int32_t>(frameSize));
                    //  `kRegA` rather than a fourth temporary: it is reloaded with the frame
                    //  count a few instructions below and holds nothing across this test.
                    //
                    //  One load, not "load the base and add the size". The bound belongs to the
                    //  process -- declared processes divide one region between them -- so it
                    //  cannot be an immediate, and keeping it as a field makes the check a
                    //  single instruction shorter than the old base-plus-constant form.
                    assembler.mov(kRegA, mem(kRegProcess,
                                             static_cast<std::int32_t>(
                                                 VM::JitBridge::stackLimitOffset())));
                    auto frameFits = assembler.newLabel();
                    assembler.cmp(kTmp2, kRegA, Width::Qword);
                    assembler.jcc(Cond::BelowEqual, frameFits);
                    //  `&callee`, not `&function`: the frame that did not fit is the one being
                    //  pushed for the callee, and the interpreter names `callee.name` too.
                    assembler.movImmAddress(kArg1, &callee);
                    assembler.mov(kArg2, kRegError);
                    assembler.movImm(kArg3, Width::Qword,
                                     static_cast<std::int64_t>(frameSize));
                    //  The fourth argument, and the assembler cannot check that it is there:
                    //  `callAbsolute` takes an address, so a missing register is not a compile
                    //  error -- it is `r9` holding whatever the last thing left in it. `kRegA`
                    //  still holds the limit; the base to measure it against is reloaded
                    //  because the helper wants the slot's size, not its end address.
                    assembler.mov(kArg4, kRegA);
                    assembler.mov(kTmp1, mem(kRegProcess,
                                             static_cast<std::int32_t>(
                                                 VM::JitBridge::stackBaseOffset())));
                    assembler.sub(kArg4, kTmp1);
                    assembler.callAbsolute(
                        reinterpret_cast<const void*>(&jitbridge::raiseStackTrap));
                    assembler.movImm(kRegA, Width::Qword, 0);
                    assembler.jmp(failureExit);
                    assembler.bind(frameFits);
                    assembler.mov(mem(kRegProcess, stackTopAt), kTmp2);
                    assembler.mov(mem(Reg::Rsp, slotOffset(kCallFrameSlot)), kTmp1);
                    //  `CallSetup::base` is the same number. Written here rather than copied
                    //  later, which is two instructions per call saved for one store that also
                    //  had to happen.
                    assembler.mov(mem(Reg::Rsp, slotOffset(kCallSetupSlot)), kTmp1);

                    // The recursion limit is enforced in the prologue of every function that
                    // can call, not here: this sequence is reached only when the call inlines,
                    // and the general path below reaches the same limit through
                    // `callFromSlots`, which left the two disagreeing about the message. The
                    // prologue sees every entry, so it is the one place both paths share.
                    //
                    // `kRegA` still has to be the frame count: the push below indexes
                    // `slots[count]` with it. Removing the limit check without this load is
                    // what made every inline call write its frame at whatever the register last
                    // held, which surfaced as an integer-overflow trap three instructions later.
                    assembler.mov(kRegA, mem(kRegProcess,
                                             static_cast<std::int32_t>(VM::JitBridge::kFramesCountOffset)));

                    // Push the frame: `{function, ip, base}` at `slots[count]`.
                    assembler.mov(kTmp1, mem(kRegProcess,
                                             static_cast<std::int32_t>(VM::JitBridge::kFramesSlotsOffset)));
                    assembler.lea(kTmp2, memIndex(kRegA, kRegA, 2, 0));   // count * 3
                    assembler.shl(kTmp2, 3, Width::Qword);                // * 8 -> count * 24
                    assembler.add(kTmp1, kTmp2, Width::Qword);
                    if (runtimeEntry) {
                        assembler.mov(kTmp2, mem(Reg::Rsp, slotOffset(kCallEntrySlot)));
                    } else {
                        assembler.movImmAddress(kTmp2,
                                                reinterpret_cast<const void*>(target.entry));
                    }
                    assembler.mov(mem(kTmp1, 0), kTmp2, Width::Qword);
                    //  `ip` and `base` are left alone, and the reason is worth stating because
                    //  they look like they must be written.
                    //
                    //  Both are read only by the interpreter, and only after a hand-off: `ip`
                    //  says where to resume, `base` where the frame started. An inlined callee
                    //  has no hand-off (`!target.hasBail` is part of what makes it inlinable),
                    //  and it returns by writing its result through `CallSetup::resultSlot`,
                    //  which is why the caller pops the frame instead of the callee. So nothing
                    //  reads either field before the slot is reused by the next call.
                    //
                    //  `function` is still written: `trap("why")` names the function it fired
                    //  in, and that message is worth more than the store.
                    assembler.addImm(kRegA, 1);
                    assembler.mov(mem(kRegProcess,
                                      static_cast<std::int32_t>(VM::JitBridge::kFramesCountOffset)),
                                  kRegA);

                    // Host address of the frame.
                    //
                    // A commit-map probe and an add, which is what the frame needs: the write
                    // below must not land in reserved-but-uncommitted memory, because that
                    // faults the process rather than trapping the interpreter.
                    //
                    // A high-water mark was tried here -- frames come from a stack that only
                    // grows, and a committed page stays committed, so a counter would answer
                    // for every call that does not reach a new page. It hit on every call and
                    // measured nothing: the probe is an L1 access either way. Reverted rather
                    // than kept as unmortgaged complexity.
                    auto slowHost = assembler.newLabel();
                    auto haveHost = assembler.newLabel();
                    auto pagesResolved = assembler.newLabel();
                    auto noSinglePage = assembler.newLabel();

                    //  One compare, because one compare is all the question needs.
                    //
                    //  The frame below is zeroed and filled in one go, so every page it touches
                    //  has to be committed -- not just the first. That used to take a 64 KB
                    //  straddle test and then a lookup in the commit map, twenty instructions
                    //  between them, and the straddle test was the test that made an 80 KB frame
                    //  stop crashing.
                    //
                    //  `stackCommitted` answers both questions at once: it is one past the
                    //  highest stack page known committed, and stack frames are carved in
                    //  increasing addresses, so "everything below it is committed" is an
                    //  invariant the slow path maintains. If the frame ends below it, every page
                    //  it touches is committed and it cannot straddle into an uncommitted one.
                    //
                    //  An earlier attempt at a high-water mark is recorded as having measured
                    //  nothing, and it may well have been right: it replaced the probe's indexed
                    //  load with a counter compare, which is the same L1 access. This one also
                    //  removes the straddle test and does not depend on `memory.base` at all,
                    //  which is why it is worth re-measuring rather than inheriting the verdict.
                    assembler.mov(kTmp1, mem(Reg::Rsp, slotOffset(kCallFrameSlot)));
                    assembler.mov(kTmp2, kTmp1);
                    assembler.addImm(kTmp2, static_cast<std::int32_t>(frameSize));
                    assembler.mov(kRegA, mem(kRegProcess,
                                             static_cast<std::int32_t>(
                                                 VM::JitBridge::stackCommittedOffset())));
                    assembler.cmp(kTmp2, kRegA, Width::Qword);
                    assembler.jcc(Cond::Above, slowHost);
                    assembler.movImmAddress(kRegA, memory.base);
                    assembler.add(kRegA, kTmp1, Width::Qword);
                    //  This path *is* the "one page" answer: the straddle test above passed.
                    //  So `CallSetup::firstPage` is `host & ~0xFFFF`, and it is written here
                    //  rather than recomputed from the host address further down -- which was
                    //  the same test, on the same page offset, a second time.
                    assembler.mov(kTmp1, kRegA);
                    assembler.andImm(kTmp1, -65536);
                    assembler.mov(mem(Reg::Rsp, slotOffset(kCallSetupSlot + 1)), kTmp1);
                    assembler.jmp(pagesResolved);

                    assembler.bind(slowHost);
                    assembler.mov(kArg1, kRegVm);
                    assembler.mov(kArg2, mem(Reg::Rsp, slotOffset(kCallFrameSlot)));
                    assembler.movImm(kArg3, Width::Dword, static_cast<std::int32_t>(frameSize));
                    assembler.callAbsolute(
                        reinterpret_cast<const void*>(&VM::JitBridge::frameHost));
                    //  Null means the frame could not be committed -- the memory cap was
                    //  reached, or the address space could not be extended. The sequence below
                    //  writes the callee's parameters and zeroes the frame through this
                    //  pointer, so a null here used to be a store to address zero rather than
                    //  a trap: a 40 000 deep recursion with an 8 KB frame took the process down
                    //  with SIGSEGV while the interpreter reported the memory cap.
                    auto hostUsable = assembler.newLabel();
                    assembler.test(kRegA, kRegA, Width::Qword);
                    assembler.jcc(Cond::NotEqual, hostUsable);
                    //  Inlined for the same reason the depth check is: a conditional jump to a
                    //  trap block at the end of the function does not survive the patch.
                    assembler.mov(kArg1, kRegError);
                    assembler.movImmAddress(kArg2, jitbridge::kMemoryMessageBuffer);
                    assembler.callAbsolute(
                        reinterpret_cast<const void*>(&jitbridge::setTrapMessage));
                    assembler.movImm(kRegA, Width::Qword, 0);
                    assembler.jmp(failureExit);
                    assembler.bind(hostUsable);
                    //  Raise the hint. `frameHost` committed every page this frame touches, not
                    //  just the first, so the end of the frame rounded up to a page boundary is
                    //  a true lower bound on "everything below this is committed".
                    //
                    //  No compare against the current value: this path is reached only when
                    //  `frameBase + frameSize` was above the hint, and rounding up only makes it
                    //  larger. That is worth stating because the alternative -- a max, for
                    //  safety -- would be four instructions in the slow path that provably
                    //  cannot fire.
                    //
                    //  `kTmp1` only: `kRegA` holds the host this helper just returned, and the
                    //  first version of this block overwrote it with a stale slot value and had
                    //  every subsequent frame built at address zero.
                    assembler.mov(kTmp1, mem(Reg::Rsp, slotOffset(kCallFrameSlot)));
                    assembler.addImm(kTmp1, static_cast<std::int32_t>(frameSize + 0xFFFF));
                    assembler.andImm(kTmp1, -65536);
                    assembler.mov(mem(kRegProcess,
                                      static_cast<std::int32_t>(
                                          VM::JitBridge::stackCommittedOffset())),
                                  kTmp1, Width::Qword);
                    //  The helper was reached for either of two reasons, and only one of them
                    //  rules out a single page: the frame straddles a boundary, or its page was
                    //  not committed yet. So the straddle test has to be made here, where the
                    //  host address is finally known -- the fast path above already knows the
                    //  answer and skips this.
                    assembler.mov(kTmp1, kRegA);
                    assembler.mov(kTmp2, kTmp1);
                    assembler.movImm(kArg3, Width::Qword, 0xFFFF);
                    assembler.and_(kTmp2, kArg3, Width::Qword);
                    assembler.addImm(kTmp2, static_cast<std::int32_t>(frameSize));
                    assembler.cmpImm(kTmp2, 65536);
                    assembler.jcc(Cond::Above, noSinglePage);
                    assembler.andImm(kTmp1, -65536);
                    assembler.mov(mem(Reg::Rsp, slotOffset(kCallSetupSlot + 1)), kTmp1);
                    assembler.jmp(pagesResolved);
                    assembler.bind(noSinglePage);
                    assembler.movImm(kTmp1, Width::Qword, 0);
                    assembler.mov(mem(Reg::Rsp, slotOffset(kCallSetupSlot + 1)), kTmp1);
                    assembler.bind(pagesResolved);
                    assembler.bind(haveHost);

                    assembler.mov(mem(Reg::Rsp, slotOffset(kCallHostSlot)), kRegA);

                    // Zero the frame. `frameHost` committed the page, so plain stores.
                    //
                    // This was removed once, on the argument that every slot a compiled body
                    // reads has been written first -- a declared local emits `MEM_ZERO`, a
                    // parameter is written by the caller, a return slot before `RET_LOCAL` --
                    // and that the interpreter does not zero either, so removing it makes the
                    // two engines agree *more*. It measures 1.1% on `calls` and 2.1% on
                    // `nqueens`, and it is reverted again for the reason the first attempt
                    // recorded: what a frame holds when the compiler is wrong about that
                    // argument must not depend on which engine is running. The differential
                    // test exists to catch a disagreement, not to be the only thing standing
                    // between a stale slot and a wrong answer.
                    //
                    // See "What did not work" in docs/performance.md. It is cheap enough to
                    // keep -- one store per eight bytes, and `fib`'s frame is one store.
                    if (frameBytes <= 128) {
                        // One zero, reused. Loading it inside the loop was an immediate per
                        // store -- two instructions per eight bytes for nothing.
                        assembler.movImm(kTmp1, Width::Qword, 0);
                        for (std::uint64_t at = 0; at < frameBytes; at += 8) {
                            assembler.mov(mem(kRegA, static_cast<std::int32_t>(at)), kTmp1,
                                          Width::Qword);
                        }
                    } else {
                        assembler.mov(kArg1, kRegA);
                        assembler.movImm(kArg2, Width::Qword, 0);
                        assembler.movImm(kArg3, Width::Dword,
                                         static_cast<std::int32_t>(frameBytes));
                        assembler.callAbsolute(reinterpret_cast<const void*>(&std::memset));
                        assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(kCallHostSlot)));
                    }

                    // Copy the arguments. Offsets and widths are constants, and the value is
                    // already eight bytes in this frame, so each one is a load and a store.
                    for (int i = 0; i < argc; ++i) {
                        const ParamInfo& param = callee.params[static_cast<std::size_t>(i)];
                        assembler.mov(kTmp1, mem(Reg::Rsp,
                                                 slotOffset(firstArgument +
                                                            static_cast<std::size_t>(i))));
                        const Width width = param.size >= 8   ? Width::Qword
                                            : param.size >= 4 ? Width::Dword
                                            : param.size >= 2 ? Width::Word
                                                              : Width::Byte;
                        assembler.mov(mem(kRegA, static_cast<std::int32_t>(param.offset)), kTmp1,
                                      width);
                    }

                    // The setup the callee reads: its frame base, the page already resolved,
                    // and the slot its result belongs in. `base` was written here when the
                    // frame was pushed, so the copy this used to be is gone.

                    // `CallSetup::firstPage` was already produced where the host address was
                    // resolved, because the fast path there establishes the same fact; only
                    // `resultSlot` is left to fill.
                    assembler.lea(kRegA, mem(Reg::Rsp, slotOffset(resultSlotI)));
                    assembler.mov(mem(Reg::Rsp, slotOffset(kCallSetupSlot + 2)), kRegA);

                    // The call. 48 bytes: 32 of shadow space and one stack argument.
                    constexpr std::int32_t kInlineCallBytes = 48;
                    assembler.subImm(Reg::Rsp, kInlineCallBytes);
                    assembler.mov(kArg1, kRegVm);
                    assembler.mov(kArg2, kRegProcess);
                    assembler.mov(kArg3, mem(Reg::Rsp, slotOffset(kCallFrameSlot) + kInlineCallBytes));
                    assembler.mov(kArg4, kRegError);
                    assembler.lea(kRegA, mem(Reg::Rsp, slotOffset(kCallSetupSlot) + kInlineCallBytes));
                    assembler.mov(mem(Reg::Rsp, 32), kRegA);
                    if (runtimeEntry) {
                        assembler.mov(kTmp2, mem(Reg::Rsp, slotOffset(kCallEntrySlot) +
                                                               kInlineCallBytes));
                        assembler.callReg(kTmp2);
                    } else {
                        assembler.callAbsolute(
                            reinterpret_cast<const void*>(target.entry));
                    }
                    assembler.addImm(Reg::Rsp, kInlineCallBytes);

                    // No bail and no process, so the outcome is trap or finish. The callee
                    // wrote its result into `resultSlot` and left the frame for this side to
                    // pop, which is what `CallSetup::resultSlot` requires of it.
                    //
                    // A trap returns zero and has already put its reason in `*error` -- the
                    // callee's prologue says "call depth exceeded", an arithmetic limb says
                    // "integer overflow". Jumping to `trapExit` here replaced that reason with
                    // this function's own default, so every trap raised inside a callee arrived
                    // as "integer overflow in compiled code": a message that names a cause the
                    // program never had. `failureExit` returns zero without touching `*error`,
                    // which is what "the callee already said why" means.
                    assembler.test(kRegA, kRegA, Width::Qword);
                    assembler.jcc(Cond::Equal, failureExit);
                    assembler.cmpImm(kRegA, 1);
                    assembler.jcc(Cond::NotEqual, failureExit);
                    assembler.mov(kTmp1, mem(kRegProcess,
                                             static_cast<std::int32_t>(VM::JitBridge::kFramesCountOffset)));
                    assembler.subImm(kTmp1, 1);
                    assembler.mov(mem(kRegProcess,
                                      static_cast<std::int32_t>(VM::JitBridge::kFramesCountOffset)),
                                  kTmp1);
                    assembler.mov(kTmp1, mem(Reg::Rsp, slotOffset(kCallFrameSlot)));
                    assembler.mov(mem(kRegProcess, stackTopAt), kTmp1);
                }
            }
            if (inlined) {
                depth = firstArgument - aggregateSlots;
                if (callee.returnsValue) {
                    ++depth;
                }
                if (runtimeEntry) {
                    //  Both paths converge here. A null entry at run time falls into the
                    //  general call below, which is correct for every case -- it is what the
                    //  recursion used before the entry could be read from a slot.
                    assembler.jmp(afterCall);
                    assembler.bind(slowCall);
                } else {
                    break;
                }
            }

            // The fifth argument onwards go on the stack, 32 bytes of shadow space first.
            //
            // 80, not 64: there are five of them now -- args, pointerMask, out, error and the
            // aggregate destination -- so the last sits at offset 64. Both sizes are multiples
            // of 16, which keeps rsp aligned at the call; a misaligned call breaks SSE spills
            // in the callee and shows up as a crash far from here.
            constexpr std::int32_t kCallBytes = 80;
            // Where the result lands. For an aggregate the destination slot sits below the
            // arguments and becomes the result slot once the callee has filled it -- the same
            // accounting the interpreter does when it trims the stack.
            const std::size_t resultSlot = firstArgument - aggregateSlots;
            assembler.subImm(Reg::Rsp, kCallBytes);
            assembler.lea(kRegA, mem(Reg::Rsp, static_cast<std::int32_t>(slotOffset(firstArgument)) + kCallBytes));
            assembler.mov(mem(Reg::Rsp, 32), kRegA);          // args
            assembler.movImm(kRegA, Width::Dword, static_cast<std::int32_t>(pointerMask));
            assembler.mov(mem(Reg::Rsp, 40), kRegA);          // pointerMask
            assembler.lea(kRegA, mem(Reg::Rsp, static_cast<std::int32_t>(slotOffset(resultSlot)) + kCallBytes));
            assembler.mov(mem(Reg::Rsp, 48), kRegA);          // out
            assembler.mov(mem(Reg::Rsp, 56), kRegError);
            if (aggregateSlots != 0) {
                assembler.mov(kRegA, mem(Reg::Rsp,
                                         static_cast<std::int32_t>(slotOffset(resultSlot)) + kCallBytes));
                assembler.mov(mem(Reg::Rsp, 64), kRegA);      // aggregateDestination
            } else {
                assembler.movImm(kRegA, Width::Qword, 0);
                assembler.mov(mem(Reg::Rsp, 64), kRegA);
            }
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::callFromSlots));
            assembler.addImm(Reg::Rsp, kCallBytes);
            assembler.test(kRegA, kRegA, Width::Byte);
            assembler.jcc(Cond::Equal, failureExit);
            depth = resultSlot;
            if (callee.returnsValue) {
                ++depth;
            }
            if (runtimeEntry) {
                assembler.bind(afterCall);
            }
            break;
        }

        case OpCode::Jump: {
            if (isBackEdge[ip]) {
                emitBudgetTick();
            }
            assembler.jmp(labels[static_cast<std::size_t>(inst.a)]);
            break;
        }

        case OpCode::JumpIfFalse:
        case OpCode::JumpIfTrue: {
            if (depth == 0) {
                refusal = "stack underflow in a conditional jump";
                break;
            }
            --depth;
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(depth)));
            assembler.test(kRegA, kRegA, Width::Byte);
            const Cond taken = inst.op == OpCode::JumpIfTrue ? Cond::NotEqual : Cond::Equal;
            if (isBackEdge[ip]) {
                // Only the taken branch loops, so the charge goes on that path.
                auto skip = assembler.newLabel();
                assembler.jcc(taken == Cond::NotEqual ? Cond::Equal : Cond::NotEqual, skip);
                emitBudgetTick();
                assembler.jmp(labels[static_cast<std::size_t>(inst.a)]);
                assembler.bind(skip);
            } else {
                assembler.jcc(taken, labels[static_cast<std::size_t>(inst.a)]);
            }
            break;
        }

        case OpCode::CallIndirect: {
            // A call through a `Func` value: the target is on the expression stack, above the
            // arguments, so nothing about the callee is known here -- not its frame size, not
            // its entry, not whether it compiled. Everything goes through `callFromSlots`,
            // which resolves the index, compiles the callee if that has not happened yet, and
            // dispatches.
            //
            // That is the whole difference from `CALL`: a direct call inlines the frame push
            // when the callee is compiled, and this cannot. It is still worth lowering rather
            // than handing the function back to the interpreter, because the alternative is
            // what it was -- `applyTo` and `compose` in `tests/func_check.ax` were refused
            // outright, so every higher-order helper in a program ran interpreted.
            const int argc = inst.b < 0 ? 0 : inst.b;
            //  0 = no result, 1 = scalar, 2 = aggregate. See `IRGenExpr` for why the third
            //  state exists: an aggregate result is written through a destination the caller
            //  supplies, and that destination sits one slot below the arguments.
            const int indirectResult = inst.a;
            const bool indirectReturnsValue = indirectResult != 0;
            const std::size_t aggregateSlots = indirectResult == 2 ? 1 : 0;
            if (argc > 8) {
                refusal = "indirect call with more than eight arguments";
                break;
            }
            if (depth < static_cast<std::size_t>(argc) + 1 + aggregateSlots) {
                refusal = "stack underflow in CALL_INDIRECT";
                break;
            }
            const std::size_t handleSlot = depth - 1;
            const std::size_t firstArgument = handleSlot - static_cast<std::size_t>(argc);
            //  Where the result lands: for an aggregate, the destination slot the caller pushed
            //  below the arguments becomes the result slot once the callee has filled it -- the
            //  same accounting the direct call does.
            const std::size_t resultSlot = firstArgument - aggregateSlots;

            // The handle is `calleeIndex + 1`, so a zeroed slot traps rather than calling the
            // first function in the module. Same check as the interpreter's.
            assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(handleSlot)));
            auto handleOk = assembler.newLabel();
            assembler.cmpImm(kRegA, 1);
            assembler.jcc(Cond::AboveEqual, handleOk);
            assembler.mov(kArg1, kRegError);
            assembler.movImmAddress(kArg2, kNullHandleMessage.c_str());
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::setTrapMessage));
            assembler.movImm(kRegA, Width::Qword, 0);
            assembler.jmp(failureExit);
            assembler.bind(handleOk);
            assembler.subImm(kRegA, 1);
            assembler.mov(kTmp1, kRegA);      // the index, kept across the setup below

            constexpr std::int32_t kIndirectCallBytes = 80;
            assembler.subImm(Reg::Rsp, kIndirectCallBytes);
            assembler.lea(kRegA, mem(Reg::Rsp,
                                     static_cast<std::int32_t>(slotOffset(firstArgument)) +
                                         kIndirectCallBytes));
            assembler.mov(mem(Reg::Rsp, 32), kRegA);          // args
            //  The pointer mask is derived from the callee inside the bridge: the call site
            //  knows the signature, but not which function will satisfy it, and the mask has
            //  to describe the callee's parameters. `kDeriveMask` says that.
            assembler.movImm(kRegA, Width::Dword,
                             static_cast<std::int32_t>(VM::JitBridge::kDeriveMask));
            assembler.mov(mem(Reg::Rsp, 40), kRegA);          // pointerMask
            assembler.lea(kRegA, mem(Reg::Rsp,
                                     static_cast<std::int32_t>(slotOffset(resultSlot)) +
                                         kIndirectCallBytes));
            assembler.mov(mem(Reg::Rsp, 48), kRegA);          // out: where the result belongs
            assembler.mov(mem(Reg::Rsp, 56), kRegError);
            if (aggregateSlots != 0) {
                //  The destination is an address the caller pushed, so it is read as a value --
                //  exactly what the direct call passes.
                assembler.mov(kRegA, mem(Reg::Rsp,
                                         static_cast<std::int32_t>(slotOffset(resultSlot)) +
                                             kIndirectCallBytes));
            } else {
                assembler.movImm(kRegA, Width::Qword, 0);
            }
            assembler.mov(mem(Reg::Rsp, 64), kRegA);          // aggregateDestination
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kRegProcess);
            assembler.mov(kArg3, kTmp1);
            assembler.movImm(kArg4, Width::Dword, argc);
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::callFromSlots));
            assembler.addImm(Reg::Rsp, kIndirectCallBytes);
            assembler.test(kRegA, kRegA, Width::Byte);
            assembler.jcc(Cond::Equal, failureExit);
            depth = resultSlot;
            if (indirectReturnsValue) {
                ++depth;
            }
            break;
        }

        case OpCode::TailCall: {
            // A tail call to *this* function becomes a loop: overwrite the parameters where
            // they already are and jump back to the body.
            //
            // Nothing else in the frame has to be rebuilt. `frameBase` is unchanged, so the
            // pinned pages, the two promoted slot addresses and the budget seed are all still
            // valid -- the frame is the same frame at the same depth. That is why this is a
            // few stores and a jump rather than the tail-call machinery a general callee
            // would need.
            //
            // A tail call to a *different* function is refused, and the refusal costs the
            // whole function. It cannot be a `call`, because the callee's frame replaces this
            // one and control has to return to this function's caller -- which means
            // reproducing the frame pop and the fifth-argument convention on the native stack
            // for a callee that might itself be interpreted. Refusing keeps the two engines
            // agreeing: an interpreted `count(20000, 0)` finishes, so compiled code must too,
            // and the honest way to get there is not to compile the function at all.
            if (inst.a < 0 || static_cast<std::size_t>(inst.a) >= module.functions.size()) {
                refusal = "invalid tail call target";
                break;
            }
            const bool isSelfCall =
                &module.functions[static_cast<std::size_t>(inst.a)] == &function;
            const int argc = inst.b < 0 ? 0 : inst.b;
            if (depth < static_cast<std::size_t>(argc)) {
                refusal = "stack underflow in TAIL_CALL";
                break;
            }
            const Function& tailCallee =
                module.functions[static_cast<std::size_t>(inst.a)];
            // Every parameter has to be one this file can store inline, checked before any
            // code is emitted so a refusal does not leave half a loop behind.
            const std::size_t count = std::min(static_cast<std::size_t>(argc),
                                               tailCallee.params.size());
            for (std::size_t i = 0; i < count; ++i) {
                const ParamInfo& param = tailCallee.params[i];
                if (param.aggregate || !intInfoOf(module, param.memType).supported) {
                    refusal = "tail call with a parameter the JIT does not inline";
                    break;
                }
            }
            if (!refusal.empty()) {
                break;
            }
            const std::size_t firstArgument = depth - static_cast<std::size_t>(argc);
            auto bail = assembler.newLabel();
            for (std::size_t i = 0; i < count; ++i) {
                const ParamInfo& param = tailCallee.params[i];
                const IntInfo info = intInfoOf(module, param.memType);
                auto slow = assembler.newLabel();
                auto done = assembler.newLabel();
                //  Address first: it may need a page resolve, and the value is still in this
                //  frame's native slot either way -- the two live in different memories, so
                //  writing one cannot disturb the other. That is what makes the order safe
                //  here and not in the interpreter's aggregate path.
                emitSlotAddress(param.offset, info.bits, slow);
                assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(firstArgument + i)));
                assembler.mov(mem(kTmp1, 0), kRegA, widthOfBits(info.bits));
                assembler.jmp(done);
                assembler.bind(slow);
                //  A parameter that straddles a page cannot be stored with one mov. Handing
                //  back to the interpreter is safe here: it re-reads the arguments from the
                //  value stack, which this sequence has not touched.
                assembler.jmp(bail);
                assembler.bind(done);
            }
            if (isSelfCall) {
                // The expression stack is empty at the top of the body, which is what it was
                // when the prologue fell into it.
                depth = 0;
                assembler.jmp(functionBody);

                assembler.bind(bail);
                assembler.mov(kArg1, kRegProcess);
                assembler.movImm(kArg2, Width::Qword, static_cast<std::int64_t>(ip));
                assembler.callAbsolute(
                    reinterpret_cast<const void*>(&jitbridge::bailToInterpreter));
                assembler.movImm(kRegA, Width::Dword, 3);
                assembler.jmp(failureExit);
                break;
            }

            // ── a tail call to a different function ──────────────────────────────────────────
            //
            // The callee's frame replaces this one, so control must reach *this* function's
            // caller when the callee returns. That cannot be a `call`: it would push a native
            // frame, and the whole point is not to. It is a `jmp` to the callee's entry after
            // this frame has been unwound, which leaves the return address this function was
            // given sitting exactly where the callee expects its own.
            //
            // What has to be true for the jump:
            //
            //   * the callee's body cannot hand control back to the interpreter. A bail is
            //     finished by the interpreter, and it returns through `failureExit`, which pops
            //     this function's frame -- a frame this jump has already unwound. That is not
            //     slow, it is a corrupted stack;
            //   * it returns no aggregate: an aggregate result is written through a destination
            //     pointer that `IRGen` refuses to pass to a tail call in the first place;
            //   * its frame fits where this one was, checked against the stack bound.
            //
            // The first is a run-time property here, not a compile-time one. Mutual recursion
            // cannot resolve either function's entry while the other is being compiled, so the
            // target is read from the cache's `EntrySlot` at run time -- the same mechanism self
            // recursion uses. `tailReady` says whether the jump is sound; when it is zero the
            // sequence falls back to a real call for this one invocation, which compiles the
            // callee as a side effect, so the next one takes the jump.
            //
            // The `CallSetup` is carried across. The caller of *this* function passed one --
            // it names the slot the result belongs in -- and the callee has to receive the same
            // pointer, or its result goes to the value stack instead of that slot and the
            // caller reads whatever was there before.
            if (tailCallee.returnsAggregate) {
                refusal = "tail call to a function returning an aggregate";
                break;
            }
            if (cache == nullptr) {
                refusal = "tail call without a cache to read the entry from";
                break;
            }
            //  Two ways to reach the callee, and which one is available is decided here.
            //
            //  When the target can be resolved at compile time -- the acyclic case, and the
            //  common one -- the address is baked in and the jump costs nothing extra. That
            //  matters: `wordcount` tail-calls through a one-line wrapper 40 800 times, and
            //  making it read a slot each time measured 6% slower.
            //
            //  When it cannot -- mutual recursion, where neither function's entry exists while
            //  the other is being compiled -- the target is read from the cache's `EntrySlot`
            //  at run time, and a slot that is not ready yet falls back to a real call for that
            //  one invocation. That call compiles the callee, so the next one takes the jump.
            EntrySlot* const tailSlot = cache->slotFor(static_cast<std::size_t>(inst.a));
            CompiledTarget direct;
            {
                std::string ignored;
                direct = cache->targetFor(module, static_cast<std::size_t>(inst.a), ignored);
            }
            const bool resolvedHere = direct.entry != nullptr && !direct.hasBail;
            auto tailFallback = assembler.newLabel();
            if (!resolvedHere) {
                // `tailReady` is the second word. Non-zero means the callee is compiled and
                // cannot bail, which is the only state the jump is sound in.
                assembler.movImmAddress(kTmp1, &tailSlot->tailReady);
                assembler.mov(kTmp2, mem(kTmp1, 0), Width::Qword);
                assembler.test(kTmp2, kTmp2, Width::Qword);
                assembler.jcc(Cond::Equal, tailFallback);
            }

            // Copy the arguments into the callee's frame, which is this frame.
            //
            // The values are in this function's native slots and the destinations are in VM
            // memory, so the two cannot overlap and the copies can be made one at a time.
            for (std::size_t i = 0; i < count; ++i) {
                const ParamInfo& param = tailCallee.params[i];
                const IntInfo info = intInfoOf(module, param.memType);
                auto slow = assembler.newLabel();
                auto done = assembler.newLabel();
                emitSlotAddress(param.offset, info.bits, slow);
                assembler.mov(kRegA, mem(Reg::Rsp, slotOffset(firstArgument + i)));
                assembler.mov(mem(kTmp1, 0), kRegA, widthOfBits(info.bits));
                assembler.jmp(done);
                assembler.bind(slow);
                assembler.jmp(bail);
                assembler.bind(done);
            }

            // The frame record: same slot, new function, resume ip 0. The base does not move.
            {
                const std::int32_t stackTopAt =
                    static_cast<std::int32_t>(VM::JitBridge::stackTopOffset());
                const std::uint64_t tailFrameSize =
                    std::max<std::uint64_t>(tailCallee.frameSize, 8);
                assembler.mov(kRegA, mem(kRegProcess,
                                         static_cast<std::int32_t>(
                                             VM::JitBridge::kFramesCountOffset)));
                assembler.subImm(kRegA, 1);
                assembler.mov(kTmp1, mem(kRegProcess,
                                         static_cast<std::int32_t>(
                                             VM::JitBridge::kFramesSlotsOffset)));
                assembler.lea(kTmp2, memIndex(kRegA, kRegA, 2, 0));
                assembler.shl(kTmp2, 3, Width::Qword);
                assembler.add(kTmp1, kTmp2, Width::Qword);
                assembler.movImmAddress(kTmp2, &tailCallee);
                assembler.mov(mem(kTmp1, 0), kTmp2, Width::Qword);
                assembler.movImm(kTmp2, Width::Qword, 0);
                assembler.mov(mem(kTmp1, 8), kTmp2, Width::Qword);

                // `stackTop` follows the callee's frame, which may be smaller or larger than
                // this one. Larger is fine while it stays inside the stack, which is what the
                // bound below checks.
                assembler.mov(kTmp2, kRegBase);
                assembler.addImm(kTmp2, static_cast<std::int32_t>(tailFrameSize));
                assembler.mov(kTmp1, mem(kRegProcess,
                                         static_cast<std::int32_t>(
                                             VM::JitBridge::stackLimitOffset())));
                auto tailFits = assembler.newLabel();
                assembler.cmp(kTmp2, kTmp1, Width::Qword);
                assembler.jcc(Cond::BelowEqual, tailFits);
                //  `&tailCallee` and the callee's own size: this bound belongs to the frame
                //  being reused, which is not this function's.
                assembler.movImmAddress(kArg1, &tailCallee);
                assembler.mov(kArg2, kRegError);
                assembler.movImm(kArg3, Width::Qword,
                                 static_cast<std::int64_t>(tailFrameSize));
                //  `kTmp1` holds the limit here; `kRegA` is free and reloaded with zero a few
                //  instructions below anyway. Same hazard as the prologue's copy: the fourth
                //  register argument is not type-checked.
                assembler.mov(kArg4, kTmp1);
                assembler.mov(kRegA, mem(kRegProcess,
                                         static_cast<std::int32_t>(
                                             VM::JitBridge::stackBaseOffset())));
                assembler.sub(kArg4, kRegA);
                assembler.callAbsolute(
                    reinterpret_cast<const void*>(&jitbridge::raiseStackTrap));
                assembler.movImm(kRegA, Width::Qword, 0);
                assembler.jmp(failureExit);
                assembler.bind(tailFits);
                assembler.mov(mem(kRegProcess, stackTopAt), kTmp2);
            }

            // Carry the setup across, then unwind and jump.
            //
            // The setup this function was given sits at `arg5Offset` from its `rsp`; the callee
            // will look for it 40 bytes past the return address, which is where a `call` would
            // have put it. Both are relative to the same return address, so the copy has to
            // happen after the unwind -- hence a register to hold it across.
            assembler.mov(kRegA, mem(Reg::Rsp, arg5Offset));
            //  The three argument registers the callee reads. Taken from this function's own
            //  registers first, because the `pop`s below restore the caller's values into them.
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kRegProcess);
            assembler.mov(kArg3, kRegBase);
            assembler.mov(kArg4, kRegError);
            assembler.mov(kTmp1, kRegA);
            if (!usesSecondSlot) {
                //  Only when the frame size is the six-push one: with `rdi` pushed as well the
                //  return address sits eight bytes higher, and `arg5Offset` already accounts
                //  for it, so the popped `rsp` differs too. Both cases are the same formula
                //  with the flag applied once.
                assembler.addImm(Reg::Rsp, frameBytes);
                assembler.pop(Reg::R15);
                assembler.pop(Reg::R14);
                assembler.pop(Reg::R13);
                assembler.pop(Reg::R12);
                assembler.pop(Reg::Rbp);
                assembler.pop(Reg::Rbx);
            } else {
                assembler.addImm(Reg::Rsp, frameBytes);
                assembler.pop(Reg::Rdi);
                assembler.pop(Reg::R15);
                assembler.pop(Reg::R14);
                assembler.pop(Reg::R13);
                assembler.pop(Reg::R12);
                assembler.pop(Reg::Rbp);
                assembler.pop(Reg::Rbx);
            }
            assembler.mov(mem(Reg::Rsp, 40), kTmp1);
            if (resolvedHere) {
                assembler.movImmAddress(kRegA, reinterpret_cast<const void*>(direct.entry));
            } else {
                //  Read the entry again rather than keeping it in a register across the unwind:
                //  every callee-saved register was just restored to the *caller's* values, and
                //  the copies above clobbered the scratch ones. The slot cannot change once
                //  written, so the second read sees what the check saw.
                assembler.movImmAddress(kTmp1, &tailSlot->entry);
                assembler.mov(kRegA, mem(kTmp1, 0), Width::Qword);
            }
            assembler.jmpReg(kRegA);
            //  Control left this body for good: the callee returns to this function's caller.
            //  Without this the check at the end of the lowering sees a body that "falls off
            //  the end" and refuses the function -- which is exactly how a one-line wrapper
            //  became un-compilable and cost `wordcount` 27%.
            emittedReturn = true;

            // ── the callee is not jumpable yet ───────────────────────────────────────────────
            //
            // Not compiled, or compiled with a hand-off. Do a real call for this invocation and
            // return its result, which is what `TAIL_CALL` means -- only the frame accounting
            // differs, and it has to grow by one. Reached once per callee in practice: the call
            // goes through `callFromSlots`, which compiles what it calls, so `tailReady` is set
            // by the time this instruction runs again.
            //
            // The frame is untouched at this point -- the check is the first thing the sequence
            // does, before the arguments are copied -- so the general call path is usable as-is.
            assembler.bind(tailFallback);
            {
                constexpr std::int32_t kTailCallBytes = 80;
                const std::size_t resultSlot = depth - static_cast<std::size_t>(argc);
                std::uint32_t tailMask = 0;
                for (int i = 0; i < argc; ++i) {
                    const ParamInfo* param =
                        i < static_cast<int>(tailCallee.params.size())
                            ? &tailCallee.params[static_cast<std::size_t>(i)]
                            : nullptr;
                    if (param != nullptr &&
                        (param->aggregate || isPointerType(module, param->memType))) {
                        tailMask |= 1u << i;
                    }
                }
                assembler.subImm(Reg::Rsp, kTailCallBytes);
                assembler.lea(kRegA, mem(Reg::Rsp,
                                         static_cast<std::int32_t>(slotOffset(firstArgument)) +
                                             kTailCallBytes));
                assembler.mov(mem(Reg::Rsp, 32), kRegA);          // args
                assembler.movImm(kRegA, Width::Dword, static_cast<std::int32_t>(tailMask));
                assembler.mov(mem(Reg::Rsp, 40), kRegA);          // pointerMask
                assembler.lea(kRegA, mem(Reg::Rsp,
                                         static_cast<std::int32_t>(slotOffset(resultSlot)) +
                                             kTailCallBytes));
                assembler.mov(mem(Reg::Rsp, 48), kRegA);          // out
                assembler.mov(mem(Reg::Rsp, 56), kRegError);
                assembler.movImm(kRegA, Width::Qword, 0);
                assembler.mov(mem(Reg::Rsp, 64), kRegA);          // aggregateDestination
                assembler.mov(kArg1, kRegVm);
                assembler.mov(kArg2, kRegProcess);
                assembler.movImm(kArg3, Width::Dword, inst.a);
                assembler.movImm(kArg4, Width::Dword, argc);
                assembler.callAbsolute(
                    reinterpret_cast<const void*>(&jitbridge::callFromSlots));
                assembler.addImm(Reg::Rsp, kTailCallBytes);
                assembler.test(kRegA, kRegA, Width::Byte);
                assembler.jcc(Cond::Equal, failureExit);
            }
            //  `emitReturn` ends in a jump to `failureExit`, so nothing falls through to the
            //  bail block below -- but the label still has to be bound, and the parameter
            //  copies above reach it.
            emitReturn(tailCallee.returnsValue, depth - static_cast<std::size_t>(argc));
            emittedReturn = true;

            assembler.bind(bail);
            assembler.mov(kArg1, kRegProcess);
            assembler.movImm(kArg2, Width::Qword, static_cast<std::int64_t>(ip));
            assembler.callAbsolute(
                reinterpret_cast<const void*>(&jitbridge::bailToInterpreter));
            assembler.movImm(kRegA, Width::Dword, 3);
            assembler.jmp(failureExit);
            break;
        }

        case OpCode::RetLocal: {
            // `LOAD_LOCAL slot; RET`: read the return slot and return it.
            //
            // Lowered as a load followed by the same `returnToCaller` call that `Ret` emits,
            // which is what the two instructions meant together. The value never reaches the
            // value stack: it goes from the frame slot into the third argument register.
            const IntInfo info = intInfoOf(module, function.returnMemType);
            if (!info.supported) {
                refusal = "return of a type the JIT does not inline";
                break;
            }
            if (depth >= kMaxValueSlots) {
                refusal = "expression stack deeper than the JIT supports";
                break;
            }
            auto slow = assembler.newLabel();
            auto done = assembler.newLabel();
            emitScalarLoad(inst.a, info.bits, info.isUnsigned, slow);
            assembler.mov(mem(Reg::Rsp, slotOffset(depth)), kRegA);
            assembler.jmp(done);
            assembler.bind(slow);
            emitHelperLoad(inst.a, function.returnMemType, depth);
            assembler.bind(done);
            emitReturn(/*hasResult=*/true, depth);
            emittedReturn = true;
            break;
        }

        case OpCode::Ret: {
            if (function.returnsValue) {
                if (depth == 0) {
                    refusal = "missing return value";
                    break;
                }
                --depth;
                emitReturn(/*hasResult=*/true, depth);
            } else {
                emitReturn(/*hasResult=*/false, 0);
            }
            emittedReturn = true;
            break;
        }

        case OpCode::Halt: {
            emitReturn(/*hasResult=*/false, 0);
            emittedReturn = true;
            break;
        }

        case OpCode::SafePoint: {
            if (safePointsAreNoOps) {
                break;
            }
            // A yield is only safe with an empty expression stack. The compiled body keeps
            // its operands in frame slots, but the interpreter resumes at `ip + 1` from
            // `process.stack` -- which knows nothing about them. IRGen emits a safe point
            // before *every* call, precisely where the arguments are already pushed, so
            // yielding there handed the interpreter an empty value stack and the CALL it
            // resumed on popped from it: "stack underflow in CALL". A single-process
            // program never yielded, which is why this only appeared once calls were
            // compiled inside a program that also ran a second process.
            //
            // The event phase runs at every safe point, yield or not, because the
            // interpreter runs it at every safe point. Only the *yield* needs an empty
            // expression stack -- the interpreter resumes at `ip + 1` from
            // `process.stack`, which knows nothing about this function's frame slots.
            //
            // Resume point for the interpreter if we yield; the interpreter's own handler
            // has already advanced past the instruction when it writes ip back.
            assembler.mov(kArg1, kRegVm);
            assembler.mov(kArg2, kRegProcess);
            assembler.movImm(kArg3, Width::Qword, static_cast<std::int64_t>(ip + 1));
            assembler.mov(kArg4, kRegError);
            assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::safePoint));

            auto after = assembler.newLabel();
            auto isTrap = assembler.newLabel();
            // 2 -- an event handler trapped; `*error` already says what.
            assembler.cmpImm(kRegA, 2);
            assembler.jcc(Cond::Equal, isTrap);
            // 1 -- a yield was asked for. Honoured only with an empty stack; skipped
            // otherwise, which costs preemption granularity and nothing else.
            if (depth != 0) {
                assembler.jmp(after);
            } else {
                assembler.test(kRegA, kRegA, Width::Byte);
                assembler.jcc(Cond::Equal, after);
                assembler.movImm(kRegA, Width::Dword, 2);
                assembler.jmp(failureExit);
            }
            assembler.bind(isTrap);
            assembler.movImm(kRegA, Width::Dword, 0);
            assembler.jmp(failureExit);
            assembler.bind(after);
            break;
        }

        default:
            refusal = std::string("unsupported opcode ") +
                      std::string(opCodeName(inst.op));
            break;
        }
    }

    if (!refusal.empty()) {
        whyNot = "in '" + function.name + "': " + refusal;
        return nullptr;
    }

    // Anything the early hand-off left behind needs its own hand-off, not a shared
    // unreachable address. A conditional jump whose target is past `bailIp` -- the
    // false branch of `if (rare) { print(...); }`, say -- arrives at that target
    // directly, and binding it to code that falls into the epilogue would return a
    // garbage result code. Each stub names its own ip, so the interpreter resumes at
    // the instruction the compiled path was about to run.
    for (std::size_t i = 0; i < codeSize; ++i) {
        if (labels[i] == kNoLabel || labelBound[i]) {
            continue;
        }
        assembler.bind(labels[i]);
        assembler.mov(kArg1, kRegProcess);
        assembler.movImm(kArg2, Width::Qword, static_cast<std::int64_t>(i));
        assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::bailToInterpreter));
        assembler.movImm(kRegA, Width::Dword, 3);
        assembler.jmp(failureExit);
    }

    if (!emittedReturn) {
        if (depth != 0 || function.returnsValue) {
            whyNot = "in '" + function.name +
                     "': falls off the end with a value still on the stack";
            return nullptr;
        }
        // A `void` function that falls off the end: no value, so nothing to deliver, but the
        // frame still has to go somewhere -- `emitReturn` decides who pops it.
        emitReturn(/*hasResult=*/false, 0);
    }

    // Each trap block ends with a jump. Without one it falls through into the next and the
    // last message wins -- which is how an integer overflow once reported itself as a null
    // pointer while the trap itself was correct.
    auto emitTrapBlock = [&](X64Assembler::Label label, const char* message) {
        assembler.bind(label);
        assembler.mov(kArg1, kRegError);
        assembler.movImmAddress(kArg2, message);
        assembler.callAbsolute(
            reinterpret_cast<const void*>(&jitbridge::setTrapMessage));
        assembler.movImm(kRegA, Width::Qword, 0);
        assembler.jmp(failureExit);
    };
    assembler.bind(budgetExit);
    assembler.mov(kArg1, kRegError);
    assembler.movImmAddress(kArg2, kBudgetMessage.c_str());
    assembler.callAbsolute(reinterpret_cast<const void*>(&jitbridge::setTrapMessage));
    assembler.movImm(kRegA, Width::Dword, 0);
    assembler.jmp(failureExit);

    emitTrapBlock(trapExit, kOverflowMessage);
    emitTrapBlock(divZeroExit, kDivideByZeroMessage);
    emitTrapBlock(nullExit, kNullPointerMessage);
    emitTrapBlock(boundsExit, kBoundsMessage);
    emitTrapBlock(arenaExit, kArenaMessage.c_str());
    //  The depth check has no block of its own: it sets its message in the prologue and leaves
    //  directly, because a conditional jump to a label thousands of bytes away was not
    //  surviving the patch -- it fell through and the program trapped somewhere later with the
    //  wrong reason. The stack check below is reached from the same prologue and is a short
    //  jump, which is why it keeps the block.
    emitTrapBlock(nativeStackExit, kNativeStackMessage);

    assembler.bind(failureExit);
    assembler.addImm(Reg::Rsp, frameBytes);
    //  Reverse of the prologue's pushes, `rsi` then `rdi` when they were pushed.
    if (usesFourthSlot) {
        assembler.pop(Reg::R15);
    }
    if (usesThirdSlot) {
        assembler.pop(Reg::Rsi);
    }
    if (usesSecondSlot) {
        assembler.pop(Reg::Rdi);
    }
    assembler.pop(Reg::R15);
    assembler.pop(Reg::R14);
    assembler.pop(Reg::R13);
    assembler.pop(Reg::R12);
    assembler.pop(Reg::Rbp);
    assembler.pop(Reg::Rbx);
    assembler.ret();

    auto block = assembler.finalize();
    if (!block) {
        whyNot = "in '" + function.name + "': the assembler could not produce "
                 "executable code";
        return nullptr;
    }
    if (layout != nullptr) {
        //  Taken after finalize(): the jump displacements are patched in place there, so
        //  hashing before it would fingerprint placeholders instead of the real branches.
        layout->codeSize = assembler.bytes().size();
        layout->fingerprint =
            jit::codeFingerprint(assembler.bytes(), assembler.addressOffsets());
    }
    return block;
}

} // namespace acvm

namespace acvm {

JitCache::PrecompileReport JitCache::precompile(const Module& module) {
    PrecompileReport report;
    report.considered = module.functions.size();
    if (mode == JitMode::Off) {
        return report;
    }

    //  The reachable set, and the two facts that make walking it worth the code: whether the
    //  walk saw an indirect call, and which functions it reached. `CALL_INDIRECT` names no
    //  callee -- the target is a run-time handle -- so a program containing one may call a
    //  function this walk never visits. That is reported rather than papered over.
    std::vector<bool> reached(module.functions.size(), false);
    std::vector<std::size_t> pending;
    if (module.entryPoint >= 0 &&
        static_cast<std::size_t>(module.entryPoint) < module.functions.size()) {
        reached[static_cast<std::size_t>(module.entryPoint)] = true;
        pending.push_back(static_cast<std::size_t>(module.entryPoint));
    }
    while (!pending.empty()) {
        const std::size_t at = pending.back();
        pending.pop_back();
        const Function& current = module.functions[at];
        for (const Instruction& inst : current.code) {
            if (inst.op == OpCode::CallIndirect) {
                report.indirect = true;
                continue;
            }
            if (inst.op != OpCode::Call && inst.op != OpCode::TailCall) {
                continue;
            }
            if (inst.a < 0 || static_cast<std::size_t>(inst.a) >= module.functions.size()) {
                continue;
            }
            const auto callee = static_cast<std::size_t>(inst.a);
            if (!reached[callee]) {
                reached[callee] = true;
                pending.push_back(callee);
            }
        }
    }

    const std::size_t before = m_compiled;
    const auto started = std::chrono::steady_clock::now();
    std::string reason;
    for (std::size_t i = 0; i < module.functions.size(); ++i) {
        if (!reached[i]) {
            continue;
        }
        //  Not counted as an invocation: this pass is the build, not a call.
        entryFor(module, i, reason, /*countInvocation=*/false);
        if (i < m_entries.size() && m_entries[i].refused) {
            ++report.refused;
        }
        reason.clear();
    }
    report.compiled = m_compiled - before;
    const auto finished = std::chrono::steady_clock::now();
    report.milliseconds =
        std::chrono::duration<double, std::milli>(finished - started).count();
    return report;
}

CompiledTarget JitCache::targetFor(const Module& module, std::size_t functionIndex,
                                  std::string& whyNot) {
    CompiledTarget target;
    target.entry = entryFor(module, functionIndex, whyNot);
    if (target.entry != nullptr && functionIndex < m_entries.size()) {
        target.hasBail = m_entries[functionIndex].hasBail;
    }
    return target;
}

JitCache::FunctionReport* JitCache::reportFor(std::size_t functionIndex,
                                             const Module& module) {
    if (!m_reporting || functionIndex >= module.functions.size()) {
        return nullptr;
    }
    if (m_reportIndex.size() < module.functions.size()) {
        m_reportIndex.resize(module.functions.size(), std::string::npos);
    }
    if (m_reportIndex[functionIndex] != std::string::npos) {
        return &m_reports[m_reportIndex[functionIndex]];
    }
    FunctionReport record;
    record.functionIndex = functionIndex;
    record.name = module.functions[functionIndex].name;
    record.instructions = module.functions[functionIndex].code.size();
    m_reports.push_back(std::move(record));
    m_reportIndex[functionIndex] = m_reports.size() - 1;
    return &m_reports.back();
}

JitFunction JitCache::entryFor(const Module& module, std::size_t functionIndex,
                               std::string& whyNot, bool countInvocation) {
    if (mode == JitMode::Off) {
        return nullptr;
    }
    //  Counted here rather than at every call site: `entryFor` is what every call goes
    //  through, both from the interpreter and from compiled code's slow path, so one counter
    //  covers both. A compiled inline call does not reach it -- those are the calls the
    //  inlining already made cheap, and the report says so separately.
    if (countInvocation) {
        noteCall(functionIndex);
    }
    if (functionIndex >= module.functions.size()) {
        return nullptr;
    }
    if (m_entries.size() < module.functions.size()) {
        m_entries.resize(module.functions.size());
    }

    Entry& entry = m_entries[functionIndex];
    if (entry.code != nullptr) {
        return entry.code;
    }
    if (entry.refused) {
        // The reason does not change between calls -- an unsupported opcode stays
        // unsupported -- so a refusal is permanent and is not retried.
        return nullptr;
    }
    if (entry.compiling) {
        // A cycle: this function's own lowering asked for it. Null here means the asking
        // call site keeps the interpreter path, which is correct whichever way the cycle
        // resolves.
        return nullptr;
    }

    // Nothing is refused on a guess any more.
    //
    // This used to consult a static policy -- entry point, back edge, called from a loop,
    // several call sites, recursion -- because compilation costs time and only repays it when
    // a function runs many times, and with nothing counting at run time that had to be
    // inferred from the bytecode.
    //
    // Measured, the inference was the wrong shape. Compilation costs **34 us a function**
    // (200 to 4000 generated functions, linear to within 15%; see docs/performance.md), and
    // the rules then refused work that would have paid for itself many times over:
    // `examples/tour.ax` had one function compiled out of two, and `examples/shapes.ax` was
    // told `Vec2.add` "runs too few times to repay it" while it was being called from inside
    // two loops. A static rule sees the call graph; it cannot see that a loop runs a million
    // times.
    //
    // So there is no prediction: a function compiles the first time it is asked for. Since
    // *this function* is the only trigger and it is reached lazily from a call or from the
    // entry point, "no prediction" means "compile everything that is actually called" -- an
    // unreachable function is never built, which is a better filter than any static rule
    // because it is the truth rather than a model of it.
    //
    // The cost is bounded and known: a program calling 400 distinct functions pays 13.6 ms
    // once, at the calls, not as a lump at start-up. Where that is too much -- a short run
    // with a large cold library, or a stall inside a hot loop -- the answer is a counter, not
    // a better guess. That is what tier 2 and OSR are for, and neither is a static rule.

    std::string reason;
    entry.compiling = true;
    JitLayout layout;
    auto block = compileFunction(module, module.functions[functionIndex], memory, m_vm, this,
                                 &entry.hasBail, reason, &layout);
    entry.compiling = false;
    // `ACVM_JIT_DEBUG=1` reports every decision. The `--stats` summary keeps only the first
    // refusal, which is fine for "what is most often in the way" and useless for "why did this
    // function stop being compiled" -- the one question a change like this has to answer.
    if (std::getenv("ACVM_JIT_DEBUG") != nullptr) {
        std::fprintf(stderr, "jit: %-28s %s%s\n",
                     module.functions[functionIndex].name.c_str(),
                     block ? "compiled" : "refused: ",
                     block ? "" : reason.c_str());
    }
    if (block) {
        //  Publish the entry so a call site inside this same function can reach it. Written
        //  before the block is returned, which is before any of its code can run.
        EntrySlot* slot = slotFor(functionIndex);
        slot->entry = reinterpret_cast<JitFunction>(block->entry());
        //  Written after the compile, so `entry.hasBail` is final. A tail call reads this at
        //  run time and falls back to a real call when it is zero -- see the `TAIL_CALL`
        //  lowering for why a jump into a bailing body is not merely slow but wrong.
        slot->tailReady = entry.hasBail ? 0 : 1;
    }
    if (!block) {
        entry.refused = true;
        ++m_refused;
        if (FunctionReport* record = reportFor(functionIndex, module)) {
            record->refused = true;
            record->reason = reason;
        }
        if (whyNot.empty()) {
            whyNot = std::move(reason);
        }
        return nullptr;
    }

    entry.code = reinterpret_cast<JitFunction>(block->entry());
    entry.codeSize = layout.codeSize;
    entry.fingerprint = layout.fingerprint;
    if (FunctionReport* record = reportFor(functionIndex, module)) {
        record->lowered = layout.lowered;
        record->bailIp = layout.bailIp;
    }
    m_blocks.push_back(std::move(block));
    ++m_compiled;
    return entry.code;
}

std::vector<JitCache::Fingerprint> JitCache::fingerprints(const Module& module) const {
    std::vector<Fingerprint> rows;
    const std::size_t count =
        m_entries.size() < module.functions.size() ? m_entries.size() : module.functions.size();
    for (std::size_t i = 0; i < count; ++i) {
        const Entry& entry = m_entries[i];
        if (entry.code == nullptr && !entry.refused) {
            continue;
        }
        Fingerprint row;
        row.functionIndex = i;
        row.name = module.functions[i].name;
        row.refused = entry.code == nullptr;
        row.codeSize = entry.codeSize;
        row.hash = entry.fingerprint;
        rows.push_back(std::move(row));
    }
    return rows;
}

} // namespace acvm
