//===--- Dap.cpp - the Debug Adapter Protocol server for Axiom -----------===//
//
// `acvm dap` speaks DAP on one side and `acvm run --adb` on the other.
//
// It replaces the JavaScript adapter that used to live in the editor extension
// (`editors/vscode/src/dap.js`). The protocol moved next to the debugger it
// drives for the same reason the language server did: an adapter inside the
// compiler works for every editor, and an IDE built later gets the same one
// without a copy. Where the JavaScript version spawned `acvm ir` and parsed a
// listing to verify breakpoints, this one compiles the file in process (the
// compiler is already loaded) and reads the line table directly.
//
// ── variables, pause and attach ──────────────────────────────────────────
//
// The module carries a debug local table per function (name, frame slot, how
// to read it) and `DebugApi.h` v2 lets the debugger read the bytes of a live
// frame. `locals` in `adb` formats them; `scopes`/`variables` and `evaluate`
// (by local name) forward them. A program started with `--adb-listen <pipe>`
// waits at its entry prompt for `attach`; the adapter connects to the pipe
// instead of spawning a child.
//
// Requests are read on a thread of their own and the debuggee is pumped from
// the main loop, so `pause` reaches a running program (the watcher thread in
// `adb` raises a flag checked once per instruction) instead of waiting for the
// run to end on its own.
//
// ── breakpoints are verified from the compiler, not from a promise ───────
//
// `adb` accepts a breakpoint on any line and reports it as set, then never
// fires: a declaration has no instructions of its own. DAP has a field for
// exactly this -- `verified` -- so the adapter compiles the program at the
// session's optimisation level and answers truthfully, which is what turns the
// gutter dot hollow and greys the breakpoint out.

#include "Tooling.h"

#include "Json.h"

