#pragma once

#include "toml_parser.hpp"

#include <cctype>
#include <map>
#include <string>
#include <vector>

namespace spinel {

struct DepHelperSpec {
    std::string mapped_config; // implementation | compileOnly | runtimeOnly | api
    bool transitive = true;
    std::string default_ext;   // "", "jar", "aar"
};

inline std::string dh_trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

inline size_t dh_find_matching(const std::string& s, size_t open_pos, char open_c, char close_c) {
    int depth = 0;
    bool in_dq = false, in_sq = false;
    for (size_t i = open_pos; i < s.size(); ++i) {
        char c = s[i];
        if (c == '\\' && (in_dq || in_sq)) { ++i; continue; }
        if (c == '"' && !in_sq) in_dq = !in_dq;
        else if (c == '\'' && !in_dq) in_sq = !in_sq;
        else if (!in_dq && !in_sq) {
            if (c == open_c) ++depth;
            else if (c == close_c) {
                --depth;
                if (depth == 0) return i;
            }
        }
    }
    return std::string::npos;
}

inline std::vector<std::string> dh_quoted_strings(const std::string& s) {
    std::vector<std::string> out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '"' || s[i] == '\'') {
            char q = s[i];
            std::string cur;
            ++i;
            while (i < s.size() && s[i] != q) {
                if (s[i] == '\\' && i + 1 < s.size()) {
                    ++i;
                    cur.push_back(s[i]);
                } else {
                    cur.push_back(s[i]);
                }
                ++i;
            }
            out.push_back(std::move(cur));
        }
    }
    return out;
}

// Automatically learns custom dependency helper functions from buildSrc / includeBuild Kotlin sources
// (e.g., `fun KotlinDependencyHandler.desktopJarImpl(dep, ext = "jar") { implementation("...@$ext") { isTransitive = false } }`).
inline void extract_dep_helpers_from_kotlin_src(
    const std::string& src,
    std::map<std::string, DepHelperSpec>& out_helpers
) {
    size_t fp = 0;
    while ((fp = src.find("fun ", fp)) != std::string::npos) {
        bool lok = (fp == 0) || (!std::isalnum(static_cast<unsigned char>(src[fp - 1])) && src[fp - 1] != '_');
        if (!lok) { fp += 4; continue; }
        size_t lp = src.find('(', fp + 4);
        if (lp == std::string::npos) break;
        size_t rp = dh_find_matching(src, lp, '(', ')');
        if (rp == std::string::npos) break;

        std::string sig = dh_trim(src.substr(fp + 4, lp - (fp + 4)));
        size_t dot = sig.rfind('.');
        std::string fname = (dot != std::string::npos) ? dh_trim(sig.substr(dot + 1)) : sig;
        std::string params = src.substr(lp + 1, rp - lp - 1);

        size_t lb = src.find('{', rp + 1);
        size_t nl_before = src.find('\n', rp + 1);
        if (lb == std::string::npos || (nl_before != std::string::npos && lb > nl_before + 40)) {
            fp = rp + 1;
            continue;
        }
        size_t rb = dh_find_matching(src, lb, '{', '}');
        if (rb == std::string::npos) break;

        std::string body = src.substr(lb + 1, rb - lb - 1);
        std::string mapped;
        for (const char* cfg : {"implementation", "compileOnly", "runtimeOnly", "api"}) {
            if (body.find(std::string(cfg) + "(") != std::string::npos) {
                mapped = cfg;
                break;
            }
        }
        if (!fname.empty() && !mapped.empty()) {
            DepHelperSpec spec;
            spec.mapped_config = mapped;
            if (body.find("isTransitive = false") != std::string::npos ||
                body.find("isTransitive=false") != std::string::npos) {
                spec.transitive = false;
            }
            if (params.find("\"jar\"") != std::string::npos) spec.default_ext = "jar";
            else if (params.find("\"aar\"") != std::string::npos) spec.default_ext = "aar";
            out_helpers[fname] = std::move(spec);
        }
        fp = rb + 1;
    }
}

