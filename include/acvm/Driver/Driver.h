//===--- Driver.h - Orchestrates the ACVM pipeline ----------------------===//
#pragma once

#include "acvm/IR/Bytecode.h"
#include "acvm/IR/Optimize.h"

#include <iosfwd>
#include <memory>
#include <string>
#include <vector>

namespace acvm {

class VM;
class SourceManager;
class DiagnosticEngine;
class Analysis;
struct Module;
struct Unit;

struct DriverOptions {
    bool dumpTokens = false;
    bool dumpAst = false;
    bool dumpIr = false;
    bool assertions = true;
    /// Compilation tier: 0 off, 1 baseline, 2 aggressive. Off by default, because the JIT is
    /// opt-in until a differential run has shown it agrees with the interpreter on everything
    /// the test suite covers.
    ///
    /// Two levels rather than a flag, because the aggressive passes are *not* free to verify:
    /// every one of them has to be checked against the interpreter at both levels, and a
    /// boolean would make "which passes ran" invisible at the call site. `--jit` means 1.
    ///
    /// Level 2 must remain semantically identical to level 1 -- the differential test is the
    /// only proof either of them has, and it compares outputs. A pass that needs to change what
    /// the program observes is not a level-2 pass; it is a different language.
    int jitLevel = 0;
    /// Build every function before the program runs, instead of at the first call to each.
    /// For programs where a stall in the wrong place costs more than start-up time does.
    bool jitPrecompile = false;
    /// Print retired instruction count after a run (performance work).
    bool stats = false;
    /// Also print the per-opcode breakdown.
    bool statsDetail = false;
    /// Print what the JIT did per function: how much of the body produced code, where the
    /// hand-off sits, and how many times each function was entered. Implies `stats`.
    bool statsJit = false;
    /// Print each compiled function's machine-code size and address-normalised fingerprint,
    /// then exit without running the program. Every reachable function is compiled first,
    /// so the report covers the reachable graph rather than what a run happened to call.
    /// Implies `--jit` when no tier was given.
    bool jitFingerprint = false;
    /// How deep a call chain may go. Zero means the VM's default, which is `kMaxCallDepth`
    /// capped at 10 000 -- the number this used to be fixed at. `--max-depth` overrides it.
    ///
    /// A run-time setting rather than a constant because how deep a program can go is a
    /// property of the machine it runs on: the ceiling is the native stack, and a program that
    /// recurses once per input element needs to say how much input it expects.
    std::size_t maxCallDepth = 0;
    /// Page budget in bytes. Zero means the VM's default (`kDefaultMemoryBytes`), which is
    /// 256 MB. `-mxm` sets it.
    ///
    /// A run-time setting for the same reason `--max-depth` is one: how much memory a program
    /// needs is a property of its input, and the interesting cases are the ones that want
    /// *less* -- a test, a CI run, or a machine that must not be pushed into swap. The stack
    /// bound follows it (half the budget), so lowering it also lowers what a recursion may use.
    std::uint64_t maxMemoryBytes = 0;
    /// How hard to optimize. Defaults to O2: the same default clang and gcc use,
    /// and the level at which constant folding and branch resolution are on but
    /// nothing speculative happens.
    OptLevel optimize = OptLevel::O2;

    /// Attach the Axiom Debugger (`--adb`). The debugger itself lives in
    /// `stdlib/adb.c`; this flag only closes the circuit between the VM's hook
    /// slot and that library, so a run without it pays one pointer test per
    /// instruction and nothing else.
    bool adb = false;
    /// Breakpoints given on the command line, in `adbBreak` syntax.
    std::vector<std::string> adbBreaks;
    /// Read debugger commands from this file instead of the terminal. A scripted
    /// session is how the debugger is tested: the transcript is the assertion.
    std::string adbScript;
    /// Wait for a debugger to connect on this named pipe (`\\.\pipe\<name>` on
    /// Windows, a Unix socket on POSIX) instead of using stdin/stdout. The program
    /// blocks at the entry stop until a client connects, which is what makes an
    /// `attach` to a waiting program possible.
    std::string adbListen;
    /// Suppress the banner and the per-stop chatter (for scripted runs).
    bool adbQuiet = false;
};

/// One module a compile pulled in, and where it was found.
///
/// Recorded by the same walk that resolves imports, which is the point: a packager that
/// recomputed this from the sources would be a second implementation of module resolution,
/// and the two would drift the first time a search rule changed. The compiler already knows
/// the answer, so it says it.
struct ModuleDependency {
    /// The `library "name";` the module declares, empty when the module is pure Axiom.
    /// A non-empty value names a shared library that must ship with the program.
    std::string library;
    /// Absolute path of the `.ax` / `.axd` file, which is also where a project-local
    /// library's shared object lives.
    std::string path;
    /// `module "name" version "x.y.z";`, when the file declared one.
    std::string module;
    std::string version;
};

/// Wires the stages together:
///
///   source -> Lexer -> Parser -> Sema -> IRGen -> Module -> VM / container
///
/// Every entry point returns a process exit code (0 = success).
class Driver {
public:
    Driver(std::ostream& out, std::ostream& err);