#include "acvm/Driver/Driver.h"
#include "acvm/IR/Bytecode.h"
#include "acvm/IR/Optimize.h"
#include "acvm/VM/VM.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <istream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <ostream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace acvm::tooling {
namespace {

constexpr long long kThreadId = 1;
constexpr const char* kPrompt = "(adb) ";

//===--- small text helpers -----------------------------------------------===//

std::string trimmedText(const std::string& text) {
    const std::size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

std::string basenameOf(const std::string& path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

/// A signed decimal number with nothing else in it, which is what every count
/// and line number `adb` prints is.
bool parseInteger(const std::string& text, long long& out) {
    if (text.empty()) {
        return false;
    }
    std::size_t i = 0;
    bool negative = false;
    if (text[0] == '-') {
        negative = true;
        i = 1;
        if (i == text.size()) {
            return false;
        }
    }
    long long value = 0;
    for (; i < text.size(); ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        const int digit = text[i] - '0';
        if (value > (std::numeric_limits<long long>::max() - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    out = negative ? -value : value;
    return true;
}

/// Removes every `(adb) ` the REPL glues to the previous output.
///
/// The prompt is written without a newline, so a line like `(adb) Hello` arrives
/// with the prompt in it. In a terminal that is the point; in the Debug Console
/// it is noise on every response and here it is dropped.
std::string stripAdbPrompt(const std::string& text) {
    static const std::string token = "(adb)";
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        if (text.compare(i, token.size(), token) == 0) {
            i += token.size();
            if (i < text.size() && text[i] == ' ') {
                ++i;
            }
        } else {
            out.push_back(text[i]);
            ++i;
        }
    }
    return out;
}

//===--- adb output parsing ------------------------------------------------===//

/// One stop as `adb` reports it in a header:
///
///   `[3] stop at quicksort.ax:167  main`
///   `[4] breakpoint 0 at quicksort.ax:167  main`
///   `[1] stop at main+0`
struct StopInfo {
    bool valid = false;
    long long index = 0;
    bool hasBreakpoint = false;
    long long breakpoint = 0;
    bool hasFile = false;
    std::string file;
    long long line = 0;
    std::string function;
    bool hasOffset = false;
    long long offset = 0;
    std::string instruction;
};

/// Parses one stop header. False when `line` is not a stop header at all.
bool parseStopHeader(const std::string& line, StopInfo& stop) {
    if (line.size() < 5 || line[0] != '[') {
        return false;
    }
    const std::size_t close = line.find(']');
    if (close == std::string::npos || close < 2 || close + 2 > line.size() ||
        line[close + 1] != ' ') {
        return false;
    }
    long long index = 0;
    if (!parseInteger(line.substr(1, close - 1), index) || index < 0) {
        return false;
    }

    std::string rest = line.substr(close + 2);
    bool hasBreakpoint = false;
    long long breakpoint = 0;
    if (rest.rfind("breakpoint ", 0) == 0) {
        const std::size_t digitsStart = 11;
        std::size_t p = digitsStart;
        while (p < rest.size() && rest[p] >= '0' && rest[p] <= '9') {
            ++p;
        }
        if (p == digitsStart || !parseInteger(rest.substr(digitsStart, p - digitsStart), breakpoint)) {
            return false;
        }
        if (p >= rest.size() || rest[p] != ' ') {
            return false;
        }
        rest = rest.substr(p + 1);
        if (rest.rfind("at ", 0) != 0) {
            return false;
        }
        rest = rest.substr(3);
        hasBreakpoint = true;
    } else if (rest.rfind("stop ", 0) == 0) {
        rest = rest.substr(5);
        if (rest.rfind("at ", 0) != 0) {
            return false;
        }
        rest = rest.substr(3);
    } else {
        return false;
    }
    if (rest.empty()) {
        return false;
    }

    stop = StopInfo{};
    stop.valid = true;
    stop.index = index;
    stop.hasBreakpoint = hasBreakpoint;
    stop.breakpoint = breakpoint;

    // `^(.+?):(\d+)  (.+)$`: the earliest colon whose suffix is digits, two
    // spaces and a function name. Earliest rather than last because a Windows
    // path starts with `C:` and the first colon there is not followed by digits.
    for (std::size_t i = 1; i < rest.size(); ++i) {
        if (rest[i] != ':') {
            continue;
        }
        std::size_t p = i + 1;
        const std::size_t digitsStart = p;
        while (p < rest.size() && rest[p] >= '0' && rest[p] <= '9') {
            ++p;
        }
        if (p == digitsStart) {
            continue;
        }
        if (p + 2 >= rest.size()) {
            continue;
        }
        if (rest[p] != ' ' || rest[p + 1] != ' ') {
            continue;
        }
        long long lineNumber = 0;
        if (!parseInteger(rest.substr(digitsStart, p - digitsStart), lineNumber)) {
            continue;
        }
        stop.hasFile = true;
        stop.file = rest.substr(0, i);
        stop.line = lineNumber;
        stop.function = rest.substr(p + 2);
        return true;
    }

    // `^(.+)\+(\d+)$`: a frame with no source position, `main+0`.
    const std::size_t plus = rest.rfind('+');
    if (plus != std::string::npos && plus > 0 && plus + 1 < rest.size()) {
        bool digits = true;
        for (std::size_t k = plus + 1; k < rest.size(); ++k) {
            if (rest[k] < '0' || rest[k] > '9') {
                digits = false;
                break;
            }
        }
        long long offset = 0;
        if (digits && parseInteger(rest.substr(plus + 1), offset)) {
            stop.function = rest.substr(0, plus);
            stop.hasOffset = true;
            stop.offset = offset;
            return true;
        }
    }
    stop.function = rest;
    return true;
}

/// One frame of `bt`:
///
///   == backtrace ==
///     #0 quicksort(0)  at quicksort.ax:77
///     #1 main(83)  at quicksort.ax:170
struct Frame {
    long long index = 0;
    std::string function;
    long long offset = 0;
    bool hasFile = false;
    std::string file;
    long long line = 0;
};

std::vector<Frame> parseBacktrace(const std::string& text) {
    static const std::regex frameLine("^\\s*#(\\d+) (\\S+)\\((-?\\d+)\\)\\s+at (.+)$");
    std::vector<Frame> frames;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t newline = text.find('\n', start);
        std::string line = newline == std::string::npos ? text.substr(start)
                                                        : text.substr(start, newline - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::smatch match;
        if (std::regex_match(line, match, frameLine)) {
            long long index = 0;
            long long offset = 0;
            if (parseInteger(match[1].str(), index) && parseInteger(match[3].str(), offset)) {
                Frame frame;
                frame.index = index;
                frame.function = match[2].str();
                frame.offset = offset;
                // `field.trim()` in the JavaScript adapter.
                std::string where = trimmedText(match[4].str());
                const std::size_t colon = where.rfind(':');
                bool withLine = false;
                long long lineNumber = 0;
                if (colon != std::string::npos && colon + 1 < where.size()) {
                    bool digits = true;
                    for (std::size_t k = colon + 1; k < where.size(); ++k) {
                        if (where[k] < '0' || where[k] > '9') {
                            digits = false;
                            break;
                        }
                    }
                    if (digits && parseInteger(where.substr(colon + 1), lineNumber)) {
                        withLine = true;
                    }
                }
                if (withLine) {
                    frame.hasFile = true;
                    frame.file = where.substr(0, colon);
                    frame.line = lineNumber;
                } else if (where == "?") {
                    frame.hasFile = false;
                } else {
                    // A `where` without a line number is still a file name, the
                    // way the JavaScript version treated it.
                    frame.hasFile = true;
                    frame.file = where;
                    frame.line = 0;
                }
                frames.push_back(std::move(frame));
            }
        }
        if (newline == std::string::npos) {
            break;
        }
        start = newline + 1;
    }
    return frames;
}

//===--- the child process ------------------------------------------------===//

struct SendResult {
    std::string text;
    StopInfo stop;
    bool exited = false;
    int exitCode = 0;
};

struct StartResult {
    bool hasPrompt = false;
    StopInfo stop;
    bool exited = false;
    int exitCode = 0;
    std::string text;
};

/// A running `acvm run --adb`, driven the way `adb.js` drove it.
///
/// The protocol is one command per line and one prompt per response; there is
/// no framing to parse beyond the `(adb) ` prompt, which is why the child is a
/// line REPL and not another protocol. Output that is not a stop report is
/// handed to the output handler as it arrives, so program output reaches the
/// editor while the program is still running.
class Session {
public:
    Session(std::string exe, std::string cwd, bool quietStops)
        : m_exe(std::move(exe)), m_cwd(std::move(cwd)), m_quietStops(quietStops) {}

    ~Session() { dispose(); }

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    void setOutputHandler(std::function<void(const std::string&)> handler) {
        m_output = std::move(handler);
    }

    /// Starts `acvm run <file> --adb [level] [--break spec]... [-- extra...]`.
    ///
    /// Returns false only when the process could not be started. A compile
    /// error is not a failure here: the child prints its diagnostics to stderr
    /// (forwarded as output) and exits before ever printing a prompt, which
    /// `result.exited` reports.
    bool start(const std::string& file, const std::vector<std::string>& breaks,
               const std::vector<std::string>& extra, const std::string& level,
               StartResult& result, std::string& error);

    /// Sends one debugger command and waits for the prompt or for the child to
    /// exit. False when the child was already gone; the result still carries
    /// the exit code.
    bool send(const std::string& command, SendResult& result);

    /// Like `send`, but the reply lines (a backtrace, a locals listing) are not
    /// forwarded to the program output stream: only the caller reads them.
    bool sendSilent(const std::string& command, SendResult& result);

    /// Writes a command without waiting for the prompt. Used to resume a running
    /// program; the stop or exit is collected later by `poll`.
    bool sendAsync(const std::string& command);

    /// Asks a running program to stop at its next instruction.
    void requestPause() { writeChild("pause\n"); }

    enum class Poll { Running, Stopped, Exited };
    /// Non-blocking: drains what the child has written and reports whether it
    /// is still running, stopped at the prompt, or gone.
    Poll poll(SendResult& result);

    int exitCode() const { return m_exitCode; }
    bool attachMode() const { return m_attach; }

    /// Connects to a program waiting on `--adb-listen <name>` instead of
    /// spawning one. Waits for its entry prompt like `start` does.
    bool connectPipe(const std::string& name, StartResult& result, std::string& error);

    void dispose();

private:
    void feed(const std::string& chunk);
    void onLine(const std::string& line);
    void emitOutput(const std::string& text);
    void waitLoop();

    StopInfo takeStop();
    std::string takeLines();

    bool spawnProcess(const std::vector<std::string>& args, std::string& error);
    void writeChild(const std::string& text);
    void killProcess();
    void finishExit();
    bool hasOpenOutput() const;
    bool pumpOnce();

#ifdef _WIN32
    bool readPipe(HANDLE& handle, bool isStderr);
    HANDLE m_process = nullptr;
    HANDLE m_stdin = nullptr;
    HANDLE m_stdout = nullptr;
    HANDLE m_stderr = nullptr;
#else
    bool drainFd(int& fd, bool isStderr);
    pid_t m_pid = -1;
    int m_stdin = -1;
    int m_stdout = -1;
    int m_stderr = -1;
#endif

    std::string m_exe;
    std::string m_cwd;
    bool m_quietStops = false;
    bool m_silent = false;
    bool m_attach = false;
    std::function<void(const std::string&)> m_output;

    std::string m_raw;
    std::vector<std::string> m_lines;
    StopInfo m_stop;
    bool m_hasStop = false;
    bool m_awaitingInstruction = false;
    bool m_atPrompt = false;
    bool m_exited = false;
    bool m_disposed = false;
    int m_exitCode = 0;
};

void Session::emitOutput(const std::string& text) {
    if (m_silent) {
        return;
    }
    if (m_output) {
        m_output(text);
    }
}

void Session::feed(const std::string& chunk) {
    m_raw += chunk;

    for (;;) {
        const std::size_t newline = m_raw.find('\n');
        if (newline == std::string::npos) {
            break;
        }
        std::string line = m_raw.substr(0, newline);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        m_raw.erase(0, newline + 1);
        onLine(line);
    }

    // The prompt is the only thing that can occupy an otherwise empty partial
    // line: everything else ends in a newline or is still on its way.
    if (m_raw == kPrompt) {
        m_raw.clear();
        m_atPrompt = true;
    }
}

void Session::onLine(const std::string& line) {
    // The line after a stop header is the instruction about to run. `adb`
    // says which line that is by position, not by looking at it, which is why
    // nothing here has to guess from the text.
    if (m_awaitingInstruction && m_hasStop) {
        m_stop.instruction = trimmedText(line);
        m_awaitingInstruction = false;
        m_lines.push_back(line);
        if (!m_quietStops) {
            emitOutput(line + "\n");
        }
        return;
    }

    m_lines.push_back(line);

    StopInfo header;
    if (parseStopHeader(line, header)) {
        m_stop = std::move(header);
        m_hasStop = true;
        m_awaitingInstruction = true;
        if (!m_quietStops) {
            emitOutput(line + "\n");
        }
        return;
    }

    emitOutput(line + "\n");
}

StopInfo Session::takeStop() {
    StopInfo stop;
    if (m_hasStop) {
        stop = m_stop;
    }
    m_stop = StopInfo{};
    m_hasStop = false;
    m_awaitingInstruction = false;
    return stop;
}

std::string Session::takeLines() {
    std::string text;
    for (std::size_t i = 0; i < m_lines.size(); ++i) {
        if (i != 0) {
            text.push_back('\n');
        }
        text += m_lines[i];
    }
    m_lines.clear();
    return text;
}

bool Session::start(const std::string& file, const std::vector<std::string>& breaks,
                    const std::vector<std::string>& extra, const std::string& level,
                    StartResult& result, std::string& error) {
    result = StartResult{};
    std::vector<std::string> args;
    args.push_back(m_exe);
    args.push_back("run");
    args.push_back(file);
    args.push_back("--adb");
    if (!level.empty()) {
        args.push_back(level);
    }
    for (const std::string& spec : breaks) {
        args.push_back("--break");
        args.push_back(spec);
    }
    if (!extra.empty()) {
        args.push_back("--");
        for (const std::string& arg : extra) {
            args.push_back(arg);
        }
    }

    if (!spawnProcess(args, error)) {
        return false;
    }

    waitLoop();
    result.text = takeLines();
    if (m_atPrompt) {
        result.hasPrompt = true;
        result.stop = takeStop();
    } else {
        result.exited = true;
        result.exitCode = m_exitCode;
        result.stop = takeStop();
    }
    return true;
}

bool Session::send(const std::string& command, SendResult& result) {
    result = SendResult{};
    if (m_exited || m_disposed) {
        result.exited = true;
        result.exitCode = m_exitCode;
        return false;
    }

    writeChild(command + "\n");
    m_atPrompt = false;
    waitLoop();

    result.text = takeLines();
    if (m_atPrompt) {
        result.stop = takeStop();
        return true;
    }
    result.exited = true;
    result.exitCode = m_exitCode;
    result.stop = takeStop();
    return true;
}

bool Session::sendSilent(const std::string& command, SendResult& result) {
    m_silent = true;
    const bool ok = send(command, result);
    m_silent = false;
    return ok;
}

bool Session::sendAsync(const std::string& command) {
    if (m_exited || m_disposed) {
        return false;
    }
    writeChild(command + "\n");
    m_atPrompt = false;
    return true;
}

Session::Poll Session::poll(SendResult& result) {
    result = SendResult{};
    if (m_exited) {
        result.exited = true;
        result.exitCode = m_exitCode;
        return Poll::Exited;
    }
    pumpOnce();
    if (m_atPrompt) {
        result.text = takeLines();
        result.stop = takeStop();
        return Poll::Stopped;
    }
    if (m_exited) {
        result.exited = true;
        result.exitCode = m_exitCode;
        return Poll::Exited;
    }
    if (!hasOpenOutput()) {
        finishExit();
        result.exited = true;
        result.exitCode = m_exitCode;
        return Poll::Exited;
    }
    // Program output was already forwarded line by line; keep the backlog from
    // growing for the whole run.
    m_lines.clear();
    return Poll::Running;
}

void Session::waitLoop() {
    while (!m_atPrompt && !m_exited) {
        pumpOnce();
        if (m_atPrompt || m_exited) {
            break;
        }
        if (!hasOpenOutput()) {
            finishExit();
            break;
        }
#ifdef _WIN32
        // The child is alive and both pipes are drained; nothing signals the
        // next chunk, so look again shortly. One millisecond is short enough
        // that a step feels immediate and long enough not to spin.
        ::Sleep(1);
#else
        ::usleep(1000);
#endif
    }
}

void Session::finishExit() {
    if (m_exited) {
        return;
    }

    int code = -1;
#ifdef _WIN32
    if (m_process != nullptr) {
        ::WaitForSingleObject(m_process, INFINITE);
        DWORD raw = 0;
        if (::GetExitCodeProcess(m_process, &raw)) {
            code = static_cast<int>(raw);
        }
        ::CloseHandle(m_process);
        m_process = nullptr;
    }
    if (m_stdin != nullptr) {
        ::CloseHandle(m_stdin);
        m_stdin = nullptr;
    }
    if (m_stdout != nullptr) {
        ::CloseHandle(m_stdout);
        m_stdout = nullptr;
    }
    if (m_stderr != nullptr) {
        ::CloseHandle(m_stderr);
        m_stderr = nullptr;
    }
#else
    if (m_pid > 0) {
        int status = 0;
        if (::waitpid(m_pid, &status, 0) == m_pid && WIFEXITED(status)) {
            code = WEXITSTATUS(status);
        }
        m_pid = -1;
    }
    if (m_stdin >= 0) {
        ::close(m_stdin);
        m_stdin = -1;
    }
    if (m_stdout >= 0) {
        ::close(m_stdout);
        m_stdout = -1;
    }
    if (m_stderr >= 0) {
        ::close(m_stderr);
        m_stderr = -1;
    }
#endif

    // A program whose last write had no newline would lose it here. The
    // prompt has already been taken out of `m_raw` by then.
    if (!m_raw.empty()) {
        const std::string rest = m_raw;
        m_raw.clear();
        emitOutput(rest);
    }
    m_exitCode = code;
    m_exited = true;
}

void Session::dispose() {
    if (m_disposed) {
        return;
    }
    m_disposed = true;
    killProcess();
}

bool Session::hasOpenOutput() const {
#ifdef _WIN32
    return m_stdout != nullptr || m_stderr != nullptr;
#else
    return m_stdout >= 0 || m_stderr >= 0;
#endif
}

//===--- platform: child process -----------------------------------------===//

#ifdef _WIN32

/// Quotes one argument for `CreateProcessA`'s command line.
///
/// The receiving CRT splits on spaces and treats quotes and the backslashes
/// before them specially; doubling backslashes that precede a quote is the
/// part that is easy to omit and only fails on paths with both a space and a
/// quote (or a trailing backslash in a directory argument).
std::string quoteArgument(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
        return arg;
    }
    std::string out = "\"";
    for (auto it = arg.begin();; ++it) {
        std::size_t backslashes = 0;
        while (it != arg.end() && *it == '\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, '\\');
            break;
        }
        if (*it == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(*it);
        }
    }
    out.push_back('"');
    return out;
}

bool Session::spawnProcess(const std::vector<std::string>& args, std::string& error) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.bInheritHandle = TRUE;

    HANDLE inRead = nullptr;
    HANDLE inWrite = nullptr;
    HANDLE outRead = nullptr;
    HANDLE outWrite = nullptr;
    HANDLE errRead = nullptr;
    HANDLE errWrite = nullptr;
    auto closeAll = [&]() {
        HANDLE* handles[] = {&inRead, &inWrite, &outRead, &outWrite, &errRead, &errWrite};
        for (HANDLE* handle : handles) {
            if (*handle != nullptr) {
                ::CloseHandle(*handle);
                *handle = nullptr;
            }
        }
    };

    if (!::CreatePipe(&inRead, &inWrite, &sa, 0) || !::CreatePipe(&outRead, &outWrite, &sa, 0) ||
        !::CreatePipe(&errRead, &errWrite, &sa, 0)) {
        error = "cannot create pipes (error " + std::to_string(::GetLastError()) + ")";
        closeAll();
        return false;
    }
    // Only the child's ends are inherited. A parent end that leaked into the
    // child would keep a pipe open after the parent closed it, and the read
    // loop would never see end of file.
    ::SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    startup.hStdInput = inRead;
    startup.hStdOutput = outWrite;
    startup.hStdError = errWrite;

    std::string commandLine;
    for (const std::string& arg : args) {
        if (!commandLine.empty()) {
            commandLine.push_back(' ');
        }
        commandLine += quoteArgument(arg);
    }
    std::vector<char> mutableLine(commandLine.begin(), commandLine.end());
    mutableLine.push_back('\0');
    std::vector<char> mutableExe(m_exe.begin(), m_exe.end());
    mutableExe.push_back('\0');

    PROCESS_INFORMATION process{};
    const char* directory = m_cwd.empty() ? nullptr : m_cwd.c_str();
    const BOOL started =
        ::CreateProcessA(mutableExe.data(), mutableLine.data(), nullptr, nullptr, TRUE,
                         CREATE_NO_WINDOW, nullptr, directory, &startup, &process);
    if (!started) {
        error = "cannot start " + m_exe + " (error " + std::to_string(::GetLastError()) + ")";
        closeAll();
        return false;
    }
    ::CloseHandle(process.hThread);

    m_process = process.hProcess;
    m_stdin = inWrite;
    m_stdout = outRead;
    m_stderr = errRead;
    // These three belong to the child now.
    inWrite = nullptr;
    outRead = nullptr;
    errRead = nullptr;
    closeAll();
    return true;
}

bool Session::connectPipe(const std::string& name, StartResult& result, std::string& error) {
    result = StartResult{};
    m_attach = true;
    std::string pipeName = name;
    if (pipeName.rfind("\\\\.\\pipe\\", 0) != 0) {
        pipeName = "\\\\.\\pipe\\" + pipeName;
    }
    HANDLE client = INVALID_HANDLE_VALUE;
    DWORD lastError = 0;
    // The program may still be starting; retry for a few seconds before giving up.
    for (int attempt = 0; attempt < 300; ++attempt) {
        client = ::CreateFileA(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (client != INVALID_HANDLE_VALUE) {
            break;
        }
        lastError = ::GetLastError();
        if (lastError != ERROR_FILE_NOT_FOUND && lastError != ERROR_PIPE_BUSY) {
            error = "cannot connect to '" + pipeName + "' (error " + std::to_string(lastError) +
                    ")";
            return false;
        }
        if (lastError == ERROR_PIPE_BUSY) {
            ::WaitNamedPipeA(pipeName.c_str(), 50);
        }
        ::Sleep(20);
    }
    if (client == INVALID_HANDLE_VALUE) {
        error = "no program is waiting for a debugger on '" + pipeName + "'";
        return false;
    }
    HANDLE readHandle = nullptr;
    HANDLE writeHandle = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), client, ::GetCurrentProcess(), &readHandle, 0,
                           FALSE, DUPLICATE_SAME_ACCESS) ||
        !::DuplicateHandle(::GetCurrentProcess(), client, ::GetCurrentProcess(), &writeHandle, 0,
                           FALSE, DUPLICATE_SAME_ACCESS)) {
        error = "cannot duplicate the debugger pipe handle";
        ::CloseHandle(client);
        return false;
    }
    ::CloseHandle(client);
    m_stdout = readHandle;
    m_stdin = writeHandle;
    waitLoop();
    result.text = takeLines();
    if (m_atPrompt) {
        result.hasPrompt = true;
        result.stop = takeStop();
    } else {
        result.exited = true;
        result.exitCode = m_exitCode;
        result.stop = takeStop();
    }
    return true;
}

void Session::writeChild(const std::string& text) {
    if (m_stdin == nullptr) {
        return;
    }
    DWORD written = 0;
    if (!::WriteFile(m_stdin, text.data(), static_cast<DWORD>(text.size()), &written, nullptr)) {
        ::CloseHandle(m_stdin);
        m_stdin = nullptr;
    }
}

void Session::killProcess() {
    if (m_stdin != nullptr) {
        ::CloseHandle(m_stdin);
        m_stdin = nullptr;
    }
    if (m_stdout != nullptr) {
        ::CloseHandle(m_stdout);
        m_stdout = nullptr;
    }
    if (m_stderr != nullptr) {
        ::CloseHandle(m_stderr);
        m_stderr = nullptr;
    }
    if (m_process != nullptr) {
        if (::WaitForSingleObject(m_process, 0) == WAIT_TIMEOUT) {
            ::TerminateProcess(m_process, 1);
        }
        ::WaitForSingleObject(m_process, 2000);
        ::CloseHandle(m_process);
        m_process = nullptr;
    }
    m_exited = true;
}

bool Session::pumpOnce() {
    bool worked = readPipe(m_stdout, false);
    worked = readPipe(m_stderr, true) || worked;
    return worked;
}

bool Session::readPipe(HANDLE& handle, bool isStderr) {
    if (handle == nullptr) {
        return false;
    }
    DWORD available = 0;
    if (!::PeekNamedPipe(handle, nullptr, 0, nullptr, &available, nullptr)) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED) {
            ::CloseHandle(handle);
            handle = nullptr;
            return true;
        }
        return false;
    }
    if (available == 0) {
        return false;
    }

    char buffer[4096];
    const DWORD want =
        available < sizeof(buffer) ? available : static_cast<DWORD>(sizeof(buffer));
    DWORD got = 0;
    if (!::ReadFile(handle, buffer, want, &got, nullptr) || got == 0) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED) {
            ::CloseHandle(handle);
            handle = nullptr;
            return true;
        }
        return false;
    }
    if (isStderr) {
        emitOutput(std::string(buffer, got));
    } else {
        feed(std::string(buffer, got));
    }
    return true;
}

