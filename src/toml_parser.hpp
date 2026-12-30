#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace spinel {

namespace fs = std::filesystem;

struct TomlLibEntry {
    std::string alias;      // normalized dotted alias, e.g. "okhttp.core"
    std::string group;
    std::string name;
    std::string version;    // empty if BOM-managed
    std::string version_ref;
    std::string coord() const {
        if (group.empty() || name.empty()) return "";
        return version.empty() ? (group + ":" + name) : (group + ":" + name + ":" + version);
    }
};

struct TomlPluginEntry {
    std::string alias;      // normalized dotted alias
    std::string id;
    std::string version;
    std::string version_ref;
};

struct VersionCatalog {
    std::string name; // e.g. "libs", "kotlinx", "androidx"
    fs::path source_file;
    std::map<std::string, std::string> versions;              // raw & normalized key -> version string
    std::map<std::string, TomlLibEntry> libraries;            // normalized alias -> entry
    std::map<std::string, std::vector<std::string>> bundles;  // normalized alias -> list of normalized lib aliases
    std::map<std::string, TomlPluginEntry> plugins;           // normalized alias -> entry

    std::string resolve_version_ref(const std::string& ref) const {
        auto it = versions.find(ref);
        if (it != versions.end()) return it->second;
        return "";
    }
};

// Gradle normalizes '-', '_', and '.' separators in version catalog aliases to '.'.
inline std::string normalize_catalog_alias(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    bool prev_dot = false;
    for (char c : raw) {
        if (c == '-' || c == '_' || c == '.') {
            if (!prev_dot && !out.empty()) {
                out.push_back('.');
                prev_dot = true;
            }
        } else {
            out.push_back(c);
            prev_dot = false;
        }
    }
    while (!out.empty() && out.back() == '.') out.pop_back();
    return out;
}

inline std::string toml_trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

inline std::string toml_strip_comment(const std::string& line) {
    bool in_dq = false, in_sq = false, esc = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (esc) { esc = false; continue; }
        if (in_dq) {
            if (c == '\\') esc = true;
            else if (c == '"') in_dq = false;
        } else if (in_sq) {
            if (c == '\'') in_sq = false;
        } else {
            if (c == '"') in_dq = true;
            else if (c == '\'') in_sq = true;
            else if (c == '#') return line.substr(0, i);
        }
    }
    return line;
}

inline std::string toml_unquote(const std::string& raw) {
    std::string s = toml_trim(raw);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        std::string out;
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (s[i] == '\\' && i + 2 < s.size()) {
                char n = s[++i];
                switch (n) {
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case '\\': out.push_back('\\'); break;
                    case '"': out.push_back('"'); break;
                    default: out.push_back(n); break;
                }
            } else {
                out.push_back(s[i]);
            }
        }
        return out;
    }
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

// Splits a comma-separated list respecting quotes and nested braces/brackets.
inline std::vector<std::string> toml_split_top_level(const std::string& s, char sep = ',') {
    std::vector<std::string> parts;
    bool in_dq = false, in_sq = false, esc = false;
    int depth_brace = 0, depth_brack = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (esc) { esc = false; continue; }
        if (in_dq) {
            if (c == '\\') esc = true;
            else if (c == '"') in_dq = false;
            continue;
        }
        if (in_sq) {
            if (c == '\'') in_sq = false;
            continue;
        }
        if (c == '"') in_dq = true;
        else if (c == '\'') in_sq = true;
        else if (c == '{') depth_brace++;
        else if (c == '}') depth_brace--;
        else if (c == '[') depth_brack++;
        else if (c == ']') depth_brack--;
        else if (c == sep && depth_brace == 0 && depth_brack == 0) {
            std::string item = toml_trim(s.substr(start, i - start));
            if (!item.empty()) parts.push_back(item);
            start = i + 1;
        }
    }
    std::string tail = toml_trim(s.substr(start));
    if (!tail.empty()) parts.push_back(tail);
    return parts;
}

