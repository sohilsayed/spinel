#pragma once

#include "desktop_dsl.hpp"
#include "dsl_helpers.hpp"
#include "hash.hpp"
#include "managed_task_dsl.hpp"
#include "toml_parser.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace spinel {

namespace fs = std::filesystem;

struct MavenDep {
    std::string config;   // implementation | api | compileOnly | runtimeOnly | testImplementation | testRuntimeOnly | testCompileOnly | ksp | kapt | coreLibraryDesugaring
    std::string group;
    std::string artifact;
    std::string version;  // empty if BOM-managed
    bool is_platform = false;
    bool is_enforced_platform = false;
    bool transitive = true;
    std::string ext;      // optional explicit extension: "aar" | "jar"
    std::vector<std::string> excludes; // "group:module" / "group:*"
    std::string raw;

    std::string coord() const {
        return version.empty() ? (group + ":" + artifact) : (group + ":" + artifact + ":" + version);
    }

    std::string wire_spec() const {
        std::string s = coord();
        if (!ext.empty()) s += "@" + ext;
        if (!transitive) s += ";notrans";
        for (const auto& ex : excludes) s += ";excl=" + ex;
        return s;
    }
};

struct MavenRepo {
    std::string name;
    std::string url;
    std::string type = "maven"; // "maven" | "mavenLocal"
};

struct SourceRootSpec {
    std::string dir;
    bool is_common = false;
    std::vector<std::string> excludes;
};

struct CopyRule {
    std::string task_name;
    std::string from_path;
    std::string into_rel;
    std::vector<std::string> includes;
    std::vector<std::string> excludes;
};

struct ConfigArtifactSpec {
    std::string config_name;
    std::vector<std::string> includes;
    std::vector<std::string> excludes;
};

struct LoadedModule {
    std::string path;                 // e.g. ":domain", ":core:common"
    fs::path dir;
    std::vector<std::string> plugins; // plugin ids (normalized)
    std::string namespace_name;
    std::string application_id;
    std::string compile_sdk;
    std::string min_sdk;
    std::string version_code;
    std::string version_name;
    std::string jvm_target;
    std::string main_class;
    std::string cmake_path;
    std::string manifest_file;
    std::vector<std::string> build_config_fields; // "type|name|value"
    std::vector<std::string> free_compiler_args;
    std::vector<std::string> run_jvm_args;
    std::vector<std::string> project_deps;        // ":other"
    std::vector<std::string> api_project_deps;    // ":other" declared via api(...)
    std::vector<std::string> test_project_deps;
    std::map<std::string, std::string> project_dep_configs; // dep_path -> configuration name (e.g. "bridgeApiElements")
    std::map<std::string, ConfigArtifactSpec> config_artifacts; // exported configuration -> Jar include/exclude rules
    std::string stubs_output_jar;                 // from ResolveAndroidStubsTask if present
    std::vector<std::string> stubs_shim_modules;  // shim modules grafted against android.jar
    std::vector<MavenDep> maven_deps;
    std::vector<std::string> global_excludes; // from configurations.named("*CompileClasspath") { exclude(...) }
    std::vector<std::string> source_dirs;
    std::vector<std::string> common_source_dirs;
    std::vector<SourceRootSpec> explicit_source_roots; // from setSrcDirs / srcDir(...).exclude(...)
    bool has_set_src_dirs = false;                     // true only when setSrcDirs(...) replaces default roots
    std::vector<std::string> test_source_dirs;
    std::vector<std::string> res_dirs;
    std::vector<std::string> assets_dirs;
    std::vector<std::string> aidl_dirs;
    std::vector<CopyRule> copy_rules;             // from Copy / Sync tasks (e.g. prepareRelease)
    std::string kmp_jvm_target_name;              // e.g. "desktop" for jvm("desktop"), else "jvm"
    std::string moko_res_pkg;                     // from multiplatformResources { resourcesPackage = ... }
    std::string moko_res_class;                   // from multiplatformResources { resourcesClassName = ... }
    std::string moko_res_dir;                     // from resourcesSourceSets.named("commonMain") { setSrcDirs(...) }
    std::vector<SqlDelightDbSpec> sqldelight_dbs; // from sqldelight { databases { create(...) } }
    std::map<std::string, NamedConfigSpec> named_configs; // from configurations.create(...) / by configurations.creating
    std::vector<ManagedTaskDecl> managed_tasks;           // from tasks.registering(CustomTask::class)
    std::vector<FilteredConfigRule> filtered_configs;     // from val x = cfg.elements.map { ... filter { ... } }
    std::vector<ZipExtractRule> zip_extracts;             // from register<Sync|Copy> { from(cfg.files...zipTree) }
    std::vector<RepackJarRule> repack_jars;               // from tasks.registering(Jar::class) { from(zipTree) }
    std::string jlink_modules;                            // from val jlinkModules = "..."
    std::vector<std::string> pkg_lib_excludes;            // from prepareRelease into("lib") { exclude(...) }
    std::vector<std::string> res_values;          // "type|name|value" from defaultConfig / active flavor / buildTypes
    std::vector<std::string> product_flavors;     // declared productFlavors in order
    std::string active_flavor;                    // selected flavor (from --variant or first declared flavor)
    std::map<std::string, std::vector<std::string>> flavor_res_values;
    std::map<std::string, std::vector<std::string>> flavor_build_config_fields;
    std::map<std::string, std::vector<std::string>> flavor_source_dirs;
    bool build_config_enabled = false;
    bool view_binding_enabled = false;
    bool generate_locale_config = false;

    bool has_plugin(const std::string& id_substr) const {
        std::string needle = id_substr;
        for (char& c : needle) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (const auto& p : plugins) {
            if (p.find(needle) != std::string::npos) return true;
        }
        return false;
    }
    bool is_android_app() const { return has_plugin("com.android.application"); }
    bool is_android_lib() const { return has_plugin("com.android.library"); }
    bool is_kmp() const { return has_plugin("multiplatform"); }
    bool is_desktop_compose() const { return has_plugin("jetbrains.compose") && !is_android_app(); }
};

struct LoadedProject {
    fs::path root_dir;
    std::string root_name;
    std::string kotlin_version;
    std::map<std::string, std::string> properties;
    std::map<std::string, std::string> local_properties;
    std::map<std::string, VersionCatalog> catalogs; // name -> catalog
    std::vector<MavenRepo> repos;
    std::vector<IvyRepoSpec> ivy_repos;             // from ivy(url) { patternLayout { artifact(...) } }
    std::vector<std::string> build_logic_java_dirs; // buildSrc / includeBuild src/main/java dirs
    std::vector<std::string> build_logic_deps;      // library deps declared by buildSrc / includeBuild (e.g. ASM)
    std::set<std::string> build_logic_task_classes; // FQCNs of @TaskAction classes found in build_logic_java_dirs
    std::map<std::string, LoadedModule> modules;    // path -> module
    std::vector<fs::path> input_files;              // all parsed build/toml/prop files for staleness hashing

    bool non_transitive_r_class() const {
        auto it = properties.find("android.nonTransitiveRClass");
        if (it == properties.end()) return true; // AGP 8+ default
        std::string v = it->second;
        for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return v != "false";
    }
};

// --- Small string/file utilities ---

inline std::string pl_read_file(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return "";
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

inline std::string pl_trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

inline std::string pl_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline std::string pl_strip_comments(const std::string& src) {
    std::string out;
    out.reserve(src.size());
    bool in_dq = false, in_sq = false, esc = false;
    bool in_lc = false, in_bc = false;
    for (size_t i = 0; i < src.size(); ++i) {
        char c = src[i];
        char nxt = (i + 1 < src.size()) ? src[i + 1] : '\0';
        if (in_lc) {
            if (c == '\n') { in_lc = false; out.push_back('\n'); }
            continue;
        }
        if (in_bc) {
            if (c == '*' && nxt == '/') { in_bc = false; ++i; }
            else if (c == '\n') out.push_back('\n');
            continue;
        }
        if (esc) { out.push_back(c); esc = false; continue; }
        if (in_dq) {
            out.push_back(c);
            if (c == '\\') esc = true;
            else if (c == '"') in_dq = false;
            continue;
        }
        if (in_sq) {
            out.push_back(c);
            if (c == '\\') esc = true;
            else if (c == '\'') in_sq = false;
            continue;
        }
        if (c == '/' && nxt == '/') { in_lc = true; ++i; continue; }
        if (c == '/' && nxt == '*') { in_bc = true; ++i; continue; }
        if (c == '"') in_dq = true;
        else if (c == '\'') in_sq = true;
        out.push_back(c);
    }
    return out;
}

inline std::map<std::string, std::string> parse_properties_file(const fs::path& p) {
    std::map<std::string, std::string> props;
    std::ifstream ifs(p);
    if (!ifs) return props;
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string t = pl_trim(line);
        if (t.empty() || t[0] == '#' || t[0] == '!') continue;
        size_t sep = t.find('=');
        if (sep == std::string::npos) sep = t.find(':');
        if (sep == std::string::npos) continue;
        std::string k = pl_trim(t.substr(0, sep));
        std::string v = pl_trim(t.substr(sep + 1));
        if (!k.empty()) props[k] = v;
    }
    return props;
}

// Convert Gradle typesafe project accessor ("sourceApi" -> "source-api", "core.common" -> ":core:common")
inline std::string typesafe_accessor_to_project_path(const std::string& accessor) {
    std::string out = ":";
    for (size_t i = 0; i < accessor.size(); ++i) {
        char c = accessor[i];
        if (c == '.') {
            out.push_back(':');
        } else if (std::isupper(static_cast<unsigned char>(c))) {
            char prev = (i > 0) ? accessor[i - 1] : '\0';
            if (prev != '\0' && prev != '.' && prev != '-' &&
                (std::islower(static_cast<unsigned char>(prev)) || std::isdigit(static_cast<unsigned char>(prev)))) {
                out.push_back('-');
            }
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// Extract matching braced block body starting at open_brace index (returns npos if unmatched).
inline size_t find_matching_delim(const std::string& s, size_t open_pos, char open_ch, char close_ch) {
    if (open_pos >= s.size() || s[open_pos] != open_ch) return std::string::npos;
    int depth = 0;
    bool in_dq = false, in_sq = false, esc = false;
    for (size_t i = open_pos; i < s.size(); ++i) {
        char c = s[i];
        if (esc) { esc = false; continue; }
        if (in_dq) {
            if (c == '\\') esc = true;
            else if (c == '"') in_dq = false;
            continue;
        }
        if (in_sq) {
            if (c == '\\') esc = true;
            else if (c == '\'') in_sq = false;
            continue;
        }
        if (c == '"') in_dq = true;
        else if (c == '\'') in_sq = true;
        else if (c == open_ch) depth++;
        else if (c == close_ch) {
            depth--;
            if (depth == 0) return i;
        }
    }
    return std::string::npos;
}

// Extract all top-level blocks matching `<keyword> { ... }` (where keyword is preceded by non-ident char).
inline std::vector<std::string> extract_blocks(const std::string& src, const std::string& keyword) {
    std::vector<std::string> results;
    size_t pos = 0;
    while ((pos = src.find(keyword, pos)) != std::string::npos) {
        bool left_ok = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(src[pos - 1])) && src[pos - 1] != '_' && src[pos - 1] != '.');
        size_t after = pos + keyword.size();
        size_t p = after;
        while (p < src.size() && std::isspace(static_cast<unsigned char>(src[p]))) ++p;
        if (left_ok && p < src.size() && src[p] == '{') {
            size_t close = find_matching_delim(src, p, '{', '}');
            if (close != std::string::npos) {
                results.push_back(src.substr(p + 1, close - p - 1));
                pos = close + 1;
                continue;
            }
        }
        pos = after;
    }
    return results;
}

inline std::vector<std::string> extract_quoted_strings(const std::string& s) {
    std::vector<std::string> out;
    for (size_t i = 0; i < s.size(); ++i) {
        char q = s[i];
        if (q != '"' && q != '\'') continue;
        std::string val;
        bool esc = false;
        size_t j = i + 1;
        for (; j < s.size(); ++j) {
            char c = s[j];
            if (esc) { val.push_back(c); esc = false; continue; }
            if (c == '\\') { esc = true; continue; }
            if (c == q) break;
            val.push_back(c);
        }
        if (j < s.size()) {
            out.push_back(val);
            i = j;
        }
    }
    return out;
}

// Find all calls of `fn(...)` at any depth and return their inner argument substrings.
inline std::vector<std::string> extract_call_args(const std::string& src, const std::string& fn, bool allow_dot = false) {
    std::vector<std::string> out;
    size_t pos = 0;
    while ((pos = src.find(fn, pos)) != std::string::npos) {
        bool left_ok = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(src[pos - 1])) &&
                                      src[pos - 1] != '_' && (allow_dot || src[pos - 1] != '.'));
        size_t after = pos + fn.size();
        size_t p = after;
        while (p < src.size() && (src[p] == ' ' || src[p] == '\t')) ++p;
        if (left_ok && p < src.size() && src[p] == '(') {
            size_t close = find_matching_delim(src, p, '(', ')');
            if (close != std::string::npos) {
                out.push_back(src.substr(p + 1, close - p - 1));
                pos = close + 1;
                continue;
            }
        }
        pos = after;
    }
    return out;
}

