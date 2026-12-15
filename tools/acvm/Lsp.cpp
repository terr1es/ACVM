//===--- Lsp.cpp - `acvm lsp`: the language server ----------------------===//
//
// JSON-RPC 2.0 over stdio, framed with `Content-Length`. A language server lives inside
// the compiler rather than beside it: every question it answers -- what is this name,
// where is it declared, what does this call take -- is already answered by the front end
// for its own diagnostics, and a second implementation outside would be a second answer
// that drifts. `acvm lsp` runs the same lexer, parser, import loader and Sema that
// `acvm check` runs, on the editor's buffer instead of the file on disk.
//
// ── what this server does ────────────────────────────────────────────────
//
//   initialize / shutdown / exit      lifecycle
//   textDocument/didOpen/didChange/didClose   full-text sync (kind 1)
//   textDocument/publishDiagnostics   on every open and change, from the compiler's records
//   textDocument/documentSymbol       functions, types, fields, methods, enum/variant members
//   textDocument/definition           a name to the declaration Sema resolved it to
//   textDocument/hover                its type, or the signature(s) of a function
//   textDocument/completion           keywords, types, functions, locals and parameters in view
//
// ── what it does not do (yet) ────────────────────────────────────────────
//
//   - Incremental sync: a change replaces the whole document and the front end runs again.
//   - Imports come from disk, so an unsaved edit in an imported file is not seen.
//   - Completion is one flat list -- no `.` member completion, no server-side filtering.
//   - References, rename, semantic tokens, formatting, signature help.
//
// Positions are UTF-16 code units per the default LSP encoding; the compiler counts bytes,
// so every conversion goes through offsetOfPosition / positionOfOffset below.

#include "Tooling.h"

#include "acvm/Common/Diagnostic.h"
#include "acvm/Common/SourceManager.h"
#include "acvm/Common/Value.h"
#include "acvm/Driver/Analysis.h"
#include "acvm/Driver/Driver.h"
#include "acvm/Sema/Sema.h"
#include "acvm/Sema/Type.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <istream>
#include <map>
#include <memory>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace acvm::tooling {
namespace {

/// The server's own version, reported in `initialize` -> `serverInfo`. Kept equal to
/// `acvm version` by the CLI test that reads both; the constant in main.cpp is in an
/// anonymous namespace and cannot be reached from this translation unit.
constexpr const char* kToolVersion = "0.2.0";

//===----------------------------------------------------------------------===//
// JSON
//===----------------------------------------------------------------------===//

/// Appends one Unicode code point to `out` as UTF-8. Used when decoding `\uXXXX` escapes;
/// the server's strings are UTF-8 everywhere else, so this is the one place code points
/// become bytes.
void appendUtf8(std::string& out, unsigned int codePoint) {
    if (codePoint <= 0x7F) {
        out.push_back(static_cast<char>(codePoint));
    } else if (codePoint <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    } else if (codePoint <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
}

/// A JSON value. One class for both directions: the server reads requests and writes
/// responses with the same type, and the types it writes (positions, ranges, symbol
/// kinds) are the ones its tests read back.
class Json {
public:
    enum class Kind { Null, Bool, Number, String, Array, Object };

    Json() = default;

    static Json null() { return Json(); }
    static Json boolean(bool value) {
        Json result;
        result.m_kind = Kind::Bool;
        result.m_bool = value;
        return result;
    }
    static Json number(double value) {
        Json result;
        result.m_kind = Kind::Number;
        result.m_number = value;
        return result;
    }
    static Json integer(long long value) { return number(static_cast<double>(value)); }
    static Json string(std::string value) {
        Json result;
        result.m_kind = Kind::String;
        result.m_string = std::move(value);
        return result;
    }
    static Json array() {
        Json result;
        result.m_kind = Kind::Array;
        return result;
    }
    static Json object() {
        Json result;
        result.m_kind = Kind::Object;
        return result;
    }

    [[nodiscard]] bool isNull() const { return m_kind == Kind::Null; }
    [[nodiscard]] bool isBool() const { return m_kind == Kind::Bool; }
    [[nodiscard]] bool isNumber() const { return m_kind == Kind::Number; }
    [[nodiscard]] bool isString() const { return m_kind == Kind::String; }
    [[nodiscard]] bool isArray() const { return m_kind == Kind::Array; }
    [[nodiscard]] bool isObject() const { return m_kind == Kind::Object; }

    [[nodiscard]] bool boolValue(bool fallback = false) const {
        return m_kind == Kind::Bool ? m_bool : fallback;
    }
    [[nodiscard]] double numberValue(double fallback = 0) const {
        return m_kind == Kind::Number ? m_number : fallback;
    }
    [[nodiscard]] long long intValue(long long fallback = 0) const {
        return m_kind == Kind::Number ? static_cast<long long>(m_number) : fallback;
    }
    [[nodiscard]] const std::string& stringValue() const { return m_string; }
    [[nodiscard]] const std::vector<Json>& items() const { return m_array; }

    /// Member lookup. Null when this is not an object or the key is absent.
    [[nodiscard]] const Json* find(const std::string& key) const {
        if (m_kind != Kind::Object) {
            return nullptr;
        }
        for (const auto& entry : m_object) {
            if (entry.first == key) {
                return &entry.second;
            }
        }
        return nullptr;
    }
    [[nodiscard]] std::string stringAt(const std::string& key,
                                       const std::string& fallback = {}) const {
        const Json* value = find(key);
        return value != nullptr && value->isString() ? value->m_string : fallback;
    }
    [[nodiscard]] long long intAt(const std::string& key, long long fallback = 0) const {
        const Json* value = find(key);
        return value != nullptr && value->isNumber() ? value->intValue() : fallback;
    }
    [[nodiscard]] const Json* at(std::size_t index) const {
        return index < m_array.size() ? &m_array[index] : nullptr;
    }

    Json& set(const std::string& key, Json value) {
        if (m_kind != Kind::Object) {
            m_kind = Kind::Object;
            m_object.clear();
        }
        for (auto& entry : m_object) {
            if (entry.first == key) {
                entry.second = std::move(value);
                return *this;
            }
        }
        m_object.emplace_back(key, std::move(value));
        return *this;
    }
    void push(Json value) {
        if (m_kind != Kind::Array) {
            m_kind = Kind::Array;
            m_array.clear();
        }
        m_array.push_back(std::move(value));
    }

    [[nodiscard]] std::string dump() const {
        std::string out;
        dumpTo(out);
        return out;
    }

    static bool parse(std::string_view text, Json& out);

private:
    static void dumpString(std::string& out, const std::string& text) {
        out.push_back('"');
        for (const char raw : text) {
            const unsigned char c = static_cast<unsigned char>(raw);
            switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(c));
                    out += buffer;
                } else {
                    out.push_back(raw);
                }
            }
        }
        out.push_back('"');
    }

    void dumpTo(std::string& out) const {
        switch (m_kind) {
        case Kind::Null:
            out += "null";
            break;
        case Kind::Bool:
            out += m_bool ? "true" : "false";
            break;
        case Kind::Number: {
            //  Integers print as integers: every number this server writes is one (ids,
            //  positions, kinds), and `1.000000` for a line number is noise in a transcript.
            if (std::isfinite(m_number) && m_number == std::floor(m_number) &&
                std::fabs(m_number) < 1e15) {
                out += std::to_string(static_cast<long long>(m_number));
            } else {
                char buffer[40];
                std::snprintf(buffer, sizeof(buffer), "%.17g", m_number);
                out += buffer;
            }
            break;
        }
        case Kind::String:
            dumpString(out, m_string);
            break;
        case Kind::Array:
            out.push_back('[');
            for (std::size_t i = 0; i < m_array.size(); ++i) {
                if (i != 0) {
                    out.push_back(',');
                }
                m_array[i].dumpTo(out);
            }
            out.push_back(']');
            break;
        case Kind::Object:
            out.push_back('{');
            for (std::size_t i = 0; i < m_object.size(); ++i) {
                if (i != 0) {
                    out.push_back(',');
                }
                dumpString(out, m_object[i].first);
                out.push_back(':');
                m_object[i].second.dumpTo(out);
            }
            out.push_back('}');
            break;
        }
    }

    Kind m_kind = Kind::Null;
    bool m_bool = false;
    double m_number = 0;
    std::string m_string;
    std::vector<Json> m_array;
    std::vector<std::pair<std::string, Json>> m_object;
};

/// Recursive-descent JSON reader. Tolerant of nothing beyond whitespace -- a malformed
/// message is answered with -32700 so the client learns the server is alive.
class JsonReader {
public:
    explicit JsonReader(std::string_view text) : m_text(text) {}

    bool read(Json& out) {
        skipSpace();
        if (!readValue(out)) {
            return false;
        }
        skipSpace();
        return m_pos == m_text.size();
    }

private:
    void skipSpace() {
        while (m_pos < m_text.size()) {
            const char c = m_text[m_pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++m_pos;
            } else {
                break;
            }
        }
    }

