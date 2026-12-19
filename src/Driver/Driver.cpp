//===--- Driver.cpp -----------------------------------------------------===//
#include "acvm/Driver/Driver.h"

#include "OfficialExtraModules.h"
#include "acvm/Common/TextDistance.h"

#include "acvm/AST/ASTPrinter.h"
#include "acvm/Common/Diagnostic.h"
#include "acvm/Common/SourceManager.h"
#include "acvm/Driver/Analysis.h"
#include "acvm/IR/Disassembler.h"
#include "acvm/IR/IRGen.h"
#include "acvm/IR/Optimize.h"
#include "acvm/IR/Serializer.h"
#include "acvm/Lex/Lexer.h"
#include "acvm/Parse/Parser.h"
#include "acvm/Sema/Sema.h"
#include "acvm/VM/VM.h"
#include "acvm/VM/DebugApi.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <map>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// <windows.h> still defines the 16-bit era `near`/`far` macros, and this file
// has a local variable called `near`.
#undef near
#undef far
#include <fcntl.h>
#include <io.h>
#else
#include <cstdio>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace acvm {


namespace {

/// Absolute, lexically normal form of `path`. Used as the identity of a module
/// so that the same file reached by two different routes is loaded once.
std::string canonicalPath(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path result = std::filesystem::weakly_canonical(path, ec);
    if (ec) {
        result = std::filesystem::absolute(path, ec);
    }
    return result.generic_string();
}

/// Directories searched for `import (name)`, in order: the importing file's own
/// directory, then the standard library, then the extra library.
///
/// `ACVM_STDLIB` overrides the built-in path, which is what lets a checkout run
/// the tests from anywhere and an installed toolchain point at its own stdlib.
/// `ACVM_EXTRALIB` does the same for the optional layer; without it the extra
/// directory is taken to be a sibling of the standard one, which is how both a
/// checkout and an installed toolchain are laid out.
///
/// `extralib` comes last on purpose. A name that exists in both places must
/// resolve to `stdlib` -- the optional layer may be replaced or deleted, and a
/// program's meaning must not change because of that.
/// Directory holding the running executable, or empty when the platform will not
/// say.
///
/// The installed layout is derived from this: `acvm` in `.../bin` with its modules
/// in `.../share/acvm/stdlib`. Without that fallback an installed toolchain would
/// only work on the machine that built it, because the compile-time default below
/// points into the source tree -- which is exactly the bug this exists to fix. A
/// copy of `acvm` in another directory used to fail with a parse error from a
/// *stale* stdlib it found on the build machine, or with "module not found" once
/// that tree was gone.
std::filesystem::path executableDir() {
    // The platform headers live in VM.cpp, which already needs them for dynamic
    // loading. Asking it for the path keeps this file free of `windows.h` -- whose
    // `near` and `far` macros are empty and silently break any variable of that
    // name (there is one below, in a diagnostic).
    const std::string path = vmExecutablePath();
    if (path.empty()) {
        return {};
    }
    return std::filesystem::path(path).parent_path();
}

/// Appends `candidate` when it is a directory and not already present.
///
/// Duplicates matter here: a build tree can have the executable's directory and the
/// compile-time default be the same path, and searching it twice would make the
/// diagnostic about a missing module list the same directory twice.
void addDirIfPresent(std::vector<std::filesystem::path>& dirs,
                     const std::filesystem::path& candidate) {
    if (candidate.empty()) {
        return;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(candidate, ec)) {
        return;
    }
    const std::filesystem::path normal = std::filesystem::weakly_canonical(candidate, ec);
    for (const std::filesystem::path& existing : dirs) {
        const std::filesystem::path other = std::filesystem::weakly_canonical(existing, ec);
        if (other == normal) {
            return;
        }
    }
    dirs.push_back(normal);
}

/// One module directory, resolved in the order a user can predict:
///
///   1. `$ACVM_STDLIB` / `$ACVM_EXTRALIB` -- an explicit override always wins
///   2. next to the executable, in the installed layout (`../share/acvm/<name>` and
///      a plain `<exe>/<name>` sibling)
///   3. the compile-time default, which is the source tree in a checkout
///
/// Installed before default, not the other way round: an installed toolchain must
/// be self-consistent, and its compile-time default still names the machine that
/// built it. In a checkout the installed layout does not exist, so the default is
/// what gets used and nothing changes.
void addModuleDir(std::vector<std::filesystem::path>& dirs, const char* envName,
                  const char* baked, const char* leaf,
                  const std::filesystem::path& exeDir) {
    if (const char* env = std::getenv(envName); env != nullptr && env[0] != '\0') {
        addDirIfPresent(dirs, env);
        return;
    }
    if (!exeDir.empty()) {
        addDirIfPresent(dirs, exeDir / leaf);
        addDirIfPresent(dirs, exeDir / ".." / "share" / "acvm" / leaf);
    }
    if (baked != nullptr && baked[0] != '\0') {
        addDirIfPresent(dirs, baked);
    }
}

std::vector<std::filesystem::path> moduleSearchDirs(const std::filesystem::path& importingDir) {
    std::vector<std::filesystem::path> dirs;

    // An empty `importingDir` means the source was named without a directory --
    // `acvm run prog.ax` -- whose parent_path() is "" and which therefore means the
    // current directory. Skipping it as "absent" silently removed the caller's own
    // directory from the search path, so `import (mylib)` only worked when the file
    // was named by an absolute path. "." is spelled out so `addDirIfPresent` can
    // still reject a genuinely missing directory.
    addDirIfPresent(dirs, importingDir.empty() ? std::filesystem::path(".") : importingDir);

    // The executable's directory is looked up once and shared by both layers.
    const std::filesystem::path exeDir = executableDir();

#ifdef ACVM_STDLIB_DIR
    const char* bakedStdlib = ACVM_STDLIB_DIR;
#else
    const char* bakedStdlib = nullptr;
#endif
#ifdef ACVM_EXTRALIB_DIR
    const char* bakedExtralib = ACVM_EXTRALIB_DIR;
#else
    const char* bakedExtralib = nullptr;
#endif

    addModuleDir(dirs, "ACVM_STDLIB", bakedStdlib, "stdlib", exeDir);
    addModuleDir(dirs, "ACVM_EXTRALIB", bakedExtralib, "extralib", exeDir);
    return dirs;
}

/// The official extra modules this compiler was built with, from a header CMake
/// generates out of `extralib/`.
///
/// They exist only to improve one diagnostic. Nothing here requires any of them
/// to be installed, and a name that is not in this list is simply unknown -- a
/// user's own module of the same name is indistinguishable from the official one,
/// which is correct: the list describes a *release*, not the user's disk.
[[nodiscard]] bool isOfficialExtraModule(const std::string& name) {
    for (const std::string_view candidate : kOfficialExtraModules) {
        if (candidate == name) {
            return true;
        }
    }
    return false;
}

/// Closest official extra module within a small edit distance, for `import
/// (jason)`. Returns an empty string when nothing is close enough to be worth
/// suggesting -- a wrong guess is worse than no guess.
std::string nearestOfficialExtraModule(const std::string& name) {
    std::string best;
    std::size_t bestDistance = 0;
    for (const std::string_view candidate : kOfficialExtraModules) {
        const std::size_t distance = editDistance(name, std::string(candidate));
        // Two edits covers a transposition or a single wrong character; longer
        // names tolerate a little more.
        const std::size_t limit = candidate.size() >= 5 ? 2 : 1;
        if (distance <= limit && (best.empty() || distance < bestDistance)) {
            best = std::string(candidate);
            bestDistance = distance;
        }
    }
    return best;
}

/// Extensions an `import (name)` may resolve to, in priority order:
///
///   .axd  declarations for a shared library (`library "x";`), no code
///   .ax   ordinary Axiom source
///
/// `.axd` comes first so a declaration file is preferred over a same-named
/// implementation, but the names rarely collide: a module is normally one or
/// the other.
constexpr const char* kModuleExtensions[] = {".axd", ".ax"};

/// True when `path` ends in `.axd`, i.e. it is meant to be a declaration file.
bool hasDeclarationExtension(const std::string& path) {
    return path.size() >= 4 && path.compare(path.size() - 4, 4, ".axd") == 0;
}

/// `Math` -> `Math.axd`, `Math.ax`, then the lowercase variants, in each search
/// directory. Spec §6.1 makes one file a compilation unit; the convention is
/// the module name as the file name.
std::vector<std::filesystem::path> moduleCandidates(const std::string& name,
                                                    const std::vector<std::filesystem::path>& dirs) {
    std::string lower = name;
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    std::vector<std::filesystem::path> candidates;
    for (const char* extension : kModuleExtensions) {
        for (const std::filesystem::path& dir : dirs) {
            candidates.push_back(dir / (name + extension));
        }
    }
    if (lower != name) {
        for (const char* extension : kModuleExtensions) {
            for (const std::filesystem::path& dir : dirs) {
                candidates.push_back(dir / (lower + extension));
            }
        }
    }
    return candidates;
}

/// True when `name` resolves to a file the loader would accept. Used by the
/// suggestion path: "'net' is installed" and "'net' is an official module you do
/// not have" need different words, and guessing wrong makes the note a lie.
bool moduleIsPresent(const std::string& name, const std::filesystem::path& importingDir) {
    for (const std::filesystem::path& candidate :
         moduleCandidates(name, moduleSearchDirs(importingDir))) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) {
            return true;
        }
    }
    return false;
}

