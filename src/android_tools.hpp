#pragma once

#include "hash.hpp"
#include "process.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace spinel {

namespace fs = std::filesystem;

inline std::string project_state_key(const fs::path& proj_root) {
    std::string raw_name = proj_root.filename().string();
    if (raw_name.empty()) raw_name = "project";
    std::string safe;
    safe.reserve(raw_name.size());
    for (char c : raw_name) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') safe.push_back(c);
        else safe.push_back('_');
    }
    if (safe.size() > 32) safe.resize(32);
    std::string full_hash = hash_str_hex(proj_root.string());
    if (full_hash.size() > 8) full_hash.resize(8);
    return safe + "-" + full_hash;
}

inline fs::path resolve_spinel_home(
    const std::string& spinel_home_env,
    const std::string& gradle_user_home_env,
    const std::string& user_home_env
) {
    if (!spinel_home_env.empty()) {
        return fs::path(spinel_home_env);
    }
    if (!gradle_user_home_env.empty()) {
        fs::path g(gradle_user_home_env);
        // Strip trailing separator(s) so "D:\.gradle\" gives parent "D:\" instead of "D:\.gradle".
        if (!g.has_filename() && g.parent_path() != g) {
            g = g.parent_path();
        }
        fs::path parent = g.parent_path();
        if (!parent.empty() && parent != g) {
            return parent / ".spinel";
        }
        return g / ".spinel";
    }
    if (!user_home_env.empty()) {
        return fs::path(user_home_env) / ".spinel";
    }
    return fs::temp_directory_path() / "spinel";
}

inline fs::path find_project_root(const fs::path& start = fs::current_path()) {
    fs::path cur = fs::absolute(start);
    while (true) {
        if (fs::is_regular_file(cur / "settings.gradle.kts") ||
            fs::is_regular_file(cur / "settings.gradle") ||
            fs::is_regular_file(cur / "build.gradle.kts") ||
            fs::is_regular_file(cur / "build.gradle")) {
            return cur;
        }
        fs::path parent = cur.parent_path();
        if (parent == cur || parent.empty()) break;
        cur = parent;
    }
    return {};
}

inline fs::path find_bundled_file(const fs::path& exe_dir, const std::string& rel) {
    for (const auto& base : {exe_dir, fs::current_path(), exe_dir.parent_path()}) {
        fs::path p = base / rel;
        if (fs::is_regular_file(p)) return p;
    }
    return {};
}

inline fs::path extract_props_file(const fs::path& graph_out, bool desktop_hint) {
    return graph_out.parent_path() / (desktop_hint ? "extract-desktop.props" : "extract.props");
}

inline bool has_desktop_prop(const std::vector<std::string>& props) {
    for (const auto& p : props) {
        std::string lo = p;
        for (char& c : lo) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lo.find("desktop") != std::string::npos) return true;
    }
    return false;
}

inline std::vector<std::string> resolve_extract_props(
    const fs::path& proj_root,
    const fs::path& graph_out,
    const std::string& target_module,
    const std::vector<std::string>& explicit_props
) {
    (void)proj_root;
    if (!explicit_props.empty()) return explicit_props;
    bool is_profile = !target_module.empty() && target_module.rfind(":desktop", 0) == 0;
    fs::path pf = extract_props_file(graph_out, is_profile);
    std::vector<std::string> saved;
    if (fs::is_regular_file(pf)) {
        std::ifstream ifs(pf);
        std::string line;
        while (std::getline(ifs, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) saved.push_back(line);
        }
    }
    return saved;
}

