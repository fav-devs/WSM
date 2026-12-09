#pragma once
// A small TOML 1.0 reader for wsm.toml (docs/wsmfile.md). Header only, no OS dependencies, unit tested on Linux
// (tests/wsm_wsmfile_tests.cpp). Every value and key keeps the line and column it came from, so validation errors
// can point at the exact spot.
//
// Supported: comments, bare / "basic" / 'literal' keys, dotted keys, [tables], [[arrays of tables]], basic and
// literal strings (single and multi-line, all escapes), integers (decimal with _, 0x, 0o, 0b), floats (incl. inf,
// nan), booleans, arrays (multi-line, trailing comma, comments), inline tables. Not supported (refused with a clear
// message, wsm.toml never needs them): offset date-times, local dates and times.
// Limits: 1 MiB of text, nesting depth 32.
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <sstream>
#include <locale>
#include <limits>
#include <utility>
#include <vector>

namespace wsm::wsmfile::toml {

struct Pos { int line = 0, col = 0, src = 0; };   // src: which file (index into the caller's list)

struct Value;
struct KeyValue;                         // { first: key, second: value }, defined after Value (see below)
using Table = std::vector<KeyValue>;

struct Value {
    enum class T { None, Str, Int, Float, Bool, Arr, Tab } t = T::None;
    std::string s;
    int64_t i = 0;
    double f = 0;
    bool b = false;
    std::vector<Value> a;
    Table tab;
    Pos pos;              // where the value starts (for tables: the header or the first key)
    Pos key_pos;          // where its key was written (in its parent table)
    // Table bookkeeping (TOML's rules on redefinition).
    bool explicit_header = false;   // defined by a [header]
    bool inline_table = false;      // { ... }: closed, nothing may be added later
    bool dotted = false;            // created by a dotted key (a.b = 1)
    bool aot = false;               // array created by [[header]]

    bool is_str() const { return t == T::Str; }
    bool is_int() const { return t == T::Int; }
    bool is_float() const { return t == T::Float; }
    bool is_bool() const { return t == T::Bool; }
    bool is_arr() const { return t == T::Arr; }
    bool is_tab() const { return t == T::Tab; }
    const Value* get(const std::string& k) const;
    Value* get(const std::string& k);
};

// Not std::pair: pair<std::string, Value> inside Value needs Value complete, which clang with libstdc++ refuses.
struct KeyValue {
    std::string first;
    Value second;
    KeyValue() = default;
    KeyValue(std::string k, Value v) : first(std::move(k)), second(std::move(v)) {}
};

inline const Value* Value::get(const std::string& k) const {
    if (t != T::Tab) return nullptr;
    for (auto& kv : tab) if (kv.first == k) return &kv.second;
    return nullptr;
}
inline Value* Value::get(const std::string& k) {
    if (t != T::Tab) return nullptr;
    for (auto& kv : tab) if (kv.first == k) return &kv.second;
    return nullptr;
}

inline const char* type_name(Value::T t) {
    switch (t) {
        case Value::T::Str: return "string"; case Value::T::Int: return "integer"; case Value::T::Float: return "float";
        case Value::T::Bool: return "boolean"; case Value::T::Arr: return "array"; case Value::T::Tab: return "table";
        default: return "nothing";
    }
}

struct ParseError { Pos pos; std::string message; };

namespace detail {

inline constexpr size_t kMaxBytes = 1u << 20;
inline constexpr int kMaxDepth = 32;

inline void utf8_append(std::string& o, uint32_t c) {
    if (c < 0x80) o.push_back(static_cast<char>(c));
    else if (c < 0x800) { o.push_back(static_cast<char>(0xC0 | (c >> 6))); o.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
    else if (c < 0x10000) { o.push_back(static_cast<char>(0xE0 | (c >> 12))); o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F))); o.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
    else { o.push_back(static_cast<char>(0xF0 | (c >> 18))); o.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F))); o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F))); o.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
}