#else //  POSIX

bool Session::spawnProcess(const std::vector<std::string>& args, std::string& error) {
    int inPipe[2] = {-1, -1};
    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    auto closeAll = [&]() {
        for (int* fd : {&inPipe[0], &inPipe[1], &outPipe[0], &outPipe[1], &errPipe[0],
                        &errPipe[1]}) {
            if (*fd >= 0) {
                ::close(*fd);
                *fd = -1;
            }
        }
    };

    if (::pipe(inPipe) != 0 || ::pipe(outPipe) != 0 || ::pipe(errPipe) != 0) {
        error = "cannot create pipes";
        closeAll();
        return false;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        error = "cannot fork";
        closeAll();
        return false;
    }
    if (pid == 0) {
        ::dup2(inPipe[0], STDIN_FILENO);
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(errPipe[1], STDERR_FILENO);
        for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1], errPipe[0], errPipe[1]}) {
            if (fd > STDERR_FILENO) {
                ::close(fd);
            }
        }
        if (!m_cwd.empty() && ::chdir(m_cwd.c_str()) != 0) {
            ::_exit(127);
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const std::string& arg : args) {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }

    ::close(inPipe[0]);
    ::close(outPipe[1]);
    ::close(errPipe[1]);

    // Non-blocking reads so a poll that says "readable" never blocks on a
    // second read when the first drained the buffer.
    for (int fd : {outPipe[0], errPipe[0]}) {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
    }

    m_pid = pid;
    m_stdin = inPipe[1];
    m_stdout = outPipe[0];
    m_stderr = errPipe[0];
    return true;
}

