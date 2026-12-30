#pragma once

#include "hash.hpp"
#include "project_loader.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace spinel {

namespace fs = std::filesystem;

struct PluginResRule {
    const char* plugin_substr; // lowercase canonical plugin ID or alias substring
    const char* res_subdir;    // e.g. "raw", "xml", "values"
    const char* file_name;     // e.g. "aboutlibraries.json"
    const char* default_body;  // fallback content when Gradle hasn't generated it
};

struct KotlinPluginSpec {
    const char* plugin_substr;     // lowercase plugin ID substring (e.g. "compose", "parcelize")
    const char* compiler_artifact; // org.jetbrains.kotlin:<compiler_artifact>:<worker_kotlin_ver>
    const char* runtime_artifact;  // optional implicit compile/runtime dep (nullptr if none)
};

// Declarative registry of Kotlin compiler plugins and their implicit runtime artifacts.
inline const std::vector<KotlinPluginSpec>& kotlin_plugin_registry() {
    static const std::vector<KotlinPluginSpec> kPlugins = {
        {"compose",       "kotlin-compose-compiler-plugin-embeddable",       nullptr},
        {"serialization", "kotlin-serialization-compiler-plugin-embeddable", nullptr},
        {"parcelize",     "kotlin-parcelize-compiler",                       "kotlin-parcelize-runtime"},
    };
    return kPlugins;
}

// Generic variant-aware filter for directories under `build/generated/`.
// Rejects test variants, opposite build types (release vs debug, case-insensitive),
// and inactive product flavors (e.g. playstoreDebug / generateSafeArgsPlaystoreDebug when github is active).
inline bool is_generated_dir_for_active_variant(
    const std::string& dir_name,
    const std::string& active_build_type,
    const std::string& active_flavor,
    const std::vector<std::string>& all_flavors
) {
    std::string lo;
    lo.reserve(dir_name.size());
    for (char c : dir_name) lo.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

    if (lo.find("test") != std::string::npos) return false;

    std::string bt_lo;
    for (char c : active_build_type) bt_lo.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    bool want_release = (bt_lo.find("release") != std::string::npos);
    if (!want_release && lo.find("release") != std::string::npos) return false;
    if (want_release && lo.find("debug") != std::string::npos) return false;

    std::string af_lo;
    for (char c : active_flavor) af_lo.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    for (const auto& f : all_flavors) {
        std::string fl;
        for (char c : f) fl.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        if (fl.empty() || fl == af_lo) continue;
        // Match exact flavor folder ("playstore") or variant token ("playstoredebug", "generatesafeargsplaystoredebug")
        if (lo == fl || lo.find(fl + "debug") != std::string::npos ||
            lo.find(fl + "release") != std::string::npos ||
            (lo.size() > fl.size() && lo.compare(0, fl.size(), fl) == 0 &&
             dir_name.size() > fl.size() && std::isupper(static_cast<unsigned char>(dir_name[fl.size()])))) {
            return false;
        }
    }
    return true;
}

// Declarative registry of Gradle plugins that emit compile-time Android resources.
inline const std::vector<PluginResRule>& plugin_res_registry() {
    static const std::vector<PluginResRule> kRules = {
        {"aboutlibraries", "raw", "aboutlibraries.json", "{\"libraries\":[]}\n"},
    };
    return kRules;
}

inline std::string xml_escape_text(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "\\'"; break;
            default: out += c; break;
        }
    }
    return out;
}

// Writes `content` to `path` only if the file is missing or its content differs
// (preserves mtime on unchanged files so resource-digest caches stay warm).
inline bool write_text_if_changed(const fs::path& path, const std::string& content) {
    std::error_code ec;
    if (fs::is_regular_file(path, ec)) {
        std::ifstream ifs(path, std::ios::binary);
        if (ifs) {
            std::ostringstream oss;
            oss << ifs.rdbuf();
            if (oss.str() == content) return false;
        }
    }
    fs::create_directories(path.parent_path(), ec);
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs << content;
    return true;
}

// Extracts the resource name from `android:localeConfig="@xml/<name>"` in AndroidManifest.xml.
inline std::string extract_manifest_locale_config_name(const std::string& manifest_xml) {
    size_t pos = manifest_xml.find("localeConfig");
    if (pos == std::string::npos) return "";
    size_t eq = manifest_xml.find('=', pos + 12);
    if (eq == std::string::npos) return "";
    size_t q1 = manifest_xml.find_first_of("\"'", eq + 1);
    if (q1 == std::string::npos) return "";
    char quote = manifest_xml[q1];
    size_t q2 = manifest_xml.find(quote, q1 + 1);
    if (q2 == std::string::npos) return "";
    std::string val = manifest_xml.substr(q1 + 1, q2 - q1 - 1);
    const std::string pref = "@xml/";
    if (val.rfind(pref, 0) == 0 && val.size() > pref.size()) {
        return val.substr(pref.size());
    }
    return "";
}