inline int auto_extract_graph(
    const fs::path& proj_root,
    const fs::path& exe_dir,
    const fs::path& graph_out,
    const std::vector<std::string>& extra_gradle_props
) {
    fs::path extractor = find_bundled_file(exe_dir, "extractor/spinel-extract.gradle.kts");
    if (extractor.empty()) {
        std::cerr << "[spinel] ERROR: extractor/spinel-extract.gradle.kts not found next to spinel.\n";
        return 1;
    }
#ifdef _WIN32
    fs::path gradlew = proj_root / "gradlew.bat";
#else
    fs::path gradlew = proj_root / "gradlew";
#endif
    if (!fs::is_regular_file(gradlew)) {
        std::cerr << "[spinel] ERROR: gradlew not found in " << proj_root.string() << "\n";
        return 1;
    }

    std::cout << "[spinel] Extracting build-graph.json from " << proj_root.string();
    if (!extra_gradle_props.empty()) {
        std::cout << " (";
        for (size_t i = 0; i < extra_gradle_props.size(); ++i) {
            if (i) std::cout << " ";
            std::cout << extra_gradle_props[i];
        }
        std::cout << ")";
    }
    std::cout << "...\n";
    std::vector<std::string> args = {
        "--project-dir", proj_root.string(),
        "--no-daemon",
        "--no-configuration-cache",
        "--init-script", extractor.string(),
        "-Dspinel.graphOut=" + graph_out.string()
    };
    for (const auto& prop : extra_gradle_props) args.push_back(prop);
    args.push_back("exportSpinelGraph");

    auto t0 = std::chrono::steady_clock::now();
    int rc = run_process(gradlew.string(), args, /*background=*/false);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0).count();
    if (rc != 0) {
        std::cerr << "[spinel] ERROR: exportSpinelGraph failed (exit=" << rc << ", " << ms << " ms)\n";
        return rc;
    }
    if (!extra_gradle_props.empty()) {
        std::error_code ec;
        fs::create_directories(graph_out.parent_path(), ec);
        fs::path pf = extract_props_file(graph_out, has_desktop_prop(extra_gradle_props));
        std::ofstream ofs(pf);
        for (const auto& p : extra_gradle_props) ofs << p << "\n";
    }
    std::cout << "[spinel] Graph extracted in " << ms << " ms -> " << graph_out.string() << "\n";
    return 0;
}

inline fs::path ensure_worker_compiled(
    const fs::path& exe_dir,
    const fs::path& cache_root,
    const std::vector<std::string>& bta_jars,
    const std::string& d8_jar,
    const char* cp_sep
) {
    fs::path worker_src = find_bundled_file(exe_dir, "worker/SpinelWorker.java");
    fs::path resolver_src = find_bundled_file(exe_dir, "worker/AndroidStubResolver.java");
    fs::path maven_src = find_bundled_file(exe_dir, "worker/MavenResolver.java");
    fs::path codegen_src = find_bundled_file(exe_dir, "worker/CodegenRunner.java");
    fs::path taskrunner_src = find_bundled_file(exe_dir, "worker/GradleTaskRunner.java");
    auto worker_uptodate = [&](const fs::path& dir) -> bool {
        fs::path cls = dir / "SpinelWorker.class";
        if (!fs::is_regular_file(cls)) return false;
        if (!resolver_src.empty() && !fs::is_regular_file(dir / "AndroidStubResolver.class")) return false;
        if (!maven_src.empty() && !fs::is_regular_file(dir / "MavenResolver.class")) return false;
        if (!codegen_src.empty() && !fs::is_regular_file(dir / "CodegenRunner.class")) return false;
        if (!taskrunner_src.empty() && !fs::is_regular_file(dir / "GradleTaskRunner.class")) return false;
        std::error_code ec;
        auto cls_mt = fs::last_write_time(cls, ec);
        if (ec) return false;
        if (!worker_src.empty() && cls_mt < fs::last_write_time(worker_src, ec)) return false;
        if (!resolver_src.empty()) {
            auto rcls_mt = fs::last_write_time(dir / "AndroidStubResolver.class", ec);
            if (ec || rcls_mt < fs::last_write_time(resolver_src, ec)) return false;
        }
        if (!maven_src.empty()) {
            auto mcls_mt = fs::last_write_time(dir / "MavenResolver.class", ec);
            if (ec || mcls_mt < fs::last_write_time(maven_src, ec)) return false;
        }
        if (!codegen_src.empty()) {
            auto ccls_mt = fs::last_write_time(dir / "CodegenRunner.class", ec);
            if (ec || ccls_mt < fs::last_write_time(codegen_src, ec)) return false;
        }
        if (!taskrunner_src.empty()) {
            auto tcls_mt = fs::last_write_time(dir / "GradleTaskRunner.class", ec);
            if (ec || tcls_mt < fs::last_write_time(taskrunner_src, ec)) return false;
        }
        return true;
    };
    // Check if precompiled SpinelWorker.class next to exe is already up-to-date
    for (const auto& cand : {exe_dir / "worker", fs::current_path() / "worker", exe_dir.parent_path() / "worker"}) {
        if (worker_uptodate(cand)) return cand;
    }
    if (worker_src.empty()) return {};

    // Auto-compile SpinelWorker.java (+ helper classes) into cache_root/worker-classes
    fs::path out_dir = cache_root / "worker-classes";
    fs::path cached_cls = out_dir / "SpinelWorker.class";
    std::error_code ec;
    if (worker_uptodate(out_dir)) {
        return out_dir;
    }

    fs::create_directories(out_dir, ec);
    std::string cp;
    for (const auto& j : bta_jars) {
        if (!cp.empty()) cp += cp_sep;
        cp += j;
    }
    if (!d8_jar.empty()) {
        if (!cp.empty()) cp += cp_sep;
        cp += d8_jar;
    }
    std::cout << "[spinel] Compiling worker -> " << out_dir.string() << "...\n";
    std::vector<std::string> jc_args = {"-cp", cp, "-d", out_dir.string(), worker_src.string()};
    if (!resolver_src.empty()) jc_args.push_back(resolver_src.string());
    if (!maven_src.empty()) jc_args.push_back(maven_src.string());
    if (!codegen_src.empty()) jc_args.push_back(codegen_src.string());
    if (!taskrunner_src.empty()) jc_args.push_back(taskrunner_src.string());
    int rc = run_process("javac", jc_args, false);
    if (rc != 0 || !fs::is_regular_file(cached_cls)) {
        std::cerr << "[spinel] ERROR: failed to auto-compile SpinelWorker.java (exit=" << rc << ")\n";
        return {};
    }
    return out_dir;
}