inline size_t toml_find_eq(const std::string& s) {
    bool in_dq = false, in_sq = false, esc = false;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (esc) { esc = false; continue; }
        if (in_dq) {
            if (c == '\\') esc = true;
            else if (c == '"') in_dq = false;
        } else if (in_sq) {
            if (c == '\'') in_sq = false;
        } else {
            if (c == '"') in_dq = true;
            else if (c == '\'') in_sq = true;
            else if (c == '=') return i;
        }
    }
    return std::string::npos;
}

inline std::map<std::string, std::string> toml_parse_inline_table(const std::string& raw) {
    std::map<std::string, std::string> kv;
    std::string s = toml_trim(raw);
    if (s.size() < 2 || s.front() != '{' || s.back() != '}') return kv;
    std::string inner = s.substr(1, s.size() - 2);
    for (const auto& part : toml_split_top_level(inner, ',')) {
        size_t eq = toml_find_eq(part);
        if (eq == std::string::npos) continue;
        std::string k = toml_unquote(part.substr(0, eq));
        std::string v = toml_trim(part.substr(eq + 1));
        if (!v.empty() && v.front() == '{' && v.back() == '}') {
            auto nested = toml_parse_inline_table(v);
            for (const auto& [nk, nv] : nested) {
                kv[k + "." + nk] = nv;
            }
        } else {
            kv[k] = toml_unquote(v);
        }
    }
    return kv;
}

inline std::vector<std::string> toml_parse_string_array(const std::string& raw) {
    std::vector<std::string> out;
    std::string s = toml_trim(raw);
    if (s.size() < 2 || s.front() != '[' || s.back() != ']') return out;
    std::string inner = s.substr(1, s.size() - 2);
    for (const auto& part : toml_split_top_level(inner, ',')) {
        std::string u = toml_unquote(part);
        if (!u.empty()) out.push_back(u);
    }
    return out;
}

inline bool split_maven_coord(const std::string& coord, std::string& group, std::string& artifact, std::string& version) {
    group.clear(); artifact.clear(); version.clear();
    size_t c1 = coord.find(':');
    if (c1 == std::string::npos) return false;
    group = coord.substr(0, c1);
    size_t c2 = coord.find(':', c1 + 1);
    if (c2 == std::string::npos) {
        artifact = coord.substr(c1 + 1);
    } else {
        artifact = coord.substr(c1 + 1, c2 - c1 - 1);
        size_t c3 = coord.find(':', c2 + 1);
        version = (c3 == std::string::npos) ? coord.substr(c2 + 1) : coord.substr(c2 + 1, c3 - c2 - 1);
    }
    return !group.empty() && !artifact.empty();
}

inline int toml_bracket_delta(const std::string& s) {
    int delta = 0;
    bool in_dq = false, in_sq = false, esc = false;
    for (char c : s) {
        if (esc) { esc = false; continue; }
        if (in_dq) {
            if (c == '\\') esc = true;
            else if (c == '"') in_dq = false;
        } else if (in_sq) {
            if (c == '\'') in_sq = false;
        } else {
            if (c == '"') in_dq = true;
            else if (c == '\'') in_sq = true;
            else if (c == '[' || c == '{') delta++;
            else if (c == ']' || c == '}') delta--;
        }
    }
    return delta;
}