bool Session::connectPipe(const std::string& name, StartResult& result, std::string& error) {
    result = StartResult{};
    m_attach = true;
    std::string path = name;
    if (path.empty() || (path[0] != '/' && path[0] != '.')) {
        path = "/tmp/" + name + ".sock";
    }
    int client = -1;
    for (int attempt = 0; attempt < 300; ++attempt) {
        client = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (client < 0) {
            error = "cannot create a socket";
            return false;
        }
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        if (path.size() >= sizeof(address.sun_path)) {
            ::close(client);
            error = "the debugger socket path is too long";
            return false;
        }
        std::snprintf(address.sun_path, sizeof(address.sun_path), "%s", path.c_str());
        if (::connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
            break;
        }
        ::close(client);
        client = -1;
        ::usleep(20000);
    }
    if (client < 0) {
        error = "no program is waiting for a debugger on '" + path + "'";
        return false;
    }
    const int writeFd = ::dup(client);
    if (writeFd < 0) {
        ::close(client);
        error = "cannot duplicate the debugger socket";
        return false;
    }
    const int flags = ::fcntl(client, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(client, F_SETFL, flags | O_NONBLOCK);
    }
    m_stdout = client;
    m_stdin = writeFd;
    waitLoop();
    result.text = takeLines();
    if (m_atPrompt) {
        result.hasPrompt = true;
        result.stop = takeStop();
    } else {
        result.exited = true;
        result.exitCode = m_exitCode;
        result.stop = takeStop();
    }
    return true;
}

void Session::writeChild(const std::string& text) {
    if (m_stdin < 0) {
        return;
    }
    std::size_t offset = 0;
    while (offset < text.size()) {
        const ssize_t written = ::write(m_stdin, text.data() + offset, text.size() - offset);
        if (written > 0) {
            offset += static_cast<std::size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        ::close(m_stdin);
        m_stdin = -1;
        return;
    }
}

void Session::killProcess() {
    if (m_stdin >= 0) {
        ::close(m_stdin);
        m_stdin = -1;
    }
    if (m_stdout >= 0) {
        ::close(m_stdout);
        m_stdout = -1;
    }
    if (m_stderr >= 0) {
        ::close(m_stderr);
        m_stderr = -1;
    }
    if (m_pid > 0) {
        ::kill(m_pid, SIGKILL);
        ::waitpid(m_pid, nullptr, 0);
        m_pid = -1;
    }
    m_exited = true;
}

bool Session::pumpOnce() {
    struct pollfd fds[2];
    int nfds = 0;
    int outIndex = -1;
    int errIndex = -1;
    if (m_stdout >= 0) {
        fds[nfds] = {m_stdout, POLLIN, 0};
        outIndex = nfds++;
    }
    if (m_stderr >= 0) {
        fds[nfds] = {m_stderr, POLLIN, 0};
        errIndex = nfds++;
    }
    if (nfds == 0) {
        return false;
    }
    const int ready = ::poll(fds, static_cast<nfds_t>(nfds), 0);
    if (ready <= 0) {
        return false;
    }
    bool worked = false;
    if (outIndex >= 0 && fds[outIndex].revents != 0) {
        worked = drainFd(m_stdout, false) || worked;
    }
    if (errIndex >= 0 && fds[errIndex].revents != 0) {
        worked = drainFd(m_stderr, true) || worked;
    }
    return worked;
}

bool Session::drainFd(int& fd, bool isStderr) {
    bool worked = false;
    char buffer[4096];
    for (;;) {
        const ssize_t got = ::read(fd, buffer, sizeof(buffer));
        if (got > 0) {
            worked = true;
            if (isStderr) {
                emitOutput(std::string(buffer, static_cast<std::size_t>(got)));
            } else {
                feed(std::string(buffer, static_cast<std::size_t>(got)));
            }
            continue;
        }
        if (got == 0) {
            ::close(fd);
            fd = -1;
            return true;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return worked;
        }
        ::close(fd);
        fd = -1;
        return true;
    }
}

#endif //  _WIN32

//===--- the adapter -------------------------------------------------------===//

struct Breakpoint {
    long long id = 0;
    long long line = 0;
    bool verified = true;
    std::string message;
};

struct LocalValue {
    std::string name;
    std::string value;
};

/// Parses the `  name = value` lines of an adb `locals` listing. Header lines
/// (`== locals main ==`) and notes in parentheses are skipped.
std::vector<LocalValue> parseLocals(const std::string& text) {
    std::vector<LocalValue> values;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        const std::string trimmed = trimmedText(line);
        if (trimmed.empty() || trimmed.rfind("==", 0) == 0 || trimmed.front() == '(') {
            continue;
        }
        const std::size_t equals = trimmed.find(" = ");
        if (equals == std::string::npos) {
            continue;
        }
        LocalValue value;
        value.name = trimmed.substr(0, equals);
        value.value = trimmed.substr(equals + 3);
        values.push_back(std::move(value));
    }
    return values;
}

/// One DAP session: requests in, responses and events out.
class Adapter {
public:
    Adapter(std::ostream& out, std::string cwd)
        : m_out(out), m_cwd(std::move(cwd)), m_acvm(resolveAcvmExecutable()) {}

    void handle(const Json& request);
    void inputClosed();
    bool disposed() const { return m_disposed; }
    /// True while the program runs between a resume and the next stop/exit.
    bool running() const { return m_running; }
    /// Non-blocking pump of the debugger session; emits stopped/exited/terminated.
    void pollSession();

private:
    void event(const std::string& name, const Json& body);
    void respond(const Json& request);
    void respond(const Json& request, const Json& body);
    void fail(const Json& request, const std::string& message);
    void output(const std::string& text, const std::string& category = "stdout");