// Synthesizes plugin-registered resources, AGP `resValue(...)` XML, and generic
// Android 13+ `localeConfig` XML into `synth_res`. Returns true if any resource exists.
inline bool synthesize_android_resources(
    const LoadedModule& lm,
    const std::vector<fs::path>& locale_scan_res_dirs,
    const fs::path& synth_res
) {
    std::error_code ec;
    bool has_synth = false;

    // 1. Declarative plugin resource registry (app modules)
    if (lm.is_android_app()) {
        for (const auto& rule : plugin_res_registry()) {
            if (lm.has_plugin(rule.plugin_substr)) {
                fs::path target = synth_res / rule.res_subdir / rule.file_name;
                if (!fs::is_regular_file(target, ec)) {
                    write_text_if_changed(target, rule.default_body);
                }
                has_synth = true;
            }
        }
    }

    // 2. Generic AGP `resValue(type, name, value)` declarations
    if (!lm.res_values.empty()) {
        std::ostringstream xml;
        xml << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<resources>\n";
        for (const auto& entry : lm.res_values) {
            size_t p1 = entry.find('|');
            if (p1 == std::string::npos) continue;
            size_t p2 = entry.find('|', p1 + 1);
            if (p2 == std::string::npos) continue;
            std::string rtype = entry.substr(0, p1);
            std::string rname = entry.substr(p1 + 1, p2 - p1 - 1);
            std::string rval = entry.substr(p2 + 1);
            if (rtype.empty() || rname.empty()) continue;
            if (rtype == "string" || rtype == "bool" || rtype == "integer" ||
                rtype == "color" || rtype == "dimen" || rtype == "fraction") {
                xml << "    <" << rtype << " name=\"" << rname << "\" translatable=\"false\">"
                    << xml_escape_text(rval) << "</" << rtype << ">\n";
            } else {
                xml << "    <item name=\"" << rname << "\" type=\"" << rtype << "\">"
                    << xml_escape_text(rval) << "</item>\n";
            }
        }
        xml << "</resources>\n";
        write_text_if_changed(synth_res / "values" / "spinel_res_values.xml", xml.str());
        has_synth = true;
    }

    // 3. Generic Android 13+ localeConfig (parsed from manifest attribute or androidResources DSL)
    if (lm.is_android_app()) {
        std::string lc_name;
        if (!lm.manifest_file.empty() && fs::is_regular_file(lm.manifest_file, ec)) {
            lc_name = extract_manifest_locale_config_name(pl_read_file(lm.manifest_file));
        }
        if (lc_name.empty() && lm.generate_locale_config) {
            lc_name = "locales_config";
        }
        if (!lc_name.empty()) {
            // Check if the project already provides xml/<lc_name>.xml in its own res_dirs
            bool provided_by_project = false;
            for (const auto& rd : lm.res_dirs) {
                if (fs::is_regular_file(fs::path(rd) / "xml" / (lc_name + ".xml"), ec)) {
                    provided_by_project = true;
                    break;
                }
            }
            if (!provided_by_project) {
                std::set<std::string> locales = {"en"};
                auto scan_locales = [&](const fs::path& rdir) {
                    if (!fs::is_directory(rdir, ec)) return;
                    for (const auto& e : fs::directory_iterator(rdir, ec)) {
                        if (ec || !e.is_directory(ec)) continue;
                        std::string dn = e.path().filename().string();
                        if (dn.rfind("values-", 0) == 0 && dn.size() > 7) {
                            std::string tag = dn.substr(7);
                            if (tag.rfind("b+", 0) == 0) {
                                tag = tag.substr(2);
                                for (char& c : tag) if (c == '+') c = '-';
                                locales.insert(tag);
                            } else if (tag.size() == 2 || (tag.size() == 6 && tag[2] == '-' && tag[3] == 'r')) {
                                if (tag.size() == 6) tag = tag.substr(0, 2) + "-" + tag.substr(4);
                                locales.insert(tag);
                            }
                        }
                    }
                };
                for (const auto& rd : locale_scan_res_dirs) scan_locales(rd);

                std::ostringstream xml;
                xml << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                    << "<locale-config xmlns:android=\"http://schemas.android.com/apk/res/android\">\n";
                for (const auto& loc : locales) {
                    xml << "    <locale android:name=\"" << loc << "\"/>\n";
                }
                xml << "</locale-config>\n";
                write_text_if_changed(synth_res / "xml" / (lc_name + ".xml"), xml.str());
                has_synth = true;
            }
        }
    }

    return has_synth;
}

