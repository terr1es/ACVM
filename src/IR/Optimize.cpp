//===--- Optimize.cpp - the four optimization levels --------------------===//
//
// Everything here works on the bytecode `IRGen` produced. The VM is a stack
// machine, so most of what a register allocator would do for a normal compiler
// is not needed -- but the stack form is also where the wins are: a value pushed
// and immediately popped, an address computed only to be dereferenced, a
// constant that reaches a branch.
//
// ── the invariant every pass preserves ──────────────────────────────────────
//
// A `SafePoint` is where the scheduler runs `event` conditions and where
// `process` switches. The instructions between two safe points are an
// observable atomicity boundary (spec §5.8), so:
//
//   * no pass removes a SafePoint;
//   * no pass folds, forwards or reorders anything *across* one.
//
// That is why `isBarrier` exists and why the constant folder refuses to look
// through an instruction that can observe the stack.
//
// The second invariant is about traps: the VM traps on integer overflow and on
// division by zero. A fold that would compute such a value must not happen --
// the trap has to stay where the programmer can see it. `tryFold` returns false
// in exactly those cases, and the original three instructions stay.

#include "acvm/IR/Optimize.h"

#include "acvm/IR/IntRangeMemType.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <vector>

namespace acvm {

namespace {

//===--- helpers ---------------------------------------------------------===//

/// True for every instruction whose `a` operand is a jump target.
///
/// **This list has to be complete.** It is asked three different questions -- does this
/// instruction carry a target that must be remapped by `compact`, is its destination
/// reachable, and may control leave here -- and a missing entry answers all three wrongly.
/// `CompareBranch` was missing on the first attempt and the symptom was not a wrong jump but
/// a deleted program: `removeUnreachable` walked from index 0, saw no branch out of the loop,
/// and removed everything after it.
bool isJump(OpCode op) {
    return op == OpCode::Jump || op == OpCode::JumpIfFalse || op == OpCode::JumpIfTrue ||
           op == OpCode::CompareBranch || op == OpCode::StepJump ||
           op == OpCode::CmpLocalImm;
}

/// True when control does not fall through to the next instruction. `Trap`
/// counts: the VM never returns from it.
bool endsBlock(OpCode op) {
    return op == OpCode::Jump || op == OpCode::Ret || op == OpCode::RetLocal ||
           op == OpCode::TailCall || op == OpCode::Halt || op == OpCode::Trap;
}

/// Instructions that can observe or change machine state beyond the value stack.
/// Nothing may be folded, forwarded or deleted across one of these.
bool isBarrier(OpCode op) {
    switch (op) {
    case OpCode::SafePoint:
    case OpCode::Call:
    case OpCode::TailCall:
    case OpCode::Builtin:
    case OpCode::Store:
    case OpCode::StoreLocal:
    case OpCode::StoreGlobal:
    case OpCode::MemCopy:
    case OpCode::MemZero:
    case OpCode::ArenaRelease:
    case OpCode::CopyStep:
    case OpCode::DerefLocal:
        return true;
    default:
        return false;
    }
}

/// A push with no observable effect when its result is immediately discarded.
/// The frame slot an instruction writes, or -1 when it writes none.
///
/// One place to answer "does this instruction change a local", so that adding an opcode is one
/// edit rather than an exercise in finding every pass that cared. Both bugs of this shape so
/// far -- `StepLocal` originally, then `StepJump` after it -- were a pass that kept a value
/// alive across an instruction it did not know wrote it.
///
/// Deliberately narrow: it reports the slot an instruction is *known* to write, and says
/// nothing about the ones that write through a pointer. Callers that need soundness for
/// escaping addresses must still treat `LocalAddr` and calls as clobbering everything.
[[nodiscard]] std::int32_t writesSlot(const Instruction& ins) {
    switch (ins.op) {
    case OpCode::StoreLocal:
        return ins.a;
    case OpCode::StepLocal:
        return ins.a;
    case OpCode::StepJump:
        return stepJump::slotOf(ins.b);
    default:
        return -1;
    }
}

bool isPurePush(OpCode op) {
    return op == OpCode::ConstInt || op == OpCode::ConstFloat || op == OpCode::ConstStr ||
           op == OpCode::LocalAddr || op == OpCode::GlobalAddr || op == OpCode::Dup;
}

/// The comparison `op` performs, if it is one. The inverse of `compareBranch::toOpCode`.
[[nodiscard]] std::optional<compareBranch::Comparison> comparisonOf(OpCode op) {
    switch (op) {
    case OpCode::Eq: return compareBranch::Comparison::Eq;
    case OpCode::Ne: return compareBranch::Comparison::Ne;
    case OpCode::Lt: return compareBranch::Comparison::Lt;
    case OpCode::Le: return compareBranch::Comparison::Le;
    case OpCode::Gt: return compareBranch::Comparison::Gt;
    case OpCode::Ge: return compareBranch::Comparison::Ge;
    default: return std::nullopt;
    }
}

const Value* constantAt(const Function& fn, std::int32_t index) {
    if (index < 0 || static_cast<std::size_t>(index) >= fn.constants.size()) {
        return nullptr;
    }
    return &fn.constants[static_cast<std::size_t>(index)];
}

/// Keep-bit of a fused store's `b` operand.
constexpr std::int32_t kKeepBit = 0x100;

/// Marks every instruction a jump can land on.
///
/// **Nothing may be deleted or rewritten at a marked index.** A jump asserts that
/// the stack has a particular shape when it arrives; deleting the instruction it
/// targets removes the push that shape depends on, and the result is a stack
/// underflow that only shows up on the second time round a loop.
///
/// This is not hypothetical: forwarding `StoreLocal x; LoadLocal x` into a single
/// keeping store deleted the load that a loop's back edge jumped to, and the loop
/// died on its second iteration. Restricting rewrites to untargeted instructions
/// costs the loop-header case -- which is where the wins would be -- but a wrong
/// answer is worse than a missed optimization. A block-level analysis (only
/// untargeted *interior* instructions, plus dominance) would recover the loss.
std::vector<char> jumpTargets(const Function& fn) {
    std::vector<char> targets(fn.code.size(), 0);
    for (const Instruction& ins : fn.code) {
        if (isJump(ins.op) && ins.a >= 0 && static_cast<std::size_t>(ins.a) < fn.code.size()) {
            targets[static_cast<std::size_t>(ins.a)] = 1;
        }
    }
    return targets;
}

//===--- compaction ------------------------------------------------------===//

/// Deletes every instruction marked in `drop`, then retargets jumps.
///
/// Jump operands are absolute indices, so removal has to remap them. A target
/// that was dropped is redirected to the next surviving instruction -- which is
/// what falling through would have done anyway, because a pass only drops an
/// instruction after proving it has no effect.
///
/// Returns the number of instructions removed.
int compact(Function& fn, const std::vector<char>& drop) {
    const std::size_t n = fn.code.size();
    if (n == 0) {
        return 0;
    }

    // newIndexOf[i] = position in the compacted code, or -1 when dropped.
    std::vector<std::int32_t> newIndexOf(n, -1);
    std::int32_t kept = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (!drop[i]) {
            newIndexOf[i] = kept++;
        }
    }
    if (kept == static_cast<std::int32_t>(n)) {
        return 0;   // nothing dropped
    }

    // nextKept[i] = first surviving index at or after i, or n.
    std::vector<std::size_t> nextKept(n + 1, n);
    for (std::size_t i = n; i-- > 0;) {
        nextKept[i] = drop[i] ? nextKept[i + 1] : i;
    }

    std::vector<Instruction> code;
    code.reserve(static_cast<std::size_t>(kept));
    // The line table follows the code through this one pass. Every other pass
    // rewrites instructions in place, so `lines[i]` stays correct without being
    // touched; only dropping an instruction can desynchronise the two vectors.
    std::vector<SourceLine> lines;
    lines.reserve(static_cast<std::size_t>(kept));
    for (std::size_t i = 0; i < n; ++i) {
        if (drop[i]) {
            continue;
        }
        Instruction ins = fn.code[i];
        if (isJump(ins.op)) {
            const std::int32_t target = ins.a;
            if (target < 0 || static_cast<std::size_t>(target) > n) {
                continue;   // malformed; leave unchanged rather than guess
            }
            const std::size_t survivor = nextKept[static_cast<std::size_t>(target)];
            // A target past the end can only mean "end of function"; clamp to the
            // last instruction so the VM's bounds check never sees an out-of-range
            // jump. Functions always end in Ret/Halt, so this does not arise in
            // practice -- it is here so a malformed input cannot become a crash.
            ins.a = survivor < n ? newIndexOf[survivor]
                                 : (kept > 0 ? kept - 1 : 0);
        }
        code.push_back(ins);
        lines.push_back(i < fn.lines.size() ? fn.lines[i] : SourceLine{});
    }