class Parser {
public:
    Parser(const std::string& text, int src) : s_(text), src_(src) {}

    bool run(Value& root, ParseError& err) {
        root = Value{}; root.t = Value::T::Tab; root.explicit_header = true; root.pos = {1, 1, src_};
        if (s_.size() > kMaxBytes) return fail(err, {1, 1, src_}, "the file is larger than 1 MiB");
        if (s_.compare(0, 3, "\xEF\xBB\xBF") == 0) { i_ = 3; col_ = 1; }   // UTF-8 byte order mark
        if (!valid_utf8()) return fail(err, bad_utf8_, "the file is not valid UTF-8");
        Value* cur = &root;
        while (!eof()) {
            skip_ws();
            if (eof()) break;
            char c = peek();
            if (c == '#') { if (!comment(err)) return false; continue; }
            if (c == '\n' || c == '\r') { if (!newline(err)) return false; continue; }
            if (c == '[') {
                if (!header(root, cur, err)) return false;
            } else {
                if (!keyval(*cur, err, 0)) return false;
            }
            skip_ws();
            if (eof()) break;
            if (peek() == '#') { if (!comment(err)) return false; }
            if (eof()) break;
            if (peek() != '\n' && peek() != '\r') return fail(err, here(), std::string("expected the end of the line, found '") + printable(peek()) + "'");
            if (!newline(err)) return false;
        }
        return true;
    }

private:
    const std::string& s_;
    int src_ = 0;
    size_t i_ = 0;
    int line_ = 1, col_ = 1;
    Pos bad_utf8_{};

    bool eof() const { return i_ >= s_.size(); }
    char peek(size_t k = 0) const { return i_ + k < s_.size() ? s_[i_ + k] : '\0'; }
    Pos here() const { return {line_, col_, src_}; }
    void adv(size_t n = 1) {
        for (size_t k = 0; k < n && i_ < s_.size(); ++k) {
            if (s_[i_] == '\n') { ++line_; col_ = 1; }
            else if ((static_cast<unsigned char>(s_[i_]) & 0xC0) != 0x80) ++col_;   // count characters, not bytes
            ++i_;
        }
    }
    static std::string printable(char c) {
        if (c == '\0') return "end of file";
        if (c == '\t') return "\\t";
        if (static_cast<unsigned char>(c) < 0x20) return "control character";
        return std::string(1, c);
    }
    bool fail(ParseError& e, Pos p, std::string m) { e.pos = p; e.message = std::move(m); return false; }

    bool valid_utf8() {
        size_t k = i_; int line = 1, col = 1;
        while (k < s_.size()) {
            const unsigned char c = static_cast<unsigned char>(s_[k]);
            size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
            if (n == 0 || k + n > s_.size()) { bad_utf8_ = {line, col, src_}; return false; }
            for (size_t j = 1; j < n; ++j) if ((static_cast<unsigned char>(s_[k + j]) & 0xC0) != 0x80) { bad_utf8_ = {line, col, src_}; return false; }
            if (c == '\n') { ++line; col = 1; } else ++col;
            k += n;
        }
        return true;
    }

    void skip_ws() { while (!eof() && (peek() == ' ' || peek() == '\t')) adv(); }

    bool comment(ParseError& err) {
        while (!eof() && peek() != '\n') {
            const unsigned char c = static_cast<unsigned char>(peek());
            if (c == '\r' && peek(1) == '\n') break;
            if ((c < 0x20 && c != '\t') || c == 0x7F) return fail(err, here(), "control characters are not allowed in comments");
            adv();
        }
        return true;
    }
    bool newline(ParseError& err) {
        if (peek() == '\r') {
            if (peek(1) != '\n') return fail(err, here(), "a carriage return must be followed by a line feed");
            adv();
        }
        adv();
        return true;
    }
    // Whitespace, newlines and comments (inside arrays).
    bool skip_ws_nl_comments(ParseError& err) {
        for (;;) {
            skip_ws();
            if (eof()) return true;
            if (peek() == '#') { if (!comment(err)) return false; continue; }
            if (peek() == '\n' || peek() == '\r') { if (!newline(err)) return false; continue; }
            return true;
        }
    }

