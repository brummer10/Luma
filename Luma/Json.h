/*
 * Json.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <cmath>
#include <cstdio>
#include <locale>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

/****************************************************************
    Json.h - a small JSON value with parser and writer, used for
    the session file. Objects keep the order of their keys.

    The names of the types end in T: X11 defines macros like Bool.
****************************************************************/

class Json {
public:
    enum Type { NullT, BoolT, NumberT, StringT, ArrayT, ObjectT };

    Json() = default;
    Json(bool b) : type_(BoolT), b_(b) {}
    Json(int n) : type_(NumberT), n_(n) {}
    Json(double n) : type_(NumberT), n_(n) {}
    Json(const char* s) : type_(StringT), s_(s) {}
    Json(const std::string& s) : type_(StringT), s_(s) {}

    static Json array()  { Json j; j.type_ = ArrayT;  return j; }
    static Json object() { Json j; j.type_ = ObjectT; return j; }

    Type type() const { return type_; }
    bool is_null() const { return type_ == NullT; }
    bool is_object() const { return type_ == ObjectT; }
    bool is_array() const { return type_ == ArrayT; }
    bool is_string() const { return type_ == StringT; }
    bool is_number() const { return type_ == NumberT; }
    bool is_bool() const { return type_ == BoolT; }

    /*--- building --------------------------------------------------*/

    // object: set (or replace) a key
    Json& set(const std::string& key, Json v) {
        if (type_ != ObjectT) { *this = object(); }
        for (auto& kv : o_)
            if (kv.first == key) { kv.second = std::move(v); return *this; }
        o_.emplace_back(key, std::move(v));
        return *this;
    }

    // array: append
    Json& push(Json v) {
        if (type_ != ArrayT) { *this = array(); }
        a_.push_back(std::move(v));
        return *this;
    }

    /*--- reading ---------------------------------------------------*/

    // nullptr when this is no object or the key is missing
    const Json* find(const std::string& key) const {
        if (type_ != ObjectT) return nullptr;
        for (auto& kv : o_) if (kv.first == key) return &kv.second;
        return nullptr;
    }

    const std::vector<Json>& items() const { return a_; }
    const std::vector<std::pair<std::string, Json>>& members() const { return o_; }

    std::string str(const std::string& def = "") const { return type_ == StringT ? s_ : def; }
    double num(double def = 0) const { return type_ == NumberT ? n_ : def; }
    bool boolean(bool def = false) const { return type_ == BoolT ? b_ : def; }

    std::string get_str(const std::string& k, const std::string& def = "") const {
        const Json* j = find(k); return j ? j->str(def) : def;
    }
    double get_num(const std::string& k, double def = 0) const {
        const Json* j = find(k); return j ? j->num(def) : def;
    }
    bool get_bool(const std::string& k, bool def = false) const {
        const Json* j = find(k); return j ? j->boolean(def) : def;
    }

    /*--- writing ---------------------------------------------------*/

    std::string dump(int indent = 2) const {
        std::string out;
        write(out, indent, 0);
        out += '\n';
        return out;
    }

    /*--- parsing ---------------------------------------------------*/

    // false and a message in err when the text is not valid JSON
    static bool parse(const std::string& text, Json& out, std::string& err) {
        Parser p{text, 0, 0, ""};
        p.skip_ws();
        Json v;
        if (!p.value(v)) { err = p.err; return false; }
        p.skip_ws();
        if (p.pos != text.size()) { err = p.fail("unexpected data after the value"); return false; }
        out = std::move(v);
        return true;
    }

private:
    Type type_ = NullT;
    bool b_ = false;
    double n_ = 0;
    std::string s_;
    std::vector<Json> a_;
    std::vector<std::pair<std::string, Json>> o_;