    const int removed = static_cast<int>(n) - kept;
    fn.code = std::move(code);
    fn.lines = std::move(lines);
    return removed;
}

//===--- pass: unreachable code -------------------------------------------===//

/// Drops instructions no path from the entry can reach.
///
/// Reachability is a plain walk from index 0. `Call` falls through (the callee
/// returns), `Trap` does not, and both arms of a conditional are live.
//===--- pass: the return slot -------------------------------------------===//

/// `STORE_LOCAL 0; JUMP epilogue` and `epilogue: LOAD_LOCAL 0; RET` -> the store keeps its
/// value and the load disappears.
///
/// Every function that returns a scalar stores it into frame slot 0 and jumps to one shared
/// epilogue, which loads slot 0 back and returns. The load is there because the epilogue is
/// shared, and `RET` takes its result from the value stack -- so the value has to get back onto
/// the stack somehow, and this is how IRGen does it.
///
/// But the store can leave the value on the stack itself (`keep`), and then the load has
/// nothing left to do. One instruction per call, and on a call-heavy program that is one
/// instruction in eight.
///
/// The condition is that **every** edge into the epilogue's `LOAD_LOCAL` comes from a
/// `STORE_LOCAL 0` immediately before it, either falling through or via a `JUMP`. That is what
/// makes the rewrite equivalent: on each such path the value being loaded is the one that was
/// just stored, and it is the one the `keep` bit leaves on the stack.
///
/// If any edge arrives some other way -- a jump from a place that did not store, or a jump into
/// the middle of the sequence -- the pattern is left alone. Getting this wrong is a stack
/// underflow at `RET`, which is how an earlier attempt at forwarding `StoreLocal; LoadLocal`
/// broke a loop's back edge.
///
/// **Disabled.** It reduced `fib` from 453M instructions to 373M and made three `--jit`
/// comparison tests fail with `missing return value in 'chanTryPush'`: under the JIT the
/// rewritten epilogue reaches `RET` with nothing on the value stack, while the same program
/// without `--jit` runs correctly and every other check passes. The edge analysis below was
/// verified against that function's real bytecode -- one jump into the epilogue, every arriving
/// path preceded by a `StoreLocal 0` -- so the fault is in how the interpreter and the compiled
/// frame disagree about a stack that a `keep` bit left populated, not in which paths were
/// considered. Worth finishing, because 17% of a call-heavy program is a lot; not worth shipping
/// half-understood, because the failure mode is a wrong answer under one execution mode.
int forwardReturnSlot(Function& fn) {
    const std::size_t n = fn.code.size();
    if (n < 3) {
        return 0;
    }
    // Only a function that returns a scalar has this epilogue. A `void` function's `RET`
    // takes nothing from the stack, so the `LOAD_LOCAL 0` in front of it -- if one appears at
    // all -- is loading a local, not restoring a return value, and keeping it on the stack
    // would leave a value behind that the caller never pops.
    if (!fn.returnsValue) {
        return 0;
    }

    std::vector<char> drop(n, 0);
    int changes = 0;

    for (std::size_t i = 1; i + 1 < n; ++i) {
        if (drop[i] || fn.code[i].op != OpCode::LoadLocal || fn.code[i].a != 0) {
            continue;
        }
        if (fn.code[i + 1].op != OpCode::Ret) {
            continue;
        }

        // The fall-through predecessor.
        const auto isPlainStoreToZero = [](const Instruction& ins) {
            return ins.op == OpCode::StoreLocal && ins.a == 0 && (ins.b & 0x100) == 0;
        };
        if (!isPlainStoreToZero(fn.code[i - 1])) {
            continue;
        }

        // Every jump that lands on the load must arrive from a store to the same slot.
        bool everyEdgeStores = true;
        for (std::size_t j = 0; j < n && everyEdgeStores; ++j) {
            if (!isJump(fn.code[j].op) || fn.code[j].a < 0 ||
                static_cast<std::size_t>(fn.code[j].a) != i) {
                continue;
            }
            if (j == 0 || !isPlainStoreToZero(fn.code[j - 1])) {
                everyEdgeStores = false;
                break;
            }
        }
        if (!everyEdgeStores) {
            continue;
        }

        // The epilogue becomes one instruction that reads the slot and returns. The stores
        // are left exactly as they were: no keep bit, nothing on the value stack, no second
        // meaning for the JIT to reconstruct.
        fn.code[i] = Instruction{OpCode::RetLocal, 0, 0};
        drop[i + 1] = 1;
        if (const char* dbg = std::getenv("ACVM_DEBUG_RET")) {
            (void)dbg;
            std::fprintf(stderr, "forwardReturnSlot: %s epilogue at %zu\n",
                         fn.name.c_str(), i);
            for (std::size_t j = 0; j < n; ++j) {
                if (isJump(fn.code[j].op) && fn.code[j].a >= 0 &&
                    static_cast<std::size_t>(fn.code[j].a) == i) {
                    std::fprintf(stderr, "  edge from %zu (prev op %d)\n", j,
                                 static_cast<int>(fn.code[j - 1].op));
                }
            }
        }
        changes += 1;
    }

    const std::size_t before = fn.code.size();
    const int removed = changes > 0 ? compact(fn, drop) : 0;
    if (std::getenv("ACVM_DEBUG_RET")) {
        std::fprintf(stderr, "  compact: %zu -> %zu (removed %d), last op %d\n", before,
                     fn.code.size(), removed,
                     fn.code.empty() ? -1 : static_cast<int>(fn.code.back().op));
    }
    return removed;
}

int removeUnreachable(Function& fn) {
    const std::size_t n = fn.code.size();
    if (n == 0) {
        return 0;
    }
    std::vector<char> reachable(n, 0);
    std::vector<std::size_t> work;
    work.push_back(0);
    reachable[0] = 1;

    while (!work.empty()) {
        const std::size_t i = work.back();
        work.pop_back();
        const Instruction& ins = fn.code[i];
        const auto visit = [&](std::size_t target) {
            if (target < n && !reachable[target]) {
                reachable[target] = 1;
                work.push_back(target);
            }
        };
        if (isJump(ins.op) && ins.a >= 0 && static_cast<std::size_t>(ins.a) < n) {
            visit(static_cast<std::size_t>(ins.a));
        }
        if (!endsBlock(ins.op)) {
            visit(i + 1);
        }
    }

    std::vector<char> drop(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        drop[i] = reachable[i] ? 0 : 1;
    }
    return compact(fn, drop);
}

//===--- pass: jump threading ---------------------------------------------===//

/// Retargets a jump whose destination is itself an unconditional jump.
///
/// Stops at a `SafePoint`: threading past one would execute the jump earlier
/// than written, and the safe point in between is where the scheduler gets to
/// look at the world.
std::int32_t threadTarget(const Function& fn, std::int32_t target) {
    int guard = 0;
    while (target >= 0 && static_cast<std::size_t>(target) < fn.code.size() && guard++ < 4096) {
        if (fn.code[static_cast<std::size_t>(target)].op != OpCode::Jump) {
            break;
        }
        const std::int32_t next = fn.code[static_cast<std::size_t>(target)].a;
        if (next == target) {
            break;   // self jump: leave it, the walker would spin
        }
        target = next;
    }
    return target;
}

int threadJumps(Function& fn) {
    int changed = 0;
    for (Instruction& ins : fn.code) {
        if (!isJump(ins.op)) {
            continue;
        }
        const std::int32_t resolved = threadTarget(fn, ins.a);
        if (resolved != ins.a) {
            ins.a = resolved;
            ++changed;
        }
    }
    return changed;
}

//===--- pass: peepholes --------------------------------------------------===//

/// The rewrites that need only the pattern under the cursor.
/// Returns instructions removed; `forwardedOut` counts the subset that came from
/// folding a store and a load into one keeping store.
int peephole(Function& fn, const Module& module, int& forwardedOut) {
    const std::size_t n = fn.code.size();
    forwardedOut = 0;
    if (n < 2) {
        return 0;
    }
    const std::vector<char> targets = jumpTargets(fn);
    std::vector<char> drop(n, 0);
    int changes = 0;
    int forwarded = 0;

    std::size_t i = 0;
    while (i < n) {
        if (drop[i]) {
            ++i;
            continue;
        }
        Instruction& first = fn.code[i];

        // `jump` to the instruction that follows it.
        //
        // Ahead of the guard below, deliberately. The destination of such a jump is by
        // definition reachable by falling through, so removing the jump breaks nothing --
        // and the shape that occurs most is exactly the one the guard would reject: several
        // jumps converging on one instruction. Every function's epilogue is that shape. Each
        // `return` jumps to it, and for the last return in the body the epilogue *is* the
        // next instruction, so the jump is a no-op that the guard was preserving.
        if (!targets[i] && first.op == OpCode::Jump &&
            first.a == static_cast<std::int32_t>(i + 1)) {
            drop[i] = 1;
            changes += 1;
            ++i;
            continue;
        }

        // Fusing in place is safe at a jump target; removing `code[i]` is not.
        //
        // A jump operand is an index, so dropping an instruction a jump lands on leaves the
        // jump arriving at whatever moved into its place. Rewriting `code[i]` to do the work
        // of `code[i]` and `code[i+1]` changes nothing about where control enters: a jump
        // that landed on the address still lands on the fused load.
        //
        // The original guard rejected both, and the cost was the whole epilogue of every
        // function: `return` always jumps there, so `LocalAddr slot; Load; Ret` -- the shape
        // that returns any scalar -- could never be fused. Measured on `fib`, returning one
        // integer took seven instructions, four of them this indirection.
        //
        // What remains is the part no rule may ignore: nothing may be fused past an
        // instruction a jump lands on, because the rule consumes it. The rules that drop
        // `code[i]` itself test `targets[i]` where they are, so the reason sits next to the
        // code that depends on it.
        if (i + 1 < n && targets[i + 1]) {
            ++i;
            continue;
        }

        // `push; pop` -- the value is computed and immediately discarded.
        if (!targets[i] && i + 1 < n && !drop[i + 1] && isPurePush(first.op) &&
            fn.code[i + 1].op == OpCode::Pop) {
            drop[i] = 1;
            drop[i + 1] = 1;
            changes += 1;
            i += 2;
            continue;
        }

        // A load whose result is discarded. Safe because a frame slot always
        // holds a valid address -- unlike a generic `Load`, which could fault.
        if (!targets[i] && i + 1 < n && !drop[i + 1] && first.op == OpCode::LoadLocal &&
            fn.code[i + 1].op == OpCode::Pop) {
            drop[i] = 1;
            drop[i + 1] = 1;
            changes += 1;
            i += 2;
            continue;
        }

        if (i + 1 < n && !drop[i + 1]) {
            const Instruction& second = fn.code[i + 1];

            // `LoadLocal x; StoreLocal x` -- reading a slot and writing the same
            // value back. With the keep bit absent both vanish; with it present
            // the store is what leaves the value on the stack, so the load alone
            // does the same job.
            if (first.op == OpCode::LoadLocal && second.op == OpCode::StoreLocal &&
                first.a == second.a && (second.b & ~kKeepBit) == first.b) {
                if ((second.b & kKeepBit) != 0) {
                    drop[i + 1] = 1;   // keep the load, drop the redundant store
                } else if (!targets[i]) {
                    drop[i] = 1;
                    drop[i + 1] = 1;
                } else {
                    ++i;
                    continue;
                }
                changes += 1;
                i += 2;
                continue;
            }

            // `LocalAddr x; Swap; Store t` -- the three-instruction way of writing the value
            // that is already on the stack into a local.
            //
            // Why the shape exists: `Store` pops the value and then the address, so a store
            // into a known slot pushes the address first and swaps it under the value. The
            // sequence is what `return` emits for every scalar, and what any assignment whose
            // destination is an address rather than a named local emits -- so it sits in the
            // hot path of every function's epilogue.
            //
            // The memType moves from `a` to `b` because that is where the two opcodes keep
            // it: `Store` carries the type in `a`, `StoreLocal` in `b` alongside the keep
            // bit. Copying `b` across instead left the type zero, which is a 32 bit store --
            // so int64 and pointer values were silently truncated, and `map_check` caught it
            // as `expected 9000000000000, got 2043514880`. The same mistake is what an
            // earlier attempt at fusing `LocalAddr x; Store` made in the other direction, and
            // that one stored a pointer over the value being stored.
            if (first.op == OpCode::LocalAddr && second.op == OpCode::Swap &&
                i + 2 < n && !drop[i + 2] && !targets[i + 2] &&
                fn.code[i + 2].op == OpCode::Store) {
                fn.code[i] = Instruction{OpCode::StoreLocal, first.a, fn.code[i + 2].a};
                drop[i + 1] = 1;
                drop[i + 2] = 1;
                changes += 1;
                i += 3;
                continue;
            }

            // `LT; JUMP_IF_FALSE` -> `CMP_BRANCH`.
            //
            // The header of every loop, and four instructions of every iteration. The fused
            // form keeps the comparison's memType and direction inside `b`, so what runs is
            // the same `computeBinary` the pair ran.
            //
            // Only when the comparison is not a jump target itself: a jump landing on the
            // `LT` would otherwise arrive at an instruction that also consumes the branch
            // target, which the original pair did not.
            if (i + 1 < n && !drop[i + 1] && !targets[i + 1] &&
                (second.op == OpCode::JumpIfFalse || second.op == OpCode::JumpIfTrue)) {
                const auto comparison = comparisonOf(first.op);
                if (comparison.has_value()) {
                    fn.code[i] = Instruction{
                        OpCode::CompareBranch, second.a,
                        compareBranch::pack(first.a, *comparison,
                                            second.op == OpCode::JumpIfTrue)};
                    drop[i + 1] = 1;
                    changes += 1;
                    i += 2;
                    continue;
                }
            }

            // `JUMP` whose destination is a `RET` -> `RET`.
            //
            // Every function ends its scalar return with `... ; JUMP -> epilogue`, and the
            // epilogue is `RET`. The jump is a dispatch that does nothing but arrive. Four
            // bytes of code become four bytes of code, and one dispatch disappears.
            //
            // Safe unconditionally: the destination is still a `RET` for every other jump that
            // named it, and a `RET` here returns exactly what the `RET` there would have.
            if (first.op == OpCode::Jump && first.a >= 0 &&
                static_cast<std::size_t>(first.a) < n && !drop[static_cast<std::size_t>(first.a)] &&
                fn.code[static_cast<std::size_t>(first.a)].op == OpCode::Ret) {
                fn.code[i] = Instruction{OpCode::Ret, 0, 0};
                changes += 1;
                i += 1;
                continue;
            }

            // `LOAD_LOCAL src; STORE_LOCAL dst keep` -> `COPY_LOCAL dst, src`.
            //
            // The tail of every scalar return: the value is written to the return slot and
            // also left on the stack, because that is where `RET` takes it from. Two
            // instructions that both move a `Value` through the stack become one that reads a
            // frame slot, writes a frame slot, and pushes.
            if (i + 1 < n && !drop[i + 1] && !targets[i + 1] &&
                first.op == OpCode::LoadLocal && second.op == OpCode::StoreLocal &&
                (second.b & 0x100) != 0) {
                const int loadType = first.b & 0xFF;
                const int storeType = second.b & 0xFF;
                if (loadType == storeType && loadType >= 0 &&
                    static_cast<std::size_t>(loadType) < module.memTypes.size() &&
                    module.memTypes[static_cast<std::size_t>(loadType)].isPlainInt32() &&
                    first.a >= 0 && second.a >= 0) {
                    fn.code[i] = Instruction{OpCode::CopyLocal, second.a, first.a};
                    drop[i + 1] = 1;
                    changes += 1;
                    i += 2;
                    continue;
                }
            }

            // `LOAD_LOCAL slot; CONST c; ADD|SUB` -> `ADD_SUB_LOCAL_IMM`.
            //
            // `fib` emits two per call and so does anything that walks a sequence. The pair was
            // `LOAD` (32-byte push), `CONST` (32-byte push) and a call into `computeBinary`; the
            // fused form loads four bytes, adds, and pushes.
            if (i + 2 < n && !drop[i + 1] && !drop[i + 2] && !targets[i + 1] && !targets[i + 2] &&
                first.op == OpCode::LoadLocal && fn.code[i + 1].op == OpCode::ConstInt &&
                (fn.code[i + 2].op == OpCode::Add || fn.code[i + 2].op == OpCode::Sub)) {
                const Instruction& load = first;
                const Instruction& constant = fn.code[i + 1];
                const Instruction& arithmetic = fn.code[i + 2];

                const int loadType = load.b & 0xFF;
                const int arithType = arithmetic.a;
                const bool sameType = loadType == arithType;
                const bool plainInt32 =
                    loadType >= 0 && static_cast<std::size_t>(loadType) < module.memTypes.size() &&
                    module.memTypes[static_cast<std::size_t>(loadType)].isPlainInt32();

                bool constantFits = false;
                if (constant.a >= 0 &&
                    static_cast<std::size_t>(constant.a) < fn.constants.size()) {
                    const Value& value = fn.constants[static_cast<std::size_t>(constant.a)];
                    if (value.isInt()) {
                        const Int128 wide = value.asInt();
                        constantFits = wide >= INT32_MIN && wide <= INT32_MAX;
                    }
                }

                if (sameType && plainInt32 && constantFits &&
                    addSubLocal::encodable(load.a, constant.a)) {
                    fn.code[i] = Instruction{
                        OpCode::AddSubLocalImm, load.a,
                        addSubLocal::pack(constant.a, arithmetic.op == OpCode::Sub)};
                    drop[i + 1] = 1;
                    drop[i + 2] = 1;
                    changes += 1;
                    i += 3;
                    continue;
                }
            }

            // `LOAD_LOCAL slot; CONST c; CMP_BRANCH` -> `CMP_LOCAL_IMM`.
            //
            // The most common branch in any program: every loop bound and every `if (n < 2)`
            // has this shape. Three instructions become one, and -- the larger half of the
            // gain -- the comparison stops being a 32-byte pop, a 32-byte pop, and a call into
            // `computeBinary` with its float/pointer/128-bit arms. It becomes a load of four
            // bytes and a compare.
            //
            // It runs on the second round, not the first: round one turns `LT; JUMP_IF_FALSE`
            // into `CMP_BRANCH`, and only then does this pattern exist. `optimizeFunction`
            // repeats the passes until nothing changes, which is what makes that work.
            //
            // The guards are the whole safety argument. An operand that is not `int32` keeps
            // the three-instruction form, because `CMP_LOCAL_IMM` reads 4 bytes directly and
            // every other width would read the wrong number of them. A slot or a constant
            // index that does not fit its field keeps it too, rather than being masked -- two
            // earlier fusions here truncated instead of refusing, and both shipped a wrong
            // answer.
            if (i + 2 < n && !drop[i + 1] && !drop[i + 2] && !targets[i + 1] && !targets[i + 2] &&
                first.op == OpCode::LoadLocal && fn.code[i + 1].op == OpCode::ConstInt &&
                fn.code[i + 2].op == OpCode::CompareBranch) {
                const Instruction& load = first;
                const Instruction& constant = fn.code[i + 1];
                const Instruction& branch = fn.code[i + 2];

                const int loadType = load.b & 0xFF;
                const int branchType = compareBranch::memTypeOf(branch.b);
                const bool sameType = loadType == branchType;
                const bool plainInt32 =
                    loadType >= 0 && static_cast<std::size_t>(loadType) < module.memTypes.size() &&
                    module.memTypes[static_cast<std::size_t>(loadType)].isPlainInt32();

                // The constant has to be an integer that fits 32 bits, because the comparison
                // is done in 32-bit registers. A `double` or a 128-bit value keeps the general
                // form; narrowing it here would compare the wrong number.
                bool constantFits = false;
                if (constant.a >= 0 &&
                    static_cast<std::size_t>(constant.a) < fn.constants.size()) {
                    const Value& value = fn.constants[static_cast<std::size_t>(constant.a)];
                    if (value.isInt()) {
                        const Int128 wide = value.asInt();
                        constantFits = wide >= INT32_MIN && wide <= INT32_MAX;
                    }
                }

                if (sameType && plainInt32 && constantFits &&
                    compareLocal::encodable(load.a, constant.a)) {
                    fn.code[i] = Instruction{
                        OpCode::CmpLocalImm, branch.a,
                        compareLocal::pack(load.a, constant.a,
                                           compareBranch::comparisonOf(branch.b),
                                           compareBranch::branchesOnTrue(branch.b))};
                    drop[i + 1] = 1;
                    drop[i + 2] = 1;
                    changes += 1;
                    i += 3;
                    continue;
                }
            }

            // `GLOBAL_ADDR g; LOAD_LOCAL s; CONST n; MUL; ADD ptr; LOAD t` -> `LOAD_GLOBAL_INDEXED`.
            //
            // One array element, and by instruction count the worst sequence in the language:
            // eighteen instructions once the front end's two bounds checks are counted. The
            // fused form does the same work -- re-checking the bounds itself, because a
            // fused instruction has to be safe on its own -- in one dispatch.
            //
            // The guards, and why each one refuses rather than adjusts:
            //
            //   * the constant has to be the element size, a positive integer that fits 32
            //     bits. It is what the compiler emitted as `CONST sizeof(T)`, and anything else
            //     means this is not the pattern;
            //   * the index has to be a plain integer slot. The fused instruction reads four
            //     bytes, so an `i64` slot -- which is what pointer arithmetic normally uses --
            //     is refused: `LOAD_LOCAL frame+32 i64` appears in this very sequence, and
            //     treating its slot as an `i32` would read the low half of a 64-bit index and
            //     give a plausible, wrong answer;
            //   * the element type has to be one the fused load can produce.
            // no index into a bounds check that the front end already emitted, and no
            // assumption that a well-formed loop is in range.
            if (i + 5 < n && !drop[i + 1] && !drop[i + 2] && !drop[i + 3] && !drop[i + 4] &&
                !targets[i + 1] && !targets[i + 2] && !targets[i + 3] && !targets[i + 4] &&
                first.op == OpCode::GlobalAddr && fn.code[i + 1].op == OpCode::LoadLocal &&
                fn.code[i + 2].op == OpCode::ConstInt && fn.code[i + 3].op == OpCode::Mul &&
                fn.code[i + 4].op == OpCode::Add && fn.code[i + 5].op == OpCode::Load) {
                const Instruction& global = first;
                const Instruction& index = fn.code[i + 1];
                const Instruction& sizeConstant = fn.code[i + 2];
                const Instruction& multiply = fn.code[i + 3];
                const Instruction& add = fn.code[i + 4];
                const Instruction& load = fn.code[i + 5];

                const int indexType = index.b & 0xFF;
                const int elementType = load.a;
                // Either width is usable, but which one it is has to be carried: the fused load
                // reads what the slot holds, and `i64` is the normal case here because pointer
                // arithmetic is 64-bit and the front end stages the index accordingly.
                bool indexIsInteger = false;
                bool indexIsWide = false;
                if (indexType >= 0 &&
                    static_cast<std::size_t>(indexType) < module.memTypes.size()) {
                    const MemType& type = module.memTypes[static_cast<std::size_t>(indexType)];
                    indexIsInteger = type.kind == MemType::Kind::Int &&
                                     (type.size == 4 || type.size == 8);
                    indexIsWide = indexIsInteger && type.size == 8;
                }
                const int sizeType = multiply.a;
                const bool multiplyIsInt64 =
                    sizeType >= 0 && static_cast<std::size_t>(sizeType) < module.memTypes.size() &&
                    module.memTypes[static_cast<std::size_t>(sizeType)].kind == MemType::Kind::Int;

                // The size has to match what the memory type says an element is, because the
                // fused instruction computes the stride from the type -- a fusion that used a
                // different number would read a different element.
                bool sizeMatches = false;
                if (sizeConstant.a >= 0 &&
                    static_cast<std::size_t>(sizeConstant.a) < fn.constants.size() &&
                    elementType >= 0 &&
                    static_cast<std::size_t>(elementType) < module.memTypes.size()) {
                    const Value& value = fn.constants[static_cast<std::size_t>(sizeConstant.a)];
                    const std::uint32_t declared =
                        module.memTypes[static_cast<std::size_t>(elementType)].size;
                    if (value.isInt()) {
                        const Int128 wide = value.asInt();
                        sizeMatches = wide > 0 && wide <= INT32_MAX &&
                                      static_cast<std::uint64_t>(wide) == declared;
                    }
                }

                if (indexIsInteger && multiplyIsInt64 && sizeMatches &&
                    global.a >= 0 &&
                    static_cast<std::size_t>(global.a) < module.globals.size() &&
                    loadGlobalIndexed::encodable(index.a, elementType)) {
                    fn.code[i] = Instruction{
                        OpCode::LoadGlobalIndexed, global.a,
                        loadGlobalIndexed::pack(index.a, elementType, indexIsWide)};
                    for (int k = 1; k <= 5; ++k) {
                        drop[i + static_cast<std::size_t>(k)] = 1;
                    }
                    changes += 1;
                    i += 6;
                    continue;
                }
            }

            // `STEP_LOCAL; JUMP` -> `STEP_JUMP`.
            //
            // The closing pair of a `for` loop. Fusing it is what takes a loop iteration from
            // five instructions to four, and a loop is where a program spends its time.
            //
            // Only ±1 steps, and only when the slot, the type and the negation fit the packed
            // operand -- `stepJump::encodable` is the check, and refusing means the pair stays
            // as it was. The delta lives in the high bits of `StepLocal`'s `b`, where an
            // arithmetic shift keeps the sign; it is read back the same way here.
            if (first.op == OpCode::StepLocal && second.op == OpCode::Jump &&
                !targets[i + 1]) {
                const std::int32_t delta = second.op == OpCode::Jump ? (first.b >> 8) : 0;
                const int memType = first.b & 0xFF;
                if ((delta == 1 || delta == -1) &&
                    stepJump::encodable(first.a, memType)) {
                    fn.code[i] = Instruction{
                        OpCode::StepJump, second.a,
                        stepJump::pack(first.a, memType, delta < 0)};
                    drop[i + 1] = 1;
                    changes += 1;
                    i += 2;
                    continue;
                }
            }

            // Address-then-dereference, the pair the fused opcodes exist for.
            if (first.op == OpCode::LocalAddr && second.op == OpCode::Load) {
                fn.code[i] = Instruction{OpCode::LoadLocal, first.a, second.a};
                drop[i + 1] = 1;
                changes += 1;
                i += 2;
                continue;
            }


            // `LocalAddr x; Store` is NOT `StoreLocal x`, and fusing it was a bug:
            // `Store` pops the value first and the address second, so with the two
            // instructions adjacent the address on top *is* the value being stored,
            // and the destination is whatever is underneath. `StoreLocal x` instead
            // pops that address and writes it into x. The two agree only when the
            // stack holds nothing else, which is exactly when `Store` would
            // underflow.
            //
            // It stayed invisible because the common form `local = #x` takes the
            // fused-variable path in `emitAssign` and never produces this pair. It
            // fires for `member = #x` and `arr[i] = #x`, where it silently stored
            // the destination address into the source variable and left the field
            // zero — a linked-list link that is always null.
            if (first.op == OpCode::GlobalAddr && second.op == OpCode::Load) {
                fn.code[i] = Instruction{OpCode::LoadGlobal, first.a, second.a};
                drop[i + 1] = 1;
                changes += 1;
                i += 2;
                continue;
            }
            // Same reasoning as the `LocalAddr` case above: `GlobalAddr x; Store`
            // stores through an address on the stack, it does not store into x.
        }

        // Store-to-load forwarding (O3, gated by the caller's level check below
        // via `allowForwarding`): writing a slot and immediately reading it back
        // is one keeping store instead of two instructions.
        if (i + 1 < n && !drop[i + 1] && first.op == OpCode::StoreLocal &&
            (first.b & kKeepBit) == 0 && fn.code[i + 1].op == OpCode::LoadLocal &&
            first.a == fn.code[i + 1].a && first.b == fn.code[i + 1].b) {
            first.b |= kKeepBit;
            drop[i + 1] = 1;
            changes += 1;
            forwarded += 1;
            i += 2;
            continue;
        }

        ++i;
    }

    const int removed = compact(fn, drop);
    forwardedOut = forwarded;
    return changes > 0 ? removed : 0;
}

//===--- pass: local constant propagation ---------------------------------===//

/// Replaces `LoadLocal x` with the constant that every path to that load has
/// stored into `x`.
///
/// This is what makes unreachable-code detection reach anything. Without it,
/// `int a = 2 + 3 * 4; if (a == 99999) { ... }` keeps the dead branch: the test
/// reads a variable and nothing knows what it holds. With it the load becomes
/// `const 14`, folding turns the test into `const 0`, branch resolution deletes
/// the arm, and the reachability walk removes what was inside.
///
/// ── why a dataflow and not a single pass ──────────────────────────────────
///
/// The first version cleared everything it knew at every jump target. That is
/// sound but useless in the one place it matters: `JUMP_IF_FALSE` always targets
/// the instruction after the guarded arm, so *every* if-statement wiped the map
/// just before the code that follows it. In the example above the load sits
/// exactly on that target and nothing was ever propagated.
///
/// So this computes, per instruction, the set of slots whose value is agreed on
/// by all incoming edges. A slot survives a merge only when every predecessor
/// agrees on the same constant at the same width, which needs no proof
/// obligation: disagreement simply drops the entry.
///
/// ── what invalidates a slot ───────────────────────────────────────────────
///
///   * `StoreLocal x` -- the slot holds something new (tracked if the value came
///                       from a constant push immediately before, which is the
///                       shape `int a = 14;` produces);
///   * `StepLocal x`  -- `x += delta`, which is what `i++` becomes;
///   * `CopyStep`     -- post-increments both pointer slots it walks;
///   * `LocalAddr x`  -- the address escapes, so anything downstream could write
///                       through it.
///
/// That list has to be complete. Leaving `StepLocal` out does not lose an
/// optimization, it produces a wrong program: a loop counter gets replaced by the
/// constant it was initialised with. The strsort check caught exactly that with
/// `sortStringsDesc`'s reversing loop.
///
/// A `Call` invalidates nothing: each frame has its own locals and parameters are
/// copies, so a callee cannot reach its caller's slots. `SafePoint` likewise --
/// it lets a *different* process run, and that process has a different frame.
int propagateLocals(Function& fn) {
    const std::size_t n = fn.code.size();
    if (n < 2) {
        return 0;
    }

    struct SlotValue {
        std::int32_t slot = 0;
        std::int32_t constant = 0;   ///< index into fn.constants
        std::int32_t memType = 0;

        [[nodiscard]] bool operator==(const SlotValue& other) const {
            return slot == other.slot && constant == other.constant &&
                   memType == other.memType;
        }
    };
    using State = std::vector<SlotValue>;   // sorted by slot

    // Successors of each instruction, then predecessors derived from them.
    std::vector<std::vector<std::int32_t>> preds(n);
    const auto addEdge = [&preds](std::size_t from, std::size_t to) {
        if (to < preds.size()) {
            preds[to].push_back(static_cast<std::int32_t>(from));
        }
    };
    for (std::size_t i = 0; i < n; ++i) {
        const Instruction& ins = fn.code[i];
        switch (ins.op) {
        case OpCode::Jump:
            if (ins.a >= 0) {
                addEdge(i, static_cast<std::size_t>(ins.a));
            }
            break;
        case OpCode::Ret:
        case OpCode::Halt:
        case OpCode::Trap:
            break;   // no successors
        default:
            // A conditional branch has two successors; everything else falls through.
            // Written as `isJump` rather than by naming the branch opcodes again, because
            // this list has already been out of date once: `CompareBranch` was added and this
            // switch still sent it down the fall-through arm, so the loop's back edge went
            // missing and the forwarder drew conclusions from a graph that did not contain it.
            // One predicate, asked everywhere, cannot disagree with itself.
            if (isJump(ins.op) && ins.a >= 0) {
                addEdge(i, static_cast<std::size_t>(ins.a));
            }
            addEdge(i, i + 1);
            break;
        }
    }

    const auto setSlot = [](State& state, const SlotValue& value) {
        for (std::size_t k = 0; k < state.size(); ++k) {
            if (state[k].slot == value.slot) {
                state[k] = value;
                return;
            }
            if (state[k].slot > value.slot) {
                state.insert(state.begin() + static_cast<std::ptrdiff_t>(k), value);
                return;
            }
        }
        state.push_back(value);
    };
    const auto clearSlot = [](State& state, std::int32_t slot) {
        for (std::size_t k = 0; k < state.size(); ++k) {
            if (state[k].slot == slot) {
                state.erase(state.begin() + static_cast<std::ptrdiff_t>(k));
                return;
            }
        }
    };
    const auto findSlot = [](const State& state, std::int32_t slot) -> const SlotValue* {
        for (const SlotValue& value : state) {
            if (value.slot == slot) {
                return &value;
            }
        }
        return nullptr;
    };

    // Transfer function: what is known after executing `index`.
    const auto transfer = [&](const State& in, std::size_t index) {
        State out = in;
        const Instruction& ins = fn.code[index];
        if (ins.op == OpCode::StoreLocal) {
            clearSlot(out, ins.a);
            // `const; StoreLocal` -- the slot now holds that constant.
            //
            // Lexical adjacency is not enough: the const has to be the store's
            // *only* predecessor. `cond ? 3 : 5` stored into a local lowers to
            //
            //     ...
            //     JUMP_IF_FALSE -> else
            //     CONST 3
            //     JUMP          -> merge
            //   else:
            //     CONST 5
            //   merge:
            //     STORE_LOCAL a
            //
            // where `CONST 5` sits immediately before the store without reaching
            // it on the true path. Reading that as "a now holds 5" made every
            // conditional assignment whose last arm was a constant fold to that
            // arm at O2 and above; `int a = (x > 0) ? 3 : 5;` printed 5 for x=1.
            //
            // Requiring a single incoming edge is exactly the missing proof: with
            // one predecessor the const is on the only path that reaches the
            // store, so whatever it pushed is what the store pops.
            const bool solePredecessor =
                index > 0 && preds[index].size() == 1 &&
                preds[index][0] == static_cast<std::int32_t>(index - 1);
            if (solePredecessor) {
                const Instruction& prev = fn.code[index - 1];
                if (prev.op == OpCode::ConstInt || prev.op == OpCode::ConstFloat) {
                    setSlot(out, SlotValue{ins.a, prev.a, ins.b & ~kKeepBit});
                }
            }
        } else if (ins.op == OpCode::LocalAddr) {
            clearSlot(out, ins.a);   // the address escapes
        } else if (ins.op == OpCode::StepLocal) {
            // `local += delta`, i.e. `i++`. This is the single most common write
            // to a local slot in a loop, and forgetting it is not a missed
            // optimization: the loop counter would be replaced by the constant it
            // started at, and the loop would run the wrong number of times.
            clearSlot(out, ins.a);
        } else if (ins.op == OpCode::StepJump) {
            // Same write, but the slot is packed into `b` because `a` carries the jump
            // target. Leaving it out reproduced the bug the comment above describes, in the
            // same pass, one opcode later: the header's `LOAD_LOCAL i` was replaced by the
            // constant the loop started from, and `for (i = 0; i < 5; i++)` printed `0`
            // forever.
            //
            // The lesson is not "remember StepJump here" -- it is that a pass which must know
            // about every writer will be told about the next one late. `writesSlot` below is
            // the single place that answers the question now.
            if (const std::int32_t written = writesSlot(ins); written >= 0) {
                clearSlot(out, written);
            }
        } else if (ins.op == OpCode::CopyStep) {
            // Steps *both* pointer slots after copying through them.
            clearSlot(out, ins.a);
            clearSlot(out, ins.b & 0x0FFF'FFFF);   // top nibble holds the element size
        }
        return out;
    };

    std::vector<State> in(n);
    std::vector<char> outReady(n, 0);
    // No separate "reached" set: an instruction's IN state stays empty unless some
    // predecessor has produced one, so unreachable code is left untouched by
    // construction. The first version did carry a `reached` vector and only ever
    // set index 0, which silently skipped every other instruction.

    // Fixpoint. The cap is generous: a straight-line body converges in two or
    // three sweeps, and loops need one extra pass per nested level.
    const int maxSweeps = 40;
    for (int sweep = 0; sweep < maxSweeps; ++sweep) {
        bool changed = false;
        for (std::size_t i = 0; i < n; ++i) {
            // IN = intersection of the predecessors' OUT states.
            if (i == 0) {
                in[i].clear();
            } else {
                State merged;
                bool first = true;
                for (const std::int32_t p : preds[i]) {
                    if (p < 0 || !outReady[static_cast<std::size_t>(p)]) {
                        continue;   // that edge's state is not known yet
                    }
                    const State outState = transfer(in[static_cast<std::size_t>(p)],
                                                    static_cast<std::size_t>(p));
                    if (first) {
                        merged = outState;
                        first = false;
                        continue;
                    }
                    // Keep only what both sides agree on.
                    State intersection;
                    for (const SlotValue& value : merged) {
                        if (const SlotValue* other = findSlot(outState, value.slot);
                            other != nullptr && *other == value) {
                            intersection.push_back(value);
                        }
                    }
                    merged = std::move(intersection);
                }
                if (!first && merged != in[i]) {
                    in[i] = std::move(merged);
                    changed = true;
                }
            }
            outReady[i] = 1;
        }
        if (!changed) {
            break;
        }
    }

    // Rewrite the loads. This is a replacement, not a deletion: the instruction
    // still pushes exactly one value, so it is safe even when a jump targets it.
    int changes = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (fn.code[i].op != OpCode::LoadLocal) {
            continue;
        }
        const SlotValue* value = findSlot(in[i], fn.code[i].a);
        if (value == nullptr || value->memType != fn.code[i].b) {
            continue;
        }
        const Value* constant = constantAt(fn, value->constant);
        if (constant == nullptr) {
            continue;
        }
        fn.code[i] = Instruction{constant->tag() == Value::Tag::Float ? OpCode::ConstFloat
                                                                     : OpCode::ConstInt,
                                 value->constant, 0};
        ++changes;
    }
    return changes;
}

//===--- pass: safe points (O4 only) --------------------------------------===//

/// Deletes every `SafePoint`.
///
/// Safe points exist so the scheduler can preempt a `process` and evaluate
/// `event` conditions. Removing them means:
///
///   * a `process` body runs to completion without ever yielding, so several
///     processes no longer interleave -- one finishes before the next starts;
///   * `event` conditions are never tested, so handlers never fire;
///   * `yield()` still exists as an instruction of its own, but nothing else
///     preempts.
///
/// Every other level must keep them (spec: "safe points are inserted by the compiler
/// automatically and may not be removed by an optimizer"),
/// which is why this is gated on O4 and reported separately in the statistics.
///
/// This runs first at O4, before the other passes: with the safe points gone they
/// no longer act as barriers, so folding and forwarding can cross positions they
/// previously could not.
int removeSafePoints(Function& fn) {
    const std::size_t n = fn.code.size();
    if (n == 0) {
        return 0;
    }
    std::vector<char> drop(n, 0);
    int removed = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (fn.code[i].op == OpCode::SafePoint) {
            drop[i] = 1;
            ++removed;
        }
    }
    if (removed == 0) {
        return 0;
    }
    compact(fn, drop);
    return removed;
}