    void onInitialize(const Json& request);
    void onLaunch(const Json& request);
    void onAttach(const Json& request);
    void onSetBreakpoints(const Json& request);
    void onSetExceptionBreakpoints(const Json& request);
    void onConfigurationDone(const Json& request);
    void onThreads(const Json& request);
    void onStackTrace(const Json& request);
    void onScopes(const Json& request);
    void onVariables(const Json& request);
    void onContinue(const Json& request);
    void onNext(const Json& request);
    void onStepIn(const Json& request);
    void onStepOut(const Json& request);
    void onPause(const Json& request);
    void onEvaluate(const Json& request);
    void onDisconnect(const Json& request);
    void onTerminate(const Json& request);

    std::string program() const;
    std::string sessionCwd() const;
    std::string level() const;
    bool stopOnEntry() const;
    std::vector<std::string> configArgs() const;

    void loadCodeLines();
    Breakpoint makeBreakpoint(long long line);
    void storeBreakpoints(const std::string& file, std::vector<Breakpoint> list);
    std::vector<std::string> breakpointSpecs(const std::string& program) const;
    void syncBreakpointsLive();
    void pushBreakpoints();

    void startSession();
    void resume(const std::string& command, const std::string& reason, const Json& request);
    void onStop(const StopInfo& stop, const std::string& reason);
    std::vector<Frame> framesFor(long long startFrame, long long levels);
    const Frame* frameAt(long long frameId) const;
    std::string sourcePath(const std::string& base) const;
    void shutdown();

    static std::string resolveAcvmExecutable();
    Json exitCodeBody(int exitCode) const;

    std::ostream& m_out;
    std::string m_cwd;
    std::string m_acvm;

    long long m_seq = 1;
    Json m_config = Json::object();
    bool m_started = false;
    bool m_disposed = false;

    //  Running state: set when a resume command is written, cleared when the
    //  session reports a stop or exit. Pause is a request against this state.
    bool m_running = false;
    bool m_pauseRequested = false;
    bool m_breakpointsDirty = false;
    std::string m_resumeReason = "breakpoint";
    //  Attach mode connects to a program waiting on `--adb-listen <pipe>`.
    bool m_attach = false;
    std::string m_attachPipe;

    std::unique_ptr<Session> m_session;

    std::vector<std::pair<std::string, std::vector<Breakpoint>>> m_breakpoints;
    long long m_nextBreakpointId = 1;

    // Lines of the program file that own at least one instruction. `m_codeLinesLoaded`
    // is false when the program does not compile, which leaves breakpoints
    // verified rather than greying everything out on a file the session is about
    // to report diagnostics for anyway.
    std::set<long long> m_codeLines;
    bool m_codeLinesLoaded = false;
    std::string m_codeLinesLevel;

    bool m_hasLastStop = false;
    StopInfo m_lastStop;
    std::vector<Frame> m_frames;
    bool m_framesValid = false;
};

std::string Adapter::resolveAcvmExecutable() {
    const char* environment = std::getenv("AXIOM_ACVM");
    if (environment != nullptr && environment[0] != '\0') {
        return environment;
    }
    const std::string self = vmExecutablePath();
    if (!self.empty()) {
        return self;
    }
#ifdef _WIN32
    return "acvm.exe";
#else
    return "acvm";
#endif
}

//===--- outgoing ----------------------------------------------------------===//

void writeDapMessage(std::ostream& out, const Json& message) {
    const std::string json = message.dump();
    out << "Content-Length: " << json.size() << "\r\n\r\n" << json;
    out.flush();
}

void Adapter::event(const std::string& name, const Json& body) {
    Json message = Json::object();
    message.set("seq", Json::integer(m_seq++));
    message.set("type", Json::string("event"));
    message.set("event", Json::string(name));
    message.set("body", body);
    writeDapMessage(m_out, message);
}

void Adapter::respond(const Json& request) {
    Json message = Json::object();
    message.set("seq", Json::integer(m_seq++));
    message.set("type", Json::string("response"));
    message.set("request_seq", Json::integer(request.intAt("seq", 0)));
    message.set("success", Json::boolean(true));
    message.set("command", Json::string(request.stringAt("command")));
    writeDapMessage(m_out, message);
}

void Adapter::respond(const Json& request, const Json& body) {
    Json message = Json::object();
    message.set("seq", Json::integer(m_seq++));
    message.set("type", Json::string("response"));
    message.set("request_seq", Json::integer(request.intAt("seq", 0)));
    message.set("success", Json::boolean(true));
    message.set("command", Json::string(request.stringAt("command")));
    message.set("body", body);
    writeDapMessage(m_out, message);
}

void Adapter::fail(const Json& request, const std::string& message) {
    Json response = Json::object();
    response.set("seq", Json::integer(m_seq++));
    response.set("type", Json::string("response"));
    response.set("request_seq", Json::integer(request.intAt("seq", 0)));
    response.set("success", Json::boolean(false));
    response.set("command", Json::string(request.stringAt("command")));
    response.set("message", Json::string(message));
    writeDapMessage(m_out, response);
}

void Adapter::output(const std::string& text, const std::string& category) {
    if (text.empty()) {
        return;
    }
    Json body = Json::object();
    body.set("category", Json::string(category));
    body.set("output", Json::string(stripAdbPrompt(text)));
    event("output", body);
}

Json Adapter::exitCodeBody(int exitCode) const {
    Json body = Json::object();
    body.set("exitCode", Json::integer(exitCode));
    return body;
}

//===--- dispatch ----------------------------------------------------------===//

void Adapter::handle(const Json& request) {
    if (request.stringAt("type") != "request") {
        return;
    }
    const std::string command = request.stringAt("command");
    try {
        if (command == "initialize") {
            onInitialize(request);
        } else if (command == "launch") {
            onLaunch(request);
        } else if (command == "attach") {
            onAttach(request);
        } else if (command == "setBreakpoints") {
            onSetBreakpoints(request);
        } else if (command == "setExceptionBreakpoints") {
            onSetExceptionBreakpoints(request);
        } else if (command == "configurationDone") {
            onConfigurationDone(request);
        } else if (command == "threads") {
            onThreads(request);
        } else if (command == "stackTrace") {
            onStackTrace(request);
        } else if (command == "scopes") {
            onScopes(request);
        } else if (command == "variables") {
            onVariables(request);
        } else if (command == "continue") {
            onContinue(request);
        } else if (command == "next") {
            onNext(request);
        } else if (command == "stepIn") {
            onStepIn(request);
        } else if (command == "stepOut") {
            onStepOut(request);
        } else if (command == "pause") {
            onPause(request);
        } else if (command == "evaluate") {
            onEvaluate(request);
        } else if (command == "disconnect") {
            onDisconnect(request);
        } else if (command == "terminate") {
            onTerminate(request);
        } else {
            // `supportsX: false` is answered with a plain success, the way every
            // adapter does: an error would light up the UI for a request the
            // client was told not to make.
            Json body = Json::object();
            respond(request, body);
        }
    } catch (const std::exception& error) {
        fail(request, error.what());
    }
}

//===--- requests ----------------------------------------------------------===//

void Adapter::onInitialize(const Json& request) {
    Json body = Json::object();
    body.set("supportsConfigurationDoneRequest", Json::boolean(true));
    body.set("supportsFunctionBreakpoints", Json::boolean(false));
    body.set("supportsConditionalBreakpoints", Json::boolean(false));
    body.set("supportsHitConditionalBreakpoints", Json::boolean(false));
    body.set("supportsEvaluateForHovers", Json::boolean(true));
    body.set("supportsSetVariable", Json::boolean(false));
    body.set("supportsTerminateRequest", Json::boolean(true));
    body.set("supportsRestartRequest", Json::boolean(false));
    body.set("supportsStepBack", Json::boolean(false));
    body.set("exceptionBreakpointFilters", Json::array());
    body.set("completionTriggerCharacters", Json::array());
    respond(request, body);
}

void Adapter::onLaunch(const Json& request) {
    const Json* arguments = request.find("arguments");
    m_config = arguments != nullptr && arguments->isObject() ? *arguments : Json::object();
    if (m_config.stringAt("program").empty()) {
        fail(request, "launch: \"program\" is required");
        return;
    }
    respond(request);
    // The editor sends setBreakpoints and configurationDone only after this
    // event, which is why the session cannot be started here: the breakpoints
    // would not exist yet.
    event("initialized", Json::object());
}

void Adapter::onAttach(const Json& request) {
    const Json* arguments = request.find("arguments");
    m_config = arguments != nullptr && arguments->isObject() ? *arguments : Json::object();
    if (m_config.stringAt("program").empty()) {
        fail(request, "attach: \"program\" is required");
        return;
    }
    const std::string pipeName = m_config.stringAt("pipe");
    if (pipeName.empty()) {
        fail(request, "attach: \"pipe\" is required (the name given to `acvm run --adb-listen`)");
        return;
    }
    m_attach = true;
    m_attachPipe = pipeName;
    respond(request);
    // Same handshake as launch: breakpoints and configurationDone follow, and
    // the session connects when configurationDone arrives.
    event("initialized", Json::object());
}

