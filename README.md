# spinel

A lightweight, cross-platform **C++17** build orchestrator paired with a single persistent **JVM worker** (Kotlin Build Tools API 2.4.0 + in-process `javac` + D8 + APK packager) designed to replace Gradle for fast, low-RAM, low-disk local debug builds on **any unmodified Kotlin, Android, or KMP project**.

Release builds (R8/ProGuard shrinking, multi-ABI release splits, signing) stay on CI/GitHub Actions; `spinel` focuses on making your local edit-compile-package loop fast on any machine (Windows, Linux, macOS).

## Highlights

- **Zero project modifications:** Extracts the module graph, classpaths, and compiler flags from any existing Gradle project via a read-only init script (`extractor/spinel-extract.gradle.kts`).
- **Zero hardcoded values:** No hardcoded project names, SDK paths, ABIs, thread counts, or heap sizes. Hardware threads and RAM are auto-detected at runtime on Windows, Linux, and macOS.
- **Fast incremental Kotlin compilation:** Uses Kotlin Build Tools API (BTA) 2.4.0 in-process (`+3.85 MB` over `kotlin-compiler-embeddable`), cutting `:app` (1,632 files) cold builds from `9m 05s` (Gradle) to `3m 38s`, warm 1-file edits to `~1.0 s`, and no-op checks to `~10 ms`.
- **Low RAM & disk footprint:** Caps a warm `:app` worker at **`1.09 GB` peak RAM** (vs `5.45 GB` across Gradle's 2 JVMs) and `~148 MB` build output (vs `~3.4 GB`).
- **Fast APK assembly:** Packages DEX, uncompressed `arm64-v8a` `.so` libraries, resources, and assets, then zipaligns and signs a `106 MB` debug APK in **`2.59 s`**.

## Documentation

| Document | What It Covers |
| :--- | :--- |
| [Architecture (`docs/ARCHITECTURE.md`)](docs/ARCHITECTURE.md) | System design, C++17 orchestrator, `SpinelWorker` TCP protocol, BTA 2.4.0 IC, auto-tuning, and memory/GC flags |
| [Usage & CLI Reference (`docs/USAGE.md`)](docs/USAGE.md) | Building on Windows/Linux/macOS, extracting `build-graph.json`, starting the worker, all CLI flags, and APK recipes |
| [Benchmarks (`docs/BENCHMARKS.md`)](docs/BENCHMARKS.md) | Verified Gradle 9.3.1 vs `spinel` timings, RAM/disk numbers, and full APK size breakdown |
| [Research & Roadmap (`docs/RESEARCH_AND_ROADMAP.md`)](docs/RESEARCH_AND_ROADMAP.md) | Engineering findings (SCC sharding, Rust `krusty`), current limitations, and next milestones |

## Quick Start

```bash
# 1. Install spinel on PATH (Windows or Linux/macOS)
# Windows:
scripts\install-windows.bat
# Linux / macOS:
./scripts/install-unix.sh

# 2. Run inside ANY unmodified Android / Kotlin / KMP project directory
#    (auto-extracts build-graph.json, auto-compiles & starts SpinelWorker,
#     auto-discovers SDK/Kotlin/R8/ABI/resources, and caches pre-dexed deps):
cd /path/to/your-project
spinel apk                 # Build verified signed debug APK (:app)
spinel run                 # Build APK + adb install -r + launch app
spinel build :domain       # Incremental compile of a specific module (+ deps)
spinel clean               # Clean .spinel/out (--all also clears dex-cache)
spinel status              # Check persistent worker status
spinel stop                # Shut down persistent worker cleanly
```

## Repository Layout

```text
spinel/
├── CMakeLists.txt                       # Cross-platform C++17 build (Windows/Linux/macOS)
├── src/spinel.cpp                   # C++17 orchestrator, file hashing, hardware auto-tuning, TCP client
├── worker/SpinelWorker.java              # Persistent JVM worker (BTA_COMPILE, JAVAC, D8, PACKAGE_APK)
├── extractor/spinel-extract.gradle.kts  # Read-only Gradle init script -> build-graph.json
├── scripts/
│   ├── build-unix.sh                    # Quick Linux/macOS build script
│   └── build-windows.bat                # Quick Windows build script
├── docs/
│   ├── ARCHITECTURE.md
│   ├── USAGE.md
│   ├── BENCHMARKS.md
│   └── RESEARCH_AND_ROADMAP.md
└── LICENSE                              # MIT
```