// Binds `val mc = libs.markdown.coil.get()` into str_vars["mc.group"], ["mc.name"], ["mc.version"].
inline bool try_bind_catalog_val(
    const std::string& vname,
    const std::string& rhs_line,
    const std::map<std::string, VersionCatalog>& catalogs,
    std::map<std::string, std::string>& str_vars
) {
    size_t dot = rhs_line.find('.');
    if (dot == std::string::npos) return false;
    std::string cat_name = dh_trim(rhs_line.substr(0, dot));
    auto cit = catalogs.find(cat_name);
    if (cit == catalogs.end()) return false;

    std::string rest = dh_trim(rhs_line.substr(dot + 1));
    for (const char* suf_c : {".asProvider()", ".get()"}) {
        size_t sp = rest.find(suf_c);
        if (sp != std::string::npos) { rest.resize(sp); break; }
    }
    size_t stop = rest.find_first_of(" \t(),{;");
    if (stop != std::string::npos) rest.resize(stop);
    std::string key = normalize_catalog_alias(rest);
    auto lit = cit->second.libraries.find(key);
    if (lit == cit->second.libraries.end()) {
        // camelCase-to-dot fallback (e.g. desktopLibs.androidxCoreCore -> androidx.core.core)
        std::string dotted;
        for (size_t i = 0; i < rest.size(); ++i) {
            char c = rest[i];
            if (i > 0 && std::isupper(static_cast<unsigned char>(c)) && rest[i - 1] != '.') dotted.push_back('.');
            dotted.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        lit = cit->second.libraries.find(normalize_catalog_alias(dotted));
    }
    if (lit == cit->second.libraries.end()) return false;
    str_vars[vname + ".group"] = lit->second.group;
    str_vars[vname + ".name"] = lit->second.name;
    str_vars[vname + ".version"] = lit->second.version;
    return true;
}

// Parses a trailing dependency configuration block `{ isTransitive = false; exclude(group = "g", module = "m") }`.
inline void parse_dep_config_block(
    const std::string& block_body,
    bool& transitive,
    std::vector<std::string>& excludes
) {
    if (block_body.find("isTransitive = false") != std::string::npos ||
        block_body.find("isTransitive=false") != std::string::npos) {
        transitive = false;
    }
    size_t pos = 0;
    while ((pos = block_body.find("exclude(", pos)) != std::string::npos) {
        size_t lp = pos + 7;
        size_t rp = dh_find_matching(block_body, lp, '(', ')');
        if (rp == std::string::npos) break;
        std::string args = block_body.substr(lp + 1, rp - lp - 1);
        std::string grp = "*", mod = "*";
        size_t gp = args.find("group");
        if (gp != std::string::npos) {
            auto qs = dh_quoted_strings(args.substr(gp));
            if (!qs.empty()) grp = qs[0];
        }
        size_t mp = args.find("module");
        if (mp != std::string::npos) {
            auto qs = dh_quoted_strings(args.substr(mp));
            if (!qs.empty()) mod = qs[0];
        }
        if (gp == std::string::npos && mp == std::string::npos) {
            auto qs = dh_quoted_strings(args);
            if (qs.size() >= 1) grp = qs[0];
            if (qs.size() >= 2) mod = qs[1];
        }
        if (grp != "*" || mod != "*") {
            excludes.push_back(grp + ":" + mod);
        }
        pos = rp + 1;
    }
}

// Splits Maven `@ext` suffix (e.g. `com.foo:bar:1.0@aar` -> `com.foo:bar:1.0`, `aar`).
inline void split_maven_at_ext(const std::string& raw, std::string& out_coord, std::string& out_ext) {
    size_t at = raw.rfind('@');
    if (at != std::string::npos && at + 1 < raw.size() && raw.find(':', at) == std::string::npos) {
        out_coord = raw.substr(0, at);
        out_ext = raw.substr(at + 1);
    } else {
        out_coord = raw;
        out_ext.clear();
    }
}

} // namespace spinel