    static void escape(std::string& out, const std::string& s) {
        out += '"';
        for (unsigned char c : s) {
            switch (c) {
                case '"':  out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out += (char)c;
                    }
            }
        }
        out += '"';
    }

    static void newline(std::string& out, int indent, int level) {
        if (indent <= 0) return;
        out += '\n';
        out.append((size_t)(indent * level), ' ');
    }

    // JSON always uses '.', whatever LC_NUMERIC says
    static void write_number(std::string& out, double n) {
        if (!std::isfinite(n)) { out += '0'; return; }    // JSON has no inf/nan
        std::ostringstream os;
        os.imbue(std::locale::classic());
        if (n == std::floor(n) && std::fabs(n) < 1e15) { os.setf(std::ios::fixed); os.precision(0); }
        else os.precision(9);
        os << n;
        out += os.str();
    }

    void write(std::string& out, int indent, int level) const {
        switch (type_) {
            case NullT:   out += "null"; break;
            case BoolT:   out += b_ ? "true" : "false"; break;
            case NumberT: write_number(out, n_); break;
            case StringT: escape(out, s_); break;
            case ArrayT:
                if (a_.empty()) { out += "[]"; break; }
                out += '[';
                for (size_t i = 0; i < a_.size(); ++i) {
                    if (i) out += ',';
                    newline(out, indent, level + 1);
                    a_[i].write(out, indent, level + 1);
                }
                newline(out, indent, level);
                out += ']';
                break;
            case ObjectT:
                if (o_.empty()) { out += "{}"; break; }
                out += '{';
                for (size_t i = 0; i < o_.size(); ++i) {
                    if (i) out += ',';
                    newline(out, indent, level + 1);
                    escape(out, o_[i].first);
                    out += indent > 0 ? ": " : ":";
                    o_[i].second.write(out, indent, level + 1);
                }
                newline(out, indent, level);
                out += '}';
                break;
        }
    }

    struct Parser {
        const std::string& s;
        size_t pos;
        int depth;
        std::string err;

        std::string fail(const std::string& what) {
            int line = 1;
            for (size_t i = 0; i < pos && i < s.size(); ++i) if (s[i] == '\n') ++line;
            return what + " (line " + std::to_string(line) + ")";
        }
        bool bad(const std::string& what) { err = fail(what); return false; }

        void skip_ws() {
            while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r'))
                ++pos;
        }

        bool literal(const char* w) {
            size_t n = std::char_traits<char>::length(w);
            if (s.compare(pos, n, w) != 0) return false;
            pos += n;
            return true;
        }

        static void utf8(std::string& out, unsigned cp) {
            if (cp < 0x80) out += (char)cp;
            else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
            else if (cp < 0x10000) {
                out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F));
                out += (char)(0x80 | (cp & 0x3F));
            } else {
                out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F));
                out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
            }
        }

        bool hex4(unsigned& v) {
            if (pos + 4 > s.size()) return false;
            v = 0;
            for (int i = 0; i < 4; ++i) {
                char c = s[pos++];
                v <<= 4;
                if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
                else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
                else return false;
            }
            return true;
        }

        bool string(std::string& out) {
            ++pos;                              // opening quote
            out.clear();
            while (pos < s.size()) {
                unsigned char c = (unsigned char)s[pos++];
                if (c == '"') return true;
                if (c < 0x20) return bad("control character in string");
                if (c != '\\') { out += (char)c; continue; }
                if (pos >= s.size()) break;
                char e = s[pos++];
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        unsigned cp;
                        if (!hex4(cp)) return bad("bad \\u escape");
                        if (cp >= 0xD800 && cp < 0xDC00) {      // surrogate pair
                            unsigned lo;
                            if (s.compare(pos, 2, "\\u") != 0) return bad("lone surrogate");
                            pos += 2;
                            if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return bad("bad surrogate pair");
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            return bad("lone surrogate");
                        }
                        utf8(out, cp);
                        break;
                    }
                    default: return bad("bad escape");
                }
            }
            return bad("unterminated string");
        }

        bool value(Json& out) {
            if (pos >= s.size()) return bad("unexpected end");
            if (++depth > 64) return bad("nested too deep");
            bool ok = value_inner(out);
            --depth;
            return ok;
        }

        bool value_inner(Json& out) {
            char c = s[pos];
            if (c == '{') {
                ++pos;
                out = Json::object();
                skip_ws();
                if (pos < s.size() && s[pos] == '}') { ++pos; return true; }
                for (;;) {
                    skip_ws();
                    if (pos >= s.size() || s[pos] != '"') return bad("object key expected");
                    std::string key;
                    if (!string(key)) return false;
                    skip_ws();
                    if (pos >= s.size() || s[pos] != ':') return bad("':' expected");
                    ++pos;
                    skip_ws();
                    Json v;
                    if (!value(v)) return false;
                    out.set(key, std::move(v));
                    skip_ws();
                    if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                    if (pos < s.size() && s[pos] == '}') { ++pos; return true; }
                    return bad("',' or '}' expected");
                }
            }
            if (c == '[') {
                ++pos;
                out = Json::array();
                skip_ws();
                if (pos < s.size() && s[pos] == ']') { ++pos; return true; }
                for (;;) {
                    skip_ws();
                    Json v;
                    if (!value(v)) return false;
                    out.push(std::move(v));
                    skip_ws();
                    if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                    if (pos < s.size() && s[pos] == ']') { ++pos; return true; }
                    return bad("',' or ']' expected");
                }
            }
            if (c == '"') {
                std::string str;
                if (!string(str)) return false;
                out = Json(str);
                return true;
            }
            if (c == 't') { if (!literal("true"))  return bad("bad literal"); out = Json(true);  return true; }
            if (c == 'f') { if (!literal("false")) return bad("bad literal"); out = Json(false); return true; }
            if (c == 'n') { if (!literal("null"))  return bad("bad literal"); out = Json();      return true; }
            if (c == '-' || (c >= '0' && c <= '9')) {
                size_t end = s.find_first_not_of("+-.0123456789eE", pos);
                if (end == std::string::npos) end = s.size();
                std::istringstream is(s.substr(pos, end - pos));
                is.imbue(std::locale::classic());
                double d = 0;
                if (!(is >> d) || is.peek() != std::char_traits<char>::eof())
                    return bad("bad number");
                pos = end;
                out = Json(d);
                return true;
            }
            return bad("unexpected character");
        }
    };
};