    static bool bare_char(char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    }

    struct KeyPart { std::string name; Pos pos; };

    bool simple_key(KeyPart& out, ParseError& err) {
        out.pos = here();
        char c = peek();
        if (c == '"') {
            if (peek(1) == '"' && peek(2) == '"') return fail(err, here(), "a key cannot be a multi-line string");
            return basic_string(out.name, err);
        }
        if (c == '\'') {
            if (peek(1) == '\'' && peek(2) == '\'') return fail(err, here(), "a key cannot be a multi-line string");
            return literal_string(out.name, err);
        }
        if (!bare_char(c)) {
            if (c == '=') return fail(err, here(), "a key is missing before '='");
            return fail(err, here(), std::string("unexpected '") + printable(c) + "': a key may contain only letters, digits, '_' and '-' (quote it otherwise)");
        }
        while (!eof() && bare_char(peek())) { out.name.push_back(peek()); adv(); }
        return true;
    }

    bool key(std::vector<KeyPart>& parts, ParseError& err) {
        for (;;) {
            skip_ws();
            KeyPart p;
            if (!simple_key(p, err)) return false;
            parts.push_back(std::move(p));
            skip_ws();
            if (peek() != '.') return true;
            adv();
        }
    }

    static std::string join(const std::vector<KeyPart>& parts, size_t n) {
        std::string o;
        for (size_t k = 0; k < n && k < parts.size(); ++k) { if (k) o += '.'; o += parts[k].name; }
        return o;
    }

    bool header(Value& root, Value*& cur, ParseError& err) {
        const Pos at = here();
        adv();
        const bool aot = peek() == '[';
        if (aot) adv();
        std::vector<KeyPart> parts;
        if (!key(parts, err)) return false;
        skip_ws();
        if (peek() != ']') return fail(err, here(), aot ? "expected ']]' to close the table array header" : "expected ']' to close the table header");
        adv();
        if (aot) {
            if (peek() != ']') return fail(err, here(), "expected ']]' to close the table array header");
            adv();
        }
        // Walk/create the parent tables.
        Value* t = &root;
        for (size_t k = 0; k + 1 < parts.size(); ++k) {
            Value* next = t->get(parts[k].name);
            if (!next) {
                t->tab.emplace_back(parts[k].name, Value{});
                next = &t->tab.back().second;
                next->t = Value::T::Tab; next->pos = parts[k].pos; next->key_pos = parts[k].pos;
            } else if (next->is_arr() && next->aot) {
                next = &next->a.back();
            } else if (!next->is_tab()) {
                return fail(err, parts[k].pos, "'" + join(parts, k + 1) + "' is already a " + type_name(next->t) + ", not a table");
            } else if (next->inline_table) {
                return fail(err, parts[k].pos, "'" + join(parts, k + 1) + "' is an inline table and cannot be extended");
            }
            t = next;
        }
        const KeyPart& last = parts.back();
        Value* existing = t->get(last.name);
        if (aot) {
            if (!existing) {
                t->tab.emplace_back(last.name, Value{});
                existing = &t->tab.back().second;
                existing->t = Value::T::Arr; existing->aot = true; existing->pos = at; existing->key_pos = last.pos;
            } else if (!existing->is_arr() || !existing->aot) {
                return fail(err, at, "'" + join(parts, parts.size()) + "' is already defined as a " + std::string(existing->is_arr() ? "static array" : type_name(existing->t)) +
                                     " (line " + std::to_string(existing->key_pos.line) + "), it cannot become an array of tables");
            }
            if (existing->a.size() >= 10000) return fail(err, at, "too many [[" + join(parts, parts.size()) + "]] entries");
            Value elem; elem.t = Value::T::Tab; elem.explicit_header = true; elem.pos = at; elem.key_pos = last.pos;
            existing->a.push_back(std::move(elem));
            cur = &existing->a.back();
            return true;
        }
        if (existing) {
            if (!existing->is_tab()) return fail(err, at, "'" + join(parts, parts.size()) + "' is already defined as a " + type_name(existing->t) +
                                                              " on line " + std::to_string(existing->key_pos.line));
            if (existing->explicit_header || existing->dotted || existing->inline_table)
                return fail(err, at, "table [" + join(parts, parts.size()) + "] is defined twice (first on line " + std::to_string(existing->pos.line) + ")");
            existing->explicit_header = true; existing->pos = at;
            cur = existing;
            return true;
        }
        t->tab.emplace_back(last.name, Value{});
        Value& nt = t->tab.back().second;
        nt.t = Value::T::Tab; nt.explicit_header = true; nt.pos = at; nt.key_pos = last.pos;
        cur = &nt;
        return true;
    }