    /// Every module the last compile loaded, in load order. Empty before a compile, and
    /// left untouched by an entry point that failed before resolution.
    [[nodiscard]] const std::vector<ModuleDependency>& dependencies() const {
        return m_dependencies;
    }

    /// Program arguments given after `--`; visible to the program through
    /// `argCount()` / `argAt(i)`. Applies to `runSource` and `runBytecode`.
    void setProgramArgs(std::vector<std::string> args) { m_programArgs = std::move(args); }

    int runSource(const std::string& path, const DriverOptions& options);
    int buildSource(const std::string& path, const std::string& output,
                    const DriverOptions& options);
    int checkSource(const std::string& path, const DriverOptions& options);
    int dumpTokenStream(const std::string& path);
    int dumpSyntaxTree(const std::string& path);
    int dumpBytecode(const std::string& path, const DriverOptions& options = {});
    int runBytecode(const std::string& path, const DriverOptions& options = {});

    /// Runs a module that is already in memory.
    ///
    /// `origin` names the payload in diagnostics and, more importantly, is what the shared
    /// library search path is derived from -- so a payload appended to an executable looks
    /// for its libraries beside that executable, exactly as a file beside it would.
    int runBytecodeFromMemory(const void* data, std::size_t size, const std::string& origin,
                              const DriverOptions& options = {});
    int disassembleBytecode(const std::string& path);

    /// Compiles without running or writing anything, and hands back the module.
    ///
    /// Public because a tool that reports on a program -- how large it is, what its functions
    /// cost -- needs the same module the VM would have run, and building it a second way would
    /// be a second answer to "what did the compiler produce". Returns false with the
    /// diagnostics already printed.
    bool compile(const std::string& path, Module& module, const DriverOptions& options);

    /// Runs the front end -- lexer, parser, import expansion, type check -- on `text` as if
    /// it were the file at `path`, and keeps everything it produced: the buffers, the merged
    /// tree, the diagnostics as data, and the semantic tables.
    ///
    /// The language server's entry point. The text is what the editor holds, not what is on
    /// disk, so unsaved edits are checked; imports still resolve against `path`, and an
    /// imported file is read from disk as usual. Nothing is written to `m_out` or `m_err` --
    /// the formatted diagnostics stay in the returned object.
    ///
    /// Unlike `compile`, a stopped analysis still returns its object: the tree parsed before a
    /// semantic error is what a query wants to walk, and the diagnostics say why it stopped.
    /// It never returns null; `Analysis::ok()` and `Analysis::unit()` say how far it got.
    [[nodiscard]] std::unique_ptr<Analysis> analyze(const std::string& path, const std::string& text,
                                                    const DriverOptions& options = {});

private:

    /// Loads `adb` next to the standard library and installs its hooks into the
    /// VM. Returns false with a message when `--adb` was requested but the library
    /// is missing -- a debugger that silently does not attach is worse than one
    /// that refuses to start.
    bool attachDebugger(VM& vm, const DriverOptions& options, std::string& error);

    std::vector<std::string> m_programArgs;
    std::vector<ModuleDependency> m_dependencies;
    /// Loads every file reachable from `root`'s import declarations and merges
    /// their declarations into `root`, dependencies first (spec §6.3).
    bool expandImports(Unit& root, const std::string& rootPath, SourceManager& sources,
                       DiagnosticEngine& diagnostics);
    void reportStats(const VM& vm, const Module& module);
    /// Prints one line per compiled/refused function for `--jit-fingerprint`.
    void reportJitFingerprints(const VM& vm, const Module& module);
    /// Runs the precompile pass when asked for, and says what it cost. Both run entry points
    /// call this: a program loaded from bytecode has the same right to a stall-free run as one
    /// compiled from source, and the flag means the same thing either way.
    void applyPrecompile(VM& vm, const Module& module, const DriverOptions& options);

    std::ostream& m_out;
    std::ostream& m_err;
    bool m_stats = false;
    /// Functions the precompile pass built. `--stats` compares it against the total the run
    /// ended with, so "the pass reached everything" is a number rather than a claim -- a
    /// function the walk missed shows up as run-time compilation.
    std::size_t m_precompiled = 0;
    bool m_statsDetail = false;
    bool m_statsJit = false;
    bool m_jitFingerprint = false;

    /// The part of running a module that does not depend on where its bytes came from.
    int runLoaded(Module& module, const std::string& origin, const DriverOptions& options);
};

} // namespace acvm