/// `module "json" version "0.1.0";` must name the file it is written in.
///
/// A declaration that can disagree with reality is worse than no declaration: the
/// package tooling of the future will trust this string, and a stale one would make
/// it resolve the wrong module -- silently, since both files compile. Checking the
/// stem costs one string compare and turns that into a diagnostic at the moment the
/// file is renamed.
///
/// The extension is stripped because a module may be `.ax` or `.axd`: `net` is
/// declared in `net.axd`, and both spell the module `net`.
bool checkModuleIdentity(const Unit& unit, const std::filesystem::path& path,
                         DiagnosticEngine& diagnostics) {
    if (!unit.declaresModule()) {
        return true;
    }
    const std::string stem = path.stem().generic_string();
    if (unit.moduleName == stem) {
        return true;
    }
    diagnostics.error(unit.moduleRange,
                      "this file declares module '" + unit.moduleName + "', but it is '" +
                          path.filename().generic_string() +
                          "'; a module's name must match its file name, because that is what "
                          "'import (" +
                          unit.moduleName + ")' searches for");
    return false;
}

struct ModuleGraph {
    std::vector<std::unique_ptr<Unit>> order;   // dependencies before dependents
    std::map<std::string, int> state;           // 1 = on the stack, 2 = done
    std::vector<std::string> stack;             // for cycle reporting
};

} // namespace

/// Locates the Axiom fallback for a declaration file: `library "stdlib"` in
/// stdlib.axd pairs with stdlib.ax, which implements the same functions in
/// portable Axiom so a program still runs where the shared library is absent.
/// Returns an empty path when there is no such file, which is not an error --
/// not every C function has a sensible Axiom equivalent.
std::filesystem::path findLibraryFallback(const std::string& libraryName,
                                          const std::filesystem::path& declarationFile) {
    const std::vector<std::filesystem::path> dirs =
        moduleSearchDirs(declarationFile.parent_path());
    for (const std::filesystem::path& dir : dirs) {
        const std::filesystem::path candidate = dir / (libraryName + ".ax");
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) {
            return candidate;
        }
    }
    return {};
}