    bool keyval(Value& table, ParseError& err, int depth) {
        std::vector<KeyPart> parts;
        if (!key(parts, err)) return false;
        skip_ws();
        if (peek() != '=') {
            if (eof() || peek() == '\n' || peek() == '\r') return fail(err, here(), "expected '=' after the key '" + join(parts, parts.size()) + "'");
            return fail(err, here(), std::string("expected '=' after the key '") + join(parts, parts.size()) + "', found '" + printable(peek()) + "'");
        }
        adv();
        skip_ws();
        Value v;
        if (!value(v, err, depth + 1)) return false;
        v.key_pos = parts.back().pos;
        // Dotted keys create (or extend) tables made by dotted keys in this same table.
        Value* t = &table;
        for (size_t k = 0; k + 1 < parts.size(); ++k) {
            Value* next = t->get(parts[k].name);
            if (!next) {
                t->tab.emplace_back(parts[k].name, Value{});
                next = &t->tab.back().second;
                next->t = Value::T::Tab; next->dotted = true; next->pos = parts[k].pos; next->key_pos = parts[k].pos;
            } else if (!next->is_tab() || next->inline_table || next->explicit_header || !next->dotted) {
                return fail(err, parts[k].pos, "'" + join(parts, k + 1) + "' is already defined (line " + std::to_string(next->key_pos.line) +
                                               "), it cannot be extended with a dotted key here");
            }
            t = next;
        }
        if (Value* dup = t->get(parts.back().name))
            return fail(err, parts.back().pos, "'" + join(parts, parts.size()) + "' is defined twice (first on line " + std::to_string(dup->key_pos.line) + ")");
        t->tab.emplace_back(parts.back().name, std::move(v));
        return true;
    }

    bool value(Value& v, ParseError& err, int depth) {
        if (depth > kMaxDepth) return fail(err, here(), "values are nested too deeply");
        v.pos = here();
        if (eof() || peek() == '\n' || peek() == '\r' || peek() == '#') return fail(err, here(), "a value is missing after '='");
        const char c = peek();
        if (c == '"') {
            v.t = Value::T::Str;
            if (peek(1) == '"' && peek(2) == '"') return ml_basic_string(v.s, err);
            return basic_string(v.s, err);
        }
        if (c == '\'') {
            v.t = Value::T::Str;
            if (peek(1) == '\'' && peek(2) == '\'') return ml_literal_string(v.s, err);
            return literal_string(v.s, err);
        }
        if (c == '[') return array(v, err, depth);
        if (c == '{') return inline_table(v, err, depth);
        if (s_.compare(i_, 4, "true") == 0 && !bare_char(peek(4))) { adv(4); v.t = Value::T::Bool; v.b = true; return true; }
        if (s_.compare(i_, 5, "false") == 0 && !bare_char(peek(5))) { adv(5); v.t = Value::T::Bool; v.b = false; return true; }
        return number(v, err);
    }

