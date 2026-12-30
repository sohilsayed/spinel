#pragma once

#include "android_tools.hpp"
#include "process.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace spinel {

namespace fs = std::filesystem;

inline std::string doc_env(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

inline fs::path find_in_path(const std::string& exe) {
    std::string path_env = doc_env("PATH");
    if (path_env.empty()) return {};
#ifdef _WIN32
    char sep = ';';
    std::vector<std::string> exts = {"", ".exe", ".bat", ".cmd"};
#else
    char sep = ':';
    std::vector<std::string> exts = {""};
#endif
    size_t start = 0;
    while (start <= path_env.size()) {
        size_t end = path_env.find(sep, start);
        std::string dir = (end == std::string::npos) ? path_env.substr(start) : path_env.substr(start, end - start);
        if (!dir.empty()) {
            for (const auto& ext : exts) {
                std::error_code ec;
                fs::path cand = fs::path(dir) / (exe + ext);
                if (fs::is_regular_file(cand, ec)) return cand;
            }
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return {};
}

inline int run_doctor(
    const fs::path& spinel_home,
    const std::string& sdk_dir,
    const std::string& build_tools,
    const std::string& android_jar,
    const std::vector<std::string>& bta_jars,
    const std::string& d8_jar
) {
    int issues = 0;
    auto ok = [](const std::string& label, const std::string& detail) {
        std::cout << "  [OK]   " << label << ": " << detail << "\n";
    };
    auto warn = [](const std::string& label, const std::string& detail, const std::string& fix) {
        std::cout << "  [WARN] " << label << ": " << detail << "\n";
        if (!fix.empty()) std::cout << "         Fix: " << fix << "\n";
    };
    auto fail = [&](const std::string& label, const std::string& detail, const std::string& fix) {
        issues++;
        std::cout << "  [MISS] " << label << ": " << detail << "\n";
        if (!fix.empty()) std::cout << "         Fix: " << fix << "\n";
    };

    std::cout << "spinel doctor — Toolchain & Environment Check\n\n";

    // 1. JDK tools
    fs::path java_bin = find_in_path("java");
    fs::path javac_bin = find_in_path("javac");
    fs::path jlink_bin = find_in_path("jlink");
    std::string java_home = doc_env("JAVA_HOME");
    if (java_bin.empty() && !java_home.empty()) {
        fs::path c = fs::path(java_home) / "bin" / "java.exe";
        if (fs::is_regular_file(c)) java_bin = c;
    }
    if (!java_bin.empty()) ok("Java", java_bin.string() + (java_home.empty() ? "" : (" (JAVA_HOME=" + java_home + ")")));
    else fail("Java", "not found on PATH or JAVA_HOME", "Install JDK 17+ (e.g. Temurin/Adoptium) and set JAVA_HOME + add bin/ to PATH.");

    if (!javac_bin.empty()) ok("javac (JDK)", javac_bin.string());
    else fail("javac (JDK)", "not found (JRE-only installs cannot compile Java or SpinelWorker)", "Install a full JDK (not a JRE) and add JDK/bin to PATH.");

    if (!jlink_bin.empty()) ok("jlink", jlink_bin.string());
    else warn("jlink", "not found (optional — needed only for 'spinel package --jlink-modules')", "Ensure a full JDK 17+ bin/ directory is on PATH.");

    // 2. Kotlin BTA JARs
    if (!bta_jars.empty()) ok("Kotlin BTA", std::to_string(bta_jars.size()) + " JAR(s) discovered");
    else fail("Kotlin BTA", "not found in GRADLE_USER_HOME / ~/.gradle", "Run any Kotlin project once or pass --bta-dir with kotlin-build-tools-api/impl + kotlin-compiler-embeddable JARs.");

    // 3. Android SDK & Build Tools
    if (!sdk_dir.empty() && fs::is_directory(sdk_dir)) {
        ok("Android SDK", sdk_dir);
    } else {
        warn("Android SDK", "not found (only needed for Android builds)", "Set ANDROID_HOME to your Android SDK folder.");
    }
    if (!android_jar.empty() && fs::is_regular_file(android_jar)) ok("android.jar", android_jar);
    else warn("android.jar", "no platforms/android-*/android.jar found", "Install an Android SDK platform via sdkmanager or Android Studio.");

    if (!build_tools.empty() && fs::is_directory(build_tools)) ok("Build Tools", build_tools);
    else warn("Build Tools", "no build-tools directory found", "Install Android SDK Build-Tools (e.g. 35.0.0).");

    if (!d8_jar.empty() && fs::is_regular_file(d8_jar)) ok("D8 / R8", d8_jar);
    else warn("D8 / R8", "d8.jar / r8 JAR not found (needed for Android DEX/APK)", "Install Android Build-Tools or Gradle R8 cache.");

    fs::path adb_bin = find_in_path("adb");
    if (adb_bin.empty() && !sdk_dir.empty()) {
#ifdef _WIN32
        fs::path c = fs::path(sdk_dir) / "platform-tools" / "adb.exe";
#else
        fs::path c = fs::path(sdk_dir) / "platform-tools" / "adb";
#endif
        if (fs::is_regular_file(c)) adb_bin = c;
    }
    if (!adb_bin.empty()) ok("adb", adb_bin.string());
    else warn("adb", "not found (optional — needed for 'spinel run' on Android)", "Install Android SDK platform-tools and add it to PATH.");

    // 4. Native C/C++ tools (CMake / Ninja)
    fs::path cmake_bin = find_in_path("cmake");
    fs::path ninja_bin = find_in_path("ninja");
    if (!cmake_bin.empty()) ok("CMake", cmake_bin.string());
    else warn("CMake", "not found on PATH (optional — needed for host C/C++ native builds)", "Install CMake or Android SDK CMake.");
    if (!ninja_bin.empty()) ok("Ninja", ninja_bin.string());
    else warn("Ninja", "not found on PATH (optional — speeds up incremental CMake builds)", "Install Ninja (winget install Ninja-build.Ninja).");

    // 5. Storage & Caches
    std::string guh = doc_env("GRADLE_USER_HOME");
    ok("Spinel cache home", spinel_home.string());
    if (!guh.empty()) {
        fs::path m2 = fs::path(guh) / "caches" / "modules-2" / "files-2.1";
        if (fs::is_directory(m2)) ok("Gradle modules cache (reused read-only)", m2.string());
        else warn("GRADLE_USER_HOME", guh + " (modules-2 cache not populated yet)", "Spinel will download dependencies into " + (spinel_home / "caches" / "modules-2").string());
    } else {
        warn("GRADLE_USER_HOME", "not set (using ~/.gradle read-only + " + spinel_home.string() + ")", "Set GRADLE_USER_HOME or SPINEL_HOME if you prefer a specific drive.");
    }

    fs::path self_in_path = find_in_path("spinel");
    if (!self_in_path.empty()) ok("spinel on PATH", self_in_path.string());
    else warn("spinel on PATH", "spinel is not on PATH", "Run scripts\\install-windows.bat (or scripts/install-unix.sh).");

    std::cout << "\n";
    if (issues == 0) {
        std::cout << "All required toolchain checks passed!\n";
        return 0;
    }
    std::cout << issues << " required item(s) missing. Fix the [MISS] entries above and re-run 'spinel doctor'.\n";
    return 1;
}

} // namespace spinel