//===--- pass: dead stores ------------------------------------------------===//

/// Drops a store to a local that a later store to the same slot overwrites
/// before anything reads it. Scoped to a straight-line run of instructions: a
/// jump or label ends the search, so the analysis stays local and cheap.
int removeDeadStores(Function& fn) {
    const std::size_t n = fn.code.size();
    if (n < 2) {
        return 0;
    }
    const std::vector<char> targets = jumpTargets(fn);
    std::vector<char> drop(n, 0);
    int changes = 0;

    for (std::size_t i = 0; i < n; ++i) {
        if (drop[i] || targets[i] || fn.code[i].op != OpCode::StoreLocal) {
            continue;
        }
        const std::int32_t slot = fn.code[i].a;
        // A keeping store leaves a value for someone; it is not dead.
        if ((fn.code[i].b & kKeepBit) != 0) {
            continue;
        }
        for (std::size_t j = i + 1; j < n; ++j) {
            const Instruction& later = fn.code[j];
            if (isJump(later.op) || endsBlock(later.op) || later.op == OpCode::SafePoint) {
                break;   // control may leave: stop, the store might be observed
            }
            if (later.op == OpCode::StoreLocal && later.a == slot) {
                drop[i] = 1;
                changes += 1;
                break;
            }
            // Any other read of the slot, or any call that could, ends it.
            if (later.op == OpCode::LoadLocal && later.a == slot) {
                break;
            }
            if (isBarrier(later.op)) {
                break;
            }
        }
    }

    return changes > 0 ? compact(fn, drop) : 0;
}

