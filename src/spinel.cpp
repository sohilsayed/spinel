#include "worker_client.hpp"
#include "classpath.hpp"

#ifdef _WIN32
static constexpr const char* CP_SEP = ";";
#else
static constexpr const char* CP_SEP = ":";
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#endif

#include "android_tools.hpp"
#include "doctor.hpp"
#include "hash.hpp"
#include "json.hpp"
#include "plugin_codegen.hpp"
#include "process.hpp"
#include "project_loader.hpp"
#include "tasks.hpp"

using spinel::RpcResult;
using spinel::worker_rpc;
using spinel::artifact_key;

#include <algorithm>
#include <atomic>
#include <cctype>
#include <future>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

struct HostProfile {
    unsigned int cores = 2;
    uint64_t total_ram_mb = 4096;
    uint64_t avail_ram_mb = 2048;
    int backend_threads = 1;
};

static HostProfile detect_host() {
    HostProfile hp;
    unsigned int c = std::thread::hardware_concurrency();
    hp.cores = (c > 0) ? c : 2;
#ifdef _WIN32
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        hp.total_ram_mb = static_cast<uint64_t>(ms.ullTotalPhys / (1024ULL * 1024ULL));
        hp.avail_ram_mb = static_cast<uint64_t>(ms.ullAvailPhys / (1024ULL * 1024ULL));
    }
#elif defined(__linux__)
    std::ifstream mi("/proc/meminfo");
    std::string key, unit;
    uint64_t kb = 0;
    bool got_total = false, got_avail = false;
    while (mi >> key >> kb >> unit) {
        if (key == "MemTotal:") { hp.total_ram_mb = kb / 1024; got_total = true; }
        else if (key == "MemAvailable:") { hp.avail_ram_mb = kb / 1024; got_avail = true; }
        if (got_total && got_avail) break;
    }
    if (!got_avail) hp.avail_ram_mb = hp.total_ram_mb / 2;
#elif defined(__APPLE__)
    uint64_t mem = 0;
    size_t len = sizeof(mem);
    if (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0) {
        hp.total_ram_mb = mem / (1024 * 1024);
        hp.avail_ram_mb = hp.total_ram_mb / 2;
    }
#endif
    // Default to 1 backend thread for deterministic, race-free JVM IR codegen
    // (Kotlin 2.4.0's experimental -Xbackend-threads>1 has an ArrayList race in JvmIrCodegenFactory).
    // Override via --backend-threads <N>.
    hp.backend_threads = 1;
    return hp;
}

static std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

static fs::path get_exe_dir() {
#ifdef _WIN32
    char buf[MAX_PATH];
    DWORD len = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) return fs::path(buf).parent_path();
#elif defined(__linux__)
    char buf[4096];
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) { buf[len] = '\0'; return fs::path(buf).parent_path(); }
#elif defined(__APPLE__)
    char buf[4096];
    uint32_t sz = sizeof(buf);
    if (_NSGetExecutablePath(buf, &sz) == 0) return fs::path(buf).parent_path();
#endif
    return fs::current_path();
}

static fs::path default_cache_root() {
    std::string sh = env_or_empty("SPINEL_HOME");
    std::string guh = env_or_empty("GRADLE_USER_HOME");
#ifdef _WIN32
    std::string home = env_or_empty("USERPROFILE");
#else
    std::string home = env_or_empty("HOME");
#endif
    return spinel::resolve_spinel_home(sh, guh, home);
}

static fs::path default_cache_dir() {
    return default_cache_root() / "dex-cache";
}

static std::string detect_android_sdk() {
    for (const char* var : {"ANDROID_HOME", "ANDROID_SDK_ROOT"}) {
        std::string v = env_or_empty(var);
        if (!v.empty() && fs::is_directory(v)) return v;
    }
#ifdef _WIN32
    std::string local = env_or_empty("LOCALAPPDATA");
    if (!local.empty()) {
        fs::path p = fs::path(local) / "Android" / "Sdk";
        if (fs::is_directory(p)) return p.string();
    }
#else
    std::string home = env_or_empty("HOME");
    if (!home.empty()) {
        for (const auto& sub : {"Android/Sdk", "Library/Android/sdk"}) {
            fs::path p = fs::path(home) / sub;
            if (fs::is_directory(p)) return p.string();
        }
    }
#endif
    return "";
}

static std::string detect_build_tools(const std::string& sdk_dir) {
    if (sdk_dir.empty()) return "";
    fs::path bt = fs::path(sdk_dir) / "build-tools";
    if (!fs::is_directory(bt)) return "";
    std::vector<std::string> vers;
    for (const auto& e : fs::directory_iterator(bt)) {
        if (e.is_directory() && fs::is_regular_file(e.path() / "lib" / "d8.jar")) {
            vers.push_back(e.path().filename().string());
        }
    }
    if (vers.empty()) return "";
    std::sort(vers.begin(), vers.end());
    return (bt / vers.back()).string();
}

static std::string detect_android_jar(const std::string& sdk_dir, const std::string& compile_sdk) {
    if (sdk_dir.empty()) return "";
    fs::path plats = fs::path(sdk_dir) / "platforms";
    if (!fs::is_directory(plats)) return "";
    if (!compile_sdk.empty()) {
        fs::path exact = plats / ("android-" + compile_sdk) / "android.jar";
        if (fs::is_regular_file(exact)) return exact.string();
    }
    std::vector<std::string> dirs;
    for (const auto& e : fs::directory_iterator(plats)) {
        if (e.is_directory() && fs::is_regular_file(e.path() / "android.jar")) {
            dirs.push_back(e.path().filename().string());
        }
    }
    if (dirs.empty()) return "";
    std::sort(dirs.begin(), dirs.end());
    return (plats / dirs.back() / "android.jar").string();
}

static std::string detect_debug_keystore() {
#ifdef _WIN32
    std::string home = env_or_empty("USERPROFILE");
#else
    std::string home = env_or_empty("HOME");
#endif
    if (home.empty()) return "";
    fs::path ks = fs::path(home) / ".android" / "debug.keystore";
    return fs::is_regular_file(ks) ? ks.string() : "";
}

static fs::path find_first_jar_in(const fs::path& dir) {
    if (!fs::is_directory(dir)) return {};
    for (const auto& e : fs::recursive_directory_iterator(dir)) {
        if (e.is_regular_file() && e.path().extension() == ".jar") {
            std::string name = e.path().filename().string();
            if (name.find("-sources.jar") == std::string::npos &&
                name.find("-javadoc.jar") == std::string::npos) {
                return e.path();
            }
        }
    }
    return {};
}

static std::vector<fs::path> gradle_home_candidates() {
    std::vector<fs::path> gradle_homes;
    std::string guh = env_or_empty("GRADLE_USER_HOME");
    if (!guh.empty()) gradle_homes.push_back(fs::path(guh));
#ifdef _WIN32
    std::string prof = env_or_empty("USERPROFILE");
    if (!prof.empty()) gradle_homes.push_back(fs::path(prof) / ".gradle");
#else
    std::string home = env_or_empty("HOME");
    if (!home.empty()) gradle_homes.push_back(fs::path(home) / ".gradle");
#endif
    return gradle_homes;
}

static std::string discover_d8_jar(const std::string& build_tools_dir) {
    // Prefer newest com.android.tools:r8 JAR from Gradle cache (supports newer Kotlin bytecode like 2.4+)
    for (const auto& gh : gradle_home_candidates()) {
        fs::path r8_dir = gh / "caches" / "modules-2" / "files-2.1" / "com.android.tools" / "r8";
        if (!fs::is_directory(r8_dir)) continue;
        std::vector<std::string> vers;
        for (const auto& e : fs::directory_iterator(r8_dir)) {
            if (e.is_directory()) vers.push_back(e.path().filename().string());
        }
        if (!vers.empty()) {
            std::sort(vers.begin(), vers.end());
            fs::path j = find_first_jar_in(r8_dir / vers.back());
            if (!j.empty()) return j.string();
        }
    }
    // Also check Spinel's own bootstrap cache (~/.spinel/caches/modules-2/com/android/tools/r8)
    {
        fs::path sr8_dir = default_cache_root() / "caches" / "modules-2" / "com" / "android" / "tools" / "r8";
        if (fs::is_directory(sr8_dir)) {
            std::vector<std::string> vers;
            for (const auto& e : fs::directory_iterator(sr8_dir)) {
                if (e.is_directory()) vers.push_back(e.path().filename().string());
            }
            if (!vers.empty()) {
                std::sort(vers.begin(), vers.end());
                fs::path j = find_first_jar_in(sr8_dir / vers.back());
                if (!j.empty()) return j.string();
            }
        }
    }
    if (!build_tools_dir.empty()) {
        fs::path d8_jar = fs::path(build_tools_dir) / "lib" / "d8.jar";
        if (fs::is_regular_file(d8_jar)) return d8_jar.string();
    }
    return "";
}

static std::vector<std::string> discover_bta_jars(const std::string& bta_dir, const std::string& requested_ver) {
    std::vector<std::string> jars;
    if (!bta_dir.empty() && fs::is_directory(bta_dir)) {
        for (const auto& e : fs::directory_iterator(bta_dir)) {
            if (e.is_regular_file() && e.path().extension() == ".jar") {
                jars.push_back(e.path().string());
            }
        }
        return jars;
    }

    auto has_complete_bta = [](const fs::path& korg, const std::string& v) -> bool {
        if (v.empty()) return false;
        return !find_first_jar_in(korg / "kotlin-build-tools-api" / v).empty() &&
               !find_first_jar_in(korg / "kotlin-build-tools-impl" / v).empty() &&
               !find_first_jar_in(korg / "kotlin-compiler-embeddable" / v).empty();
    };
    auto pick_best_bta_ver = [&](const fs::path& korg, const fs::path& api_dir) -> std::string {
        if (!requested_ver.empty() && has_complete_bta(korg, requested_ver) &&
            !find_first_jar_in(korg / "kotlin-build-tools-cri-impl" / requested_ver).empty()) {
            return requested_ver;
        }
        std::vector<std::string> complete_v2;
        std::vector<std::string> complete_any;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(api_dir, ec)) {
            if (ec || !e.is_directory(ec)) continue;
            std::string v = e.path().filename().string();
            if (!has_complete_bta(korg, v)) continue;
            complete_any.push_back(v);
            if (!find_first_jar_in(korg / "kotlin-build-tools-cri-impl" / v).empty()) {
                complete_v2.push_back(v);
            }
        }
        auto& pool = !complete_v2.empty() ? complete_v2 : complete_any;
        if (pool.empty()) return "";
        // Prefer the complete BTA version with the most locally cached compiler plugins, breaking ties by newest version.
        std::string best;
        int best_plugins = -1;
        for (const auto& v : pool) {
            int pcount = 0;
            for (const auto& spec : spinel::kotlin_plugin_registry()) {
                if (!find_first_jar_in(korg / spec.compiler_artifact / v).empty()) pcount++;
            }
            if (pcount > best_plugins || (pcount == best_plugins && v > best)) {
                best_plugins = pcount;
                best = v;
            }
        }
        return best;
    };

    const std::vector<std::string> artifacts = {
        "kotlin-build-tools-api",
        "kotlin-build-tools-impl",
        "kotlin-build-tools-cri-impl",
        "kotlin-compiler-embeddable",
        "kotlin-compiler-runner",
        "kotlin-tooling-core",
        "kotlin-stdlib",
        "kotlin-reflect",
        "kotlin-daemon-embeddable",
        "kotlin-script-runtime"
    };

    for (const auto& gh : gradle_home_candidates()) {
        fs::path files21 = gh / "caches" / "modules-2" / "files-2.1";
        fs::path korg = files21 / "org.jetbrains.kotlin";
        fs::path api_dir = korg / "kotlin-build-tools-api";
        if (!fs::is_directory(api_dir)) continue;

        std::string ver = pick_best_bta_ver(korg, api_dir);
        if (ver.empty()) continue;

        for (const auto& art : artifacts) {
            fs::path j = find_first_jar_in(korg / art / ver);
            if (!j.empty()) jars.push_back(j.string());
        }
        auto add_latest = [&](const fs::path& group_art_dir) {
            if (!fs::is_directory(group_art_dir)) return;
            std::vector<std::string> cvers;
            for (const auto& e : fs::directory_iterator(group_art_dir)) {
                if (e.is_directory()) cvers.push_back(e.path().filename().string());
            }
            if (!cvers.empty()) {
                std::sort(cvers.begin(), cvers.end());
                fs::path cj = find_first_jar_in(group_art_dir / cvers.back());
                if (!cj.empty()) jars.push_back(cj.string());
            }
        };
        add_latest(files21 / "org.jetbrains.kotlinx" / "kotlinx-coroutines-core-jvm");
        add_latest(files21 / "org.jetbrains" / "annotations");
        return jars;
    }
    // Also check Spinel's own clean Maven cache ($SPINEL_HOME/caches/modules-2/org/jetbrains/kotlin/...)
    {
        fs::path s_m2 = default_cache_root() / "caches" / "modules-2";
        fs::path korg = s_m2 / "org" / "jetbrains" / "kotlin";
        fs::path api_dir = korg / "kotlin-build-tools-api";
        if (fs::is_directory(api_dir)) {
            std::string ver = pick_best_bta_ver(korg, api_dir);
            if (!ver.empty()) {
                for (const auto& art : artifacts) {
                    fs::path j = find_first_jar_in(korg / art / ver);
                    if (!j.empty()) jars.push_back(j.string());
                }
            }
        }
    }
    return jars;
}

static std::vector<std::string> find_sqldelight_kt_sources(const std::string& build_dir) {
    std::vector<std::string> out;
    fs::path root = fs::path(build_dir) / "generated" / "sqldelight";
    if (!fs::is_directory(root)) return out;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file() && entry.path().extension() == ".kt") {
            out.push_back(entry.path().string());
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// Live-scan active variant source root directories and drop any deleted/renamed
// cached paths so adding, renaming, or deleting .kt/.java files never causes
// FileNotFoundException or requires re-running `spinel extract`.
static std::vector<std::string> discover_live_sources(
    const std::string& mod_dir,
    const std::vector<std::string>& explicit_source_dirs,
    const std::vector<std::string>& cached_sources) {
    std::set<std::string> roots_norm;
    std::vector<fs::path> roots;
    auto add_root = [&](const fs::path& p) {
        std::error_code ec;
        if (!fs::is_directory(p, ec)) return;
        std::string key = spinel::normalize_path_cmp(p.string());
        if (roots_norm.insert(key).second) roots.push_back(p);
    };
    for (const auto& d : explicit_source_dirs) add_root(fs::path(d));

    // Also infer <mod_dir>/src/<sourceSet>/(java|kotlin) from cached_sources
    // so existing build-graph.json files benefit immediately without re-extracting.
    std::string mod_src_prefix = spinel::normalize_path_cmp(mod_dir, true);
    if (!mod_src_prefix.empty() && mod_src_prefix.back() != '/') mod_src_prefix += '/';
    mod_src_prefix += "src/";
    for (const auto& s : cached_sources) {
        std::string norm = spinel::normalize_path_cmp(s, true);
        if (norm.size() > mod_src_prefix.size() &&
            norm.compare(0, mod_src_prefix.size(), mod_src_prefix) == 0) {
            std::string rel = norm.substr(mod_src_prefix.size());
            size_t slash1 = rel.find('/');
            if (slash1 != std::string::npos) {
                size_t slash2 = rel.find('/', slash1 + 1);
                if (slash2 != std::string::npos) {
                    std::string set_name = rel.substr(0, slash1);
                    std::string lang = rel.substr(slash1 + 1, slash2 - slash1 - 1);
                    if (lang == "java" || lang == "kotlin") {
                        add_root(fs::path(mod_dir) / "src" / set_name / lang);
                    }
                }
            }
        }
    }

    std::map<std::string, std::string> by_norm;
    std::error_code ec;
    // Keep only cached sources that still exist on disk
    for (const auto& s : cached_sources) {
        if (fs::is_regular_file(s, ec)) {
            by_norm[spinel::normalize_path_cmp(s)] = s;
        }
    }
    // Merge live-scanned .kt / .java files from active source roots
    for (const auto& r : roots) {
        for (const auto& entry : fs::recursive_directory_iterator(r, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            std::string ext = entry.path().extension().string();
            if (ext == ".kt" || ext == ".java") {
                std::string p = entry.path().string();
                std::string key = spinel::normalize_path_cmp(p);
                if (!by_norm.count(key)) by_norm[key] = p;
            }
        }
    }
    std::vector<std::string> out;
    out.reserve(by_norm.size());
    for (auto& [_, p] : by_norm) out.push_back(std::move(p));
    std::sort(out.begin(), out.end());
    return out;
}

static std::vector<std::string> split_delim(const std::string& s, char sep) {
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t next = s.find(sep, pos);
        if (next == std::string::npos) {
            parts.push_back(s.substr(pos));
            break;
        }
        parts.push_back(s.substr(pos, next - pos));
        pos = next + 1;
    }
    return parts;
}

static bool task_outputs_present(const std::vector<std::string>& outputs, std::string* first_missing = nullptr) {
    std::error_code ec;
    for (const auto& o : outputs) {
        if (o.empty()) continue;
        if (!fs::exists(o, ec)) {
            if (first_missing) *first_missing = o;
            return false;
        }
        if (fs::is_directory(o, ec) && fs::is_empty(o, ec)) {
            if (first_missing) *first_missing = o + " (empty dir)";
            return false;
        }
    }
    return true;
}

static std::string parse_ping_kotlin_version(const std::string& header_line) {
    size_t kp = header_line.find("KOTLIN=");
    if (kp == std::string::npos) return "";
    size_t ke = header_line.find(' ', kp + 7);
    return header_line.substr(kp + 7, ke == std::string::npos ? std::string::npos : ke - (kp + 7));
}

static bool ensure_worker_running(
    int port,
    bool allow_autostart,
    const std::string& worker_xmx,
    int idle_timeout_sec,
    const std::string& bta_dir,
    const std::string& kotlin_version,
    const std::string& build_tools_dir,
    bool verbose = false,
    std::string* out_worker_kotlin_ver = nullptr
) {
    RpcResult ping = worker_rpc(port, "PING", {}, true);
    if (ping.code == 0) {
        if (out_worker_kotlin_ver) *out_worker_kotlin_ver = parse_ping_kotlin_version(ping.header_line);
        return true;
    }
    if (!allow_autostart) {
        std::cerr << "[spinel] SpinelWorker not reachable on 127.0.0.1:" << port
                  << " (and --no-autostart was specified).\n";
        return false;
    }

    fs::path exe_dir = get_exe_dir();
    auto bta_jars = discover_bta_jars(bta_dir, kotlin_version);
    if (bta_jars.empty()) {
        // First-time user with zero Gradle caches: self-bootstrap Kotlin BTA + R8 via MavenResolver!
        if (spinel::bootstrap_bta_and_r8(exe_dir, default_cache_root(), kotlin_version)) {
            bta_jars = discover_bta_jars(bta_dir, kotlin_version);
        }
    }
    if (bta_jars.empty()) {
        std::cerr << "[spinel] Cannot auto-start SpinelWorker: Kotlin BTA JARs not found (check internet or pass --bta-dir).\n";
        return false;
    }

    std::string d8_jar = discover_d8_jar(build_tools_dir);
    fs::path worker_dir = spinel::ensure_worker_compiled(exe_dir, default_cache_root(), bta_jars, d8_jar, CP_SEP);
    if (worker_dir.empty()) {
        std::cerr << "[spinel] Cannot auto-start SpinelWorker: SpinelWorker.class / SpinelWorker.java not found.\n";
        return false;
    }

    std::ostringstream cp;
    cp << worker_dir.string();
    for (const auto& j : bta_jars) cp << CP_SEP << j;
    if (!d8_jar.empty()) cp << CP_SEP << d8_jar;
    if (!build_tools_dir.empty()) {
        fs::path apksig_jar = fs::path(build_tools_dir) / "lib" / "apksigner.jar";
        if (fs::is_regular_file(apksig_jar)) cp << CP_SEP << apksig_jar.string();
    }

    std::vector<std::string> jargs = {
        "-Xms256m",
        "-Xmx" + worker_xmx,
        "-XX:+UseG1GC",
        "-XX:+UseStringDeduplication",
        "-XX:SoftRefLRUPolicyMSPerMB=0",
        "-XX:G1PeriodicGCInterval=30000",
        "-XX:MaxHeapFreeRatio=35",
        "-XX:MinHeapFreeRatio=15",
        "-cp", cp.str(),
        "SpinelWorker",
        std::to_string(port),
        std::to_string(idle_timeout_sec)
    };
    std::cout << "[spinel] Auto-starting SpinelWorker on port " << port
              << " (-Xmx" << worker_xmx << ", idle=" << idle_timeout_sec << "s)...\n";
    int rc = spinel::run_process("java", jargs, /*background=*/true);
    if (rc != 0) {
        std::cerr << "[spinel] Failed to spawn java SpinelWorker.\n";
        return false;
    }

    for (int attempt = 0; attempt < 75; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        RpcResult p = worker_rpc(port, "PING", {}, true);
        if (p.code == 0) {
            std::string kv = parse_ping_kotlin_version(p.header_line);
            if (out_worker_kotlin_ver) *out_worker_kotlin_ver = kv;
            if (verbose) {
                std::cout << "[spinel] SpinelWorker ready (" << p.header_line << ")\n";
            } else {
                std::cout << "[spinel] Worker ready" << (kv.empty() ? "" : (" (Kotlin " + kv + ")")) << "\n";
            }
            return true;
        }
    }
    std::cerr << "[spinel] Timed out waiting for SpinelWorker on port " << port << ".\n"
              << "[spinel] Hint: check Java/truststore (JAVA_TOOL_OPTIONS) and worker classes in "
              << worker_dir.string() << ".\n";
    return false;
}

struct FilteredJar {
    std::string orig_path, dep;
    std::vector<std::string> includes, excludes;
};

struct Module {
    std::string path, dir, build_dir, safe;
    std::string application_id, ns, version_code, version_name, main_class, run_working_dir, manifest_file, cmake_path;
    std::vector<std::string> deps, sources, common_sources, java_sources, classpath, runtime_classpath, run_jvm_args, pluginClasspath, args;
    std::vector<std::string> test_sources, test_classpath, test_runtime_classpath, test_plugin_classpath, test_args;
    std::vector<std::string> res_dirs, assets_dirs, aidl_dirs, build_config_fields;
    std::vector<std::string> sqldelight_tasks, sqldelight_dirs, prep_tasks, post_tasks, custom_tasks, source_dirs;
    std::vector<FilteredJar> filtered_jars;
    std::string stubs_android_jar, stubs_output_jar;
    std::vector<std::string> stubs_shim_modules;
    int stubs_depth = 4;
    bool stubs_log_calls = false;
};

static std::string discover_apk_res(const std::string& build_dir, const std::string& variant) {
    fs::path root = fs::path(build_dir) / "intermediates" / "linked_resources_binary_format" / variant;
    if (!fs::is_directory(root)) return "";
    std::vector<fs::path> cands;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (e.is_regular_file() && e.path().extension() == ".ap_") cands.push_back(e.path());
    }
    if (cands.empty()) return "";
    std::sort(cands.begin(), cands.end());
    return cands.front().string();
}

static void discover_native_libs(const std::string& build_dir, const std::string& variant, std::string& abi, std::vector<std::string>& so_dirs) {
    fs::path root = fs::path(build_dir) / "intermediates" / "merged_native_libs" / variant;
    if (!fs::is_directory(root)) return;
    std::map<std::string, std::string> abi_to_dir;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (e.is_regular_file() && e.path().extension() == ".so") {
            fs::path p = e.path().parent_path();
            abi_to_dir[p.filename().string()] = p.string();
        }
    }
    if (abi_to_dir.empty()) return;
    if (!abi.empty() && abi_to_dir.count(abi)) {
        so_dirs.push_back(abi_to_dir[abi]);
        return;
    }
    // Prefer arm64-v8a if available, otherwise pick first available ABI dynamically
    if (abi_to_dir.count("arm64-v8a")) {
        abi = "arm64-v8a";
        so_dirs.push_back(abi_to_dir["arm64-v8a"]);
    } else {
        abi = abi_to_dir.begin()->first;
        so_dirs.push_back(abi_to_dir.begin()->second);
    }
}

