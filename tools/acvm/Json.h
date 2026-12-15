//===--- Json.h - one JSON value, writer and reader for every tool ------===//
//
// Extracted from the language server so the `--json` commands and the DAP adapter share
// one encoder and one decoder. A second implementation would be a second set of escaping
// and number-formatting rules, and the one that is wrong is found by a client rather
// than by a test.
#pragma once

#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace acvm::tooling {

//===----------------------------------------------------------------------===//
// JSON
//===----------------------------------------------------------------------===//

/// Appends one Unicode code point to `out` as UTF-8. Used when decoding `\uXXXX` escapes;
/// the server's strings are UTF-8 everywhere else, so this is the one place code points
/// become bytes.
inline void appendUtf8(std::string& out, unsigned int codePoint) {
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

inline bool Json::parse(std::string_view text, Json& out) {
    JsonReader reader(text);
    return reader.read(out);
}

} // namespace acvm::tooling