bool Driver::expandImports(Unit& root, const std::string& rootPath, SourceManager& sources,
                           DiagnosticEngine& diagnostics) {
    ModuleGraph graph;
    m_dependencies.clear();

    // Depth first, post order: a module's own imports are emitted before it, so
    // the merged declaration list follows the load order of spec §6.3.
    std::function<bool(Unit&, const std::filesystem::path&)> visit =
        [&](Unit& unit, const std::filesystem::path& self) -> bool {
        const std::filesystem::path dir = self.parent_path();
        const std::string selfKey = canonicalPath(self);
        // Recorded here rather than after the merge because the merge throws away which
        // file each declaration came from, and a packager needs the file to find the
        // shared object next to it. `self` is the path this unit was actually loaded
        // from, which is the only answer that accounts for the search order.
        m_dependencies.push_back(ModuleDependency{unit.libraryName, selfKey, unit.moduleName,
                                                  unit.moduleVersion});
        bool ok = true;
        for (StmtPtr& decl : unit.decls) {
            if (!decl || decl->kind != StmtKind::ImportDecl) {
                continue;
            }
            for (const auto& [name, range] : decl->modules) {
                std::filesystem::path resolved;
                bool found = false;

                // A file may import a module that has the same name as itself
                // (`examples/algorithm.ax` importing `algorithm`); that means
                // the library, not this file, so the file itself is skipped
                // while searching rather than reported as a self cycle.
                bool sawSelf = false;
                const auto acceptable = [&](const std::filesystem::path& candidate) {
                    std::error_code ec;
                    if (!std::filesystem::exists(candidate, ec)) {
                        return false;
                    }
                    if (canonicalPath(candidate) == selfKey) {
                        sawSelf = true;
                        return false;
                    }
                    return true;
                };

                if (decl->modulesArePaths) {
                    const std::filesystem::path given(name);
                    const std::filesystem::path candidate = given.is_absolute() ? given : dir / given;
                    if (acceptable(candidate)) {
                        resolved = candidate;
                        found = true;
                    }
                } else {
                    const std::vector<std::filesystem::path> search = moduleSearchDirs(dir);
                    for (const std::filesystem::path& candidate : moduleCandidates(name, search)) {
                        if (acceptable(candidate)) {
                            resolved = candidate;
                            found = true;
                            break;
                        }
                    }
                }

                if (!found && sawSelf) {
                    diagnostics.error(range, "'" + name + "' resolves to this file itself; "
                                                     "a file cannot import itself");
                    ok = false;
                    continue;
                }
                if (!found) {
                    if (decl->modulesArePaths) {
                        const std::string where =
                            dir.empty() ? std::string(".") : dir.generic_string();
                        diagnostics.error(range, "cannot find module '" + name + "' (looked for '" +
                                                     where + "/" + name + "')");
                        //  Quoted means a *path*, unquoted means a module *name*, and the two
                        //  are different searches: a path is resolved against the importing
                        //  file's own directory only, a name against `moduleSearchDirs`. So
                        //  `import "io";` never finds the standard library even though
                        //  `import (io);` does, and the message above -- which is correct and
                        //  literal -- sends the reader looking for a missing file when the
                        //  intent was a module. Measured: this was reported as "import does not
                        //  work outside a directory that has stdlib", which is not what happens
                        //  and not something a search-path change would fix.
                        //
                        //  Only when the same name *is* a module somewhere: a path that simply
                        //  does not exist gets no suggestion, and a path with an extension or a
                        //  directory in it cannot collide because `moduleCandidates` appends
                        //  `.ax`/`.axd` to the whole string.
                        //  Two different mistakes look identical from here, and the order
                        //  matters: a file sitting next to the importer is the more specific
                        //  intent, so "you forgot the extension" is the better guess when one
                        //  exists. Only then is the name a module the reader meant.
                        const std::filesystem::path asPath(name);
                        const std::filesystem::path base =
                            asPath.is_absolute() ? asPath : dir / asPath;
                        std::string localFile;
                        for (const char* extension : kModuleExtensions) {
                            std::error_code ec;
                            if (std::filesystem::is_regular_file(base.string() + extension, ec)) {
                                localFile = name + extension;
                                break;
                            }
                        }
                        if (!localFile.empty()) {
                            //  `import "io"` does not try `io.ax`: a quoted module is a *path*,
                            //  and a path names a file. Measured: this is the case that reads as
                            //  "import does not work outside a stdlib directory", because the
                            //  next to it sits a file the reader can see.
                            diagnostics.help(range.begin,
                                             "a quoted import names a file; write import \"" +
                                                 localFile + "\" to include the extension");
                        } else if (moduleIsPresent(name, dir)) {
                            diagnostics.help(
                                range.begin,
                                "'" + name + "' is a module, not a file; write import (" + name +
                                    ") without quotes to search the library directories");
                        }
                    } else if (isOfficialExtraModule(name)) {
                        // The module is part of this release but not on disk.
                        // Deleting an extra module is a supported thing to do, so
                        // this is not a mistake in the program -- saying "cannot
                        // find" and listing eight paths would send the reader
                        // looking for a typo that is not there.
                        diagnostics.error(range, "module '" + name + "' is not installed");
                        diagnostics.help(range.begin,
                                         "'" + name +
                                             "' is an official extra module; reinstall it, or "
                                             "write " +
                                             name + ".ax in an 'extralib' directory");
                    } else if (const std::string near = nearestOfficialExtraModule(name);
                               !near.empty()) {
                        // Almost certainly a typo. Both halves are useful: the
                        // correction, and the fact that it is not installed, so
                        // the next message is not a surprise.
                        diagnostics.error(range, "cannot find module '" + name + "'");
                        // Only mention installation when it is actually missing.
                        // The typo may well be in a name that is installed, and
                        // telling the reader to reinstall it would be a lie.
                        diagnostics.help(range.begin,
                                         "did you mean '" + near + "'?" +
                                             (moduleIsPresent(near, dir)
                                                  ? std::string()
                                                  : " (an official extra module, not installed)"));
                    } else {
                        std::string searched;
                        for (const std::filesystem::path& candidate :
                             moduleCandidates(name, moduleSearchDirs(dir))) {
                            if (!searched.empty()) {
                                searched += ", ";
                            }
                            searched += candidate.generic_string();
                        }
                        diagnostics.error(range,
                                          "cannot find module '" + name + "' (looked for " +
                                              searched +
                                              "; set ACVM_STDLIB to add a library directory)");
                    }
                    ok = false;
                    continue;
                }

                const std::string key = canonicalPath(resolved);

                // Cycle: the file is already being loaded further up the stack.
                const auto state = graph.state.find(key);
                if (state != graph.state.end() && state->second == 1) {
                    const auto first = std::find(graph.stack.begin(), graph.stack.end(), key);
                    std::string chain;
                    for (auto it = first; it != graph.stack.end(); ++it) {
                        chain += std::filesystem::path(*it).filename().generic_string();
                        chain += " -> ";
                    }
                    chain += std::filesystem::path(key).filename().generic_string();
                    diagnostics.error(range, "circular import: " + chain);
                    ok = false;
                    continue;
                }
                if (state != graph.state.end() && state->second == 2) {
                    continue;   // already loaded by another route
                }

                std::string readError;
                const FileID file = sources.loadFile(key, readError);
                if (file == kInvalidFileID) {
                    diagnostics.error(range, readError);
                    ok = false;
                    continue;
                }

                const unsigned errorsBefore = diagnostics.errorCount();
                Lexer lexer(sources, file, diagnostics);
                Parser parser(lexer.tokenize(), diagnostics);
                std::unique_ptr<Unit> imported = parser.parseUnit();
                if (diagnostics.errorCount() != errorsBefore) {
                    ok = false;
                    continue;
                }
                if (!checkModuleIdentity(*imported, key, diagnostics)) {
                    ok = false;
                    continue;
                }

                // A module may define `main`; the flat-scope rule of spec Q43
                // lets the importing file's own definition override it.

                // The same rule as for the root file: an `.axd` that does not
                // declare a library is a mistake, and silently compiling it as
                // ordinary Axiom would hide it behind "no entry point" later.
                if (hasDeclarationExtension(key) && !imported->isExternalLibrary()) {
                    diagnostics.error(
                        range, "'" + std::filesystem::path(key).filename().generic_string() +
                                   "' has the .axd extension but does not declare a library; "
                                   "add 'library \"name\";' at the top, or rename it to .ax");
                    ok = false;
                    continue;
                }

                graph.state[key] = 1;
                graph.stack.push_back(key);
                if (!visit(*imported, resolved)) {
                    ok = false;
                }
                graph.stack.pop_back();
                graph.state[key] = 2;

                // Read what is needed before the unit is moved into the order:
                // after `std::move(imported)` the pointer is null.
                const bool declaresLibrary = imported->isExternalLibrary();
                const std::string declaredLibraryName = imported->libraryName;
                graph.order.push_back(std::move(imported));

                // A declaration file for a shared library may be accompanied by
                // an Axiom implementation of the same module name: stdlib.axd
                // declares `library "stdlib"`, and stdlib.ax then supplies a
                // portable fallback. It is compiled in and shipped inside the
                // .acvm, so the program still runs where the .dll is missing
                // (docs/PLUGIN.md). Sema keeps both: the forward declaration
                // carries the symbol, the definition supplies the body.
                if (declaresLibrary) {
                    const std::filesystem::path fallbackPath =
                        findLibraryFallback(declaredLibraryName, resolved);
                    const std::string fallbackKey =
                        fallbackPath.empty() ? std::string() : canonicalPath(fallbackPath);
                    const bool alreadyLoaded =
                        !fallbackKey.empty() && graph.state.find(fallbackKey) != graph.state.end();
                    if (!fallbackPath.empty() && !alreadyLoaded) {
                        std::string fallbackError;
                        const FileID fallbackFile = sources.loadFile(fallbackKey, fallbackError);
                        if (fallbackFile == kInvalidFileID) {
                            diagnostics.error(range, fallbackError);
                            ok = false;
                        } else {
                            const unsigned before = diagnostics.errorCount();
                            Lexer fallbackLexer(sources, fallbackFile, diagnostics);
                            Parser fallbackParser(fallbackLexer.tokenize(), diagnostics);
                            std::unique_ptr<Unit> fallback = fallbackParser.parseUnit();
                            if (diagnostics.errorCount() != before) {
                                ok = false;
                            } else if (fallback->isExternalLibrary()) {
                                diagnostics.error(
                                    range, "'" + fallbackKey + "' is the Axiom fallback for library '" +
                                               declaredLibraryName +
                                               "', so it must not declare a library of its own");
                                ok = false;
                            } else {
                                graph.state[fallbackKey] = 1;
                                graph.stack.push_back(fallbackKey);
                                if (!visit(*fallback, fallbackKey)) {
                                    ok = false;
                                }
                                graph.stack.pop_back();
                                graph.state[fallbackKey] = 2;
                                graph.order.push_back(std::move(fallback));
                            }
                        }
                    }
                }
            }
        }
        return ok;
    };

    if (!visit(root, rootPath)) {
        return false;
    }

    // The root file can itself be a library declaration file, in which case its
    // own declarations are external too -- tag them on the same path as the
    // imported ones, so the origin is recorded exactly once.
    if (root.isExternalLibrary()) {
        for (StmtPtr& decl : root.decls) {
            if (decl) {
                decl->externalLibrary = root.libraryName;
            }
        }
    }

    // Dependencies first, then the root file's own declarations. A file that
    // declared `library "x";` contributes symbols implemented in that shared
    // library, so every declaration it exports is tagged here: after the splice
    // there is nothing left to say which file it came from.
    std::vector<StmtPtr> merged;
    for (std::unique_ptr<Unit>& unit : graph.order) {
        for (StmtPtr& decl : unit->decls) {
            if (unit->isExternalLibrary() && decl) {
                decl->externalLibrary = unit->libraryName;
            }
            merged.push_back(std::move(decl));
        }
    }
    for (StmtPtr& decl : root.decls) {
        merged.push_back(std::move(decl));
    }
    root.decls = std::move(merged);
    return true;
}

