//===--- Tooling.h - commands that inspect a program rather than run it ---===//
#pragma once

#include <iosfwd>
#include <string>
#include <vector>

namespace acvm {
struct DriverOptions;
}

namespace acvm::tooling {

/// `acvm size <file.ax> [--json]` -- where a module's bytes went.
///
/// The question it answers is asked when a module is too big to ship or too slow to load:
/// which function is the big one, and is it code or constants. Reading `function.code.size()`
/// from a dump answers it for one function at a time; this answers it for all of them, sorted,
/// so the answer is the first line. With `json`, the same rows are printed as one JSON object
/// (`file`, `optimize`, `totalBytes`, `functions[]`, `largest`), which is what a tool reads.
int size(const std::string& path, bool json, std::ostream& out, std::ostream& err);

/// `acvm calls <file.ax> [--json]` -- the static call graph.
///
/// Nodes are the functions of the compiled module (same indices as `ir --json`), edges are
/// `Call` / `TailCall` instructions with the source line they carry. A call through a function
/// value (`CallIndirect`) has no static target and is reported beside the direct calls rather
/// than invented as an edge. With `json` the graph is printed as an object with `functions[]`,
/// `edges[]`, `roots[]`, `uncalled[]` and `recursive[]`; without it, as one block per function.
int calls(const std::string& path, bool json, std::ostream& out, std::ostream& err);

/// `acvm ir <file.ax> --json` -- the compiled module at `options.optimize`, structured.
///
/// The same listing `dumpBytecode` prints, except that every instruction is an object
/// (`ip`, `op`, `operands`, raw `a`/`b`, source `file`/`line`) instead of a padded line, so a
/// bytecode panel can colour and decode it without parsing spaces.
int irJson(const std::string& path, const DriverOptions& options, std::ostream& out,
           std::ostream& err);

/// `acvm bench <file.ax> [--json] [--runs N]` -- every optimisation level on every tier.
///
/// Runs the program once per cell of `-O0..-O4` x {interpreter, jit-c1, jit-c2} (JIT cells
/// only on hosts where `kJitSupported`), reports the best wall time of `runs` runs, the
/// retired instruction count of the interpreter cells and the bytecode size at that level.
/// Program output is discarded: what is being compared is the cost, not the text. On -O4 the
/// note from the option table applies -- it is not flow preserving, so a program that relies
/// on scheduling may not finish the same way.
int bench(const std::string& path, bool json, int runs, std::ostream& out, std::ostream& err);

/// `acvm doc <path...> [--out <file>]` -- Markdown from the comments above a declaration.
///
/// Reads the source, not the syntax tree. A doc generator that depended on the AST would stop
/// working on a file that does not compile, which is exactly when someone wants to read the
/// signatures -- and the comment-to-declaration adjacency it needs is a property of the text.
int doc(const std::vector<std::string>& paths, const std::string& output, std::ostream& out,
        std::ostream& err);

/// `acvm test [dir]` -- run every `*_check.ax` and `test_*.ax` under a directory.
///
/// Each file is run in its own process. In-process would be faster and wrong: a test that
/// traps leaves the VM in whatever state it trapped in, and one process per file means a
/// failure is contained and the rest still run.
int test(const std::string& directory, bool verbose, std::ostream& out, std::ostream& err);

/// `acvm init <dir>` -- a project with one program and one test that fails first.
int init(const std::string& directory, std::ostream& out, std::ostream& err);

/// `acvm lsp` -- the language server, JSON-RPC 2.0 over the given streams.
///
/// `in` and `out` are the protocol channel (a client passes its pipes, main passes std::cin
/// and std::cout); diagnostics go through `publishDiagnostics` rather than `err`, so the
/// error stream stays free for protocol-level trouble. Runs until `exit` or end of input:
/// 0 after a clean `shutdown`, 1 when the client went away without asking (the LSP rule
/// for `exit` without `shutdown`, applied to a closed pipe too).
int lsp(std::istream& in, std::ostream& out);

/// `acvm dap` -- the Debug Adapter Protocol server, DAP over the given streams.
///
/// The same protocol the VS Code extension used to implement in JavaScript, moved next to
/// the debugger it drives: it still speaks `acvm run --adb` to a child process, but the
/// framing, the state machine and the child handling live in the compiler, so the editor
/// extension is a manifest plus a path and the IDE gets the same adapter. `out` carries the
/// protocol and nothing else. Runs until the client closes `in` or sends disconnect.
int dap(std::istream& in, std::ostream& out);

} // namespace acvm::tooling
