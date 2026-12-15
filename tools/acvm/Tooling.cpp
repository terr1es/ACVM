//===--- Tooling.cpp - commands that inspect a program rather than run it -===//
#include "Tooling.h"

#include "Json.h"

#include "acvm/Common/Value.h"
#include "acvm/Driver/Analysis.h"
#include "acvm/Driver/Driver.h"
#include "acvm/IR/Bytecode.h"
#include "acvm/IR/Disassembler.h"
#include "acvm/IR/Optimize.h"
#include "acvm/Sema/Sema.h"
#include "acvm/VM/Jit.h"
#include "acvm/VM/VM.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <sstream>

namespace fs = std::filesystem;

namespace acvm::tooling {
namespace {

/// Reads a whole file. Returns false when it cannot, which is the only failure a caller here
/// has to distinguish.
bool readFile(const fs::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

/// Runs `command` and captures stdout. Returns the exit code, or -1 if it could not start.
int capture(const std::string& command, std::string& output) {
#ifdef _WIN32
    FILE* pipe = _popen(command.c_str(), "rb");
#else
    FILE* pipe = popen(command.c_str(), "r");
#endif
    if (pipe == nullptr) {
        return -1;
    }
    char chunk[4096];
    while (std::fgets(chunk, sizeof(chunk), pipe) != nullptr) {
        output += chunk;
    }
#ifdef _WIN32
    const int status = _pclose(pipe);
#else
    const int status = pclose(pipe);
#endif
    return status;
}

/// Quotes a path for the shell, only when it has to.
///
/// `_popen` hands the whole command to `cmd /c`, which wraps it in another pair of quotes. A
/// command that already begins with one therefore arrives with two, cmd strips the wrong pair,
/// and the error names nothing useful. A path without spaces needs no quotes at all.
std::string quoted(const std::string& path) {
    if (path.find(' ') == std::string::npos && path.find('\t') == std::string::npos) {
        return path;
    }
    return "\"" + path + "\"";
}

std::string trimmed(const std::string& text) {
    const std::size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

bool endsWith(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool startsWith(const std::string& text, const std::string& prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

/// Strips a trailing `\r`, which is what every line of a `_popen` read carries on Windows.
std::string withoutCarriageReturn(std::string line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    return line;
}

/// Forward slashes in a path written to JSON.
///
/// Windows paths arrive with either separator -- as typed on the command line, or joined by
/// the import walker with `\` -- and a client comparing two paths for equality should not
/// have to normalise both spellings. Text output keeps what the compiler holds; this is for
/// the `file` fields of the JSON contracts.
std::string genericPath(std::string path) {
    for (char& c : path) {
        if (c == '\\') {
            c = '/';
        }
    }
    return path;
}

/// The file name part of a path, in either separator style.
std::string basenameOf(const std::string& path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

/// Where `library "x"` looks for x.dll / libx.so: the program's directory, the directory
/// holding `acvm`, then the build-tree default.
///
/// The same three places `Driver::runSource` searches. Duplicated because the driver's list
/// is private and `bench` builds its own VM; the rule is short enough that the two copies are
/// verifiable by reading both.
std::vector<std::string> librarySearchDirs(const std::string& sourcePath) {
    std::vector<std::string> dirs;
    dirs.push_back(fs::path(sourcePath).parent_path().generic_string());
    const std::string self = vmExecutablePath();
    if (!self.empty()) {
        dirs.push_back(fs::path(self).parent_path().generic_string());
    }
#ifdef ACVM_LIB_DIR
    dirs.push_back(ACVM_LIB_DIR);
#endif
    return dirs;
}

/// A size_t as a JSON integer.
Json jsonCount(std::size_t value) {
    return Json::integer(static_cast<long long>(value));
}

/// The signature of a resolved function in the spelling the source uses. The same shape the
/// language server's hover prints -- both readers answer "what does this function take", and
/// two spellings of one signature would be a second contract to keep in step.
std::string signatureText(const FuncInfo& function) {
    std::string out = "function ";
    if (function.kind == FuncKind::Private) {
        out += "private ";
    } else if (function.kind == FuncKind::Global) {
        out += "global ";
    } else if (function.kind == FuncKind::Event) {
        out += "event ";
    } else if (function.kind == FuncKind::Process) {
        out += "process ";
    }
    out += function.name;
    out += "(";
    for (std::size_t i = 0; i < function.params.size(); ++i) {
        if (i != 0) {
            out += ", ";
        }
        if (function.hasReceiver && i == 0) {
            if (function.receiverByPointer) {
                if (i < function.paramIsConst.size() && function.paramIsConst[i]) {
                    out += "const ";
                }
                out += "ptr self";
            } else {
                out += "self";
            }
            continue;
        }
        if (i < function.paramIsConst.size() && function.paramIsConst[i]) {
            out += "const ";
        }
        out += function.params[i] != nullptr ? function.params[i]->describe() : "?";
        if (i < function.paramNames.size() && !function.paramNames[i].empty()) {
            out += " ";
            out += function.paramNames[i];
        }
    }
    out += ")";
    out += ": ";
    out += function.ret != nullptr ? function.ret->describe() : "void";
    return out;
}

/// One entry of a function's constant pool, formatted the way the disassembler prints it.
std::string constantText(const Function& function, std::size_t index) {
    if (index >= function.constants.size()) {
        return "<bad constant>";
    }
    const Value& value = function.constants[index];
    if (value.tag() == Value::Tag::Float) {
        return formatFloat(value.asFloat());
    }
    return formatInt128(value.asInt());
}

/// The operands of one instruction, exactly as `formatInstruction` renders them.
///
/// `formatInstruction` prints the padded mnemonic first; taking the tail instead of writing a
/// second formatter keeps the JSON and the listing from disagreeing about any operand.
std::string instructionOperands(const Module& module, const Function& function, std::size_t index) {
    std::ostringstream text;
    formatInstruction(module, function, index, text);
    std::string full = text.str();
    while (!full.empty() && full.back() == ' ') {
        full.pop_back();
    }
    const std::string_view mnemonic = opCodeName(function.code[index].op);
    std::size_t start = 0;
    if (full.compare(0, mnemonic.size(), mnemonic) == 0) {
        start = mnemonic.size();
    }
    while (start < full.size() && full[start] == ' ') {
        ++start;
    }
    return full.substr(start);
}

/// Sets `file` and `line` on a call-site object. An unknown position is `null` and `0`
/// rather than omitted, so a consumer reads the same keys for every site.
void setCallSource(Json& object, const Module& module, int file, std::uint32_t line) {
    if (file >= 0 && static_cast<std::size_t>(file) < module.sourceFiles.size() && line != 0) {
        object.set("file",
                   Json::string(genericPath(module.sourceFiles[static_cast<std::size_t>(file)])));
        object.set("line", jsonCount(line));
    } else {
        object.set("file", Json::null());
        object.set("line", Json::integer(0));
    }
}

} // namespace

//===--- size -------------------------------------------------------------===//

int size(const std::string& path, bool json, std::ostream& out, std::ostream& err) {
    Driver driver(out, err);
    Module module;
    if (!driver.compile(path, module, DriverOptions{})) {
        return 1;
    }

    struct Row {
        std::size_t index = 0;
        std::string name;
        std::size_t instructions = 0;
        std::size_t bytes = 0;
        std::size_t constants = 0;
        std::size_t frame = 0;
        bool synthetic = false;
    };
    std::vector<Row> rows;
    std::size_t totalBytes = 0;
    std::size_t totalInstructions = 0;
    for (std::size_t i = 0; i < module.functions.size(); ++i) {
        const Function& function = module.functions[i];
        Row row;
        row.index = i;
        row.name = function.name.empty() ? "<anonymous>" : function.name;
        row.instructions = function.code.size();
        row.bytes = function.code.size() * sizeof(Instruction);
        row.constants = function.constants.size();
        row.frame = function.frameSize;
        row.synthetic = function.isSynthetic;
        totalBytes += row.bytes;
        totalInstructions += row.instructions;
        rows.push_back(std::move(row));
    }
    std::sort(rows.begin(), rows.end(),
              [](const Row& a, const Row& b) { return a.bytes > b.bytes; });

    if (json) {
        Json root = Json::object();
        root.set("file", Json::string(genericPath(path)));
        // The table is produced at the driver's default level; saying which level keeps the
        // numbers comparable with an `ir --json` dump that names its own.
        root.set("optimize", Json::string(optLevelName(DriverOptions{}.optimize)));
        root.set("instructionSize", jsonCount(sizeof(Instruction)));
        root.set("totalBytes", jsonCount(totalBytes));
        root.set("totalInstructions", jsonCount(totalInstructions));
        if (rows.empty()) {
            root.set("largest", Json::null());
        } else {
            Json largest = Json::object();
            largest.set("name", Json::string(rows.front().name));
            largest.set("bytes", jsonCount(rows.front().bytes));
            largest.set("share", Json::number(totalBytes == 0 ? 0.0
                                                               : static_cast<double>(rows.front().bytes) /
                                                                     static_cast<double>(totalBytes)));
            root.set("largest", largest);
        }
        Json functions = Json::array();
        for (const Row& row : rows) {
            Json entry = Json::object();
            entry.set("index", jsonCount(row.index));
            entry.set("name", Json::string(row.name));
            entry.set("bytes", jsonCount(row.bytes));
            entry.set("share", Json::number(totalBytes == 0
                                                ? 0.0
                                                : static_cast<double>(row.bytes) /
                                                      static_cast<double>(totalBytes)));
            entry.set("instructions", jsonCount(row.instructions));
            entry.set("constants", jsonCount(row.constants));
            entry.set("frame", jsonCount(row.frame));
            entry.set("synthetic", Json::boolean(row.synthetic));
            functions.push(entry);
        }
        root.set("functions", functions);
        out << root.dump() << '\n';
        return 0;
    }

    // The widest name decides the column, capped so one long name cannot push the numbers off
    // the screen.
    std::size_t nameWidth = 8;
    for (const Row& row : rows) {
        nameWidth = std::max(nameWidth, std::min<std::size_t>(row.name.size(), 40));
    }

    out << "module: " << module.functions.size() << " function(s), " << module.globals.size()
        << " global(s), " << module.strings.size() << " string(s), " << module.memTypes.size()
        << " memory type(s)\n";
    if (!rows.empty()) {
        out << '\n';
        out << "bytes   share  instr   consts  frame   function\n";
        for (const Row& row : rows) {
            const double share = totalBytes == 0 ? 0.0
                                                 : 100.0 * static_cast<double>(row.bytes) /
                                                       static_cast<double>(totalBytes);
            char line[256];
            std::snprintf(line, sizeof(line), "%6zu  %5.1f%%  %6zu  %6zu  %6zu  ",
                          row.bytes, share, row.instructions, row.constants, row.frame);
            out << line;
            out << row.name.substr(0, nameWidth);
            if (row.name.size() > nameWidth) {
                out << "...";
            }
            out << '\n';
        }
    }
    out << '\n';
    out << "total: " << totalBytes << " bytes of bytecode, " << totalInstructions
        << " instructions (" << sizeof(Instruction) << " bytes each)\n";

    // Sorted by size, so the line above the total is the one to look at first. Saying so
    // saves the reader from guessing whether the order is alphabetical.
    if (rows.size() > 1) {
        const double share = 100.0 * static_cast<double>(rows.front().bytes) /
                             static_cast<double>(totalBytes == 0 ? 1 : totalBytes);
        char line[128];
        std::snprintf(line, sizeof(line), "%.1f%%", share);
        out << "largest: " << rows.front().name << " (" << rows.front().bytes << " bytes, " << line
            << ")\n";
    }
    return 0;
}

//===--- calls ------------------------------------------------------------===//

namespace {

struct CallSite {
    int callee = -1;          // index into Module::functions, -1 for an indirect call or bad target
    int file = -1;            // index into Module::sourceFiles, -1 when unknown
    std::uint32_t line = 0;
    bool tail = false;
    bool indirect = false;
};

struct CallNode {
    std::string name;
    std::string kind;         // "function", "private", ..., "external", "synthetic"
    std::string signature;
    std::string file;         // declaration file, generic slashes, empty when unknown
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    bool synthetic = false;
    bool external = false;
    bool root = false;
    bool entry = false;
    bool recursive = false;
    std::size_t instructions = 0;
    std::vector<CallSite> calls;
};

/// The file name and line of a call site, or "-" when the bytecode carries no line.
std::string sitePositionText(const Module& module, const CallSite& site) {
    if (site.file >= 0 && static_cast<std::size_t>(site.file) < module.sourceFiles.size() &&
        site.line != 0) {
        return basenameOf(module.sourceFiles[static_cast<std::size_t>(site.file)]) + ":" +
               std::to_string(site.line);
    }
    return "-";
}

} // namespace

int calls(const std::string& path, bool json, std::ostream& out, std::ostream& err) {
    // Compile for the call graph and the call sites: the edges are what IRGen emitted, so
    // they agree with `ir` about what a function calls and where. Then run the front end a
    // second time for what the module does not keep -- declaration positions and signatures.
    Driver driver(out, err);
    Module module;
    if (!driver.compile(path, module, DriverOptions{})) {
        return 1;
    }
    std::string text;
    if (!readFile(path, text)) {
        err << "acvm: cannot read " << path << '\n';
        return 1;
    }
    std::unique_ptr<Analysis> analysis = driver.analyze(path, text);
    const Sema* sema = analysis != nullptr ? analysis->sema() : nullptr;

    const std::size_t count = module.functions.size();
    std::vector<CallNode> nodes(count);
    for (std::size_t i = 0; i < count; ++i) {
        const Function& function = module.functions[i];
        CallNode& node = nodes[i];
        node.name = function.name.empty() ? "<anonymous>" : function.name;
        node.synthetic = function.isSynthetic;
        node.external = function.isExternal();
        node.instructions = function.code.size();
        node.kind = function.isSynthetic ? "synthetic"
                                         : (function.isExternal() ? "external"
                                                                  : (function.isProcess ? "process"
                                                                                        : "function"));
        if (sema != nullptr && i < sema->functions().size() &&
            sema->functions()[i].name == function.name) {
            const FuncInfo& info = sema->functions()[i];
            switch (info.kind) {
            case FuncKind::Private: node.kind = "private"; break;
            case FuncKind::Global: node.kind = "global"; break;
            case FuncKind::Event: node.kind = "event"; break;
            case FuncKind::Process: node.kind = "process"; break;
            case FuncKind::Import:
            case FuncKind::Normal: node.kind = "function"; break;
            }
            if (!info.externalLibrary.empty()) {
                node.kind = "external";
            }
            node.signature = signatureText(info);
            if (info.file != kInvalidFileID) {
                node.file = genericPath(std::string(analysis->sources().path(info.file)));
                SourceLocation at = info.loc;
                if (!at.isValid()) {
                    at.file = info.file;
                }
                if (at.isValid() && at.file != kInvalidFileID) {
                    const SourceManager::LineColumn where = analysis->sources().lineColumn(at);
                    node.line = where.line;
                    node.column = where.column;
                }
            }
        }
        for (std::size_t ip = 0; ip < function.code.size(); ++ip) {
            const Instruction& inst = function.code[ip];
            if (inst.op != OpCode::Call && inst.op != OpCode::TailCall &&
                inst.op != OpCode::CallIndirect) {
                continue;
            }
            CallSite site;
            const SourceLine at = function.lineAt(ip);
            if (at.isValid()) {
                site.file = at.file < module.sourceFiles.size() ? static_cast<int>(at.file) : -1;
                site.line = at.line;
            }
            if (inst.op == OpCode::CallIndirect) {
                site.indirect = true;
            } else {
                site.tail = inst.op == OpCode::TailCall;
                site.callee = inst.a >= 0 && static_cast<std::size_t>(inst.a) < count ? inst.a : -1;
            }
            node.calls.push_back(site);
        }
    }

    auto markRoot = [&](int index) {
        if (index >= 0 && static_cast<std::size_t>(index) < count) {
            nodes[static_cast<std::size_t>(index)].root = true;
        }
    };
    markRoot(module.entryPoint);
    markRoot(module.initFunction);
    for (const int index : module.processes) {
        markRoot(index);
    }
    for (const int index : module.events) {
        markRoot(index);
    }
    for (const int index : module.eventConditions) {
        markRoot(index);
    }
    if (module.entryPoint >= 0 && static_cast<std::size_t>(module.entryPoint) < count) {
        nodes[static_cast<std::size_t>(module.entryPoint)].entry = true;
    }

    // Reachable: what a call from a root can get to through direct calls. An indirect call
    // cannot be followed statically, so it adds no edge here -- the `called` answer errs
    // towards "unreachable" for a function only reached through a value.
    std::vector<char> reachable(count, 0);
    std::vector<std::size_t> pending;
    for (std::size_t i = 0; i < count; ++i) {
        if (nodes[i].root) {
            reachable[i] = 1;
            pending.push_back(i);
        }
    }
    while (!pending.empty()) {
        const std::size_t from = pending.back();
        pending.pop_back();
        for (const CallSite& site : nodes[from].calls) {
            if (site.callee < 0) {
                continue;
            }
            const std::size_t to = static_cast<std::size_t>(site.callee);
            if (!reachable[to]) {
                reachable[to] = 1;
                pending.push_back(to);
            }
        }
    }

    std::vector<std::size_t> inDegree(count, 0);
    for (const CallNode& node : nodes) {
        for (const CallSite& site : node.calls) {
            if (site.callee >= 0) {
                ++inDegree[static_cast<std::size_t>(site.callee)];
            }
        }
    }

    // Recursive: every function on a cycle of the direct call graph, found as the components
    // of Tarjan's algorithm. A single node is on a cycle only if it calls itself.
    std::vector<int> index(count, -1);
    std::vector<int> low(count, 0);
    std::vector<char> onStack(count, 0);
    std::vector<std::size_t> stack;
    int counter = 0;
    std::function<void(std::size_t)> strongConnect = [&](std::size_t v) {
        index[v] = low[v] = counter++;
        stack.push_back(v);
        onStack[v] = 1;
        for (const CallSite& site : nodes[v].calls) {
            if (site.callee < 0) {
                continue;
            }
            const std::size_t w = static_cast<std::size_t>(site.callee);
            if (index[w] < 0) {
                strongConnect(w);
                low[v] = std::min(low[v], low[w]);
            } else if (onStack[w]) {
                low[v] = std::min(low[v], index[w]);
            }
        }
        if (low[v] == index[v]) {
            std::vector<std::size_t> component;
            while (true) {
                const std::size_t w = stack.back();
                stack.pop_back();
                onStack[w] = 0;
                component.push_back(w);
                if (w == v) {
                    break;
                }
            }
            bool cyclic = component.size() > 1;
            if (!cyclic) {
                for (const CallSite& site : nodes[v].calls) {
                    if (site.callee == static_cast<int>(v)) {
                        cyclic = true;
                    }
                }
            }
            if (cyclic) {
                for (const std::size_t w : component) {
                    nodes[w].recursive = true;
                }
            }
        }
    };
    for (std::size_t i = 0; i < count; ++i) {
        if (index[i] < 0) {
            strongConnect(i);
        }
    }

    std::vector<std::size_t> uncalled;
    std::vector<std::size_t> recursiveList;
    for (std::size_t i = 0; i < count; ++i) {
        if (!nodes[i].root && inDegree[i] == 0) {
            uncalled.push_back(i);
        }
        if (nodes[i].recursive) {
            recursiveList.push_back(i);
        }
    }

    if (json) {
        Json root = Json::object();
        root.set("file", Json::string(genericPath(path)));
        root.set("optimize", Json::string(optLevelName(DriverOptions{}.optimize)));
        Json functions = Json::array();
        Json edges = Json::array();
        std::size_t directSites = 0;
        std::size_t indirectSites = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const CallNode& node = nodes[i];
            Json entry = Json::object();
            entry.set("index", jsonCount(i));
            entry.set("name", Json::string(node.name));
            entry.set("kind", Json::string(node.kind));
            entry.set("signature", Json::string(node.signature));
            entry.set("file", node.file.empty() ? Json::null() : Json::string(node.file));
            entry.set("line", jsonCount(node.line));
            entry.set("column", jsonCount(node.column));
            entry.set("synthetic", Json::boolean(node.synthetic));
            entry.set("external", Json::boolean(node.external));
            entry.set("root", Json::boolean(node.root));
            entry.set("reachable", Json::boolean(reachable[i] != 0));
            entry.set("recursive", Json::boolean(node.recursive));
            entry.set("instructions", jsonCount(node.instructions));
            Json callList = Json::array();
            Json indirectList = Json::array();
            for (const CallSite& site : node.calls) {
                Json call = Json::object();
                if (site.indirect) {
                    ++indirectSites;
                    setCallSource(call, module, site.file, site.line);
                    indirectList.push(call);
                    continue;
                }
                ++directSites;
                call.set("callee", Json::integer(site.callee));
                if (site.callee >= 0) {
                    call.set("name", Json::string(nodes[static_cast<std::size_t>(site.callee)].name));
                } else {
                    call.set("name", Json::null());
                }
                setCallSource(call, module, site.file, site.line);
                call.set("tail", Json::boolean(site.tail));
                callList.push(call);
                if (site.callee >= 0) {
                    Json edge = Json::object();
                    edge.set("from", jsonCount(i));
                    edge.set("to", Json::integer(site.callee));
                    setCallSource(edge, module, site.file, site.line);
                    edge.set("tail", Json::boolean(site.tail));
                    edges.push(edge);
                }
            }
            entry.set("calls", callList);
            entry.set("indirectCalls", indirectList);
            functions.push(entry);
        }
        root.set("functions", functions);
        root.set("edges", edges);
        Json roots = Json::array();
        Json uncalledJson = Json::array();
        Json recursiveJson = Json::array();
        for (std::size_t i = 0; i < count; ++i) {
            if (nodes[i].root) {
                roots.push(jsonCount(i));
            }
            if (!nodes[i].root && inDegree[i] == 0) {
                uncalledJson.push(jsonCount(i));
            }
            if (nodes[i].recursive) {
                recursiveJson.push(jsonCount(i));
            }
        }
        root.set("roots", roots);
        root.set("uncalled", uncalledJson);
        root.set("recursive", recursiveJson);
        root.set("directCallSites", jsonCount(directSites));
        root.set("indirectCallSites", jsonCount(indirectSites));
        out << root.dump() << '\n';
        return 0;
    }

    std::size_t directSites = 0;
    std::size_t indirectSites = 0;
    for (const CallNode& node : nodes) {
        for (const CallSite& site : node.calls) {
            if (site.indirect) {
                ++indirectSites;
            } else {
                ++directSites;
            }
        }
    }
    out << "calls: " << genericPath(path) << " -- " << count << " function(s), " << directSites
        << " direct call site(s), " << indirectSites << " indirect call site(s)\n";
    for (std::size_t i = 0; i < count; ++i) {
        const CallNode& node = nodes[i];
        std::string position = node.line > 0 ? basenameOf(node.file) + ":" + std::to_string(node.line)
                                             : "-";
        out << "  " << node.name << "  " << position;
        if (node.entry) {
            out << "  [entry]";
        } else if (node.root) {
            out << "  [root]";
        }
        if (node.external) {
            out << "  [external]";
        }
        if (node.synthetic) {
            out << "  [synthetic]";
        }
        if (node.recursive) {
            out << "  [recursive]";
        }
        if (!node.root && inDegree[i] == 0) {
            out << "  [uncalled]";
        }
        out << '\n';
        for (const CallSite& site : node.calls) {
            if (site.indirect) {
                out << "    -> <value>  " << sitePositionText(module, site) << '\n';
            } else {
                const std::string callee =
                    site.callee >= 0 ? nodes[static_cast<std::size_t>(site.callee)].name
                                     : std::string("<bad target>");
                out << "    -> " << callee << (site.tail ? "  (tail)" : "") << "  "
                    << sitePositionText(module, site) << '\n';
            }
        }
    }
    if (!uncalled.empty()) {
        out << "uncalled:";
        for (const std::size_t i : uncalled) {
            out << ' ' << nodes[i].name;
        }
        out << '\n';
    }
    if (!recursiveList.empty()) {
        out << "recursive:";
        for (const std::size_t i : recursiveList) {
            out << ' ' << nodes[i].name;
        }
        out << '\n';
    }
    return 0;
}

//===--- ir --json --------------------------------------------------------===//

int irJson(const std::string& path, const DriverOptions& options, std::ostream& out,
           std::ostream& err) {
    Driver driver(out, err);
    Module module;
    if (!driver.compile(path, module, options)) {
        return 1;
    }

    std::size_t userFunctions = 0;
    std::size_t syntheticFunctions = 0;
    std::size_t totalInstructions = 0;
    for (const Function& function : module.functions) {
        if (function.isSynthetic) {
            ++syntheticFunctions;
        } else {
            ++userFunctions;
        }
        totalInstructions += function.code.size();
    }

    Json root = Json::object();
    root.set("file", Json::string(genericPath(path)));
    root.set("optimize", Json::string(optLevelName(options.optimize)));

    Json summary = Json::object();
    summary.set("functions", jsonCount(userFunctions));
    summary.set("synthetic", jsonCount(syntheticFunctions));
    summary.set("globals", jsonCount(module.globals.size()));
    summary.set("strings", jsonCount(module.strings.size()));
    summary.set("memTypes", jsonCount(module.memTypes.size()));
    summary.set("globalDataSize", jsonCount(module.globalDataSize));
    summary.set("instructions", jsonCount(totalInstructions));
    summary.set("entryPoint", Json::integer(module.entryPoint));
    summary.set("initFunction", Json::integer(module.initFunction));
    root.set("summary", summary);

    Json globals = Json::array();
    for (const GlobalSlot& slot : module.globals) {
        Json entry = Json::object();
        entry.set("name", Json::string(slot.name));
        entry.set("offset", jsonCount(slot.offset));
        entry.set("size", jsonCount(slot.size));
        entry.set("align", jsonCount(slot.align));
        globals.push(entry);
    }
    root.set("globals", globals);

    Json functions = Json::array();
    for (std::size_t i = 0; i < module.functions.size(); ++i) {
        const Function& function = module.functions[i];
        Json entry = Json::object();
        entry.set("index", jsonCount(i));
        entry.set("name", Json::string(function.name.empty() ? "<anonymous>" : function.name));
        entry.set("args", jsonCount(function.params.size()));
        entry.set("frame", jsonCount(function.frameSize));
        entry.set("returnsValue", Json::boolean(function.returnsValue));
        entry.set("isProcess", Json::boolean(function.isProcess));
        entry.set("isEventCondition", Json::boolean(function.isEventCondition));
        entry.set("synthetic", Json::boolean(function.isSynthetic));
        entry.set("external", Json::boolean(function.isExternal()));
        if (function.isExternal()) {
            const std::size_t library = static_cast<std::size_t>(function.externalLibrary);
            entry.set("externalLibrary",
                      Json::string(library < module.externalLibraries.size()
                                       ? module.externalLibraries[library]
                                       : std::string()));
            entry.set("externalSymbol", Json::string(function.externalSymbol));
        } else {
            entry.set("externalLibrary", Json::null());
            entry.set("externalSymbol", Json::null());
        }
        entry.set("instructions", jsonCount(function.code.size()));

        Json constants = Json::array();
        for (std::size_t c = 0; c < function.constants.size(); ++c) {
            constants.push(Json::string(constantText(function, c)));
        }
        entry.set("constants", constants);

        Json code = Json::array();
        for (std::size_t ip = 0; ip < function.code.size(); ++ip) {
            const Instruction& inst = function.code[ip];
            Json instruction = Json::object();
            instruction.set("ip", jsonCount(ip));
            instruction.set("op", Json::string(std::string(opCodeName(inst.op))));
            instruction.set("operands", Json::string(instructionOperands(module, function, ip)));
            instruction.set("a", Json::integer(inst.a));
            instruction.set("b", Json::integer(inst.b));
            const SourceLine at = function.lineAt(ip);
            if (at.isValid() && at.file < module.sourceFiles.size()) {
                instruction.set("file", Json::string(genericPath(module.sourceFiles[at.file])));
                instruction.set("line", jsonCount(at.line));
            } else {
                instruction.set("file", Json::null());
                instruction.set("line", Json::integer(0));
            }
            code.push(instruction);
        }
        entry.set("code", code);
        functions.push(entry);
    }
    root.set("functions", functions);

    out << root.dump() << '\n';
    return 0;
}

//===--- bench ------------------------------------------------------------===//

int bench(const std::string& path, bool json, int runs, std::ostream& out, std::ostream& err) {
    if (runs < 1) {
        err << "acvm: --runs needs a positive count\n";
        return 1;
    }

    struct Tier {
        const char* name;
        int jitLevel;
    };
    std::vector<Tier> tiers;
    tiers.push_back({"interp", 0});
    if (kJitSupported) {
        tiers.push_back({"jit-c1", 1});
        tiers.push_back({"jit-c2", 2});
    }

    struct Cell {
        std::string optimize;
        std::string tier;
        bool ok = true;
        std::string error;
        bool haveTime = false;
        double timeMs = 0;
        bool hasInstructions = false;
        std::uint64_t instructions = 0;
        std::size_t codeBytes = 0;
        std::size_t functions = 0;
    };
    std::vector<Cell> cells;
    bool allOk = true;
    const std::vector<std::string> searchDirs = librarySearchDirs(path);

    for (const OptLevel level : {OptLevel::O0, OptLevel::O1, OptLevel::O2, OptLevel::O3,
                                 OptLevel::O4}) {
        DriverOptions options;
        options.optimize = level;
        Driver driver(out, err);
        Module module;
        if (!driver.compile(path, module, options)) {
            return 1;
        }
        std::size_t codeBytes = 0;
        for (const Function& function : module.functions) {
            codeBytes += function.code.size() * sizeof(Instruction);
        }

        for (const Tier& tier : tiers) {
            Cell cell;
            cell.optimize = optLevelName(level);
            cell.tier = tier.name;
            cell.codeBytes = codeBytes;
            cell.functions = module.functions.size();

            for (int run = 0; run < runs; ++run) {
                // The program's own output is discarded: a benchmark compares cost, and a
                // program that prints a megabyte per run would be measured printing it.
                std::ostringstream quietOut;
                std::ostringstream quietErr;
                VM vm(quietOut, quietErr);
                vm.setAssertionsEnabled(options.assertions && !optLevelMayChangeFlow(level));
                // Instruction counting is an interpreter feature: compiled code runs its
                // own loop and never passes the dispatch that increments the counter, so
                // the number would be "instructions the JIT did not run". Off for JIT
                // cells, where it would also distort the time being measured.
                vm.setProfile(tier.jitLevel == 0);
                vm.setJitMode(tier.jitLevel > 0 ? JitMode::On : JitMode::Off);
                vm.setJitLevel(tier.jitLevel);
                vm.setLibrarySearchPath(searchDirs);

                std::string error;
                const auto started = std::chrono::steady_clock::now();
                const bool ok = vm.run(module, error);
                const auto finished = std::chrono::steady_clock::now();
                if (!ok) {
                    cell.ok = false;
                    cell.error = error;
                    allOk = false;
                    break;
                }
                const double ms =
                    std::chrono::duration<double, std::milli>(finished - started).count();
                // Best of the runs: scheduling noise and a cold cache only ever add time, so
                // the minimum is the closest estimate of what the code costs.
                if (!cell.haveTime || ms < cell.timeMs) {
                    cell.timeMs = ms;
                    cell.haveTime = true;
                }
                if (tier.jitLevel == 0) {
                    cell.hasInstructions = true;
                    cell.instructions = vm.instructionCount();
                }
            }
            cells.push_back(std::move(cell));
        }
    }

    if (json) {
        Json root = Json::object();
        root.set("file", Json::string(genericPath(path)));
        root.set("runs", Json::integer(runs));
        root.set("jitSupported", Json::boolean(kJitSupported));
        Json tierList = Json::array();
        for (const Tier& tier : tiers) {
            tierList.push(Json::string(tier.name));
        }
        root.set("tiers", tierList);
        Json cellsJson = Json::array();
        for (const Cell& cell : cells) {
            Json entry = Json::object();
            entry.set("optimize", Json::string(cell.optimize));
            entry.set("tier", Json::string(cell.tier));
            entry.set("ok", Json::boolean(cell.ok));
            if (!cell.ok) {
                entry.set("error", Json::string(cell.error));
            }
            entry.set("timeMs", cell.ok && cell.haveTime ? Json::number(cell.timeMs) : Json::null());
            entry.set("instructions",
                      cell.hasInstructions ? jsonCount(static_cast<std::size_t>(cell.instructions))
                                           : Json::null());
            entry.set("codeBytes", jsonCount(cell.codeBytes));
            entry.set("functions", jsonCount(cell.functions));
            cellsJson.push(entry);
        }
        root.set("cells", cellsJson);
        out << root.dump() << '\n';
        return allOk ? 0 : 1;
    }

    out << "bench: " << genericPath(path) << " (" << runs << " run(s) per cell, best time; "
        << "program output discarded)\n";
    if (!kJitSupported) {
        out << "note: the JIT is not available on this host, so only the interpreter is measured\n";
    }
    out << "note: -O4 removes safe points and assertions; a program that relies on process or "
           "event scheduling may not behave the same there\n\n";
    out << "optimize  tier      time(ms)  instructions  code(bytes)  functions\n";
    for (const Cell& cell : cells) {
        char time[32] = "-";
        if (cell.ok && cell.haveTime) {
            std::snprintf(time, sizeof(time), "%.4f", cell.timeMs);
        }
        char instructions[32] = "-";
        if (cell.hasInstructions) {
            std::snprintf(instructions, sizeof(instructions), "%llu",
                          static_cast<unsigned long long>(cell.instructions));
        }
        char line[256];
        std::snprintf(line, sizeof(line), "%-8s  %-8s  %10s  %12s  %11zu  %9zu\n",
                      cell.optimize.c_str(), cell.tier.c_str(), time, instructions, cell.codeBytes,
                      cell.functions);
        out << line;
    }
    for (const Cell& cell : cells) {
        if (!cell.ok) {
            out << "failed: " << cell.optimize << ' ' << cell.tier << ": " << cell.error << '\n';
        }
    }
    return allOk ? 0 : 1;
}

//===--- doc --------------------------------------------------------------===//

namespace {

/// A declaration found in the text, with the comment block above it.
struct DocEntry {
    std::string signature;
    std::vector<std::string> comment;
};

/// One line of comment, with the marker and one space removed, or empty when the line is not
/// a comment.
///
/// Both `///` and `//` are accepted. This tree writes documentation as `//  Text` -- the
/// double-slash style predates any convention for `///`, and `stdlib/strbyte.ax` is the shape
/// every standard module follows -- so a generator that only understood `///` found nothing in
/// the files most worth documenting. I tried that version first and it reported "no documented
/// declarations" for the whole standard library.
bool commentText(const std::string& line, std::string& text) {
    std::string bare = trimmed(line);
    if (startsWith(bare, "///")) {
        bare = bare.substr(3);
    } else if (startsWith(bare, "//")) {
        bare = bare.substr(2);
    } else {
        return false;
    }
    if (!bare.empty() && bare.front() == ' ') {
        bare.erase(bare.begin());
    }
    text = bare;
    return true;
}

bool isDeclaration(const std::string& line) {
    const std::string text = trimmed(line);
    for (const char* keyword : {"function ", "struct ", "enum ", "process "}) {
        if (startsWith(text, keyword)) {
            // A declaration ends in `{` on the same line, or opens a body on the next. Either
            // way the signature is what precedes the opening brace.
            return true;
        }
    }
    return false;
}

/// A signature reduced to one line, up to the opening brace.
std::string signatureOf(const std::string& line) {
    std::string text = trimmed(line);
    const std::size_t brace = text.find('{');
    if (brace != std::string::npos) {
        text = trimmed(text.substr(0, brace));
    }
    if (!text.empty() && text.back() == ':') {
        text.pop_back();   // `function f():void {` keeps the `:void`; a trailing colon does not
    }
    return text;
}

} // namespace

int doc(const std::vector<std::string>& paths, const std::string& output, std::ostream& out,
        std::ostream& err) {
    std::vector<fs::path> files;
    for (const std::string& path : paths) {
        std::error_code error;
        if (fs::is_directory(path, error)) {
            for (const fs::directory_entry& entry : fs::directory_iterator(path, error)) {
                if (entry.is_regular_file(error) && entry.path().extension() == ".ax") {
                    files.push_back(entry.path());
                }
            }
        } else if (fs::exists(path, error)) {
            files.push_back(fs::path(path));
        } else {
            err << "acvm: no such file or directory: " << path << '\n';
            return 1;
        }
    }
    std::sort(files.begin(), files.end());

    std::ostringstream markdown;
    for (const fs::path& file : files) {
        std::string text;
        if (!readFile(file, text)) {
            err << "acvm: cannot read " << file.generic_string() << '\n';
            return 1;
        }
        std::vector<DocEntry> entries;
        std::vector<std::string> pending;
        std::istringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            std::string comment;
            if (commentText(line, comment)) {
                pending.push_back(comment);
                continue;
            }
            if (isDeclaration(line)) {
                if (!pending.empty()) {
                    entries.push_back(DocEntry{signatureOf(line), pending});
                    pending.clear();
                }
                continue;
            }
            // Anything else ends a comment block, blank lines included. Attachment is the whole
            // rule: a comment separated from its declaration by a blank line is prose about the
            // file (every module here opens with one), and a comment separated by code is
            // commentary on that code. Only adjacency makes it documentation for what follows.
            pending.clear();
        }

        markdown << "## " << file.filename().generic_string() << "\n\n";
        if (entries.empty()) {
            markdown << "_No documented declarations._\n\n";
            continue;
        }
        for (const DocEntry& entry : entries) {
            markdown << "### `" << entry.signature << "`\n\n";
            for (const std::string& comment : entry.comment) {
                if (comment.empty()) {
                    markdown << "\n";
                } else {
                    markdown << comment << '\n';
                }
            }
            markdown << '\n';
        }
    }

    if (output.empty()) {
        out << markdown.str();
        return 0;
    }
    std::ofstream file(output, std::ios::binary | std::ios::trunc);
    file << markdown.str();
    if (!file) {
        err << "acvm: cannot write " << output << '\n';
        return 1;
    }
    out << "wrote " << output << " (" << files.size() << " file(s))\n";
    return 0;
}

//===--- test -------------------------------------------------------------===//

int test(const std::string& directory, bool verbose, std::ostream& out, std::ostream& err) {
    std::error_code error;
    if (!fs::is_directory(directory, error)) {
        err << "acvm: not a directory: " << directory << '\n';
        return 1;
    }

    // The same discovery `ctest` uses in this tree, so a file that runs there runs here.
    std::vector<fs::path> files;
    for (const fs::directory_entry& entry : fs::directory_iterator(directory, error)) {
        if (!entry.is_regular_file(error) || entry.path().extension() != ".ax") {
            continue;
        }
        const std::string name = entry.path().filename().generic_string();
        if (endsWith(name, "_check.ax") || startsWith(name, "test_")) {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());

    if (files.empty()) {
        err << "acvm: no *_check.ax or test_*.ax found in " << directory << '\n';
        return 1;
    }

    const std::string self = vmExecutablePath();
    if (self.empty()) {
        err << "acvm: cannot locate my own executable to run the tests\n";
        return 1;
    }

    // Each test runs in a scratch directory, not in the caller's.
    //
    // A check that writes a file writes it relative to the current directory: `io_check.ax`
    // creates `io_check_scratch.txt` and removes it again, and when it fails in between, the
    // file stays. Running the suite from a project root therefore left three stray files in
    // this repository -- the first version of this command did exactly that, and they are why
    // this exists. `ctest` already gives `io_check` a working directory of its own for the
    // same reason.
    //
    // One directory for the whole run rather than one per file: a suite may want a test to
    // observe what an earlier one wrote, and a shared scratch area is the smaller surprise of
    // the two.
    std::error_code scratchError;
    const fs::path scratch =
        fs::temp_directory_path(scratchError) / "acvm-test-scratch";
    if (!scratchError) {
        fs::remove_all(scratch, scratchError);
        fs::create_directories(scratch, scratchError);
    }
    const std::string scratchPath = scratchError ? std::string() : scratch.string();
    if (!scratchPath.empty()) {
        out << "running in " << scratchPath << "\n\n";
    }

    int failures = 0;
    for (const fs::path& file : files) {
        std::string output;
        // `2>&1` because a failing check reports through the VM's error stream: a `trap()` or
        // a division by zero never reaches stdout, so capturing only stdout printed the file
        // name of every failure and no reason for any of them. The first version did exactly
        // that, and a `FAIL` line with nothing under it is worse than no line -- it says a test
        // broke and withholds the one thing the reader needs.
        //
        // The absolute path to the test file is unchanged by the `cd`, so the test still finds
        // its own source, its imports and its neighbour modules.
        std::string command;
        if (!scratchPath.empty()) {
#ifdef _WIN32
            command = "cd /d " + quoted(scratchPath) + " && ";
#else
            command = "cd " + quoted(scratchPath) + " && ";
#endif
        }
        command += quoted(self) + " run " + quoted(fs::absolute(file).string()) + " 2>&1";
        const int status = capture(command, output);
        const bool ok = status == 0;
        if (!ok) {
            ++failures;
        }
        out << (ok ? "  ok    " : "  FAIL  ") << file.filename().generic_string() << '\n';
        if (!ok || verbose) {
            std::istringstream lines(output);
            std::string line;
            while (std::getline(lines, line)) {
                out << "        " << withoutCarriageReturn(line) << '\n';
            }
        }
    }

    out << '\n' << (files.size() - static_cast<std::size_t>(failures)) << '/' << files.size()
        << " passed\n";

    // Left in place on failure, with its path already printed: a check that fails while writing
    // a file leaves the file as evidence, and deleting it would destroy the only thing that
    // explains the failure. Removed only when everything passed and there is nothing to look at.
    if (failures == 0 && !scratchPath.empty()) {
        fs::remove_all(scratch, scratchError);
    }
    return failures == 0 ? 0 : 1;
}

//===--- init -------------------------------------------------------------===//

int init(const std::string& directory, std::ostream& out, std::ostream& err) {
    std::error_code error;
    const fs::path root(directory);
    if (fs::exists(root, error) && !fs::is_directory(root, error)) {
        err << "acvm: " << directory << " exists and is not a directory\n";
        return 1;
    }
    fs::create_directories(root / "tests", error);
    if (error) {
        err << "acvm: cannot create " << directory << ": " << error.message() << '\n';
        return 1;
    }

    // Neither file is created if it is already there: `init` in an existing project should not
    // overwrite the program someone is working on.
    const fs::path mainFile = root / "main.ax";
    if (!fs::exists(mainFile, error)) {
        std::ofstream file(mainFile, std::ios::binary);
        file << "function main():void {\n"
             << "    print(\"hello\\n\");\n"
             << "    eof: pass;\n"
             << "}\n";
    }

    const fs::path testFile = root / "tests" / "main_check.ax";
    if (!fs::exists(testFile, error)) {
        std::ofstream file(testFile, std::ios::binary);
        file << "//  main_check.ax -- run: acvm test tests\n"
             << "//\n"
             << "//  A check reports failure by trapping, so the runner only has to look at the\n"
             << "//  exit code. `MISMATCH` in the output is what the tree's own checks print.\n"
             << "\n"
             << "function main():void {\n"
             << "    print(\"done\\n\");\n"
             << "    eof: pass;\n"
             << "}\n";
    }

    out << "created " << directory << "/\n";
    out << "  main.ax\n";
    out << "  tests/main_check.ax\n";
    out << "\nnext:\n";
    out << "  acvm run main.ax\n";
    out << "  acvm test tests\n";
    return 0;
}

} // namespace acvm::tooling
