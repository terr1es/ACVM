//===--- Diagnostic.h - Error reporting with source snippets -------------===//
#pragma once

#include "acvm/Common/SourceLocation.h"

#include <cstdint>
#include <functional>
#include <iosfwd>
#include <string>
#include <utility>

namespace acvm {

class SourceManager;

enum class DiagLevel { Note, Warning, Error };

const char* diagLevelName(DiagLevel level);

/// One diagnostic as the renderer saw it.
///
/// `DiagnosticEngine` writes text for a terminal. An editor needs the same events as
/// data -- a byte range it can turn into a squiggle -- so the engine also hands each
/// one to an optional listener. The listener does not change what is printed, and the
/// text is still rendered in full whether or not one is installed.
struct DiagnosticRecord {
    DiagLevel level = DiagLevel::Error;
    /// File the location belongs to, or `kInvalidFileID` for a diagnostic with no
    /// position (a whole-file problem such as a bad module name's missing target).
    FileID file = kInvalidFileID;
    /// Byte offset of the first highlighted byte.
    std::uint32_t offset = 0;
    /// Highlighted bytes, clamped to the line exactly as the caret line is. Zero when
    /// `file` is invalid, otherwise at least one.
    std::uint32_t length = 0;
    std::string message;
};

/// Renders clang style diagnostics:
///
///   main.ax:3:11: error: cannot assign to const variable 'X'
///       3 |     X = 2;
///         |     ^
class DiagnosticEngine {
public:
    /// Called once per diagnostic, before it is printed. The listener must not throw
    /// and must not re-enter the engine; it exists to copy the record somewhere.
    using Listener = std::function<void(const DiagnosticRecord&)>;

    DiagnosticEngine(SourceManager& sources, std::ostream& out);

    /// Installs a listener, replacing any previous one. Pass an empty function to
    /// remove it. Printing is unaffected either way.
    void setListener(Listener listener) { m_listener = std::move(listener); }

    void note(SourceLocation loc, std::string message);
    void warning(SourceLocation loc, std::string message);
    void warning(SourceRange range, std::string message);
    void error(SourceLocation loc, std::string message);
    void error(SourceRange range, std::string message);
    void help(SourceLocation loc, std::string message);

    [[nodiscard]] unsigned errorCount() const { return m_errors; }
    /// Path of `file`, for diagnostics built by callers that only have an id.
    [[nodiscard]] std::string_view path(FileID file) const;
    [[nodiscard]] unsigned warningCount() const { return m_warnings; }
    [[nodiscard]] bool hasErrors() const { return m_errors > 0; }

    void reset();

    /// Errors beyond this many are counted but not printed: a front end that
    /// has lost its place would otherwise emit one diagnostic per token.
    static constexpr unsigned kMaxErrors = 32;

private:
    void render(DiagLevel level, SourceRange range, const std::string& message);
    void publish(DiagLevel level, FileID file, std::uint32_t offset, std::uint32_t length,
                 const std::string& message);

    SourceManager& m_sources;
    std::ostream& m_out;
    Listener m_listener;
    unsigned m_errors = 0;
    unsigned m_warnings = 0;
};

} // namespace acvm