Driver::Driver(std::ostream& out, std::ostream& err) : m_out(out), m_err(err) {}

bool Driver::compile(const std::string& path, Module& module, const DriverOptions& options) {
    SourceManager sources;
    DiagnosticEngine diagnostics(sources, m_err);

    std::string readError;
    const FileID file = sources.loadFile(path, readError);
    if (file == kInvalidFileID) {
        diagnostics.error(SourceLocation{}, readError);
        return false;
    }

    Lexer lexer(sources, file, diagnostics);
    std::vector<Token> tokens = lexer.tokenize();

    if (options.dumpTokens) {
        for (const Token& token : tokens) {
            const SourceManager::LineColumn lc = sources.lineColumn(token.range.begin);
            m_out << lc.line << ':' << lc.column << "  " << tokenKindSpelling(token.kind);
            if (!token.text.empty()) {
                m_out << "  '" << token.text << "'";
            }
            m_out << '\n';
        }
        m_out << '\n';
    }

    if (diagnostics.hasErrors()) {
        return false;
    }

    Parser parser(std::move(tokens), diagnostics);
    std::unique_ptr<Unit> unit = parser.parseUnit();
    if (unit != nullptr) {
        checkModuleIdentity(*unit, path, diagnostics);
    }

    if (options.dumpAst) {
        dumpAst(*unit, m_out);
        m_out << '\n';
    }

    if (diagnostics.hasErrors()) {
        return false;
    }

    if (!expandImports(*unit, path, sources, diagnostics)) {
        return false;
    }
    if (diagnostics.hasErrors()) {
        return false;
    }

    // A `.axd` file without `library "x";` is almost always a mistake: the
    // declarations are then compiled as ordinary Axiom, so the run fails later
    // with "no entry point" or a trap stub instead of saying what is missing.
    if (hasDeclarationExtension(path) && !unit->isExternalLibrary() && !diagnostics.hasErrors()) {
        diagnostics.error(SourceRange{},
                          "'" + std::filesystem::path(path).filename().generic_string() +
                              "' has the .axd extension but does not declare a library; add "
                              "'library \"name\";' at the top, or rename it to .ax");
        return false;
    }

    TypeContext types;
    Sema sema(diagnostics, types);
    sema.setRootFile(file);
    sema.setExternalLibrary(unit->isExternalLibrary(), unit->libraryName);
    if (!sema.check(*unit)) {
        return false;
    }

    IRGen generator(diagnostics, sema);
    // O4 deletes safety checks, and `assert` is one of them: it exists to stop a
    // program that has already gone wrong. Disabling it at this level is the
    // compile-time equivalent of the deletion the optimizer does to safe points,
    // and it is why O4 does not promise the same execution flow.
    generator.setAssertionsEnabled(options.assertions &&
                                  !optLevelMayChangeFlow(options.optimize));
    // Line tables: the debugger needs them, the optimizer moves them, and a
    // module built without a source manager simply records "unknown" positions.
    generator.setSourceManager(&sources);
    if (!generator.generate(*unit, module)) {
        return false;
    }

    // Global data lives in [kGlobalBase, kStringBase) and the string literal
    // table starts at kStringBase. Nothing between them bounds the globals, so a
    // large global array used to run straight into the literal descriptors and
    // overwrite them: a program with `global string g[20000]` and 16000 writes
    // printed 4 GB of NUL bytes instead of its output, with no diagnostic
    // anywhere. Refuse it here rather than let the VM corrupt itself.
    constexpr std::uint64_t kGlobalCapacity = VM::kStringBase - VM::kGlobalBase;
    if (module.globalDataSize > kGlobalCapacity) {
        diagnostics.error(SourceRange{},
                          "global data needs " + std::to_string(module.globalDataSize) +
                              " bytes but only " + std::to_string(kGlobalCapacity) +
                              " are available before the string literal table; move large "
                              "arrays into a function's local scope or allocate them with "
                              "'alloc'");
        return false;
    }

    // Optimization runs after IRGen and before anything reads the module, so
    // --ir shows the code the VM will actually execute.
    const OptimizeStats optimized = optimizeModule(module, options.optimize);
    if (options.stats && options.optimize != OptLevel::O0) {
        printOptimizeStats(optimized, options.optimize, m_err);
    }

    if (options.dumpIr) {
        dumpModule(module, m_out);
        m_out << '\n';
    }

    return true;
}

