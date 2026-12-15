//===--- Analysis.h - the front end's answer, kept alive for tools -----===//
#pragma once

#include "acvm/Common/Diagnostic.h"
#include "acvm/Common/SourceManager.h"
#include "acvm/Sema/Sema.h"
#include "acvm/Sema/Type.h"

#include <memory>
#include <sstream>
#include <vector>

namespace acvm {

struct Unit;

/// What the front end learned about one program, and the buffers it read it from.
///
/// `Driver::checkSource` prints its diagnostics and throws the rest away, which is all
/// a one-shot check needs and not enough for a language server. Answering "what is under
/// the cursor" means walking the checked tree, where every name already points at its
/// `Symbol` and every expression at its `Type` -- and those pointers are only valid while
/// the tree, the semantic tables and the source buffers are all alive together. That is
/// the one thing this class adds: an owner for the set.
///
/// One object per document version. Re-running the front end on every change costs a few
/// milliseconds for a file that does not pull in a large part of the standard library,
/// and an incremental design is a lot of state to keep honest before anyone has measured
/// the full check as too slow.
class Analysis {
public:
    Analysis();
    ~Analysis();
    Analysis(const Analysis&) = delete;
    Analysis& operator=(const Analysis&) = delete;
    Analysis(Analysis&&) = delete;
    Analysis& operator=(Analysis&&) = delete;

    /// True when the front end reported no errors. A failed analysis can still have a
    /// tree: parse errors leave `unit()` null, semantic errors do not. Ask before walking.
    [[nodiscard]] bool ok() const { return m_diagnostics.errorCount() == 0; }

    /// Every diagnostic in the order the compiler produced it, including the notes and
    /// `help:` hints that the terminal prints under an error.
    [[nodiscard]] const std::vector<DiagnosticRecord>& diagnostics() const { return m_records; }

    [[nodiscard]] const SourceManager& sources() const { return m_sources; }
    [[nodiscard]] SourceManager& sources() { return m_sources; }

    /// The merged translation unit (imports first, the root file's declarations last), or
    /// null when the file did not parse. Every declaration keeps the file its range points
    /// into, so "the root file's declarations" is the subsequence whose range begins in
    /// `rootFile()`.
    [[nodiscard]] Unit* unit() const { return m_unit.get(); }

    /// The semantic tables, or null when the analysis stopped before type checking. This is
    /// where resolved function signatures, globals, and the `Symbol`/`Type` pointers hanging
    /// off tree nodes come from.
    [[nodiscard]] Sema* sema() const { return m_sema.get(); }
    [[nodiscard]] TypeContext& types() { return m_types; }

    /// The file id of the text handed to `Driver::analyze`; imports have other ids.
    [[nodiscard]] FileID rootFile() const { return m_rootFile; }

private:
    friend class Driver;

    //  Declaration order is load-bearing: the diagnostics engine holds references to the
    //  buffers and the sink, and Sema holds references to the engine and the type context.
    SourceManager m_sources;
    std::ostringstream m_sink;
    DiagnosticEngine m_diagnostics;
    std::vector<DiagnosticRecord> m_records;
    TypeContext m_types;
    std::unique_ptr<Unit> m_unit;
    std::unique_ptr<Sema> m_sema;
    FileID m_rootFile = kInvalidFileID;
};

} // namespace acvm
