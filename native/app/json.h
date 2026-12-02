// Minimal UTF-8 JSON parser (UTF-16 strings), escaper, and object builder.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include "util.h"

namespace app {

struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false; double num = 0; std::wstring str;
    std::vector<Json> arr; std::vector<std::pair<std::wstring, Json>> obj;

    const Json *get(const wchar_t *k) const { if (type != Object) return nullptr; for (const auto &kv : obj) if (kv.first == k) return &kv.second; return nullptr; }
    std::wstring text(const wchar_t *k, const std::wstring &def = L"") const { const Json *v = get(k); return v && v->type == String ? v->str : def; }
    double number(const wchar_t *k, double def = 0) const { const Json *v = get(k); return v && v->type == Number ? v->num : def; }
    bool flag(const wchar_t *k, bool def = false) const { const Json *v = get(k); return v && v->type == Bool ? v->b : def; }
    bool has(const wchar_t *k) const { const Json *v = get(k); return v && v->type != Null; }
};

class JsonParser {
public:
    explicit JsonParser(const std::string &s) : s_(s) {}
    bool parse(Json &out) {
        if (s_.size() >= 3 && (unsigned char)s_[0] == 0xEF && (unsigned char)s_[1] == 0xBB && (unsigned char)s_[2] == 0xBF) i_ = 3;
        return value(out, 0) && (ws(), i_ == s_.size());
    }

private:
    const std::string &s_; size_t i_ = 0;
    void ws() { while (i_ < s_.size() && s_[i_] && strchr(" \t\n\r", s_[i_])) i_++; }
    bool lit(const char *w) { size_t n = strlen(w); return s_.compare(i_, n, w) == 0 && (i_ += n, true); }

    bool value(Json &out, int depth) {
        if (depth > 64) return false;
        ws(); if (i_ >= s_.size()) return false;
        char c = s_[i_];
        if (c == '{' || c == '[') return container(out, c == '{' ? Json::Object : Json::Array, c == '{' ? '}' : ']', depth);
        if (c == '"') return (out.type = Json::String, string(out.str));
        if (c == 't' && lit("true")) return (out.type = Json::Bool, out.b = true, true);
        if (c == 'f' && lit("false")) return (out.type = Json::Bool, true);
        if (c == 'n' && lit("null")) return (out.type = Json::Null, true);
        if (c == '-' || (c >= '0' && c <= '9')) {
            char *end = nullptr; out.num = strtod(s_.c_str() + i_, &end);
            return end != s_.c_str() + i_ && (i_ = (size_t)(end - s_.c_str()), out.type = Json::Number, true);
        }
        return false;
    }

    bool container(Json &out, Json::Type kind, char close, int depth) {
        out.type = kind; i_++; ws();
        if (i_ < s_.size() && s_[i_] == close) return (i_++, true);
        for (;;) {
            ws(); std::wstring key;
            if (kind == Json::Object) {
                if (i_ >= s_.size() || s_[i_] != '"' || !string(key)) return false;
                ws(); if (i_ >= s_.size() || s_[i_++] != ':') return false;
            }
            Json v; if (!value(v, depth + 1)) return false;
            if (kind == Json::Object) out.obj.emplace_back(std::move(key), std::move(v)); else out.arr.push_back(std::move(v));
            ws(); if (i_ >= s_.size()) return false;
            if (s_[i_] == ',') { i_++; continue; }
            return s_[i_] == close && (i_++, true);
        }
    }

    bool hex4(unsigned &u) {
        if (i_ + 4 > s_.size()) return false;
        u = 0;
        for (int k = 0; k < 4; k++) {
            char c = s_[i_ + k];
            int h = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (h < 0) return false;
            u = u * 16 + h;
        }
        return (i_ += 4, true);
    }

    bool string(std::wstring &out) {
        i_++; std::string raw;
        while (i_ < s_.size()) {
            char c = s_[i_++];
            if (c == '"') return (out = wide(raw), true);
            if (c != '\\') { raw += c; continue; }
            if (i_ >= s_.size()) return false;
            char e = s_[i_++];
            static constexpr char esc[] = "\"\\/bfnrt", rep[] = "\"\\/\b\f\n\r\t";
            if (const char *p = e ? strchr(esc, e) : nullptr) { raw += rep[p - esc]; continue; }
            unsigned u, lo; if (e != 'u' || !hex4(u)) return false;
            if (u >= 0xD800 && u <= 0xDBFF && i_ + 6 <= s_.size() && s_[i_] == '\\' && s_[i_ + 1] == 'u') {
                size_t save = i_; i_ += 2;
                if (hex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF) u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00); else i_ = save;
            }
            if (u < 0x80) raw += (char)u;
            else if (u < 0x800) raw += {(char)(0xC0 | (u >> 6)), (char)(0x80 | (u & 0x3F))};
            else if (u < 0x10000) raw += {(char)(0xE0 | (u >> 12)), (char)(0x80 | ((u >> 6) & 0x3F)), (char)(0x80 | (u & 0x3F))};
            else raw += {(char)(0xF0 | (u >> 18)), (char)(0x80 | ((u >> 12) & 0x3F)), (char)(0x80 | ((u >> 6) & 0x3F)), (char)(0x80 | (u & 0x3F))};
        }
        return false;
    }
};

inline bool parseJson(const std::string &s, Json &out) { return JsonParser(s).parse(out); }

inline std::string jsonEscape(const std::string &s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += (char)c; }
        else if (c == '\n') out += "\\n"; else if (c == '\r') out += "\\r"; else if (c == '\t') out += "\\t";
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); out += b; }
        else out += (char)c;
    }
    return out + "\"";
}
inline std::string jsonString(const std::wstring &w) { return jsonEscape(utf8(w)); }

struct JObj {
    std::string s = "{"; bool first = true;
    JObj &raw(const char *k, const std::string &v) { s += std::string(first ? "" : ",") + jsonEscape(k) + ":" + v; first = false; return *this; }
    JObj &str(const char *k, const std::string &v) { return raw(k, jsonEscape(v)); }
    JObj &str(const char *k, const std::wstring &v) { return raw(k, jsonString(v)); }
    JObj &num(const char *k, long long v) { return raw(k, std::to_string(v)); }
    JObj &flag(const char *k, bool v) { return raw(k, v ? "true" : "false"); }
    std::string done() const { return s + "}"; }
};

}  // namespace app