inline bool bootstrap_bta_and_r8(
    const fs::path& exe_dir,
    const fs::path& cache_root,
    const std::string& kotlin_ver
) {
    fs::path maven_src = find_bundled_file(exe_dir, "worker/MavenResolver.java");
    if (maven_src.empty()) return false;
    fs::path out_dir = cache_root / "worker-classes";
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    fs::path cls = out_dir / "MavenResolver.class";
    if (!fs::is_regular_file(cls) || fs::last_write_time(cls, ec) < fs::last_write_time(maven_src, ec)) {
        std::cout << "[spinel] Bootstrapping MavenResolver (zero external deps)...\n";
        int rc = run_process("javac", {"-d", out_dir.string(), maven_src.string()}, false);
        if (rc != 0 || !fs::is_regular_file(cls)) return false;
    }
    std::string kv = kotlin_ver.empty() ? "2.4.0" : kotlin_ver;
    std::cout << "[spinel] Downloading Kotlin BTA " << kv << " + R8 into "
              << (cache_root / "caches" / "modules-2").string() << "...\n";
    std::vector<std::string> args = {
        "-cp", out_dir.string(), "MavenResolver",
        "--spinel-home", cache_root.string(),
        "--platform", "jvm",
        "--scope", "runtime",
        "--repo", "https://repo.maven.apache.org/maven2/",
        "--repo", "https://dl.google.com/dl/android/maven2/",
        "--dep", "org.jetbrains.kotlin:kotlin-build-tools-api:" + kv,
        "--dep", "org.jetbrains.kotlin:kotlin-build-tools-impl:" + kv,
        "--dep", "org.jetbrains.kotlin:kotlin-build-tools-cri-impl:" + kv,
        "--dep", "org.jetbrains.kotlin:kotlin-compiler-embeddable:" + kv,
        "--dep", "org.jetbrains.kotlin:kotlin-compiler-runner:" + kv,
        "--dep", "org.jetbrains.kotlin:kotlin-tooling-core:" + kv,
        "--dep", "org.jetbrains.kotlin:kotlin-stdlib:" + kv,
        "--dep", "org.jetbrains.kotlin:kotlin-reflect:" + kv,
        "--dep", "org.jetbrains.kotlin:kotlin-daemon-embeddable:" + kv,
        "--dep", "org.jetbrains.kotlin:kotlin-script-runtime:" + kv,
        "--dep", "com.android.tools:r8:8.13.25"
    };
    return run_process("java", args, false) == 0;
}

