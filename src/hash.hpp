#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace spinel {

inline uint64_t fnv_bytes(uint64_t h, const char* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(data[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

inline std::string to_hex64(uint64_t h) {
    std::ostringstream o;
    o << std::hex << h;
    return o.str();
}

inline std::string hash_str_hex(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    h = fnv_bytes(h, s.data(), s.size());
    return to_hex64(h);
}

inline std::string hash_file_hex(const std::string& p) {
    uint64_t h = 14695981039346656037ULL;
    std::ifstream f(p, std::ios::binary);
    if (!f) return "MISSING";
    char buf[32768];
    while (f.read(buf, sizeof(buf)) || f.gcount() > 0) {
        h = fnv_bytes(h, buf, static_cast<size_t>(f.gcount()));
    }
    return to_hex64(h);
}

inline std::string file_stat_sig(const std::filesystem::path& p) {
    std::error_code ec;
    auto sz = std::filesystem::file_size(p, ec);
    if (ec) return "MISSING";
    auto mt = std::filesystem::last_write_time(p, ec).time_since_epoch().count();
    return std::to_string(sz) + ":" + std::to_string(mt);
}

// Stat-first content hash: returns "size:mtime:fnv64".
// If prev_entry has the exact same "size:mtime:" prefix, reuses the cached fnv64 without reading the file.
inline std::string fast_hash_file(const std::string& p, const std::string& prev_entry = "") {
    std::string stat = file_stat_sig(p);
    if (stat == "MISSING") return "MISSING";
    std::string prefix = stat + ":";
    if (!prev_entry.empty() && prev_entry.rfind(prefix, 0) == 0) {
        return prev_entry;
    }
    return prefix + hash_file_hex(p);
}

inline std::string entry_content_hash(const std::string& entry) {
    size_t last = entry.rfind(':');
    return (last == std::string::npos) ? entry : entry.substr(last + 1);
}

inline std::string hash_vec_hex(const std::vector<std::string>& v) {
    uint64_t h = 14695981039346656037ULL;
    const char sep = '\0';
    for (const auto& s : v) {
        h = fnv_bytes(h, s.data(), s.size());
        h = fnv_bytes(h, &sep, 1);
    }
    return to_hex64(h);
}

inline std::string safe_mod_name(const std::string& path) {
    std::string r = path;
    for (char& c : r) {
        if (c == ':' || c == '/' || c == '\\') c = '_';
    }
    while (!r.empty() && r[0] == '_') r.erase(r.begin());
    return r.empty() ? "root" : r;
}

inline std::map<std::string, std::string> load_manifest(const std::filesystem::path& p) {
    std::map<std::string, std::string> m;
    std::ifstream f(p);
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t tab = line.find('\t');
        if (tab != std::string::npos) {
            m[line.substr(0, tab)] = line.substr(tab + 1);
        }
    }
    return m;
}

inline void save_manifest(const std::filesystem::path& p, const std::map<std::string, std::string>& m) {
    std::ofstream f(p, std::ios::trunc);
    for (const auto& [k, v] : m) {
        f << k << "\t" << v << "\n";
    }
}

} // namespace spinel