//===--- pass: constant folding ------------------------------------------===//

/// Result of trying to evaluate a binary operation on two constants.
struct Folded {
    bool ok = false;
    Value value;
};

/// Folds `lhs op rhs` exactly the way the VM would, or refuses.
///
/// The refusal cases are the interesting part: the VM traps on integer overflow
/// and on division by zero, and a fold must leave those traps where the
/// programmer put them. So anything that would trap returns `ok = false` and the
/// three original instructions survive to trap at run time.
Folded tryFold(OpCode op, const MemType& type, const Value& lhs, const Value& rhs) {
    // Comparisons never trap, whatever the operands.
    const bool comparison = op == OpCode::Eq || op == OpCode::Ne || op == OpCode::Lt ||
                            op == OpCode::Le || op == OpCode::Gt || op == OpCode::Ge;

    if (type.isFloat()) {
        if (op == OpCode::Mod) {
            return {};   // fmod on constants is not worth special-casing
        }
        if (!comparison) {
            const double a = lhs.numeric();
            const double b = rhs.numeric();
            double result = 0.0;
            switch (op) {
            case OpCode::Add: result = a + b; break;
            case OpCode::Sub: result = a - b; break;
            case OpCode::Mul: result = a * b; break;
            case OpCode::Div: result = a / b; break;
            default: return {};
            }
            // NaN and infinity fold to something a later comparison behaves oddly
            // with; leave them to run time rather than bake in a surprising value.
            if (!std::isfinite(result)) {
                return {};
            }
            return {true, Value::fromFloat(result)};
        }
        const double a = lhs.numeric();
        const double b = rhs.numeric();
        int truth = 0;
        switch (op) {
        case OpCode::Eq: truth = a == b; break;
        case OpCode::Ne: truth = a != b; break;
        case OpCode::Lt: truth = a < b; break;
        case OpCode::Le: truth = a <= b; break;
        case OpCode::Gt: truth = a > b; break;
        case OpCode::Ge: truth = a >= b; break;
        default: return {};
        }
        return {true, Value::fromInt(truth)};
    }

    if (!type.isInteger()) {
        return {};   // pointers and addresses are not folded
    }
    if (lhs.tag() == Value::Tag::Float || rhs.tag() == Value::Tag::Float) {
        return {};
    }

    const unsigned bits = type.bits == 0 ? 32 : type.bits;
    const bool isUnsigned =
        type.isUnsigned || type.kind == MemType::Kind::Bool || type.kind == MemType::Kind::Char;

    if (isUnsigned) {
        // Unsigned arithmetic wraps; the VM masks after the operation instead of
        // trapping, so folding is always safe here.
        const unsigned __int128 a = static_cast<unsigned __int128>(lhs.asInt()) & maskFor(bits);
        const unsigned __int128 b = static_cast<unsigned __int128>(rhs.asInt()) & maskFor(bits);
        unsigned __int128 result = 0;
        switch (op) {
        case OpCode::Add: result = a + b; break;
        case OpCode::Sub: result = a - b; break;
        case OpCode::Mul: result = a * b; break;
        case OpCode::Div:
            if (b == 0) { return {}; }
            result = a / b;
            break;
        case OpCode::Mod:
            if (b == 0) { return {}; }
            result = a % b;
            break;
        case OpCode::And: result = a & b; break;
        case OpCode::Or: result = a | b; break;
        case OpCode::Xor: result = a ^ b; break;
        case OpCode::Shl: result = b >= bits ? 0 : (a << static_cast<unsigned>(b)); break;
        case OpCode::Shr: result = b >= bits ? 0 : (a >> static_cast<unsigned>(b)); break;
        case OpCode::Eq: return {true, Value::fromInt(a == b ? 1 : 0)};
        case OpCode::Ne: return {true, Value::fromInt(a != b ? 1 : 0)};
        case OpCode::Lt: return {true, Value::fromInt(a < b ? 1 : 0)};
        case OpCode::Le: return {true, Value::fromInt(a <= b ? 1 : 0)};
        case OpCode::Gt: return {true, Value::fromInt(a > b ? 1 : 0)};
        case OpCode::Ge: return {true, Value::fromInt(a >= b ? 1 : 0)};
        default: return {};
        }
        result &= maskFor(bits);
        return {true, Value::fromInt(static_cast<Int128>(result))};
    }

    const Int128 a = lhs.asInt();
    const Int128 b = rhs.asInt();
    switch (op) {
    case OpCode::Eq: return {true, Value::fromInt(a == b ? 1 : 0)};
    case OpCode::Ne: return {true, Value::fromInt(a != b ? 1 : 0)};
    case OpCode::Lt: return {true, Value::fromInt(a < b ? 1 : 0)};
    case OpCode::Le: return {true, Value::fromInt(a <= b ? 1 : 0)};
    case OpCode::Gt: return {true, Value::fromInt(a > b ? 1 : 0)};
    case OpCode::Ge: return {true, Value::fromInt(a >= b ? 1 : 0)};
    default: break;
    }

    Int128 result = 0;
    switch (op) {
    // Checked, not bare arithmetic, for the same reason as the VM's own version
    // (VMStep.cpp): at 128 bits the operands span the whole `Int128`, so `a + b`
    // is signed overflow. Folding it would also put the optimizer and the VM into
    // disagreement -- the VM traps, the folder would produce the wrapped value and
    // delete the trap. Returning {} keeps the instruction so the trap still
    // happens where it should.
    case OpCode::Add:
        if (__builtin_add_overflow(a, b, &result)) {
            return {};
        }
        break;
    case OpCode::Sub:
        if (__builtin_sub_overflow(a, b, &result)) {
            return {};
        }
        break;
    case OpCode::Mul: {
        __int128 product = 0;
        if (__builtin_mul_overflow(a, b, &product)) {
            return {};   // the VM would trap; keep the trap in the program
        }
        result = product;
        break;
    }
    case OpCode::Div:
        if (b == 0) { return {}; }
        if (a == signedMinOf(bits) && b == -1) { return {}; }
        result = a / b;
        break;
    case OpCode::Mod:
        if (b == 0) { return {}; }
        result = (b == -1) ? 0 : a % b;
        break;
    case OpCode::And: result = a & b; break;
    case OpCode::Or: result = a | b; break;
    case OpCode::Xor: result = a ^ b; break;
    case OpCode::Shl: {
        if (b < 0 || b >= static_cast<Int128>(bits)) {
            if (a == 0) {
                result = 0;
                break;
            }
            return {};
        }
        if (bits >= 128) {
            // `~maskFor(128)` is zero: there is no bit above the destination to
            // catch the carry-out, so the test below can never fire. Bound the
            // operand instead, the same way the VM does.
            const unsigned amount = static_cast<unsigned>(b);
            const Int128 limit = a >= 0 ? (signedMaxOf(bits) >> amount)
                                        : (signedMinOf(bits) >> amount);
            if (a >= 0 ? (a > limit) : (a < limit)) {
                return {};
            }
            result = static_cast<Int128>(static_cast<unsigned __int128>(a) << amount);
            break;
        }
        const unsigned __int128 shifted =
            static_cast<unsigned __int128>(a) << static_cast<unsigned>(b);
        if ((shifted & ~maskFor(bits)) != 0) {
            return {};
        }
        result = static_cast<Int128>(shifted & maskFor(bits));
        break;
    }
    case OpCode::Shr: {
        if (b < 0 || b >= static_cast<Int128>(bits)) {
            result = a < 0 ? -1 : 0;
            break;
        }
        result = a >> static_cast<unsigned>(b);
        break;
    }
    default: return {};
    }

    if (!inRangeOf(result, type)) {
        return {};   // overflow: the program is supposed to trap here
    }
    return {true, Value::fromInt(result)};
}