inline fs::path ensure_test_runner_compiled(const fs::path& exe_dir, const fs::path& cache_root) {
    fs::path src = find_bundled_file(exe_dir, "worker/SpinelTestRunner.java");
    for (const auto& cand : {exe_dir / "worker", fs::current_path() / "worker", exe_dir.parent_path() / "worker"}) {
        fs::path cls = cand / "SpinelTestRunner.class";
        if (fs::is_regular_file(cls)) {
            if (src.empty()) return cand;
            std::error_code ec;
            if (fs::last_write_time(cls, ec) >= fs::last_write_time(src, ec)) return cand;
        }
    }
    if (src.empty()) return {};
    fs::path out_dir = cache_root / "worker-classes";
    fs::path cached_cls = out_dir / "SpinelTestRunner.class";
    std::error_code ec;
    if (fs::is_regular_file(cached_cls) &&
        fs::last_write_time(cached_cls, ec) >= fs::last_write_time(src, ec)) {
        return out_dir;
    }
    fs::create_directories(out_dir, ec);
    int rc = run_process("javac", {"-d", out_dir.string(), src.string()}, false);
    if (rc != 0 || !fs::is_regular_file(cached_cls)) return {};
    return out_dir;
}

inline std::string detect_latest_subdir(const fs::path& parent, const std::string& must_contain = "") {
    if (!fs::is_directory(parent)) return "";
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(parent)) {
        if (!e.is_directory()) continue;
        if (!must_contain.empty() && !fs::exists(e.path() / must_contain)) continue;
        names.push_back(e.path().filename().string());
    }
    if (names.empty()) return "";
    std::sort(names.begin(), names.end());
    return (parent / names.back()).string();
}

struct Aapt2Result {
    bool ok = false;
    bool changed = false;
    std::string ap_file;
    std::string gen_r_dir;
};

inline Aapt2Result run_incremental_aapt2(
    const std::string& build_tools_dir,
    const std::string& android_jar,
    const std::string& manifest_file,
    const std::vector<std::string>& res_dirs,
    const fs::path& mod_out
) {
    Aapt2Result res;
    if (build_tools_dir.empty() || android_jar.empty() || manifest_file.empty() || res_dirs.empty()) {
        return res;
    }
#ifdef _WIN32
    fs::path aapt2 = fs::path(build_tools_dir) / "aapt2.exe";
#else
    fs::path aapt2 = fs::path(build_tools_dir) / "aapt2";
#endif
    if (!fs::is_regular_file(aapt2)) return res;

    fs::path zip_dir = mod_out / "res-zips";
    fs::path gen_r = mod_out / "gen-r";
    fs::path out_ap = mod_out / "resources.ap_";
    fs::path man_path = mod_out / "res.manifest";
    fs::create_directories(zip_dir);
    fs::create_directories(gen_r);

    auto prev = fs::exists(man_path) ? load_manifest(man_path) : std::map<std::string, std::string>{};
    std::map<std::string, std::string> curr;
    curr["__MANIFEST__"] = fast_hash_file(manifest_file, prev["__MANIFEST__"]);
    for (const auto& rd : res_dirs) {
        if (!fs::is_directory(rd)) continue;
        for (const auto& e : fs::recursive_directory_iterator(rd)) {
            if (e.is_regular_file()) {
                std::string p = e.path().string();
                auto it = prev.find(p);
                curr[p] = fast_hash_file(p, it == prev.end() ? "" : it->second);
            }
        }
    }

    bool any_change = (prev.size() != curr.size()) || !fs::is_regular_file(out_ap);
    if (!any_change) {
        for (const auto& [k, v] : curr) {
            auto it = prev.find(k);
            if (it == prev.end() || entry_content_hash(it->second) != entry_content_hash(v)) {
                any_change = true;
                break;
            }
        }
    }

    if (!any_change) {
        res.ok = true;
        res.changed = false;
        res.ap_file = out_ap.string();
        res.gen_r_dir = gen_r.string();
        return res;
    }

    auto t0 = std::chrono::steady_clock::now();
    std::vector<std::string> res_zips;
    size_t rd_idx = 0;
    for (const auto& rd : res_dirs) {
        if (!fs::is_directory(rd)) continue;
        // Single ZIP per res dir instead of thousands of loose .flat files (dramatically faster on HDDs!)
        fs::path rz = zip_dir / ("res-" + std::to_string(rd_idx++) + ".zip");
        int rc = run_process(aapt2.string(), {"compile", "--dir", rd, "-o", rz.string()}, false);
        if (rc != 0) {
            std::cerr << "[spinel] ERROR: aapt2 compile --dir failed on " << rd << "\n";
            return res;
        }
        if (fs::is_regular_file(rz)) res_zips.push_back(rz.string());
    }

    std::vector<std::string> link_args = {
        "link",
        "-I", android_jar,
        "--manifest", manifest_file,
        "-o", out_ap.string(),
        "--java", gen_r.string(),
        "--auto-add-overlay"
    };
    for (const auto& rz : res_zips) link_args.push_back(rz);
    int lrc = run_process(aapt2.string(), link_args, false);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0).count();
    if (lrc != 0) {
        std::cerr << "[spinel] ERROR: aapt2 link failed (exit=" << lrc << ", " << ms << " ms)\n";
        return res;
    }
    save_manifest(man_path, curr);
    std::cout << "[spinel] AAPT2 (" << res_zips.size() << " res bundle(s) compiled + linked) in " << ms << " ms\n";
    res.ok = true;
    res.changed = true;
    res.ap_file = out_ap.string();
    res.gen_r_dir = gen_r.string();
    return res;
}

