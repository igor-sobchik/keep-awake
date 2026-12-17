// Minimal JSON value, parser and serializer for the MCP server (UTF-8 in, UTF-8 out).
#pragma once
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

struct JVal {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    double n = 0;
    bool isInt = false;
    std::string s;
    std::vector<JVal> items;          // Arr values, Obj values
    std::vector<std::string> keys;    // Obj keys (parallel to items)

    const JVal* get(const char* key) const {
        if (type != Obj) return nullptr;
        for (size_t i = 0; i < keys.size(); ++i)
            if (keys[i] == key) return &items[i];
        return nullptr;
    }
};

class JParser {
public:
    explicit JParser(const std::string& text) : p_(text.c_str()), end_(text.c_str() + text.size()) {}

    bool parse(JVal& out) {
        ws();
        if (!value(out)) return false;
        ws();
        return p_ == end_;
    }

private:
    const char* p_;
    const char* end_;

    void ws() { while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) ++p_; }

    bool lit(const char* word) {
        size_t n = strlen(word);
        if ((size_t)(end_ - p_) < n || strncmp(p_, word, n) != 0) return false;
        p_ += n;
        return true;
    }

    static void putUtf8(std::string& o, unsigned cp) {
        if (cp < 0x80) o += (char)cp;
        else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
        else { o += (char)(0xF0 | (cp >> 18)); o += (char)(0x80 | ((cp >> 12) & 0x3F)); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
    }

    bool hex4(unsigned& v) {
        if (end_ - p_ < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = *p_++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else return false;
        }
        return true;
    }

    bool str(std::string& o) {
        if (p_ >= end_ || *p_ != '"') return false;
        ++p_;
        while (p_ < end_) {
            char c = *p_++;
            if (c == '"') return true;
            if (c != '\\') { o += c; continue; }
            if (p_ >= end_) return false;
            char e = *p_++;
            switch (e) {
                case '"': o += '"'; break;
                case '\\': o += '\\'; break;
                case '/': o += '/'; break;
                case 'b': o += '\b'; break;
                case 'f': o += '\f'; break;
                case 'n': o += '\n'; break;
                case 'r': o += '\r'; break;
                case 't': o += '\t'; break;
                case 'u': {
                    unsigned cp;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && end_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
                        p_ += 2;
                        unsigned lo;
                        if (!hex4(lo)) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    putUtf8(o, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool value(JVal& v) {
        if (p_ >= end_) return false;
        char c = *p_;
        if (c == '{') {
            v.type = JVal::Obj;
            ++p_;
            ws();
            if (p_ < end_ && *p_ == '}') { ++p_; return true; }
            for (;;) {
                ws();
                std::string k;
                if (!str(k)) return false;
                ws();
                if (p_ >= end_ || *p_ != ':') return false;
                ++p_;
                ws();
                JVal child;
                if (!value(child)) return false;
                v.keys.push_back(std::move(k));
                v.items.push_back(std::move(child));
                ws();
                if (p_ < end_ && *p_ == ',') { ++p_; continue; }
                if (p_ < end_ && *p_ == '}') { ++p_; return true; }
                return false;
            }
        }
        if (c == '[') {
            v.type = JVal::Arr;
            ++p_;
            ws();
            if (p_ < end_ && *p_ == ']') { ++p_; return true; }
            for (;;) {
                ws();
                JVal child;
                if (!value(child)) return false;
                v.items.push_back(std::move(child));
                ws();
                if (p_ < end_ && *p_ == ',') { ++p_; continue; }
                if (p_ < end_ && *p_ == ']') { ++p_; return true; }
                return false;
            }
        }
        if (c == '"') { v.type = JVal::Str; return str(v.s); }
        if (lit("true")) { v.type = JVal::Bool; v.b = true; return true; }
        if (lit("false")) { v.type = JVal::Bool; v.b = false; return true; }
        if (lit("null")) { v.type = JVal::Null; return true; }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const char* start = p_;
            while (p_ < end_ && strchr("+-0123456789.eE", *p_)) ++p_;
            std::string num(start, p_);
            char* e = nullptr;
            v.type = JVal::Num;
            v.n = strtod(num.c_str(), &e);
            v.isInt = num.find_first_of(".eE") == std::string::npos;
            return e && *e == '\0';
        }
        return false;
    }
};

inline std::string JQuote(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
                else o += (char)c;
        }
    }
    return o + "\"";
}

inline std::string JDump(const JVal& v) {
    switch (v.type) {
        case JVal::Null: return "null";
        case JVal::Bool: return v.b ? "true" : "false";
        case JVal::Num: {
            char b[64];
            if (v.isInt) snprintf(b, sizeof(b), "%.0f", v.n);
            else snprintf(b, sizeof(b), "%.17g", v.n);
            return b;
        }
        case JVal::Str: return JQuote(v.s);
        case JVal::Arr: {
            std::string o = "[";
            for (size_t i = 0; i < v.items.size(); ++i) { if (i) o += ","; o += JDump(v.items[i]); }
            return o + "]";
        }
        case JVal::Obj: {
            std::string o = "{";
            for (size_t i = 0; i < v.items.size(); ++i) {
                if (i) o += ",";
                o += JQuote(v.keys[i]) + ":" + JDump(v.items[i]);
            }
            return o + "}";
        }
    }
    return "null";
}