/// Where `library "x"` looks for x.dll / libx.so.
///
/// The module's own directory comes first so a program can ship a private copy of a
/// library; then the directory holding `acvm` itself, which is where an installed
/// toolchain keeps the shared half of the standard library; then the build tree
/// default. The executable's directory has to be listed explicitly rather than left
/// to the loader: Windows searches the application directory, Linux does not, and a
/// relocated toolchain must behave the same on both.
std::vector<std::string> librarySearchDirs(const std::string& sourcePath) {
    std::vector<std::string> dirs;
    dirs.push_back(std::filesystem::path(sourcePath).parent_path().generic_string());
    const std::filesystem::path exeDir = executableDir();
    if (!exeDir.empty()) {
        dirs.push_back(exeDir.generic_string());
    }
#ifdef ACVM_LIB_DIR
    dirs.push_back(ACVM_LIB_DIR);
#endif
    return dirs;
}

//===----------------------------------------------------------------------===//
// Debugger attachment
//===----------------------------------------------------------------------===//

/// The debugger's own ABI, mirroring `stdlib/adb.c`.
///
/// Declared here rather than in a shared header because the direction of the
/// dependency matters: the VM must not know that `adb` exists, and `adb` must not
/// include the VM's C++ headers. The driver is the only place that needs both, so
/// it is the only place that names both.
namespace {

using AdbInstallFn = std::int64_t (*)(void* infoTable, void* user, void* in, void* out,
                                      std::int32_t scripting);
using AdbHooksFn = std::int64_t (*)(void* hookTable);
using AdbBreakFn = std::int64_t (*)(const char* spec);

struct AdbBindings {
    void* handle = nullptr;
    AdbInstallFn install = nullptr;
    AdbHooksFn hooks = nullptr;
    AdbBreakFn addBreak = nullptr;
};

/// Loads `adb` from the same places the VM looks for a module library.
///
/// The directories are searched explicitly rather than left to the loader, for the reason
/// `librarySearchDirs` gives: Windows searches the application directory and the POSIX
/// loaders do not, so a relocated toolchain has to behave the same on all three.
AdbBindings loadAdb(std::string& error) {
    AdbBindings bindings;
    std::vector<std::string> candidates;

    // The names come from the one function that knows them. Writing them out here is how
    // this broke: the list held `adb.dll` for the lib directory on every platform, and
    // `libadb.so`, which the build never produces.
    const std::vector<std::string> names = libraryFileNames("adb");
    std::vector<std::string> dirs;
    const std::filesystem::path exeDir = executableDir();
    if (!exeDir.empty()) {
        dirs.push_back(exeDir.generic_string());
    }
#ifdef ACVM_LIB_DIR
    dirs.push_back(ACVM_LIB_DIR);
#endif
    for (const std::string& dir : dirs) {
        for (const std::string& name : names) {
            candidates.push_back(dir + "/" + name);
        }
    }
    // Last, the bare names: the loader's own search path, which is where an adb installed
    // system-wide will be.
    for (const std::string& name : names) {
        candidates.push_back(name);
    }

    for (const std::string& path : candidates) {
        void* handle = vmOpenLibrary(path);
        if (handle == nullptr) {
            continue;
        }
        bindings.handle = handle;
        bindings.install = reinterpret_cast<AdbInstallFn>(vmLookupSymbol(handle, "adbInstall"));
        bindings.hooks = reinterpret_cast<AdbHooksFn>(vmLookupSymbol(handle, "adbHooks"));
        bindings.addBreak = reinterpret_cast<AdbBreakFn>(vmLookupSymbol(handle, "adbBreak"));
        if (bindings.install != nullptr && bindings.hooks != nullptr) {
            return bindings;
        }
        vmCloseLibrary(handle);
        bindings = AdbBindings{};
    }
    error = "cannot load 'adb' (build adb.dll next to the standard library, or drop --adb)";
    return bindings;
}

/// A connected debugger pipe: two streams over one duplex endpoint, because a
/// C stdio update stream cannot switch between reading and writing on a pipe
/// without a seek.
struct AdbPipe {
    FILE* in = nullptr;
    FILE* out = nullptr;
};

/// Creates the debugger endpoint named by `--adb-listen` and blocks until a
/// client (an `acvm dap` attach) connects. The program starts only after that,
/// stopped at its entry point with the prompt already on the wire.
bool openAdbPipeServer(const std::string& name, std::ostream& log, AdbPipe& pipe,
                       std::string& error) {
#ifdef _WIN32
    std::string pipeName = name;
    if (pipeName.rfind("\\\\.\\pipe\\", 0) != 0) {
        pipeName = "\\\\.\\pipe\\" + pipeName;
    }
    HANDLE server = ::CreateNamedPipeA(
        pipeName.c_str(), PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, nullptr);
    if (server == INVALID_HANDLE_VALUE) {
        error = "cannot create pipe '" + pipeName + "' (error " +
                std::to_string(::GetLastError()) + ")";
        return false;
    }
    log << "adb: waiting for a debugger on " << pipeName << "\n";
    log.flush();
    if (!::ConnectNamedPipe(server, nullptr) && ::GetLastError() != ERROR_PIPE_CONNECTED) {
        error = "cannot accept a debugger on '" + pipeName + "' (error " +
                std::to_string(::GetLastError()) + ")";
        ::CloseHandle(server);
        return false;
    }
    HANDLE readHandle = nullptr;
    HANDLE writeHandle = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), server, ::GetCurrentProcess(), &readHandle, 0,
                           FALSE, DUPLICATE_SAME_ACCESS) ||
        !::DuplicateHandle(::GetCurrentProcess(), server, ::GetCurrentProcess(), &writeHandle, 0,
                           FALSE, DUPLICATE_SAME_ACCESS)) {
        error = "cannot duplicate the debugger pipe handle";
        ::CloseHandle(server);
        if (readHandle != nullptr) {
            ::CloseHandle(readHandle);
        }
        if (writeHandle != nullptr) {
            ::CloseHandle(writeHandle);
        }
        return false;
    }
    ::CloseHandle(server);
    const int readFd =
        _open_osfhandle(reinterpret_cast<std::intptr_t>(readHandle), _O_RDONLY | _O_BINARY);
    const int writeFd =
        _open_osfhandle(reinterpret_cast<std::intptr_t>(writeHandle), _O_WRONLY | _O_BINARY);
    if (readFd < 0 || writeFd < 0) {
        error = "cannot wrap the debugger pipe as a stream";
        return false;
    }
    pipe.in = _fdopen(readFd, "rb");
    pipe.out = _fdopen(writeFd, "wb");
    if (pipe.in == nullptr || pipe.out == nullptr) {
        error = "cannot open the debugger pipe streams";
        return false;
    }
    return true;