void Adapter::onSetBreakpoints(const Json& request) {
    std::string file;
    const Json* arguments = request.find("arguments");
    if (arguments != nullptr && arguments->isObject()) {
        const Json* source = arguments->find("source");
        if (source != nullptr && source->isObject()) {
            file = source->stringAt("path");
        }
    }
    if (file.empty()) {
        fail(request, "setBreakpoints: no source path");
        return;
    }

    loadCodeLines();

    std::vector<Breakpoint> list;
    const Json* breakpoints =
        arguments != nullptr && arguments->isObject() ? arguments->find("breakpoints") : nullptr;
    const Json* lines =
        arguments != nullptr && arguments->isObject() ? arguments->find("lines") : nullptr;
    if (breakpoints != nullptr && breakpoints->isArray()) {
        for (const Json& entry : breakpoints->items()) {
            long long line = 0;
            if (entry.isNumber()) {
                line = entry.intValue();
            } else if (entry.isObject()) {
                line = entry.intAt("line", 0);
            }
            list.push_back(makeBreakpoint(line));
        }
    } else if (lines != nullptr && lines->isArray()) {
        for (const Json& entry : lines->items()) {
            list.push_back(makeBreakpoint(entry.isNumber() ? entry.intValue() : 0));
        }
    }

    Json reported = Json::array();
    for (const Breakpoint& breakpoint : list) {
        Json item = Json::object();
        item.set("id", Json::integer(breakpoint.id));
        item.set("verified", Json::boolean(breakpoint.verified));
        item.set("line", Json::integer(breakpoint.line));
        if (!breakpoint.verified) {
            item.set("message", Json::string(breakpoint.message));
        }
        reported.push(std::move(item));
    }

    storeBreakpoints(file, std::move(list));
    Json body = Json::object();
    body.set("breakpoints", std::move(reported));
    respond(request, body);

    // Breakpoints added after the program started are set through the REPL;
    // the ones that existed at launch came in on the command line. While the
    // program is running the REPL is not listening, so the new set is pushed
    // when it next stops.
    if (m_started) {
        if (m_running) {
            m_breakpointsDirty = true;
        } else {
            syncBreakpointsLive();
        }
    }
}

void Adapter::onSetExceptionBreakpoints(const Json& request) {
    Json body = Json::object();
    body.set("breakpoints", Json::array());
    respond(request, body);
}

void Adapter::onConfigurationDone(const Json& request) {
    respond(request);
    startSession();
}

void Adapter::onThreads(const Json& request) {
    Json thread = Json::object();
    thread.set("id", Json::integer(kThreadId));
    thread.set("name", Json::string("program"));
    Json threads = Json::array();
    threads.push(std::move(thread));
    Json body = Json::object();
    body.set("threads", std::move(threads));
    respond(request, body);
}

void Adapter::onStackTrace(const Json& request) {
    const Json* arguments = request.find("arguments");
    long long startFrame = 0;
    long long levels = 0;
    if (arguments != nullptr && arguments->isObject()) {
        startFrame = arguments->intAt("startFrame", 0);
        levels = arguments->intAt("levels", 0);
    }
    if (startFrame < 0) {
        startFrame = 0;
    }

    const std::vector<Frame> frames = framesFor(startFrame, levels);
    Json stackFrames = Json::array();
    for (const Frame& frame : frames) {
        Json item = Json::object();
        item.set("id", Json::integer(frame.index + 1));
        if (frame.hasFile) {
            item.set("name", Json::string(frame.function + "  (" + frame.file + ":" +
                                          std::to_string(frame.line) + ")"));
        } else {
            item.set("name", Json::string(frame.function + "  (no source, ip " +
                                          std::to_string(frame.offset) + ")"));
        }
        item.set("line", Json::integer(frame.line > 0 ? frame.line : 1));
        item.set("column", Json::integer(1));
        if (frame.hasFile) {
            Json source = Json::object();
            source.set("name", Json::string(frame.file));
            source.set("path", Json::string(sourcePath(frame.file)));
            item.set("source", std::move(source));
        }
        item.set("instructionPointerReference",
                 Json::string(frame.function + "+" + std::to_string(frame.offset)));
        stackFrames.push(std::move(item));
    }

    Json body = Json::object();
    body.set("stackFrames", std::move(stackFrames));
    body.set("totalFrames", Json::integer(static_cast<long long>(frames.size())));
    respond(request, body);
}

void Adapter::onScopes(const Json& request) {
    const Json* arguments = request.find("arguments");
    const long long frameId =
        arguments != nullptr && arguments->isObject() ? arguments->intAt("frameId", 0) : 0;
    Json scope = Json::object();
    scope.set("name", Json::string("Locals"));
    // The frame id doubles as the variables reference; `variables` maps it back
    // to the frame the debugger is asked about (`locals <frameFromTop>`).
    scope.set("variablesReference", Json::integer(frameId > 0 ? frameId : 1));
    scope.set("expensive", Json::boolean(false));
    Json scopes = Json::array();
    scopes.push(std::move(scope));
    Json body = Json::object();
    body.set("scopes", std::move(scopes));
    respond(request, body);
}

void Adapter::onVariables(const Json& request) {
    if (!m_session || m_running) {
        fail(request, m_running ? "the program is running" : "the program is not running");
        return;
    }
    const Json* arguments = request.find("arguments");
    const long long reference =
        arguments != nullptr && arguments->isObject()
            ? arguments->intAt("variablesReference", 0)
            : 0;
    const long long frameFromTop = reference > 0 ? reference - 1 : 0;

    SendResult result;
    if (!m_session->sendSilent("locals " + std::to_string(frameFromTop), result) ||
        result.exited) {
        fail(request, "the debug session has ended");
        return;
    }

    Json variables = Json::array();
    for (const LocalValue& local : parseLocals(result.text)) {
        Json item = Json::object();
        item.set("name", Json::string(local.name));
        item.set("value", Json::string(local.value));
        item.set("type", Json::string("local"));
        item.set("variablesReference", Json::integer(0));
        variables.push(std::move(item));
    }

    Json body = Json::object();
    body.set("variables", std::move(variables));
    respond(request, body);
}

void Adapter::onContinue(const Json& request) {
    resume("c", "breakpoint", request);
}

void Adapter::onNext(const Json& request) {
    // Source-line granularity: a statement compiles to several instructions and
    // the debugger should stop on the next line, not the next instruction.
    const bool onLine = m_lastStop.hasFile && m_lastStop.line > 0;
    resume(onLine ? "until" : "n", "step", request);
}

void Adapter::onStepIn(const Json& request) {
    const bool onLine = m_lastStop.hasFile && m_lastStop.line > 0;
    resume(onLine ? "into" : "s", "step", request);
}

void Adapter::onStepOut(const Json& request) {
    resume("finish", "step", request);
}

void Adapter::onPause(const Json& request) {
    if (!m_session) {
        fail(request, "the program is not running");
        return;
    }
    if (!m_running) {
        // Already stopped: nothing to interrupt.
        respond(request);
        return;
    }
    m_pauseRequested = true;
    m_session->requestPause();
    respond(request);
}

void Adapter::onEvaluate(const Json& request) {
    if (!m_session || m_running) {
        fail(request, m_running ? "the program is running" : "the program is not running");
        return;
    }
    const Json* arguments = request.find("arguments");
    const std::string expression =
        arguments != nullptr && arguments->isObject()
            ? trimmedText(arguments->stringAt("expression"))
            : std::string();
    const long long frameId =
        arguments != nullptr && arguments->isObject() ? arguments->intAt("frameId", 1) : 1;
    if (expression.empty()) {
        fail(request, "evaluate: no expression given");
        return;
    }
    const long long frameFromTop = frameId > 0 ? frameId - 1 : 0;
    SendResult result;
    if (!m_session->sendSilent("locals " + std::to_string(frameFromTop), result) ||
        result.exited) {
        fail(request, "the debug session has ended");
        return;
    }
    for (const LocalValue& local : parseLocals(result.text)) {
        if (local.name == expression) {
            Json body = Json::object();
            body.set("result", Json::string(local.value));
            body.set("type", Json::string("local"));
            body.set("variablesReference", Json::integer(0));
            respond(request, body);
            return;
        }
    }
    fail(request, "unknown variable '" + expression + "'");
}

void Adapter::onDisconnect(const Json& request) {
    respond(request);
    shutdown();
}

void Adapter::onTerminate(const Json& request) {
    respond(request);
    shutdown();
}

//===--- the session ------------------------------------------------------===//