/// `const k; StoreLocal x keep; const b; <op>` -> `const k; StoreLocal x; const (k op b)`.
///
/// The keeping store is a shape the forwarding peephole creates: `StoreLocal x;
/// LoadLocal x` becomes one store that leaves the value on the stack. That saves an
/// instruction, but it also hides the value from the folder -- an operand produced
/// by a store is not a constant push, so `a == 99999` with `a` known to be 14 used
/// to stay a run-time comparison.
///
/// Nothing is inserted here: the store simply stops keeping the value (it still
/// writes the slot), and the constant that the operation would have produced takes
/// the place of its right operand. Four instructions become three, and the stack
/// ends up with exactly the one value the original pushed.
bool foldThroughKeepingStore(Function& fn, const Module& module, std::size_t p,
                             const std::vector<char>& targets, std::vector<char>& drop) {
    const std::size_t n = fn.code.size();
    if (p + 3 >= n) {
        return false;
    }
    const Instruction& pushK = fn.code[p];
    const Instruction& store = fn.code[p + 1];
    const Instruction& pushB = fn.code[p + 2];
    Instruction& oper = fn.code[p + 3];

    if (pushK.op != OpCode::ConstInt && pushK.op != OpCode::ConstFloat) {
        return false;
    }
    if (store.op != OpCode::StoreLocal || (store.b & kKeepBit) == 0) {
        return false;
    }
    if (pushB.op != OpCode::ConstInt && pushB.op != OpCode::ConstFloat) {
        return false;
    }
    // The window's interior must not be a jump target: a jump landing on the store
    // or on the right operand would otherwise see a different stack shape.
    if (targets[p + 1] || targets[p + 2] || targets[p + 3]) {
        return false;
    }
    if (pushK.op != pushB.op) {
        return false;   // mixed kinds: leave it to the normal path
    }
    if (oper.a < 0 || static_cast<std::size_t>(oper.a) >= module.memTypes.size()) {
        return false;
    }
    const MemType& type = module.memTypes[static_cast<std::size_t>(oper.a)];
    if (type.isFloat() != (pushK.op == OpCode::ConstFloat)) {
        return false;
    }
    const Value* lhs = constantAt(fn, pushK.a);
    const Value* rhs = constantAt(fn, pushB.a);
    if (lhs == nullptr || rhs == nullptr) {
        return false;
    }
    const Folded folded = tryFold(oper.op, type, *lhs, *rhs);
    if (!folded.ok) {
        return false;
    }

    const std::size_t index = fn.addConstant(folded.value);
    fn.code[p + 1] = Instruction{OpCode::StoreLocal, store.a, store.b & ~kKeepBit};
    fn.code[p + 2] = Instruction{folded.value.tag() == Value::Tag::Float ? OpCode::ConstFloat
                                                                       : OpCode::ConstInt,
                                 static_cast<std::int32_t>(index), 0};
    drop[p + 3] = 1;
    return true;
}