#else
    std::string path = name;
    if (path.empty() || (path[0] != '/' && path[0] != '.')) {
        path = "/tmp/" + name + ".sock";
    }
    ::unlink(path.c_str());
    const int server = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (server < 0) {
        error = "cannot create the debugger socket";
        return false;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) {
        error = "the debugger socket path is too long";
        ::close(server);
        return false;
    }
    std::snprintf(address.sun_path, sizeof(address.sun_path), "%s", path.c_str());
    if (::bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(server, 1) != 0) {
        error = "cannot listen on the debugger socket '" + path + "'";
        ::close(server);
        return false;
    }
    log << "adb: waiting for a debugger on " << path << "\n";
    log.flush();
    const int client = ::accept(server, nullptr, nullptr);
    ::close(server);
    if (client < 0) {
        error = "cannot accept a debugger on '" + path + "'";
        return false;
    }
    const int writeFd = ::dup(client);
    if (writeFd < 0) {
        error = "cannot duplicate the debugger socket";
        ::close(client);
        return false;
    }
    pipe.in = ::fdopen(client, "rb");
    pipe.out = ::fdopen(writeFd, "wb");
    if (pipe.in == nullptr || pipe.out == nullptr) {
        error = "cannot open the debugger socket streams";
        return false;
    }
    return true;
#endif
}

} // namespace

bool Driver::attachDebugger(VM& vm, const DriverOptions& options, std::string& error) {
    AdbBindings bindings = loadAdb(error);
    if (bindings.handle == nullptr) {
        return false;
    }

    // The debugger reads its commands from a file when one was given, so a test
    // can assert on the transcript. A pipe waits for an attaching debugger;
    // interactive use keeps stdin/stdout.
    void* input = stdin;
    void* output = stdout;
    FILE* script = nullptr;
    AdbPipe pipe;
    if (!options.adbListen.empty()) {
        if (!openAdbPipeServer(options.adbListen, m_err, pipe, error)) {
            return false;
        }
        input = pipe.in;
        output = pipe.out;
    } else if (!options.adbScript.empty()) {
        script = std::fopen(options.adbScript.c_str(), "r");
        if (script == nullptr) {
            error = "cannot open the debugger script '" + options.adbScript + "'";
            return false;
        }
        input = script;
    }

    // The info table has to exist before the debugger starts: `adbBreak` resolves
    // function names through it, which is what turns a typo into an immediate
    // message instead of a breakpoint that never fires.
    const DebugInfo& info = vm.debugInfo();
    bindings.install(const_cast<DebugInfo*>(&info), nullptr, input, output,
                     script != nullptr ? 1 : 0);

    for (const std::string& spec : options.adbBreaks) {
        if (bindings.addBreak(spec.c_str()) != 0) {
            error = "adb: cannot set a breakpoint at '" + spec + "'";
            return false;
        }
    }

    DebugHooks hooks;
    bindings.hooks(&hooks);
    vm.setDebugHooks(&hooks);
    return true;
}

int Driver::runSource(const std::string& path, const DriverOptions& options) {
    m_stats = options.stats;
    m_statsDetail = options.statsDetail;
    m_statsJit = options.statsJit;
    m_jitFingerprint = options.jitFingerprint;
    Module module;
    if (!compile(path, module, options)) {
        return 1;
    }

    VM vm(m_out, m_err);
    vm.setAssertionsEnabled(options.assertions);
    vm.setProgramArgs(m_programArgs);
    vm.setProfile(options.stats);
    // A breakpoint inside compiled code cannot stop anything: the lowering emits whole
    // functions and has no mapping back to instruction addresses. Debugging is not the
    // moment to be fast, so asking for both turns the JIT off and says so, rather than
    // letting the debugger silently miss breakpoints in the very function being debugged.
    if (options.jitLevel > 0 && options.adb) {
        m_err << "note: --jit is off while --adb is attached (compiled code has no "
                  "breakpoints)\n";
    }
    vm.setJitMode(options.jitLevel > 0 && !options.adb ? JitMode::On : JitMode::Off);
    vm.setJitLevel(options.jitLevel);
    if (options.maxCallDepth > 0) {
        //  Clamped by the setter, and reported loudly when the ask is above what the frame
        //  array can hold -- silently running at a third of the requested depth is the kind
        //  of thing that gets diagnosed as a bug in the program.
        vm.setMaxCallDepth(options.maxCallDepth);
        if (vm.maxCallDepth() != options.maxCallDepth) {
            m_err << "note: --max-depth " << options.maxCallDepth << " is above the limit of "
                  << VM::kMaxCallDepth << " frames; using " << vm.maxCallDepth() << '\n';
        }
    }
    if (options.maxMemoryBytes > 0) {
        //  Reported when the ask is above what the page store can address, for the same reason
        //  `--max-depth` is: silently running with a different budget than the one asked for
        //  turns a typo into a mystery. No note when the ask is merely *lower* than the default
        //  -- that is the whole point of the option, and a note on every run would be noise.
        vm.setMemoryLimit(options.maxMemoryBytes);
        if (vm.maxMemoryBytes() != options.maxMemoryBytes) {
            m_err << "note: -mxm " << options.maxMemoryBytes
                  << " is above what the page table can address (" << VM::kDefaultMemoryBytes
                  << " default, " << vm.maxMemoryBytes() << " in use)\n";
        }
    }
    vm.setLibrarySearchPath(librarySearchDirs(path));
    if (options.jitFingerprint) {
        if (vm.jitMode() != JitMode::On) {
            m_err << "note: --jit-fingerprint has no effect without --jit\n";
        } else {
            //  Compile only: the fingerprint describes generated code, not what the program
            //  does, and running it would add time and side effects to a pure codegen check.
            (void)vm.precompile(module);
            reportJitFingerprints(vm, module);
            return 0;
        }
    }
    std::string error;
    if (options.adb) {
        if (!attachDebugger(vm, options, error)) {
            m_err << "error: " << error << '\n';
            return 1;
        }
    }
    vm.setJitReport(options.statsJit, module);
    applyPrecompile(vm, module, options);
    const bool ok = vm.run(module, error);
    if (options.stats) {
        reportStats(vm, module);
    }
    if (!ok) {
        m_err << "runtime error: " << error << '\n';
        return 1;
    }
    return 0;
}