std::string Adapter::program() const {
    const std::string configured = m_config.stringAt("program");
    if (configured.empty()) {
        return configured;
    }
    const fs::path path(configured);
    if (path.is_absolute()) {
        // Keep the spelling the client sent: it is compared against the source
        // paths later.
        return configured;
    }
    std::string base = m_config.stringAt("cwd");
    if (base.empty()) {
        base = m_cwd;
    }
    if (base.empty()) {
        return configured;
    }
    return (fs::path(base) / path).lexically_normal().string();
}

std::string Adapter::sessionCwd() const {
    const std::string configured = m_config.stringAt("cwd");
    return configured.empty() ? m_cwd : configured;
}

std::string Adapter::level() const {
    const std::string configured = m_config.stringAt("optimization");
    return configured.empty() ? "-O0" : configured;
}

bool Adapter::stopOnEntry() const {
    const Json* value = m_config.find("stopOnEntry");
    return value != nullptr && value->isBool() && value->boolValue();
}

std::vector<std::string> Adapter::configArgs() const {
    std::vector<std::string> out;
    const Json* args = m_config.find("args");
    if (args != nullptr && args->isArray()) {
        for (const Json& item : args->items()) {
            if (item.isString()) {
                out.push_back(item.stringValue());
            }
        }
    }
    return out;
}

Breakpoint Adapter::makeBreakpoint(long long line) {
    Breakpoint breakpoint;
    breakpoint.id = m_nextBreakpointId++;
    breakpoint.line = line;
    if (m_codeLinesLoaded && m_codeLines.find(line) == m_codeLines.end()) {
        breakpoint.verified = false;
        breakpoint.message = "no bytecode is attributed to this line at " + m_codeLinesLevel +
                             ": a declaration, a brace or a comment has no instructions, and a "
                             "breakpoint there can never fire";
    }
    return breakpoint;
}

void Adapter::storeBreakpoints(const std::string& file, std::vector<Breakpoint> list) {
    for (auto& entry : m_breakpoints) {
        if (entry.first == file) {
            entry.second = std::move(list);
            return;
        }
    }
    m_breakpoints.emplace_back(file, std::move(list));
}

std::vector<std::string> Adapter::breakpointSpecs(const std::string& programPath) const {
    std::vector<std::string> specs;
    const std::string base = basenameOf(programPath);
    for (const auto& entry : m_breakpoints) {
        for (const Breakpoint& breakpoint : entry.second) {
            if (breakpoint.verified) {
                specs.push_back(base + ":" + std::to_string(breakpoint.line));
            }
        }
    }
    return specs;
}

/// Compiles the program once to learn which lines own instructions.
///
/// The listing used to be produced by spawning `acvm ir` and parsing its text.
/// Compiling in process gives the same line table without a second process and
/// without a text format in between: the compiler is already loaded here, and
/// the line table is what `ir` prints. The level is the session's level,
/// because `-O0` and `-O2` do not agree about which lines still have code.
void Adapter::loadCodeLines() {
    if (m_codeLinesLoaded) {
        return;
    }
    const std::string levelName = level();
    const std::string programPath = program();
    const std::string programBase = basenameOf(programPath);
    m_codeLinesLevel = levelName;

    OptLevel optimize = OptLevel::O0;
    if (levelName == "-O0") {
        optimize = OptLevel::O0;
    } else if (levelName == "-O1") {
        optimize = OptLevel::O1;
    } else if (levelName == "-O2") {
        optimize = OptLevel::O2;
    } else if (levelName == "-O3") {
        optimize = OptLevel::O3;
    } else if (levelName == "-O4") {
        optimize = OptLevel::O4;
    } else {
        // Not a level `acvm` accepts; the session will fail to start with the
        // compiler's own message, so there is no line table to verify against.
        return;
    }

    DriverOptions options;
    options.optimize = optimize;
    std::ostringstream sinkOut;
    std::ostringstream sinkErr;
    Driver driver(sinkOut, sinkErr);
    Module module;
    if (!driver.compile(programPath, module, options)) {
        // A program that does not compile has no line table; the session will
        // report the compiler's diagnostics instead, so declare nothing rather
        // than greying everything out.
        return;
    }

    std::set<long long> lines;
    for (const Function& function : module.functions) {
        for (std::size_t i = 0; i < function.code.size(); ++i) {
            const SourceLine at = function.lineAt(i);
            if (!at.isValid() || at.file >= module.sourceFiles.size()) {
                continue;
            }
            if (basenameOf(module.sourceFiles[at.file]) == programBase) {
                lines.insert(static_cast<long long>(at.line));
            }
        }
    }
    m_codeLines = std::move(lines);
    m_codeLinesLoaded = true;
}

void Adapter::startSession() {
    if (m_session || m_disposed) {
        return;
    }

    const std::string programPath = program();
    loadCodeLines();

    m_session = std::make_unique<Session>(m_acvm, sessionCwd(), true);
    Session* session = m_session.get();
    session->setOutputHandler([this](const std::string& text) { this->output(text); });

    const std::vector<std::string> specs = breakpointSpecs(programPath);
    const std::vector<std::string> extra = configArgs();
    m_started = true;

    StartResult entry;
    std::string spawnError;
    const bool started = m_attach ? session->connectPipe(m_attachPipe, entry, spawnError)
                                  : session->start(programPath, specs, extra, level(), entry,
                                                   spawnError);
    if (!started) {
        output("could not " + std::string(m_attach ? "attach to " : "start ") +
                   (m_attach ? m_attachPipe : m_acvm) + ": " + spawnError + "\n",
               "stderr");
        m_session.reset();
        event("terminated", Json::object());
        return;
    }

    if (!entry.hasPrompt || !entry.stop.valid) {
        // The program never reached a prompt: usually a compile error, whose
        // diagnostics arrived through the stderr handler above.
        output("the program exited with code " + std::to_string(entry.exitCode) +
                   " before reaching a debugger prompt\n",
               "stderr");
        m_session.reset();
        event("exited", exitCodeBody(entry.exitCode));
        event("terminated", Json::object());
        return;
    }

    if (m_attach) {
        // The attached program is parked at its entry prompt, and its command
        // line never saw the client's breakpoints. Push them now, through the
        // same delete-all-then-set path a live update uses.
        m_lastStop = entry.stop;
        m_hasLastStop = true;
        pushBreakpoints();
    }

    // Absent means "run". Stopping at the entry point is what a breakpoint
    // already does on the line the user cares about, and a session that parks
    // on line 2 before running anything looks, from the outside, like a
    // program that produced no output.
    if (stopOnEntry() || entry.stop.hasBreakpoint) {
        onStop(entry.stop, entry.stop.hasBreakpoint ? "breakpoint" : "entry");
        return;
    }

    // Run to the first breakpoint without stopping at the entry point. The
    // resume is asynchronous: the stop arrives later through pollSession, so
    // requests such as `pause` are still answered while the program runs.
    m_resumeReason = "breakpoint";
    m_pauseRequested = false;
    m_running = true;
    if (!session->sendAsync("c")) {
        m_running = false;
        m_session.reset();
        event("exited", exitCodeBody(-1));
        event("terminated", Json::object());
        return;
    }
}

void Adapter::resume(const std::string& command, const std::string& reason, const Json& request) {
    if (!m_session) {
        fail(request, "the program is not running");
        return;
    }
    if (m_running) {
        fail(request, "the program is already running");
        return;
    }

    m_running = true;
    m_resumeReason = reason;
    m_pauseRequested = false;
    m_framesValid = false;
    const bool sent = m_session->sendAsync(command);
    respond(request);
    if (!sent) {
        m_running = false;
        m_session.reset();
        event("exited", exitCodeBody(-1));
        event("terminated", Json::object());
        return;
    }
    Json continued = Json::object();
    continued.set("threadId", Json::integer(kThreadId));
    continued.set("allThreadsContinued", Json::boolean(true));
    event("continued", continued);
}

void Adapter::pollSession() {
    if (!m_session || !m_running) {
        return;
    }
    SendResult result;
    const Session::Poll status = m_session->poll(result);
    if (status == Session::Poll::Running) {
        return;
    }
    m_running = false;
    const bool attach = m_session->attachMode();
    if (status == Session::Poll::Exited) {
        const int exitCode = result.exitCode;
        m_session.reset();
        m_pauseRequested = false;
        // A closed attach pipe means the debugger lost the program, not that
        // the program exited under it: report the session end without an exit code.
        if (!attach) {
            event("exited", exitCodeBody(exitCode));
        }
        event("terminated", Json::object());
        return;
    }
    std::string reason = m_resumeReason;
    if (m_pauseRequested) {
        reason = "pause";
        m_pauseRequested = false;
    }
    onStop(result.stop, reason);
}