inline VersionCatalog parse_version_catalog_str(const std::string& name, const std::string& content) {
    VersionCatalog cat;
    cat.name = name;

    std::vector<std::pair<std::string, std::pair<std::string, std::string>>> entries; // (section, (key, val))
    std::string section;
    std::istringstream iss(content);
    std::string line;
    std::string pending_key, pending_val;
    int pending_depth = 0;

    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string clean = toml_trim(toml_strip_comment(line));
        if (clean.empty()) continue;

        if (pending_depth > 0) {
            pending_val += " " + clean;
            pending_depth += toml_bracket_delta(clean);
            if (pending_depth <= 0) {
                entries.push_back({section, {pending_key, toml_trim(pending_val)}});
                pending_key.clear();
                pending_val.clear();
                pending_depth = 0;
            }
            continue;
        }

        if (clean.front() == '[' && clean.back() == ']') {
            section = toml_trim(clean.substr(1, clean.size() - 2));
            continue;
        }

        size_t eq = toml_find_eq(clean);
        if (eq == std::string::npos) continue;
        std::string key = toml_unquote(clean.substr(0, eq));
        std::string val = toml_trim(clean.substr(eq + 1));
        int delta = toml_bracket_delta(val);
        if (delta > 0) {
            pending_key = key;
            pending_val = val;
            pending_depth = delta;
        } else {
            entries.push_back({section, {key, val}});
        }
    }

    // Pass 1: versions
    for (const auto& [sec, kv] : entries) {
        if (sec != "versions") continue;
        std::string v = kv.second;
        if (!v.empty() && v.front() == '{') {
            auto tbl = toml_parse_inline_table(v);
            if (tbl.count("require")) v = tbl["require"];
            else if (tbl.count("strictly")) v = tbl["strictly"];
            else if (tbl.count("prefer")) v = tbl["prefer"];
            else v.clear();
        } else {
            v = toml_unquote(v);
        }
        cat.versions[kv.first] = v;
        cat.versions[normalize_catalog_alias(kv.first)] = v;
    }

    // Pass 2: libraries, bundles, plugins
    for (const auto& [sec, kv] : entries) {
        std::string norm_key = normalize_catalog_alias(kv.first);
        if (sec == "libraries") {
            TomlLibEntry lib;
            lib.alias = norm_key;
            if (!kv.second.empty() && kv.second.front() == '{') {
                auto tbl = toml_parse_inline_table(kv.second);
                if (tbl.count("module")) {
                    std::string dummy_v;
                    split_maven_coord(tbl["module"], lib.group, lib.name, dummy_v);
                    if (!dummy_v.empty()) lib.version = dummy_v;
                } else {
                    if (tbl.count("group")) lib.group = tbl["group"];
                    if (tbl.count("name")) lib.name = tbl["name"];
                }
                if (tbl.count("version")) lib.version = tbl["version"];
                if (tbl.count("version.ref")) {
                    lib.version_ref = tbl["version.ref"];
                    lib.version = cat.resolve_version_ref(lib.version_ref);
                } else if (tbl.count("version.require")) {
                    lib.version = tbl["version.require"];
                } else if (tbl.count("version.strictly")) {
                    lib.version = tbl["version.strictly"];
                } else if (tbl.count("version.prefer")) {
                    lib.version = tbl["version.prefer"];
                }
            } else {
                split_maven_coord(toml_unquote(kv.second), lib.group, lib.name, lib.version);
            }
            if (!lib.group.empty() && !lib.name.empty()) {
                cat.libraries[norm_key] = std::move(lib);
            }
        } else if (sec == "bundles") {
            std::vector<std::string> items;
            for (const auto& raw_item : toml_parse_string_array(kv.second)) {
                items.push_back(normalize_catalog_alias(raw_item));
            }
            cat.bundles[norm_key] = std::move(items);
        } else if (sec == "plugins") {
            TomlPluginEntry pl;
            pl.alias = norm_key;
            if (!kv.second.empty() && kv.second.front() == '{') {
                auto tbl = toml_parse_inline_table(kv.second);
                if (tbl.count("id")) pl.id = tbl["id"];
                if (tbl.count("version")) pl.version = tbl["version"];
                if (tbl.count("version.ref")) {
                    pl.version_ref = tbl["version.ref"];
                    pl.version = cat.resolve_version_ref(pl.version_ref);
                }
            } else {
                std::string raw = toml_unquote(kv.second);
                size_t col = raw.find(':');
                if (col != std::string::npos) {
                    pl.id = raw.substr(0, col);
                    pl.version = raw.substr(col + 1);
                } else {
                    pl.id = raw;
                }
            }
            if (!pl.id.empty()) {
                cat.plugins[norm_key] = std::move(pl);
            }
        }
    }
    return cat;
}

inline VersionCatalog parse_version_catalog_file(const std::string& name, const fs::path& file) {
    std::ifstream ifs(file);
    if (!ifs) return {};
    std::ostringstream ss;
    ss << ifs.rdbuf();
    VersionCatalog cat = parse_version_catalog_str(name, ss.str());
    cat.source_file = file;
    return cat;
}

} // namespace spinel