    bool number(Value& v, ParseError& err) {
        const Pos at = here();
        std::string tok;
        while (!eof()) {
            char c = peek();
            if (bare_char(c) || c == '+' || c == '.' || c == ':') { tok.push_back(c); adv(); }
            else break;
        }
        if (tok.empty()) return fail(err, at, std::string("unexpected '") + printable(peek()) + "': expected a value (a string needs quotes)");
        // Dates and times: 1979-05-27, 07:32:00.
        if (tok.find(':') != std::string::npos || (tok.size() >= 10 && tok[4] == '-' && tok[7] == '-' && std::isdigit(static_cast<unsigned char>(tok[0]))))
            return fail(err, at, "dates and times are not supported in wsm.toml; write them as a string, e.g. \"03:30\"");
        std::string body = tok;
        bool neg = false;
        if (body[0] == '+' || body[0] == '-') { neg = body[0] == '-'; body.erase(0, 1); }
        if (body == "inf" || body == "nan") {
            v.t = Value::T::Float; v.f = body == "inf" ? (neg ? -HUGE_VAL : HUGE_VAL) : std::nan(""); return true;
        }
        auto digits_ok = [&](const std::string& d, int base) {
            if (d.empty() || d.front() == '_' || d.back() == '_') return false;
            for (size_t k = 0; k < d.size(); ++k) {
                char c = d[k];
                if (c == '_') { if (d[k + 1] == '_') return false; continue; }
                const bool ok = base == 16 ? std::isxdigit(static_cast<unsigned char>(c)) != 0
                              : base == 8 ? (c >= '0' && c <= '7') : base == 2 ? (c == '0' || c == '1') : (c >= '0' && c <= '9');
                if (!ok) return false;
            }
            return true;
        };
        auto strip = [](std::string d) { std::string o; for (char c : d) if (c != '_') o.push_back(c); return o; };
        auto bad = [&] { return fail(err, at, "'" + tok + "' is not a valid number (strings need quotes)"); };
        if (body.size() > 2 && body[0] == '0' && (body[1] == 'x' || body[1] == 'o' || body[1] == 'b')) {
            if (tok[0] == '+' || tok[0] == '-') return fail(err, at, "hexadecimal, octal and binary numbers cannot have a sign");
            const int base = body[1] == 'x' ? 16 : body[1] == 'o' ? 8 : 2;
            const std::string d = body.substr(2);
            if (!digits_ok(d, base)) return bad();
            errno = 0;
            const unsigned long long u = std::strtoull(strip(d).c_str(), nullptr, base);
            if (errno == ERANGE || u > static_cast<unsigned long long>(INT64_MAX)) return fail(err, at, "'" + tok + "' is too large");
            v.t = Value::T::Int; v.i = static_cast<int64_t>(u); return true;
        }
        const size_t dot = body.find('.'), exp = body.find_first_of("eE");
        if (dot == std::string::npos && exp == std::string::npos) {
            if (!digits_ok(body, 10)) return bad();
            if (body.size() > 1 && body[0] == '0') return fail(err, at, "'" + tok + "': leading zeros are not allowed");
            errno = 0;
            const std::string d = (neg ? "-" : "") + strip(body);
            const long long n = std::strtoll(d.c_str(), nullptr, 10);
            if (errno == ERANGE) return fail(err, at, "'" + tok + "' is too large");
            v.t = Value::T::Int; v.i = n; return true;
        }
        // Float: int part, optional .frac, optional e[+-]exp; each digit run validated.
        std::string ip = body.substr(0, std::min(dot, exp));
        if (!digits_ok(ip, 10) || (ip.size() > 1 && ip[0] == '0')) return bad();
        if (dot != std::string::npos) {
            const size_t end = exp == std::string::npos ? body.size() : exp;
            if (exp != std::string::npos && exp < dot) return bad();
            if (!digits_ok(body.substr(dot + 1, end - dot - 1), 10)) return bad();
        }
        if (exp != std::string::npos) {
            std::string e = body.substr(exp + 1);
            if (!e.empty() && (e[0] == '+' || e[0] == '-')) e.erase(0, 1);
            if (!digits_ok(e, 10)) return bad();
        }
        v.t = Value::T::Float; v.f = std::strtod(((neg ? "-" : "") + strip(body)).c_str(), nullptr);
        return true;
    }