void Adapter::onStop(const StopInfo& stop, const std::string& reason) {
    if (!stop.valid) {
        m_hasLastStop = false;
        return;
    }

    m_lastStop = stop;
    m_hasLastStop = true;
    m_frames.clear();
    m_framesValid = false;

    // Breakpoints changed while the program was running take effect now.
    if (m_breakpointsDirty) {
        m_breakpointsDirty = false;
        syncBreakpointsLive();
    }

    std::string description;
    if (!stop.function.empty()) {
        description = stop.function;
    }
    if (stop.hasFile) {
        if (!description.empty()) {
            description += " at ";
        }
        description += stop.file + ":" + std::to_string(stop.line);
    }

    Json body = Json::object();
    body.set("reason",
             Json::string(stop.hasBreakpoint ? "breakpoint" : reason));
    body.set("description", Json::string(description));
    body.set("threadId", Json::integer(kThreadId));
    body.set("allThreadsStopped", Json::boolean(true));
    event("stopped", body);
}

/// Frames come from `bt`, which is one command, so this is done lazily and
/// cached until the next stop: the panel asks for it repeatedly while the
/// program sits still.
std::vector<Frame> Adapter::framesFor(long long startFrame, long long levels) {
    if (!m_hasLastStop) {
        return {};
    }

    if (!m_framesValid) {
        std::vector<Frame> parsed;
        if (m_session) {
            SendResult result;
            if (m_session->sendSilent("bt", result) && !result.exited) {
                parsed = parseBacktrace(result.text);
            }
        }
        if (parsed.empty()) {
            // A frame with no source position still has to be shown, and the
            // stop record has everything needed for the innermost one.
            Frame frame;
            frame.index = 0;
            frame.function = m_lastStop.function;
            frame.offset = m_lastStop.hasOffset ? m_lastStop.offset : 0;
            frame.hasFile = m_lastStop.hasFile;
            frame.file = m_lastStop.file;
            frame.line = m_lastStop.line;
            parsed.push_back(std::move(frame));
        }
        m_frames = std::move(parsed);
        m_framesValid = true;
    }

    const long long count = static_cast<long long>(m_frames.size());
    long long begin = startFrame;
    if (begin < 0) {
        begin = 0;
    }
    if (begin > count) {
        begin = count;
    }
    long long end = count;
    if (levels > 0 && begin + levels < count) {
        end = begin + levels;
    }
    std::vector<Frame> slice;
    slice.reserve(static_cast<std::size_t>(end - begin));
    for (long long i = begin; i < end; ++i) {
        slice.push_back(m_frames[static_cast<std::size_t>(i)]);
    }
    return slice;
}

const Frame* Adapter::frameAt(long long frameId) const {
    if (!m_framesValid) {
        return nullptr;
    }
    for (const Frame& frame : m_frames) {
        if (frame.index + 1 == frameId) {
            return &frame;
        }
    }
    return nullptr;
}

/// `bt` prints a base name (`pathTail`), so the full path has to be rebuilt.
std::string Adapter::sourcePath(const std::string& base) const {
    const std::string programPath = program();
    if (basenameOf(programPath) == base) {
        return programPath;
    }
    return (fs::path(programPath).parent_path() / base).string();
}

/// Pushes the current breakpoint set to a running program.
///
/// `adb` has no "replace" command, so this is delete-all then set each one.
/// The numbers therefore shift, which is why nothing here depends on them.
void Adapter::pushBreakpoints() {
    if (!m_session) {
        return;
    }
    const std::string base = basenameOf(program());
    SendResult deleted;
    if (!m_session->sendSilent("d", deleted) || deleted.exited) {
        return;
    }
    for (const auto& entry : m_breakpoints) {
        for (const Breakpoint& breakpoint : entry.second) {
            if (!breakpoint.verified) {
                continue;
            }
            SendResult set;
            if (!m_session->sendSilent("b " + base + ":" + std::to_string(breakpoint.line), set) ||
                set.exited) {
                return;
            }
        }
    }
}

void Adapter::syncBreakpointsLive() {
    if (!m_session || !m_hasLastStop) {
        return; //  mid-run; the next stop will pick them up through the client
    }
    pushBreakpoints();
}

void Adapter::shutdown() {
    m_disposed = true;
    m_running = false;
    if (m_session) {
        m_session->dispose();
        m_session.reset();
    }
    event("terminated", Json::object());
}

void Adapter::inputClosed() {
    if (!m_disposed) {
        shutdown();
    }
}

//===--- transport ---------------------------------------------------------===//

/// Reads one DAP message body from `in`.
///
/// `Content-Length` counts bytes, not characters, so the header is read against
/// the raw stream and the body is read as exactly that many bytes. Returns
/// false at end of input or on a truncated body; a header block without a
/// `Content-Length` is skipped, the way the JavaScript reader skipped it.
bool readDapBody(std::istream& in, std::string& body) {
    for (;;) {
        std::string header;
        while (header.size() < 4 ||
               header.compare(header.size() - 4, 4, "\r\n\r\n") != 0) {
            char c = 0;
            if (!in.get(c)) {
                return false;
            }
            header.push_back(c);
            if (header.size() > (1u << 20)) {
                return false;
            }
        }

        long long length = -1;
        std::size_t pos = 0;
        while (pos < header.size()) {
            // Case-insensitive search for "content-length".
            static const std::string key = "content-length:";
            std::size_t found = std::string::npos;
            for (std::size_t i = pos; i + key.size() <= header.size(); ++i) {
                bool same = true;
                for (std::size_t k = 0; k < key.size(); ++k) {
                    if (std::tolower(static_cast<unsigned char>(header[i + k])) != key[k]) {
                        same = false;
                        break;
                    }
                }
                if (same) {
                    found = i + key.size();
                    break;
                }
            }
            if (found == std::string::npos) {
                break;
            }
            std::size_t p = found;
            while (p < header.size() && (header[p] == ' ' || header[p] == '\t')) {
                ++p;
            }
            const std::size_t digitsStart = p;
            while (p < header.size() && header[p] >= '0' && header[p] <= '9') {
                ++p;
            }
            if (p > digitsStart) {
                long long parsed = 0;
                if (parseInteger(header.substr(digitsStart, p - digitsStart), parsed)) {
                    length = parsed;
                }
                break;
            }
            pos = found;
        }

        if (length < 0) {
            continue;
        }
        if (length > (1LL << 30)) {
            return false;
        }
        body.resize(static_cast<std::size_t>(length));
        if (length > 0 && !in.read(&body[0], static_cast<std::streamsize>(length))) {
            return false;
        }
        return true;
    }
}

} // namespace

int dap(std::istream& in, std::ostream& out) {
#ifndef _WIN32
    // A write to a child that has exited raises SIGPIPE, whose default action
    // ends this process. The session already treats a failed write as "the
    // child is gone"; it needs the chance to run.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    // stdout carries the protocol and nothing else. Nothing here prints to it
    // as text; flushing after every response is done by the writer.
    in.tie(nullptr);

    std::error_code cwdError;
    const fs::path cwd = fs::current_path(cwdError);
    Adapter adapter(out, cwdError ? std::string() : cwd.string());

    // Requests are read on a thread of their own so the main loop can keep
    // pumping the debuggee while the program runs. Without that, a `pause`
    // request would sit in the pipe until the program stopped by itself --
    // exactly the moment pause is supposed to avoid waiting for.
    struct RequestQueue {
        std::mutex mutex;
        std::condition_variable ready;
        std::deque<Json> messages;
        bool eof = false;
    } queue;

    std::thread reader([&in, &queue]() {
        for (;;) {
            std::string body;
            if (!readDapBody(in, body)) {
                break;
            }
            Json message;
            if (!Json::parse(body, message)) {
                continue; //  a malformed message is not worth killing the session over
            }
            {
                std::lock_guard<std::mutex> lock(queue.mutex);
                queue.messages.push_back(std::move(message));
            }
            queue.ready.notify_one();
        }
        {
            std::lock_guard<std::mutex> lock(queue.mutex);
            queue.eof = true;
        }
        queue.ready.notify_one();
    });
    reader.detach();

    while (!adapter.disposed()) {
        Json message;
        bool hasMessage = false;
        bool eof = false;
        {
            std::unique_lock<std::mutex> lock(queue.mutex);
            if (queue.messages.empty() && !queue.eof) {
                if (adapter.running()) {
                    // Short waits while running: the debuggee's pipes are polled
                    // in between, so a stop is noticed within a couple of ms.
                    queue.ready.wait_for(lock, std::chrono::milliseconds(2),
                                         [&queue]() {
                                             return !queue.messages.empty() || queue.eof;
                                         });
                } else {
                    queue.ready.wait(lock, [&queue]() {
                        return !queue.messages.empty() || queue.eof;
                    });
                }
            }
            if (!queue.messages.empty()) {
                message = std::move(queue.messages.front());
                queue.messages.pop_front();
                hasMessage = true;
            } else if (queue.eof) {
                eof = true;
            }
        }
        if (hasMessage) {
            adapter.handle(message);
        } else if (eof) {
            break;
        }
        adapter.pollSession();
    }
    adapter.inputClosed();
    return 0;
}

} // namespace acvm::tooling
