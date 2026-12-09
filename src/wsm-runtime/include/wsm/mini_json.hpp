#pragma once
// A tiny JSON reader/writer for the settings files and request bodies of the notification, link and
// backup features. Header only, no OS dependencies (unit tested). It is strict enough to refuse junk,
// small enough to read in one sitting: objects, arrays, strings (with \uXXXX), numbers, true/false/null.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace wsm::runtime::mj {

struct Value {
    enum class T { Null, Bool, Num, Str, Arr, Obj } t = T::Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Value> a;
    std::vector<std::pair<std::string, Value>> o;

    bool is_obj() const { return t == T::Obj; }
    bool is_arr() const { return t == T::Arr; }
    bool is_str() const { return t == T::Str; }
    const Value* get(const std::string& k) const {
        if (t != T::Obj) return nullptr;
        for (auto& kv : o) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    std::string str(const std::string& k, const std::string& def = {}) const {
        auto* v = get(k); return v && v->t == T::Str ? v->s : def;
    }
    bool boolean(const std::string& k, bool def) const {
        auto* v = get(k); return v && v->t == T::Bool ? v->b : def;
    }
    double num(const std::string& k, double def) const {
        auto* v = get(k); return v && v->t == T::Num ? v->n : def;
    }
};

namespace detail {
struct Parser {
    const std::string& s; size_t i = 0; int depth = 0; bool ok = true;
    explicit Parser(const std::string& in) : s(in) {}
    void ws() { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i; }
    static void utf8(std::string& o, uint32_t c) {
        if (c < 0x80) o.push_back(static_cast<char>(c));
        else if (c < 0x800) { o.push_back(static_cast<char>(0xC0 | (c >> 6))); o.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
        else if (c < 0x10000) { o.push_back(static_cast<char>(0xE0 | (c >> 12))); o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F))); o.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
        else { o.push_back(static_cast<char>(0xF0 | (c >> 18))); o.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F))); o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F))); o.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
    }
    bool hex4(uint32_t& v) {
        if (i + 4 > s.size()) return false;
        v = 0;
        for (int k = 0; k < 4; ++k) {
            char c = s[i++]; v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool string(std::string& out) {
        if (i >= s.size() || s[i] != '"') return false;
        ++i;
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') { out.push_back(c); continue; }
            if (i >= s.size()) return false;
            char e = s[i++];
            switch (e) {
                case '"': out.push_back('"'); break; case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break; case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break; case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break; case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        i += 2; uint32_t lo;
                        if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    utf8(out, cp); break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool value(Value& v) {
        if (++depth > 32) return false;
        struct G { int& d; ~G() { --d; } } g{depth};
        ws();
        if (i >= s.size()) return false;
        char c = s[i];
        if (c == '{') {
            ++i; v.t = Value::T::Obj; ws();
            if (i < s.size() && s[i] == '}') { ++i; return true; }
            for (;;) {
                ws(); std::string k;
                if (!string(k)) return false;
                ws(); if (i >= s.size() || s[i++] != ':') return false;
                Value x; if (!value(x)) return false;
                v.o.emplace_back(std::move(k), std::move(x));
                ws(); if (i >= s.size()) return false;
                if (s[i] == ',') { ++i; continue; }
                if (s[i] == '}') { ++i; return true; }
                return false;
            }
        }
        if (c == '[') {
            ++i; v.t = Value::T::Arr; ws();
            if (i < s.size() && s[i] == ']') { ++i; return true; }
            for (;;) {
                Value x; if (!value(x)) return false;
                v.a.push_back(std::move(x));
                ws(); if (i >= s.size()) return false;
                if (s[i] == ',') { ++i; continue; }
                if (s[i] == ']') { ++i; return true; }
                return false;
            }
        }
        if (c == '"') { v.t = Value::T::Str; return string(v.s); }
        if (s.compare(i, 4, "true") == 0) { i += 4; v.t = Value::T::Bool; v.b = true; return true; }
        if (s.compare(i, 5, "false") == 0) { i += 5; v.t = Value::T::Bool; v.b = false; return true; }
        if (s.compare(i, 4, "null") == 0) { i += 4; v.t = Value::T::Null; return true; }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const char* b = s.c_str() + i; char* e = nullptr;
            double d = std::strtod(b, &e);
            if (e == b) return false;
            i += static_cast<size_t>(e - b); v.t = Value::T::Num; v.n = d; return true;
        }
        return false;
    }
};
}  // namespace detail

// False for anything that isn't exactly one JSON value (trailing junk is refused).
inline bool parse(const std::string& text, Value& out) {
    detail::Parser p(text);
    Value v;
    if (!p.value(v)) return false;
    p.ws();
    if (p.i != text.size()) return false;
    out = std::move(v);
    return true;
}

inline std::string quote(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break; case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break; case '\r': o += "\\r"; break; case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
                else o.push_back(static_cast<char>(c));
        }
    }
    return o + "\"";
}

}  // namespace wsm::runtime::mj