// Fast manifest pre-check: detects missing file-based `@xml/<name>` / `@raw/<name>`
// references before invoking kotlinc.
inline std::vector<std::string> find_missing_manifest_file_refs(
    const std::string& manifest_xml,
    const std::vector<fs::path>& res_dirs
) {
    std::set<std::pair<std::string, std::string>> refs;
    size_t pos = 0;
    while ((pos = manifest_xml.find('@', pos)) != std::string::npos) {
        size_t s = pos + 1;
        size_t slash = manifest_xml.find('/', s);
        if (slash != std::string::npos && slash - s <= 12) {
            std::string rtype = manifest_xml.substr(s, slash - s);
            if (rtype == "xml" || rtype == "raw") {
                size_t ne = slash + 1;
                while (ne < manifest_xml.size() &&
                       (std::isalnum(static_cast<unsigned char>(manifest_xml[ne])) || manifest_xml[ne] == '_')) {
                    ++ne;
                }
                if (ne > slash + 1) {
                    refs.insert({rtype, manifest_xml.substr(slash + 1, ne - (slash + 1))});
                }
            }
        }
        ++pos;
    }

    std::vector<std::string> missing;
    std::error_code ec;
    for (const auto& [rtype, rname] : refs) {
        bool found = false;
        for (const auto& rd : res_dirs) {
            if (!fs::is_directory(rd, ec)) continue;
            for (const auto& sd : fs::directory_iterator(rd, ec)) {
                if (ec || !sd.is_directory(ec)) continue;
                std::string dn = sd.path().filename().string();
                if (dn != rtype && dn.rfind(rtype + "-", 0) != 0) continue;
                for (const auto& f : fs::directory_iterator(sd.path(), ec)) {
                    if (ec || !f.is_regular_file(ec)) continue;
                    std::string stem = f.path().stem().string();
                    // Handle .9.png double extension just in case
                    if (stem == rname) { found = true; break; }
                }
                if (found) break;
            }
            if (found) break;
        }
        if (!found) missing.push_back("@" + rtype + "/" + rname);
    }
    return missing;
}

// Fast stat-based digest for codegen input caching (zero file reads on cache hit).
inline std::string compute_codegen_inputs_sig(
    const std::vector<fs::path>& dirs,
    const std::vector<std::string>& extra_files,
    const std::vector<std::string>& extra_tokens,
    const std::string& subdir_prefix_filter = ""
) {
    std::vector<std::string> parts = extra_tokens;
    std::error_code ec;

    auto stat_file = [&](const fs::path& p, const std::string& label) {
        auto sz = fs::file_size(p, ec);
        if (ec) { parts.push_back(label + "|MISSING"); return; }
        auto mt = fs::last_write_time(p, ec).time_since_epoch().count();
        parts.push_back(label + "|" + std::to_string(sz) + "|" + std::to_string(mt));
    };

    for (const auto& d : dirs) {
        if (!fs::is_directory(d, ec)) continue;
        std::string dbase = d.string();
        if (!subdir_prefix_filter.empty()) {
            // Only walk immediate subdirectories matching subdir_prefix_filter (e.g. "layout" -> layout, layout-land)
            for (const auto& sd : fs::directory_iterator(d, ec)) {
                if (ec || !sd.is_directory(ec)) continue;
                std::string dn = sd.path().filename().string();
                if (dn != subdir_prefix_filter && dn.rfind(subdir_prefix_filter + "-", 0) != 0) continue;
                for (const auto& f : fs::directory_iterator(sd.path(), ec)) {
                    if (!ec && f.is_regular_file(ec)) {
                        stat_file(f.path(), dbase + "/" + dn + "/" + f.path().filename().string());
                    }
                }
            }
        } else {
            for (auto it = fs::recursive_directory_iterator(d, ec);
                 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (!ec && it->is_regular_file(ec)) {
                    stat_file(it->path(), it->path().string());
                }
            }
        }
    }
    for (const auto& ef : extra_files) {
        if (!ef.empty()) stat_file(fs::path(ef), ef);
    }
    std::sort(parts.begin(), parts.end());
    return hash_vec_hex(parts);
}

inline bool is_codegen_cache_fresh(
    const fs::path& sig_file,
    const std::string& expected_sig,
    const fs::path& out_dir,
    std::vector<std::string>& out_java_files
) {
    std::error_code ec;
    if (!fs::is_regular_file(sig_file, ec) || !fs::is_directory(out_dir, ec)) return false;
    std::ifstream ifs(sig_file);
    std::string prev;
    if (!std::getline(ifs, prev)) return false;
    while (!prev.empty() && (prev.back() == '\r' || prev.back() == '\n')) prev.pop_back();
    if (prev != expected_sig) return false;

    for (const auto& e : fs::recursive_directory_iterator(out_dir, ec)) {
        if (!ec && e.is_regular_file(ec) && e.path().extension() == ".java") {
            out_java_files.push_back(e.path().string());
        }
    }
    return true;
}

inline void save_codegen_sig(const fs::path& sig_file, const std::string& sig) {
    std::error_code ec;
    fs::create_directories(sig_file.parent_path(), ec);
    std::ofstream ofs(sig_file, std::ios::trunc);
    ofs << sig << "\n";
}

} // namespace spinel