struct NdkResult {
    bool ok = false;
    bool changed = false;
    std::string so_dir;
};

// Collect the CMake project's source directory plus any external `add_subdirectory(...)`
// source roots (e.g. `add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../../../foo" foo)`)
// that live outside `src_dir` so edits there trigger incremental NDK rebuilds.
inline std::vector<fs::path> collect_cmake_source_dirs(const std::string& cmake_file) {
    std::vector<fs::path> roots;
    if (cmake_file.empty() || !fs::is_regular_file(cmake_file)) return roots;
    std::error_code ec;
    fs::path src_dir = fs::weakly_canonical(fs::path(cmake_file).parent_path(), ec);
    if (ec) src_dir = fs::path(cmake_file).parent_path();
    roots.push_back(src_dir);

    std::ifstream in(cmake_file);
    std::string line;
    while (std::getline(in, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        auto pos = line.find("add_subdirectory(");
        if (pos == std::string::npos) continue;
        pos += 17;
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
        std::string arg;
        if (pos < line.size() && line[pos] == '"') {
            auto end = line.find('"', pos + 1);
            if (end != std::string::npos) arg = line.substr(pos + 1, end - pos - 1);
        } else {
            auto end = line.find_first_of(" \t)", pos);
            if (end != std::string::npos) arg = line.substr(pos, end - pos);
        }
        if (arg.empty()) continue;
        const std::string var = "${CMAKE_CURRENT_SOURCE_DIR}";
        auto vpos = arg.find(var);
        if (vpos != std::string::npos) {
            arg.replace(vpos, var.size(), src_dir.string());
        }
        if (arg.find('$') != std::string::npos) continue;
        fs::path sub(arg);
        if (sub.is_relative()) sub = src_dir / sub;
        sub = fs::weakly_canonical(sub, ec);
        if (ec || !fs::is_directory(sub, ec)) continue;
        // Skip if already inside src_dir (recursive walk of src_dir covers it).
        std::string s_sub = sub.generic_string();
        std::string s_root = src_dir.generic_string();
        if (s_sub == s_root || (s_sub.size() > s_root.size() && s_sub.compare(0, s_root.size(), s_root) == 0 && s_sub[s_root.size()] == '/')) {
            continue;
        }
        if (std::find(roots.begin(), roots.end(), sub) == roots.end()) {
            roots.push_back(sub);
        }
    }
    return roots;
}

inline NdkResult run_incremental_ndk(
    const std::string& sdk_dir,
    const std::string& cmake_file,
    const std::string& abi,
    const std::string& min_sdk,
    const fs::path& mod_out
) {
    NdkResult res;
    if (sdk_dir.empty() || cmake_file.empty() || !fs::is_regular_file(cmake_file)) return res;
    std::string ndk_dir = detect_latest_subdir(fs::path(sdk_dir) / "ndk", "build/cmake/android.toolchain.cmake");
    std::string cmake_ver_dir = detect_latest_subdir(fs::path(sdk_dir) / "cmake", "bin");
    if (ndk_dir.empty() || cmake_ver_dir.empty()) {
        std::cerr << "[spinel] WARNING: NDK or CMake not found in " << sdk_dir << "; skipping native build.\n";
        return res;
    }
#ifdef _WIN32
    fs::path cmake_bin = fs::path(cmake_ver_dir) / "bin" / "cmake.exe";
    fs::path ninja_bin = fs::path(cmake_ver_dir) / "bin" / "ninja.exe";
#else
    fs::path cmake_bin = fs::path(cmake_ver_dir) / "bin" / "cmake";
    fs::path ninja_bin = fs::path(cmake_ver_dir) / "bin" / "ninja";
#endif
    if (!fs::is_regular_file(cmake_bin) || !fs::is_regular_file(ninja_bin)) return res;

    fs::path src_dir = fs::path(cmake_file).parent_path();
    fs::path build_dir = mod_out / "native" / abi;
    fs::path man_path = mod_out / ("native-" + abi + ".manifest");
    fs::create_directories(build_dir);

    std::map<std::string, std::string> curr;
    curr["__CMAKE__"] = hash_file_hex(cmake_file);
    for (const auto& scan_root : collect_cmake_source_dirs(cmake_file)) {
        std::error_code ec;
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
                curr[it->path().string()] = hash_file_hex(it->path().string());
            }
        }
    }

    auto prev = fs::exists(man_path) ? load_manifest(man_path) : std::map<std::string, std::string>{};
    bool need_config = !fs::is_regular_file(build_dir / "build.ninja") || (prev["__CMAKE__"] != curr["__CMAKE__"]);
    bool any_change = need_config || (prev != curr);
    if (!any_change) {
        res.ok = true;
        res.changed = false;
        res.so_dir = build_dir.string();
        return res;
    }

    auto t0 = std::chrono::steady_clock::now();
    if (need_config) {
        fs::path toolchain = fs::path(ndk_dir) / "build" / "cmake" / "android.toolchain.cmake";
        int crc = run_process(cmake_bin.string(), {
            "-S", src_dir.string(),
            "-B", build_dir.string(),
            "-G", "Ninja",
            "-DCMAKE_MAKE_PROGRAM=" + ninja_bin.string(),
            "-DCMAKE_TOOLCHAIN_FILE=" + toolchain.string(),
            "-DANDROID_ABI=" + abi,
            "-DANDROID_PLATFORM=android-" + min_sdk,
            "-DCMAKE_BUILD_TYPE=Debug"
        }, false);
        if (crc != 0) {
            std::cerr << "[spinel] ERROR: CMake configure failed (exit=" << crc << ")\n";
            return res;
        }
    }

    int brc = run_process(cmake_bin.string(), {"--build", build_dir.string()}, false);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0).count();
    if (brc != 0) {
        std::cerr << "[spinel] ERROR: NDK Ninja build failed (exit=" << brc << ", " << ms << " ms)\n";
        return res;
    }
    save_manifest(man_path, curr);
    std::cout << "[spinel] NDK/CMake (" << abi << ") built in " << ms << " ms\n";
    res.ok = true;
    res.changed = true;
    res.so_dir = build_dir.string();
    return res;
}

