#pragma once

#include <cctype>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace spinel {

struct JsonVal {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
    bool boolean = false;
    double num = 0.0;
    std::string str;
    std::vector<JsonVal> arr;
    std::map<std::string, JsonVal> obj;

    const JsonVal* get(const std::string& key) const {
        if (type != OBJ) return nullptr;
        auto it = obj.find(key);
        return (it == obj.end()) ? nullptr : &it->second;
    }

    std::string get_str(const std::string& key, const std::string& def = "") const {
        const JsonVal* v = get(key);
        return (v && v->type == STR) ? v->str : def;
    }
};

struct JsonParser {
    const std::string& s;
    size_t i = 0;
    bool ok = true;
    std::string error;
    size_t error_pos = 0;

    explicit JsonParser(const std::string& str) : s(str) {}

    void fail(const std::string& msg) {
        if (ok) {
            ok = false;
            error = msg;
            error_pos = i;
        }
    }

    void skip_ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) {
            ++i;
        }
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_hex4(uint32_t& out) {
        if (i + 4 > s.size()) {
            fail("truncated \\uXXXX escape");
            return false;
        }
        uint32_t val = 0;
        for (int k = 0; k < 4; ++k) {
            char c = s[i++];
            val <<= 4;
            if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(c - 'A' + 10);
            else {
                fail("invalid hex digit in \\uXXXX escape");
                return false;
            }
        }
        out = val;
        return true;
    }

    std::string parse_str() {
        skip_ws();
        if (i >= s.size() || s[i] != '"') {
            fail("expected '\"'");
            return "";
        }
        ++i;
        std::string out;
        while (i < s.size() && s[i] != '"') {
            if (s[i] == '\\') {
                ++i;
                if (i >= s.size()) {
                    fail("unterminated escape sequence");
                    return out;
                }
                char c = s[i++];
                switch (c) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) return out;
                        if (cp >= 0xD800 && cp <= 0xDBFF && i + 2 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                            i += 2;
                            uint32_t low = 0;
                            if (!parse_hex4(low)) return out;
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        out.push_back(c);
                        break;
                }
            } else {
                out.push_back(s[i++]);
            }
        }
        if (i >= s.size() || s[i] != '"') {
            fail("unterminated string");
            return out;
        }
        ++i;
        return out;
    }

    JsonVal parse_number() {
        size_t start = i;
        if (i < s.size() && s[i] == '-') ++i;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        if (i < s.size() && s[i] == '.') {
            ++i;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        if (i == start) {
            fail("invalid number");
            return {};
        }
        JsonVal v;
        v.type = JsonVal::NUM;
        try {
            v.num = std::stod(s.substr(start, i - start));
        } catch (...) {
            fail("number out of range");
        }
        return v;
    }

    JsonVal parse() {
        skip_ws();
        JsonVal v;
        if (!ok || i >= s.size()) {
            fail("unexpected end of JSON");
            return v;
        }
        char c = s[i];
        if (c == '"') {
            v.type = JsonVal::STR;
            v.str = parse_str();
            return v;
        }
        if (c == '[') {
            v.type = JsonVal::ARR;
            ++i;
            skip_ws();
            if (i < s.size() && s[i] == ']') {
                ++i;
                return v;
            }
            while (ok && i < s.size()) {
                v.arr.push_back(parse());
                skip_ws();
                if (!ok) return v;
                if (i < s.size() && s[i] == ',') {
                    ++i;
                    skip_ws();
                    continue;
                }
                if (i < s.size() && s[i] == ']') {
                    ++i;
                    return v;
                }
                fail("expected ',' or ']' in array");
                return v;
            }
            fail("unterminated array");
            return v;
        }
        if (c == '{') {
            v.type = JsonVal::OBJ;
            ++i;
            skip_ws();
            if (i < s.size() && s[i] == '}') {
                ++i;
                return v;
            }
            while (ok && i < s.size()) {
                std::string k = parse_str();
                if (!ok) return v;
                skip_ws();
                if (i >= s.size() || s[i] != ':') {
                    fail("expected ':' after object key");
                    return v;
                }
                ++i;
                v.obj[k] = parse();
                skip_ws();
                if (!ok) return v;
                if (i < s.size() && s[i] == ',') {
                    ++i;
                    skip_ws();
                    continue;
                }
                if (i < s.size() && s[i] == '}') {
                    ++i;
                    return v;
                }
                fail("expected ',' or '}' in object");
                return v;
            }
            fail("unterminated object");
            return v;
        }
        if (s.compare(i, 4, "true") == 0) {
            i += 4;
            v.type = JsonVal::BOOL;
            v.boolean = true;
            return v;
        }
        if (s.compare(i, 5, "false") == 0) {
            i += 5;
            v.type = JsonVal::BOOL;
            v.boolean = false;
            return v;
        }
        if (s.compare(i, 4, "null") == 0) {
            i += 4;
            v.type = JsonVal::NUL;
            return v;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parse_number();
        }
        fail(std::string("unexpected token '") + c + "'");
        return v;
    }
};

inline std::vector<std::string> to_str_vec(const JsonVal& v) {
    std::vector<std::string> r;
    if (v.type != JsonVal::ARR) return r;
    r.reserve(v.arr.size());
    for (const auto& e : v.arr) {
        if (e.type == JsonVal::STR) r.push_back(e.str);
    }
    return r;
}

inline std::vector<std::string> to_str_vec_opt(const JsonVal& obj, const std::string& key) {
    const JsonVal* v = obj.get(key);
    return v ? to_str_vec(*v) : std::vector<std::string>{};
}

} // namespace spinel