    bool escape(std::string& out, ParseError& err) {
        const Pos at = here();
        adv();   // backslash
        const char e = peek();
        switch (e) {
            case 'b': out.push_back('\b'); adv(); return true;
            case 't': out.push_back('\t'); adv(); return true;
            case 'n': out.push_back('\n'); adv(); return true;
            case 'f': out.push_back('\f'); adv(); return true;
            case 'r': out.push_back('\r'); adv(); return true;
            case '"': out.push_back('"'); adv(); return true;
            case '\\': out.push_back('\\'); adv(); return true;
            case 'u': case 'U': {
                const int n = e == 'u' ? 4 : 8;
                adv();
                uint32_t cp = 0;
                for (int k = 0; k < n; ++k) {
                    const char h = peek();
                    if (!std::isxdigit(static_cast<unsigned char>(h))) return fail(err, at, std::string("\\") + e + " needs " + std::to_string(n) + " hexadecimal digits (Windows paths: use 'single quotes' or double the backslashes)");
                    cp = cp * 16 + static_cast<uint32_t>(std::isdigit(static_cast<unsigned char>(h)) ? h - '0' : (std::tolower(h) - 'a' + 10));
                    adv();
                }
                if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return fail(err, at, "\\" + std::string(1, e) + " escape is not a valid Unicode scalar value");
                utf8_append(out, cp);
                return true;
            }
            default:
                return fail(err, at, std::string("unknown escape '\\") + printable(e) + "' (Windows paths: use 'single quotes' or double the backslashes)");
        }
    }