// Evaluate simple Gradle Kotlin/Groovy boolean conditions in settings.gradle[.kts]:
// - providers.gradleProperty("k").orNull == "v"
// - providers.gradleProperty("k").isPresent
// - hasProperty("k")
// - file("rel/path").exists() / isFile / isDirectory
// - local bool variables (val x = ...)
// - !expr
inline bool eval_simple_gradle_cond(
    const std::string& raw_cond,
    const fs::path& root_dir,
    const std::map<std::string, std::string>& props,
    const std::map<std::string, bool>& bool_vars
) {
    std::string c = pl_trim(raw_cond);
    if (c.empty()) return false;
    if (c.front() == '!') {
        return !eval_simple_gradle_cond(c.substr(1), root_dir, props, bool_vars);
    }
    if (c == "true") return true;
    if (c == "false") return false;
    auto vit = bool_vars.find(c);
    if (vit != bool_vars.end()) return vit->second;

    // file("...").exists()
    if (c.find("file(") == 0 && c.find("exists()") != std::string::npos) {
        auto args = extract_call_args(c, "file");
        if (!args.empty()) {
            auto qs = extract_quoted_strings(args[0]);
            if (!qs.empty()) return fs::exists(root_dir / qs[0]);
        }
    }
    // providers.gradleProperty("k").orNull == "v" (or != "v")
    size_t gp_pos = c.find("gradleProperty(");
    if (gp_pos != std::string::npos) {
        size_t gp_lp = gp_pos + 14;
        size_t gp_rp = find_matching_delim(c, gp_lp, '(', ')');
        if (gp_rp != std::string::npos) {
            auto qs = extract_quoted_strings(c.substr(gp_lp + 1, gp_rp - gp_lp - 1));
            if (!qs.empty()) {
                auto pit = props.find(qs[0]);
                std::string pval = (pit != props.end()) ? pit->second : "";
                if (c.find("isPresent") != std::string::npos) return pit != props.end();
                size_t eq = c.find("==");
                if (eq != std::string::npos) {
                    auto rhs = extract_quoted_strings(c.substr(eq + 2));
                    if (!rhs.empty()) return pval == rhs[0];
                }
                size_t ne = c.find("!=");
                if (ne != std::string::npos) {
                    auto rhs = extract_quoted_strings(c.substr(ne + 2));
                    if (!rhs.empty()) return pval != rhs[0];
                }
                if (c.find(".toBoolean()") != std::string::npos) {
                    return pl_lower(pval) == "true";
                }
                return !pval.empty();
            }
        }
    }
    // hasProperty("k")
    if (c.find("hasProperty(") != std::string::npos) {
        auto args = extract_call_args(c, "hasProperty");
        if (!args.empty()) {
            auto qs = extract_quoted_strings(args[0]);
            if (!qs.empty()) return props.count(qs[0]) > 0;
        }
    }
    return false;
}

// Preprocess simple top-level `val name = <cond>` and `if (<cond>) { ... } else { ... }` blocks
// in settings.gradle[.kts] so conditional includes/catalogs/repos work without executing Gradle!
inline std::string resolve_gradle_conditionals(
    const std::string& src,
    const fs::path& root_dir,
    const std::map<std::string, std::string>& props
) {
    std::map<std::string, bool> bool_vars;
    // Collect simple `val name = ...` boolean declarations
    {
        std::istringstream iss(src);
        std::string line;
        while (std::getline(iss, line)) {
            std::string t = pl_trim(line);
            if (t.rfind("val ", 0) == 0 || t.rfind("def ", 0) == 0) {
                size_t sp = t.find(' ');
                size_t eq = t.find('=', sp + 1);
                if (eq != std::string::npos) {
                    std::string var = pl_trim(t.substr(sp + 1, eq - sp - 1));
                    std::string rhs = pl_trim(t.substr(eq + 1));
                    if (rhs.find("gradleProperty(") != std::string::npos ||
                        rhs.find("hasProperty(") != std::string::npos ||
                        rhs.find("file(") != std::string::npos) {
                        bool_vars[var] = eval_simple_gradle_cond(rhs, root_dir, props, bool_vars);
                    }
                }
            }
        }
    }

    std::string out;
    out.reserve(src.size());
    size_t i = 0;
    while (i < src.size()) {
        bool at_if = (src.compare(i, 2, "if") == 0) &&
                     (i == 0 || (!std::isalnum(static_cast<unsigned char>(src[i - 1])) && src[i - 1] != '_')) &&
                     (i + 2 < src.size() && (src[i + 2] == '(' || src[i + 2] == ' ' || src[i + 2] == '\t'));
        if (at_if) {
            size_t p = i + 2;
            while (p < src.size() && (src[p] == ' ' || src[p] == '\t')) ++p;
            if (p < src.size() && src[p] == '(') {
                size_t c_end = find_matching_delim(src, p, '(', ')');
                if (c_end != std::string::npos) {
                    std::string cond = src.substr(p + 1, c_end - p - 1);
                    size_t b_start = c_end + 1;
                    while (b_start < src.size() && std::isspace(static_cast<unsigned char>(src[b_start]))) ++b_start;
                    if (b_start < src.size() && src[b_start] == '{') {
                        size_t b_end = find_matching_delim(src, b_start, '{', '}');
                        if (b_end != std::string::npos) {
                            std::string then_body = src.substr(b_start + 1, b_end - b_start - 1);
                            std::string else_body;
                            size_t next_i = b_end + 1;
                            size_t e_pos = next_i;
                            while (e_pos < src.size() && std::isspace(static_cast<unsigned char>(src[e_pos]))) ++e_pos;
                            if (src.compare(e_pos, 4, "else") == 0 &&
                                (e_pos + 4 >= src.size() || !std::isalnum(static_cast<unsigned char>(src[e_pos + 4])))) {
                                size_t eb = e_pos + 4;
                                while (eb < src.size() && std::isspace(static_cast<unsigned char>(src[eb]))) ++eb;
                                if (eb < src.size() && src[eb] == '{') {
                                    size_t ee = find_matching_delim(src, eb, '{', '}');
                                    if (ee != std::string::npos) {
                                        else_body = src.substr(eb + 1, ee - eb - 1);
                                        next_i = ee + 1;
                                    }
                                }
                            }
                            bool taken = eval_simple_gradle_cond(cond, root_dir, props, bool_vars);
                            out.append(resolve_gradle_conditionals(taken ? then_body : else_body, root_dir, props));
                            out.push_back('\n');
                            i = next_i;
                            continue;
                        }
                    }
                }
            }
        }
        out.push_back(src[i++]);
    }
    return out;
}

inline std::string find_string_assign(const std::string& body, const std::string& key) {
    size_t pos = 0;
    while ((pos = body.find(key, pos)) != std::string::npos) {
        bool left_ok = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(body[pos - 1])) && body[pos - 1] != '_' && body[pos - 1] != '.');
        size_t after = pos + key.size();
        if (left_ok) {
            size_t p = after;
            while (p < body.size() && (body[p] == ' ' || body[p] == '\t')) ++p;
            // Support `key = "val"`, `key.set("val")`, or Groovy `key "val"`
            if (p < body.size() && body[p] == '=') {
                size_t q = p + 1;
                while (q < body.size() && (body[q] == ' ' || body[q] == '\t')) ++q;
                if (q < body.size() && (body[q] == '"' || body[q] == '\'')) {
                    size_t nl = body.find('\n', q);
                    auto qs = extract_quoted_strings(body.substr(q, nl == std::string::npos ? std::string::npos : nl - q));
                    if (!qs.empty()) return qs[0];
                }
                // Numeric assignment (compileSdk = 36, minSdk = 26, versionCode = 123)
                size_t num_end = q;
                while (num_end < body.size() && std::isdigit(static_cast<unsigned char>(body[num_end]))) ++num_end;
                if (num_end > q) return body.substr(q, num_end - q);
            } else if (body.compare(p, 4, ".set") == 0) {
                auto args = extract_call_args(body.substr(p + 1), "set");
                if (!args.empty()) {
                    auto qs = extract_quoted_strings(args[0]);
                    if (!qs.empty()) return qs[0];
                    std::string t = pl_trim(args[0]);
                    if (!t.empty()) return t;
                }
            } else if (p < body.size() && (body[p] == '"' || body[p] == '\'')) {
                size_t nl = body.find('\n', p);
                auto qs = extract_quoted_strings(body.substr(p, nl == std::string::npos ? std::string::npos : nl - p));
                if (!qs.empty()) return qs[0];
            } else if (p < body.size() && std::isdigit(static_cast<unsigned char>(body[p]))) {
                size_t num_end = p;
                while (num_end < body.size() && std::isdigit(static_cast<unsigned char>(body[num_end]))) ++num_end;
                return body.substr(p, num_end - p);
            }
        }
        pos = after;
    }
    return "";
}

inline void add_unique_repo(std::vector<MavenRepo>& repos, const MavenRepo& r) {
    if (r.url.empty() && r.type != "mavenLocal") return;
    for (const auto& existing : repos) {
        if (existing.type == r.type && existing.url == r.url) return;
    }
    repos.push_back(r);
}

inline void parse_repos_block(const std::string& body, std::vector<MavenRepo>& repos) {
    if (body.find("mavenCentral()") != std::string::npos) {
        add_unique_repo(repos, {"mavenCentral", "https://repo.maven.apache.org/maven2/"});
    }
    if (body.find("google()") != std::string::npos) {
        add_unique_repo(repos, {"google", "https://dl.google.com/dl/android/maven2/"});
    }
    if (body.find("gradlePluginPortal()") != std::string::npos) {
        add_unique_repo(repos, {"gradlePluginPortal", "https://plugins.gradle.org/m2/"});
    }
    if (body.find("mavenLocal()") != std::string::npos) {
        add_unique_repo(repos, {"mavenLocal", "", "mavenLocal"});
    }
    for (const auto& arg : extract_call_args(body, "maven")) {
        auto qs = extract_quoted_strings(arg);
        if (!qs.empty()) {
            std::string u = qs[0];
            if (!u.empty() && u.back() != '/') u.push_back('/');
            if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) {
                add_unique_repo(repos, {"maven", u});
            }
        }
    }
    for (const auto& blk : extract_blocks(body, "maven")) {
        std::string u = find_string_assign(blk, "url");
        if (u.empty()) {
            auto set_args = extract_call_args(blk, "uri");
            if (!set_args.empty()) {
                auto qs = extract_quoted_strings(set_args[0]);
                if (!qs.empty()) u = qs[0];
            }
        }
        if (!u.empty()) {
            if (u.back() != '/') u.push_back('/');
            if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) {
                add_unique_repo(repos, {"maven", u});
            }
        }
    }
}