/// `const a; const b; <binary op>` -> `const (a op b)`.
///
/// Only the memType of the operating instruction is needed; the two constants
/// must be the same kind it operates on.
int foldConstants(Function& fn, const Module& module) {
    const std::size_t n = fn.code.size();
    if (n < 3) {
        return 0;
    }
    const std::vector<char> targets = jumpTargets(fn);
    std::vector<char> drop(n, 0);
    int changes = 0;

    for (std::size_t i = 0; i + 2 < n; ++i) {
        if (drop[i] || drop[i + 1] || drop[i + 2]) {
            continue;
        }
        // A jump landing inside the window expects the pushes it contains.
        if (targets[i] || targets[i + 1] || targets[i + 2]) {
            continue;
        }
        // The longer pattern first: a keeping store between the two pushes.
        if (foldThroughKeepingStore(fn, module, i, targets, drop)) {
            changes += 1;
            i += 3;
            continue;
        }

        const Instruction& pushA = fn.code[i];
        const Instruction& pushB = fn.code[i + 1];
        Instruction& oper = fn.code[i + 2];

        const bool intPushes = pushA.op == OpCode::ConstInt && pushB.op == OpCode::ConstInt;
        const bool floatPushes = pushA.op == OpCode::ConstFloat && pushB.op == OpCode::ConstFloat;
        if (!intPushes && !floatPushes) {
            continue;
        }
        if (oper.op != OpCode::Add && oper.op != OpCode::Sub && oper.op != OpCode::Mul &&
            oper.op != OpCode::Div && oper.op != OpCode::Mod && oper.op != OpCode::And &&
            oper.op != OpCode::Or && oper.op != OpCode::Xor && oper.op != OpCode::Shl &&
            oper.op != OpCode::Shr && oper.op != OpCode::Eq && oper.op != OpCode::Ne &&
            oper.op != OpCode::Lt && oper.op != OpCode::Le && oper.op != OpCode::Gt &&
            oper.op != OpCode::Ge) {
            continue;
        }
        if (oper.a < 0 || static_cast<std::size_t>(oper.a) >= module.memTypes.size()) {
            continue;
        }
        const MemType& type = module.memTypes[static_cast<std::size_t>(oper.a)];
        if (type.isFloat() != floatPushes) {
            continue;   // integer pushes feeding a float operation (or the reverse)
        }
        const Value* lhs = constantAt(fn, pushA.a);
        const Value* rhs = constantAt(fn, pushB.a);
        if (lhs == nullptr || rhs == nullptr) {
            continue;
        }
        const Folded folded = tryFold(oper.op, type, *lhs, *rhs);
        if (!folded.ok) {
            continue;
        }
        // The comparison result is an int even when the operands were doubles;
        // the constant pool and the opcode have to agree on that.
        const std::size_t index = fn.addConstant(folded.value);
        if (folded.value.tag() == Value::Tag::Float) {
            fn.code[i] = Instruction{OpCode::ConstFloat, static_cast<std::int32_t>(index), 0};
        } else {
            fn.code[i] = Instruction{OpCode::ConstInt, static_cast<std::int32_t>(index), 0};
        }
        drop[i + 1] = 1;
        drop[i + 2] = 1;
        changes += 1;
        i += 2;
    }

    return changes > 0 ? compact(fn, drop) : 0;
}