inline std::string generate_build_config(
    const std::string& ns,
    const std::string& app_id,
    const std::string& variant,
    const std::string& version_code,
    const std::string& version_name,
    const std::vector<std::string>& extra_fields,
    const fs::path& mod_out
) {
    if (ns.empty()) return "";
    std::string pkg_rel = ns;
    for (char& c : pkg_rel) if (c == '.') c = '/';
    fs::path out_file = mod_out / "gen-buildconfig" / pkg_rel / "BuildConfig.java";

    std::ostringstream ss;
    ss << "package " << ns << ";\n\n"
       << "public final class BuildConfig {\n"
       << "  public static final boolean DEBUG = " << (variant == "debug" ? "true" : "false") << ";\n";
    if (!app_id.empty()) {
        ss << "  public static final String APPLICATION_ID = \"" << app_id << "\";\n";
    }
    ss << "  public static final String BUILD_TYPE = \"" << variant << "\";\n";
    if (!version_code.empty()) {
        ss << "  public static final int VERSION_CODE = " << version_code << ";\n";
    }
    if (!version_name.empty()) {
        ss << "  public static final String VERSION_NAME = \"" << version_name << "\";\n";
    }
    // Deduplicate extra_fields by name (last value wins, e.g. debug overrides defaultConfig)
    std::vector<std::string> field_order;
    std::map<std::string, std::pair<std::string, std::string>> field_map;
    for (const auto& f : extra_fields) {
        size_t p1 = f.find('|');
        size_t p2 = (p1 == std::string::npos) ? std::string::npos : f.find('|', p1 + 1);
        if (p1 != std::string::npos && p2 != std::string::npos) {
            std::string ftype = f.substr(0, p1);
            std::string fname = f.substr(p1 + 1, p2 - p1 - 1);
            std::string fval = f.substr(p2 + 1);
            if (ftype == "String") {
                // Ensure valid Java string literal
                if (fval.size() < 2 || fval.front() != '"' || fval.back() != '"') {
                    fval = "\"" + fval + "\"";
                }
            }
            if (!field_map.count(fname)) field_order.push_back(fname);
            field_map[fname] = {ftype, fval};
        }
    }
    for (const auto& fname : field_order) {
        const auto& [ftype, fval] = field_map[fname];
        ss << "  public static final " << ftype << " " << fname << " = " << fval << ";\n";
    }
    ss << "}\n";
    std::string content = ss.str();

    // Only write if content changed (preserves mtime for stat-first hashing!)
    if (fs::is_regular_file(out_file)) {
        std::ifstream rf(out_file, std::ios::binary);
        std::ostringstream cur;
        cur << rf.rdbuf();
        if (cur.str() == content) return out_file.string();
    }
    fs::create_directories(out_file.parent_path());
    std::ofstream wf(out_file, std::ios::binary | std::ios::trunc);
    wf << content;
    return out_file.string();
}