    bool readValue(Json& out) {
        skipSpace();
        if (m_pos >= m_text.size()) {
            return false;
        }
        const char c = m_text[m_pos];
        switch (c) {
        case '{': return readObject(out);
        case '[': return readArray(out);
        case '"': {
            std::string text;
            if (!readString(text)) {
                return false;
            }
            out = Json::string(std::move(text));
            return true;
        }
        case 't': return readLiteral("true", Json::boolean(true), out);
        case 'f': return readLiteral("false", Json::boolean(false), out);
        case 'n': return readLiteral("null", Json::null(), out);
        default: return readNumber(out);
        }
    }

    bool readLiteral(std::string_view word, Json value, Json& out) {
        if (m_text.compare(m_pos, word.size(), word) != 0) {
            return false;
        }
        m_pos += word.size();
        out = std::move(value);
        return true;
    }

    bool readNumber(Json& out) {
        const std::size_t start = m_pos;
        if (m_pos < m_text.size() && m_text[m_pos] == '-') {
            ++m_pos;
        }
        while (m_pos < m_text.size() &&
               (std::isdigit(static_cast<unsigned char>(m_text[m_pos])) ||
                m_text[m_pos] == '.' || m_text[m_pos] == 'e' || m_text[m_pos] == 'E' ||
                m_text[m_pos] == '+' || m_text[m_pos] == '-')) {
            ++m_pos;
        }
        if (m_pos == start) {
            return false;
        }
        const std::string numberText(m_text.substr(start, m_pos - start));
        char* end = nullptr;
        const double value = std::strtod(numberText.c_str(), &end);
        if (end == nullptr || *end != '\0') {
            return false;
        }
        out = Json::number(value);
        return true;
    }

    bool readHex4(unsigned int& value) {
        if (m_pos + 4 > m_text.size()) {
            return false;
        }
        value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = m_text[m_pos + static_cast<std::size_t>(i)];
            value <<= 4;
            if (c >= '0' && c <= '9') {
                value |= static_cast<unsigned>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                value |= static_cast<unsigned>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                value |= static_cast<unsigned>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        m_pos += 4;
        return true;
    }

    bool readString(std::string& out) {
        if (m_pos >= m_text.size() || m_text[m_pos] != '"') {
            return false;
        }
        ++m_pos;
        out.clear();
        while (m_pos < m_text.size()) {
            const char c = m_text[m_pos++];
            if (c == '"') {
                return true;
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (m_pos >= m_text.size()) {
                return false;
            }
            const char escape = m_text[m_pos++];
            switch (escape) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                unsigned int code = 0;
                if (!readHex4(code)) {
                    return false;
                }
                if (code >= 0xD800 && code <= 0xDBFF && m_pos + 1 < m_text.size() &&
                    m_text[m_pos] == '\\' && m_text[m_pos + 1] == 'u') {
                    const std::size_t save = m_pos;
                    m_pos += 2;
                    unsigned int low = 0;
                    if (readHex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    } else {
                        m_pos = save;
                    }
                }
                appendUtf8(out, code);
                break;
            }
            default:
                return false;
            }
        }
        return false;   // unterminated
    }

    bool readObject(Json& out) {
        ++m_pos;   // '{'
        out = Json::object();
        skipSpace();
        if (m_pos < m_text.size() && m_text[m_pos] == '}') {
            ++m_pos;
            return true;
        }
        while (true) {
            skipSpace();
            std::string key;
            if (!readString(key)) {
                return false;
            }
            skipSpace();
            if (m_pos >= m_text.size() || m_text[m_pos] != ':') {
                return false;
            }
            ++m_pos;
            Json value;
            if (!readValue(value)) {
                return false;
            }
            out.set(key, std::move(value));
            skipSpace();
            if (m_pos >= m_text.size()) {
                return false;
            }
            if (m_text[m_pos] == ',') {
                ++m_pos;
                continue;
            }
            if (m_text[m_pos] == '}') {
                ++m_pos;
                return true;
            }
            return false;
        }
    }

    bool readArray(Json& out) {
        ++m_pos;   // '['
        out = Json::array();
        skipSpace();
        if (m_pos < m_text.size() && m_text[m_pos] == ']') {
            ++m_pos;
            return true;
        }
        while (true) {
            Json value;
            if (!readValue(value)) {
                return false;
            }
            out.push(value);
            skipSpace();
            if (m_pos >= m_text.size()) {
                return false;
            }
            if (m_text[m_pos] == ',') {
                ++m_pos;
                continue;
            }
            if (m_text[m_pos] == ']') {
                ++m_pos;
                return true;
            }
            return false;
        }
    }

    std::string_view m_text;
    std::size_t m_pos = 0;
};

bool Json::parse(std::string_view text, Json& out) {
    JsonReader reader(text);
    return reader.read(out);
}

//===----------------------------------------------------------------------===//
// Positions, offsets and URIs
//===----------------------------------------------------------------------===//

struct Position {
    int line = 0;
    int character = 0;
};

/// Byte length of the UTF-8 sequence beginning with `lead`, and whether it is well formed.
/// A malformed byte is treated as a one-byte code point so offsets stay monotone.
int utf8SequenceLength(unsigned char lead) {
    if (lead < 0x80) {
        return 1;
    }
    if ((lead & 0xE0) == 0xC0) {
        return 2;
    }
    if ((lead & 0xF0) == 0xE0) {
        return 3;
    }
    if ((lead & 0xF8) == 0xF0) {
        return 4;
    }
    return 1;
}

/// Decodes the code point starting at `index`; `length` receives the bytes consumed.
unsigned int decodeUtf8(const std::string& text, std::size_t index, std::size_t& length) {
    const unsigned char lead = static_cast<unsigned char>(text[index]);
    length = static_cast<std::size_t>(utf8SequenceLength(lead));
    if (index + length > text.size()) {
        length = 1;
        return lead;
    }
    if (length == 1) {
        return lead;
    }
    unsigned int code = static_cast<unsigned int>(lead) & (0xFF >> (length + 1));
    for (std::size_t i = 1; i < length; ++i) {
        const unsigned char next = static_cast<unsigned char>(text[index + i]);
        if ((next & 0xC0) != 0x80) {
            length = 1;
            return lead;
        }
        code = (code << 6) | (next & 0x3F);
    }
    return code;
}

int utf16Width(unsigned int codePoint) { return codePoint >= 0x10000 ? 2 : 1; }

/// UTF-16 code units in [begin, end) of `text`.
std::size_t utf16Length(const std::string& text, std::size_t begin, std::size_t end) {
    std::size_t index = std::min(begin, text.size());
    const std::size_t limit = std::min(end, text.size());
    std::size_t units = 0;
    while (index < limit) {
        std::size_t length = 0;
        const unsigned int code = decodeUtf8(text, index, length);
        units += static_cast<std::size_t>(utf16Width(code));
        index += length;
    }
    return units;
}

/// Byte offset of an LSP position. Out-of-range lines clamp to the end, characters clamp
/// to the end of their line.
std::size_t offsetOfPosition(const std::string& text, int line, int character) {
    if (line < 0) {
        line = 0;
    }
    if (character < 0) {
        character = 0;
    }
    std::size_t offset = 0;
    for (int current = 0; current < line; ++current) {
        const std::size_t newline = text.find('\n', offset);
        if (newline == std::string::npos) {
            return text.size();
        }
        offset = newline + 1;
    }
    int units = 0;
    while (offset < text.size() && text[offset] != '\n' && text[offset] != '\r') {
        std::size_t length = 0;
        const unsigned int code = decodeUtf8(text, offset, length);
        const int width = utf16Width(code);
        if (units + width > character) {
            break;
        }
        units += width;
        offset += length;
    }
    return offset;
}

/// LSP position of a byte offset.
Position positionOfOffset(const std::string& text, std::size_t offset) {
    const std::size_t clamped = std::min(offset, text.size());
    int line = 0;
    std::size_t lineStart = 0;
    for (std::size_t i = 0; i < clamped; ++i) {
        if (text[i] == '\n') {
            ++line;
            lineStart = i + 1;
        }
    }
    Position result;
    result.line = line;
    result.character = static_cast<int>(utf16Length(text, lineStart, clamped));
    return result;
}