static bool native_sources_newer(const std::string& cmake_file, const std::vector<std::string>& so_dirs) {
    if (cmake_file.empty() || !fs::is_regular_file(cmake_file)) return false;
    std::error_code ec;
    fs::file_time_type newest_src = fs::file_time_type::min();
    for (const auto& scan_root : spinel::collect_cmake_source_dirs(cmake_file)) {
        for (auto it = fs::recursive_directory_iterator(scan_root, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_directory(ec)) {
                auto fn = it->path().filename().string();
                if (fn == ".git" || fn == "build" || fn == ".cxx" || fn == ".spinel" || fn == "third_party") {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (!it->is_regular_file(ec)) continue;
            std::string ext = it->path().extension().string();
            if (ext == ".c" || ext == ".cpp" || ext == ".cc" || ext == ".cxx" ||
                ext == ".h" || ext == ".hpp" || it->path().filename() == "CMakeLists.txt") {
                auto mt = fs::last_write_time(it->path(), ec);
                if (!ec && mt > newest_src) newest_src = mt;
            }
        }
    }
    fs::file_time_type oldest_so = fs::file_time_type::max();
    bool has_so = false;
    for (const auto& sd : so_dirs) {
        if (!fs::is_directory(sd)) continue;
        for (const auto& e : fs::recursive_directory_iterator(sd, ec)) {
            if (ec || !e.is_regular_file(ec) || e.path().extension() != ".so") continue;
            auto mt = fs::last_write_time(e.path(), ec);
            if (!ec && mt < oldest_so) oldest_so = mt;
            has_so = true;
        }
    }
    return has_so && newest_src > oldest_so;
}

static void discover_assets_dirs(const std::string& mod_dir, const std::string& build_dir, const std::string& variant, std::vector<std::string>& assets_dirs) {
    fs::path merged = fs::path(build_dir) / "intermediates" / "assets" / variant;
    if (fs::is_directory(merged)) {
        for (const auto& e : fs::directory_iterator(merged)) {
            if (e.is_directory()) {
                assets_dirs.push_back(e.path().string());
                return;
            }
        }
    }
    fs::path src_assets = fs::path(mod_dir) / "src" / "main" / "assets";
    if (fs::is_directory(src_assets)) assets_dirs.push_back(src_assets.string());
}

static std::string file_stat_sig(const fs::path& p) {
    std::error_code ec;
    auto sz = fs::file_size(p, ec);
    if (ec) return "MISSING";
    auto mt = fs::last_write_time(p, ec).time_since_epoch().count();
    return std::to_string(sz) + ":" + std::to_string(mt);
}

static void collect_transitive_deps(
    const std::string& mod,
    const std::map<std::string, Module>& mods,
    std::set<std::string>& out
) {
    if (!out.insert(mod).second) return;
    auto it = mods.find(mod);
    if (it == mods.end()) return;
    for (const auto& d : it->second.deps) {
        if (mods.count(d)) collect_transitive_deps(d, mods, out);
    }
}

static bool match_ant_glob_rec(const std::string& s, size_t si, const std::string& p, size_t pi) {
    while (pi < p.size()) {
        if (pi + 1 < p.size() && p[pi] == '*' && p[pi + 1] == '*') {
            size_t next_pi = pi + 2;
            if (next_pi < p.size() && p[next_pi] == '/') next_pi++;
            if (next_pi == p.size()) return true;
            for (size_t k = si; k <= s.size(); ++k) {
                if (match_ant_glob_rec(s, k, p, next_pi)) return true;
            }
            return false;
        }
        if (p[pi] == '*') {
            size_t next_pi = pi + 1;
            for (size_t k = si; k <= s.size(); ++k) {
                if (k > si && s[k - 1] == '/') break;
                if (match_ant_glob_rec(s, k, p, next_pi)) return true;
            }
            return false;
        }
        if (si >= s.size()) return false;
        if (p[pi] == '?' && s[si] != '/') { si++; pi++; continue; }
        if (p[pi] == s[si]) { si++; pi++; continue; }
        return false;
    }
    return si == s.size();
}

static bool matches_ant_glob(const std::string& rel_path, const std::string& pattern) {
    std::string s = rel_path;
    std::string p = pattern;
    std::replace(s.begin(), s.end(), '\\', '/');
    std::replace(p.begin(), p.end(), '\\', '/');
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    while (!p.empty() && p.front() == '/') p.erase(p.begin());
    if (!p.empty() && p.back() == '/') p += "**";
    return match_ant_glob_rec(s, 0, p, 0);
}

static bool passes_jar_filters(
    const std::string& rel_path,
    const std::vector<std::string>& includes,
    const std::vector<std::string>& excludes
) {
    if (!includes.empty()) {
        bool inc_ok = false;
        for (const auto& pat : includes) {
            if (matches_ant_glob(rel_path, pat)) { inc_ok = true; break; }
        }
        if (!inc_ok) return false;
    }
    for (const auto& pat : excludes) {
        if (matches_ant_glob(rel_path, pat)) return false;
    }
    return true;
}

static std::string sync_filtered_classes(
    const fs::path& src_classes,
    const fs::path& src_manifest,
    const fs::path& dst_dir,
    const std::vector<std::string>& includes,
    const std::vector<std::string>& excludes
) {
    std::string sig = file_stat_sig(src_manifest) + "|" + spinel::hash_vec_hex(includes) + "|" + spinel::hash_vec_hex(excludes);
    fs::path sig_file = dst_dir / ".filter.sig";
    std::error_code ec;
    if (fs::is_regular_file(sig_file, ec)) {
        std::ifstream sf(sig_file);
        std::string prev;
        if (std::getline(sf, prev) && prev == sig) {
            return sig;
        }
    }
    fs::create_directories(dst_dir, ec);
    std::set<std::string> kept;
    for (const auto& e : fs::recursive_directory_iterator(src_classes, ec)) {
        if (!e.is_regular_file()) continue;
        std::string rel = fs::relative(e.path(), src_classes, ec).generic_string();
        if (ec || rel.empty()) continue;
        if (!passes_jar_filters(rel, includes, excludes)) continue;
        kept.insert(rel);
        fs::path dst = dst_dir / rel;
        fs::create_directories(dst.parent_path(), ec);
        if (!fs::is_regular_file(dst, ec) || file_stat_sig(dst) != file_stat_sig(e.path())) {
            fs::copy_file(e.path(), dst, fs::copy_options::overwrite_existing, ec);
        }
    }
    for (const auto& e : fs::recursive_directory_iterator(dst_dir, ec)) {
        if (!e.is_regular_file()) continue;
        std::string rel = fs::relative(e.path(), dst_dir, ec).generic_string();
        if (rel == ".filter.sig") continue;
        if (!kept.count(rel)) fs::remove(e.path(), ec);
    }
    std::ofstream sf(sig_file, std::ios::trunc);
    sf << sig << "\n";
    return sig;
}

static std::string find_longest_mod_for_path(
    const std::string& entry,
    const std::string& self_path,
    const std::map<std::string, std::string>& dir_to_mod
) {
    std::string best_mod;
    size_t best_len = 0;
    for (const auto& [d_dir, d_path] : dir_to_mod) {
        if (d_path != self_path && d_dir.size() > best_len && spinel::path_starts_with_dir(entry, d_dir)) {
            best_len = d_dir.size();
            best_mod = d_path;
        }
    }
    return best_mod;
}

static bool inputs_newer_than_file(const std::vector<fs::path>& dirs, const fs::path& target) {
    std::error_code ec;
    if (!fs::is_regular_file(target, ec)) return true;
    auto target_mt = fs::last_write_time(target, ec);
    if (ec) return true;
    for (const auto& d : dirs) {
        if (!fs::is_directory(d, ec)) continue;
        for (const auto& e : fs::recursive_directory_iterator(d, ec)) {
            if (ec) break;
            if (!e.is_regular_file(ec)) continue;
            auto mt = e.last_write_time(ec);
            if (!ec && mt > target_mt) return true;
        }
    }
    return false;
}

static bool run_dirty_host_cmake(const fs::path& mod_dir, const fs::path& state_dir, bool verbose) {
    for (const auto& cand : {mod_dir / "native-build", mod_dir.parent_path() / "native-build"}) {
        if (!fs::is_regular_file(cand / "build.ninja")) continue;
        std::string safe = spinel::safe_mod_name(cand.string());
        fs::path man_path = state_dir / ("cmake-" + safe + ".manifest");
        std::map<std::string, std::string> curr;
        // Hash C/C++ sources & CMakeLists from CMakeCache.txt's CMAKE_HOME_DIRECTORY if available
        fs::path src_root;
        fs::path cache_txt = cand / "CMakeCache.txt";
        if (fs::is_regular_file(cache_txt)) {
            std::ifstream cf(cache_txt);
            std::string line;
            while (std::getline(cf, line)) {
                if (line.rfind("CMAKE_HOME_DIRECTORY:INTERNAL=", 0) == 0) {
                    src_root = fs::path(line.substr(30));
                    break;
                }
            }
        }
        if (!src_root.empty() && fs::is_directory(src_root)) {
            std::vector<fs::path> scan_dirs = {src_root};
            fs::path top_cm = src_root / "CMakeLists.txt";
            if (fs::is_regular_file(top_cm)) {
                scan_dirs = spinel::collect_cmake_source_dirs(top_cm.string());
            }
            for (const auto& sd : scan_dirs) {
                std::error_code ec;
                for (auto it = fs::recursive_directory_iterator(sd, ec);
                     !ec && it != fs::recursive_directory_iterator();
                     it.increment(ec)) {
                    if (it->is_directory(ec)) {
                        auto fn = it->path().filename().string();
                        if (fn == ".git" || fn == "build" || fn == "native-build" || fn == ".cxx" || fn == "third_party") {
                            it.disable_recursion_pending();
                        }
                        continue;
                    }
                    if (!it->is_regular_file(ec)) continue;
                    std::string ext = it->path().extension().string();
                    if (ext == ".c" || ext == ".cpp" || ext == ".cc" || ext == ".cxx" ||
                        ext == ".h" || ext == ".hpp" || it->path().filename() == "CMakeLists.txt") {
                        curr[it->path().string()] = spinel::file_stat_sig(it->path());
                    }
                }
            }
        }
        auto prev = fs::exists(man_path) ? spinel::load_manifest(man_path) : std::map<std::string, std::string>{};
        if (!curr.empty() && prev == curr) {
            if (verbose) std::cout << "[spinel] Host CMake up-to-date: " << cand.string() << "\n";
            return true;
        }
        std::cout << "[spinel] Incremental host CMake build -> " << cand.string() << "\n";
        int crc = spinel::run_process("cmake", {"--build", cand.string()}, false);
        if (crc != 0) {
            std::cerr << "[spinel] WARNING: host CMake build failed (exit=" << crc << ")\n";
            return false;
        }
        if (!curr.empty()) {
            std::error_code ec;
            fs::create_directories(state_dir, ec);
            spinel::save_manifest(man_path, curr);
        }
        return true;
    }
    return true;
}

static std::string detect_latest_bta_version() {
    for (const auto& gh : gradle_home_candidates()) {
        fs::path api_dir = gh / "caches" / "modules-2" / "files-2.1" / "org.jetbrains.kotlin" / "kotlin-build-tools-api";
        if (!fs::is_directory(api_dir)) continue;
        std::vector<std::string> vers;
        for (const auto& e : fs::directory_iterator(api_dir)) {
            if (e.is_directory()) vers.push_back(e.path().filename().string());
        }
        if (!vers.empty()) {
            std::sort(vers.begin(), vers.end());
            return vers.back();
        }
    }
    return "";
}

static std::string discover_kotlin_plugin_jar(const std::string& artifact_name, const std::string& kotlin_ver) {
    if (kotlin_ver.empty()) return "";
    // 1. Reuse existing Gradle cache (read-only)
    for (const auto& gh : gradle_home_candidates()) {
        fs::path p = gh / "caches" / "modules-2" / "files-2.1" / "org.jetbrains.kotlin" / artifact_name / kotlin_ver;
        fs::path j = find_first_jar_in(p);
        if (!j.empty()) return j.string();
    }
    // 2. Reuse Spinel's clean Maven cache
    {
        fs::path s_jar = default_cache_root() / "caches" / "modules-2" / "org" / "jetbrains" / "kotlin"
                       / artifact_name / kotlin_ver / (artifact_name + "-" + kotlin_ver + ".jar");
        std::error_code ec;
        if (fs::is_regular_file(s_jar, ec)) return s_jar.string();
    }
    // 3. Reuse ~/.m2/repository
    {
#ifdef _WIN32
        std::string home = env_or_empty("USERPROFILE");
#else
        std::string home = env_or_empty("HOME");
#endif
        if (!home.empty()) {
            fs::path m2_jar = fs::path(home) / ".m2" / "repository" / "org" / "jetbrains" / "kotlin"
                            / artifact_name / kotlin_ver / (artifact_name + "-" + kotlin_ver + ".jar");
            std::error_code ec;
            if (fs::is_regular_file(m2_jar, ec)) return m2_jar.string();
        }
    }
    return "";
}

static std::vector<std::string> load_lockfile_if_fresh(const fs::path& lock_path, const std::string& key_hash) {
    std::ifstream ifs(lock_path);
    if (!ifs) return {};
    std::string header;
    if (!std::getline(ifs, header)) return {};
    if (!header.empty() && header.back() == '\r') header.pop_back();
    if (header != ("KEY=" + key_hash)) return {};
    std::vector<std::string> files;
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) files.push_back(line);
    }
    return files;
}

static void save_lockfile(const fs::path& lock_path, const std::string& key_hash, const std::vector<std::string>& files) {
    std::error_code ec;
    fs::create_directories(lock_path.parent_path(), ec);
    std::ofstream ofs(lock_path, std::ios::trunc);
    ofs << "KEY=" << key_hash << "\n";
    for (const auto& f : files) ofs << f << "\n";
}

