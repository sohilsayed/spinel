#pragma once

#include "hash.hpp"
#include "process.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace spinel {

namespace fs = std::filesystem;

enum class CpKind {
    BootSdk,        // android.jar / platform boot libs
    OwnGeneratedR,  // compile-time R.jar/R.java owned by this module
    ProjectClasses, // sibling project compiled classes.jar or classes/ dir
    ProjectR,       // sibling project R.jar
    ExternalLib,    // resolved Maven JAR
    ExternalAar,    // unpacked AAR classes.jar
    AndroidStubs,   // grafted desktop Android shims / android-only API jar
    Other
};

struct CpEntry {
    std::string path;
    CpKind kind = CpKind::Other;
    std::string owner; // module path (e.g. ":app", ":source-api") or artifact key
};

// Stable artifact identity for deduplicating compile/runtime classpath entries
// (e.g. compile "-api.jar" stubs vs full runtime ".aar" artifacts).
inline std::string artifact_key(const std::string& path_str) {
    fs::path p(path_str);
    std::string stem = p.stem().string();
    if (ends_with_ci(stem, "-api")) stem.resize(stem.size() - 4);
    if (stem == "classes" || stem == "R" || stem.empty()) {
        fs::path cur = p.parent_path();
        while (!cur.empty()) {
            std::string c = cur.filename().string();
            if (!c.empty() && c.find('-') != std::string::npos &&
                std::any_of(c.begin(), c.end(), [](unsigned char ch) { return std::isdigit(ch); })) {
                return c;
            }
            fs::path next = cur.parent_path();
            if (next == cur) break;
            cur = next;
        }
        if (stem == "classes" || stem.empty()) return normalize_path_cmp(path_str);
    }
    return stem;
}

class TypedClasspath {
public:
    bool add(const std::string& path, CpKind kind, const std::string& owner = "", bool check_exists = false) {
        if (path.empty()) return false;
        if (check_exists) {
            std::error_code ec;
            if (!fs::exists(path, ec)) return false;
        }
        if (!seen_.insert(path).second) return false;
        entries_.push_back(CpEntry{path, kind, owner});
        return true;
    }

    bool prepend(const std::string& path, CpKind kind, const std::string& owner = "", bool check_exists = false) {
        if (path.empty()) return false;
        if (check_exists) {
            std::error_code ec;
            if (!fs::exists(path, ec)) return false;
        }
        if (!seen_.insert(path).second) return false;
        entries_.insert(entries_.begin(), CpEntry{path, kind, owner});
        return true;
    }

    bool has_own_r(const std::string& module_path) const {
        for (const auto& e : entries_) {
            if (e.kind == CpKind::OwnGeneratedR && e.owner == module_path) return true;
        }
        return false;
    }

    bool empty() const { return entries_.empty(); }
    size_t size() const { return entries_.size(); }
    const std::vector<CpEntry>& entries() const { return entries_; }

    std::vector<std::string> to_paths() const {
        std::vector<std::string> out;
        out.reserve(entries_.size());
        for (const auto& e : entries_) out.push_back(e.path);
        return out;
    }

    std::string join(const char* sep) const {
        std::ostringstream oss;
        for (size_t i = 0; i < entries_.size(); ++i) {
            if (i) oss << sep;
            oss << entries_[i].path;
        }
        return oss.str();
    }

    // Filter out boot SDK and compile-only R classes when assembling DEX inputs.
    std::vector<CpEntry> dex_candidates() const {
        std::vector<CpEntry> out;
        for (const auto& e : entries_) {
            if (e.kind == CpKind::BootSdk || e.kind == CpKind::ProjectR || e.kind == CpKind::OwnGeneratedR) {
                continue;
            }
            out.push_back(e);
        }
        return out;
    }

private:
    std::vector<CpEntry> entries_;
    std::set<std::string> seen_;
};

} // namespace spinel