    bool basic_string(std::string& out, ParseError& err) {
        const Pos at = here();
        adv();
        for (;;) {
            if (eof() || peek() == '\n' || peek() == '\r') return fail(err, at, "this string is not closed on the same line (use \"\"\" for multi-line text)");
            const char c = peek();
            if (c == '"') { adv(); return true; }
            if (c == '\\') { if (!escape(out, err)) return false; continue; }
            if ((static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == 0x7F) return fail(err, here(), "control characters must be escaped in strings");
            out.push_back(c); adv();
        }
    }
    bool literal_string(std::string& out, ParseError& err) {
        const Pos at = here();
        adv();
        for (;;) {
            if (eof() || peek() == '\n' || peek() == '\r') return fail(err, at, "this string is not closed on the same line");
            const char c = peek();
            if (c == '\'') { adv(); return true; }
            if ((static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == 0x7F) return fail(err, here(), "control characters are not allowed in literal strings");
            out.push_back(c); adv();
        }
    }
    bool ml_basic_string(std::string& out, ParseError& err) {
        const Pos at = here();
        adv(3);
        if (peek() == '\n') adv(); else if (peek() == '\r' && peek(1) == '\n') adv(2);   // a newline right after """ is trimmed
        for (;;) {
            if (eof()) return fail(err, at, "this multi-line string is never closed (\"\"\")");
            const char c = peek();
            if (c == '"' && peek(1) == '"' && peek(2) == '"') {
                // Up to two extra quotes may end the content: """a"""" is a" .
                size_t q = 3; while (peek(q) == '"' && q < 5) ++q;
                out.append(q - 3, '"'); adv(q); return true;
            }
            if (c == '\\') {
                // Line-ending backslash: trims the newline and the whitespace that follows.
                size_t k = 1; while (peek(k) == ' ' || peek(k) == '\t') ++k;
                if (peek(k) == '\n' || (peek(k) == '\r' && peek(k + 1) == '\n')) {
                    adv(k);
                    while (!eof() && (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r')) adv();
                    continue;
                }
                if (!escape(out, err)) return false;
                continue;
            }
            if (c == '\r') { if (peek(1) != '\n') return fail(err, here(), "a carriage return must be followed by a line feed"); adv(); continue; }
            if ((static_cast<unsigned char>(c) < 0x20 && c != '\t' && c != '\n') || c == 0x7F) return fail(err, here(), "control characters must be escaped in strings");
            out.push_back(c); adv();
        }
    }
    bool ml_literal_string(std::string& out, ParseError& err) {
        const Pos at = here();
        adv(3);
        if (peek() == '\n') adv(); else if (peek() == '\r' && peek(1) == '\n') adv(2);
        for (;;) {
            if (eof()) return fail(err, at, "this multi-line string is never closed (''')");
            const char c = peek();
            if (c == '\'' && peek(1) == '\'' && peek(2) == '\'') {
                size_t q = 3; while (peek(q) == '\'' && q < 5) ++q;
                out.append(q - 3, '\''); adv(q); return true;
            }
            if (c == '\r') { if (peek(1) != '\n') return fail(err, here(), "a carriage return must be followed by a line feed"); adv(); continue; }
            if ((static_cast<unsigned char>(c) < 0x20 && c != '\t' && c != '\n') || c == 0x7F) return fail(err, here(), "control characters are not allowed in literal strings");
            out.push_back(c); adv();
        }
    }

    bool array(Value& v, ParseError& err, int depth) {
        const Pos at = here();
        v.t = Value::T::Arr;
        adv();
        for (;;) {
            if (!skip_ws_nl_comments(err)) return false;
            if (eof()) return fail(err, at, "this array is never closed (missing ']')");
            if (peek() == ']') { adv(); return true; }
            Value x;
            if (!value(x, err, depth + 1)) return false;
            if (v.a.size() >= 10000) return fail(err, at, "the array has too many elements");
            v.a.push_back(std::move(x));
            if (!skip_ws_nl_comments(err)) return false;
            if (peek() == ',') { adv(); continue; }
            if (peek() == ']') { adv(); return true; }
            if (eof()) return fail(err, at, "this array is never closed (missing ']')");
            return fail(err, here(), std::string("expected ',' or ']' in the array, found '") + printable(peek()) + "'");
        }
    }

    bool inline_table(Value& v, ParseError& err, int depth) {
        const Pos at = here();
        v.t = Value::T::Tab; v.inline_table = true;
        adv();
        skip_ws();
        if (peek() == '}') { adv(); return true; }
        for (;;) {
            skip_ws();
            if (eof() || peek() == '\n' || peek() == '\r') return fail(err, at, "an inline table { ... } must be on one line");
            // Inline tables are closed: their dotted sub-tables are created here and marked inline afterwards.
            if (!keyval(v, err, depth)) return false;
            skip_ws();
            if (peek() == ',') {
                adv(); skip_ws();
                if (peek() == '}') return fail(err, here(), "a trailing comma is not allowed in an inline table");
                continue;
            }
            if (peek() == '}') { adv(); mark_inline(v); return true; }
            if (eof() || peek() == '\n' || peek() == '\r') return fail(err, at, "an inline table { ... } must be on one line");
            return fail(err, here(), std::string("expected ',' or '}' in the inline table, found '") + printable(peek()) + "'");
        }
    }
    static void mark_inline(Value& v) {
        v.inline_table = true;
        for (auto& kv : v.tab) if (kv.second.is_tab()) mark_inline(kv.second);
    }
};

}  // namespace detail

// Parses `text`; on failure `err` has the 1-based line and column and a sentence describing the problem.
inline bool parse(const std::string& text, Value& out, ParseError& err, int src = 0) {
    detail::Parser p(text, src);
    return p.run(out, err);
}

// ---------------------------------------------------------------- writing (export)

inline std::string quote(const std::string& s) {
    // Windows paths read better as 'literal' strings; only when they contain nothing a literal can't hold.
    bool literal_ok = s.find('\\') != std::string::npos && s.find('\'') == std::string::npos;
    for (unsigned char c : s) if (c < 0x20 || c == 0x7F) literal_ok = false;
    if (literal_ok) return "'" + s + "'";
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break; case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break; case '\r': o += "\\r"; break; case '\t': o += "\\t"; break;
            case '\b': o += "\\b"; break; case '\f': o += "\\f"; break;
            default:
                if (c < 0x20 || c == 0x7F) { static const char* hx = "0123456789ABCDEF"; o += "\\u00"; o.push_back(hx[c >> 4]); o.push_back(hx[c & 15]); }
                else o.push_back(static_cast<char>(c));
        }
    }
    return o + "\"";
}

inline std::string key(const std::string& k) {
    bool bare = !k.empty();
    for (char c : k) if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) bare = false;
    return bare ? k : quote(k);
}