int main(int argc, char** argv) {
    std::cout << std::unitbuf;
#ifdef _WIN32
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    auto t_total0 = std::chrono::steady_clock::now();
    HostProfile host = detect_host();

    int port = 19421;
    int idle_timeout_sec = 1800;
    bool shutdown_only = false;
    bool status_only = false;
    bool no_autostart = false;
    bool predex_deps = false;
    bool no_predex_deps = false;
    bool no_sign = false;
    bool include_deps = false;
    bool do_install = false;
    bool do_launch = false;
    bool auto_apk = false;
    bool compress_dex = false;
    bool force_repackage = false;
    bool use_aapt2 = false;
    bool use_ndk = false;
    bool clean_only = false;
    bool clean_all = false;
    bool extract_only = false;
    bool watch_mode = false;
    bool run_tests = false;
    bool run_check = false;
    bool run_r8 = false;
    bool run_package = false;
    bool strip_natives = false;
    bool no_zip = false;
    bool list_tasks = false;
    bool cli_log_stub_calls = false;
    bool doctor_only = false;
    bool verbose = false;
    bool offline = false;
    bool show_help = false;

    std::string out_str, variant = "debug", only_module, test_filter;
    std::string custom_task_name, r8_mode = "DEX", r8_out, jlink_modules, dist_zip;
    std::vector<std::string> pg_confs, check_prefixes;
    std::string dex_module, android_jar, compile_sdk, min_sdk = "26", jvm_target = "17", abi;
    std::string apk_res, build_tools, keystore, ks_pass = "pass:android", key_pass = "pass:android";
    std::string out_apk, extra_dex_dir, cache_dir_str, bta_dir, kotlin_version;
    std::string worker_xmx; // empty = auto-tuned from host RAM
    std::vector<std::string> so_dirs, assets_dirs, extra_gradle_props;

    int arg_start = 1;
    if (argc >= 2 && argv[1][0] != '-') {
        std::string sub = argv[1];
        arg_start = 2;
        if (sub == "status") { status_only = true; }
        else if (sub == "doctor") { doctor_only = true; }
        else if (sub == "stop" || sub == "shutdown") { shutdown_only = true; }
        else if (sub == "clean") { clean_only = true; }
        else if (sub == "extract") { extract_only = true; }
        else if (sub == "tasks") {
            list_tasks = true;
            if (argc >= 3 && argv[2][0] != '-') { only_module = argv[2]; arg_start = 3; }
        }
        else if (sub == "help") { show_help = true; }
        else if (sub == "build") {
            include_deps = true;
            if (argc >= 3 && argv[2][0] != '-') { only_module = argv[2]; arg_start = 3; }
        } else if (sub == "watch") {
            watch_mode = true;
            include_deps = true;
            if (argc >= 3 && argv[2][0] != '-') { only_module = argv[2]; arg_start = 3; }
        } else if (sub == "test") {
            run_tests = true;
            include_deps = true;
            if (argc >= 3 && argv[2][0] != '-') { only_module = argv[2]; arg_start = 3; }
        } else if (sub == "check") {
            run_check = true;
            include_deps = true;
            if (argc >= 3 && argv[2][0] != '-') { only_module = argv[2]; arg_start = 3; }
        } else if (sub == "r8") {
            run_r8 = true;
            include_deps = true;
            if (argc >= 3 && argv[2][0] != '-') { only_module = argv[2]; arg_start = 3; }
        } else if (sub == "package") {
            run_package = true;
            include_deps = true;
            if (argc >= 3 && argv[2][0] != '-') { only_module = argv[2]; arg_start = 3; }
        } else if (sub == "apk") {
            auto_apk = true;
            include_deps = true;
            std::string m = ":app";
            if (argc >= 3 && argv[2][0] != '-') { m = argv[2]; arg_start = 3; }
            only_module = m;
            dex_module = m;
        } else if (sub == "run") {
            do_install = true;
            do_launch = true;
            include_deps = true;
            std::string m = ":app";
            if (argc >= 3 && argv[2][0] != '-') { m = argv[2]; arg_start = 3; }
            only_module = m;
            // auto_apk / dex_module enabled below if module is Android (not a JVM mainClass desktop app)
        } else {
            // Treat unknown positional subcommand as a custom task name from spinel.tasks.json
            custom_task_name = sub;
        }
    }

    for (int i = arg_start; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return (i + 1 < argc) ? argv[++i] : ""; };
        if (a == "--help" || a == "-h") show_help = true;
        else if (a == "--port") port = std::stoi(next());
        else if (a == "--shutdown") shutdown_only = true;
        else if (a == "--status") status_only = true;
        else if (a == "--all") clean_all = true;
        else if (a == "--no-autostart") no_autostart = true;
        else if (a == "--no-autoextract") { /* deprecated: Gradle extraction removed */ }
        else if (a == "--log-stub-calls") cli_log_stub_calls = true;
        else if (a == "--verbose" || a == "-v") verbose = true;
        else if (a == "--offline") offline = true;
        else if (a == "--predex-deps") predex_deps = true;
        else if (a == "--no-predex-deps") no_predex_deps = true;
        else if (a == "--no-sign") no_sign = true;
        else if (a == "--compress-dex") compress_dex = true;
        else if (a == "--force") force_repackage = true;
        else if (a == "--aapt2") use_aapt2 = true;
        else if (a == "--ndk") use_ndk = true;
        else if (a == "--deps") include_deps = true;
        else if (a == "--install") do_install = true;
        else if (a == "--launch") do_launch = true;
        else if (a.rfind("-P", 0) == 0) {
            // Rejoin PowerShell-split `-Pfoo` + `.bar=baz` arguments automatically
            if (a.find('=') == std::string::npos && i + 1 < argc && argv[i + 1][0] == '.') {
                a += argv[++i];
            }
            extra_gradle_props.push_back(a);
        }
        else if (a == "--graph") { (void)next(); /* deprecated: native project loader only */ }
        else if (a == "--out") out_str = next();
        else if (a == "--variant") variant = next();
        else if (a == "--module") only_module = next();
        else if (a == "--filter") test_filter = next();
        else if (a == "--prefix") check_prefixes.push_back(next());
        else if (a == "--r8-mode") r8_mode = next();
        else if (a == "--r8-out") r8_out = next();
        else if (a == "--pg-conf") pg_confs.push_back(next());
        else if (a == "--strip-natives") strip_natives = true;
        else if (a == "--no-zip") no_zip = true;
        else if (a == "--jlink-modules") jlink_modules = next();
        else if (a == "--zip") dist_zip = next();
        else if (a == "--dex") dex_module = next();
        else if (a == "--apk") {
            std::string m = next();
            only_module = m;
            dex_module = m;
            auto_apk = true;
        }
        else if (a == "--android-jar") android_jar = next();
        else if (a == "--compile-sdk") compile_sdk = next();
        else if (a == "--min-sdk") min_sdk = next();
        else if (a == "--jvm-target") jvm_target = next();
        else if (a == "--abi") abi = next();
        else if (a == "--apk-res") apk_res = next();
        else if (a == "--build-tools") build_tools = next();
        else if (a == "--keystore") keystore = next();
        else if (a == "--ks-pass") ks_pass = next();
        else if (a == "--key-pass") key_pass = next();
        else if (a == "--out-apk") out_apk = next();
        else if (a == "--so-dir") so_dirs.push_back(next());
        else if (a == "--assets-dir") assets_dirs.push_back(next());
        else if (a == "--dex-dir") extra_dex_dir = next();
        else if (a == "--cache-dir") cache_dir_str = next();
        else if (a == "--bta-dir") bta_dir = next();
        else if (a == "--kotlin-version") kotlin_version = next();
        else if (a == "--worker-xmx") worker_xmx = next();
        else if (a == "--idle-timeout") idle_timeout_sec = std::stoi(next());
        else if (a == "--backend-threads") host.backend_threads = std::stoi(next());
    }

    if (show_help) {
        std::cout << "spinel - Fast, zero-setup Gradle-free local build tool for Android/Kotlin/KMP\n\n"
                  << "Subcommands (run inside any Gradle project directory — reads *.toml & build.gradle[.kts] directly):\n"
                  << "  spinel build [module]     Compile module (+ deps) without Gradle\n"
                  << "  spinel test [module]      Compile & run unit tests (JUnit 4/5)\n"
                  << "  spinel check [module]     Fast in-process bytecode linkage scan (--prefix android/)\n"
                  << "  spinel r8 [module]        In-process R8 shrinking (--r8-mode DEX|CLASSFILE --pg-conf ...)\n"
                  << "  spinel package [module]   Package desktop dist (lib/ + strip natives + jlink + launch + zip)\n"
                  << "  spinel watch [module]     Watch sources and incrementally recompile on save\n"
                  << "  spinel apk [:app]         Build signed debug APK (8-bucket DEX + auto-discovered inputs)\n"
                  << "  spinel run [:app|:desk]   Build & launch Android APK (adb) or JVM desktop app (mainClass)\n"
                  << "  spinel tasks [module]     List custom tasks (spinel.tasks.json)\n"
                  << "  spinel clean [--all]      Clean project build/spinel (--all also clears Spinel cache)\n"
                  << "  spinel doctor             Check JDK, Android SDK, Kotlin BTA, CMake/Ninja, caches, PATH\n"
                  << "  spinel status             Show persistent SpinelWorker status\n"
                  << "  spinel stop               Gracefully shut down SpinelWorker\n\n"
                  << "Options:\n"
                  << "  --out <dir>                   Optional explicit build output directory\n"
                  << "  --offline                     Use only local caches (GRADLE_USER_HOME / ~/.m2 / SPINEL_HOME)\n"
                  << "  --verbose / -v                Show internal worker protocol and host-tuning details\n"
                  << "  --compress-dex                Deflate classes*.dex (~35% smaller APK vs STORED)\n"
                  << "  --aapt2 / --ndk               Force incremental AAPT2 resource / NDK CMake compilation\n"
                  << "  --no-sign / --force           Skip signing / force repackaging even when up-to-date\n"
                  << "  --port <19421> --worker-xmx <size> --idle-timeout <1800> --backend-threads <1>\n";
#ifdef _WIN32
        WSACleanup();
#endif
        return 0;
    }

    if (doctor_only) {
        std::string sdk_dir = detect_android_sdk();
        if (build_tools.empty()) build_tools = detect_build_tools(sdk_dir);
        if (android_jar.empty()) android_jar = detect_android_jar(sdk_dir, compile_sdk);
        auto bta_jars = discover_bta_jars(bta_dir, kotlin_version);
        std::string d8_jar = discover_d8_jar(build_tools);
        int drc = spinel::run_doctor(default_cache_root(), sdk_dir, build_tools, android_jar, bta_jars, d8_jar);
#ifdef _WIN32
        WSACleanup();
#endif
        return drc;
    }

    if (status_only) {
        RpcResult r = worker_rpc(port, "PING", {}, true);
        if (r.code == 0) {
            std::cout << "[spinel] worker RUNNING on 127.0.0.1:" << port << " (" << r.header_line << ")\n";
        } else {
            std::cout << "[spinel] worker NOT running on 127.0.0.1:" << port << "\n";
        }
#ifdef _WIN32
        WSACleanup();
#endif
        return (r.code == 0) ? 0 : 1;
    }

    if (shutdown_only) {
        RpcResult r = worker_rpc(port, "SHUTDOWN", {}, true);
        std::cout << "[spinel] worker shutdown (rc=" << r.code << ")\n";
#ifdef _WIN32
        WSACleanup();
#endif
        return 0;
    }

    fs::path proj_root = spinel::find_project_root();

    // Custom tasks (`spinel tasks [module]` / `spinel <task|:mod:task>`):
    // Supports spinel.tasks.json and explicit `:module:task` delegation.
    if (list_tasks || !custom_task_name.empty()) {
        fs::path task_root = !proj_root.empty() ? proj_root : fs::current_path();
        auto reg = spinel::load_tasks_registry(task_root);

        if (list_tasks) {
            if (!reg.tasks.empty()) {
                std::cout << "[spinel] Local tasks in " << reg.source_file.string() << ":\n";
                for (const auto& [name, t] : reg.tasks) {
                    std::cout << "  " << name;
                    if (!t.description.empty()) std::cout << "  - " << t.description;
                    std::cout << "\n";
                }
                std::cout << "\n";
            } else {
                std::cout << "[spinel] No custom tasks found (add spinel.tasks.json or pass :module:task directly).\n";
            }
#ifdef _WIN32
            WSACleanup();
#endif
            return 0;
        }

        // First check local spinel.tasks.json
        if (reg.tasks.count(custom_task_name)) {
            fs::path task_out = !out_str.empty() ? fs::absolute(out_str) : (task_root / "build" / "spinel");
            std::set<std::string> done, visiting;
            int trc = spinel::run_custom_task(reg, custom_task_name, task_root, task_out, argv[0], done, visiting, force_repackage);
#ifdef _WIN32
            WSACleanup();
#endif
            return trc;
        }

        // Delegate explicit Gradle task paths (e.g. `:desktop:app:patchWorkJvm`)
        if (!proj_root.empty() && !custom_task_name.empty() && custom_task_name[0] == ':') {
#ifdef _WIN32
            fs::path gradlew = proj_root / "gradlew.bat";
#else
            fs::path gradlew = proj_root / "gradlew";
#endif
            if (!fs::is_regular_file(gradlew)) {
                std::cerr << "[spinel] ERROR: Gradle wrapper not found at " << gradlew.string() << "\n";
#ifdef _WIN32
                WSACleanup();
#endif
                return 2;
            }
            std::vector<std::string> gargs = {"--project-dir", proj_root.string(), "--no-daemon"};
            for (const auto& p : extra_gradle_props) gargs.push_back(p);
            gargs.push_back(custom_task_name);
            std::cout << "[spinel] Running Gradle task: " << gradlew.filename().string();
            for (const auto& a : gargs) std::cout << " " << a;
            std::cout << "\n";
            int grc = spinel::run_process(gradlew.string(), gargs, false);
#ifdef _WIN32
            WSACleanup();
#endif
            return grc;
        }

        fs::path task_out = !out_str.empty() ? fs::absolute(out_str) : (task_root / "build" / "spinel");
        std::set<std::string> done, visiting;
        int trc = spinel::run_custom_task(reg, custom_task_name, task_root, task_out, argv[0], done, visiting, force_repackage);
#ifdef _WIN32
        WSACleanup();
#endif
        return trc;
    }

    if (clean_only) {
        std::error_code ec;
        fs::path target_out = !out_str.empty() ? fs::absolute(out_str)
                            : (!proj_root.empty() ? (proj_root / "build" / "spinel") : fs::path());
        if (!target_out.empty() && fs::exists(target_out)) {
            fs::remove_all(target_out, ec);
            std::cout << "[spinel] Cleaned " << target_out.string() << "\n";
        }
        if (clean_all) {
            fs::path cache = cache_dir_str.empty() ? default_cache_root() : fs::absolute(cache_dir_str);
            if (fs::exists(cache)) {
                fs::remove_all(cache, ec);
                std::cout << "[spinel] Cleaned cache " << cache.string() << "\n";
            }
        }
#ifdef _WIN32
        WSACleanup();
#endif
        return 0;
    }

    if (extract_only) {
        std::cout << "[spinel] Note: Gradle extraction has been removed. Spinel now reads *.versions.toml and build.gradle[.kts] directly without Gradle.\n";
#ifdef _WIN32
        WSACleanup();
#endif
        return 0;
    }

    // Exact Gradle-aligned layout:
    // - Project build outputs & state: <project>/build/spinel/ (already gitignored in every Gradle repo; zero C: SSD writes!)
    // - Global immutable caches only:  $SPINEL_HOME (e.g. D:\.spinel)
    if (proj_root.empty()) {
        std::cerr << "[spinel] Not inside a Gradle/Kotlin project (no settings.gradle[.kts] or build.gradle[.kts] found). Run 'spinel help' for usage.\n";
#ifdef _WIN32
        WSACleanup();
#endif
        return 2;
    }
    fs::path proj_state_dir = proj_root / "build" / "spinel";
    if (out_str.empty()) {
        out_str = proj_state_dir.string();
    }

    auto resolved_extract_props = extra_gradle_props;

    // Auto-adaptive heap budget from both total RAM and live available RAM (never starves OS/IDE/emulator)
    if (worker_xmx.empty()) {
        uint64_t total_cap = host.total_ram_mb / 3;
        uint64_t avail_cap = (host.avail_ram_mb * 60) / 100;
        uint64_t budget_mb = std::min(total_cap, avail_cap);
        uint64_t min_floor = (host.total_ram_mb > 8192) ? 1536 : 1024;
        if (budget_mb < min_floor) budget_mb = min_floor;
        if (budget_mb > 4096) budget_mb = 4096;
        worker_xmx = std::to_string(budget_mb) + "m";
    }
    std::string sdk_dir = detect_android_sdk();
    if (build_tools.empty()) build_tools = detect_build_tools(sdk_dir);
    if (android_jar.empty()) android_jar = detect_android_jar(sdk_dir, compile_sdk);
    if (keystore.empty() && !no_sign) keystore = detect_debug_keystore();

    fs::path out_dir = fs::absolute(out_str);
    fs::create_directories(out_dir);
    fs::path dex_cache_dir = cache_dir_str.empty() ? default_cache_dir() : fs::absolute(cache_dir_str);

    int max_parallel = 1;
    if (host.total_ram_mb > 8192 && host.avail_ram_mb >= 2500) {
        int core_cap = std::max(1, static_cast<int>(host.cores) / 3);
        int ram_cap = (host.avail_ram_mb >= 6000) ? 3 : 2;
        max_parallel = std::min(core_cap, ram_cap);
    }

    if (verbose) {
        std::cout << "[spinel] host: " << host.cores << " cores, " << host.total_ram_mb
                  << " MB RAM (" << host.avail_ram_mb << " MB avail) -> -Xmx" << worker_xmx
                  << ", parallel=" << max_parallel << ", -Xbackend-threads=" << host.backend_threads << "\n"
                  << "[spinel] paths: home=" << default_cache_root().string()
                  << " out=" << out_dir.string()
                  << " source=native(" << proj_root.string() << ")\n";
    }

    std::map<std::string, Module> mods;
    std::map<std::string, std::string> dir_to_mod;
    std::map<std::string, std::vector<std::string>> deps_map;
    spinel::LoadedProject native_proj;

    {
        auto t_load0 = std::chrono::steady_clock::now();
        native_proj = spinel::load_gradle_project(proj_root, extra_gradle_props, variant);
        if (kotlin_version.empty() && !native_proj.kotlin_version.empty()) {
            kotlin_version = native_proj.kotlin_version;
        }
        if (kotlin_version.empty()) {
            kotlin_version = detect_latest_bta_version();
        }
        auto load_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t_load0).count();
        if (verbose || native_proj.modules.empty()) {
            std::cout << "[spinel] Loaded " << native_proj.modules.size() << " module(s) from "
                      << native_proj.catalogs.size() << " catalog(s) in " << load_ms << " ms (no Gradle)\n";
        }
        if (native_proj.modules.empty()) {
            std::cerr << "[spinel] ERROR: no modules found in " << proj_root.string() << "\n";
            return 2;
        }
        // Populate Module map from native_proj (dependencies resolved lazily via RESOLVE_DEPS for target modules!)
        for (const auto& [mp, lm] : native_proj.modules) {
            Module m;
            m.path = lm.path;
            m.dir = lm.dir.string();
            m.safe = spinel::safe_mod_name(m.path);
            m.application_id = lm.application_id;
            m.ns = lm.namespace_name;
            m.version_code = lm.version_code;
            m.version_name = lm.version_name;
            m.main_class = lm.main_class;
            m.run_jvm_args = lm.run_jvm_args;
            m.build_config_fields = lm.build_config_fields;
            m.manifest_file = lm.manifest_file;
            m.cmake_path = lm.cmake_path;
            m.res_dirs = lm.res_dirs;
            m.assets_dirs = lm.assets_dirs;
            m.aidl_dirs = lm.aidl_dirs;
            m.source_dirs = lm.source_dirs;
            m.deps = lm.project_deps;
            m.build_dir = (lm.dir / "build").string();
            m.stubs_output_jar = lm.stubs_output_jar;
            m.stubs_shim_modules = lm.stubs_shim_modules;
            // Wire configuration-filtered project deps (e.g. `project(":desktop:android-shims", configuration = "bridgeApiElements")`)
            for (const auto& [dep_p, cfg_name] : lm.project_dep_configs) {
                auto dmit = native_proj.modules.find(dep_p);
                if (dmit == native_proj.modules.end()) continue;
                auto cait = dmit->second.config_artifacts.find(cfg_name);
                if (cait == dmit->second.config_artifacts.end()) continue;
                FilteredJar fj;
                fj.orig_path = "__cfg__" + dep_p + ":" + cfg_name;
                fj.dep = dep_p;
                fj.includes = cait->second.includes;
                fj.excludes = cait->second.excludes;
                m.classpath.push_back(fj.orig_path);
                m.filtered_jars.push_back(std::move(fj));
            }

            // Enumerate live sources: honor explicit setSrcDirs (replace) vs srcDir (additive),
            // otherwise use standard Gradle/KMP conventions.
            if (!lm.explicit_source_roots.empty()) {
                if (lm.has_set_src_dirs) m.source_dirs.clear();
                std::set<std::string> seen_src;
                for (const auto& sr : lm.explicit_source_roots) {
                    std::error_code ec;
                    fs::path root_p(sr.dir);
                    if (!fs::is_directory(root_p, ec)) continue;
                    if (sr.excludes.empty() && std::find(m.source_dirs.begin(), m.source_dirs.end(), sr.dir) == m.source_dirs.end()) {
                        m.source_dirs.push_back(sr.dir);
                    }
                    for (const auto& e : fs::recursive_directory_iterator(root_p, ec)) {
                        if (ec || !e.is_regular_file(ec)) continue;
                        std::string p = e.path().string();
                        if (!spinel::ends_with_ci(p, ".kt") && !spinel::ends_with_ci(p, ".java")) continue;
                        if (!sr.excludes.empty()) {
                            std::string rel = fs::relative(e.path(), root_p, ec).generic_string();
                            bool excluded = false;
                            for (const auto& pat : sr.excludes) {
                                if (matches_ant_glob(rel, pat)) { excluded = true; break; }
                            }
                            if (excluded) continue;
                        }
                        if (seen_src.insert(spinel::normalize_path_cmp(p)).second) {
                            m.sources.push_back(p);
                            if (spinel::ends_with_ci(p, ".java")) m.java_sources.push_back(p);
                            if (sr.is_common) m.common_sources.push_back(p);
                        }
                    }
                }
                // When only additive `srcDir(...)` was used (no `setSrcDirs`), keep default target roots (e.g. src/jvmMain/java)
                if (!lm.has_set_src_dirs) {
                    for (const auto& sd : lm.source_dirs) {
                        std::error_code ec;
                        if (!fs::is_directory(sd, ec)) continue;
                        for (const auto& e : fs::recursive_directory_iterator(sd, ec)) {
                            if (ec || !e.is_regular_file(ec)) continue;
                            std::string p = e.path().string();
                            if (!spinel::ends_with_ci(p, ".kt") && !spinel::ends_with_ci(p, ".java")) continue;
                            if (seen_src.insert(spinel::normalize_path_cmp(p)).second) {
                                m.sources.push_back(p);
                                if (spinel::ends_with_ci(p, ".java")) m.java_sources.push_back(p);
                            }
                        }
                    }
                }
            } else {
                for (const auto& sd : lm.source_dirs) {
                    std::error_code ec;
                    if (!fs::is_directory(sd, ec)) continue;
                    for (const auto& e : fs::recursive_directory_iterator(sd, ec)) {
                        if (ec || !e.is_regular_file(ec)) continue;
                        std::string p = e.path().string();
                        if (spinel::ends_with_ci(p, ".kt") || spinel::ends_with_ci(p, ".java")) {
                            m.sources.push_back(p);
                            if (spinel::ends_with_ci(p, ".java")) m.java_sources.push_back(p);
                        }
                    }
                }
                for (const auto& csd : lm.common_source_dirs) {
                    std::error_code ec;
                    if (!fs::is_directory(csd, ec)) continue;
                    for (const auto& e : fs::recursive_directory_iterator(csd, ec)) {
                        if (ec || !e.is_regular_file(ec)) continue;
                        std::string p = e.path().string();
                        if (spinel::ends_with_ci(p, ".kt") || spinel::ends_with_ci(p, ".java")) {
                            m.common_sources.push_back(p);
                        }
                    }
                }
            }
            for (const auto& tsd : lm.test_source_dirs) {
                std::error_code ec;
                if (!fs::is_directory(tsd, ec)) continue;
                for (const auto& e : fs::recursive_directory_iterator(tsd, ec)) {
                    if (ec || !e.is_regular_file(ec)) continue;
                    std::string p = e.path().string();
                    if (spinel::ends_with_ci(p, ".kt") || spinel::ends_with_ci(p, ".java")) {
                        m.test_sources.push_back(p);
                    }
                }
            }

            // Also generically pick up any already-generated .kt/.java sources under build/generated/
            // strictly scoped to the active buildType + productFlavor (prevents debug/release & cross-flavor redeclarations).
            {
                fs::path gen_root = lm.dir / "build" / "generated";
                std::error_code ec;
                if (fs::is_directory(gen_root, ec)) {
                    for (auto it = fs::recursive_directory_iterator(gen_root, ec);
                         !ec && it != fs::recursive_directory_iterator();
                         it.increment(ec)) {
                        if (it->is_directory(ec)) {
                            std::string fn = it->path().filename().string();
                            if (fn == "res" || fn == "assets" || fn == "resources" ||
                                (lm.view_binding_enabled && fn == "data_binding_base_class_source_out") ||
                                (!lm.sqldelight_dbs.empty() && fn == "sqldelight") ||
                                !spinel::is_generated_dir_for_active_variant(fn, variant, lm.active_flavor, lm.product_flavors)) {
                                it.disable_recursion_pending();
                            }
                            continue;
                        }
                        if (!it->is_regular_file(ec)) continue;
                        std::string p = it->path().string();
                        if (spinel::ends_with_ci(p, ".kt") || spinel::ends_with_ci(p, ".java")) {
                            m.sources.push_back(p);
                            if (spinel::ends_with_ci(p, ".java")) m.java_sources.push_back(p);
                            if (p.find("commonMain") != std::string::npos) m.common_sources.push_back(p);
                        }
                    }
                }
            }

            // Synthesize Kotlin compiler args (compiler plugin JARs are resolved dynamically against the active worker Kotlin version)
            std::string jt = !lm.jvm_target.empty() ? lm.jvm_target : jvm_target;
            m.args.push_back("-jvm-target");
            m.args.push_back(jt);
            m.args.push_back("-module-name");
            m.args.push_back(m.safe);
            for (const auto& fa : lm.free_compiler_args) m.args.push_back(fa);
            if (lm.is_kmp()) {
                m.args.push_back("-Xmulti-platform");
                bool is_android_kmp = !lm.namespace_name.empty() || lm.is_android_lib() || lm.is_android_app();
                std::string pfrag = is_android_kmp ? "androidMain"
                                  : (!lm.kmp_jvm_target_name.empty() ? (lm.kmp_jvm_target_name + "Main") : "jvmMain");
                m.args.push_back("-Xfragments=" + pfrag + ",commonMain");
                m.args.push_back("-Xfragment-refines=" + pfrag + ":commonMain");
            }
            if ((lm.is_android_app() || lm.is_android_lib() || !lm.namespace_name.empty()) &&
                !android_jar.empty() && fs::is_regular_file(android_jar)) {
                m.classpath.push_back(android_jar);
            }

            std::sort(m.sources.begin(), m.sources.end());
            std::sort(m.java_sources.begin(), m.java_sources.end());
            mods[m.path] = m;
            dir_to_mod[m.dir] = m.path;
            deps_map[m.path] = m.deps;
        }
    }

    auto topo = spinel::topo_sort(deps_map);
    if (topo.has_cycle) {
        std::cerr << "[spinel] ERROR: circular dependency detected among modules:";
        for (const auto& n : topo.cyclic_nodes) std::cerr << " " << n;
        std::cerr << "\n";
        return 1;
    }

    std::set<std::string> target_mods;
    if (!only_module.empty()) {
        if (!mods.count(only_module)) {
            std::cerr << "[spinel] ERROR: module '" << only_module << "' not found in project " << proj_root.string() << "\n";
            return 2;
        }
        if (include_deps) {
            collect_transitive_deps(only_module, mods, target_mods);
        } else {
            target_mods.insert(only_module);
        }
    }

    // For `spinel run <mod>`, decide dynamically whether it's a JVM desktop app or Android APK
    bool run_jvm_desktop = false;
    if (do_launch && !only_module.empty() && mods.count(only_module)) {
        const Module& rm = mods.at(only_module);
        if (!rm.main_class.empty() && rm.application_id.empty()) {
            run_jvm_desktop = true;
            do_install = false;
        } else {
            auto_apk = true;
            dex_module = only_module;
        }
    }

    std::atomic<int> compiled_cnt{0}, skipped_cnt{0};
    std::mutex worker_mu, cp_mu, aar_mu, io_mu;
    bool worker_checked = false;
    std::string worker_kotlin_version;
    auto require_worker = [&]() -> bool {
        std::lock_guard<std::mutex> lk(worker_mu);
        if (worker_checked) return true;
        worker_checked = ensure_worker_running(port, !no_autostart, worker_xmx, idle_timeout_sec, bta_dir, kotlin_version, build_tools, verbose, &worker_kotlin_version);
        return worker_checked;
    };

    std::map<std::string, std::vector<std::string>> mod_final_cp;
    std::map<std::string, spinel::TypedClasspath> mod_typed_cp;
    std::map<std::string, std::vector<std::string>> mod_sibling_deps;

    // Group active modules into topological DAG waves so independent modules compile in parallel.
    std::map<std::string, int> mod_wave;
    int max_wave = -1;
    for (const auto& mp : topo.order) {
        if (!target_mods.empty() && !target_mods.count(mp)) continue;
        const Module& m = mods.at(mp);
        bool has_codegen_srcs = false;
        if (native_proj.modules.count(mp)) {
            const auto& clm = native_proj.modules.at(mp);
            if (!clm.moko_res_pkg.empty() || !clm.sqldelight_dbs.empty()) has_codegen_srcs = true;
            for (const auto& mt : clm.managed_tasks) {
                if (mt.pre_compile) { has_codegen_srcs = true; break; }
            }
        }
        if (m.sources.empty() && m.java_sources.empty() && m.sqldelight_tasks.empty() && !has_codegen_srcs) continue;
        int w = 0;
        for (const auto& d : m.deps) {
            auto wit = mod_wave.find(d);
            if (wit != mod_wave.end()) w = std::max(w, wit->second + 1);
        }
        mod_wave[mp] = w;
        if (w > max_wave) max_wave = w;
    }
    std::vector<std::vector<std::string>> waves(max_wave >= 0 ? static_cast<size_t>(max_wave + 1) : 0);
    for (const auto& mp : topo.order) {
        auto wit = mod_wave.find(mp);
        if (wit != mod_wave.end()) waves[wit->second].push_back(mp);
    }

    auto compile_one = [&](const std::string& mp, int wave_concurrency) -> int {
        const Module& m = mods.at(mp);

        fs::path mod_out = out_dir / m.safe;
        fs::path classes_dir = mod_out / "classes";
        fs::path ic_dir = mod_out / "ic";
        fs::path manifest_path = mod_out / "files.manifest";
        fs::create_directories(mod_out);

        // Build lookup for any filtered subproject JARs (e.g., custom Jar tasks with include/exclude rules)
        std::map<std::string, const FilteredJar*> filtered_by_orig;
        for (const auto& fj : m.filtered_jars) {
            filtered_by_orig[spinel::normalize_path_cmp(fj.orig_path)] = &fj;
        }

        // Determine if compile-time Android SDK stub grafting applies to this module
        std::string mod_stubs_android_jar;
        std::set<std::string> mod_stubs_shims;
        if (!m.stubs_output_jar.empty()) {
            mod_stubs_android_jar = !m.stubs_android_jar.empty() ? m.stubs_android_jar : android_jar;
            mod_stubs_shims.insert(m.stubs_shim_modules.begin(), m.stubs_shim_modules.end());
        } else {
            // Check if a target consumer in this build configures androidStubs with one of our filtered shim deps
            for (const auto& t_mp : target_mods) {
                auto tit = mods.find(t_mp);
                if (tit == mods.end() || tit->second.stubs_output_jar.empty()) continue;
                for (const auto& sm : tit->second.stubs_shim_modules) {
                    if (std::find(m.deps.begin(), m.deps.end(), sm) != m.deps.end()) {
                        mod_stubs_android_jar = !tit->second.stubs_android_jar.empty() ? tit->second.stubs_android_jar : android_jar;
                        mod_stubs_shims.insert(sm);
                    }
                }
            }
        }
        bool has_compile_android_stubs = !mod_stubs_android_jar.empty() && fs::is_regular_file(mod_stubs_android_jar);
        fs::path android_only_jar;
        if (has_compile_android_stubs) {
            fs::path api_cache = default_cache_root() / "android-api-cache";
            std::string akey = spinel::hash_str_hex(mod_stubs_android_jar + "|" + file_stat_sig(mod_stubs_android_jar));
            android_only_jar = api_cache / ("android-only-" + akey + ".jar");
        }

        spinel::TypedClasspath typed_cp;
        std::set<std::string> sibling_compiled;
        std::set<std::string> filtered_deps;
        for (const auto& entry : m.classpath) {
            std::string mapped = entry;
            spinel::CpKind kind = (!android_jar.empty() && spinel::normalize_path_cmp(entry) == spinel::normalize_path_cmp(android_jar))
                                ? spinel::CpKind::BootSdk
                                : spinel::CpKind::ExternalLib;
            std::string owner = mp;
            std::string norm_entry = spinel::normalize_path_cmp(entry);
            auto fit = filtered_by_orig.find(norm_entry);
            if (fit != filtered_by_orig.end() && mods.count(fit->second->dep)) {
                const FilteredJar* fj = fit->second;
                const Module& dm = mods.at(fj->dep);
                fs::path dep_classes = out_dir / dm.safe / "classes";
                fs::path dep_manifest = out_dir / dm.safe / "files.manifest";
                std::error_code dep_ec;
                filtered_deps.insert(fj->dep);
                if (!dm.sources.empty() && fs::is_regular_file(dep_manifest, dep_ec) &&
                    fs::is_directory(dep_classes, dep_ec) && !fs::is_empty(dep_classes, dep_ec)) {
                    std::string fhash = spinel::hash_str_hex(spinel::hash_vec_hex(fj->includes) + "|" + spinel::hash_vec_hex(fj->excludes));
                    fs::path filt_dir = out_dir / dm.safe / ("filtered-" + fhash);
                    std::string fsig;
                    {
                        std::lock_guard<std::mutex> lk(aar_mu);
                        fsig = sync_filtered_classes(dep_classes, dep_manifest, filt_dir, fj->includes, fj->excludes);
                    }
                    mapped = filt_dir.string();
                    kind = spinel::CpKind::ProjectClasses;
                    owner = fj->dep;
                    if (has_compile_android_stubs && mod_stubs_shims.count(fj->dep)) {
                        fs::path graft_dir = out_dir / dm.safe / ("grafted-" + fhash);
                        fs::path gsig_file = graft_dir / ".graft.sig";
                        std::string gsig = "v2|" + fsig + "|" + file_stat_sig(mod_stubs_android_jar);
                        bool need_graft = !fs::is_regular_file(android_only_jar, dep_ec);
                        if (!need_graft && fs::is_regular_file(gsig_file, dep_ec)) {
                            std::ifstream gf(gsig_file);
                            std::string prev;
                            if (!std::getline(gf, prev) || prev != gsig) need_graft = true;
                        } else {
                            need_graft = true;
                        }
                        if (need_graft) {
                            std::lock_guard<std::mutex> lk(aar_mu);
                            bool still_need = !fs::is_regular_file(android_only_jar, dep_ec);
                            if (!still_need && fs::is_regular_file(gsig_file, dep_ec)) {
                                std::ifstream gf(gsig_file);
                                std::string prev;
                                if (!std::getline(gf, prev) || prev != gsig) still_need = true;
                            } else {
                                still_need = true;
                            }
                            if (still_need && require_worker()) {
                                RpcResult gr = worker_rpc(port, "GRAFT_COMPILE_SHIMS", {
                                    "ANDROID_JAR=" + mod_stubs_android_jar,
                                    "SHIM_DIR=" + filt_dir.string(),
                                    "OUT_DIR=" + graft_dir.string(),
                                    "ANDROID_ONLY_JAR=" + android_only_jar.string()
                                }, true);
                                if (gr.code == 0) {
                                    fs::create_directories(graft_dir, dep_ec);
                                    std::ofstream gf(gsig_file, std::ios::trunc);
                                    gf << gsig << "\n";
                                }
                            }
                        }
                        if (fs::is_directory(graft_dir, dep_ec) && !fs::is_empty(graft_dir, dep_ec)) {
                            mapped = graft_dir.string();
                            kind = spinel::CpKind::AndroidStubs;
                            typed_cp.prepend(mapped, kind, owner, true);
                        }
                    }
                    sibling_compiled.insert(fj->dep);
                }
            } else {
                std::string d_path = find_longest_mod_for_path(entry, m.path, dir_to_mod);
                if (!d_path.empty()) {
                    const Module& dm = mods.at(d_path);
                    fs::path dep_classes = out_dir / dm.safe / "classes";
                    fs::path dep_manifest = out_dir / dm.safe / "files.manifest";
                    std::error_code dep_ec;
                    bool is_std_build_jar = spinel::ends_with_ci(entry, ".jar") &&
                                            !dm.build_dir.empty() &&
                                            spinel::path_starts_with_dir(entry, (fs::path(dm.build_dir) / "libs").string());
                    if (!dm.sources.empty() && fs::is_regular_file(dep_manifest, dep_ec) &&
                        fs::is_directory(dep_classes, dep_ec) && !fs::is_empty(dep_classes, dep_ec) &&
                        (entry.find("compile_library_classes_jar") != std::string::npos ||
                         entry.find("kotlin-classes") != std::string::npos ||
                         entry.find("classes") != std::string::npos ||
                         is_std_build_jar)) {
                        mapped = dep_classes.string();
                        kind = spinel::CpKind::ProjectClasses;
                        owner = d_path;
                        sibling_compiled.insert(d_path);
                    }
                }
            }
            if (spinel::ends_with_ci(mapped, ".aar") && fs::is_regular_file(mapped)) {
                fs::path aar_cache = default_cache_root() / "aar-cache";
                std::string akey = spinel::hash_str_hex(mapped + "|" + file_stat_sig(mapped));
                fs::path unpacked = aar_cache / (akey + ".jar");
                {
                    std::lock_guard<std::mutex> lk(aar_mu);
                    fs::create_directories(aar_cache);
                    if (!fs::is_regular_file(unpacked) && require_worker()) {
                        worker_rpc(port, "UNPACK_AAR", {"AAR=" + mapped, "OUT=" + unpacked.string()}, true);
                    }
                }
                if (fs::is_regular_file(unpacked)) {
                    mapped = unpacked.string();
                    kind = spinel::CpKind::ExternalAar;
                }
            }
            typed_cp.add(mapped, kind, owner, true);
        }
        // Append spinel-compiled outputs for any declared module deps (+ transitive api project deps!)
        std::vector<std::string> compile_proj_deps = m.deps;
        if (native_proj.modules.count(mp)) {
            std::set<std::string> vis_api = {mp};
            std::vector<std::string> stack = m.deps;
            while (!stack.empty()) {
                std::string dp = stack.back();
                stack.pop_back();
                if (!vis_api.insert(dp).second) continue;
                auto pit = native_proj.modules.find(dp);
                if (pit == native_proj.modules.end()) continue;
                for (const auto& ap : pit->second.api_project_deps) {
                    if (std::find(compile_proj_deps.begin(), compile_proj_deps.end(), ap) == compile_proj_deps.end()) {
                        compile_proj_deps.push_back(ap);
                    }
                    stack.push_back(ap);
                }
            }
        }
        for (const auto& d_path : compile_proj_deps) {
            if (filtered_deps.count(d_path)) continue;
            auto dit = mods.find(d_path);
            if (dit == mods.end()) continue;
            fs::path dep_jar = out_dir / dit->second.safe / "classes.jar";
            fs::path dep_classes = out_dir / dit->second.safe / "classes";
            fs::path dep_manifest = out_dir / dit->second.safe / "files.manifest";
            std::error_code dep_ec;
            // Prefer sequential STORED classes.jar over thousands of loose .class files (much faster on HDDs!)
            if (fs::is_regular_file(dep_manifest, dep_ec) && fs::is_regular_file(dep_jar, dep_ec)) {
                typed_cp.add(dep_jar.string(), spinel::CpKind::ProjectClasses, d_path);
                sibling_compiled.insert(d_path);
            } else if (fs::is_regular_file(dep_manifest, dep_ec) &&
                fs::is_directory(dep_classes, dep_ec) && !fs::is_empty(dep_classes, dep_ec)) {
                typed_cp.add(dep_classes.string(), spinel::CpKind::ProjectClasses, d_path);
                sibling_compiled.insert(d_path);
            }
        }
        // Append cached android-only API jar at the very end for androidStubs modules
        if (has_compile_android_stubs) {
            std::error_code dep_ec;
            if (!fs::is_regular_file(android_only_jar, dep_ec)) {
                std::lock_guard<std::mutex> lk(aar_mu);
                if (!fs::is_regular_file(android_only_jar, dep_ec) && require_worker()) {
                    worker_rpc(port, "GRAFT_COMPILE_SHIMS", {
                        "ANDROID_JAR=" + mod_stubs_android_jar,
                        "ANDROID_ONLY_JAR=" + android_only_jar.string()
                    }, true);
                }
            }
            if (fs::is_regular_file(android_only_jar, dep_ec)) {
                typed_cp.add(android_only_jar.string(), spinel::CpKind::AndroidStubs, mp);
            }
        }
        std::vector<std::string> final_cp = typed_cp.to_paths();
        {
            std::lock_guard<std::mutex> lk(cp_mu);
            mod_final_cp[mp] = final_cp;
            mod_typed_cp[mp] = typed_cp;
            mod_sibling_deps[mp] = std::vector<std::string>(sibling_compiled.begin(), sibling_compiled.end());
        }

        // Live-scan active variant source roots & drop any deleted/renamed cached files
        std::vector<std::string> live_srcs = discover_live_sources(m.dir, m.source_dirs, m.sources);

        // Run Gradle-free in-process MOKO Resources codegen if configured and generated MR.kt is missing
        if (native_proj.modules.count(mp)) {
            const auto& lm = native_proj.modules.at(mp);
            if (!lm.moko_res_pkg.empty()) {
                fs::path moko_in = !lm.moko_res_dir.empty() ? fs::path(lm.moko_res_dir)
                                                            : (lm.dir / "src" / "commonMain" / "moko-resources");
                fs::path gen_root = lm.dir / "build" / "generated" / "moko-resources";
                bool has_gen_kt = false;
                std::error_code ec;
                if (fs::is_directory(gen_root, ec)) {
                    for (const auto& e : fs::recursive_directory_iterator(gen_root, ec)) {
                        if (!ec && e.is_regular_file(ec) && e.path().extension() == ".kt") { has_gen_kt = true; break; }
                    }
                }
                if (!has_gen_kt && fs::is_directory(moko_in, ec) && require_worker()) {
                    bool is_android_m = !lm.namespace_name.empty() || lm.is_android_lib() || lm.is_android_app();
                    std::string t_frag = is_android_m ? "androidMain"
                                       : (!lm.kmp_jvm_target_name.empty() ? (lm.kmp_jvm_target_name + "Main") : "jvmMain");
                    fs::path out_common = gen_root / "commonMain" / "src";
                    fs::path out_target = gen_root / t_frag / "src";
                    fs::path out_res = gen_root / t_frag / "res";
                    std::vector<std::string> creq = {
                        "ENGINE=MOKO_RES",
                        "PKG=" + lm.moko_res_pkg,
                        "CLASS=" + (lm.moko_res_class.empty() ? "MR" : lm.moko_res_class),
                        std::string("TARGET=") + (is_android_m ? "android" : "jvm"),
                        "IN_DIR=" + moko_in.string(),
                        "OUT_COMMON=" + out_common.string(),
                        "OUT_TARGET=" + out_target.string(),
                        "OUT_RES=" + out_res.string()
                    };
                    RpcResult cr = worker_rpc(port, "CODEGEN", creq, !verbose);
                    if (cr.code == 0) {
                        for (const auto& d : {out_common, out_target}) {
                            if (!fs::is_directory(d, ec)) continue;
                            for (const auto& e : fs::recursive_directory_iterator(d, ec)) {
                                if (!ec && e.is_regular_file(ec) && e.path().extension() == ".kt") {
                                    live_srcs.push_back(e.path().string());
                                }
                            }
                        }
                        if (verbose) {
                            std::lock_guard<std::mutex> lk(io_mu);
                            std::cout << "  [codegen] " << mp << " " << cr.header_line << "\n";
                        }
                    }
                }
            }
            // Run any pre-compile managed DefaultTask @TaskAction declarations (wired via compileKotlin* dependsOn)
            for (const auto& mt : lm.managed_tasks) {
                if (!mt.pre_compile || mt.class_name.empty()) continue;
                std::error_code ec;
                bool has_out = false;
                if (!mt.output_path.empty()) {
                    if (mt.output_is_dir && fs::is_directory(mt.output_path, ec)) {
                        for (const auto& e : fs::recursive_directory_iterator(mt.output_path, ec)) {
                            if (!ec && e.is_regular_file(ec) &&
                                (spinel::ends_with_ci(e.path().string(), ".kt") || spinel::ends_with_ci(e.path().string(), ".java"))) {
                                has_out = true;
                                break;
                            }
                        }
                    } else if (!mt.output_is_dir && fs::is_regular_file(mt.output_path, ec)) {
                        has_out = true;
                    }
                }
                if (!has_out && !native_proj.build_logic_java_dirs.empty() && require_worker()) {
                    std::vector<std::string> mreq = {
                        "SPINEL_HOME=" + default_cache_root().string(),
                        "CLASS=" + mt.class_name
                    };
                    if (offline) mreq.push_back("OFFLINE=1");
                    for (const auto& r : native_proj.repos) if (!r.url.empty()) mreq.push_back("REPO=" + r.url);
                    for (const auto& sd : native_proj.build_logic_java_dirs) mreq.push_back("SRC_DIR=" + sd);
                    for (const auto& bd : native_proj.build_logic_deps) mreq.push_back("DEP=" + bd);
                    for (const auto& [pk, pv] : mt.props) mreq.push_back("PROP=" + pk + "=" + pv);
                    RpcResult mr = worker_rpc(port, "RUN_MANAGED_TASK", mreq, !verbose);
                    if (verbose) {
                        std::lock_guard<std::mutex> lk(io_mu);
                        std::cout << "  [managed-task] " << mp << " " << mt.var_name << " -> " << mr.header_line << "\n";
                    }
                }
                if (mt.output_is_dir && !mt.output_path.empty() && fs::is_directory(mt.output_path, ec)) {
                    for (const auto& e : fs::recursive_directory_iterator(mt.output_path, ec)) {
                        if (!ec && e.is_regular_file(ec) &&
                            (spinel::ends_with_ci(e.path().string(), ".kt") || spinel::ends_with_ci(e.path().string(), ".java"))) {
                            live_srcs.push_back(e.path().string());
                        }
                    }
                }
            }
        }

        // Built-in BuildConfig.java & AIDL fallback when Gradle generated sources don't exist yet (clean clones!)
        std::vector<std::string> eff_java_sources;
        {
            std::error_code ec;
            for (const auto& j : m.java_sources) {
                if (fs::is_regular_file(j, ec)) eff_java_sources.push_back(j);
            }
            for (const auto& s : live_srcs) {
                if (spinel::ends_with_ci(s, ".java") && fs::is_regular_file(s, ec)) eff_java_sources.push_back(s);
            }
            std::sort(eff_java_sources.begin(), eff_java_sources.end());
            eff_java_sources.erase(std::unique(eff_java_sources.begin(), eff_java_sources.end()), eff_java_sources.end());
        }
        bool has_build_config = false;
        for (const auto& j : eff_java_sources) {
            if (fs::path(j).filename() == "BuildConfig.java") { has_build_config = true; break; }
        }
        if (!has_build_config && !m.ns.empty() && (!m.application_id.empty() || !m.build_config_fields.empty() ||
            (native_proj.modules.count(mp) && native_proj.modules.at(mp).build_config_enabled))) {
            std::string active_flv = native_proj.modules.count(mp) ? native_proj.modules.at(mp).active_flavor : "";
            std::string bc = spinel::generate_build_config(m.ns, m.application_id, variant, m.version_code, m.version_name, m.build_config_fields, mod_out, active_flv);
            if (!bc.empty()) eff_java_sources.push_back(bc);
        }
        // Gradle-free in-process ViewBinding codegen (cached by layout XML stat digest -> 0 ms when layouts unchanged)
        if (native_proj.modules.count(mp)) {
            const auto& lm = native_proj.modules.at(mp);
            std::error_code ec;
            if (lm.view_binding_enabled && !lm.namespace_name.empty()) {
                fs::path main_res = lm.dir / "src" / "main" / "res";
                fs::path vb_out = mod_out / "gen-viewbinding";
                fs::path vb_sig_file = vb_out / ".vb.sig";
                if (fs::is_directory(main_res, ec)) {
                    std::string vb_sig = spinel::compute_codegen_inputs_sig(
                        {main_res}, {}, {"vb-v2", lm.namespace_name}, "layout");
                    std::vector<std::string> cached_vb;
                    if (spinel::is_codegen_cache_fresh(vb_sig_file, vb_sig, vb_out, cached_vb)) {
                        eff_java_sources.insert(eff_java_sources.end(), cached_vb.begin(), cached_vb.end());
                    } else if (require_worker()) {
                        RpcResult vbr = worker_rpc(port, "CODEGEN", {
                            "ENGINE=VIEW_BINDING",
                            "PKG=" + lm.namespace_name,
                            "IN_DIR=" + main_res.string(),
                            "OUT_COMMON=" + vb_out.string()
                        }, !verbose);
                        if (vbr.code == 0 && fs::is_directory(vb_out, ec)) {
                            spinel::save_codegen_sig(vb_sig_file, vb_sig);
                            for (const auto& e : fs::recursive_directory_iterator(vb_out, ec)) {
                                if (!ec && e.is_regular_file(ec) && e.path().extension() == ".java") {
                                    eff_java_sources.push_back(e.path().string());
                                }
                            }
                            if (verbose) {
                                std::lock_guard<std::mutex> lk(io_mu);
                                std::cout << "  [codegen] " << mp << " " << vbr.header_line << "\n";
                            }
                        }
                    }
                }
            }
        }
        if (!m.aidl_dirs.empty()) {
            bool has_gradle_aidl = fs::is_directory(m.build_dir + "/generated/aidl_source_output_dir/" + variant + "/out");
            if (!has_gradle_aidl) {
                auto aidl_gen = spinel::run_incremental_aidl(build_tools, android_jar, m.aidl_dirs, mod_out);
                eff_java_sources.insert(eff_java_sources.end(), aidl_gen.begin(), aidl_gen.end());
            }
        }

        // Run Gradle-free SQLDelight codegen into Spinel's isolated mod_out/gen-sqldelight (never pollutes Gradle's build/generated)
        std::vector<std::string> sqld_kt;
        bool spinel_owns_sqldelight = false;
        if (native_proj.modules.count(mp)) {
            const auto& lm = native_proj.modules.at(mp);
            if (!lm.sqldelight_dbs.empty()) {
                std::error_code ec;
                std::string sq_ver = "2.2.1";
                for (const auto& [_cn, cat] : native_proj.catalogs) {
                    if (auto vit = cat.versions.find("sqldelight"); vit != cat.versions.end() && !vit->second.empty()) {
                        sq_ver = vit->second;
                        break;
                    }
                }
                bool all_ok = true;
                std::vector<std::string> gen_sq_kt;
                for (const auto& db : lm.sqldelight_dbs) {
                    std::vector<fs::path> sq_dirs;
                    for (const auto& sd : db.src_dirs) if (fs::is_directory(sd, ec)) sq_dirs.push_back(sd);
                    if (sq_dirs.empty()) continue;
                    fs::path db_out = mod_out / "gen-sqldelight" / db.name;
                    fs::path sq_sig_file = db_out / ".sqldelight.sig";
                    std::string sq_sig = spinel::compute_codegen_inputs_sig(sq_dirs, {}, {"sqld-v2", sq_ver, db.name, db.package_name, db.dialect_coord});
                    bool cache_hit = false;
                    if (fs::is_regular_file(sq_sig_file, ec) && fs::is_directory(db_out, ec)) {
                        std::ifstream sifs(sq_sig_file);
                        std::string prev_s;
                        if (std::getline(sifs, prev_s) && prev_s == sq_sig) {
                            for (const auto& e : fs::recursive_directory_iterator(db_out, ec)) {
                                if (!ec && e.is_regular_file(ec) && e.path().extension() == ".kt") {
                                    gen_sq_kt.push_back(e.path().string());
                                    cache_hit = true;
                                }
                            }
                        }
                    }
                    if (!cache_hit && require_worker()) {
                        fs::remove_all(db_out, ec);
                        fs::create_directories(db_out, ec);
                        std::vector<std::string> sreq = {
                            "ENGINE=SQLDELIGHT",
                            "SPINEL_HOME=" + default_cache_root().string(),
                            "VERSION=" + sq_ver,
                            "CLASS=" + db.name,
                            "PKG=" + db.package_name,
                            "OUT_COMMON=" + db_out.string(),
                            "ARG=ROOT_DIR=" + lm.dir.string()
                        };
                        if (!db.dialect_coord.empty()) sreq.push_back("ARG=DIALECT=" + db.dialect_coord);
                        if (offline) sreq.push_back("ARG=OFFLINE=1");
                        for (const auto& r : native_proj.repos) if (!r.url.empty()) sreq.push_back("REPO=" + r.url);
                        for (const auto& sd : sq_dirs) sreq.push_back("ARG=SRC_DIR=" + sd.string());
                        RpcResult sr = worker_rpc(port, "CODEGEN", sreq, !verbose);
                        if (sr.code == 0 && fs::is_directory(db_out, ec)) {
                            spinel::save_codegen_sig(sq_sig_file, sq_sig);
                            for (const auto& e : fs::recursive_directory_iterator(db_out, ec)) {
                                if (!ec && e.is_regular_file(ec) && e.path().extension() == ".kt") {
                                    gen_sq_kt.push_back(e.path().string());
                                }
                            }
                            if (verbose) {
                                std::lock_guard<std::mutex> lk(io_mu);
                                std::cout << "  [codegen] " << mp << " SQLDELIGHT(" << db.name << ") " << sr.header_line << "\n";
                            }
                        } else {
                            all_ok = false;
                        }
                    }
                }
                if (all_ok && !gen_sq_kt.empty()) {
                    sqld_kt = std::move(gen_sq_kt);
                    spinel_owns_sqldelight = true;
                }
            }
        }
        if (!spinel_owns_sqldelight) {
            sqld_kt = find_sqldelight_kt_sources(m.build_dir);
        }

        bool has_prev = fs::exists(manifest_path) && fs::exists(classes_dir) && fs::exists(ic_dir);
        std::map<std::string, std::string> prev_manifest = has_prev ? spinel::load_manifest(manifest_path) : std::map<std::string, std::string>{};

        std::map<std::string, std::string> curr_manifest;
        curr_manifest["__CONFIG__"] = spinel::hash_vec_hex(final_cp) + ":" + spinel::hash_vec_hex(m.args)
                                    + (native_proj.non_transitive_r_class() ? ":ntr1" : ":ntr0")
                                    + (spinel_owns_sqldelight ? ":sqld1" : ":sqld0");
        std::vector<std::string> all_srcs = std::move(live_srcs);
        all_srcs.insert(all_srcs.end(), sqld_kt.begin(), sqld_kt.end());
        all_srcs.insert(all_srcs.end(), eff_java_sources.begin(), eff_java_sources.end());
        std::sort(all_srcs.begin(), all_srcs.end());
        all_srcs.erase(std::unique(all_srcs.begin(), all_srcs.end()), all_srcs.end());
        for (const auto& s : all_srcs) {
            auto it = prev_manifest.find(s);
            curr_manifest[s] = spinel::fast_hash_file(s, it == prev_manifest.end() ? "" : it->second);
        }

        std::vector<std::string> modified, removed;
        bool config_changed = !has_prev || (prev_manifest["__CONFIG__"] != curr_manifest["__CONFIG__"]);
        if (!config_changed) {
            for (const auto& [k, v] : curr_manifest) {
                if (k == "__CONFIG__") continue;
                auto it = prev_manifest.find(k);
                if (it == prev_manifest.end() || spinel::entry_content_hash(it->second) != spinel::entry_content_hash(v)) {
                    modified.push_back(k);
                }
            }
            for (const auto& [k, v] : prev_manifest) {
                if (k == "__CONFIG__") continue;
                if (!curr_manifest.count(k)) removed.push_back(k);
            }
            if (modified.empty() && removed.empty()) {
                // Hydrate cached resolved Maven deps into mod_final_cp when a post-compile step (package/run/check/r8/apk) needs them
                bool need_post_cp = run_package || do_launch || run_check || run_r8 || auto_apk || !dex_module.empty() || !out_apk.empty();
                if (need_post_cp && native_proj.modules.count(mp)) {
                    const auto& lm = native_proj.modules.at(mp);
                    bool is_android_mod = lm.is_android_app() || lm.is_android_lib() || !lm.namespace_name.empty();
                    fs::path lock_path = proj_state_dir / "locks" / (m.safe + "-compile.lock");
                    std::ifstream lifs(lock_path);
                    std::string line;
                    if (lifs && std::getline(lifs, line)) {
                        while (std::getline(lifs, line)) {
                            if (!line.empty() && line.back() == '\r') line.pop_back();
                            if (line.empty()) continue;
                            std::string mapped_rf = line;
                            bool is_aar = false;
                            if (spinel::ends_with_ci(mapped_rf, ".aar") && fs::is_regular_file(mapped_rf)) {
                                is_aar = true;
                                fs::path aar_cache = default_cache_root() / "aar-cache";
                                std::string akey = spinel::hash_str_hex((is_android_mod ? "r0|" : "r1|") + mapped_rf + "|" + file_stat_sig(mapped_rf));
                                fs::path unpacked = aar_cache / (akey + ".jar");
                                if (!fs::is_regular_file(unpacked) && require_worker()) {
                                    std::lock_guard<std::mutex> lk(aar_mu);
                                    fs::create_directories(aar_cache);
                                    if (!fs::is_regular_file(unpacked)) {
                                        std::vector<std::string> ureq = {"AAR=" + mapped_rf, "OUT=" + unpacked.string()};
                                        if (!is_android_mod) ureq.push_back("SYNTH_R=1");
                                        worker_rpc(port, "UNPACK_AAR", ureq, true);
                                    }
                                }
                                if (fs::is_regular_file(unpacked)) mapped_rf = unpacked.string();
                            }
                            typed_cp.add(mapped_rf, is_aar ? spinel::CpKind::ExternalAar : spinel::CpKind::ExternalLib, artifact_key(line), true);
                        }
                        std::lock_guard<std::mutex> lk(cp_mu);
                        mod_final_cp[mp] = typed_cp.to_paths();
                        mod_typed_cp[mp] = typed_cp;
                    }
                }
                skipped_cnt++;
                return 0;
            }
        }
        // If any .java source was deleted, force clean wipe so no orphaned .class files remain
        bool java_removed = false;
        for (const auto& r : removed) {
            if (spinel::ends_with_ci(r, ".java")) { java_removed = true; break; }
        }
        if (java_removed) {
            config_changed = true;
            std::error_code rm_ec;
            fs::remove_all(classes_dir, rm_ec);
            fs::remove_all(ic_dir, rm_ec);
            fs::create_directories(classes_dir, rm_ec);
            fs::create_directories(ic_dir, rm_ec);
        }

        // Auto-run incremental host CMake rebuild if configured build.ninja exists and C/C++ inputs are dirty
        run_dirty_host_cmake(fs::path(m.dir), proj_state_dir, verbose);

        std::vector<std::string> eff_plugin_cp = m.pluginClasspath;

        // Resolve Maven/POM/.module deps for this module (+ transitive api deps from project_deps)
        if (native_proj.modules.count(mp)) {
            const auto& lm = native_proj.modules.at(mp);
            std::vector<spinel::MavenDep> eff_deps;
            for (const auto& d : lm.maven_deps) {
                if (d.config.rfind("test", 0) != 0) eff_deps.push_back(d);
            }
            // Propagate transitive `api(...)` / `compileOnlyApi(...)` deps AND platform BOMs from project_deps
            {
                std::set<std::string> visited_proj = {mp};
                std::vector<std::string> stack = lm.project_deps;
                while (!stack.empty()) {
                    std::string dp = stack.back();
                    stack.pop_back();
                    if (!visited_proj.insert(dp).second) continue;
                    auto pit = native_proj.modules.find(dp);
                    if (pit == native_proj.modules.end()) continue;
                    for (const auto& d : pit->second.maven_deps) {
                        if (d.config == "api" || d.config == "compileOnlyApi" || d.is_platform) {
                            eff_deps.push_back(d);
                        }
                    }
                    for (const auto& nd : pit->second.project_deps) stack.push_back(nd);
                }
            }
            // Also seed any BOMs declared in the project's version catalogs if a versionless dep has matching group
            {
                bool has_versionless = false;
                for (const auto& d : eff_deps) { if (!d.is_platform && d.version.empty()) { has_versionless = true; break; } }
                if (has_versionless) {
                    for (const auto& [_cn, cat] : native_proj.catalogs) {
                        for (const auto& [_la, lib] : cat.libraries) {
                            if (lib.name.find("bom") != std::string::npos && !lib.version.empty()) {
                                spinel::MavenDep bd;
                                bd.config = "implementation";
                                bd.group = lib.group;
                                bd.artifact = lib.name;
                                bd.version = lib.version;
                                bd.is_platform = true;
                                eff_deps.push_back(std::move(bd));
                            }
                        }
                    }
                }
            }
            std::vector<std::string> resolved_aars;
            if (!eff_deps.empty()) {
                bool is_android_mod = lm.is_android_app() || lm.is_android_lib() || !lm.namespace_name.empty();
                std::vector<std::string> key_parts = {
                    "v8",
                    is_android_mod ? "android" : "jvm",
                    offline ? "offline" : "online"
                };
                for (const auto& r : native_proj.repos) key_parts.push_back(r.url);
                for (const auto& ex : lm.global_excludes) key_parts.push_back("EXCL:" + ex);
                for (const auto& d : eff_deps) {
                    key_parts.push_back(d.config + ":" + (d.is_platform ? "BOM:" : "DEP:") + d.wire_spec());
                }
                std::string lock_key = spinel::hash_vec_hex(key_parts);
                fs::path lock_path = proj_state_dir / "locks" / (m.safe + "-compile.lock");
                std::vector<std::string> resolved = load_lockfile_if_fresh(lock_path, lock_key);
                if (resolved.empty() && require_worker()) {
                    std::vector<std::string> rreq = {
                        "SPINEL_HOME=" + default_cache_root().string(),
                        std::string("PLATFORM=") + (is_android_mod ? "android" : "jvm"),
                        "SCOPE=compile"
                    };
                    if (offline) rreq.push_back("OFFLINE=1");
                    for (const auto& r : native_proj.repos) {
                        if (!r.url.empty()) rreq.push_back("REPO=" + r.url);
                    }
                    for (const auto& ir : native_proj.ivy_repos) {
                        rreq.push_back("REPO=" + ir.wire_spec());
                    }
                    for (const auto& ex : lm.global_excludes) {
                        rreq.push_back("EXCL=" + ex);
                    }
                    for (const auto& d : eff_deps) {
                        rreq.push_back((d.is_platform ? "BOM=" : "DEP=") + d.wire_spec());
                    }
                    RpcResult rr = worker_rpc(port, "RESOLVE_DEPS", rreq, !verbose);
                    if (rr.code == 0 && !rr.files.empty()) {
                        resolved = rr.files;
                        save_lockfile(lock_path, lock_key, resolved);
                        if (verbose) {
                            std::lock_guard<std::mutex> lk(io_mu);
                            std::cout << "  [deps] " << mp << " " << rr.header_line << "\n";
                        }
                    }
                }
                for (const auto& rf : resolved) {
                    std::string mapped_rf = rf;
                    bool is_aar = false;
                    if (spinel::ends_with_ci(mapped_rf, ".aar") && fs::is_regular_file(mapped_rf)) {
                        is_aar = true;
                        resolved_aars.push_back(mapped_rf);
                        fs::path aar_cache = default_cache_root() / "aar-cache";
                        std::string akey = spinel::hash_str_hex((is_android_mod ? "r0|" : "r1|") + mapped_rf + "|" + file_stat_sig(mapped_rf));
                        fs::path unpacked = aar_cache / (akey + ".jar");
                        {
                            std::lock_guard<std::mutex> lk(aar_mu);
                            fs::create_directories(aar_cache);
                            if (!fs::is_regular_file(unpacked) && require_worker()) {
                                std::vector<std::string> ureq = {"AAR=" + mapped_rf, "OUT=" + unpacked.string()};
                                if (!is_android_mod) ureq.push_back("SYNTH_R=1");
                                worker_rpc(port, "UNPACK_AAR", ureq, true);
                            }
                        }
                        if (fs::is_regular_file(unpacked)) mapped_rf = unpacked.string();
                    }
                    typed_cp.add(mapped_rf, is_aar ? spinel::CpKind::ExternalAar : spinel::CpKind::ExternalLib, artifact_key(rf), true);
                }
            }
            // Resolve Kotlin compiler plugins + implicit plugin runtimes (e.g. parcelize -> kotlin-parcelize-runtime)
            // Always match the running SpinelWorker's Kotlin compiler version first (ABI-safe + zero downloads when already cached).
            if (require_worker()) {
                std::string eff_kv = !worker_kotlin_version.empty() ? worker_kotlin_version
                                   : (!kotlin_version.empty() ? kotlin_version : detect_latest_bta_version());
                auto resolve_kotlin_artifact = [&](const std::string& art, const std::string& ver) -> std::string {
                    std::string local = discover_kotlin_plugin_jar(art, ver);
                    if (!local.empty()) return local;
                    if (ver.empty()) return "";
                    std::vector<std::string> kreq = {
                        "SPINEL_HOME=" + default_cache_root().string(),
                        "PLATFORM=jvm",
                        "SCOPE=compile",
                        "DEP=org.jetbrains.kotlin:" + art + ":" + ver
                    };
                    if (offline) kreq.push_back("OFFLINE=1");
                    for (const auto& r : native_proj.repos) {
                        if (!r.url.empty()) kreq.push_back("REPO=" + r.url);
                    }
                    RpcResult kr = worker_rpc(port, "RESOLVE_DEPS", kreq, true);
                    if (kr.code == 0) {
                        for (const auto& f : kr.files) {
                            if (fs::path(f).filename().string().rfind(art + "-", 0) == 0) return f;
                        }
                        if (!kr.files.empty()) return kr.files.front();
                    }
                    return "";
                };
                if (!eff_kv.empty()) {
                    for (const auto& spec : spinel::kotlin_plugin_registry()) {
                        if (!lm.has_plugin(spec.plugin_substr)) continue;
                        std::string pj = resolve_kotlin_artifact(spec.compiler_artifact, eff_kv);
                        if (!pj.empty()) {
                            eff_plugin_cp.push_back(pj);
                        } else {
                            std::lock_guard<std::mutex> lk(io_mu);
                            std::cerr << "  [warn] " << mp << " missing Kotlin compiler plugin "
                                      << spec.compiler_artifact << ":" << eff_kv << "\n";
                        }
                        if (spec.runtime_artifact != nullptr) {
                            std::string rj = resolve_kotlin_artifact(spec.runtime_artifact, eff_kv);
                            if (rj.empty() && !kotlin_version.empty() && kotlin_version != eff_kv) {
                                rj = resolve_kotlin_artifact(spec.runtime_artifact, kotlin_version);
                            }
                            if (!rj.empty()) {
                                typed_cp.add(rj, spinel::CpKind::ExternalLib, spec.runtime_artifact, true);
                            }
                        }
                    }
                    // Ensure kotlin-stdlib is on classpath even when not explicitly listed
                    std::string stdlib = discover_kotlin_plugin_jar("kotlin-stdlib", kotlin_version);
                    if (stdlib.empty() && eff_kv != kotlin_version) {
                        stdlib = discover_kotlin_plugin_jar("kotlin-stdlib", eff_kv);
                    }
                    if (!stdlib.empty()) {
                        typed_cp.add(stdlib, spinel::CpKind::ExternalLib, "kotlin-stdlib", true);
                    }
                }
            }
            final_cp = typed_cp.to_paths();
            {
                std::lock_guard<std::mutex> lk(cp_mu);
                mod_final_cp[mp] = final_cp;
                mod_typed_cp[mp] = typed_cp;
            }
            // Compile-time non-final R.java (owned unconditionally by Spinel, cached by res/ + AAR stat digest -> 0 ms when unchanged)
            if (!typed_cp.has_own_r(mp) && (lm.is_android_app() || lm.is_android_lib() || !lm.namespace_name.empty()) &&
                !lm.namespace_name.empty()) {
                std::error_code ec;
                fs::path r_out = mod_out / "gen-r";
                fs::path r_sig_file = r_out / ".r.sig";
                std::vector<fs::path> all_res_dirs;
                std::set<std::string> seen_res_dirs;
                auto add_res_dir = [&](const fs::path& p) {
                    if (p.empty() || !fs::is_directory(p, ec)) return;
                    std::string norm = spinel::normalize_path_cmp(p.string());
                    if (seen_res_dirs.insert(norm).second) all_res_dirs.push_back(p);
                };
                for (const auto& rd : lm.res_dirs) add_res_dir(rd);
                // Generically include active-variant already-generated res dirs under build/generated/
                if (fs::is_directory(lm.dir / "build" / "generated", ec)) {
                    for (auto it = fs::recursive_directory_iterator(lm.dir / "build" / "generated", ec);
                         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                        if (!ec && it->is_directory(ec)) {
                            std::string fn = it->path().filename().string();
                            if (fn == "res") {
                                add_res_dir(it->path());
                                it.disable_recursion_pending();
                            } else if (!spinel::is_generated_dir_for_active_variant(fn, variant, lm.active_flavor, lm.product_flavors)) {
                                it.disable_recursion_pending();
                            }
                        }
                    }
                }

                // Collect transitive project dep res dirs + generated MOKO androidMain/res dirs
                const bool merge_transitive_r = lm.is_android_app() || !native_proj.non_transitive_r_class();
                std::vector<fs::path> dep_res_dirs;
                if (merge_transitive_r) {
                    std::set<std::string> visited_r_deps = {mp};
                    std::vector<std::string> r_stack = lm.project_deps;
                    for (const auto& dp : compile_proj_deps) r_stack.push_back(dp);
                    while (!r_stack.empty()) {
                        std::string dp = r_stack.back();
                        r_stack.pop_back();
                        if (!visited_r_deps.insert(dp).second) continue;
                        auto dlit = native_proj.modules.find(dp);
                        if (dlit != native_proj.modules.end()) {
                            for (const auto& rd : dlit->second.res_dirs) {
                                if (fs::is_directory(rd, ec)) dep_res_dirs.push_back(rd);
                            }
                            fs::path moko_res = dlit->second.dir / "build" / "generated" / "moko-resources" / "androidMain" / "res";
                            if (fs::is_directory(moko_res, ec)) dep_res_dirs.push_back(moko_res);
                            for (const auto& nd : dlit->second.project_deps) r_stack.push_back(nd);
                        }
                    }
                }

                // Declarative plugin resources, generic resValue(...), and generic android:localeConfig synthesis
                fs::path synth_res = mod_out / "gen-res";
                std::vector<fs::path> locale_scan_dirs = all_res_dirs;
                locale_scan_dirs.insert(locale_scan_dirs.end(), dep_res_dirs.begin(), dep_res_dirs.end());
                if (spinel::synthesize_android_resources(lm, locale_scan_dirs, synth_res)) {
                    add_res_dir(synth_res);
                }
                for (const auto& drd : dep_res_dirs) add_res_dir(drd);

                // Compute R_CLASS cache digest over all res dirs + resolved AARs + config
                std::vector<std::string> r_tokens = {
                    "r-v1",
                    lm.namespace_name,
                    lm.is_android_app() ? "aar1" : "aar0",
                    merge_transitive_r ? "tr1" : "tr0"
                };
                for (const auto& rv : lm.res_values) r_tokens.push_back("rv:" + rv);
                std::vector<std::string> r_extra_files;
                if (merge_transitive_r) r_extra_files = resolved_aars;
                std::string r_sig = spinel::compute_codegen_inputs_sig(all_res_dirs, r_extra_files, r_tokens);

                std::vector<std::string> cached_r;
                if (spinel::is_codegen_cache_fresh(r_sig_file, r_sig, r_out, cached_r)) {
                    for (const auto& rp : cached_r) {
                        eff_java_sources.push_back(rp);
                        all_srcs.push_back(rp);
                    }
                } else if (require_worker()) {
                    // Manifest pre-check for missing @xml/* or @raw/* file resources before burning kotlinc time
                    if (lm.is_android_app() && !lm.manifest_file.empty() && fs::is_regular_file(lm.manifest_file, ec)) {
                        auto missing_refs = spinel::find_missing_manifest_file_refs(
                            spinel::pl_read_file(lm.manifest_file), all_res_dirs);
                        if (!missing_refs.empty()) {
                            std::lock_guard<std::mutex> lk(io_mu);
                            std::cerr << "  [warn] " << mp << " AndroidManifest.xml references missing file resource(s):";
                            for (const auto& mr : missing_refs) std::cerr << " " << mr;
                            std::cerr << "\n";
                        }
                    }
                    std::vector<std::string> r_req = {
                        "ENGINE=R_CLASS",
                        "PKG=" + lm.namespace_name,
                        "OUT_COMMON=" + r_out.string(),
                        std::string("ARG=EMIT_AAR_R=") + (lm.is_android_app() ? "1" : "0")
                    };
                    for (const auto& rd : all_res_dirs) r_req.push_back("ARG=RES_DIR=" + rd.string());
                    if (merge_transitive_r) {
                        for (const auto& aar_p : resolved_aars) r_req.push_back("ARG=AAR=" + aar_p);
                    }
                    RpcResult rr = worker_rpc(port, "CODEGEN", r_req, !verbose);
                    if (rr.code == 0 && fs::is_directory(r_out, ec)) {
                        spinel::save_codegen_sig(r_sig_file, r_sig);
                        for (const auto& e : fs::recursive_directory_iterator(r_out, ec)) {
                            if (!ec && e.is_regular_file(ec) && e.path().extension() == ".java") {
                                std::string rp = e.path().string();
                                eff_java_sources.push_back(rp);
                                all_srcs.push_back(rp);
                            }
                        }
                        if (verbose) {
                            std::lock_guard<std::mutex> lk(io_mu);
                            std::cout << "  [codegen] " << mp << " " << rr.header_line << "\n";
                        }
                    }
                }
            }
        }

        if (!require_worker()) return 1;

        bool has_kt_sources = false;
        for (const auto& s : all_srcs) {
            if (spinel::ends_with_ci(s, ".kt")) { has_kt_sources = true; break; }
        }

        std::ostringstream cp_joined;
        for (size_t i = 0; i < final_cp.size(); ++i) {
            if (i) cp_joined << CP_SEP;
            cp_joined << final_cp[i];
        }

        int per_mod_threads = std::max(1, host.backend_threads / std::max(1, wave_concurrency));
        long kt_ms = 0;
        if (has_kt_sources) {
            std::vector<std::string> req;
            req.push_back("DEST=" + classes_dir.string());
            req.push_back("IC_DIR=" + ic_dir.string());
            req.push_back(std::string("MODE=") + (config_changed ? "CLEAN" : "INC"));
            for (const auto& s : all_srcs) req.push_back("SRC=" + s);
            for (const auto& s : modified) req.push_back("MOD=" + s);
            for (const auto& s : removed) req.push_back("REM=" + s);

            bool has_xplugin = false, is_kmp = false;
            std::string kmp_platform_frag = "main";
            for (size_t i = 0; i < m.args.size(); ++i) {
                if (m.args[i] == "-d" && i + 1 < m.args.size()) { i++; continue; }
                if (m.args[i] == "-no-jdk") continue;
                if (m.args[i].rfind("-Xplugin=", 0) == 0) has_xplugin = true;
                if (m.args[i].rfind("-Xfragments=", 0) == 0) {
                    is_kmp = true;
                    std::string frags = m.args[i].substr(12);
                    size_t comma = frags.find(',');
                    kmp_platform_frag = (comma == std::string::npos) ? frags : frags.substr(0, comma);
                }
                req.push_back("ARG=" + m.args[i]);
            }
            req.push_back("ARG=-classpath");
            req.push_back("ARG=" + cp_joined.str());
            req.push_back("ARG=-Xuse-fast-jar-file-system");
            req.push_back("ARG=-Xbackend-threads=" + std::to_string(per_mod_threads));
            if (!has_xplugin && !eff_plugin_cp.empty()) {
                std::set<std::string> sp;
                std::ostringstream ps;
                bool first = true;
                for (const auto& pj : eff_plugin_cp) {
                    if (sp.insert(pj).second) { if (!first) ps << ","; ps << pj; first = false; }
                }
                req.push_back("ARG=-Xplugin=" + ps.str());
            }
            if (is_kmp) {
                std::set<std::string> common_norm;
                for (const auto& cs : m.common_sources) common_norm.insert(spinel::normalize_path_cmp(cs));
                std::ostringstream fs_arg;
                bool first = true;
                for (const auto& s : all_srcs) {
                    if (!spinel::ends_with_ci(s, ".kt")) continue;
                    std::string s_pref = fs::path(s).make_preferred().string();
                    if (!first) fs_arg << ",";
                    first = false;
                    bool is_common = (common_norm.count(spinel::normalize_path_cmp(s)) > 0) ||
                        (s.find("gen-sqldelight") != std::string::npos) ||
                        (spinel::path_starts_with_dir(s, m.dir) &&
                         (s.find("/commonMain/") != std::string::npos || s.find("\\commonMain\\") != std::string::npos));
                    if (is_common)
                        fs_arg << "commonMain:" << s_pref;
                    else
                        fs_arg << kmp_platform_frag << ":" << s_pref;
                }
                std::string fs_str = fs_arg.str();
                if (verbose) {
                    std::lock_guard<std::mutex> lk(io_mu);
                    std::cout << "  [kmp] " << mp << " frag=" << kmp_platform_frag
                              << " common=" << common_norm.size() << " fs_len=" << fs_str.size() << "\n";
                }
                req.push_back("ARG=-Xfragment-sources=" + fs_str);
            }

            RpcResult bta = worker_rpc(port, "BTA_COMPILE", req);
            kt_ms = bta.worker_ms;
            if (bta.code != 0) {
                std::lock_guard<std::mutex> lk(io_mu);
                std::cerr << "[spinel] FAILED " << m.path << " (exit=" << bta.code << ", " << kt_ms << " ms)\n";
                return bta.code;
            }
        } else {
            fs::create_directories(classes_dir);
            fs::create_directories(ic_dir);
        }

        long jms = 0;
        if (!eff_java_sources.empty()) {
            std::vector<std::string> jreq = {
                classes_dir.string(),
                classes_dir.string() + CP_SEP + cp_joined.str(),
                jvm_target
            };
            for (const auto& j : eff_java_sources) jreq.push_back(j);
            RpcResult jr = worker_rpc(port, "JAVAC", jreq);
            jms = jr.worker_ms;
            if (jr.code != 0) {
                std::lock_guard<std::mutex> lk(io_mu);
                if (jr.code == -1) {
                    std::cerr << "[spinel] FAILED javac " << m.path
                              << ": SpinelWorker disconnected or crashed (possible OOM — retry with larger --worker-xmx)\n";
                } else {
                    std::cerr << "[spinel] FAILED javac " << m.path << " (exit=" << jr.code << ", " << jms << " ms)\n";
                }
                return jr.code;
            }
        }

        // Pack compiled classes into a single sequential STORED JAR only when downstream modules depend on this module
        bool has_downstream = false;
        for (const auto& [_om, omod] : mods) {
            if (std::find(omod.deps.begin(), omod.deps.end(), mp) != omod.deps.end()) {
                has_downstream = true;
                break;
            }
        }
        fs::path mod_classes_jar = mod_out / "classes.jar";
        if (has_downstream && fs::is_directory(classes_dir) && !fs::is_empty(classes_dir)) {
            worker_rpc(port, "PACK_CLASSES_JAR", {
                "SRC_DIR=" + classes_dir.string(),
                "OUT_JAR=" + mod_classes_jar.string()
            }, true);
        }

        spinel::save_manifest(manifest_path, curr_manifest);
        compiled_cnt++;
        {
            std::lock_guard<std::mutex> lk(io_mu);
            std::cout << "  [OK] " << m.path << " (" << (config_changed ? "CLEAN" : ("INC " + std::to_string(modified.size()) + " mod"))
                      << ") in " << (kt_ms + jms) << " ms\n";
        }
        return 0;
    };

    // Auto-run any custom Gradle producer tasks whose declared outputs are missing on disk
    // (0 ms when outputs already exist; avoids porting project-specific buildSrc tasks).
    if (!proj_root.empty()) {
        std::vector<std::pair<std::string, std::string>> missing_prep_tasks; // (task_path, missing_out)
        std::set<std::string> seen_prep;
        for (const auto& mp : topo.order) {
            if (!target_mods.empty() && !target_mods.count(mp)) continue;
            const Module& m = mods.at(mp);
            for (const auto& spec : m.prep_tasks) {
                auto parts = split_delim(spec, '|');
                if (parts.size() < 2 || parts[0].empty()) continue;
                std::string task_path = parts[0];
                if (task_path.find("ProcessResources") != std::string::npos ||
                    task_path.find("bundleLibCompileToJar") != std::string::npos) continue;
                std::vector<std::string> outs(parts.begin() + 1, parts.end());
                std::string first_missing;
                if (!task_outputs_present(outs, &first_missing) && seen_prep.insert(task_path).second) {
                    missing_prep_tasks.emplace_back(task_path, first_missing);
                }
            }
        }
        if (!missing_prep_tasks.empty()) {
#ifdef _WIN32
            fs::path gradlew = proj_root / "gradlew.bat";
#else
            fs::path gradlew = proj_root / "gradlew";
#endif
            if (fs::is_regular_file(gradlew)) {
                std::vector<std::string> gargs = {"--project-dir", proj_root.string(), "--no-daemon"};
                for (const auto& prop : resolved_extract_props) gargs.push_back(prop);
                for (const auto& [t, _] : missing_prep_tasks) gargs.push_back(t);
                std::cout << "[spinel] Auto-running " << missing_prep_tasks.size()
                          << " custom Gradle prep task(s) due to missing outputs:\n";
                for (const auto& [t, mo] : missing_prep_tasks) {
                    std::cout << "  - " << t << " (missing: " << mo << ")\n";
                }
                std::cout << "[spinel] Command: " << gradlew.filename().string();
                for (const auto& a : gargs) std::cout << " " << a;
                std::cout << "\n";
                int prc = spinel::run_process(gradlew.string(), gargs, false);
                if (prc != 0) {
                    std::cerr << "[spinel] ERROR: prep tasks failed (exit=" << prc << ")\n";
                    return prc;
                }
            }
        }
    }

    for (const auto& wave : waves) {
        if (wave.size() <= 1 || max_parallel <= 1) {
            for (const auto& mp : wave) {
                int rc = compile_one(mp, 1);
                if (rc != 0) return rc;
            }
        } else {
            // Run very large modules (>400 sources) solo so they get full worker heap headroom
            std::vector<std::string> small_mods, large_mods;
            for (const auto& mp : wave) {
                const Module& m = mods.at(mp);
                if (m.sources.size() + m.java_sources.size() > 400) large_mods.push_back(mp);
                else small_mods.push_back(mp);
            }
            int wave_conc = std::min(max_parallel, static_cast<int>(small_mods.size()));
            for (size_t start = 0; start < small_mods.size(); start += static_cast<size_t>(std::max(1, wave_conc))) {
                size_t end = std::min(small_mods.size(), start + static_cast<size_t>(std::max(1, wave_conc)));
                int batch_conc = static_cast<int>(end - start);
                if (batch_conc == 1) {
                    int rc = compile_one(small_mods[start], 1);
                    if (rc != 0) return rc;
                } else {
                    std::vector<std::future<int>> futs;
                    futs.reserve(static_cast<size_t>(batch_conc));
                    for (size_t i = start; i < end; ++i) {
                        futs.push_back(std::async(std::launch::async, compile_one, small_mods[i], batch_conc));
                    }
                    int first_err = 0;
                    for (auto& f : futs) {
                        int rc = f.get();
                        if (rc != 0 && first_err == 0) first_err = rc;
                    }
                    if (first_err != 0) return first_err;
                }
            }
            for (const auto& mp : large_mods) {
                int rc = compile_one(mp, 1);
                if (rc != 0) return rc;
            }
        }
    }

    auto compile_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t_total0).count();
    std::cout << "[spinel] COMPILE: " << compiled_cnt.load() << " compiled, " << skipped_cnt.load()
              << " up-to-date in " << compile_ms << " ms\n";

    // Phase 1.5: Post-compile native Android stub resolution (fast in-process SpinelWorker)
    // and generic Gradle postTasks (only when outputs are missing or classes changed).
    {
        std::set<std::string> natively_resolved_outputs;
        auto is_sibling_build_jar_global = [&](const std::string& p) {
            if (!spinel::ends_with_ci(p, ".jar")) return false;
            for (const auto& [d_dir, d_path] : dir_to_mod) {
                const auto& dm = mods.at(d_path);
                if (!dm.build_dir.empty()) {
                    fs::path libs_dir = fs::path(dm.build_dir) / "libs";
                    if (spinel::path_starts_with_dir(p, libs_dir.string())) return true;
                }
            }
            return false;
        };

        for (const auto& mp : topo.order) {
            if (!target_mods.empty() && !target_mods.count(mp)) continue;
            const Module& m = mods.at(mp);
            if (m.stubs_output_jar.empty()) continue;

            std::string eff_android_jar = !m.stubs_android_jar.empty() ? m.stubs_android_jar : android_jar;
            std::string norm_out = spinel::normalize_path_cmp(m.stubs_output_jar);
            if (eff_android_jar.empty() || !fs::is_regular_file(eff_android_jar)) {
                std::cerr << "[spinel] WARNING: androidStubs configured for " << mp
                          << " but android.jar not found (" << eff_android_jar << "); falling back to Gradle postTask if present.\n";
                continue;
            }

            bool need_resolve = (compiled_cnt.load() > 0 || force_repackage || !fs::is_regular_file(m.stubs_output_jar));
            if (!need_resolve) {
                std::cout << "[spinel] RESOLVE_ANDROID_STUBS (" << mp << "): up-to-date\n";
                natively_resolved_outputs.insert(norm_out);
                continue;
            }

            if (!require_worker()) return 1;
            std::set<std::string> shim_set(m.stubs_shim_modules.begin(), m.stubs_shim_modules.end());
            std::set<std::string> closure;
            collect_transitive_deps(mp, mods, closure);

            std::vector<std::string> req;
            req.push_back("ANDROID_JAR=" + eff_android_jar);
            req.push_back("OUT_JAR=" + m.stubs_output_jar);
            req.push_back("DEPTH=" + std::to_string(m.stubs_depth > 0 ? m.stubs_depth : 4));
            if (m.stubs_log_calls || cli_log_stub_calls) req.push_back("LOG_STUB_CALLS=1");

            for (const auto& dep_mp : closure) {
                if (!mods.count(dep_mp)) continue;
                fs::path cdir = out_dir / mods.at(dep_mp).safe / "classes";
                if (!fs::is_directory(cdir)) continue;
                if (shim_set.count(dep_mp)) {
                    req.push_back("SHIM_CLASSES=" + cdir.string());
                } else {
                    req.push_back("APP_CLASSES=" + cdir.string());
                }
            }
            const auto& cp_src = !m.runtime_classpath.empty() ? m.runtime_classpath : mod_final_cp[mp];
            std::set<std::string> seen_libs;
            for (const auto& e : cp_src) {
                if (!fs::is_regular_file(e) || !spinel::ends_with_ci(e, ".jar")) continue;
                if (is_sibling_build_jar_global(e)) continue;
                if (spinel::normalize_path_cmp(e) == norm_out) continue;
                if (seen_libs.insert(e).second) req.push_back("LIB_JAR=" + e);
            }

            RpcResult sr = worker_rpc(port, "RESOLVE_ANDROID_STUBS", req);
            std::cout << "[spinel] RESOLVE_ANDROID_STUBS (" << mp << " -> "
                      << fs::path(m.stubs_output_jar).filename().string() << ") " << sr.header_line << "\n";
            if (sr.code != 0) {
                std::cerr << "[spinel] ERROR: RESOLVE_ANDROID_STUBS failed for " << mp << "\n";
                return sr.code;
            }
            natively_resolved_outputs.insert(norm_out);
        }

        // Run any remaining custom Gradle postTasks not already satisfied natively
        if (!proj_root.empty()) {
            std::vector<std::pair<std::string, std::string>> pending_post_tasks;
            std::set<std::string> seen_post;
            for (const auto& mp : topo.order) {
                if (!target_mods.empty() && !target_mods.count(mp)) continue;
                const Module& m = mods.at(mp);
                for (const auto& spec : m.post_tasks) {
                    auto parts = split_delim(spec, '|');
                    if (parts.size() < 2 || parts[0].empty()) continue;
                    std::string task_path = parts[0];
                    std::vector<std::string> outs(parts.begin() + 1, parts.end());
                    bool all_native = !outs.empty();
                    for (const auto& o : outs) {
                        if (!natively_resolved_outputs.count(spinel::normalize_path_cmp(o))) {
                            all_native = false;
                            break;
                        }
                    }
                    if (all_native) continue;
                    std::string first_missing;
                    bool missing = !task_outputs_present(outs, &first_missing);
                    if ((missing || compiled_cnt.load() > 0 || force_repackage) && seen_post.insert(task_path).second) {
                        pending_post_tasks.emplace_back(task_path, missing ? first_missing : "classes updated");
                    }
                }
            }
            if (!pending_post_tasks.empty()) {
#ifdef _WIN32
                fs::path gradlew = proj_root / "gradlew.bat";
#else
                fs::path gradlew = proj_root / "gradlew";
#endif
                if (fs::is_regular_file(gradlew)) {
                    std::vector<std::string> gargs = {"--project-dir", proj_root.string(), "--no-daemon"};
                    for (const auto& prop : resolved_extract_props) gargs.push_back(prop);
                    for (const auto& [t, _] : pending_post_tasks) gargs.push_back(t);
                    std::cout << "[spinel] Auto-running " << pending_post_tasks.size()
                              << " custom Gradle post-compile task(s):\n";
                    for (const auto& [t, reason] : pending_post_tasks) {
                        std::cout << "  - " << t << " (" << reason << ")\n";
                    }
                    int prc = spinel::run_process(gradlew.string(), gargs, false);
                    if (prc != 0) {
                        std::cerr << "[spinel] ERROR: post-compile tasks failed (exit=" << prc << ")\n";
                        return prc;
                    }
                }
            }
        }
    }

    // Phase 2: Two-tier incremental D8 (per-class app-dex + cached deps-dex) + dynamic APK packaging
    if (!dex_module.empty() && mods.count(dex_module)) {
        const Module& am = mods.at(dex_module);
        std::vector<fs::path> apk_dex_dirs;

        if (!extra_dex_dir.empty()) {
            apk_dex_dirs.push_back(fs::path(extra_dex_dir));
        } else {
            fs::path app_classes = out_dir / am.safe / "classes";
            fs::path per_class_dir = out_dir / am.safe / "dex-per-class";
            fs::path app_dex_dir = out_dir / am.safe / "app-dex";
            fs::path deps_dex_dir = out_dir / am.safe / "deps-dex";
            fs::path cls_manifest_path = out_dir / am.safe / "classes.manifest";
            fs::path deps_dex_manifest = out_dir / am.safe / "deps-dex.manifest";
            fs::create_directories(per_class_dir);
            fs::create_directories(app_dex_dir);

            // 1. Diff .class files in app_classes and map each to one of 8 stable DEX buckets
            static constexpr int NUM_BUCKETS = 8;
            fs::path app_files_man = out_dir / am.safe / "files.manifest";
            fs::path bucket_ver_file = app_dex_dir / ".bucket_v2";
            std::error_code ad_ec;
            if (!fs::is_regular_file(bucket_ver_file, ad_ec)) {
                for (int b = 0; b < NUM_BUCKETS; ++b) {
                    fs::remove_all(app_dex_dir / ("b" + std::to_string(b)), ad_ec);
                }
            }
            bool app_dex_fast_ok = (compiled_cnt.load() == 0 && !force_repackage &&
                                    fs::is_regular_file(bucket_ver_file, ad_ec) &&
                                    fs::is_regular_file(cls_manifest_path, ad_ec) &&
                                    fs::is_regular_file(app_dex_dir / "b0" / "classes.dex", ad_ec) &&
                                    (!fs::is_regular_file(app_files_man, ad_ec) ||
                                     fs::last_write_time(cls_manifest_path, ad_ec) >= fs::last_write_time(app_files_man, ad_ec)));
            if (app_dex_fast_ok) {
                for (int b = 0; b < NUM_BUCKETS; ++b) {
                    fs::path bdir = app_dex_dir / ("b" + std::to_string(b));
                    if (fs::is_directory(bdir)) apk_dex_dirs.push_back(bdir);
                }
                std::cout << "[spinel] D8 APP MERGE: up-to-date\n";
            } else {
            auto bucket_for = [](const std::string& rel) -> int {
                // Hash by outer class name (strip ".class" AND "$..." nested suffix) so
                // Foo.class and Foo$1.class produce the exact same key and ALWAYS merge in
                // the same D8 bucket, preventing synthetic lambda name collisions.
                std::string outer = rel;
                if (outer.size() > 6 && outer.compare(outer.size() - 6, 6, ".class") == 0) {
                    outer.resize(outer.size() - 6);
                }
                size_t slash = outer.find_last_of('/');
                size_t dollar = outer.find('$', (slash == std::string::npos) ? 0 : slash + 1);
                if (dollar != std::string::npos) outer.resize(dollar);
                uint64_t h = spinel::fnv_bytes(14695981039346656037ULL, outer.data(), outer.size());
                return static_cast<int>(h % NUM_BUCKETS);
            };

            std::map<std::string, std::string> curr_cls;
            std::vector<std::vector<fs::path>> bucket_dex_files(NUM_BUCKETS);
            if (fs::is_directory(app_classes)) {
                for (const auto& e : fs::recursive_directory_iterator(app_classes)) {
                    if (e.is_regular_file() && e.path().extension() == ".class") {
                        std::string rel = fs::relative(e.path(), app_classes).generic_string();
                        curr_cls[rel] = file_stat_sig(e.path());
                        fs::path dex_rel = fs::path(rel).replace_extension(".dex");
                        bucket_dex_files[bucket_for(rel)].push_back(per_class_dir / dex_rel);
                    }
                }
            }
            auto prev_cls = fs::exists(cls_manifest_path) ? spinel::load_manifest(cls_manifest_path) : std::map<std::string, std::string>{};
            std::vector<fs::path> changed_cls;
            std::vector<std::string> removed_cls;
            std::set<int> dirty_buckets;
            for (const auto& [rel, sig] : curr_cls) {
                auto it = prev_cls.find(rel);
                if (it == prev_cls.end() || it->second != sig) {
                    changed_cls.push_back(app_classes / rel);
                    dirty_buckets.insert(bucket_for(rel));
                }
            }
            for (const auto& [rel, _] : prev_cls) {
                if (!curr_cls.count(rel)) {
                    removed_cls.push_back(rel);
                    dirty_buckets.insert(bucket_for(rel));
                }
            }

            // Prune stale per-class .dex files
            for (const auto& rel : removed_cls) {
                fs::path dex_rel = fs::path(rel).replace_extension(".dex");
                std::error_code ec;
                fs::remove(per_class_dir / dex_rel, ec);
            }

            if (!changed_cls.empty()) {
                if (!require_worker()) return 1;
                std::vector<std::string> dreq = {
                    "MIN_API=" + min_sdk,
                    "MODE=PER_CLASS",
                    "OUT=" + per_class_dir.string()
                };
                if (!android_jar.empty()) dreq.push_back("LIB=" + android_jar);
                for (const auto& c : changed_cls) dreq.push_back("PROG=" + c.string());
                for (const auto& c : mod_final_cp[dex_module]) dreq.push_back("CP=" + c);
                RpcResult dr = worker_rpc(port, "D8", dreq);
                std::cout << "[spinel] D8 PER_CLASS (" << changed_cls.size() << " .class files) exit="
                          << dr.code << " in " << dr.worker_ms << " ms\n";
                if (dr.code != 0) return dr.code;
                spinel::save_manifest(cls_manifest_path, curr_cls);
            }

            // 2. Tier 2: 8-bucket incremental APP MERGE (only re-merges buckets touched by edited classes!)
            std::vector<int> dirty_list;
            for (int b = 0; b < NUM_BUCKETS; ++b) {
                fs::path bdir = app_dex_dir / ("b" + std::to_string(b));
                if (bucket_dex_files[b].empty()) {
                    if (fs::exists(bdir)) {
                        std::error_code ec;
                        fs::remove_all(bdir, ec);
                    }
                    continue;
                }
                if (dirty_buckets.count(b) > 0 || !fs::is_regular_file(bdir / "classes.dex")) {
                    dirty_list.push_back(b);
                }
                apk_dex_dirs.push_back(bdir);
            }
            if (!dirty_list.empty()) {
                if (!require_worker()) return 1;
                auto t_am0 = std::chrono::steady_clock::now();
                std::atomic<int> merge_err{0};
                std::atomic<size_t> next_b{0};
                std::mutex err_mtx;
                auto run_bucket = [&](int b) {
                    fs::path bdir = app_dex_dir / ("b" + std::to_string(b));
                    fs::create_directories(bdir);
                    for (const auto& e : fs::directory_iterator(bdir)) {
                        if (e.is_regular_file() && e.path().extension() == ".dex") {
                            std::error_code ec;
                            fs::remove(e.path(), ec);
                        }
                    }
                    std::vector<std::string> mreq = {
                        "MIN_API=" + min_sdk,
                        "MODE=MERGE",
                        "OUT=" + bdir.string()
                    };
                    if (!android_jar.empty()) mreq.push_back("LIB=" + android_jar);
                    for (const auto& df : bucket_dex_files[b]) {
                        if (fs::is_regular_file(df)) mreq.push_back("PROG=" + df.string());
                    }
                    RpcResult mr = worker_rpc(port, "D8", mreq);
                    if (mr.code != 0) {
                        std::lock_guard<std::mutex> lk(err_mtx);
                        std::cerr << "[spinel] FAILED D8 APP MERGE bucket " << b << " (exit=" << mr.code << ")\n";
                        int expected = 0;
                        merge_err.compare_exchange_strong(expected, mr.code);
                    }
                };
                int d8_conc = std::min(max_parallel, static_cast<int>(dirty_list.size()));
                if (d8_conc <= 1) {
                    for (int b : dirty_list) {
                        run_bucket(b);
                        if (merge_err.load() != 0) return merge_err.load();
                    }
                } else {
                    std::vector<std::thread> threads;
                    threads.reserve(d8_conc);
                    for (int t = 0; t < d8_conc; ++t) {
                        threads.emplace_back([&]() {
                            while (merge_err.load() == 0) {
                                size_t idx = next_b.fetch_add(1);
                                if (idx >= dirty_list.size()) break;
                                run_bucket(dirty_list[idx]);
                            }
                        });
                    }
                    for (auto& th : threads) th.join();
                    if (merge_err.load() != 0) return merge_err.load();
                }
                auto am_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t_am0).count();
                std::ofstream(bucket_ver_file) << "2\n";
                std::cout << "[spinel] D8 APP MERGE (" << dirty_list.size() << "/" << NUM_BUCKETS
                          << " buckets -> app-dex/) exit=0 in " << am_ms << " ms\n";
            } else {
                std::ofstream(bucket_ver_file) << "2\n";
                std::cout << "[spinel] D8 APP MERGE: up-to-date\n";
            }
            } // end !app_dex_fast_ok

            // 3. Tier 1: Pre-dex third-party JARs & compiled sibling modules -> cached deps-dex/ (0 ms on warm edits!)
            bool do_predex = predex_deps || !no_predex_deps;
            if (do_predex) {
                fs::create_directories(dex_cache_dir);
                fs::create_directories(deps_dex_dir);
                std::vector<fs::path> dep_dex_zips;
                // Dynamic DEX classpath: prefer resolved runtime artifacts
                // (full AARs) over compile "-api.jar" stubs, then append any
                // compile-only entries not already represented.
                std::vector<std::string> dex_cp;
                std::set<std::string> dex_seen, dex_keys;
                auto add_dex_entry = [&](const std::string& entry) {
                    // Derive artifact_key from the original entry path BEFORE unpacking .aar
                    // into aar-cache/<hash>.jar, so runtime .aar and compile classes.jar dedup cleanly.
                    std::string key = artifact_key(entry);
                    std::string mapped = entry;
                    if (spinel::ends_with_ci(mapped, ".aar") && fs::is_regular_file(mapped)) {
                        fs::path aar_cache = default_cache_root() / "aar-cache";
                        fs::create_directories(aar_cache);
                        std::string akey = spinel::hash_str_hex(mapped + "|" + file_stat_sig(fs::path(mapped)));
                        fs::path unpacked = aar_cache / (akey + ".jar");
                        if (!fs::is_regular_file(unpacked) && require_worker()) {
                            worker_rpc(port, "UNPACK_AAR", {"AAR=" + mapped, "OUT=" + unpacked.string()}, true);
                        }
                        if (!fs::is_regular_file(unpacked)) return;
                        mapped = unpacked.string();
                    }
                    if (key != "android" && key != "core-lambda-stubs" && key != "R" &&
                        dex_seen.insert(mapped).second && dex_keys.insert(key).second && fs::exists(mapped)) {
                        dex_cp.push_back(mapped);
                    }
                };
                for (const auto& entry : mods.at(dex_module).runtime_classpath) add_dex_entry(entry);
                if (mod_typed_cp.count(dex_module)) {
                    for (const auto& ce : mod_typed_cp[dex_module].dex_candidates()) add_dex_entry(ce.path);
                } else {
                    for (const auto& entry : mod_final_cp[dex_module]) add_dex_entry(entry);
                }
                int cache_hits = 0;
                std::atomic<int> cache_misses{0};
                long predex_ms = 0;
                struct PredexJob {
                    size_t slot;
                    bool is_sibling;
                    fs::path src_path;
                    fs::path tmp_zip;
                    fs::path final_zip;
                    std::string label;
                };
                std::vector<fs::path> dep_slots(dex_cp.size());
                std::vector<PredexJob> predex_jobs;
                for (size_t i = 0; i < dex_cp.size(); ++i) {
                    const auto& cp_entry = dex_cp[i];
                    fs::path p(cp_entry);
                    if (!fs::exists(p)) continue;
                    if (fs::is_regular_file(p) && p.extension() == ".jar") {
                        std::string fname = p.filename().string();
                        if (fname == "android.jar" || fname == "core-lambda-stubs.jar" || fname == "optional.jar" ||
                            fname == "r-classes.jar") continue;
                        std::string extra_tag = (fname != "R.jar") ? "|noR2" : "";
                        std::string key = spinel::hash_str_hex(cp_entry + "|" + file_stat_sig(p) + "|" + min_sdk + extra_tag);
                        fs::path cached_zip = dex_cache_dir / (key + ".dex.zip");
                        if (fs::is_regular_file(cached_zip)) {
                            cache_hits++;
                            dep_slots[i] = cached_zip;
                        } else {
                            predex_jobs.push_back({i, false, p, dex_cache_dir / (key + ".tmp.zip"), cached_zip, fname});
                        }
                    } else if (fs::is_directory(p)) {
                        fs::path dep_zip = p.parent_path() / "dep.dex.zip";
                        fs::path dep_man = p.parent_path() / "files.manifest";
                        bool needs_dex = !fs::is_regular_file(dep_zip);
                        if (!needs_dex && fs::is_regular_file(dep_man)) {
                            std::error_code ec;
                            if (fs::last_write_time(dep_man, ec) > fs::last_write_time(dep_zip, ec)) needs_dex = true;
                        }
                        if (needs_dex) {
                            predex_jobs.push_back({i, true, p, p.parent_path() / "dep.dex.tmp.zip", dep_zip, p.string()});
                        } else {
                            dep_slots[i] = dep_zip;
                            cache_hits++;
                        }
                    }
                }
                if (!predex_jobs.empty()) {
                    if (!require_worker()) return 1;
                    auto t_pd0 = std::chrono::steady_clock::now();
                    std::atomic<size_t> next_job{0};
                    std::atomic<int> sibling_err{0};
                    std::mutex pd_mtx;
                    int predex_conc = std::min(4, std::max(1, max_parallel * 2));
                    predex_conc = std::min(predex_conc, static_cast<int>(predex_jobs.size()));
                    auto run_predex = [&](const PredexJob& job) {
                        std::vector<std::string> jreq = {
                            "MIN_API=" + min_sdk,
                            "MODE=INTERMEDIATE",
                            "OUT=" + job.tmp_zip.string(),
                            "PROG=" + job.src_path.string()
                        };
                        if (!android_jar.empty()) jreq.push_back("LIB=" + android_jar);
                        RpcResult jr = worker_rpc(port, "D8", jreq);
                        if (jr.code != 0 || !fs::is_regular_file(job.tmp_zip)) {
                            std::error_code ec;
                            fs::remove(job.tmp_zip, ec);
                            std::lock_guard<std::mutex> lk(pd_mtx);
                            if (job.is_sibling) {
                                std::cerr << "[spinel] ERROR: D8 failed for sibling module classes: " << job.label << "\n";
                                int expected = 0;
                                sibling_err.compare_exchange_strong(expected, (jr.code != 0) ? jr.code : 1);
                            } else {
                                std::cerr << "[spinel] WARNING: pre-dex failed for " << job.label << "\n";
                            }
                            return;
                        }
                        std::error_code ec;
                        fs::rename(job.tmp_zip, job.final_zip, ec);
                        if (ec) {
                            fs::remove(job.final_zip, ec);
                            ec.clear();
                            fs::rename(job.tmp_zip, job.final_zip, ec);
                        }
                        if (!ec && fs::is_regular_file(job.final_zip)) {
                            dep_slots[job.slot] = job.final_zip;
                            int done_cnt = ++cache_misses;
                            if ((done_cnt % 25) == 0 || done_cnt == static_cast<int>(predex_jobs.size())) {
                                std::lock_guard<std::mutex> lk(pd_mtx);
                                std::cout << "[spinel] PRE-DEX progress " << done_cnt << "/" << predex_jobs.size()
                                          << " newly dexed (hits=" << cache_hits << ")\n" << std::flush;
                            }
                        } else if (job.is_sibling) {
                            std::lock_guard<std::mutex> lk(pd_mtx);
                            std::cerr << "[spinel] ERROR: failed to finalize sibling dep.dex.zip for " << job.label << "\n";
                            int expected = 0;
                            sibling_err.compare_exchange_strong(expected, 1);
                        }
                    };
                    if (predex_conc <= 1) {
                        for (const auto& job : predex_jobs) {
                            if (sibling_err.load() != 0) break;
                            run_predex(job);
                        }
                    } else {
                        std::vector<std::thread> threads;
                        threads.reserve(predex_conc);
                        for (int t = 0; t < predex_conc; ++t) {
                            threads.emplace_back([&]() {
                                while (sibling_err.load() == 0) {
                                    size_t idx = next_job.fetch_add(1);
                                    if (idx >= predex_jobs.size()) break;
                                    run_predex(predex_jobs[idx]);
                                }
                            });
                        }
                        for (auto& th : threads) th.join();
                    }
                    predex_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t_pd0).count();
                    if (sibling_err.load() != 0) return sibling_err.load();
                }
                for (const auto& dz : dep_slots) {
                    if (!dz.empty()) dep_dex_zips.push_back(dz);
                }
                if (cache_hits > 0 || cache_misses.load() > 0) {
                    std::cout << "[spinel] PRE-DEX CACHE: " << cache_hits << " hits, "
                              << cache_misses.load() << " newly dexed in " << predex_ms << " ms\n";
                }

                // Check if deps-dex/ is already merged for this exact set of dep_dex_zips
                std::vector<std::string> dep_sigs;
                for (const auto& dz : dep_dex_zips) dep_sigs.push_back(dz.string() + "|" + file_stat_sig(dz));
                std::string deps_hash = spinel::hash_vec_hex(dep_sigs);
                auto prev_deps_man = fs::exists(deps_dex_manifest) ? spinel::load_manifest(deps_dex_manifest) : std::map<std::string, std::string>{};
                bool need_deps_merge = !dep_dex_zips.empty() &&
                                       (prev_deps_man["__DEPS__"] != deps_hash || !fs::is_regular_file(deps_dex_dir / "classes.dex"));
                if (need_deps_merge) {
                    if (!require_worker()) return 1;
                    for (const auto& e : fs::directory_iterator(deps_dex_dir)) {
                        if (e.is_regular_file() && e.path().extension() == ".dex") {
                            std::error_code ec;
                            fs::remove(e.path(), ec);
                        }
                    }
                    std::vector<std::string> dmreq = {
                        "MIN_API=" + min_sdk,
                        "MODE=MERGE",
                        "OUT=" + deps_dex_dir.string()
                    };
                    if (!android_jar.empty()) dmreq.push_back("LIB=" + android_jar);
                    for (const auto& dz : dep_dex_zips) dmreq.push_back("PROG=" + dz.string());
                    RpcResult dmr = worker_rpc(port, "D8", dmreq);
                    std::cout << "[spinel] D8 DEPS MERGE (" << dep_dex_zips.size()
                              << " dep dexes -> deps-dex/) exit=" << dmr.code << " in " << dmr.worker_ms << " ms\n";
                    if (dmr.code != 0) return dmr.code;
                    spinel::save_manifest(deps_dex_manifest, {{"__DEPS__", deps_hash}});
                } else if (!dep_dex_zips.empty()) {
                    std::cout << "[spinel] D8 DEPS MERGE: up-to-date (cached)\n";
                }
                if (fs::is_regular_file(deps_dex_dir / "classes.dex")) {
                    apk_dex_dirs.push_back(deps_dex_dir);
                }
            }
        }

        // Phase 4: Dynamic APK input discovery + incremental AAPT2 + incremental NDK/CMake
        bool aapt2_changed = false;
        bool ndk_changed = false;
        if (auto_apk || !out_apk.empty() || !apk_res.empty() || use_aapt2 || use_ndk) {
            if (apk_res.empty() && !use_aapt2) apk_res = discover_apk_res(am.build_dir, variant);
            if ((apk_res.empty() || use_aapt2) && !am.manifest_file.empty() && !am.res_dirs.empty()) {
                auto ar = spinel::run_incremental_aapt2(build_tools, android_jar, am.manifest_file, am.res_dirs, out_dir / am.safe);
                if (ar.ok) {
                    apk_res = ar.ap_file;
                    aapt2_changed = ar.changed;
                }
            }
            if (so_dirs.empty() && !use_ndk) discover_native_libs(am.build_dir, variant, abi, so_dirs);
            if (abi.empty()) abi = "arm64-v8a";
            // Dynamic native dependency scan: collect CMake projects from the
            // APK module and all transitive module deps, and
            // rebuild when native sources are newer than cached .so files.
            std::set<std::string> apk_mods;
            collect_transitive_deps(dex_module, mods, apk_mods);
            std::map<std::string, std::string> cmake_owners;
            for (const auto& mp : apk_mods) {
                auto mit = mods.find(mp);
                if (mit == mods.end() || mit->second.cmake_path.empty()) continue;
                cmake_owners[mit->second.cmake_path] = mit->second.safe;
            }
            // Prepend any previously built Spinel NDK output dirs so subsequent Kotlin-only
            // `spinel apk` runs keep packing Spinel's freshly built .so files instead of
            // falling back to older Gradle merged_native_libs.
            {
                std::vector<std::string> spinel_so_dirs;
                for (const auto& [_cf, safe] : cmake_owners) {
                    fs::path n_dir = out_dir / safe / "native" / abi;
                    if (fs::is_directory(n_dir)) spinel_so_dirs.push_back(n_dir.string());
                }
                if (!spinel_so_dirs.empty()) {
                    std::vector<std::string> combined = spinel_so_dirs;
                    for (const auto& sd : so_dirs) {
                        if (std::find(combined.begin(), combined.end(), sd) == combined.end()) combined.push_back(sd);
                    }
                    so_dirs = std::move(combined);
                }
            }
            bool native_dirty = use_ndk;
            for (const auto& [cf, safe] : cmake_owners) {
                fs::path n_dir = out_dir / safe / "native" / abi;
                std::vector<std::string> check_dirs = fs::is_directory(n_dir)
                    ? std::vector<std::string>{n_dir.string()}
                    : so_dirs;
                if (native_sources_newer(cf, check_dirs)) { native_dirty = true; break; }
            }
            if (native_dirty && !cmake_owners.empty()) {
                std::vector<std::string> fresh_so_dirs;
                for (const auto& [cf, safe] : cmake_owners) {
                    auto nr = spinel::run_incremental_ndk(sdk_dir, cf, abi, min_sdk, out_dir / safe);
                    if (nr.ok) {
                        ndk_changed = ndk_changed || nr.changed;
                        if (!nr.so_dir.empty()) fresh_so_dirs.push_back(nr.so_dir);
                    }
                }
                if (!fresh_so_dirs.empty()) {
                    // PACKAGE_APK keeps the first SO_DIR entry per library, so
                    // freshly built .so must precede cached merged_native_libs.
                    std::vector<std::string> combined = fresh_so_dirs;
                    for (const auto& sd : so_dirs) {
                        if (std::find(combined.begin(), combined.end(), sd) == combined.end()) combined.push_back(sd);
                    }
                    so_dirs = std::move(combined);
                }
            }
            if (assets_dirs.empty()) {
                discover_assets_dirs(am.dir, am.build_dir, variant, assets_dirs);
                if (assets_dirs.empty()) assets_dirs = am.assets_dirs;
            }
            if (out_apk.empty()) out_apk = (out_dir / am.safe / (am.safe + "-" + variant + ".apk")).string();
        }

        if (!apk_res.empty() && !out_apk.empty()) {
            if (build_tools.empty()) {
                std::cerr << "[spinel] ERROR: --build-tools not set and ANDROID_HOME/build-tools not found.\n";
                return 2;
            }

            // Skip repackaging/signing on no-op when out_apk is already newer than all DEX + resources
            bool need_package = force_repackage || compiled_cnt > 0 || aapt2_changed || ndk_changed || !fs::is_regular_file(out_apk);
            if (!need_package) {
                std::error_code ec;
                auto apk_time = fs::last_write_time(out_apk, ec);
                if (!ec) {
                    if (fs::last_write_time(apk_res, ec) > apk_time) need_package = true;
                    for (const auto& dd : apk_dex_dirs) {
                        if (!fs::is_directory(dd)) continue;
                        for (const auto& e : fs::directory_iterator(dd)) {
                            if (e.is_regular_file() && e.path().extension() == ".dex" &&
                                fs::last_write_time(e.path(), ec) > apk_time) {
                                need_package = true;
                                break;
                            }
                        }
                        if (need_package) break;
                    }
                    if (!need_package) {
                        for (const auto& sd : so_dirs) {
                            if (!fs::is_directory(sd)) continue;
                            for (const auto& e : fs::recursive_directory_iterator(sd, ec)) {
                                if (!ec && e.is_regular_file(ec) && e.path().extension() == ".so" &&
                                    fs::last_write_time(e.path(), ec) > apk_time) {
                                    need_package = true;
                                    break;
                                }
                            }
                            if (need_package) break;
                        }
                    }
                }
            }

            if (!need_package) {
                std::cout << "[spinel] APK up-to-date -> " << out_apk << "\n";
            } else {
                if (!require_worker()) return 1;
                fs::path unsigned_apk = out_dir / am.safe / "unsigned.apk";
                fs::path aligned_apk = out_dir / am.safe / "aligned.apk";
                std::vector<std::string> preq = {
                    "RES=" + apk_res,
                    "OUT=" + unsigned_apk.string(),
                    "ABI=" + abi
                };
                if (compress_dex) preq.push_back("COMPRESS_DEX=1");
                for (const auto& dd : apk_dex_dirs) preq.push_back("DEX_DIR=" + dd.string());
                for (const auto& sd : so_dirs) preq.push_back("SO_DIR=" + sd);
                for (const auto& ad : assets_dirs) preq.push_back("ASSETS_DIR=" + ad);

                // Discover Java resources (META-INF/services/*, *.kotlin_builtins, etc.)
                // Prefer AGP's merged_java_res/<variant>/.../out; fall back to dependency JARs on clean clones.
                std::vector<std::string> java_res_jars;
                {
                    std::error_code ec;
                    fs::path mjr = fs::path(am.build_dir) / "intermediates" / "merged_java_res" / variant;
                    if (fs::is_directory(mjr, ec)) {
                        for (const auto& e : fs::recursive_directory_iterator(mjr, ec)) {
                            if (e.is_regular_file(ec) && (e.path().filename() == "out" || e.path().extension() == ".jar")) {
                                java_res_jars.push_back(e.path().string());
                            }
                        }
                    }
                    if (java_res_jars.empty()) {
                        std::set<std::string> jr_seen;
                        auto add_jr = [&](const std::string& p) {
                            if (spinel::ends_with_ci(p, ".jar") && fs::is_regular_file(p, ec) && jr_seen.insert(p).second) {
                                java_res_jars.push_back(p);
                            }
                        };
                        for (const auto& e : am.runtime_classpath) add_jr(e);
                        for (const auto& e : mod_final_cp[dex_module]) add_jr(e);
                    }
                }
                for (const auto& jr : java_res_jars) preq.push_back("JAVA_RES_JAR=" + jr);

                RpcResult pr = worker_rpc(port, "PACKAGE_APK", preq);
                std::cout << "[spinel] PACKAGE_APK exit=" << pr.code << " in " << pr.worker_ms << " ms\n";
                if (pr.code != 0) return pr.code;

#ifdef _WIN32
                std::string zipalign_bin = (fs::path(build_tools) / "zipalign.exe").string();
                std::string apksigner_bin = (fs::path(build_tools) / "apksigner.bat").string();
#else
                std::string zipalign_bin = (fs::path(build_tools) / "zipalign").string();
                std::string apksigner_bin = (fs::path(build_tools) / "apksigner").string();
#endif
                auto t_za0 = std::chrono::steady_clock::now();
                int zrc = spinel::run_process(zipalign_bin, {"-f", "-p", "4", unsigned_apk.string(), aligned_apk.string()});
                auto za_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_za0).count();
                std::cout << "[spinel] ZIPALIGN exit=" << zrc << " in " << za_ms << " ms\n";
                {
                    std::error_code rm_ec;
                    fs::remove(unsigned_apk, rm_ec);
                }
                if (zrc != 0) {
                    std::error_code rm_ec;
                    fs::remove(aligned_apk, rm_ec);
                    return zrc;
                }

                fs::path out_apk_path(out_apk);
                if (out_apk_path.has_parent_path()) fs::create_directories(out_apk_path.parent_path());
                fs::path out_apk_tmp = out_apk_path;
                out_apk_tmp += ".tmp";

                if (!keystore.empty() && !no_sign) {
                    // Try fast in-process apksig inside SpinelWorker first; fallback to apksigner CLI
                    std::vector<std::string> sign_req = {
                        "KS=" + keystore,
                        "KS_PASS=" + ks_pass,
                        "KEY_PASS=" + key_pass,
                        "IN=" + aligned_apk.string(),
                        "OUT=" + out_apk_tmp.string()
                    };
                    if (!min_sdk.empty()) sign_req.push_back("MIN_SDK=" + min_sdk);
                    RpcResult sr = worker_rpc(port, "SIGN_APK", sign_req, /*quiet=*/true);
                    if (sr.code == 0) {
                        std::cout << "[spinel] SIGN_APK (in-process) exit=0 in " << sr.worker_ms << " ms\n";
                    } else {
                        auto t_sg0 = std::chrono::steady_clock::now();
                        std::vector<std::string> cli_args = {
                            "sign", "--ks", keystore,
                            "--ks-pass", ks_pass,
                            "--key-pass", key_pass
                        };
                        if (!min_sdk.empty()) {
                            cli_args.push_back("--min-sdk-version");
                            cli_args.push_back(min_sdk);
                            try {
                                if (std::stoi(min_sdk) >= 24) {
                                    cli_args.push_back("--v1-signing-enabled");
                                    cli_args.push_back("false");
                                }
                            } catch (...) {}
                        }
                        cli_args.push_back("--out");
                        cli_args.push_back(out_apk_tmp.string());
                        cli_args.push_back(aligned_apk.string());
                        int src = spinel::run_process(apksigner_bin, cli_args);
                        auto sg_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_sg0).count();
                        std::cout << "[spinel] APKSIGNER exit=" << src << " in " << sg_ms << " ms\n";
                        if (src != 0) {
                            std::error_code rm_ec;
                            fs::remove(out_apk_tmp, rm_ec);
                            fs::remove(aligned_apk, rm_ec);
                            return src;
                        }
                    }
                    std::error_code mv_ec;
                    fs::rename(out_apk_tmp, out_apk_path, mv_ec);
                    if (mv_ec) {
                        fs::remove(out_apk_path, mv_ec);
                        mv_ec.clear();
                        fs::rename(out_apk_tmp, out_apk_path, mv_ec);
                    }
                    if (mv_ec) {
                        std::cerr << "[spinel] ERROR finalizing signed APK to " << out_apk << ": " << mv_ec.message() << "\n";
                        fs::remove(out_apk_tmp, mv_ec);
                        fs::remove(aligned_apk, mv_ec);
                        return 1;
                    }
                    {
                        std::error_code rm_ec;
                        fs::remove(aligned_apk, rm_ec);
                    }
                } else {
                    std::error_code ec;
                    fs::rename(aligned_apk, out_apk_path, ec);
                    if (ec) {
                        fs::remove(out_apk_path, ec);
                        ec.clear();
                        fs::rename(aligned_apk, out_apk_path, ec);
                    }
                    if (ec) {
                        fs::copy_file(aligned_apk, out_apk_path, fs::copy_options::overwrite_existing, ec);
                        if (ec) {
                            std::cerr << "[spinel] ERROR writing unsigned aligned APK to " << out_apk << ": " << ec.message() << "\n";
                            return 1;
                        }
                        std::error_code rm_ec;
                        fs::remove(aligned_apk, rm_ec);
                    }
                    std::cout << "[spinel] Wrote unsigned aligned APK -> " << out_apk << "\n";
                }
            }

            if (do_install) {
                std::string adb_bin = "adb";
                if (!sdk_dir.empty()) {
#ifdef _WIN32
                    fs::path cand = fs::path(sdk_dir) / "platform-tools" / "adb.exe";
#else
                    fs::path cand = fs::path(sdk_dir) / "platform-tools" / "adb";
#endif
                    if (fs::is_regular_file(cand)) adb_bin = cand.string();
                }
                auto t_adb0 = std::chrono::steady_clock::now();
                int arc = spinel::run_process(adb_bin, {"install", "-r", out_apk});
                auto adb_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_adb0).count();
                std::cout << "[spinel] ADB INSTALL exit=" << arc << " in " << adb_ms << " ms\n";
                if (arc != 0) return arc;

                if (do_launch) {
                    std::string app_id = !am.application_id.empty() ? am.application_id : am.ns;
                    if (!app_id.empty()) {
                        spinel::run_process(adb_bin, {"shell", "monkey", "-p", app_id, "-c", "android.intent.category.LAUNCHER", "1"});
                    }
                }
            }
        }
    }

    // Unit tests (`spinel test` — equivalent to Gradle's testDebugUnitTest, JUnit 4 + JUnit 5)
    if (run_tests) {
        fs::path runner_dir = spinel::ensure_test_runner_compiled(get_exe_dir(), default_cache_root());
        if (runner_dir.empty()) {
            std::cerr << "[spinel] ERROR: SpinelTestRunner.class / SpinelTestRunner.java not found.\n";
            return 1;
        }
        int test_mods_run = 0;
        int test_failures = 0;
        for (const auto& mp : topo.order) {
            if (!only_module.empty() && mp != only_module) continue;
            const Module& m = mods.at(mp);
            if (m.test_sources.empty()) continue;

            fs::path mod_out = out_dir / m.safe;
            fs::path test_classes = mod_out / "test-classes";
            fs::path test_ic = mod_out / "test-ic";
            fs::path test_man = mod_out / "test-files.manifest";
            fs::create_directories(mod_out);

            // Build test compile classpath (own classes + compiled deps + extracted testClasspath)
            std::vector<std::string> tcp;
            std::set<std::string> seen_tcp;
            auto add_cp = [&](const std::string& p) {
                if (seen_tcp.insert(p).second && fs::exists(p)) tcp.push_back(p);
            };
            add_cp((mod_out / "classes").string());
            for (const auto& d_path : m.deps) {
                if (mods.count(d_path)) add_cp((out_dir / mods.at(d_path).safe / "classes").string());
            }
            for (const auto& entry : m.test_classpath) {
                std::string mapped = entry;
                for (const auto& [d_dir, d_path] : dir_to_mod) {
                    if (spinel::path_starts_with_dir(entry, d_dir)) {
                        fs::path dep_cls = out_dir / mods.at(d_path).safe / "classes";
                        if (fs::exists(dep_cls) &&
                            (entry.find("compile_library_classes_jar") != std::string::npos ||
                             entry.find("kotlin-classes") != std::string::npos ||
                             entry.find("classes") != std::string::npos)) {
                            mapped = dep_cls.string();
                        }
                        break;
                    }
                }
                add_cp(mapped);
            }

            // Incremental hash diff on test_sources
            bool has_prev = fs::exists(test_man) && fs::exists(test_classes) && fs::exists(test_ic);
            auto prev_tman = has_prev ? spinel::load_manifest(test_man) : std::map<std::string, std::string>{};
            std::map<std::string, std::string> curr_tman;
            curr_tman["__CONFIG__"] = spinel::hash_vec_hex(tcp) + ":" + spinel::hash_vec_hex(m.test_args);
            std::vector<std::string> t_java;
            bool has_t_kt = false;
            for (const auto& s : m.test_sources) {
                auto it = prev_tman.find(s);
                curr_tman[s] = spinel::fast_hash_file(s, it == prev_tman.end() ? "" : it->second);
                if (spinel::ends_with_ci(s, ".kt")) has_t_kt = true;
                if (spinel::ends_with_ci(s, ".java")) t_java.push_back(s);
            }
            std::vector<std::string> t_mod, t_rem;
            bool t_cfg_chg = !has_prev || (prev_tman["__CONFIG__"] != curr_tman["__CONFIG__"]);
            if (!t_cfg_chg) {
                for (const auto& [k, v] : curr_tman) {
                    if (k == "__CONFIG__") continue;
                    auto it = prev_tman.find(k);
                    if (it == prev_tman.end() || spinel::entry_content_hash(it->second) != spinel::entry_content_hash(v))
                        t_mod.push_back(k);
                }
                for (const auto& [k, _] : prev_tman) {
                    if (k != "__CONFIG__" && !curr_tman.count(k)) t_rem.push_back(k);
                }
            }

            if (t_cfg_chg || !t_mod.empty() || !t_rem.empty()) {
                if (!require_worker()) return 1;
                std::ostringstream tcp_joined;
                for (size_t i = 0; i < tcp.size(); ++i) {
                    if (i) tcp_joined << CP_SEP;
                    tcp_joined << tcp[i];
                }
                long t_kt_ms = 0;
                if (has_t_kt) {
                    std::vector<std::string> req;
                    req.push_back("DEST=" + test_classes.string());
                    req.push_back("IC_DIR=" + test_ic.string());
                    req.push_back(std::string("MODE=") + (t_cfg_chg ? "CLEAN" : "INC"));
                    for (const auto& s : m.test_sources) req.push_back("SRC=" + s);
                    for (const auto& s : t_mod) req.push_back("MOD=" + s);
                    for (const auto& s : t_rem) req.push_back("REM=" + s);
                    bool has_xp = false;
                    for (size_t i = 0; i < m.test_args.size(); ++i) {
                        if (m.test_args[i] == "-d" && i + 1 < m.test_args.size()) { i++; continue; }
                        if (m.test_args[i] == "-no-jdk") continue;
                        if (m.test_args[i].rfind("-Xfriend-paths=", 0) == 0) continue;
                        if (m.test_args[i].rfind("-Xplugin=", 0) == 0) has_xp = true;
                        req.push_back("ARG=" + m.test_args[i]);
                    }
                    req.push_back("ARG=-Xfriend-paths=" + (mod_out / "classes").string());
                    req.push_back("ARG=-classpath");
                    req.push_back("ARG=" + tcp_joined.str());
                    req.push_back("ARG=-Xuse-fast-jar-file-system");
                    req.push_back("ARG=-Xbackend-threads=" + std::to_string(host.backend_threads));
                    if (!has_xp && !m.test_plugin_classpath.empty()) {
                        std::set<std::string> sp;
                        std::ostringstream ps;
                        bool first = true;
                        for (const auto& pj : m.test_plugin_classpath) {
                            if (sp.insert(pj).second) { if (!first) ps << ","; ps << pj; first = false; }
                        }
                        req.push_back("ARG=-Xplugin=" + ps.str());
                    }
                    RpcResult bta = worker_rpc(port, "BTA_COMPILE", req);
                    t_kt_ms = bta.worker_ms;
                    if (bta.code != 0) {
                        std::cerr << "[spinel] FAILED test compile " << m.path << " (exit=" << bta.code << ")\n";
                        return bta.code;
                    }
                } else {
                    fs::create_directories(test_classes);
                    fs::create_directories(test_ic);
                }
                long t_j_ms = 0;
                if (!t_java.empty()) {
                    std::vector<std::string> jreq = {
                        test_classes.string(),
                        test_classes.string() + CP_SEP + tcp_joined.str(),
                        jvm_target
                    };
                    for (const auto& j : t_java) jreq.push_back(j);
                    RpcResult jr = worker_rpc(port, "JAVAC", jreq);
                    t_j_ms = jr.worker_ms;
                    if (jr.code != 0) return jr.code;
                }
                spinel::save_manifest(test_man, curr_tman);
                std::cout << "  [OK] " << m.path << ":test ("
                          << (t_cfg_chg ? "CLEAN" : ("INC " + std::to_string(t_mod.size()) + " mod"))
                          << ") in " << (t_kt_ms + t_j_ms) << " ms\n";
            }

            // Assemble test runtime classpath and launch SpinelTestRunner via Java @argfile (no 32KB cmdline limit)
            std::vector<std::string> rcp;
            std::set<std::string> seen_r;
            auto add_r = [&](const std::string& p) {
                if (seen_r.insert(p).second && fs::exists(p)) rcp.push_back(p);
            };
            add_r(runner_dir.string());
            add_r(test_classes.string());
            add_r((mod_out / "classes").string());
            for (const auto& d_path : m.deps) {
                if (mods.count(d_path)) add_r((out_dir / mods.at(d_path).safe / "classes").string());
            }
            for (const auto& e : m.test_runtime_classpath) add_r(e);
            for (const auto& e : tcp) add_r(e);

            std::ostringstream rcp_str;
            for (size_t i = 0; i < rcp.size(); ++i) {
                if (i) rcp_str << CP_SEP;
                rcp_str << rcp[i];
            }

            auto fwd = [](std::string s) {
                for (char& c : s) if (c == '\\') c = '/';
                return s;
            };
            fs::path argfile = mod_out / "test-java.args";
            {
                std::ofstream af(argfile, std::ios::trunc);
                af << "-cp\n\"" << fwd(rcp_str.str()) << "\"\n";
                af << "SpinelTestRunner\n";
                af << "\"" << fwd(test_classes.string()) << "\"\n";
                if (!test_filter.empty()) {
                    af << "--filter\n\"" << test_filter << "\"\n";
                }
            }
            std::cout << "[spinel] Running unit tests for " << m.path << "...\n";
            int trc = spinel::run_process("java", {"@" + argfile.string()}, false);
            test_mods_run++;
            if (trc != 0) test_failures++;
        }
        if (test_mods_run == 0) {
            std::cerr << "[spinel] ERROR: No unit test sources found" << (only_module.empty() ? "" : (" in " + only_module)) << ".\n";
            test_failures++;
        }
        auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t_total0).count();
        std::cout << "[spinel] TEST TOTAL WALL TIME: " << total_ms << " ms\n";