void Driver::applyPrecompile(VM& vm, const Module& module, const DriverOptions& options) {
    if (!options.jitPrecompile) {
        return;
    }
    if (vm.jitMode() != JitMode::On) {
        //  Said out loud rather than ignored: a flag that silently does nothing is how a
        //  measurement ends up attributing a difference to the wrong thing.
        m_err << "note: --jit-precompile has no effect without --jit\n";
        return;
    }
    const JitCache::PrecompileReport report = vm.precompile(module);
    m_precompiled = report.compiled;
    //  Always printed, not gated on --stats. The whole point of the flag is to choose where
    //  the cost lands, so the cost is the output.
    m_err << "jit: precompiled " << report.compiled << " of " << report.considered
          << " function(s) in " << std::fixed << std::setprecision(2) << report.milliseconds
          << " ms";
    if (report.refused > 0) {
        m_err << ", " << report.refused << " refused";
    }
    m_err << '\n';
    m_err.unsetf(std::ios::fixed);
    if (report.indirect) {
        //  Not a warning about the pass being wrong -- it is right about the graph it can
        //  see. It is about what the flag promises: a `CALL_INDIRECT` means the walk could not
        //  name every callee, so a function that runs may be built on first call after all.
        m_err << "note: the program calls through function values, so precompilation could "
                 "not reach every function that may run; those still compile at first call\n";
    }
}

void Driver::reportJitFingerprints(const VM& vm, const Module& module) {
    for (const JitCache::Fingerprint& row : vm.jitFingerprints(module)) {
        if (row.refused) {
            m_err << "jit-fingerprint " << row.functionIndex << ' ' << row.name << " refused\n";
            continue;
        }
        char hex[17] = {};
        std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(row.hash));
        m_err << "jit-fingerprint " << row.functionIndex << ' ' << row.name << " compiled "
              << row.codeSize << ' ' << hex << '\n';
    }
}

void Driver::reportStats(const VM& vm, const Module& module) {
    std::uint64_t codeBytes = 0;
    for (const Function& function : module.functions) {
        codeBytes += function.code.size() * sizeof(Instruction);
    }
    m_err << "stats: " << vm.instructionCount() << " instructions, " << module.functions.size()
          << " function(s), " << codeBytes << " bytes of code\n";

    if (vm.jitMode() == JitMode::On) {
        m_err << "jit: " << vm.jitCompiledCount() << " compiled, " << vm.jitRefusedCount()
              << " refused";
        if (m_precompiled > 0) {
            //  The point of the split: a precompile pass that missed a reachable function
            //  shows up here as run-time compilation, which is exactly the stall the flag
            //  was supposed to move. Zero is the pass having done its job.
            m_err << " (" << m_precompiled << " before the run, "
                  << (vm.jitCompiledCount() - m_precompiled) << " during)";
        }
        if (!vm.jitRefusal().empty()) {
            m_err << " (first refusal: " << vm.jitRefusal() << ')';
        }
        m_err << '\n';
    }

    if (m_statsJit && vm.jitMode() == JitMode::On) {
        const auto& reports = vm.jitReports();
        if (!reports.empty()) {
            m_err << "\njit per function (instructions lowered / body, hand-off, entries):\n";
            struct Row {
                const JitCache::FunctionReport* report;
            };
            std::vector<const JitCache::FunctionReport*> rows;
            rows.reserve(reports.size());
            for (const auto& report : reports) {
                rows.push_back(&report);
            }
            std::sort(rows.begin(), rows.end(),
                      [](const JitCache::FunctionReport* a,
                         const JitCache::FunctionReport* b) {
                          return a->calls > b->calls;
                      });
            for (const JitCache::FunctionReport* report : rows) {
                char lowered[32] = {};
                if (report->refused) {
                    std::snprintf(lowered, sizeof(lowered), "%s", "refused");
                } else if (report->bailIp == std::string::npos) {
                    std::snprintf(lowered, sizeof(lowered), "%zu/%zu", report->lowered,
                                  report->instructions);
                } else {
                    std::snprintf(lowered, sizeof(lowered), "%zu/%zu", report->lowered,
                                  report->instructions);
                }
                m_err << "  " << std::left << std::setw(28) << report->name << std::right
                      << std::setw(12) << lowered << "  bail ";
                if (report->bailIp == std::string::npos) {
                    m_err << "  -  ";
                } else {
                    m_err << std::setw(4) << report->bailIp << " ";
                }
                m_err << std::setw(12) << vm.jitEntryCount(report->functionIndex)
                      << " entries";
                if (report->refused && !report->reason.empty()) {
                    m_err << "   (" << report->reason << ')';
                }
                m_err << '\n';
            }
        }
    }

    if (m_statsDetail) {
        struct Entry {
            std::uint64_t count;
            unsigned op;
        };
        std::vector<Entry> entries;
        const std::uint64_t* histogram = vm.opcodeHistogram();
        for (unsigned i = 0; i < 64; ++i) {
            if (histogram[i] != 0) {
                entries.push_back(Entry{histogram[i], i});
            }
        }
        std::sort(entries.begin(), entries.end(),
                  [](const Entry& lhs, const Entry& rhs) { return lhs.count > rhs.count; });
        const std::uint64_t total = vm.instructionCount();
        for (const Entry& entry : entries) {
            const double share =
                total == 0 ? 0.0 : 100.0 * static_cast<double>(entry.count) / static_cast<double>(total);
            m_err << "  " << std::setw(13) << std::left
                  << opCodeName(static_cast<OpCode>(entry.op)) << std::right << std::setw(12)
                  << entry.count << "  " << std::fixed << std::setprecision(1) << std::setw(5)
                  << share << "%\n";
        }
        m_err.unsetf(std::ios::fixed);
    }
}