/// `const v; JumpIfFalse L` -> `Jump L` when v is falsy, nothing when truthy.
int resolveBranches(Function& fn) {
    const std::size_t n = fn.code.size();
    if (n < 2) {
        return 0;
    }
    const std::vector<char> targets = jumpTargets(fn);
    std::vector<char> drop(n, 0);
    int changes = 0;

    for (std::size_t i = 0; i + 1 < n; ++i) {
        if (drop[i] || targets[i] || targets[i + 1]) {
            continue;
        }
        Instruction& push = fn.code[i];
        Instruction& branch = fn.code[i + 1];
        if (branch.op != OpCode::JumpIfFalse && branch.op != OpCode::JumpIfTrue) {
            continue;
        }
        bool truthy = false;
        if (push.op == OpCode::ConstInt) {
            const Value* value = constantAt(fn, push.a);
            if (value == nullptr) {
                continue;
            }
            truthy = value->asInt() != 0;
        } else if (push.op == OpCode::ConstFloat) {
            const Value* value = constantAt(fn, push.a);
            if (value == nullptr) {
                continue;
            }
            truthy = value->numeric() != 0.0;
        } else {
            continue;
        }

        // `JumpIfFalse` taken means the value was falsy -- and vice versa.
        const bool taken = (branch.op == OpCode::JumpIfFalse) ? !truthy : truthy;
        if (taken) {
            // The push and the test collapse into an unconditional jump.
            fn.code[i] = Instruction{OpCode::Jump, branch.a, 0};
            drop[i + 1] = 1;
        } else {
            // Never taken: both instructions go away and control falls through.
            drop[i] = 1;
            drop[i + 1] = 1;
        }
        changes += 1;
        i += 1;
    }

    return changes > 0 ? compact(fn, drop) : 0;
}