// A whole document (used by `wsm config show` for the merged result). Plain tables become [headers], arrays of
// tables [[headers]], everything else `key = value`; parsing the output gives the same values back.
namespace detail {
inline std::string number(double d) {
    if (d != d) return "nan";
    if (d == std::numeric_limits<double>::infinity()) return "inf";
    if (d == -std::numeric_limits<double>::infinity()) return "-inf";
    std::ostringstream o; o.imbue(std::locale::classic()); o.precision(17); o << d;
    std::string s = o.str();
    if (s.find_first_of(".eE") == std::string::npos) s += ".0";
    return s;
}
inline bool is_aot(const Value& v) {
    if (!v.is_arr() || v.a.empty()) return false;
    for (auto& e : v.a) if (!e.is_tab()) return false;
    return v.aot;
}
inline std::string inline_value(const Value& v) {
    switch (v.t) {
        case Value::T::Str: return quote(v.s);
        case Value::T::Int: return std::to_string(v.i);
        case Value::T::Float: return number(v.f);
        case Value::T::Bool: return v.b ? "true" : "false";
        case Value::T::Arr: {
            std::string o = "[";
            for (size_t i = 0; i < v.a.size(); ++i) o += (i ? ", " : "") + inline_value(v.a[i]);
            return o + "]";
        }
        case Value::T::Tab: {
            if (v.tab.empty()) return "{}";
            std::string o = "{ ";
            for (size_t i = 0; i < v.tab.size(); ++i) o += (i ? ", " : "") + key(v.tab[i].first) + " = " + inline_value(v.tab[i].second);
            return o + " }";
        }
        default: return "\"\"";
    }
}
inline void write_table(std::string& o, const Value& t, const std::string& prefix) {
    for (auto& kv : t.tab) {
        const Value& v = kv.second;
        if ((v.is_tab() && !v.inline_table) || is_aot(v)) continue;
        o += key(kv.first) + " = " + inline_value(v) + "\n";
    }
    for (auto& kv : t.tab) {
        const Value& v = kv.second;
        const std::string name = prefix.empty() ? key(kv.first) : prefix + "." + key(kv.first);
        if (v.is_tab() && !v.inline_table) {
            o += "\n[" + name + "]\n";
            write_table(o, v, name);
        } else if (is_aot(v)) {
            for (auto& e : v.a) { o += "\n[[" + name + "]]\n"; write_table(o, e, name); }
        }
    }
}
}  // namespace detail

inline std::string write(const Value& doc) {
    std::string o;
    if (doc.is_tab()) detail::write_table(o, doc, "");
    return o;
}

}  // namespace wsm::wsmfile::toml