#ifdef _WIN32
        WSACleanup();
#endif
        return (test_failures > 0) ? 1 : 0;
    }

    // Fast in-process bytecode linkage check (`spinel check [module]`)
    if (run_check) {
        if (!require_worker()) return 1;
        std::string target = !only_module.empty() ? only_module : ":desktop:app";
        if (!mods.count(target)) {
            std::cerr << "[spinel] ERROR: module '" << target << "' not found in graph.\n";
            return 2;
        }
        const Module& cm = mods.at(target);
        bool has_resolved_stubs = !cm.stubs_output_jar.empty() && fs::is_regular_file(cm.stubs_output_jar);
        std::set<std::string> grafted_shims;
        if (has_resolved_stubs) {
            grafted_shims.insert(cm.stubs_shim_modules.begin(), cm.stubs_shim_modules.end());
        }
        std::vector<std::string> req;
        fs::path self_cls = out_dir / cm.safe / "classes";
        if (fs::is_directory(self_cls)) req.push_back("SCAN=" + self_cls.string());
        for (const auto& d : cm.deps) {
            if (mods.count(d) && !grafted_shims.count(d)) {
                fs::path dc = out_dir / mods.at(d).safe / "classes";
                if (fs::is_directory(dc)) req.push_back("SCAN=" + dc.string());
            }
        }
        std::set<std::string> seen_chk_cp;
        if (has_resolved_stubs && seen_chk_cp.insert(spinel::normalize_path_cmp(cm.stubs_output_jar)).second) {
            req.push_back("CP=" + cm.stubs_output_jar);
        }
        const auto& cp_src = !cm.runtime_classpath.empty() ? cm.runtime_classpath : mod_final_cp[target];
        for (const auto& e : cp_src) {
            if (seen_chk_cp.insert(spinel::normalize_path_cmp(e)).second) req.push_back("CP=" + e);
        }
        for (const auto& p : check_prefixes) req.push_back("PREFIX=" + p);
        RpcResult cr = worker_rpc(port, "CHECK_LINKAGE", req);
        if (verbose) {
            std::cout << "[spinel] CHECK_LINKAGE (" << target << ") " << cr.header_line << "\n";
        } else {
            std::cout << "[spinel] Linkage check (" << target << "): " << (cr.code == 0 ? "OK" : "MISSING REFS")
                      << " (" << cr.worker_ms << " ms)\n";
        }
#ifdef _WIN32
        WSACleanup();
#endif
        return cr.code;
    }

    // In-process R8 shrinking (`spinel r8 [module] --r8-mode DEX|CLASSFILE --pg-conf ...`)
    if (run_r8) {
        if (!require_worker()) return 1;
        std::string target = !only_module.empty() ? only_module : ":app";
        if (!mods.count(target)) {
            std::cerr << "[spinel] ERROR: module '" << target << "' not found in graph.\n";
            return 2;
        }
        const Module& rm = mods.at(target);
        std::string mode_up = r8_mode;
        for (char& c : mode_up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        fs::path out_p = !r8_out.empty() ? fs::path(r8_out)
                       : (mode_up == "CLASSFILE" ? (out_dir / rm.safe / (rm.safe + "-shrunk.jar"))
                                                 : (out_dir / rm.safe / "r8-dex"));
        std::vector<std::string> req = {
            "MODE=" + mode_up,
            "MIN_API=" + min_sdk,
            "OUT=" + out_p.string()
        };
        if (mode_up != "CLASSFILE" && !android_jar.empty()) req.push_back("LIB=" + android_jar);
        fs::path self_cls = out_dir / rm.safe / "classes";
        if (fs::is_directory(self_cls)) req.push_back("PROG=" + self_cls.string());
        for (const auto& d : rm.deps) {
            if (mods.count(d)) {
                fs::path dc = out_dir / mods.at(d).safe / "classes";
                if (fs::is_directory(dc)) req.push_back("PROG=" + dc.string());
            }
        }
        for (const auto& pg : pg_confs) req.push_back("PG_CONF=" + pg);
        RpcResult rr = worker_rpc(port, "R8", req);
        std::cout << "[spinel] R8 (" << mode_up << " -> " << out_p.string() << ") exit="
                  << rr.code << " in " << rr.worker_ms << " ms\n";
#ifdef _WIN32
        WSACleanup();
#endif
        return rr.code;
    }

    // Desktop distribution packaging (`spinel package [module] [--strip-natives] [--jlink-modules ...] [--zip ...]`)
    if (run_package) {
        if (!require_worker()) return 1;
        std::string target = !only_module.empty() ? only_module : ":desktop:app";
        if (!mods.count(target)) {
            std::cerr << "[spinel] ERROR: module '" << target << "' not found in graph.\n";
            return 2;
        }
        const Module& pm = mods.at(target);
        fs::path dist_dir = fs::path(pm.dir) / "build" / "dist";
        fs::path zip_out = !dist_zip.empty() ? fs::path(dist_zip) : (fs::path(pm.dir) / "build" / (pm.safe + "-dist.zip"));
        fs::create_directories(dist_dir);

        // First-time host CMake configure + build when native-build/CMakeLists.txt exists and build/native-libs is missing
        spinel::ensure_host_cmake_built(fs::path(pm.dir), sdk_dir, default_cache_root(), verbose);

        // Generic named-configuration resolver (cached per packaging run; supports Ivy repos + offline reuse)
        std::map<std::string, std::vector<std::string>> resolved_named_cfgs;
        auto resolve_named_cfg = [&](const std::string& cfg_name) -> const std::vector<std::string>& {
            auto it = resolved_named_cfgs.find(cfg_name);
            if (it != resolved_named_cfgs.end()) return it->second;
            auto& out_files = resolved_named_cfgs[cfg_name];
            if (!native_proj.modules.count(target)) return out_files;
            const auto& plm = native_proj.modules.at(target);
            auto ncit = plm.named_configs.find(cfg_name);
            if (ncit == plm.named_configs.end() || ncit->second.deps.empty()) return out_files;
            const auto& nc = ncit->second;
            std::vector<std::string> nreq = {
                "SPINEL_HOME=" + default_cache_root().string(),
                "PLATFORM=jvm",
                "SCOPE=runtime"
            };
            if (offline) nreq.push_back("OFFLINE=1");
            for (const auto& r : native_proj.repos) if (!r.url.empty()) nreq.push_back("REPO=" + r.url);
            for (const auto& ir : native_proj.ivy_repos) nreq.push_back("REPO=" + ir.wire_spec());
            for (const auto& dep : nc.deps) {
                nreq.push_back("DEP=" + dep + (nc.transitive ? "" : ";notrans"));
            }
            RpcResult nr = worker_rpc(port, "RESOLVE_DEPS", nreq, !verbose);
            if (nr.code == 0) out_files = nr.files;
            return out_files;
        };

        // Run any archive-extraction Sync/Copy tasks (`zipTree` from named configs) before copying into dist/
        if (native_proj.modules.count(target)) {
            const auto& plm = native_proj.modules.at(target);
            for (const auto& zr : plm.zip_extracts) {
                std::error_code zec;
                if (fs::is_directory(zr.into_dir, zec) && !fs::is_empty(zr.into_dir, zec)) continue;
                const auto& zfiles = resolve_named_cfg(zr.config_name);
                for (const auto& zf : zfiles) {
                    if (!fs::is_regular_file(zf, zec)) continue;
                    std::vector<std::string> xreq = {
                        "ARCHIVE=" + zf,
                        "OUT=" + zr.into_dir
                    };
                    for (const auto& inc : zr.includes) xreq.push_back("INCLUDE=" + inc);
                    for (const auto& exc : zr.excludes) xreq.push_back("EXCLUDE=" + exc);
                    if (zr.flatten) xreq.push_back("FLATTEN=1");
                    if (!zr.rename_regex.empty()) xreq.push_back("RENAME=" + zr.rename_regex + "|" + zr.rename_repl);
                    RpcResult xr = worker_rpc(port, "EXTRACT_ZIP", xreq, !verbose);
                    if (verbose) {
                        std::cout << "[spinel] EXTRACT_ZIP (" << zr.task_name << " -> " << zr.into_dir << ") " << xr.header_line << "\n";
                    }
                }
            }
        }

        // Execute any Copy/prepareRelease rules parsed from build.gradle[.kts] (launcher .exe, native/, res/, jre/)
        bool has_dist_native = false;
        if (native_proj.modules.count(target)) {
            const auto& plm = native_proj.modules.at(target);
            for (const auto& rule : plm.copy_rules) {
                std::error_code ec;
                fs::path src_p(rule.from_path);
                if (!fs::exists(src_p, ec)) {
                    std::cerr << "[spinel] WARNING: copy source missing for '" << rule.task_name
                              << "': " << rule.from_path << "\n";
                    continue;
                }
                fs::path dst_base = rule.into_rel.empty() ? dist_dir : (dist_dir / rule.into_rel);
                if (rule.into_rel == "native") has_dist_native = true;
                fs::create_directories(dst_base, ec);
                if (fs::is_regular_file(src_p, ec)) {
                    fs::copy_file(src_p, dst_base / src_p.filename(), fs::copy_options::overwrite_existing, ec);
                } else if (fs::is_directory(src_p, ec)) {
                    for (const auto& e : fs::recursive_directory_iterator(src_p, ec)) {
                        if (ec || !e.is_regular_file(ec)) continue;
                        std::string rel = fs::relative(e.path(), src_p, ec).generic_string();
                        if (!passes_jar_filters(rel, rule.includes, rule.excludes)) continue;
                        fs::path dst_f = dst_base / rel;
                        fs::create_directories(dst_f.parent_path(), ec);
                        if (!fs::is_regular_file(dst_f, ec) || file_stat_sig(dst_f) != file_stat_sig(e.path())) {
                            fs::copy_file(e.path(), dst_f, fs::copy_options::overwrite_existing, ec);
                        }
                    }
                }
            }
        }
        // Generic native-libs fallback: if build/native-libs exists and wasn't copied by a CopySpec, mirror it cleanly
        {
            std::error_code ec;
            fs::path nl_dir = fs::path(pm.dir) / "build" / "native-libs";
            if (fs::is_directory(nl_dir, ec)) {
                fs::path dist_nat = dist_dir / "native";
                fs::create_directories(dist_nat, ec);
                for (const auto& e : fs::directory_iterator(nl_dir, ec)) {
                    if (ec || !e.is_regular_file(ec)) continue;
                    std::string ext = e.path().extension().string();
                    if (ext == ".exe") {
                        fs::copy_file(e.path(), dist_dir / e.path().filename(), fs::copy_options::overwrite_existing, ec);
                    } else if (ext == ".dll" || ext == ".so" || ext == ".dylib") {
                        fs::copy_file(e.path(), dist_nat / e.path().filename(), fs::copy_options::overwrite_existing, ec);
                        has_dist_native = true;
                    }
                }
            }
        }

        // Optional / script-declared jlink trimmed JRE (writes dist/jre when missing)
        std::string eff_jlink_mods = jlink_modules;
        if (eff_jlink_mods.empty() && native_proj.modules.count(target)) {
            eff_jlink_mods = native_proj.modules.at(target).jlink_modules;
        }
        if (!eff_jlink_mods.empty()) {
            fs::path jre_dir = dist_dir / "jre";
            if (!fs::is_directory(jre_dir)) {
                auto t_jl0 = std::chrono::steady_clock::now();
                int jrc = spinel::run_process("jlink", {
                    "--add-modules", eff_jlink_mods,
                    "--strip-debug", "--no-man-pages", "--no-header-files",
                    "--compress=zip-6",
                    "--output", jre_dir.string()
                }, false);
                if (jrc != 0) {
                    std::error_code jec;
                    fs::remove_all(jre_dir, jec);
                    jrc = spinel::run_process("jlink", {
                        "--add-modules", eff_jlink_mods,
                        "--strip-debug", "--no-man-pages", "--no-header-files",
                        "--compress=2",
                        "--output", jre_dir.string()
                    }, false);
                }
                auto jl_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t_jl0).count();
                std::cout << "[spinel] JLINK exit=" << jrc << " in " << jl_ms << " ms\n";
                if (jrc != 0) return jrc;
            }
        }

        // Generate portable launch script (uses relative %DIR%native / $DIR/native instead of hardcoded absolute paths)
        if (!pm.main_class.empty()) {
            std::vector<std::string> portable_args;
            for (const auto& ja : pm.run_jvm_args) {
                if (ja.rfind("-Djava.library.path=", 0) == 0 && has_dist_native) {
#ifdef _WIN32
                    portable_args.push_back("-Djava.library.path=%DIR%native");
#else
                    portable_args.push_back("-Djava.library.path=$DIR/native");
#endif
                } else {
                    portable_args.push_back(ja);
                }
            }
            if (has_dist_native) {
                bool has_lp = false;
                for (const auto& a : portable_args) if (a.rfind("-Djava.library.path=", 0) == 0) has_lp = true;
                if (!has_lp) {
#ifdef _WIN32
                    portable_args.push_back("-Djava.library.path=%DIR%native");
#else
                    portable_args.push_back("-Djava.library.path=$DIR/native");
#endif
                }
            }
#ifdef _WIN32
            fs::path launcher = dist_dir / (pm.safe + ".bat");
            std::ofstream lf(launcher, std::ios::trunc);
            lf << "@echo off\r\nsetlocal\r\nset \"DIR=%~dp0\"\r\n";
            if (has_dist_native) {
                lf << "set \"PATH=%DIR%native;%PATH%\"\r\n";
            }
            lf << "if exist \"%DIR%jre\\bin\\java.exe\" (set \"JAVA=%DIR%jre\\bin\\java.exe\") else if exist \"%DIR%runtime\\bin\\java.exe\" (set \"JAVA=%DIR%runtime\\bin\\java.exe\") else (set \"JAVA=java\")\r\n"
               << "\"%JAVA%\"";
            for (const auto& ja : portable_args) lf << " \"" << ja << "\"";
            lf << " -cp \"%DIR%lib-first\\*;%DIR%lib\\*\" " << pm.main_class << " %*\r\n";
#else
            fs::path launcher = dist_dir / (pm.safe + ".sh");
            std::ofstream lf(launcher, std::ios::trunc);
            lf << "#!/usr/bin/env bash\nDIR=\"$(cd \"$(dirname \"$0\")\" && pwd)\"\n";
            if (has_dist_native) {
                lf << "export LD_LIBRARY_PATH=\"$DIR/native:${LD_LIBRARY_PATH:-}\"\n"
                   << "export DYLD_LIBRARY_PATH=\"$DIR/native:${DYLD_LIBRARY_PATH:-}\"\n";
            }
            lf << "JAVA=\"java\"; [ -x \"$DIR/jre/bin/java\" ] && JAVA=\"$DIR/jre/bin/java\"; [ -x \"$DIR/runtime/bin/java\" ] && JAVA=\"$DIR/runtime/bin/java\"\n"
               << "exec \"$JAVA\"";
            for (const auto& ja : portable_args) lf << " \"" << ja << "\"";
            lf << " -cp \"$DIR/lib-first/*:$DIR/lib/*\" " << pm.main_class << " \"$@\"\n";
#endif
        }

        std::vector<std::string> req = {
            "DIST=" + dist_dir.string()
        };
        if (!no_zip) req.push_back("ZIP=" + zip_out.string());
        if (strip_natives) req.push_back("STRIP_SQLITE=1");
#ifdef _WIN32
        req.push_back("KEEP_OS=Windows");
#elif defined(__APPLE__)
        req.push_back("KEEP_OS=Mac");
#else
        req.push_back("KEEP_OS=Linux");
#endif
        auto collect_transitive_mods = [&](const std::string& root_mod) {
            std::vector<std::string> order;
            std::set<std::string> vis;
            std::vector<std::string> stack = {root_mod};
            while (!stack.empty()) {
                std::string cur = stack.back();
                stack.pop_back();
                if (!vis.insert(cur).second || !mods.count(cur)) continue;
                order.push_back(cur);
                for (const auto& d : mods.at(cur).deps) stack.push_back(d);
            }
            return order;
        };
        auto is_sibling_build_jar = [&](const std::string& p) {
            if (!spinel::ends_with_ci(p, ".jar")) return false;
            for (const auto& [d_dir, d_path] : dir_to_mod) {
                const auto& dm = mods.at(d_path);
                if (!dm.build_dir.empty()) {
                    fs::path libs_dir = fs::path(dm.build_dir) / "libs";
                    if (spinel::path_starts_with_dir(p, libs_dir.string())) return true;
                }
            }
            return false;
        };

        auto pkg_mods = collect_transitive_mods(target);
        const auto& cp_src = !pm.runtime_classpath.empty() ? pm.runtime_classpath : mod_final_cp[target];
        bool has_resolved_stubs = !pm.stubs_output_jar.empty() && fs::is_regular_file(pm.stubs_output_jar);
        std::set<std::string> grafted_shims;
        if (has_resolved_stubs) {
            grafted_shims.insert(pm.stubs_shim_modules.begin(), pm.stubs_shim_modules.end());
        }

        std::vector<fs::path> pkg_cls_dirs;
        std::set<std::string> seen_cls;
        auto add_cls_dir = [&](const fs::path& d) {
            if (fs::is_directory(d) && seen_cls.insert(d.string()).second) {
                pkg_cls_dirs.push_back(d);
            }
        };
        for (const auto& mp_id : pkg_mods) {
            if (grafted_shims.count(mp_id)) continue; // merged & grafted into stubs_output_jar
            const auto& dm = mods.at(mp_id);
            add_cls_dir(out_dir / dm.safe / "classes");
            for (const auto& rsub : {"src/jvmMain/resources", "src/desktopMain/resources", "src/commonMain/resources", "src/main/resources"}) {
                add_cls_dir(fs::path(dm.dir) / rsub);
            }
            if (!dm.build_dir.empty()) {
                for (const auto& bsub : {
                    "processedResources/jvm/main",
                    "processedResources/desktop/main",
                    "resources/main",
                    "generated/moko-resources/desktopMain/res",
                    "generated/moko-resources/jvmMain/res",
                    "generated/compose/resourceGenerator/preparedResources/commonMain"
                }) {
                    add_cls_dir(fs::path(dm.build_dir) / bsub);
                }
            }
        }
        for (const auto& e : cp_src) {
            if (fs::is_directory(e) &&
                (e.find("processedResources") != std::string::npos || e.find("resources") != std::string::npos)) {
                add_cls_dir(fs::path(e));
            }
        }
        // Rebuild app-classes.jar whenever inputs are newer OR the set of packaged module dirs changed
        std::vector<std::string> cls_dir_list;
        for (const auto& d : pkg_cls_dirs) cls_dir_list.push_back(d.string());
        std::string cls_dirs_sig = spinel::hash_vec_hex(cls_dir_list);
        fs::path app_jar_sig_file = dist_dir / "lib-first" / ".app-classes.sig";
        bool cls_set_changed = true;
        if (fs::is_regular_file(app_jar_sig_file)) {
            std::ifstream sifs(app_jar_sig_file);
            std::string prev_s;
            if (std::getline(sifs, prev_s) && prev_s == cls_dirs_sig) cls_set_changed = false;
        }
        bool need_app_jar = force_repackage || cls_set_changed || inputs_newer_than_file(pkg_cls_dirs, dist_dir / "lib-first" / "app-classes.jar");
        if (need_app_jar) {
            for (const auto& d : pkg_cls_dirs) req.push_back("CLASSES=" + d.string());
        }
        // Ensure host CMake natives are fresh before packaging
        run_dirty_host_cmake(fs::path(pm.dir), proj_state_dir, verbose);
        std::set<std::string> first_jar_paths;
        auto collect_task_jars = [&](const std::vector<std::string>& specs) {
            for (const auto& spec : specs) {
                size_t p = spec.find('|');
                while (p != std::string::npos) {
                    size_t nxt = spec.find('|', p + 1);
                    std::string out_p = (nxt == std::string::npos) ? spec.substr(p + 1) : spec.substr(p + 1, nxt - p - 1);
                    if (spinel::ends_with_ci(out_p, ".jar") && fs::is_regular_file(out_p)) {
                        first_jar_paths.insert(spinel::normalize_path_cmp(out_p));
                    }
                    p = nxt;
                }
            }
        };
        collect_task_jars(pm.prep_tasks);
        collect_task_jars(pm.post_tasks);

        std::set<std::string> seen_pkg_jars;
        if (has_resolved_stubs && seen_pkg_jars.insert(spinel::normalize_path_cmp(pm.stubs_output_jar)).second) {
            req.push_back("FIRST_JAR=" + pm.stubs_output_jar);
        }

        auto unpack_aar_if_needed = [&](const std::string& p) -> std::string {
            if (!spinel::ends_with_ci(p, ".aar") || !fs::is_regular_file(p)) return p;
            fs::path aar_cache = default_cache_root() / "aar-cache";
            std::string akey = spinel::hash_str_hex("r1|" + p + "|" + file_stat_sig(p));
            fs::path unpacked = aar_cache / (akey + ".jar");
            std::error_code uec;
            fs::create_directories(aar_cache, uec);
            if (!fs::is_regular_file(unpacked, uec)) {
                worker_rpc(port, "UNPACK_AAR", {"AAR=" + p, "OUT=" + unpacked.string(), "SYNTH_R=1"}, true);
            }
            return fs::is_regular_file(unpacked, uec) ? unpacked.string() : p;
        };

        // Dynamic, 100% project-agnostic pre-package pipeline parsed from build.gradle[.kts]:
        //  1) Custom DefaultTask @TaskAction tasks wired into `lib-first` / `lib` (via RUN_MANAGED_TASK)
        //  2) Filtered named-config file providers wired into `lib-first` / `lib` (deduplicated to highest version)
        //  3) Jar repack/strip tasks wired into `lib-first` / `lib` (via REPACK_JAR)
        if (native_proj.modules.count(target)) {
            const auto& plm = native_proj.modules.at(target);

            // 1) Pre-package managed DefaultTask tasks
            for (const auto& mt : plm.managed_tasks) {
                if (!mt.pre_package || mt.class_name.empty() || mt.output_path.empty()) continue;
                std::error_code mec;
                bool need_run = !fs::is_regular_file(mt.output_path, mec);
                std::map<std::string, std::string> eff_props = mt.props;
                bool inputs_ok = true;
                for (const auto& [pname, sel] : mt.config_inputs) {
                    const auto& cfiles = resolve_named_cfg(sel.config_name);
                    std::string matched;
                    for (const auto& cf : cfiles) {
                        if (!fs::is_regular_file(cf, mec)) continue;
                        std::string fn = fs::path(cf).filename().string();
                        bool ok = !sel.match_exact.empty() ? (fn == sel.match_exact)
                                : (!sel.match_prefix.empty() ? (fn.rfind(sel.match_prefix, 0) == 0) : true);
                        if (ok) { matched = cf; break; }
                    }
                    if (matched.empty()) { inputs_ok = false; break; }
                    matched = unpack_aar_if_needed(matched);
                    eff_props[pname] = matched;
                    if (!need_run) {
                        auto in_t = fs::last_write_time(matched, mec);
                        auto out_t = fs::last_write_time(mt.output_path, mec);
                        if (!mec && in_t > out_t) need_run = true;
                    }
                }
                if (need_run && inputs_ok && !native_proj.build_logic_java_dirs.empty()) {
                    std::vector<std::string> mreq = {
                        "SPINEL_HOME=" + default_cache_root().string(),
                        "CLASS=" + mt.class_name
                    };
                    if (offline) mreq.push_back("OFFLINE=1");
                    for (const auto& r : native_proj.repos) if (!r.url.empty()) mreq.push_back("REPO=" + r.url);
                    for (const auto& sd : native_proj.build_logic_java_dirs) mreq.push_back("SRC_DIR=" + sd);
                    for (const auto& bd : native_proj.build_logic_deps) mreq.push_back("DEP=" + bd);
                    for (const auto& [pk, pv] : eff_props) mreq.push_back("PROP=" + pk + "=" + pv);
                    RpcResult mr = worker_rpc(port, "RUN_MANAGED_TASK", mreq, !verbose);
                    if (verbose) {
                        std::cout << "[spinel] MANAGED_TASK (" << mt.var_name << ") " << mr.header_line << "\n";
                    }
                }
                if (fs::is_regular_file(mt.output_path, mec) &&
                    seen_pkg_jars.insert(spinel::normalize_path_cmp(mt.output_path)).second) {
                    req.push_back((mt.into_rel == "lib-first" ? "FIRST_JAR=" : "JAR=") + mt.output_path);
                }
            }

            // 2) Filtered named-config file providers (deduplicated per artifact key to highest version)
            for (const auto& fc : plm.filtered_configs) {
                if (fc.into_rel.empty()) continue;
                const auto& cfiles = resolve_named_cfg(fc.config_name);
                std::map<std::string, std::string> best_by_key;
                for (const auto& f : cfiles) {
                    std::error_code fec;
                    if (!fs::is_regular_file(f, fec) || !spinel::ends_with_ci(f, ".jar")) continue;
                    std::string fn = fs::path(f).filename().string();
                    if (!fc.include_prefixes.empty()) {
                        bool matched = false;
                        for (const auto& ip : fc.include_prefixes) {
                            if (fn.rfind(ip, 0) == 0) { matched = true; break; }
                        }
                        if (!matched) continue;
                    }
                    bool excluded = false;
                    for (const auto& ep : fc.exclude_prefixes) {
                        if (fn.rfind(ep, 0) == 0) { excluded = true; break; }
                    }
                    if (excluded) continue;
                    std::string akey = artifact_key(f);
                    auto bit = best_by_key.find(akey);
                    if (bit == best_by_key.end() || fn > fs::path(bit->second).filename().string()) {
                        best_by_key[akey] = f;
                    }
                }
                for (const auto& [_ak, best_f] : best_by_key) {
                    if (seen_pkg_jars.insert(spinel::normalize_path_cmp(best_f)).second) {
                        req.push_back((fc.into_rel == "lib-first" ? "FIRST_JAR=" : "JAR=") + best_f);
                    }
                }
            }

            // 3) Jar repack/strip tasks wired into `lib` / `lib-first`
            for (const auto& rj : plm.repack_jars) {
                if (rj.into_rel.empty()) continue;
                const auto& cfiles = resolve_named_cfg(rj.config_name);
                std::error_code rec;
                for (const auto& cf : cfiles) {
                    if (!fs::is_regular_file(cf, rec) || !spinel::ends_with_ci(cf, ".jar")) continue;
                    std::string fn = fs::path(cf).filename().string();
                    if (!rj.match_prefix.empty() && fn.rfind(rj.match_prefix, 0) != 0) continue;
                    fs::path out_j = fs::path(rj.dest_dir) / fn;
                    bool need_repack = !fs::is_regular_file(out_j, rec);
                    if (!need_repack) {
                        auto it = fs::last_write_time(cf, rec);
                        auto ot = fs::last_write_time(out_j, rec);
                        if (!rec && it > ot) need_repack = true;
                    }
                    if (need_repack) {
                        std::vector<std::string> rpreq = {"IN=" + cf, "OUT=" + out_j.string()};
                        for (const auto& ex : rj.excludes) rpreq.push_back("EXCLUDE=" + ex);
                        RpcResult rpr = worker_rpc(port, "REPACK_JAR", rpreq, !verbose);
                        if (verbose) {
                            std::cout << "[spinel] REPACK_JAR (" << rj.var_name << " -> " << fn << ") " << rpr.header_line << "\n";
                        }
                    }
                    if (fs::is_regular_file(out_j, rec) &&
                        seen_pkg_jars.insert(spinel::normalize_path_cmp(out_j.string())).second) {
                        req.push_back((rj.into_rel == "lib-first" ? "FIRST_JAR=" : "JAR=") + out_j.string());
                    }
                    break;
                }
            }
        }

        std::vector<std::string> lib_excludes;
        if (native_proj.modules.count(target)) {
            lib_excludes = native_proj.modules.at(target).pkg_lib_excludes;
        }
        for (const auto& e : cp_src) {
            if (fs::is_regular_file(e) && spinel::ends_with_ci(e, ".jar") && !is_sibling_build_jar(e)) {
                std::string fn = fs::path(e).filename().string();
                bool excl = false;
                for (const auto& pat : lib_excludes) {
                    if (matches_ant_glob(fn, pat)) { excl = true; break; }
                }
                if (excl) continue;
                std::string norm = spinel::normalize_path_cmp(e);
                if (seen_pkg_jars.insert(norm).second) {
                    if (first_jar_paths.count(norm)) req.push_back("FIRST_JAR=" + e);
                    else req.push_back("JAR=" + e);
                }
            }
        }
        RpcResult pr = worker_rpc(port, "PACKAGE_DESKTOP", req);
        if (pr.code == 0 && need_app_jar) {
            std::error_code sec;
            fs::create_directories(app_jar_sig_file.parent_path(), sec);
            std::ofstream sofs(app_jar_sig_file, std::ios::trunc);
            sofs << cls_dirs_sig << "\n";
        }
        if (verbose) {
            std::cout << "[spinel] PACKAGE_DESKTOP (" << (no_zip ? dist_dir.string() : zip_out.string()) << ") " << pr.header_line << "\n";
        } else {
            std::cout << "[spinel] Packaged " << (no_zip ? dist_dir.string() : zip_out.string())
                      << " (" << (pr.code == 0 ? "OK" : "FAILED") << " in " << pr.worker_ms << " ms)\n";
        }
#ifdef _WIN32
        WSACleanup();
#endif
        return pr.code;
    }

    // JVM Desktop `spinel run` (launches mainClass via @argfile with extracted runJvmArgs, systemProperties & workingDir)
    if (run_jvm_desktop && mods.count(only_module)) {
        const Module& rm = mods.at(only_module);

        // Incremental host CMake build when configured build.ninja exists and C/C++ inputs are dirty
        run_dirty_host_cmake(fs::path(rm.dir), proj_state_dir, verbose);

        std::vector<std::string> rcp;
        std::set<std::string> seen_rcp;
        auto add_rcp = [&](const std::string& p) {
            if (fs::exists(p) && seen_rcp.insert(p).second) rcp.push_back(p);
        };
        std::vector<std::string> run_mods;
        {
            std::set<std::string> vis;
            std::vector<std::string> stack = {only_module};
            while (!stack.empty()) {
                std::string cur = stack.back();
                stack.pop_back();
                if (!vis.insert(cur).second || !mods.count(cur)) continue;
                run_mods.push_back(cur);
                for (const auto& d : mods.at(cur).deps) stack.push_back(d);
            }
        }
        bool has_resolved_stubs = !rm.stubs_output_jar.empty() && fs::is_regular_file(rm.stubs_output_jar);
        std::set<std::string> grafted_shims;
        if (has_resolved_stubs) {
            grafted_shims.insert(rm.stubs_shim_modules.begin(), rm.stubs_shim_modules.end());
        }
        for (const auto& mp_id : run_mods) {
            if (grafted_shims.count(mp_id)) continue; // merged & grafted into stubs_output_jar
            const auto& dm = mods.at(mp_id);
            add_rcp((out_dir / dm.safe / "classes").string());
            for (const auto& rsub : {"src/jvmMain/resources", "src/desktopMain/resources", "src/commonMain/resources", "src/main/resources"}) {
                add_rcp((fs::path(dm.dir) / rsub).string());
            }
            if (!dm.build_dir.empty()) {
                for (const auto& bsub : {
                    "processedResources/jvm/main",
                    "processedResources/desktop/main",
                    "resources/main",
                    "generated/compose/resourceGenerator/preparedResources/commonMain"
                }) {
                    add_rcp((fs::path(dm.build_dir) / bsub).string());
                }
            }
        }
        if (has_resolved_stubs) add_rcp(rm.stubs_output_jar);
        auto is_sibling_jar = [&](const std::string& p) {
            if (!spinel::ends_with_ci(p, ".jar")) return false;
            for (const auto& [d_dir, d_path] : dir_to_mod) {
                const auto& dm = mods.at(d_path);
                if (!dm.build_dir.empty()) {
                    fs::path libs_dir = fs::path(dm.build_dir) / "libs";
                    if (spinel::path_starts_with_dir(p, libs_dir.string())) return true;
                }
            }
            return false;
        };
        const auto& base_rcp = !rm.runtime_classpath.empty() ? rm.runtime_classpath : mod_final_cp[only_module];
        for (const auto& e : base_rcp) {
            if (!is_sibling_jar(e)) add_rcp(e);
        }
        std::ostringstream cp_str;
        for (size_t i = 0; i < rcp.size(); ++i) {
            if (i) cp_str << CP_SEP;
            cp_str << rcp[i];
        }
        auto fwd = [](std::string s) {
            for (char& c : s) if (c == '\\') c = '/';
            return s;
        };
        fs::path argfile = out_dir / rm.safe / "run-java.args";
        fs::create_directories(argfile.parent_path());
        {
            std::ofstream af(argfile, std::ios::trunc);
            for (const auto& ja : rm.run_jvm_args) {
                af << "\"" << fwd(ja) << "\"\n";
            }
            af << "-cp\n\"" << fwd(cp_str.str()) << "\"\n";
            af << rm.main_class << "\n";
        }
        std::string native_lib_path;
        for (const auto& ja : rm.run_jvm_args) {
            if (ja.rfind("-Djava.library.path=", 0) == 0) {
                std::string val = ja.substr(20);
                if (!val.empty()) {
                    if (!native_lib_path.empty()) native_lib_path += CP_SEP;
                    native_lib_path += val;
                }
            }
        }
        if (!native_lib_path.empty()) {
#ifdef _WIN32
            const char* cur_path = std::getenv("PATH");
            std::string next_path = native_lib_path + (cur_path && *cur_path ? (std::string(";") + cur_path) : "");
            _putenv_s("PATH", next_path.c_str());
#elif defined(__APPLE__)
            const char* cur_path = std::getenv("DYLD_LIBRARY_PATH");
            std::string next_path = native_lib_path + (cur_path && *cur_path ? (std::string(":") + cur_path) : "");
            setenv("DYLD_LIBRARY_PATH", next_path.c_str(), 1);
#else
            const char* cur_path = std::getenv("LD_LIBRARY_PATH");
            std::string next_path = native_lib_path + (cur_path && *cur_path ? (std::string(":") + cur_path) : "");
            setenv("LD_LIBRARY_PATH", next_path.c_str(), 1);
#endif
        }
        std::cout << "[spinel] Launching JVM desktop app: " << rm.main_class
                  << " (" << rm.run_jvm_args.size() << " JVM args)\n";
        int jrc = spinel::run_process("java", {"@" + argfile.string()}, false, rm.run_working_dir);
#ifdef _WIN32
        WSACleanup();
#endif
        return jrc;
    }

    // Watch mode (`spinel watch`): re-invoke self whenever any tracked source file changes
    if (watch_mode) {
        std::cout << "[spinel] Watching for file changes (Ctrl+C to stop)...\n";
        std::map<std::string, std::string> snap;
        for (const auto& mp : topo.order) {
            if (!target_mods.empty() && !target_mods.count(mp)) continue;
            const Module& m = mods.at(mp);
            for (const auto& s : m.sources) snap[s] = spinel::file_stat_sig(s);
            for (const auto& s : m.java_sources) snap[s] = spinel::file_stat_sig(s);
        }
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            bool changed = false;
            for (auto& [p, sig] : snap) {
                std::string cur = spinel::file_stat_sig(p);
                if (cur != sig) { sig = cur; changed = true; }
            }
            if (changed) {
                std::vector<std::string> rargs = {"build"};
                if (!only_module.empty()) rargs.push_back(only_module);
                rargs.push_back("--out"); rargs.push_back(out_dir.string());
                spinel::run_process(argv[0], rargs, false);
            }
        }
    }

    auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t_total0).count();
    std::cout << "[spinel] TOTAL WALL TIME: " << total_ms << " ms\n";
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