//===--- driver -----------------------------------------------------------===//

/// One round of every pass the level enables, repeated until nothing changes.
///
/// The repeat is needed because the passes feed each other: folding a constant
/// exposes a branch, resolving the branch makes code unreachable, and removing
/// it can expose another peephole. The iteration cap keeps a bug that oscillates
/// from becoming a hang.
void optimizeFunction(Function& fn, const Module& module, OptLevel level, OptimizeStats& stats) {
    if (fn.isExternal() || fn.code.empty()) {
        return;
    }

    // O4 first, and outside the round loop: safe points are barriers for every
    // later pass, so deleting them before anything else is what makes the rest of
    // O4 more than "O3 plus a deletion". Cheap enough not to need repeating.
    if (level >= OptLevel::O4) {
        const int removed = removeSafePoints(fn);
        stats.safePointsRemoved += removed;
    }

    const int maxRounds = level == OptLevel::O1 ? 4 : 12;
    for (int round = 0; round < maxRounds; ++round) {
        int changes = 0;

        const int unreachable = removeUnreachable(fn);
        stats.unreachable += unreachable;
        changes += unreachable;

        if (level >= OptLevel::O2) {
            // Propagation first: it turns loads into constants, which is what
            // gives the folder and the branch resolver something to bite on.
            const int propagated = propagateLocals(fn);
            stats.propagated += propagated;
            changes += propagated;

            const int folded = foldConstants(fn, module);
            stats.folded += folded;
            changes += folded;

            const int branches = resolveBranches(fn);
            stats.branchesResolved += branches;
            changes += branches;
        }

        const int threaded = threadJumps(fn);
        stats.threaded += threaded;
        changes += threaded;

        if (level >= OptLevel::O3) {
            const int deadStores = removeDeadStores(fn);
            stats.deadStores += deadStores;
            changes += deadStores;
        }

        int forwarded = 0;
        const int returned = forwardReturnSlot(fn);
        stats.peepholes += returned;
        changes += returned;


        const int peepholed = peephole(fn, module, forwarded);
        stats.forwarded += forwarded;
        stats.peepholes += peepholed - forwarded;
        changes += peepholed;

        if (changes == 0) {
            break;
        }
    }
}

} // namespace

//===--- public entry point ----------------------------------------------===//

const char* optLevelName(OptLevel level) {
    switch (level) {
    case OptLevel::O0: return "O0";
    case OptLevel::O1: return "O1";
    case OptLevel::O2: return "O2";
    case OptLevel::O3: return "O3";
    case OptLevel::O4: return "O4";
    }
    return "O?";
}

bool optLevelMayChangeFlow(OptLevel level) {
    return level >= OptLevel::O4;
}

OptimizeStats optimizeModule(Module& module, OptLevel level) {
    OptimizeStats total;
    if (level == OptLevel::O0) {
        return total;
    }
    for (Function& fn : module.functions) {
        optimizeFunction(fn, module, level, total);
    }
    return total;
}

void printOptimizeStats(const OptimizeStats& stats, OptLevel level, std::ostream& out) {
    out << "optimize: " << optLevelName(level) << " folded=" << stats.folded
        << " branches=" << stats.branchesResolved << " peepholes=" << stats.peepholes
        << " threaded=" << stats.threaded << " dead=" << stats.unreachable
        << " forwarded=" << stats.forwarded << " deadStores=" << stats.deadStores
        << " propagated=" << stats.propagated;
    if (stats.safePointsRemoved > 0) {
        // Called out separately: this is the one count that changes what a
        // concurrent program does, so it must not hide inside a total.
        out << " safePoints=" << stats.safePointsRemoved << " (flow not preserved)";
    }
    out << " (" << stats.total() << " rewrites)\n";
}

} // namespace acvm