std::string percentDecode(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int high = hex(text[i + 1]);
            const int low = hex(text[i + 2]);
            if (high >= 0 && low >= 0) {
                out.push_back(static_cast<char>((high << 4) | low));
                i += 2;
                continue;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

std::string percentEncodePath(const std::string& text) {
    std::string out;
    for (const char raw : text) {
        const unsigned char c = static_cast<unsigned char>(raw);
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '/' || c == ':' || c == '-' ||
                           c == '_' || c == '.' || c == '~';
        if (plain) {
            out.push_back(raw);
        } else {
            char buffer[4];
            std::snprintf(buffer, sizeof(buffer), "%%%02X", static_cast<unsigned>(c));
            out += buffer;
        }
    }
    return out;
}

/// File system path named by a `file:` URI, in the form the compiler accepts.
std::string pathFromUri(const std::string& uri) {
    std::string rest = uri;
    if (rest.rfind("file://", 0) == 0) {
        rest = rest.substr(7);
    }
    rest = percentDecode(rest);
#ifdef _WIN32
    //  `file:///c:/x` decodes to `/c:/x`; the leading slash belongs to the URI, not the path.
    if (rest.size() >= 3 && rest[0] == '/' &&
        std::isalpha(static_cast<unsigned char>(rest[1])) && rest[2] == ':') {
        rest.erase(0, 1);
    }
#endif
    return rest;
}

std::string uriFromPath(const std::string& path) {
    std::string slashed = path;
    for (char& c : slashed) {
        if (c == '\\') {
            c = '/';
        }
    }
#ifdef _WIN32
    if (slashed.size() >= 2 && std::isalpha(static_cast<unsigned char>(slashed[0])) &&
        slashed[1] == ':') {
        slashed.insert(0, "/");
    }
#endif
    if (slashed.empty() || slashed[0] != '/') {
        slashed.insert(0, "/");
    }
    return "file://" + percentEncodePath(slashed);
}

//===----------------------------------------------------------------------===//
// Text helpers shared by the queries
//===----------------------------------------------------------------------===//

std::string code(const std::string& text) { return "```axiom\n" + text + "\n```"; }

std::string intText(const Int128& value) { return formatInt128(value); }

bool isIdentifierByte(char c) {
    const auto uc = static_cast<unsigned char>(c);
    return (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') ||
           (uc >= '0' && uc <= '9') || uc == '_' || uc >= 0x80;
}

/// Byte length of the identifier-like run beginning at `offset`; at least 1 when the
/// offset is inside the text, so a definition target can be highlighted as a word.
std::size_t identifierRun(const std::string& text, std::size_t offset) {
    std::size_t end = offset;
    while (end < text.size() && isIdentifierByte(text[end])) {
        ++end;
    }
    return end > offset ? end - offset : (offset < text.size() ? 1 : 0);
}

/// The signature of a resolved function in the spelling the source uses.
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
        //  A receiver is written `self` or `ptr self` in the source. Printing its resolved
        //  type (`const Point`) is technically true and reads like a different signature.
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

std::string typeNodeText(const TypeNode* node) {
    if (node == nullptr) {
        return "?";
    }
    if (node->resolved != nullptr && !node->resolved->isError()) {
        return node->resolved->describe();
    }
    if (!node->spelling.empty()) {
        return node->spelling;
    }
    return "?";
}

/// Signature of a function declaration straight from the tree -- used before Sema has a
/// `FuncInfo` for it, and for declarations whose body never type-checked.
std::string signatureOfDecl(const Stmt& decl) {
    std::string out = "function ";
    switch (decl.funcKind) {
    case FuncKind::Private: out += "private "; break;
    case FuncKind::Global: out += "global "; break;
    case FuncKind::Event: out += "event "; break;
    case FuncKind::Process: out += "process "; break;
    default: break;
    }
    out += decl.name;
    if (!decl.typeParams.empty()) {
        out += "<";
        for (std::size_t i = 0; i < decl.typeParams.size(); ++i) {
            if (i != 0) {
                out += ", ";
            }
            out += decl.typeParams[i];
        }
        out += ">";
    }
    out += "(";
    for (std::size_t i = 0; i < decl.params.size(); ++i) {
        const Param& param = decl.params[i];
        if (i != 0) {
            out += ", ";
        }
        if (param.isConst) {
            out += "const ";
        }
        out += param.resolvedType != nullptr ? param.resolvedType->describe()
                                             : typeNodeText(param.type.get());
        if (!param.isReceiver && !param.name.empty()) {
            out += " ";
            out += param.name;
        }
    }
    out += ")";
    out += ": ";
    out += decl.retType != nullptr ? typeNodeText(decl.retType.get()) : "void";
    return out;
}

/// Methods are registered under `Owner.name` because Sema mangles them that way. The
/// outline already nests a method under its owner, so the prefix is dropped there.
std::string memberName(const std::string& owner, const std::string& qualified) {
    const std::string prefix = owner + ".";
    if (qualified.size() > prefix.size() && qualified.compare(0, prefix.size(), prefix) == 0) {
        return qualified.substr(prefix.size());
    }
    return qualified;
}

//===----------------------------------------------------------------------===//
// SiteFinder: what is under the cursor
//===----------------------------------------------------------------------===//

struct Hit {
    bool found = false;
    std::uint32_t width = 0;
    SourceLocation target{};   // invalid when there is only a description to show
    std::string hover;
    SourceRange range{};
};

/// Walks the checked tree once and keeps the innermost node containing the cursor.
///
/// "Innermost" is decided by byte width: `p.x` is an expression whose base `p` is inside
/// it, and a hover over `p` should describe the variable, not the field access. On equal
/// width the later visit wins, so a node always beats its parent.
class SiteFinder {
public:
    SiteFinder(const Analysis& analysis, std::uint32_t offset)
        : m_sema(analysis.sema()), m_unit(analysis.unit()), m_root(analysis.rootFile()),
          m_sources(&analysis.sources()), m_offset(offset) {
        indexTypes();
    }

    Hit run() {
        if (m_unit == nullptr) {
            return m_best;
        }
        for (const StmtPtr& decl : m_unit->decls) {
            if (decl) {
                stmt(*decl);
            }
        }
        return m_best;
    }

private:
    // -- type declaration index -------------------------------------------
    void recordType(const Stmt& decl) {
        if (decl.kind != StmtKind::StructDecl && decl.kind != StmtKind::UnionDecl &&
            decl.kind != StmtKind::EnumDecl && decl.kind != StmtKind::VariantDecl) {
            return;
        }
        if (decl.name.empty() || !decl.nameRange.begin.isValid()) {
            return;
        }
        m_typeDecls.emplace(decl.name, decl.nameRange.begin);
    }

    void indexTypes() {
        if (m_unit == nullptr) {
            return;
        }
        //  Root file first: when an imported file declares a name the root redeclares, the
        //  root's is the one a reader means.
        for (const StmtPtr& decl : m_unit->decls) {
            if (decl && decl->range.begin.file == m_root) {
                recordType(*decl);
            }
        }
        for (const StmtPtr& decl : m_unit->decls) {
            if (decl && decl->range.begin.file != m_root) {
                recordType(*decl);
            }
        }
    }

    [[nodiscard]] SourceLocation locateField(const Type* type, const std::string& name) const {
        if (type == nullptr || m_unit == nullptr) {
            return {};
        }
        std::string typeName = type->name;
        const std::size_t angle = typeName.find('<');
        if (angle != std::string::npos) {
            typeName.erase(angle);
        }
        for (int pass = 0; pass < 2; ++pass) {
            for (const StmtPtr& decl : m_unit->decls) {
                if (!decl || decl->name != typeName) {
                    continue;
                }
                const bool inRoot = decl->range.begin.file == m_root;
                if ((pass == 0) != inRoot) {
                    continue;
                }
                if (decl->kind != StmtKind::StructDecl && decl->kind != StmtKind::UnionDecl &&
                    decl->kind != StmtKind::VariantDecl) {
                    continue;
                }
                for (const FieldDecl& field : decl->fields) {
                    if (field.name == name) {
                        return field.range.begin;
                    }
                }
                for (const VariantCase& item : decl->variantCases) {
                    if (item.name == name) {
                        return item.range.begin;
                    }
                }
            }
        }
        return {};
    }

    [[nodiscard]] SourceLocation locateVariantCase(const Type* type,
                                                   const std::string& name) const {
        return locateField(type, name);
    }

    /// The declaration of a named type, stripping generic arguments (`Box<int>` -> `Box`).
    [[nodiscard]] const Stmt* findTypeDecl(const std::string& name, StmtKind kind) const {
        if (m_unit == nullptr) {
            return nullptr;
        }
        std::string base = name;
        const std::size_t angle = base.find('<');
        if (angle != std::string::npos) {
            base.erase(angle);
        }
        for (int pass = 0; pass < 2; ++pass) {
            for (const StmtPtr& decl : m_unit->decls) {
                if (!decl || decl->kind != kind || decl->name != base) {
                    continue;
                }
                if ((pass == 0) != (decl->range.begin.file == m_root)) {
                    continue;
                }
                return decl.get();
            }
        }
        return nullptr;
    }

    [[nodiscard]] const VariantCase* findVariantCase(const Stmt* variant, const std::string& name,
                                                     std::size_t fallbackIndex) const {
        if (variant == nullptr) {
            return nullptr;
        }
        if (!name.empty()) {
            for (const VariantCase& item : variant->variantCases) {
                if (item.name == name) {
                    return &item;
                }
            }
        }
        if (fallbackIndex < variant->variantCases.size()) {
            return &variant->variantCases[fallbackIndex];
        }
        return nullptr;
    }

    [[nodiscard]] std::string variantCaseText(const std::string& typeName,
                                              const VariantCase& item) const {
        std::string text = "variant case ";
        if (!typeName.empty()) {
            text += typeName;
            text += ".";
        }
        text += item.name;
        if (item.resolvedType != nullptr) {
            text += "(" + item.resolvedType->describe() + ")";
        } else if (item.type != nullptr) {
            text += "(" + typeNodeText(item.type.get()) + ")";
        }
        return text;
    }

    /// `Shape.Circle(3)` is one expression after Sema, with the callee and the payload's
    /// constructor collapsed into a VariantCtor node -- the callee's name is no longer in
    /// the tree. Its spelling is still in the source at the start of the range, so the
    /// two identifiers are recovered from there: `Shape` jumps to the variant, `Circle`
    /// to the case.
    void explainVariantCtor(const Expr& e) {
        if (e.type == nullptr || e.type->isError() || m_sources == nullptr) {
            return;
        }
        std::string typeName = e.type->name;
        const std::size_t angle = typeName.find('<');
        if (angle != std::string::npos) {
            typeName.erase(angle);
        }
        const Stmt* variant = findTypeDecl(typeName, StmtKind::VariantDecl);

        //  A cursor on a parenthesis still gets the value's type; the identifiers below
        //  outrank this by being narrower ranges.
        consider(e.range, SourceLocation{}, code(e.type->describe()));

        const FileID file = e.range.begin.file;
        const std::uint32_t begin = e.range.begin.offset;
        const std::string_view text = m_sources->text(file);
        if (begin >= text.size()) {
            return;
        }
        std::size_t i = begin;
        while (i < text.size() && isIdentifierByte(text[i])) {
            ++i;
        }
        const std::uint32_t typeLength = static_cast<std::uint32_t>(i - begin);
        if (variant != nullptr && typeLength > 0) {
            SourceRange range;
            range.begin = SourceLocation{file, begin};
            range.end = SourceLocation{file, begin + typeLength};
            consider(range, variant->nameRange.begin, code("variant " + variant->name));
        }
        if (i >= text.size() || text[i] != '.') {
            return;
        }
        const std::size_t caseStart = i + 1;
        std::size_t j = caseStart;
        while (j < text.size() && isIdentifierByte(text[j])) {
            ++j;
        }
        if (j == caseStart) {
            return;
        }
        const std::string caseName(text.substr(caseStart, j - caseStart));
        const std::size_t index =
            e.memberIndex >= 0 ? static_cast<std::size_t>(e.memberIndex) : std::size_t(-1);
        const VariantCase* item = findVariantCase(variant, caseName, index);
        if (item == nullptr) {
            return;
        }
        SourceRange range;
        range.begin = SourceLocation{file, static_cast<std::uint32_t>(caseStart)};
        range.end = SourceLocation{file, static_cast<std::uint32_t>(j)};
        consider(range, item->range.begin, code(variantCaseText(typeName, *item)));
    }

    // -- recording ----------------------------------------------------------
    void consider(SourceRange range, SourceLocation target, std::string hover) {
        if (!range.begin.isValid() || range.begin.file != m_root) {
            return;
        }
        const std::uint32_t begin = range.begin.offset;
        const std::uint32_t end =
            range.end.isValid() ? std::max(range.end.offset, begin + 1) : begin + 1;
        if (m_offset < begin || m_offset >= end) {
            return;
        }
        const std::uint32_t width = end - begin;
        if (!m_best.found || width <= m_best.width) {
            m_best.found = true;
            m_best.width = width;
            m_best.target = target;
            m_best.hover = std::move(hover);
            m_best.range = range;
        }
    }

    [[nodiscard]] std::string describeSymbol(const Symbol& symbol) const {
        const Type* type = symbol.type;
        const std::string typeName =
            type != nullptr ? type->describe() : std::string("?");
        switch (symbol.kind) {
        case Symbol::Kind::Local:
            return code("(local) " + symbol.name + ": " + typeName);
        case Symbol::Kind::Param:
            return code(std::string(symbol.isConst ? "(const parameter) " : "(parameter) ") +
                        symbol.name + ": " + typeName);
        case Symbol::Kind::Global:
            return code("(global) " + symbol.name + ": " + typeName);
        case Symbol::Kind::Constant:
        case Symbol::Kind::Comptime: {
            std::string text = "comptime " + symbol.name + ": " + typeName;
            if (type != nullptr && type->isFloat()) {
                text += " = " + formatFloat(symbol.constFloat);
            } else {
                text += " = " + intText(symbol.constInt);
            }
            return code(text);
        }
        case Symbol::Kind::Function: {
            if (m_sema != nullptr && !symbol.overloads.empty()) {
                std::string text;
                const std::vector<FuncInfo>& functions = m_sema->functions();
                for (const int index : symbol.overloads) {
                    if (index >= 0 && static_cast<std::size_t>(index) < functions.size()) {
                        text += signatureText(functions[static_cast<std::size_t>(index)]);
                        text += "\n";
                    }
                }
                if (!text.empty()) {
                    text.pop_back();
                    return code(text);
                }
            }
            return code("function " + symbol.name);
        }
        case Symbol::Kind::Builtin:
            return code("builtin " + symbol.name);
        case Symbol::Kind::EnumConstant: {
            std::string text = "enum member ";
            if (type != nullptr) {
                text += typeName;
                text += ".";
            }
            text += symbol.name;
            text += " = " + std::to_string(symbol.enumValue);
            return code(text);
        }
        case Symbol::Kind::TypeName:
            return code("type " + symbol.name);
        case Symbol::Kind::Error:
            break;
        }
        return {};
    }

    [[nodiscard]] const FuncInfo* funcInfoOf(const Stmt& decl) const {
        if (m_sema == nullptr) {
            return nullptr;
        }
        for (const FuncInfo& info : m_sema->functions()) {
            if (info.decl == &decl) {
                return &info;
            }
        }
        return nullptr;
    }

    // -- expressions ----------------------------------------------------------
    void expr(const Expr& e) {
        switch (e.kind) {
        case ExprKind::Name: {
            if (e.sym != nullptr) {
                consider(e.range, e.sym->loc, describeSymbol(*e.sym));
            } else if (e.type != nullptr && !e.type->isError() && !e.text.empty()) {
                consider(e.range, SourceLocation{}, code(e.text + ": " + e.type->describe()));
            }
            break;
        }
        case ExprKind::Member:
        case ExprKind::Arrow: {
            const Type* baseType = e.kids.empty() || !e.kids[0] ? nullptr : e.kids[0]->type;
            if (e.kind == ExprKind::Arrow && baseType != nullptr && baseType->isPtr()) {
                baseType = baseType->elem;
            }
            if (e.memberIndex >= 0 && baseType != nullptr &&
                (baseType->kind == TypeKind::Struct || baseType->kind == TypeKind::Union) &&
                static_cast<std::size_t>(e.memberIndex) < baseType->fields.size()) {
                const FieldInfo& field =
                    baseType->fields[static_cast<std::size_t>(e.memberIndex)];
                std::string text = "field " + field.name;
                if (field.type != nullptr) {
                    text += ": " + field.type->describe();
                }
                consider(e.range, locateField(baseType, field.name), code(text));
            } else if (e.memberIndex == kMemberLength) {
                consider(e.range, SourceLocation{},
                         code("length: int" + std::to_string(32) + " -- the number of elements"));
            } else if (e.memberIndex == kMemberPtr) {
                consider(e.range, SourceLocation{},
                         code("ptr: ptr char -- the first character of the string"));
            } else if (e.sym != nullptr) {
                consider(e.range, e.sym->loc, describeSymbol(*e.sym));
            }
            break;
        }
        case ExprKind::Call:
        case ExprKind::VariantCtor: {
            if (e.kind == ExprKind::VariantCtor && e.type != nullptr && !e.type->isError() &&
                e.memberIndex >= 0) {
                explainVariantCtor(e);
            } else if (e.funcIndex >= 0 && m_sema != nullptr) {
                const std::vector<FuncInfo>& functions = m_sema->functions();
                if (static_cast<std::size_t>(e.funcIndex) < functions.size()) {
                    const FuncInfo& function = functions[static_cast<std::size_t>(e.funcIndex)];
                    consider(e.range, function.loc, code(signatureText(function)));
                }
            } else if (e.type != nullptr && !e.type->isError()) {
                consider(e.range, SourceLocation{}, code(e.type->describe()));
            }
            break;
        }
        case ExprKind::Cast:
        case ExprKind::SizeOf:
        case ExprKind::AlignOf:
            if (e.typeNode != nullptr) {
                typeNode(*e.typeNode);
            }
            break;
        default:
            break;
        }
        for (const ExprPtr& kid : e.kids) {
            if (kid) {
                expr(*kid);
            }
        }
    }

    // -- types written in source ------------------------------------------------
    void typeNode(const TypeNode& node) {
        switch (node.kind) {
        case TypeNode::Kind::Named: {
            if (!node.name.empty()) {
                SourceLocation target;
                const auto it = m_typeDecls.find(node.name);
                if (it != m_typeDecls.end()) {
                    target = it->second;
                }
                std::string text = "type ";
                text += node.resolved != nullptr && !node.resolved->isError()
                            ? node.resolved->describe()
                            : node.name;
                consider(node.range, target, code(text));
            }
            for (const TypeNodePtr& arg : node.typeArgs) {
                if (arg) {
                    typeNode(*arg);
                }
            }
            break;
        }
        case TypeNode::Kind::Scalar: {
            const std::string spelled = node.resolved != nullptr && !node.resolved->isError()
                                            ? node.resolved->describe()
                                            : node.spelling;
            if (!spelled.empty()) {
                consider(node.range, SourceLocation{}, code("type " + spelled));
            }
            break;
        }
        case TypeNode::Kind::Ptr:
        case TypeNode::Kind::Array:
        case TypeNode::Kind::Vector:
            if (node.inner) {
                typeNode(*node.inner);
            }
            if (node.arrayLen) {
                expr(*node.arrayLen);
            }
            break;
        case TypeNode::Kind::Tuple:
            for (const TypeNodePtr& element : node.elems) {
                if (element) {
                    typeNode(*element);
                }
            }
            break;
        }
    }

    // -- statements ------------------------------------------------------------
    void stmtList(const std::vector<StmtPtr>& list) {
        for (const StmtPtr& item : list) {
            if (item) {
                stmt(*item);
            }
        }
    }

    void param(const Param& param) {
        if (param.resolvedType != nullptr && !param.resolvedType->isError() && !param.name.empty()) {
            const std::string prefix =
                param.isReceiver ? "(receiver) " : (param.isConst ? "(const parameter) " : "(parameter) ");
            consider(param.range, param.range.begin,
                     code(prefix + param.name + ": " + param.resolvedType->describe()));
        }
        if (param.type) {
            typeNode(*param.type);
        }
    }

    void stmt(const Stmt& s) {
        switch (s.kind) {
        case StmtKind::VarDecl: {
            std::string hover;
            if (s.varType != nullptr && !s.varType->isError()) {
                hover = code(std::string(s.isConst ? "(const) " : "(variable) ") + s.name + ": " +
                             s.varType->describe());
            }
            consider(s.nameRange, s.nameRange.begin, std::move(hover));
            if (s.type) {
                typeNode(*s.type);
            }
            for (const ExprPtr& dim : s.dims) {
                if (dim) {
                    expr(*dim);
                }
            }
            if (s.init) {
                expr(*s.init);
            }
            break;
        }
        case StmtKind::FuncDecl: {
            const FuncInfo* info = funcInfoOf(s);
            const std::string signature = info != nullptr ? signatureText(*info) : signatureOfDecl(s);
            consider(s.nameRange, s.nameRange.begin, code(signature));
            for (const Param& item : s.params) {
                param(item);
            }
            if (s.retType) {
                typeNode(*s.retType);
            }
            if (s.defaultRet) {
                expr(*s.defaultRet);
            }
            if (s.eventCond) {
                expr(*s.eventCond);
            }
            stmtList(s.body);
            stmtList(s.eofBody);
            break;
        }
        case StmtKind::StructDecl:
        case StmtKind::UnionDecl: {
            std::string hover = s.kind == StmtKind::UnionDecl ? "union " : "struct ";
            hover += s.name;
            if (!s.typeParams.empty()) {
                hover += "<";
                for (std::size_t i = 0; i < s.typeParams.size(); ++i) {
                    if (i != 0) {
                        hover += ", ";
                    }
                    hover += s.typeParams[i];
                }
                hover += ">";
            }
            consider(s.nameRange, s.nameRange.begin, code(hover));
            for (const FieldDecl& field : s.fields) {
                std::string text = "field " + field.name + ": " + typeNodeText(field.type.get());
                if (field.resolvedType != nullptr && !field.resolvedType->isError()) {
                    text = "field " + field.name + ": " + field.resolvedType->describe();
                }
                consider(field.range, field.range.begin, code(text));
                if (field.type) {
                    typeNode(*field.type);
                }
            }
            stmtList(s.methods);
            break;
        }
        case StmtKind::EnumDecl: {
            consider(s.nameRange, s.nameRange.begin, code("enum " + s.name));
            for (const EnumItem& item : s.items) {
                consider(item.range, item.range.begin,
                         code("enum member " + s.name + "." + item.name + " = " +
                              intText(item.evaluated)));
                if (item.value) {
                    expr(*item.value);
                }
            }
            break;
        }
        case StmtKind::VariantDecl: {
            std::string hover = "variant " + s.name;
            if (!s.typeParams.empty()) {
                hover += "<";
                for (std::size_t i = 0; i < s.typeParams.size(); ++i) {
                    if (i != 0) {
                        hover += ", ";
                    }
                    hover += s.typeParams[i];
                }
                hover += ">";
            }
            consider(s.nameRange, s.nameRange.begin, code(hover));
            for (const VariantCase& item : s.variantCases) {
                consider(item.range, item.range.begin, code(variantCaseText(s.name, item)));
                if (item.type) {
                    typeNode(*item.type);
                }
            }
            stmtList(s.methods);
            break;
        }
        case StmtKind::ExprStmt:
        case StmtKind::Return:
            if (s.init) {
                expr(*s.init);
            }
            break;
        case StmtKind::Block:
        case StmtKind::Wrapping:
        case StmtKind::ArenaScope:
        case StmtKind::Virtual:
            stmtList(s.body);
            stmtList(s.eofBody);
            break;
        case StmtKind::If:
            if (s.cond) {
                expr(*s.cond);
            }
            if (s.thenS) {
                stmt(*s.thenS);
            }
            if (s.elseS) {
                stmt(*s.elseS);
            }
            break;
        case StmtKind::While:
            if (s.cond) {
                expr(*s.cond);
            }
            if (s.thenS) {
                stmt(*s.thenS);
            }
            break;
        case StmtKind::For:
            if (s.initS) {
                stmt(*s.initS);
            }
            if (s.cond) {
                expr(*s.cond);
            }
            if (s.post) {
                expr(*s.post);
            }
            if (s.thenS) {
                stmt(*s.thenS);
            }
            break;
        case StmtKind::ForIn: {
            if (s.sym != nullptr && s.sym->type != nullptr && !s.sym->type->isError()) {
                consider(s.nameRange, s.nameRange.begin,
                         code("(loop variable) " + s.name + ": " + s.sym->type->describe()));
            }
            if (s.cond) {
                expr(*s.cond);
            }
            if (s.thenS) {
                stmt(*s.thenS);
            }
            break;
        }
        case StmtKind::Loop:
            if (s.cond) {
                expr(*s.cond);
            }
            if (s.thenS) {
                stmt(*s.thenS);
            }
            break;
        case StmtKind::Switch:
            if (s.cond) {
                expr(*s.cond);
            }
            for (const CaseClause& clause : s.cases) {
                if (clause.value) {
                    expr(*clause.value);
                }
                stmtList(clause.body);
            }
            break;
        case StmtKind::Match: {
            if (s.cond) {
                expr(*s.cond);
            }
            const Type* subject = s.cond ? s.cond->type : nullptr;
            for (const MatchArm& arm : s.matchArms) {
                if (!arm.isDefault && !arm.caseName.empty() && arm.range.begin.isValid()) {
                    std::string hover = "variant case " + arm.caseName;
                    if (subject != nullptr) {
                        std::string typeName = subject->name;
                        const std::size_t angle = typeName.find('<');
                        if (angle != std::string::npos) {
                            typeName.erase(angle);
                        }
                        const Stmt* variant = findTypeDecl(typeName, StmtKind::VariantDecl);
                        if (const VariantCase* item =
                                findVariantCase(variant, arm.caseName,
                                                variant != nullptr ? variant->variantCases.size()
                                                                   : std::size_t(0))) {
                            hover = variantCaseText(typeName, *item);
                        }
                    }
                    consider(arm.range, locateVariantCase(subject, arm.caseName), code(hover));
                }
                if (arm.bindingSymbol != nullptr && arm.bindingRange.begin.isValid()) {
                    const Type* bindingType = arm.bindingSymbol->type;
                    consider(arm.bindingRange, arm.bindingRange.begin,
                             code("(binding) " + arm.binding + ": " +
                                  (bindingType != nullptr ? bindingType->describe()
                                                          : std::string("?"))));
                }
                stmtList(arm.body);
            }
            break;
        }
        case StmtKind::Destructure: {
            if (s.init) {
                expr(*s.init);
            }
            for (std::size_t i = 0; i < s.targetRanges.size(); ++i) {
                SourceLocation target = s.targetRanges[i].begin;
                std::string hover;
                if (i < s.targetSymbols.size() && s.targetSymbols[i] != nullptr) {
                    const Symbol* symbol = s.targetSymbols[i];
                    target = symbol->loc;
                    if (symbol->type != nullptr && !symbol->type->isError()) {
                        hover = code("(local) " + symbol->name + ": " + symbol->type->describe());
                    }
                }
                consider(s.targetRanges[i], target, std::move(hover));
            }
            break;
        }
        default:
            break;
        }
    }

    Sema* m_sema = nullptr;
    Unit* m_unit = nullptr;
    FileID m_root = kInvalidFileID;
    const SourceManager* m_sources = nullptr;
    std::uint32_t m_offset = 0;
    std::map<std::string, SourceLocation> m_typeDecls;
    Hit m_best;
};

//===----------------------------------------------------------------------===//
// Symbols and completion
//===----------------------------------------------------------------------===//

Json positionJson(Position position) {
    Json result = Json::object();
    result.set("line", Json::integer(position.line));
    result.set("character", Json::integer(position.character));
    return result;
}

Json rangeJson(const std::string& text, std::size_t start, std::size_t end) {
    Json result = Json::object();
    result.set("start", positionJson(positionOfOffset(text, start)));
    result.set("end", positionJson(positionOfOffset(text, end)));
    return result;
}

/// A completion candidate before it is turned into JSON, deduplicated by label.
struct Candidate {
    std::string label;
    int kind = 1;
    std::string detail;
};

void addCandidate(std::vector<Candidate>& out, std::map<std::string, std::size_t>& seen,
                  const std::string& label, int kind, const std::string& detail) {
    if (label.empty()) {
        return;
    }
    const auto it = seen.find(label);
    if (it != seen.end()) {
        if (out[it->second].detail.empty() && !detail.empty()) {
            out[it->second].detail = detail;
        }
        return;
    }
    seen.emplace(label, out.size());
    Candidate candidate;
    candidate.label = label;
    candidate.kind = kind;
    candidate.detail = detail;
    out.push_back(std::move(candidate));
}

/// Local variables declared inside `stmt` before `offset`, approximated by position.
/// Scope is not modelled precisely: a name from an earlier sibling block may be offered.
void collectLocalDecls(const Stmt& stmt, std::size_t offset, std::vector<Candidate>& out,
                       std::map<std::string, std::size_t>& seen) {
    const auto declared = [&](const Stmt& decl) {
        if (decl.name.empty() || !decl.nameRange.begin.isValid()) {
            return;
        }
        if (decl.nameRange.begin.offset >= offset) {
            return;
        }
        const Type* type = decl.varType;
        if (type == nullptr && decl.sym != nullptr) {
            type = decl.sym->type;
        }
        addCandidate(out, seen, decl.name, 6, type != nullptr ? type->describe() : "");
    };
    if (stmt.kind == StmtKind::VarDecl || stmt.kind == StmtKind::ForIn) {
        declared(stmt);
    }
    if (stmt.kind == StmtKind::Destructure && stmt.init != nullptr) {
        for (std::size_t i = 0; i < stmt.targetRanges.size(); ++i) {
            if (stmt.targetRanges[i].begin.isValid() && stmt.targetRanges[i].begin.offset < offset) {
                std::string detail;
                if (i < stmt.targetSymbols.size() && stmt.targetSymbols[i] != nullptr &&
                    stmt.targetSymbols[i]->type != nullptr) {
                    detail = stmt.targetSymbols[i]->type->describe();
                }
                if (i < stmt.targets.size()) {
                    addCandidate(out, seen, stmt.targets[i], 6, detail);
                }
            }
        }
    }
    const auto body = [&](const StmtPtr& child) {
        if (child) {
            collectLocalDecls(*child, offset, out, seen);
        }
    };
    const auto list = [&](const std::vector<StmtPtr>& children) {
        for (const StmtPtr& child : children) {
            if (child) {
                collectLocalDecls(*child, offset, out, seen);
            }
        }
    };
    switch (stmt.kind) {
    case StmtKind::FuncDecl:
        list(stmt.body);
        list(stmt.eofBody);
        break;
    case StmtKind::Block:
    case StmtKind::Wrapping:
    case StmtKind::ArenaScope:
    case StmtKind::Virtual:
        list(stmt.body);
        list(stmt.eofBody);
        break;
    case StmtKind::If:
        body(stmt.thenS);
        body(stmt.elseS);
        break;
    case StmtKind::While:
    case StmtKind::Loop:
    case StmtKind::For:
    case StmtKind::ForIn:
        if (stmt.initS) {
            collectLocalDecls(*stmt.initS, offset, out, seen);
        }
        body(stmt.thenS);
        break;
    case StmtKind::Switch:
        for (const CaseClause& clause : stmt.cases) {
            list(clause.body);
        }
        break;
    case StmtKind::Match:
        for (const MatchArm& arm : stmt.matchArms) {
            list(arm.body);
        }
        break;
    default:
        break;
    }
}

struct Document {
    std::string uri;
    std::string path;
    std::string text;
    long long version = 0;
    std::unique_ptr<Analysis> analysis;
};

//===----------------------------------------------------------------------===//
// The server
//===----------------------------------------------------------------------===//

class LanguageServer {
public:
    LanguageServer(std::istream& in, std::ostream& out)
        : m_in(in), m_out(out), m_driver(m_discard, m_discard) {}

    int run() {
        std::string payload;
        while (!m_exitRequested && readMessage(payload)) {
            Json message;
            if (!Json::parse(payload, message) || !message.isObject()) {
                Json error = Json::object();
                error.set("jsonrpc", Json::string("2.0"));
                error.set("id", Json::null());
                Json body = Json::object();
                body.set("code", Json::integer(-32700));
                body.set("message", Json::string("parse error"));
                error.set("error", std::move(body));
                writeMessage(error);
                continue;
            }
            handleMessage(message);
        }
        //  LSP says an `exit` without a preceding `shutdown` is an error, and the same
        //  reading is given to a client that closes the pipe without either: the clean path
        //  is shutdown + exit, and every other close is the client going away mid-conversation.
        return m_shutdownReceived ? 0 : 1;
    }

private:
    // -- transport ------------------------------------------------------------
    bool readMessage(std::string& payload) {
        long long contentLength = -1;
        std::string line;
        while (std::getline(m_in, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                break;
            }
            const std::size_t colon = line.find(':');
            if (colon == std::string::npos) {
                continue;
            }
            std::string name = line.substr(0, colon);
            for (char& c : name) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            if (name == "content-length") {
                contentLength = std::strtoll(line.c_str() + colon + 1, nullptr, 10);
            }
        }
        if (contentLength < 0) {
            return false;
        }
        payload.resize(static_cast<std::size_t>(contentLength));
        m_in.read(payload.data(), contentLength);
        return m_in.gcount() == contentLength;
    }

    void writeMessage(const Json& message) {
        const std::string body = message.dump();
        m_out << "Content-Length: " << body.size() << "\r\n\r\n" << body;
        m_out.flush();
    }

    void respond(const Json* id, Json result) {
        if (id == nullptr) {
            return;
        }
        Json message = Json::object();
        message.set("jsonrpc", Json::string("2.0"));
        message.set("id", *id);
        message.set("result", std::move(result));
        writeMessage(message);
    }

    void respondError(const Json* id, int code, const std::string& text) {
        if (id == nullptr) {
            return;
        }
        Json error = Json::object();
        error.set("code", Json::integer(code));
        error.set("message", Json::string(text));
        Json message = Json::object();
        message.set("jsonrpc", Json::string("2.0"));
        message.set("id", *id);
        message.set("error", std::move(error));
        writeMessage(message);
    }

    void notify(const std::string& method, Json params) {
        Json message = Json::object();
        message.set("jsonrpc", Json::string("2.0"));
        message.set("method", Json::string(method));
        message.set("params", std::move(params));
        writeMessage(message);
    }

    // -- dispatch -------------------------------------------------------------
    void handleMessage(const Json& message) {
        const Json* methodField = message.find("method");
        if (methodField == nullptr || !methodField->isString()) {
            return;   // a response (this server sends no requests) or malformed
        }
        const std::string& method = methodField->stringValue();
        const Json* id = message.find("id");
        const Json* params = message.find("params");

        if (method == "initialize") {
            return onInitialize(id);
        }
        if (method == "initialized" || method == "$/setTrace") {
            return;
        }
        if (method == "shutdown") {
            m_shutdownReceived = true;
            respond(id, Json::null());
            return;
        }
        if (method == "exit") {
            m_exitRequested = true;
            return;
        }
        if (method == "textDocument/didOpen") {
            return onDidOpen(params);
        }
        if (method == "textDocument/didChange") {
            return onDidChange(params);
        }
        if (method == "textDocument/didClose") {
            return onDidClose(params);
        }
        if (method == "textDocument/didSave" || method == "$/cancelRequest" ||
            method == "workspace/didChangeConfiguration") {
            return;
        }
        if (method == "textDocument/documentSymbol") {
            return respond(id, documentSymbols(params));
        }
        if (method == "textDocument/definition") {
            return respond(id, definition(params));
        }
        if (method == "textDocument/hover") {
            return respond(id, hover(params));
        }
        if (method == "textDocument/completion") {
            return respond(id, completion(params));
        }
        if (id != nullptr) {
            respondError(id, -32601, "method not found: " + method);
        }
    }

    void onInitialize(const Json* id) {
        Json capabilities = Json::object();
        //  The default: columns count UTF-16 code units. Stated so a client that could
        //  negotiate another encoding does not assume this server knows it.
        capabilities.set("positionEncoding", Json::string("utf-16"));
        Json sync = Json::object();
        sync.set("openClose", Json::boolean(true));
        sync.set("change", Json::integer(1));   // full text on every change
        capabilities.set("textDocumentSync", std::move(sync));
        capabilities.set("documentSymbolProvider", Json::boolean(true));
        capabilities.set("definitionProvider", Json::boolean(true));
        capabilities.set("hoverProvider", Json::boolean(true));
        Json completionOptions = Json::object();
        completionOptions.set("resolveProvider", Json::boolean(false));
        capabilities.set("completionProvider", std::move(completionOptions));

        Json result = Json::object();
        result.set("capabilities", std::move(capabilities));
        Json info = Json::object();
        info.set("name", Json::string("acvm"));
        info.set("version", Json::string(kToolVersion));
        result.set("serverInfo", std::move(info));
        respond(id, std::move(result));
    }

    // -- documents --------------------------------------------------------------
    Document* findDocument(const std::string& uri) {
        const auto it = m_documents.find(uri);
        return it != m_documents.end() ? &it->second : nullptr;
    }

    static const Json* uriOf(const Json* params) {
        if (params == nullptr) {
            return nullptr;
        }
        const Json* textDocument = params->find("textDocument");
        return textDocument != nullptr ? textDocument->find("uri") : nullptr;
    }

    void analyze(Document& document) {
        document.analysis = m_driver.analyze(document.path, document.text);
        publishDiagnostics(document);
    }

    void publishDiagnostics(const Document& document) {
        if (!document.analysis) {
            return;
        }
        const Analysis& analysis = *document.analysis;
        const SourceManager& sources = analysis.sources();
        const FileID root = analysis.rootFile();

        //  Group by file so a project file imported by this one gets its own list; the
        //  root document is always published, even empty, so stale squiggles are cleared.
        std::map<FileID, std::vector<Json>> byFile;
        byFile[root];
        for (const DiagnosticRecord& record : analysis.diagnostics()) {
            const FileID file = record.file == kInvalidFileID ? root : record.file;
            const std::string_view textView = sources.text(file);
            const std::string text(textView);

            std::size_t start = static_cast<std::size_t>(record.offset);
            std::size_t end = start + static_cast<std::size_t>(record.length);
            if (record.length == 0 || start >= text.size()) {
                start = std::min(start, text.size());
                end = start;
            } else {
                end = std::min(end, text.size());
                //  Do not underline across a line break: an LSP range may, but a caret
                //  never does and the two should agree.
                const std::size_t newline = text.find('\n', start);
                if (newline != std::string::npos && end > newline) {
                    end = newline;
                }
            }

            Json diagnostic = Json::object();
            diagnostic.set("range", rangeJson(text, start, end));
            int severity = 1;
            if (record.level == DiagLevel::Warning) {
                severity = 2;
            } else if (record.level == DiagLevel::Note) {
                severity = 3;
            }
            diagnostic.set("severity", Json::integer(severity));
            diagnostic.set("source", Json::string("acvm"));
            diagnostic.set("message", Json::string(record.message));
            byFile[file].push_back(std::move(diagnostic));
        }

        for (auto& entry : byFile) {
            const FileID file = entry.first;
            Json params = Json::object();
            params.set("uri", Json::string(file == root
                                               ? document.uri
                                               : uriFromPath(std::string(sources.path(file)))));
            //  `version` names the version of *that* document; an imported file that is not
            //  open has none, and tagging it with the root's version would be a false claim.
            if (file == root && document.version >= 0) {
                params.set("version", Json::integer(document.version));
            }
            Json list = Json::array();
            for (Json& diagnostic : entry.second) {
                list.push(std::move(diagnostic));
            }
            params.set("diagnostics", std::move(list));
            notify("textDocument/publishDiagnostics", std::move(params));
        }
    }

    void onDidOpen(const Json* params) {
        if (params == nullptr) {
            return;
        }
        const Json* textDocument = params->find("textDocument");
        if (textDocument == nullptr) {
            return;
        }
        const std::string uri = textDocument->stringAt("uri");
        if (uri.empty()) {
            return;
        }
        Document document;
        document.uri = uri;
        document.path = pathFromUri(uri);
        document.text = textDocument->stringAt("text");
        document.version = textDocument->intAt("version", 0);
        Document& stored = m_documents[uri];
        stored = std::move(document);
        analyze(stored);
    }

    void onDidChange(const Json* params) {
        const Json* uriField = uriOf(params);
        if (uriField == nullptr || !uriField->isString()) {
            return;
        }
        Document* document = findDocument(uriField->stringValue());
        if (document == nullptr) {
            return;
        }
        const Json* textDocument = params->find("textDocument");
        if (textDocument != nullptr) {
            document->version = textDocument->intAt("version", document->version);
        }
        const Json* changes = params->find("contentChanges");
        if (changes == nullptr || !changes->isArray()) {
            return;
        }
        //  Full sync: every change carries the whole text, and the last one wins.
        for (const Json& change : changes->items()) {
            if (change.isObject() && change.find("range") == nullptr) {
                document->text = change.stringAt("text", document->text);
            }
        }
        analyze(*document);
    }

    void onDidClose(const Json* params) {
        const Json* uriField = uriOf(params);
        if (uriField == nullptr || !uriField->isString()) {
            return;
        }
        const std::string uri = uriField->stringValue();
        m_documents.erase(uri);
        Json diagnostics = Json::object();
        diagnostics.set("uri", Json::string(uri));
        diagnostics.set("diagnostics", Json::array());
        notify("textDocument/publishDiagnostics", std::move(diagnostics));
    }

    // -- positions -----------------------------------------------------------------
    [[nodiscard]] std::size_t requestOffset(const Json* params, const Document& document) const {
        if (params == nullptr) {
            return 0;
        }
        const Json* position = params->find("position");
        if (position == nullptr) {
            return 0;
        }
        return offsetOfPosition(document.text, static_cast<int>(position->intAt("line", 0)),
                                static_cast<int>(position->intAt("character", 0)));
    }

    [[nodiscard]] Json rangeOfRange(const SourceManager& sources, SourceRange range) const {
        const std::string text(sources.text(range.begin.file));
        const std::size_t begin = static_cast<std::size_t>(range.begin.offset);
        const std::size_t end = range.end.isValid() ? static_cast<std::size_t>(range.end.offset)
                                                    : begin + 1;
        return rangeJson(text, begin, std::min(end, text.size()));
    }

    [[nodiscard]] Json locationOf(const Document& document, const SourceManager& sources,
                                  SourceLocation location) const {
        Json result = Json::object();
        result.set("uri", Json::string(location.file == document.analysis->rootFile()
                                           ? document.uri
                                           : uriFromPath(std::string(sources.path(location.file)))));
        const std::string text(sources.text(location.file));
        const std::size_t start = std::min<std::size_t>(location.offset, text.size());
        const std::size_t end = std::min(text.size(), start + identifierRun(text, start));
        result.set("range", rangeJson(text, start, end));
        return result;
    }

    // -- documentSymbol ---------------------------------------------------------------
    [[nodiscard]] const FuncInfo* funcInfoOf(const Sema* sema, const Stmt& decl) const {
        if (sema == nullptr) {
            return nullptr;
        }
        for (const FuncInfo& info : sema->functions()) {
            if (info.decl == &decl) {
                return &info;
            }
        }
        return nullptr;
    }

    static Json makeSymbol(const std::string& name, const std::string& detail, int kind,
                           const Json& range, const Json& selectionRange, Json children) {
        Json symbol = Json::object();
        symbol.set("name", Json::string(name));
        if (!detail.empty()) {
            symbol.set("detail", Json::string(detail));
        }
        symbol.set("kind", Json::integer(kind));
        symbol.set("range", range);
        symbol.set("selectionRange", selectionRange);
        if (children.isArray() && !children.items().empty()) {
            symbol.set("children", std::move(children));
        }
        return symbol;
    }

    Json documentSymbols(const Json* params) {
        Json list = Json::array();
        const Json* uriField = uriOf(params);
        if (uriField == nullptr || !uriField->isString()) {
            return list;
        }
        Document* document = findDocument(uriField->stringValue());
        if (document == nullptr || !document->analysis) {
            return list;
        }
        const Analysis& analysis = *document->analysis;
        const Unit* unit = analysis.unit();
        if (unit == nullptr) {
            return list;
        }
        const SourceManager& sources = analysis.sources();
        const Sema* sema = analysis.sema();
        const FileID root = analysis.rootFile();

        for (const StmtPtr& declPtr : unit->decls) {
            if (!declPtr) {
                continue;
            }
            const Stmt& decl = *declPtr;
            if (!decl.range.begin.isValid() || decl.range.begin.file != root) {
                continue;
            }
            const Json range = rangeOfRange(sources, decl.range);
            const Json selection =
                decl.nameRange.begin.isValid()
                    ? rangeOfRange(sources, decl.nameRange)
                    : range;
            switch (decl.kind) {
            case StmtKind::FuncDecl: {
                const FuncInfo* info = funcInfoOf(sema, decl);
                const std::string detail =
                    info != nullptr ? signatureText(*info) : signatureOfDecl(decl);
                list.push(makeSymbol(decl.name, detail, 12, range, selection, Json::array()));
                break;
            }
            case StmtKind::StructDecl:
            case StmtKind::UnionDecl: {
                Json children = Json::array();
                for (const FieldDecl& field : decl.fields) {
                    const std::string detail =
                        field.resolvedType != nullptr && !field.resolvedType->isError()
                            ? field.resolvedType->describe()
                            : typeNodeText(field.type.get());
                    const Json fieldRange = rangeOfRange(sources, field.range);
                    children.push(makeSymbol(field.name, detail, 8, fieldRange, fieldRange,
                                             Json::array()));
                }
                for (const StmtPtr& method : decl.methods) {
                    if (!method || !method->range.begin.isValid()) {
                        continue;
                    }
                    const FuncInfo* info = funcInfoOf(sema, *method);
                    const std::string detail =
                        info != nullptr ? signatureText(*info) : signatureOfDecl(*method);
                    children.push(makeSymbol(memberName(decl.name, method->name), detail, 6,
                                             rangeOfRange(sources, method->range),
                                             rangeOfRange(sources, method->nameRange),
                                             Json::array()));
                }
                list.push(makeSymbol(decl.name,
                                     decl.kind == StmtKind::UnionDecl ? "union" : "struct", 23,
                                     range, selection, std::move(children)));
                break;
            }
            case StmtKind::EnumDecl: {
                Json children = Json::array();
                for (const EnumItem& item : decl.items) {
                    const Json itemRange = rangeOfRange(sources, item.range);
                    children.push(makeSymbol(item.name, "= " + intText(item.evaluated), 22,
                                             itemRange, itemRange, Json::array()));
                }
                list.push(makeSymbol(decl.name, "enum", 10, range, selection,
                                     std::move(children)));
                break;
            }
            case StmtKind::VariantDecl: {
                Json children = Json::array();
                for (const VariantCase& item : decl.variantCases) {
                    const Json itemRange = rangeOfRange(sources, item.range);
                    std::string detail;
                    if (item.resolvedType != nullptr) {
                        detail = item.resolvedType->describe();
                    } else if (item.type) {
                        detail = typeNodeText(item.type.get());
                    }
                    children.push(makeSymbol(item.name, detail, 22, itemRange, itemRange,
                                             Json::array()));
                }
                for (const StmtPtr& method : decl.methods) {
                    if (!method || !method->range.begin.isValid()) {
                        continue;
                    }
                    const FuncInfo* info = funcInfoOf(sema, *method);
                    const std::string detail =
                        info != nullptr ? signatureText(*info) : signatureOfDecl(*method);
                    children.push(makeSymbol(memberName(decl.name, method->name), detail, 6,
                                             rangeOfRange(sources, method->range),
                                             rangeOfRange(sources, method->nameRange),
                                             Json::array()));
                }
                list.push(makeSymbol(decl.name, "variant", 10, range, selection,
                                     std::move(children)));
                break;
            }
            case StmtKind::VarDecl: {
                const std::string detail =
                    decl.varType != nullptr && !decl.varType->isError()
                        ? decl.varType->describe()
                        : typeNodeText(decl.type.get());
                list.push(makeSymbol(decl.name, detail, decl.isConst ? 14 : 13, range, selection,
                                     Json::array()));
                break;
            }
            default:
                break;
            }
        }
        return list;
    }

    // -- definition / hover -------------------------------------------------------------
    Json definition(const Json* params) {
        const Json* uriField = uriOf(params);
        if (uriField == nullptr || !uriField->isString()) {
            return Json::null();
        }
        Document* document = findDocument(uriField->stringValue());
        if (document == nullptr || !document->analysis || document->analysis->unit() == nullptr) {
            return Json::null();
        }
        const std::size_t offset = requestOffset(params, *document);
        SiteFinder finder(*document->analysis, static_cast<std::uint32_t>(offset));
        const Hit hit = finder.run();
        if (!hit.found || !hit.target.isValid()) {
            return Json::null();
        }
        const SourceManager& sources = document->analysis->sources();
        if (hit.target.file == kInvalidFileID || sources.path(hit.target.file).empty()) {
            return Json::null();
        }
        return locationOf(*document, sources, hit.target);
    }

    Json hover(const Json* params) {
        const Json* uriField = uriOf(params);
        if (uriField == nullptr || !uriField->isString()) {
            return Json::null();
        }
        Document* document = findDocument(uriField->stringValue());
        if (document == nullptr || !document->analysis || document->analysis->unit() == nullptr) {
            return Json::null();
        }
        const std::size_t offset = requestOffset(params, *document);
        const Analysis& analysis = *document->analysis;
        SiteFinder finder(analysis, static_cast<std::uint32_t>(offset));
        const Hit hit = finder.run();
        if (!hit.found || hit.hover.empty()) {
            return Json::null();
        }
        Json contents = Json::object();
        contents.set("kind", Json::string("markdown"));
        contents.set("value", Json::string(hit.hover));
        Json result = Json::object();
        result.set("contents", std::move(contents));
        result.set("range", rangeOfRange(analysis.sources(), hit.range));
        return result;
    }

    // -- completion -----------------------------------------------------------------------
    Json completion(const Json* params) {
        Json list = Json::array();
        const Json* uriField = uriOf(params);
        if (uriField == nullptr || !uriField->isString()) {
            return list;
        }
        Document* document = findDocument(uriField->stringValue());
        if (document == nullptr || !document->analysis) {
            return list;
        }
        const std::size_t offset = requestOffset(params, *document);
        const Analysis& analysis = *document->analysis;
        const Unit* unit = analysis.unit();
        const Sema* sema = analysis.sema();
        const FileID root = analysis.rootFile();

        std::vector<Candidate> candidates;
        std::map<std::string, std::size_t> seen;

        //  Locals and parameters of the function the cursor is in come first, so a local
        //  that shadows a global shows the local's type.
        if (unit != nullptr) {
            for (const StmtPtr& declPtr : unit->decls) {
                const Stmt* decl = declPtr.get();
                if (decl == nullptr || decl->kind != StmtKind::FuncDecl ||
                    decl->range.begin.file != root || !decl->range.begin.isValid()) {
                    continue;
                }
                if (decl->range.begin.offset > offset ||
                    (decl->range.end.isValid() && offset > decl->range.end.offset)) {
                    continue;
                }
                for (const Param& param : decl->params) {
                    if (param.isReceiver || param.name.empty()) {
                        continue;
                    }
                    addCandidate(candidates, seen, param.name, 6,
                                 param.resolvedType != nullptr ? param.resolvedType->describe()
                                                               : typeNodeText(param.type.get()));
                }
                collectLocalDecls(*decl, offset, candidates, seen);
                break;
            }
        }

        //  Declared types and enumerators, root file first so its names win.
        if (unit != nullptr) {
            for (int pass = 0; pass < 2; ++pass) {
                for (const StmtPtr& declPtr : unit->decls) {
                    const Stmt* decl = declPtr.get();
                    if (decl == nullptr || (decl->range.begin.file == root) != (pass == 0)) {
                        continue;
                    }
                    switch (decl->kind) {
                    case StmtKind::StructDecl:
                        addCandidate(candidates, seen, decl->name, 22, "struct");
                        break;
                    case StmtKind::UnionDecl:
                        addCandidate(candidates, seen, decl->name, 22, "union");
                        break;
                    case StmtKind::VariantDecl:
                        addCandidate(candidates, seen, decl->name, 22, "variant");
                        break;
                    case StmtKind::EnumDecl:
                        addCandidate(candidates, seen, decl->name, 13, "enum");
                        for (const EnumItem& item : decl->items) {
                            addCandidate(candidates, seen, item.name, 20,
                                         decl->name + " = " + intText(item.evaluated));
                        }
                        break;
                    default:
                        break;
                    }
                }
            }
        }

        //  Functions: from the tree (which knows generics and private) and from Sema (which
        //  knows the imported ones and their resolved signatures).
        if (unit != nullptr) {
            for (const StmtPtr& declPtr : unit->decls) {
                const Stmt* decl = declPtr.get();
                if (decl == nullptr || decl->kind != StmtKind::FuncDecl || decl->name.empty()) {
                    continue;
                }
                const FuncInfo* info = funcInfoOf(sema, *decl);
                addCandidate(candidates, seen, decl->name, 3,
                             info != nullptr ? signatureText(*info) : signatureOfDecl(*decl));
            }
        }
        if (sema != nullptr) {
            for (const FuncInfo& info : sema->functions()) {
                if (info.name.empty() || info.name.find('.') != std::string::npos ||
                    info.name.find('<') != std::string::npos) {
                    continue;   // methods and instantiated generics are not bare names
                }
                addCandidate(candidates, seen, info.name, 3, signatureText(info));
            }
            for (const GlobalInfo& global : sema->globals()) {
                addCandidate(candidates, seen, global.name, 6,
                             global.type != nullptr ? global.type->describe() : "");
            }
        }

        static const char* const kKeywords[] = {
            "unsigned", "const", "comptime", "global", "function", "import", "library",
            "module", "private", "event", "process", "is_cf", "eof", "virtual",
            "arena_scope", "wrapping", "variant", "match", "struct", "enum", "union",
            "vector", "return", "pass", "next", "if", "else", "while", "for", "in", "loop",
            "switch", "case", "default", "fallthrough", "break", "continue", "as", "true",
            "false", "null", "sizeof", "alignof"};
        for (const char* keyword : kKeywords) {
            addCandidate(candidates, seen, keyword, 14, "keyword");
        }
        static const char* const kTypes[] = {"int",  "float", "double", "char", "bool",
                                             "void", "string", "ptr",   "vector"};
        for (const char* type : kTypes) {
            addCandidate(candidates, seen, type, 14, "type");
        }

        std::sort(candidates.begin(), candidates.end(),
                  [](const Candidate& a, const Candidate& b) { return a.label < b.label; });
        for (const Candidate& candidate : candidates) {
            Json item = Json::object();
            item.set("label", Json::string(candidate.label));
            item.set("kind", Json::integer(candidate.kind));
            if (!candidate.detail.empty()) {
                item.set("detail", Json::string(candidate.detail));
            }
            list.push(std::move(item));
        }
        return list;
    }

    std::istream& m_in;
    std::ostream& m_out;
    std::ostringstream m_discard;
    Driver m_driver;
    std::map<std::string, Document> m_documents;
    bool m_shutdownReceived = false;
    bool m_exitRequested = false;
};

} // namespace

int lsp(std::istream& in, std::ostream& out) {
    LanguageServer server(in, out);
    return server.run();
}

} // namespace acvm::tooling