inline std::string pl_to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline std::string resolve_catalog_plugin_id(
    const std::string& alias_expr,
    const std::map<std::string, VersionCatalog>& catalogs
) {
    size_t p_idx = alias_expr.find(".plugins.");
    if (p_idx == std::string::npos) return "";
    std::string cat_name = pl_trim(alias_expr.substr(0, p_idx));
    auto cit = catalogs.find(cat_name);
    if (cit == catalogs.end()) return "";
    std::string rest = pl_trim(alias_expr.substr(p_idx + 9));
    // 1. Direct normalized match
    std::string norm = normalize_catalog_alias(rest);
    auto pit = cit->second.plugins.find(norm);
    if (pit != cit->second.plugins.end()) return pl_to_lower(pit->second.id);
    // 2. camelCase-to-dot match (Gradle turns TOML `about-libraries` into Kotlin `aboutLibraries`)
    std::string dotted;
    for (size_t i = 0; i < rest.size(); ++i) {
        char c = rest[i];
        if (i > 0 && std::isupper(static_cast<unsigned char>(c)) && rest[i - 1] != '.') {
            dotted.push_back('.');
        }
        dotted.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    pit = cit->second.plugins.find(normalize_catalog_alias(dotted));
    if (pit != cit->second.plugins.end()) return pl_to_lower(pit->second.id);
    // 3. Dot-stripped case-insensitive fallback
    auto strip_sep = [](const std::string& s) {
        std::string r;
        for (char c : s) if (c != '.' && c != '-' && c != '_') r.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        return r;
    };
    std::string target_flat = strip_sep(rest);
    for (const auto& [k, v] : cit->second.plugins) {
        if (strip_sep(k) == target_flat) return pl_to_lower(v.id);
    }
    return "";
}

inline void parse_plugins_block(
    const std::string& body,
    const std::map<std::string, VersionCatalog>& catalogs,
    std::vector<std::string>& out_plugins
) {
    auto add_pl = [&](const std::string& raw_id) {
        std::string id = pl_to_lower(pl_trim(raw_id));
        if (!id.empty() && std::find(out_plugins.begin(), out_plugins.end(), id) == out_plugins.end()) {
            out_plugins.push_back(id);
        }
    };
    for (const auto& arg : extract_call_args(body, "id")) {
        auto qs = extract_quoted_strings(arg);
        if (!qs.empty()) add_pl(qs[0]);
    }
    for (const auto& arg : extract_call_args(body, "kotlin")) {
        auto qs = extract_quoted_strings(arg);
        if (!qs.empty()) add_pl("org.jetbrains.kotlin." + qs[0]);
    }
    // Resolve catalog aliases: alias(libs.plugins.foo.bar) -> canonical plugin ID + normalized alias
    std::istringstream iss(body);
    std::string line;
    while (std::getline(iss, line)) {
        std::string t = pl_trim(line);
        if (t.rfind("alias(", 0) == 0) {
            size_t end = find_matching_delim(t, 5, '(', ')');
            if (end != std::string::npos) {
                std::string expr = pl_trim(t.substr(6, end - 6));
                std::string canonical = resolve_catalog_plugin_id(expr, catalogs);
                if (!canonical.empty()) add_pl(canonical);
                add_pl("alias:" + expr);
            }
        }
    }
}

inline void resolve_dependency_expr(
    const std::string& cfg,
    const std::string& raw_expr,
    const std::map<std::string, VersionCatalog>& catalogs,
    std::vector<std::string>& proj_deps,
    std::vector<std::string>& api_proj_deps,
    std::vector<std::string>& test_proj_deps,
    std::vector<MavenDep>& maven_deps,
    std::map<std::string, std::string>* proj_dep_configs = nullptr,
    bool transitive = true,
    const std::string& forced_ext = "",
    const std::vector<std::string>& excludes = {}
) {
    std::string expr = pl_trim(raw_expr);
    if (expr.empty()) return;
    bool is_test_cfg = (cfg.rfind("test", 0) == 0 || cfg.rfind("androidTest", 0) == 0);
    bool is_api_cfg = (cfg == "api" || cfg == "compileOnlyApi");
    bool is_platform = false;
    bool is_enforced = false;
    if (expr.rfind("project.dependencies.enforcedPlatform(", 0) == 0) {
        size_t end = find_matching_delim(expr, 37, '(', ')');
        if (end != std::string::npos) {
            is_platform = true;
            is_enforced = true;
            expr = pl_trim(expr.substr(38, end - 38));
        }
    } else if (expr.rfind("project.dependencies.platform(", 0) == 0) {
        size_t end = find_matching_delim(expr, 29, '(', ')');
        if (end != std::string::npos) {
            is_platform = true;
            expr = pl_trim(expr.substr(30, end - 30));
        }
    } else if (expr.rfind("enforcedPlatform(", 0) == 0) {
        size_t end = find_matching_delim(expr, 16, '(', ')');
        if (end != std::string::npos) {
            is_platform = true;
            is_enforced = true;
            expr = pl_trim(expr.substr(17, end - 17));
        }
    } else if (expr.rfind("platform(", 0) == 0) {
        size_t end = find_matching_delim(expr, 8, '(', ')');
        if (end != std::string::npos) {
            is_platform = true;
            expr = pl_trim(expr.substr(9, end - 9));
        }
    }

    // 1. project(":foo") or project(":foo", configuration = "bridgeApiElements")
    if (expr.rfind("project(", 0) == 0) {
        auto qs = extract_quoted_strings(expr);
        if (!qs.empty()) {
            std::string p = qs[0];
            if (!p.empty() && p[0] != ':') p = ":" + p;
            auto& dst = is_test_cfg ? test_proj_deps : proj_deps;
            if (std::find(dst.begin(), dst.end(), p) == dst.end()) dst.push_back(p);
            if (!is_test_cfg && is_api_cfg && std::find(api_proj_deps.begin(), api_proj_deps.end(), p) == api_proj_deps.end()) {
                api_proj_deps.push_back(p);
            }
            if (!is_test_cfg && proj_dep_configs != nullptr && expr.find("configuration") != std::string::npos && qs.size() >= 2) {
                (*proj_dep_configs)[p] = qs[1];
            }
        }
        return;
    }

    // 2. Typesafe project accessor: projects.sourceApi / projects.core.common
    if (expr.rfind("projects.", 0) == 0) {
        std::string acc = expr.substr(9);
        size_t stop = acc.find_first_of(" \t),{");
        if (stop != std::string::npos) acc.resize(stop);
        // Strip `.dependencyProject` suffix if present
        const std::string dp_suf = ".dependencyProject";
        if (acc.size() > dp_suf.size() && acc.compare(acc.size() - dp_suf.size(), dp_suf.size(), dp_suf) == 0) {
            acc.resize(acc.size() - dp_suf.size());
        }
        std::string p = typesafe_accessor_to_project_path(acc);
        auto& dst = is_test_cfg ? test_proj_deps : proj_deps;
        if (std::find(dst.begin(), dst.end(), p) == dst.end()) dst.push_back(p);
        if (!is_test_cfg && is_api_cfg && std::find(api_proj_deps.begin(), api_proj_deps.end(), p) == api_proj_deps.end()) {
            api_proj_deps.push_back(p);
        }
        return;
    }

    // 3. String literal Maven coordinate: "group:artifact:version[@ext]"
    if (expr.front() == '"' || expr.front() == '\'') {
        auto qs = extract_quoted_strings(expr);
        if (!qs.empty()) {
            MavenDep d;
            d.config = cfg;
            d.is_platform = is_platform;
            d.is_enforced_platform = is_enforced;
            d.transitive = transitive;
            d.excludes = excludes;
            d.raw = qs[0];
            std::string clean_coord, parsed_ext;
            split_maven_at_ext(qs[0], clean_coord, parsed_ext);
            d.ext = !forced_ext.empty() ? forced_ext : parsed_ext;
            if (split_maven_coord(clean_coord, d.group, d.artifact, d.version)) {
                maven_deps.push_back(std::move(d));
            }
        }
        return;
    }

    // 4. Version catalog accessor: <cat>.<alias> or <cat>.bundles.<bundle>
    size_t dot = expr.find('.');
    if (dot != std::string::npos) {
        std::string cat_name = expr.substr(0, dot);
        auto cit = catalogs.find(cat_name);
        if (cit != catalogs.end()) {
            std::string rest = expr.substr(dot + 1);
            for (const char* suf_c : {".asProvider()", ".get()"}) {
                size_t sp = rest.find(suf_c);
                if (sp != std::string::npos) { rest.resize(sp); break; }
            }
            size_t stop = rest.find_first_of(" \t(),{");
            if (stop != std::string::npos) rest.resize(stop);
            const VersionCatalog& cat = cit->second;
            if (rest.rfind("bundles.", 0) == 0) {
                std::string bkey = normalize_catalog_alias(rest.substr(8));
                auto bit = cat.bundles.find(bkey);
                if (bit != cat.bundles.end()) {
                    for (const auto& lib_alias : bit->second) {
                        auto lit = cat.libraries.find(lib_alias);
                        if (lit != cat.libraries.end()) {
                            MavenDep d;
                            d.config = cfg;
                            d.group = lit->second.group;
                            d.artifact = lit->second.name;
                            d.version = lit->second.version;
                            d.is_platform = is_platform;
                            d.is_enforced_platform = is_enforced;
                            d.transitive = transitive;
                            d.ext = forced_ext;
                            d.excludes = excludes;
                            d.raw = cat_name + "." + lib_alias;
                            maven_deps.push_back(std::move(d));
                        }
                    }
                }
                return;
            }
            std::string lkey = normalize_catalog_alias(rest);
            auto lit = cat.libraries.find(lkey);
            if (lit != cat.libraries.end()) {
                MavenDep d;
                d.config = cfg;
                d.group = lit->second.group;
                d.artifact = lit->second.name;
                d.version = lit->second.version;
                d.is_platform = is_platform;
                d.is_enforced_platform = is_enforced;
                d.transitive = transitive;
                d.ext = forced_ext;
                d.excludes = excludes;
                d.raw = expr;
                maven_deps.push_back(std::move(d));
            }
        }
    }
}

inline std::string pl_host_os_arch_token() {
#ifdef _WIN32
#if defined(_M_ARM64) || defined(__aarch64__)
    return "windows-arm64";
#else
    return "windows-x64";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
    return "macos-arm64";
#else
    return "macos-x64";
#endif
#else
#if defined(__aarch64__)
    return "linux-arm64";
#else
    return "linux-x64";
#endif
#endif
}

inline std::string pl_interpolate_vars(const std::string& s, const std::map<std::string, std::string>& str_vars) {
    if (s.find('$') == std::string::npos) return s;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '$' && i + 1 < s.size()) {
            if (s[i + 1] == '{') {
                size_t close = s.find('}', i + 2);
                if (close != std::string::npos) {
                    std::string var = pl_trim(s.substr(i + 2, close - (i + 2)));
                    auto it = str_vars.find(var);
                    if (it != str_vars.end()) {
                        out.append(it->second);
                        i = close;
                        continue;
                    }
                }
            } else if (std::isalpha(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '_') {
                size_t e = i + 2;
                while (e < s.size() && (std::isalnum(static_cast<unsigned char>(s[e])) || s[e] == '_')) ++e;
                std::string var = s.substr(i + 1, e - (i + 1));
                auto it = str_vars.find(var);
                if (it != str_vars.end()) {
                    out.append(it->second);
                    i = e - 1;
                    continue;
                }
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

// Resolve a Kotlin DSL path expression (e.g. "src/jvmMain/kotlin", mihon.resolve("app/src/main/java"),
// rootDir.resolve("..."), layout.buildDirectory.dir("..."), or a local File val).
inline fs::path resolve_dsl_path_expr(
    const std::string& raw_expr,
    const fs::path& root_dir,
    const fs::path& mod_dir,
    const std::map<std::string, fs::path>& path_vars
) {
    std::string e = pl_trim(raw_expr);
    if (e.empty()) return {};
    // Strip trailing `.get().asFile` / `.asFile`
    for (const char* suf_c : {".get().asFile", ".asFile"}) {
        std::string suf(suf_c);
        if (e.size() > suf.size() && e.compare(e.size() - suf.size(), suf.size(), suf) == 0) {
            e = pl_trim(e.substr(0, e.size() - suf.size()));
        }
    }
    // Plain quoted path relative to module dir
    if (e.front() == '"' || e.front() == '\'') {
        auto qs = extract_quoted_strings(e);
        if (!qs.empty()) {
            fs::path p(qs[0]);
            fs::path full = p.is_absolute() ? p : (mod_dir / p);
            full.make_preferred();
            return full;
        }
    }
    // Direct path variable reference
    auto vit = path_vars.find(e);
    if (vit != path_vars.end()) return vit->second;

    // layout.buildDirectory.dir("rel") or .file("rel")
    if (e.find("buildDirectory") != std::string::npos) {
        auto qs = extract_quoted_strings(e);
        if (!qs.empty()) {
            fs::path full = mod_dir / "build" / qs[0];
            full.make_preferred();
            return full;
        }
        return mod_dir / "build";
    }

    // <base>.resolve("rel")
    size_t rpos = e.find(".resolve(");
    if (rpos != std::string::npos) {
        std::string base_expr = pl_trim(e.substr(0, rpos));
        size_t rp = find_matching_delim(e, rpos + 8, '(', ')');
        if (rp != std::string::npos) {
            auto qs = extract_quoted_strings(e.substr(rpos + 9, rp - (rpos + 9)));
            if (!qs.empty()) {
                fs::path base_dir;
                if (base_expr == "rootDir" || base_expr == "rootProject.projectDir" ||
                    (base_expr.size() > 5 && base_expr.compare(base_expr.size() - 5, 5, "Dir()") == 0)) {
                    base_dir = root_dir;
                } else if (base_expr == "projectDir") {
                    base_dir = mod_dir;
                } else {
                    auto bit = path_vars.find(base_expr);
                    base_dir = (bit != path_vars.end()) ? bit->second : root_dir;
                }
                fs::path full = base_dir / qs[0];
                full.make_preferred();
                return full;
            }
        }
    }
    return {};
}

inline void parse_dependencies_block(
    const std::string& body,
    const std::map<std::string, VersionCatalog>& catalogs,
    const std::map<std::string, std::string>& str_vars,
    const std::map<std::string, DepHelperSpec>& dep_helpers,
    LoadedModule& mod
) {
    static const std::vector<std::string> configs = {
        "implementation", "api", "compileOnly", "compileOnlyApi", "runtimeOnly",
        "testImplementation", "testRuntimeOnly", "testCompileOnly",
        "debugImplementation", "debugRuntimeOnly", "debugCompileOnly",
        "coreLibraryDesugaring", "ksp", "kapt"
    };
    size_t pos = 0;
    while (pos < body.size()) {
        size_t nl = body.find('\n', pos);
        size_t line_end = (nl == std::string::npos) ? body.size() : nl;
        std::string raw_line = body.substr(pos, line_end - pos);
        size_t lead_ws = 0;
        while (lead_ws < raw_line.size() && std::isspace(static_cast<unsigned char>(raw_line[lead_ws]))) ++lead_ws;
        std::string t = pl_trim(raw_line);
        size_t next_pos = (nl == std::string::npos) ? body.size() : (nl + 1);
        if (t.empty()) { pos = next_pos; continue; }

        bool matched = false;
        for (const auto& cfg : configs) {
            if (t.rfind(cfg, 0) != 0) continue;
            if (t.size() == cfg.size()) continue;
            char after = t[cfg.size()];
            if (after == '(') {
                size_t abs_lp = pos + lead_ws + cfg.size();
                size_t abs_rp = find_matching_delim(body, abs_lp, '(', ')');
                if (abs_rp != std::string::npos) {
                    std::string arg = pl_interpolate_vars(body.substr(abs_lp + 1, abs_rp - abs_lp - 1), str_vars);
                    bool transitive = true;
                    std::vector<std::string> excludes;
                    size_t blk = abs_rp + 1;
                    while (blk < body.size() && (body[blk] == ' ' || body[blk] == '\t')) ++blk;
                    if (blk < body.size() && body[blk] == '{') {
                        size_t rblk = find_matching_delim(body, blk, '{', '}');
                        if (rblk != std::string::npos) {
                            parse_dep_config_block(body.substr(blk + 1, rblk - blk - 1), transitive, excludes);
                            next_pos = rblk + 1;
                        }
                    } else if (abs_rp >= next_pos) {
                        next_pos = abs_rp + 1;
                    }
                    resolve_dependency_expr(cfg, arg, catalogs, mod.project_deps, mod.api_project_deps,
                                            mod.test_project_deps, mod.maven_deps, &mod.project_dep_configs,
                                            transitive, "", excludes);
                }
                matched = true;
                break;
            } else if (after == ' ' || after == '\t') {
                std::string arg = pl_interpolate_vars(pl_trim(t.substr(cfg.size() + 1)), str_vars);
                resolve_dependency_expr(cfg, arg, catalogs, mod.project_deps, mod.api_project_deps,
                                        mod.test_project_deps, mod.maven_deps, &mod.project_dep_configs);
                matched = true;
                break;
            }
        }
        // Custom dependency helpers (learned dynamically from buildSrc / includeBuild, plus suffix fallback)
        if (!matched) {
            size_t lp = t.find('(');
            if (lp != std::string::npos && lp > 3) {
                std::string fn = pl_trim(t.substr(0, lp));
                std::string mapped_cfg;
                bool helper_transitive = true;
                std::string helper_ext;
                auto hit = dep_helpers.find(fn);
                if (hit != dep_helpers.end()) {
                    mapped_cfg = hit->second.mapped_config;
                    helper_transitive = hit->second.transitive;
                    helper_ext = hit->second.default_ext;
                } else {
                    if (fn.size() > 4 && fn.compare(fn.size() - 4, 4, "Impl") == 0) mapped_cfg = "implementation";
                    else if (fn.size() > 11 && fn.compare(fn.size() - 11, 11, "CompileOnly") == 0) mapped_cfg = "compileOnly";
                    else if (fn.size() > 11 && fn.compare(fn.size() - 11, 11, "RuntimeOnly") == 0) mapped_cfg = "runtimeOnly";
                    else if (fn.size() > 3 && fn.compare(fn.size() - 3, 3, "Api") == 0) mapped_cfg = "api";
                }
                if (!mapped_cfg.empty()) {
                    size_t rp = find_matching_delim(t, lp, '(', ')');
                    if (rp != std::string::npos) {
                        std::string inner = t.substr(lp + 1, rp - lp - 1);
                        size_t comma = inner.find(',');
                        std::string first_arg = pl_interpolate_vars(pl_trim(comma == std::string::npos ? inner : inner.substr(0, comma)), str_vars);
                        if (comma != std::string::npos) {
                            auto eqs = extract_quoted_strings(inner.substr(comma + 1));
                            if (!eqs.empty() && (eqs[0] == "aar" || eqs[0] == "jar")) helper_ext = eqs[0];
                        }
                        resolve_dependency_expr(mapped_cfg, first_arg, catalogs, mod.project_deps, mod.api_project_deps,
                                                mod.test_project_deps, mod.maven_deps, &mod.project_dep_configs,
                                                helper_transitive, helper_ext);
                    }
                }
            }
        }
        pos = next_pos;
    }
}

inline void parse_kotlin_source_block(
    const std::string& body,
    bool is_common,
    const fs::path& root_dir,
    const fs::path& mod_dir,
    const std::map<std::string, fs::path>& path_vars,
    const std::map<std::string, std::vector<std::string>>& list_vars,
    LoadedModule& mod
) {
    auto expand_excludes = [&](const std::string& raw_args) {
        std::vector<std::string> ex;
        for (const auto& q : extract_quoted_strings(raw_args)) ex.push_back(q);
        // Handle Kotlin spread operator: *appExcludes
        size_t sp = 0;
        while ((sp = raw_args.find('*', sp)) != std::string::npos) {
            size_t e = sp + 1;
            while (e < raw_args.size() && (std::isalnum(static_cast<unsigned char>(raw_args[e])) || raw_args[e] == '_')) ++e;
            std::string vname = raw_args.substr(sp + 1, e - (sp + 1));
            auto lit = list_vars.find(vname);
            if (lit != list_vars.end()) ex.insert(ex.end(), lit->second.begin(), lit->second.end());
            sp = e;
        }
        return ex;
    };

    // 1. setSrcDirs(listOf(...))
    for (const auto& arg : extract_call_args(body, "setSrcDirs", true)) {
        mod.has_set_src_dirs = true;
        auto largs = extract_call_args(arg, "listOf");
        std::string items_str = largs.empty() ? arg : largs[0];
        // Split top-level commas respecting parens & quotes
        int depth = 0;
        bool in_dq = false, in_sq = false;
        size_t start = 0;
        auto push_item = [&](const std::string& expr) {
            fs::path p = resolve_dsl_path_expr(expr, root_dir, mod_dir, path_vars);
            if (!p.empty() && fs::is_directory(p)) {
                SourceRootSpec spec;
                spec.dir = p.string();
                spec.is_common = is_common;
                mod.explicit_source_roots.push_back(std::move(spec));
            }
        };
        for (size_t i = 0; i < items_str.size(); ++i) {
            char c = items_str[i];
            if (c == '"' && !in_sq) in_dq = !in_dq;
            else if (c == '\'' && !in_dq) in_sq = !in_sq;
            else if (!in_dq && !in_sq) {
                if (c == '(') depth++;
                else if (c == ')') depth--;
                else if (c == ',' && depth == 0) {
                    push_item(items_str.substr(start, i - start));
                    start = i + 1;
                }
            }
        }
        push_item(items_str.substr(start));
    }

    // 2. srcDir(...) [.exclude(...)]
    size_t pos = 0;
    while ((pos = body.find("srcDir", pos)) != std::string::npos) {
        bool left_ok = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(body[pos - 1])) && body[pos - 1] != '_');
        size_t lp = pos + 6;
        while (lp < body.size() && (body[lp] == ' ' || body[lp] == '\t')) ++lp;
        if (left_ok && lp < body.size() && body[lp] == '(') {
            size_t rp = find_matching_delim(body, lp, '(', ')');
            if (rp != std::string::npos) {
                std::string dir_expr = body.substr(lp + 1, rp - lp - 1);
                fs::path p = resolve_dsl_path_expr(dir_expr, root_dir, mod_dir, path_vars);
                std::vector<std::string> excludes;
                // Check chained `.exclude(...)`
                size_t nxt = rp + 1;
                while (nxt < body.size() && std::isspace(static_cast<unsigned char>(body[nxt]))) ++nxt;
                if (body.compare(nxt, 8, ".exclude") == 0) {
                    size_t elp = body.find('(', nxt + 8);
                    if (elp != std::string::npos) {
                        size_t erp = find_matching_delim(body, elp, '(', ')');
                        if (erp != std::string::npos) {
                            excludes = expand_excludes(body.substr(elp + 1, erp - elp - 1));
                            rp = erp;
                        }
                    }
                }
                if (!p.empty() && fs::is_directory(p)) {
                    SourceRootSpec spec;
                    spec.dir = p.string();
                    spec.is_common = is_common;
                    spec.excludes = std::move(excludes);
                    mod.explicit_source_roots.push_back(std::move(spec));
                }
                pos = rp + 1;
                continue;
            }
        }
        pos += 6;
    }
}

inline void parse_copy_tasks(
    const std::string& src,
    const fs::path& root_dir,
    const fs::path& mod_dir,
    const std::map<std::string, fs::path>& path_vars,
    const std::map<std::string, std::vector<std::string>>& list_vars,
    LoadedModule& mod
) {
    // Match `tasks.register<Copy>("name") { ... }` and `tasks.register<Sync>("name") { ... }`
    for (const std::string& marker : {std::string("register<Copy>"), std::string("register<Sync>")}) {
        size_t pos = 0;
        while ((pos = src.find(marker, pos)) != std::string::npos) {
            size_t lp = src.find('(', pos + marker.size());
            if (lp == std::string::npos) break;
            size_t rp = find_matching_delim(src, lp, '(', ')');
            if (rp == std::string::npos) break;
            auto qs = extract_quoted_strings(src.substr(lp + 1, rp - lp - 1));
            size_t lb = src.find('{', rp + 1);
            if (lb == std::string::npos) break;
            size_t rb = find_matching_delim(src, lb, '{', '}');
            if (rb == std::string::npos) break;
            std::string tname = qs.empty() ? "copy" : qs[0];
            std::string body = src.substr(lb + 1, rb - lb - 1);

            // Detect `for (dir in resDirs)` loop variables referencing list_vars
            std::map<std::string, std::vector<fs::path>> loop_var_paths;
            size_t forp = 0;
            while ((forp = body.find("for", forp)) != std::string::npos) {
                bool lok = (forp == 0) || (!std::isalnum(static_cast<unsigned char>(body[forp - 1])) && body[forp - 1] != '_');
                size_t flp = forp + 3;
                while (flp < body.size() && (body[flp] == ' ' || body[flp] == '\t')) ++flp;
                if (lok && flp < body.size() && body[flp] == '(') {
                    size_t frp = find_matching_delim(body, flp, '(', ')');
                    if (frp != std::string::npos) {
                        std::string hdr = body.substr(flp + 1, frp - flp - 1);
                        size_t in_pos = hdr.find(" in ");
                        if (in_pos != std::string::npos) {
                            std::string ivar = pl_trim(hdr.substr(0, in_pos));
                            std::string lvar = pl_trim(hdr.substr(in_pos + 4));
                            auto lit = list_vars.find(lvar);
                            if (lit != list_vars.end()) {
                                for (const auto& rel : lit->second) {
                                    fs::path cand = fs::path(rel).is_absolute() ? fs::path(rel) : (root_dir / rel);
                                    cand.make_preferred();
                                    loop_var_paths[ivar].push_back(cand);
                                }
                            }
                        }
                        forp = frp + 1;
                        continue;
                    }
                }
                forp += 3;
            }

            // Scan `from(...) { into(...); include(...); exclude(...) }`
            size_t fpos = 0;
            while ((fpos = body.find("from(", fpos)) != std::string::npos) {
                bool left_ok = (fpos == 0) || (!std::isalnum(static_cast<unsigned char>(body[fpos - 1])) && body[fpos - 1] != '_' && body[fpos - 1] != '.');
                if (!left_ok) { fpos += 5; continue; }
                size_t frp = find_matching_delim(body, fpos + 4, '(', ')');
                if (frp == std::string::npos) break;
                std::string from_expr = pl_trim(body.substr(fpos + 5, frp - (fpos + 5)));
                std::vector<fs::path> from_paths;
                if (auto lvit = loop_var_paths.find(from_expr); lvit != loop_var_paths.end()) {
                    from_paths = lvit->second;
                } else {
                    fs::path fp = resolve_dsl_path_expr(from_expr, root_dir, mod_dir, path_vars);
                    if (!fp.empty()) from_paths.push_back(fp);
                }
                size_t blk_s = frp + 1;
                while (blk_s < body.size() && std::isspace(static_cast<unsigned char>(body[blk_s]))) ++blk_s;
                CopyRule base_rule;
                base_rule.task_name = tname;
                if (blk_s < body.size() && body[blk_s] == '{') {
                    size_t blk_e = find_matching_delim(body, blk_s, '{', '}');
                    if (blk_e != std::string::npos) {
                        std::string fb = body.substr(blk_s + 1, blk_e - blk_s - 1);
                        auto intos = extract_call_args(fb, "into");
                        if (!intos.empty()) {
                            auto iqs = extract_quoted_strings(intos[0]);
                            if (!iqs.empty()) base_rule.into_rel = iqs[0];
                        }
                        for (const auto& inc : extract_call_args(fb, "include")) {
                            for (const auto& q : extract_quoted_strings(inc)) base_rule.includes.push_back(q);
                        }
                        for (const auto& exc : extract_call_args(fb, "exclude")) {
                            for (const auto& q : extract_quoted_strings(exc)) base_rule.excludes.push_back(q);
                        }
                        fpos = blk_e + 1;
                    } else {
                        fpos = frp + 1;
                    }
                } else {
                    fpos = frp + 1;
                }
                // Skip JAR-packaging rules (`app`, `lib`, `lib-first`) handled by Spinel's PACKAGE_DESKTOP
                if (base_rule.into_rel == "app" || base_rule.into_rel == "lib" || base_rule.into_rel == "lib-first") continue;
                for (const auto& fp : from_paths) {
                    CopyRule rule = base_rule;
                    rule.from_path = fp.string();
                    mod.copy_rules.push_back(std::move(rule));
                }
            }
            pos = rb + 1;
        }
    }
}

inline void parse_build_script_into_module(
    const std::string& raw_src,
    const fs::path& root_dir,
    const std::map<std::string, VersionCatalog>& catalogs,
    LoadedModule& mod,
    const std::map<std::string, DepHelperSpec>& dep_helpers = {},
    const std::set<std::string>& known_task_classes = {}
) {
    std::string src = pl_strip_comments(raw_src);

    // 0. Collect simple `val` variables (strings, string arrays, and path vars) for live DSL evaluation
    std::map<std::string, std::string> str_vars;
    std::map<std::string, std::vector<std::string>> list_vars;
    std::map<std::string, fs::path> path_vars;
    path_vars["rootDir"] = root_dir;
    path_vars["projectDir"] = mod.dir;
    {
        size_t vp = 0;
        while ((vp = src.find("val ", vp)) != std::string::npos) {
            bool left_ok = (vp == 0) || (!std::isalnum(static_cast<unsigned char>(src[vp - 1])) && src[vp - 1] != '_');
            if (!left_ok) { vp += 4; continue; }
            size_t name_s = vp + 4;
            while (name_s < src.size() && (src[name_s] == ' ' || src[name_s] == '\t')) ++name_s;
            size_t name_e = name_s;
            while (name_e < src.size() && (std::isalnum(static_cast<unsigned char>(src[name_e])) || src[name_e] == '_')) ++name_e;
            std::string vname = src.substr(name_s, name_e - name_s);
            size_t eq = name_e;
            while (eq < src.size() && (src[eq] == ' ' || src[eq] == '\t')) ++eq;
            if (!vname.empty() && eq < src.size() && src[eq] == '=') {
                size_t rhs_s = eq + 1;
                while (rhs_s < src.size() && std::isspace(static_cast<unsigned char>(src[rhs_s]))) ++rhs_s;
                size_t nl = src.find('\n', rhs_s);
                std::string rhs_line = pl_trim(src.substr(rhs_s, nl == std::string::npos ? std::string::npos : nl - rhs_s));
                if (!rhs_line.empty() && (rhs_line.front() == '"' || rhs_line.front() == '\'')) {
                    auto qs = extract_quoted_strings(rhs_line);
                    if (!qs.empty()) str_vars[vname] = pl_interpolate_vars(qs[0], str_vars);
                } else if (rhs_line.rfind("arrayOf(", 0) == 0 || rhs_line.rfind("listOf(", 0) == 0) {
                    size_t lp = src.find('(', rhs_s);
                    size_t rp = (lp != std::string::npos) ? find_matching_delim(src, lp, '(', ')') : std::string::npos;
                    if (rp != std::string::npos) {
                        list_vars[vname] = extract_quoted_strings(src.substr(lp + 1, rp - lp - 1));
                    }
                } else if (rhs_line.rfind("when", 0) == 0) {
                    size_t wlb = src.find('{', rhs_s);
                    size_t wrb = (wlb != std::string::npos) ? find_matching_delim(src, wlb, '{', '}') : std::string::npos;
                    if (wrb != std::string::npos) {
                        std::string evaluated;
                        if (try_eval_host_os_when(src.substr(wlb + 1, wrb - wlb - 1), evaluated) && !evaluated.empty()) {
                            str_vars[vname] = evaluated;
                        }
                    }
                } else if (rhs_line.rfind("run", 0) == 0 && (rhs_line.find("os.name") != std::string::npos ||
                           (nl != std::string::npos && src.substr(rhs_s, std::min<size_t>(400, src.size() - rhs_s)).find("windows-x64") != std::string::npos))) {
                    str_vars[vname] = pl_host_os_arch_token();
                } else if (rhs_line.size() > 5 && rhs_line.compare(rhs_line.size() - 5, 5, "Dir()") == 0) {
                    path_vars[vname] = root_dir;
                } else if (rhs_line.find(".resolve(") != std::string::npos || rhs_line.find("buildDirectory") != std::string::npos) {
                    fs::path p = resolve_dsl_path_expr(rhs_line, root_dir, mod.dir, path_vars);
                    if (!p.empty()) path_vars[vname] = p;
                } else {
                    try_bind_catalog_val(vname, rhs_line, catalogs, str_vars);
                }
            }
            vp = name_e;
        }
    }

    // 1. plugins { ... }
    for (const auto& blk : extract_blocks(src, "plugins")) {
        parse_plugins_block(blk, catalogs, mod.plugins);
    }
    // Detect custom KMP jvm target name: e.g. `jvm("desktop")`
    for (const auto& jarg : extract_call_args(src, "jvm")) {
        auto qs = extract_quoted_strings(jarg);
        if (!qs.empty()) mod.kmp_jvm_target_name = qs[0];
    }
    // 2. android { ... }
    for (const auto& ablk : extract_blocks(src, "android")) {
        if (mod.namespace_name.empty()) mod.namespace_name = find_string_assign(ablk, "namespace");
        if (mod.compile_sdk.empty()) mod.compile_sdk = find_string_assign(ablk, "compileSdk");
        for (const auto& dc : extract_blocks(ablk, "defaultConfig")) {
            if (mod.application_id.empty()) mod.application_id = find_string_assign(dc, "applicationId");
            if (mod.min_sdk.empty()) mod.min_sdk = find_string_assign(dc, "minSdk");
            if (mod.version_code.empty()) mod.version_code = find_string_assign(dc, "versionCode");
            if (mod.version_name.empty()) mod.version_name = find_string_assign(dc, "versionName");
            // Handle Kotlin Elvis fallback: `versionCode = releaseVersionCode ?: 3`, `versionName = releaseVersionName ?: "1.1.0"`
            if (mod.version_code.empty()) {
                size_t vp = dc.find("versionCode");
                if (vp != std::string::npos) {
                    size_t nl = dc.find('\n', vp);
                    std::string ln = dc.substr(vp, nl == std::string::npos ? std::string::npos : nl - vp);
                    size_t elv = ln.find("?:");
                    if (elv != std::string::npos) {
                        std::string rhs = pl_trim(ln.substr(elv + 2));
                        if (!rhs.empty() && std::isdigit(static_cast<unsigned char>(rhs[0]))) mod.version_code = rhs;
                    }
                }
            }
            if (mod.version_name.empty()) {
                size_t vp = dc.find("versionName");
                if (vp != std::string::npos) {
                    size_t nl = dc.find('\n', vp);
                    std::string ln = dc.substr(vp, nl == std::string::npos ? std::string::npos : nl - vp);
                    auto qs = extract_quoted_strings(ln);
                    if (!qs.empty()) mod.version_name = qs.back();
                }
            }
            for (const auto& bcf : extract_call_args(dc, "buildConfigField")) {
                auto qs = extract_quoted_strings(bcf);
                if (qs.size() >= 3) {
                    mod.build_config_fields.push_back(qs[0] + "|" + qs[1] + "|" + qs[2]);
                } else if (qs.size() == 2) {
                    // 3rd arg is a Kotlin expression (e.g. enableUpdater.toString())
                    std::string def_val = (qs[0] == "boolean") ? "false" : (qs[0] == "int" || qs[0] == "long") ? "0" : "\"\"";
                    mod.build_config_fields.push_back(qs[0] + "|" + qs[1] + "|" + def_val);
                }
            }
            for (const auto& rv : extract_call_args(dc, "resValue")) {
                auto qs = extract_quoted_strings(rv);
                if (qs.size() >= 3) {
                    mod.res_values.push_back(qs[0] + "|" + qs[1] + "|" + qs[2]);
                } else if (qs.size() == 2) {
                    std::string def_val = (qs[0] == "bool") ? "false" : (qs[0] == "integer") ? "0" : "";
                    mod.res_values.push_back(qs[0] + "|" + qs[1] + "|" + def_val);
                }
            }
        }
        for (const auto& bt : extract_blocks(ablk, "buildTypes")) {
            for (const auto& dbg : extract_blocks(bt, "debug")) {
                for (const auto& bcf : extract_call_args(dbg, "buildConfigField")) {
                    auto qs = extract_quoted_strings(bcf);
                    if (qs.size() >= 3) {
                        mod.build_config_fields.push_back(qs[0] + "|" + qs[1] + "|" + qs[2]);
                    } else if (qs.size() == 2) {
                        std::string def_val = (qs[0] == "boolean") ? "false" : (qs[0] == "int" || qs[0] == "long") ? "0" : "\"\"";
                        mod.build_config_fields.push_back(qs[0] + "|" + qs[1] + "|" + def_val);
                    }
                }
                for (const auto& rv : extract_call_args(dbg, "resValue")) {
                    auto qs = extract_quoted_strings(rv);
                    if (qs.size() >= 3) {
                        mod.res_values.push_back(qs[0] + "|" + qs[1] + "|" + qs[2]);
                    } else if (qs.size() == 2) {
                        std::string def_val = (qs[0] == "bool") ? "false" : (qs[0] == "integer") ? "0" : "";
                        mod.res_values.push_back(qs[0] + "|" + qs[1] + "|" + def_val);
                    }
                }
            }
        }
        // Parse productFlavors { create("name") { ... } / named("name") { ... } / register("name") { ... } }
        for (const auto& pf_blk : extract_blocks(ablk, "productFlavors")) {
            for (const char* kw : {"create", "register", "named"}) {
                std::string call_pat = std::string(kw) + "(";
                size_t p = 0;
                while ((p = pf_blk.find(call_pat, p)) != std::string::npos) {
                    bool lok = (p == 0) || (!std::isalnum(static_cast<unsigned char>(pf_blk[p - 1])) && pf_blk[p - 1] != '_');
                    if (!lok) { p += call_pat.size(); continue; }
                    size_t lp = p + std::string(kw).size();
                    size_t rp = find_matching_delim(pf_blk, lp, '(', ')');
                    if (rp == std::string::npos) break;
                    auto nqs = extract_quoted_strings(pf_blk.substr(lp + 1, rp - lp - 1));
                    size_t lb = rp + 1;
                    while (lb < pf_blk.size() && std::isspace(static_cast<unsigned char>(pf_blk[lb]))) ++lb;
                    if (!nqs.empty() && lb < pf_blk.size() && pf_blk[lb] == '{') {
                        size_t rb = find_matching_delim(pf_blk, lb, '{', '}');
                        if (rb != std::string::npos) {
                            std::string fname = nqs[0];
                            if (std::find(mod.product_flavors.begin(), mod.product_flavors.end(), fname) == mod.product_flavors.end()) {
                                mod.product_flavors.push_back(fname);
                            }
                            std::string fbody = pf_blk.substr(lb + 1, rb - lb - 1);
                            for (const auto& bcf : extract_call_args(fbody, "buildConfigField")) {
                                auto qs = extract_quoted_strings(bcf);
                                if (qs.size() >= 3) {
                                    mod.flavor_build_config_fields[fname].push_back(qs[0] + "|" + qs[1] + "|" + qs[2]);
                                } else if (qs.size() == 2) {
                                    std::string def_val = (qs[0] == "boolean") ? "false" : (qs[0] == "int" || qs[0] == "long") ? "0" : "\"\"";
                                    mod.flavor_build_config_fields[fname].push_back(qs[0] + "|" + qs[1] + "|" + def_val);
                                }
                            }
                            for (const auto& rv : extract_call_args(fbody, "resValue")) {
                                auto qs = extract_quoted_strings(rv);
                                if (qs.size() >= 3) {
                                    mod.flavor_res_values[fname].push_back(qs[0] + "|" + qs[1] + "|" + qs[2]);
                                } else if (qs.size() == 2) {
                                    std::string def_val = (qs[0] == "bool") ? "false" : (qs[0] == "integer") ? "0" : "";
                                    mod.flavor_res_values[fname].push_back(qs[0] + "|" + qs[1] + "|" + def_val);
                                }
                            }
                            p = rb + 1;
                            continue;
                        }
                    }
                    p = rp + 1;
                }
            }
        }
        // Parse AGP androidComponents { onVariants { ... } } programmatic resValues & BuildConfigField entries
        for (const auto& ar : extract_blocks(ablk, "androidResources")) {
            if (ar.find("generateLocaleConfig") != std::string::npos && ar.find("true") != std::string::npos) {
                mod.generate_locale_config = true;
            }
        }
        for (const auto& bf : extract_blocks(ablk, "buildFeatures")) {
            if (bf.find("buildConfig") != std::string::npos && bf.find("true") != std::string::npos) {
                mod.build_config_enabled = true;
            }
            if (bf.find("viewBinding") != std::string::npos && bf.find("true") != std::string::npos) {
                mod.view_binding_enabled = true;
            }
        }
        for (const auto& enb : extract_blocks(ablk, "externalNativeBuild")) {
            for (const auto& cm : extract_blocks(enb, "cmake")) {
                std::string p = find_string_assign(cm, "path");
                if (p.empty()) {
                    auto args = extract_call_args(cm, "file");
                    if (!args.empty()) {
                        auto qs = extract_quoted_strings(args[0]);
                        if (!qs.empty()) p = qs[0];
                    }
                }
                if (!p.empty() && mod.cmake_path.empty()) {
                    fs::path cp = fs::path(p).is_absolute() ? fs::path(p) : (mod.dir / p);
                    mod.cmake_path = cp.string();
                }
            }
        }
    }
    // 2b. androidComponents { onVariants { ... } } programmatic BuildConfigField & makeResValueKey
    for (const auto& ac_blk : extract_blocks(src, "androidComponents")) {
        for (const auto& rvk : extract_call_args(ac_blk, "makeResValueKey", true)) {
            auto qs = extract_quoted_strings(rvk);
            if (qs.size() >= 2) {
                std::string def_val = (qs[0] == "bool") ? "false" : (qs[0] == "integer") ? "0" : "";
                mod.res_values.push_back(qs[0] + "|" + qs[1] + "|" + def_val);
            }
        }
        // Match `"KEY" to BuildConfigField("type", ...)`
        size_t p = 0;
        while ((p = ac_blk.find("BuildConfigField(", p)) != std::string::npos) {
            size_t lp = p + 16;
            size_t rp = find_matching_delim(ac_blk, lp, '(', ')');
            if (rp == std::string::npos) break;
            auto bqs = extract_quoted_strings(ac_blk.substr(lp + 1, rp - lp - 1));
            // Look backwards on the same line for `"KEY" to ` or `put("KEY", `
            size_t ls = ac_blk.rfind('\n', p);
            std::string prefix = ac_blk.substr(ls == std::string::npos ? 0 : ls + 1, p - (ls == std::string::npos ? 0 : ls + 1));
            auto kqs = extract_quoted_strings(prefix);
            if (!bqs.empty() && !kqs.empty()) {
                std::string ftype = bqs[0];
                std::string fname = kqs.back();
                std::string def_val = (ftype == "boolean") ? "false" : (ftype == "int" || ftype == "long") ? "0" : "\"\"";
                mod.build_config_fields.push_back(ftype + "|" + fname + "|" + def_val);
            }
            p = rp + 1;
        }
    }
    // 3. application { mainClass = ... } & compose.desktop { application { mainClass = ... } }
    for (const auto& blk : extract_blocks(src, "application")) {
        if (mod.main_class.empty()) mod.main_class = find_string_assign(blk, "mainClass");
    }
    if (mod.main_class.empty()) {
        mod.main_class = find_string_assign(src, "mainClass");
    }
    // 4. kotlin / compilerOptions / kotlinOptions
    for (const auto& blk : extract_blocks(src, "compilerOptions")) {
        if (mod.jvm_target.empty()) {
            size_t jt = blk.find("JVM_");
            if (jt != std::string::npos) {
                size_t e = jt + 4;
                while (e < blk.size() && std::isdigit(static_cast<unsigned char>(blk[e]))) ++e;
                if (e > jt + 4) mod.jvm_target = blk.substr(jt + 4, e - (jt + 4));
            }
        }
        for (const auto& add_arg : extract_call_args(blk, "add", true)) {
            for (const auto& q : extract_quoted_strings(add_arg)) {
                if (!q.empty() && q[0] == '-') mod.free_compiler_args.push_back(q);
            }
        }
        for (const auto& add_arg : extract_call_args(blk, "addAll", true)) {
            for (const auto& q : extract_quoted_strings(add_arg)) {
                if (!q.empty() && q[0] == '-') mod.free_compiler_args.push_back(q);
            }
        }
        // Kotlin 2.0+ `optIn.add("...")` / `optIn.addAll("...", ...)`
        size_t op = 0;
        while ((op = blk.find("optIn.", op)) != std::string::npos) {
            size_t lp = blk.find('(', op + 6);
            if (lp == std::string::npos) break;
            size_t rp = find_matching_delim(blk, lp, '(', ')');
            if (rp == std::string::npos) break;
            for (const auto& q : extract_quoted_strings(blk.substr(lp + 1, rp - lp - 1))) {
                if (!q.empty()) mod.free_compiler_args.push_back("-opt-in=" + q);
            }
            op = rp + 1;
        }
    }
    for (const auto& blk : extract_blocks(src, "kotlinOptions")) {
        if (mod.jvm_target.empty()) mod.jvm_target = find_string_assign(blk, "jvmTarget");
    }
    // 5. sourceSets { ... } explicit setSrcDirs / srcDir(...).exclude(...)
    for (const auto& ssblk : extract_blocks(src, "sourceSets")) {
        for (const auto& cm_blk : extract_blocks(ssblk, "commonMain")) {
            parse_kotlin_source_block(cm_blk, true, root_dir, mod.dir, path_vars, list_vars, mod);
        }
        for (const char* sname : {"jvmMain", "desktopMain", "androidMain", "main"}) {
            for (const auto& pblk : extract_blocks(ssblk, sname)) {
                parse_kotlin_source_block(pblk, false, root_dir, mod.dir, path_vars, list_vars, mod);
            }
        }
        // Also handle `val commonMain by getting { ... }` / `val jvmMain by getting { ... }`
        size_t gp = 0;
        while ((gp = ssblk.find("by getting", gp)) != std::string::npos) {
            size_t lb = ssblk.find('{', gp + 10);
            if (lb == std::string::npos) break;
            size_t rb = find_matching_delim(ssblk, lb, '{', '}');
            if (rb == std::string::npos) break;
            size_t ls = ssblk.rfind('\n', gp);
            std::string header = ssblk.substr(ls == std::string::npos ? 0 : ls + 1, gp - (ls == std::string::npos ? 0 : ls + 1));
            bool is_common = header.find("commonMain") != std::string::npos;
            if (is_common || header.find("jvmMain") != std::string::npos ||
                header.find("desktopMain") != std::string::npos || header.find("androidMain") != std::string::npos) {
                parse_kotlin_source_block(ssblk.substr(lb + 1, rb - lb - 1), is_common, root_dir, mod.dir, path_vars, list_vars, mod);
            }
            gp = rb + 1;
        }
        // Flavor-scoped sourceSets: `named("github") { kotlin.directories.add("src/shared/java") }`
        for (const char* nkw : {"named", "getByName", "create"}) {
            std::string npat = std::string(nkw) + "(";
            size_t np = 0;
            while ((np = ssblk.find(npat, np)) != std::string::npos) {
                bool lok = (np == 0) || (!std::isalnum(static_cast<unsigned char>(ssblk[np - 1])) && ssblk[np - 1] != '_');
                if (!lok) { np += npat.size(); continue; }
                size_t lp = np + std::string(nkw).size();
                size_t rp = find_matching_delim(ssblk, lp, '(', ')');
                if (rp == std::string::npos) break;
                auto nqs = extract_quoted_strings(ssblk.substr(lp + 1, rp - lp - 1));
                size_t lb = rp + 1;
                while (lb < ssblk.size() && std::isspace(static_cast<unsigned char>(ssblk[lb]))) ++lb;
                if (!nqs.empty() && lb < ssblk.size() && ssblk[lb] == '{') {
                    size_t rb = find_matching_delim(ssblk, lb, '{', '}');
                    if (rb != std::string::npos) {
                        std::string ssname = nqs[0];
                        std::string ssbody = ssblk.substr(lb + 1, rb - lb - 1);
                        for (const char* dkw : {"add", "srcDir"}) {
                            for (const auto& darg : extract_call_args(ssbody, dkw, true)) {
                                for (const auto& dq : extract_quoted_strings(darg)) {
                                    if (!dq.empty()) {
                                        fs::path dp = fs::path(dq).is_absolute() ? fs::path(dq) : (mod.dir / dq);
                                        mod.flavor_source_dirs[ssname].push_back(dp.string());
                                    }
                                }
                            }
                        }
                        np = rb + 1;
                        continue;
                    }
                }
                np = rp + 1;
            }
        }
    }
    // 6. dependencies { ... } (includes top-level and sourceSets.*.dependencies blocks)
    for (const auto& dblk : extract_blocks(src, "dependencies")) {
        parse_dependencies_block(dblk, catalogs, str_vars, dep_helpers, mod);
    }
    // 6b. configurations.named("*CompileClasspath") { exclude(...) }
    {
        size_t cp = 0;
        while ((cp = src.find("configurations.named(", cp)) != std::string::npos) {
            size_t lp = cp + 20;
            size_t rp = find_matching_delim(src, lp, '(', ')');
            if (rp == std::string::npos) break;
            auto nqs = extract_quoted_strings(src.substr(lp + 1, rp - lp - 1));
            size_t lb = rp + 1;
            while (lb < src.size() && std::isspace(static_cast<unsigned char>(src[lb]))) ++lb;
            if (!nqs.empty() && nqs[0].find("CompileClasspath") != std::string::npos &&
                lb < src.size() && src[lb] == '{') {
                size_t rb = find_matching_delim(src, lb, '{', '}');
                if (rb != std::string::npos) {
                    bool dummy_t = true;
                    parse_dep_config_block(src.substr(lb + 1, rb - lb - 1), dummy_t, mod.global_excludes);
                    cp = rb + 1;
                    continue;
                }
            }
            cp = rp + 1;
        }
    }
    // 7. Copy/Sync tasks (e.g. prepareRelease) for dynamic `spinel package`
    parse_copy_tasks(src, root_dir, mod.dir, path_vars, list_vars, mod);
    // 8. multiplatformResources { resourcesPackage = ...; resourcesClassName = ...; resourcesSourceSets... }
    for (const auto& mblk : extract_blocks(src, "multiplatformResources")) {
        if (mod.moko_res_pkg.empty()) mod.moko_res_pkg = find_string_assign(mblk, "resourcesPackage");
        if (mod.moko_res_class.empty()) mod.moko_res_class = find_string_assign(mblk, "resourcesClassName");
        if (mod.moko_res_dir.empty()) {
            for (const auto& sarg : extract_call_args(mblk, "setSrcDirs", true)) {
                auto largs = extract_call_args(sarg, "listOf");
                std::string inner = largs.empty() ? sarg : largs[0];
                fs::path mp_dir = resolve_dsl_path_expr(inner, root_dir, mod.dir, path_vars);
                if (!mp_dir.empty()) { mod.moko_res_dir = mp_dir.string(); break; }
            }
        }
    }
    // 8b. SQLDelight databases, named configurations, packaging meta, and generic managed/archive tasks
    parse_sqldelight_dbs(src, root_dir, mod.dir, catalogs, mod.sqldelight_dbs);
    parse_named_configurations(src, catalogs, str_vars, mod.named_configs);
    parse_packaging_meta_from_script(src, mod.jlink_modules, mod.pkg_lib_excludes);
    parse_managed_and_packaging_tasks(
        src, root_dir, mod.dir, path_vars, mod.named_configs, known_task_classes,
        mod.managed_tasks, mod.filtered_configs, mod.zip_extracts, mod.repack_jars
    );
    // 9. Exported filtered Jar artifacts: `val apiJar by tasks.registering(Jar::class) { ... exclude(...) }`
    //    paired with `artifacts { add("bridgeApiElements", apiJar) }`
    {
        std::map<std::string, ConfigArtifactSpec> jar_tasks;
        size_t pos = 0;
        while ((pos = src.find("tasks.registering(Jar::class)", pos)) != std::string::npos) {
            size_t ls = src.rfind('\n', pos);
            std::string line_prefix = pl_trim(src.substr(ls == std::string::npos ? 0 : ls + 1, pos - (ls == std::string::npos ? 0 : ls + 1)));
            std::string tname;
            if (line_prefix.rfind("val ", 0) == 0) {
                size_t ns = 4;
                while (ns < line_prefix.size() && std::isspace(static_cast<unsigned char>(line_prefix[ns]))) ++ns;
                size_t ne = ns;
                while (ne < line_prefix.size() && (std::isalnum(static_cast<unsigned char>(line_prefix[ne])) || line_prefix[ne] == '_')) ++ne;
                tname = line_prefix.substr(ns, ne - ns);
            }
            size_t lb = src.find('{', pos + 29);
            if (lb == std::string::npos) break;
            size_t rb = find_matching_delim(src, lb, '{', '}');
            if (rb == std::string::npos) break;
            if (!tname.empty()) {
                std::string body = src.substr(lb + 1, rb - lb - 1);
                ConfigArtifactSpec spec;
                for (const auto& inc : extract_call_args(body, "include")) {
                    for (const auto& q : extract_quoted_strings(inc)) spec.includes.push_back(q);
                }
                for (const auto& exc : extract_call_args(body, "exclude")) {
                    for (const auto& q : extract_quoted_strings(exc)) spec.excludes.push_back(q);
                }
                jar_tasks[tname] = std::move(spec);
            }
            pos = rb + 1;
        }
        for (const auto& ablk : extract_blocks(src, "artifacts")) {
            for (const auto& aarg : extract_call_args(ablk, "add")) {
                auto qs = extract_quoted_strings(aarg);
                size_t comma = aarg.find(',');
                if (!qs.empty() && comma != std::string::npos) {
                    std::string tvar = pl_trim(aarg.substr(comma + 1));
                    auto jit = jar_tasks.find(tvar);
                    if (jit != jar_tasks.end()) {
                        ConfigArtifactSpec s = jit->second;
                        s.config_name = qs[0];
                        mod.config_artifacts[qs[0]] = std::move(s);
                    }
                }
            }
        }
    }
    // 10. Detect Android SDK stub grafting tasks (`ResolveAndroidStubsTask` / `graftCompileApiJar`)
    if (src.find("ResolveAndroidStubsTask") != std::string::npos || src.find("graftCompileApiJar") != std::string::npos) {
        if (mod.stubs_output_jar.empty()) {
            mod.stubs_output_jar = (mod.dir / "build" / "android-stubs" / "android-shims-resolved.jar").string();
        }
        for (const auto& [dp, cfg_name] : mod.project_dep_configs) {
            if (std::find(mod.stubs_shim_modules.begin(), mod.stubs_shim_modules.end(), dp) == mod.stubs_shim_modules.end()) {
                mod.stubs_shim_modules.push_back(dp);
            }
        }
    }
}

inline void discover_module_conventions(LoadedModule& mod) {
    auto add_dir = [](std::vector<std::string>& dst, const fs::path& p) {
        if (fs::is_directory(p)) {
            fs::path norm = p;
            norm.make_preferred();
            std::string s = norm.string();
            if (std::find(dst.begin(), dst.end(), s) == dst.end()) dst.push_back(s);
        }
    };
    if (mod.is_kmp()) {
        for (const auto& s : {"src/commonMain/kotlin", "src/commonMain/java"}) {
            add_dir(mod.common_source_dirs, mod.dir / s);
            add_dir(mod.source_dirs, mod.dir / s);
        }
        for (const auto& s : {"src/jvmMain/kotlin", "src/jvmMain/java", "src/desktopMain/kotlin", "src/desktopMain/java", "src/androidMain/kotlin", "src/androidMain/java", "src/main/kotlin", "src/main/java"}) {
            add_dir(mod.source_dirs, mod.dir / s);
        }
        for (const auto& s : {"src/commonTest/kotlin", "src/jvmTest/kotlin", "src/desktopTest/kotlin", "src/test/kotlin", "src/test/java"}) {
            add_dir(mod.test_source_dirs, mod.dir / s);
        }
    } else {
        for (const auto& s : {"src/main/kotlin", "src/main/java", "src/debug/kotlin", "src/debug/java"}) {
            add_dir(mod.source_dirs, mod.dir / s);
        }
        for (const auto& s : {"src/test/kotlin", "src/test/java", "src/debugUnitTest/kotlin", "src/debugUnitTest/java"}) {
            add_dir(mod.test_source_dirs, mod.dir / s);
        }
    }
    if (mod.manifest_file.empty()) {
        fs::path m = mod.dir / "src" / "main" / "AndroidManifest.xml";
        if (fs::is_regular_file(m)) mod.manifest_file = m.string();
    }
    for (const auto& s : {"src/main/res", "src/debug/res"}) add_dir(mod.res_dirs, mod.dir / s);
    for (const auto& s : {"src/main/assets", "src/debug/assets"}) add_dir(mod.assets_dirs, mod.dir / s);
    for (const auto& s : {"src/main/aidl", "src/debug/aidl"}) add_dir(mod.aidl_dirs, mod.dir / s);
    if (mod.cmake_path.empty()) {
        for (const auto& c : {"src/main/cpp/CMakeLists.txt", "CMakeLists.txt"}) {
            fs::path cp = mod.dir / c;
            if (fs::is_regular_file(cp)) { mod.cmake_path = cp.string(); break; }
        }
    }
}

inline void select_active_variant(LoadedModule& mod, const std::string& requested_variant) {
    if (mod.product_flavors.empty()) return;
    std::string req_lo = pl_to_lower(requested_variant);
    std::string chosen;
    for (const auto& f : mod.product_flavors) {
        std::string fl = pl_to_lower(f);
        if (!fl.empty() && req_lo.rfind(fl, 0) == 0) {
            chosen = f;
            break;
        }
    }
    if (chosen.empty()) chosen = mod.product_flavors.front();
    mod.active_flavor = chosen;

    if (auto it = mod.flavor_res_values.find(chosen); it != mod.flavor_res_values.end()) {
        mod.res_values.insert(mod.res_values.end(), it->second.begin(), it->second.end());
    }
    if (auto it = mod.flavor_build_config_fields.find(chosen); it != mod.flavor_build_config_fields.end()) {
        mod.build_config_fields.insert(mod.build_config_fields.end(), it->second.begin(), it->second.end());
    }
    auto add_dir = [](std::vector<std::string>& dst, const fs::path& p) {
        std::error_code ec;
        if (fs::is_directory(p, ec)) {
            fs::path norm = p;
            norm.make_preferred();
            std::string s = norm.string();
            if (std::find(dst.begin(), dst.end(), s) == dst.end()) dst.push_back(s);
        }
    };
    if (auto it = mod.flavor_source_dirs.find(chosen); it != mod.flavor_source_dirs.end()) {
        for (const auto& sd : it->second) add_dir(mod.source_dirs, fs::path(sd));
    }
    std::string bt = (req_lo.find("release") != std::string::npos) ? "Release" : "Debug";
    for (const auto& sub : {
             "src/" + chosen + "/kotlin", "src/" + chosen + "/java",
             "src/" + chosen + bt + "/kotlin", "src/" + chosen + bt + "/java"
         }) {
        add_dir(mod.source_dirs, mod.dir / sub);
    }
    add_dir(mod.res_dirs, mod.dir / ("src/" + chosen + "/res"));
    add_dir(mod.res_dirs, mod.dir / ("src/" + chosen + bt + "/res"));
    add_dir(mod.assets_dirs, mod.dir / ("src/" + chosen + "/assets"));
}

inline LoadedProject load_gradle_project(
    const fs::path& root_dir,
    const std::vector<std::string>& cli_props = {},
    const std::string& requested_variant = "debug"
) {
    LoadedProject proj;
    proj.root_dir = fs::absolute(root_dir);

    // 1. gradle.properties & local.properties (+ CLI -P overrides)
    fs::path gprops = proj.root_dir / "gradle.properties";
    if (fs::is_regular_file(gprops)) {
        proj.properties = parse_properties_file(gprops);
        proj.input_files.push_back(gprops);
    }
    fs::path lprops = proj.root_dir / "local.properties";
    if (fs::is_regular_file(lprops)) {
        proj.local_properties = parse_properties_file(lprops);
        proj.input_files.push_back(lprops);
    }
    for (const auto& p : cli_props) {
        std::string kv = (p.rfind("-P", 0) == 0) ? p.substr(2) : p;
        size_t eq = kv.find('=');
        if (eq != std::string::npos) {
            proj.properties[kv.substr(0, eq)] = kv.substr(eq + 1);
        } else if (!kv.empty()) {
            proj.properties[kv] = "true";
        }
    }

    // 2. Default version catalog: gradle/libs.versions.toml
    fs::path default_toml = proj.root_dir / "gradle" / "libs.versions.toml";
    if (fs::is_regular_file(default_toml)) {
        proj.catalogs["libs"] = parse_version_catalog_file("libs", default_toml);
        proj.input_files.push_back(default_toml);
    }

    // 3. Parse settings.gradle[.kts]
    fs::path settings_path = fs::is_regular_file(proj.root_dir / "settings.gradle.kts")
                           ? (proj.root_dir / "settings.gradle.kts")
                           : (proj.root_dir / "settings.gradle");
    std::vector<std::string> mod_paths;
    std::map<std::string, fs::path> mod_dir_overrides;
    std::vector<fs::path> included_builds;
    if (fs::is_regular_file(settings_path)) {
        proj.input_files.push_back(settings_path);
        std::string raw = pl_strip_comments(pl_read_file(settings_path));
        std::string eff = resolve_gradle_conditionals(raw, proj.root_dir, proj.properties);

        for (const auto& ib_arg : extract_call_args(eff, "includeBuild")) {
            for (const auto& ib : extract_quoted_strings(ib_arg)) {
                fs::path ibp = proj.root_dir / ib;
                if (fs::is_directory(ibp)) included_builds.push_back(ibp);
            }
        }

        proj.root_name = find_string_assign(eff, "rootProject.name");

        // Named version catalogs
        for (const auto& vcblk : extract_blocks(eff, "versionCatalogs")) {
            size_t pos = 0;
            while ((pos = vcblk.find("create", pos)) != std::string::npos) {
                size_t lp = vcblk.find('(', pos + 6);
                if (lp == std::string::npos) break;
                size_t rp = find_matching_delim(vcblk, lp, '(', ')');
                if (rp == std::string::npos) break;
                auto qs = extract_quoted_strings(vcblk.substr(lp + 1, rp - lp - 1));
                size_t lb = vcblk.find('{', rp + 1);
                if (lb == std::string::npos) { pos = rp + 1; continue; }
                size_t rb = find_matching_delim(vcblk, lb, '{', '}');
                if (rb == std::string::npos) break;
                if (!qs.empty()) {
                    std::string body = vcblk.substr(lb + 1, rb - lb - 1);
                    auto fargs = extract_call_args(body, "files");
                    if (!fargs.empty()) {
                        auto fqs = extract_quoted_strings(fargs[0]);
                        if (!fqs.empty()) {
                            fs::path tf = proj.root_dir / fqs[0];
                            if (fs::is_regular_file(tf)) {
                                proj.catalogs[qs[0]] = parse_version_catalog_file(qs[0], tf);
                                proj.input_files.push_back(tf);
                            }
                        }
                    }
                }
                pos = rb + 1;
            }
        }

        // Repositories
        for (const auto& drm : extract_blocks(eff, "dependencyResolutionManagement")) {
            for (const auto& rblk : extract_blocks(drm, "repositories")) {
                parse_repos_block(rblk, proj.repos);
                parse_ivy_repos_from_block(rblk, proj.ivy_repos);
            }
        }
        if (proj.repos.empty()) {
            for (const auto& rblk : extract_blocks(eff, "repositories")) {
                parse_repos_block(rblk, proj.repos);
                parse_ivy_repos_from_block(rblk, proj.ivy_repos);
            }
        }

        // include(...)
        for (const auto& inc_arg : extract_call_args(eff, "include")) {
            for (const auto& raw_m : extract_quoted_strings(inc_arg)) {
                std::string mp = raw_m;
                if (!mp.empty() && mp[0] != ':') mp = ":" + mp;
                if (std::find(mod_paths.begin(), mod_paths.end(), mp) == mod_paths.end()) {
                    mod_paths.push_back(mp);
                }
            }
        }
        // project(":x").projectDir = file("...")
        size_t ppos = 0;
        while ((ppos = eff.find("project(", ppos)) != std::string::npos) {
            size_t rp = find_matching_delim(eff, ppos + 7, '(', ')');
            if (rp == std::string::npos) break;
            auto pqs = extract_quoted_strings(eff.substr(ppos + 8, rp - (ppos + 8)));
            size_t nl = eff.find('\n', rp);
            std::string rest = eff.substr(rp + 1, nl == std::string::npos ? std::string::npos : nl - rp - 1);
            if (!pqs.empty() && rest.find("projectDir") != std::string::npos) {
                auto fargs = extract_call_args(rest, "file");
                if (!fargs.empty()) {
                    auto fqs = extract_quoted_strings(fargs[0]);
                    if (!fqs.empty()) {
                        std::string mp = pqs[0];
                        if (!mp.empty() && mp[0] != ':') mp = ":" + mp;
                        mod_dir_overrides[mp] = proj.root_dir / fqs[0];
                    }
                }
            }
            ppos = rp + 1;
        }
    }

    // Default repos if none declared
    if (proj.repos.empty()) {
        add_unique_repo(proj.repos, {"mavenCentral", "https://repo.maven.apache.org/maven2/"});
        add_unique_repo(proj.repos, {"google", "https://dl.google.com/dl/android/maven2/"});
    }

    // Single-module project fallback (no include() in settings.gradle)
    if (mod_paths.empty() &&
        (fs::is_regular_file(proj.root_dir / "build.gradle.kts") ||
         fs::is_regular_file(proj.root_dir / "build.gradle"))) {
        mod_paths.push_back(":");
        mod_dir_overrides[":"] = proj.root_dir;
    }

    // Detect Kotlin version from catalogs if present (supports "kotlin", "kotlin.version", "kotlin-version", or kotlin plugin)
    for (const auto& [cname, cat] : proj.catalogs) {
        for (const auto& [vk, vv] : cat.versions) {
            if ((vk == "kotlin" || vk == "kotlin.version" || vk == "kotlin.stdlib") && !vv.empty()) {
                proj.kotlin_version = vv;
                break;
            }
        }
        if (!proj.kotlin_version.empty()) break;
        for (const auto& [pk, pv] : cat.plugins) {
            if ((pv.id.rfind("org.jetbrains.kotlin.", 0) == 0 || pv.id == "kotlin-android") && !pv.version.empty()) {
                proj.kotlin_version = pv.version;
                break;
            }
        }
        if (!proj.kotlin_version.empty()) break;
    }

    // 4. Load buildSrc & includeBuild convention plugins (.gradle.kts) and helper functions (.kt)
    std::map<std::string, std::string> convention_scripts;
    std::map<std::string, std::string> convention_helpers;
    std::map<std::string, DepHelperSpec> dep_helpers;
    std::vector<fs::path> build_logic_roots = { proj.root_dir / "buildSrc" };
    for (const auto& ib : included_builds) build_logic_roots.push_back(ib);
    for (const auto& bl_root : build_logic_roots) {
        // Discover Java @TaskAction classes + build-logic Maven deps (e.g. ASM) dynamically
        fs::path bl_java = bl_root / "src" / "main" / "java";
        if (fs::is_directory(bl_java)) {
            proj.build_logic_java_dirs.push_back(bl_java.string());
            for (const auto& e : fs::recursive_directory_iterator(bl_java)) {
                if (!e.is_regular_file() || e.path().extension() != ".java") continue;
                proj.input_files.push_back(e.path());
                std::string jsrc = pl_read_file(e.path());
                if (jsrc.find("@TaskAction") == std::string::npos) continue;
                std::string pkg;
                size_t pp = jsrc.find("package ");
                if (pp != std::string::npos) {
                    size_t sc = jsrc.find(';', pp + 8);
                    if (sc != std::string::npos) pkg = pl_trim(jsrc.substr(pp + 8, sc - (pp + 8)));
                }
                std::string stem = e.path().stem().string();
                if (!stem.empty()) {
                    proj.build_logic_task_classes.insert(pkg.empty() ? stem : (pkg + "." + stem));
                }
            }
        }
        fs::path bl_gradle = fs::is_regular_file(bl_root / "build.gradle.kts")
                           ? (bl_root / "build.gradle.kts") : (bl_root / "build.gradle");
        if (fs::is_regular_file(bl_gradle)) {
            proj.input_files.push_back(bl_gradle);
            LoadedModule bl_tmp;
            bl_tmp.dir = bl_root;
            parse_build_script_into_module(pl_read_file(bl_gradle), proj.root_dir, proj.catalogs, bl_tmp, dep_helpers);
            for (const auto& bd : bl_tmp.maven_deps) {
                if (bd.version.empty()) continue;
                // Skip Gradle/Kotlin plugin jars; keep pure JVM runtime libraries needed by @TaskAction classes
                if (bd.group == "org.jetbrains.kotlin" || bd.group.rfind("com.android.tools.build", 0) == 0) continue;
                std::string c = bd.coord();
                if (std::find(proj.build_logic_deps.begin(), proj.build_logic_deps.end(), c) == proj.build_logic_deps.end()) {
                    proj.build_logic_deps.push_back(c);
                }
            }
        }
        fs::path build_src_kt = bl_root / "src" / "main" / "kotlin";
        if (!fs::is_directory(build_src_kt)) continue;
        for (const auto& e : fs::recursive_directory_iterator(build_src_kt)) {
            if (e.is_regular_file()) {
                std::string fn = e.path().filename().string();
                const std::string suf = ".gradle.kts";
                if (fn.size() > suf.size() && fn.compare(fn.size() - suf.size(), suf.size(), suf) == 0) {
                    std::string id = pl_to_lower(fn.substr(0, fn.size() - suf.size()));
                    convention_scripts[id] = pl_read_file(e.path());
                    proj.input_files.push_back(e.path());
                } else if (fn.size() > 3 && fn.compare(fn.size() - 3, 3, ".kt") == 0) {
                    std::string src = pl_strip_comments(pl_read_file(e.path()));
                    proj.input_files.push_back(e.path());
                    extract_dep_helpers_from_kotlin_src(src, dep_helpers);
                    // Extract `fun [Receiver.]name(...) { ... }` bodies
                    size_t fp = 0;
                    while ((fp = src.find("fun ", fp)) != std::string::npos) {
                        bool lok = (fp == 0) || (!std::isalnum(static_cast<unsigned char>(src[fp - 1])) && src[fp - 1] != '_');
                        if (!lok) { fp += 4; continue; }
                        size_t lp = src.find('(', fp + 4);
                        if (lp == std::string::npos) break;
                        size_t rp = find_matching_delim(src, lp, '(', ')');
                        if (rp == std::string::npos) break;
                        std::string sig = pl_trim(src.substr(fp + 4, lp - (fp + 4)));
                        size_t dot = sig.rfind('.');
                        std::string fname = (dot != std::string::npos) ? pl_trim(sig.substr(dot + 1)) : sig;
                        size_t lb = rp + 1;
                        while (lb < src.size() && std::isspace(static_cast<unsigned char>(src[lb]))) ++lb;
                        if (lb < src.size() && src[lb] == '{') {
                            size_t rb = find_matching_delim(src, lb, '{', '}');
                            if (rb != std::string::npos && !fname.empty()) {
                                convention_helpers[fname] = src.substr(lb + 1, rb - lb - 1);
                                fp = rb + 1;
                                continue;
                            }
                        }
                        fp = rp + 1;
                    }
                }
            }
        }
    }

    // 5. Parse each module
    for (const auto& mp : mod_paths) {
        LoadedModule mod;
        mod.path = mp;
        auto oit = mod_dir_overrides.find(mp);
        if (oit != mod_dir_overrides.end()) {
            mod.dir = oit->second;
        } else {
            std::string rel = mp;
            if (!rel.empty() && rel[0] == ':') rel = rel.substr(1);
            for (char& c : rel) if (c == ':') c = '/';
            mod.dir = proj.root_dir / rel;
        }
        if (!fs::is_directory(mod.dir)) continue;

        fs::path bf = fs::is_regular_file(mod.dir / "build.gradle.kts")
                    ? (mod.dir / "build.gradle.kts")
                    : (mod.dir / "build.gradle");
        if (fs::is_regular_file(bf)) {
            proj.input_files.push_back(bf);
            parse_build_script_into_module(pl_read_file(bf), proj.root_dir, proj.catalogs, mod, dep_helpers, proj.build_logic_task_classes);
            // Apply any referenced buildSrc convention plugins (so compileSdk/minSdk/jvmTarget/common deps/compiler args propagate)
            std::vector<std::string> applied_plugins = mod.plugins;
            for (const auto& pid : applied_plugins) {
                auto cit = convention_scripts.find(pid);
                if (cit != convention_scripts.end()) {
                    parse_build_script_into_module(cit->second, proj.root_dir, proj.catalogs, mod, dep_helpers, proj.build_logic_task_classes);
                    for (const auto& [hname, hbody] : convention_helpers) {
                        if (cit->second.find(hname + "(") != std::string::npos) {
                            parse_build_script_into_module(hbody, proj.root_dir, proj.catalogs, mod, dep_helpers, proj.build_logic_task_classes);
                        }
                    }
                }
            }
        }
        discover_module_conventions(mod);
        select_active_variant(mod, requested_variant);
        proj.modules[mp] = std::move(mod);
    }

    // Deduplicate input_files
    std::sort(proj.input_files.begin(), proj.input_files.end());
    proj.input_files.erase(std::unique(proj.input_files.begin(), proj.input_files.end()), proj.input_files.end());
    return proj;
}

} // namespace spinel