int Driver::buildSource(const std::string& path, const std::string& output,
                        const DriverOptions& options) {
    Module module;
    if (!compile(path, module, options)) {
        return 1;
    }

    std::string error;
    if (!saveModule(module, output, error)) {
        m_err << "error: " << error << '\n';
        return 1;
    }
    m_out << "wrote " << output << '\n';
    return 0;
}

int Driver::checkSource(const std::string& path, const DriverOptions& options) {
    Module module;
    if (!compile(path, module, options)) {
        return 1;
    }
    m_out << path << ": ok\n";
    return 0;
}

Analysis::Analysis() : m_diagnostics(m_sources, m_sink) {}
Analysis::~Analysis() = default;

std::unique_ptr<Analysis> Driver::analyze(const std::string& path, const std::string& text,
                                          const DriverOptions& options) {
    //  The front end of `compile` in the same order, and for the same reasons: stop at the
    //  first stage that produced errors, because a later stage fed a broken tree reports
    //  symptoms instead of causes. What differs is only that nothing is thrown away.
    auto analysis = std::make_unique<Analysis>();
    Analysis* raw = analysis.get();
    raw->m_diagnostics.setListener([raw](const DiagnosticRecord& record) {
        raw->m_records.push_back(record);
    });
    raw->m_rootFile = raw->m_sources.addFile(path, text);
    const FileID file = raw->m_rootFile;

    Lexer lexer(raw->m_sources, file, raw->m_diagnostics);
    std::vector<Token> tokens = lexer.tokenize();
    if (raw->m_diagnostics.hasErrors()) {
        return analysis;
    }

    Parser parser(std::move(tokens), raw->m_diagnostics);
    raw->m_unit = parser.parseUnit();
    if (raw->m_unit != nullptr) {
        checkModuleIdentity(*raw->m_unit, path, raw->m_diagnostics);
    }
    if (raw->m_unit == nullptr || raw->m_diagnostics.hasErrors()) {
        return analysis;
    }

    if (!expandImports(*raw->m_unit, path, raw->m_sources, raw->m_diagnostics)) {
        return analysis;
    }
    if (raw->m_diagnostics.hasErrors()) {
        return analysis;
    }

    if (hasDeclarationExtension(path) && !raw->m_unit->isExternalLibrary()) {
        raw->m_diagnostics.error(
            SourceRange{}, "'" + std::filesystem::path(path).filename().generic_string() +
                               "' has the .axd extension but does not declare a library; add "
                               "'library \"name\";' at the top, or rename it to .ax");
        return analysis;
    }

    raw->m_sema = std::make_unique<Sema>(raw->m_diagnostics, raw->m_types);
    Sema& sema = *raw->m_sema;
    sema.setRootFile(file);
    sema.setExternalLibrary(raw->m_unit->isExternalLibrary(), raw->m_unit->libraryName);
    sema.check(*raw->m_unit);
    (void)options;
    return analysis;
}

int Driver::dumpTokenStream(const std::string& path) {
    DriverOptions options;
    options.dumpTokens = true;
    Module module;
    return compile(path, module, options) ? 0 : 1;
}

int Driver::dumpSyntaxTree(const std::string& path) {
    DriverOptions options;
    options.dumpAst = true;
    Module module;
    return compile(path, module, options) ? 0 : 1;
}

int Driver::dumpBytecode(const std::string& path, const DriverOptions& given) {
    // The level matters here: `ir -O0` is how the optimizer's input is inspected
    // and `ir -O2` is its output. This used to build its own default options and
    // so ignored `-O` entirely.
    DriverOptions options = given;
    options.dumpIr = true;
    Module module;
    return compile(path, module, options) ? 0 : 1;
}

int Driver::runBytecode(const std::string& path, const DriverOptions& options) {
    m_stats = options.stats;
    m_statsDetail = options.statsDetail;
    m_statsJit = options.statsJit;
    Module module;
    std::string error;
    if (!loadModule(module, path, error)) {
        m_err << "error: " << error << '\n';
        return 1;
    }
    return runLoaded(module, path, options);
}

int Driver::runBytecodeFromMemory(const void* data, std::size_t size, const std::string& origin,
                                  const DriverOptions& options) {
    m_stats = options.stats;
    m_statsDetail = options.statsDetail;
    m_statsJit = options.statsJit;
    Module module;
    std::string error;
    if (!loadModuleFromMemory(module, data, size, origin, error)) {
        m_err << "error: " << error << '\n';
        return 1;
    }
    return runLoaded(module, origin, options);
}

int Driver::runLoaded(Module& module, const std::string& origin, const DriverOptions& options) {
    m_jitFingerprint = options.jitFingerprint;
    std::string error;
    VM vm(m_out, m_err);
    vm.setProgramArgs(m_programArgs);
    vm.setProfile(options.stats);
    if (options.jitLevel > 0 && options.adb) {
        m_err << "note: --jit is off while --adb is attached (compiled code has no "
                  "breakpoints)\n";
    }
    vm.setJitMode(options.jitLevel > 0 && !options.adb ? JitMode::On : JitMode::Off);
    vm.setJitLevel(options.jitLevel);
    if (options.maxCallDepth > 0) {
        //  Clamped by the setter, and reported loudly when the ask is above what the frame
        //  array can hold -- silently running at a third of the requested depth is the kind
        //  of thing that gets diagnosed as a bug in the program.
        vm.setMaxCallDepth(options.maxCallDepth);
        if (vm.maxCallDepth() != options.maxCallDepth) {
            m_err << "note: --max-depth " << options.maxCallDepth << " is above the limit of "
                  << VM::kMaxCallDepth << " frames; using " << vm.maxCallDepth() << '\n';
        }
    }
    vm.setLibrarySearchPath(librarySearchDirs(origin));
    if (options.jitFingerprint) {
        if (vm.jitMode() != JitMode::On) {
            m_err << "note: --jit-fingerprint has no effect without --jit\n";
        } else {
            (void)vm.precompile(module);
            reportJitFingerprints(vm, module);
            return 0;
        }
    }
    if (options.adb) {
        if (!attachDebugger(vm, options, error)) {
            m_err << "error: " << error << '\n';
            return 1;
        }
    }
    vm.setJitReport(options.statsJit, module);
    applyPrecompile(vm, module, options);
    const bool ok = vm.run(module, error);
    if (m_stats) {
        reportStats(vm, module);
    }
    if (!ok) {
        m_err << "runtime error: " << error << '\n';
        return 1;
    }
    return 0;
}

int Driver::disassembleBytecode(const std::string& path) {
    Module module;
    std::string error;
    if (!loadModule(module, path, error)) {
        m_err << "error: " << error << '\n';
        return 1;
    }
    dumpModule(module, m_out);
    return 0;
}

} // namespace acvm