inline std::vector<std::string> run_incremental_aidl(
    const std::string& build_tools_dir,
    const std::string& android_jar,
    const std::vector<std::string>& aidl_dirs,
    const fs::path& mod_out
) {
    std::vector<std::string> gen_files;
    if (build_tools_dir.empty() || aidl_dirs.empty()) return gen_files;
#ifdef _WIN32
    fs::path aidl_bin = fs::path(build_tools_dir) / "aidl.exe";
#else
    fs::path aidl_bin = fs::path(build_tools_dir) / "aidl";
#endif
    if (!fs::is_regular_file(aidl_bin)) return gen_files;

    fs::path out_dir = mod_out / "gen-aidl";
    fs::path man_path = mod_out / "aidl.manifest";
    fs::create_directories(out_dir);

    auto prev = fs::exists(man_path) ? load_manifest(man_path) : std::map<std::string, std::string>{};
    std::map<std::string, std::string> curr;
    std::vector<std::string> to_compile;
    for (const auto& ad : aidl_dirs) {
        if (!fs::is_directory(ad)) continue;
        for (const auto& e : fs::recursive_directory_iterator(ad)) {
            if (e.is_regular_file() && e.path().extension() == ".aidl") {
                std::string p = e.path().string();
                auto it = prev.find(p);
                std::string h = fast_hash_file(p, it == prev.end() ? "" : it->second);
                curr[p] = h;
                if (it == prev.end() || entry_content_hash(it->second) != entry_content_hash(h)) {
                    to_compile.push_back(p);
                }
            }
        }
    }

    if (!to_compile.empty()) {
        std::vector<std::string> base_args;
        for (const auto& ad : aidl_dirs) base_args.push_back("-I" + ad);
        if (!android_jar.empty()) {
            fs::path fw = fs::path(android_jar).parent_path() / "framework.aidl";
            if (fs::is_regular_file(fw)) base_args.push_back("-p" + fw.string());
        }
        base_args.push_back("-o" + out_dir.string());
        for (const auto& af : to_compile) {
            auto args = base_args;
            args.push_back(af);
            int rc = run_process(aidl_bin.string(), args, false);
            if (rc != 0) {
                std::cerr << "[spinel] WARNING: aidl failed on " << af << " (exit=" << rc << ")\n";
            }
        }
        save_manifest(man_path, curr);
    }

    if (fs::is_directory(out_dir)) {
        for (const auto& e : fs::recursive_directory_iterator(out_dir)) {
            if (e.is_regular_file() && e.path().extension() == ".java") {
                gen_files.push_back(e.path().string());
            }
        }
    }
    std::sort(gen_files.begin(), gen_files.end());
    return gen_files;
}

// Targeted codegen sync: only invokes Gradle codegen tasks when .sq (SQLDelight) or
// moko-resources files actually changed (or generated SQLDelight output is missing).
inline void sync_targeted_codegen(
    const fs::path& proj_root,
    const std::string& mod_path,
    const std::string& mod_dir,
    const std::string& build_dir,
    const std::string& variant,
    const fs::path& mod_out,
    const std::vector<std::string>& sqldelight_tasks,
    const std::vector<std::string>& sqldelight_dirs,
    const std::vector<std::string>& extra_gradle_props
) {
    if (proj_root.empty()) return;
#ifdef _WIN32
    fs::path gradlew = proj_root / "gradlew.bat";
#else
    fs::path gradlew = proj_root / "gradlew";
#endif
    if (!fs::is_regular_file(gradlew)) return;

    fs::path man_path = mod_out / "codegen.manifest";
    auto prev = fs::exists(man_path) ? load_manifest(man_path) : std::map<std::string, std::string>{};
    std::map<std::string, std::string> curr;

    bool sq_changed = false;
    bool mr_changed = false;

    std::vector<fs::path> sq_scan_dirs;
    for (const auto& d : sqldelight_dirs) {
        if (!d.empty() && fs::is_directory(d)) sq_scan_dirs.push_back(d);
    }
    if (sq_scan_dirs.empty()) {
        for (const auto& sub : {"src/main/sqldelight", "src/commonMain/sqldelight"}) {
            fs::path d = fs::path(mod_dir) / sub;
            if (fs::is_directory(d)) sq_scan_dirs.push_back(d);
        }
    }

    int sq_file_count = 0;
    for (const auto& d : sq_scan_dirs) {
        for (const auto& e : fs::recursive_directory_iterator(d)) {
            if (e.is_regular_file() && (e.path().extension() == ".sq" || e.path().extension() == ".sqm")) {
                sq_file_count++;
                std::string p = e.path().string();
                auto it = prev.find(p);
                std::string h = fast_hash_file(p, it == prev.end() ? "" : it->second);
                curr[p] = h;
                if (!prev.empty() && (it == prev.end() || entry_content_hash(it->second) != entry_content_hash(h))) {
                    sq_changed = true;
                }
            }
        }
    }
    if (!prev.empty()) {
        for (const auto& [k, _] : prev) {
            if ((ends_with_ci(k, ".sq") || ends_with_ci(k, ".sqm")) && !curr.count(k)) {
                sq_changed = true;
                break;
            }
        }
    }
    if (!sq_changed && !sqldelight_tasks.empty() && !build_dir.empty()) {
        fs::path sq_out = fs::path(build_dir) / "generated" / "sqldelight";
        bool has_generated_kt = false;
        if (fs::is_directory(sq_out)) {
            for (const auto& e : fs::recursive_directory_iterator(sq_out)) {
                if (e.is_regular_file() && e.path().extension() == ".kt") {
                    has_generated_kt = true;
                    break;
                }
            }
        }
        if (!has_generated_kt) sq_changed = true;
    }

    fs::path mr_dir = fs::path(mod_dir) / "src" / "commonMain" / "moko-resources";
    if (fs::is_directory(mr_dir)) {
        for (const auto& e : fs::recursive_directory_iterator(mr_dir)) {
            if (e.is_regular_file()) {
                std::string p = e.path().string();
                auto it = prev.find(p);
                std::string h = fast_hash_file(p, it == prev.end() ? "" : it->second);
                curr[p] = h;
                if (it != prev.end() && entry_content_hash(it->second) != entry_content_hash(h)) mr_changed = true;
            }
        }
    }

    if (curr.empty() && !sq_changed) return;
    if (sq_changed) {
        std::vector<std::string> tasks = sqldelight_tasks;
        if (tasks.empty() && sq_file_count > 0) {
            std::string cap_var = variant;
            if (!cap_var.empty()) cap_var[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(cap_var[0])));
            tasks.push_back(mod_path + ":generate" + cap_var + "DatabaseInterface");
        }
        if (!tasks.empty()) {
            std::vector<std::string> gargs = {"--project-dir", proj_root.string(), "--no-daemon"};
            for (const auto& prop : extra_gradle_props) gargs.push_back(prop);
            for (const auto& t : tasks) gargs.push_back(t);
            std::cout << "[spinel] .sq schema changed/missing -> running targeted SQLDelight codegen for " << mod_path << "...\n";
            run_process(gradlew.string(), gargs, false);
        }
    }
    if (mr_changed) {
        std::vector<std::string> gargs = {"--project-dir", proj_root.string(), "--no-daemon"};
        for (const auto& prop : extra_gradle_props) gargs.push_back(prop);
        std::string task = mod_path + ":generateMRcommonMain";
        gargs.push_back(task);
        std::cout << "[spinel] moko-resources changed -> running targeted " << task << "...\n";
        run_process(gradlew.string(), gargs, false);
    }
    if (prev.empty() || sq_changed || mr_changed) {
        save_manifest(man_path, curr);
    }
}

} // namespace spinel
