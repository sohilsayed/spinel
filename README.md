# spinel

A **Gradle-free**, cross-platform build engine for existing **Android, Kotlin, and Kotlin Multiplatform (KMP)** projects — built with a native **C++17** orchestrator and a single persistent **JVM worker**.

Spinel reads your existing `settings.gradle[.kts]`, `build.gradle[.kts]`, `gradle/*.versions.toml`, and `buildSrc` / `includeBuild` conventions directly — **no Gradle daemon, no `BUILD` files, and no modifications to your project**.

---

## Why Spinel?

Gradle routinely runs two heavyweight JVMs (Gradle daemon + Kotlin compiler daemon), eating **4–5.5 GB of RAM**, gigabytes of build directories, and several seconds of configuration overhead on every edit.

Spinel replaces that loop with two small processes:

1. **Native C++17 orchestrator (`spinel`):** Parses your project graph and version catalogs in ~15–20 ms, tracks exact file changes via FNV-1a hashes (`files.manifest`), schedules independent modules in parallel DAG waves, auto-tunes heap/threads to your machine, and drives native tools (`aapt2`, `aidl`, `cmake`/`ninja`, `jlink`, `zipalign`, `apksigner`, `adb`).
2. **Single persistent JVM worker (`SpinelWorker`):** Stays warm on `127.0.0.1:19421` (auto-started on demand, auto-shutdown when idle) and runs compilation, dependency resolution, codegen, dexing, and packaging in-process:
   - **Kotlin Build Tools API (BTA) 2.4.0** incremental compilation + in-process `javac`
   - **Spec-compliant GMM 1.1 + Maven POM + Ivy `patternLayout` resolver** (`MavenResolver`) — reuses existing `~/.gradle` and `~/.m2` caches read-only, downloads missing artifacts to `$SPINEL_HOME`, and supports true `--offline` builds
   - **Standalone codegen:** MOKO Resources (Android XML + JVM `.properties` bundles), SQLDelight (via isolated `URLClassLoader`), ViewBinding, Compose Resources, KSP, Android Manifest Merger, `BuildConfig`, and `R.class` synthesis (honoring `android.nonTransitiveRClass`)
   - **Dynamic `buildSrc` / `includeBuild` `@TaskAction` runner (`ManagedTaskRunner`):** Compiles custom abstract `DefaultTask` classes against a lightweight `org.gradle.api` shim and runs them in-process via ASM + `Proxy`
   - **Android & Desktop packaging:** In-process D8 (two-tier incremental + pre-dex cache), R8 (`DEX` and `CLASSFILE` modes), pure-Java APK packaging, AAR unpacking, Android SDK stub grafting, archive extraction/repacking, host/NDK CMake, and trimmed `jlink` JRE bundling

---

## Performance Snapshot

Measured on unmodified multi-module Compose repositories (see [`docs/BENCHMARKS.md`](docs/BENCHMARKS.md) for full methodology and hardware details):

| Scenario | Gradle | `spinel` | Notes |
| :--- | :--- | :--- | :--- |
| Cold clean compile (`:app`, 1,632 files, 2 vCPU Linux) | `9m 05s` | **`3m 38s`** | **2.5× faster** via in-process BTA 2.4.0 |
| Warm 1-file edit (`:app`) | `5.98 s` | **`1.01 s`** | **5.9× faster** |
| Warm no-op check (1–16 modules) | `~2.0 s` | **`24 ms – 2.9 s`** | C++ hash diff skips JVM when clean |
| Peak RAM (warm worker, `-Xmx1536m`) | `5.45 GB` (2 JVMs) | **`1.09 GB`** | **5× lower RAM** |
| Module build output footprint (`:app`) | `~3.4 GB` | **`148 MB`** | **>20× smaller** |
| Repackage + zipalign + sign debug APK (`106 MB`) | — | **`2.59 s`** | Stored DEX + uncompressed `.so` |
| Up-to-date desktop package (`:desktop:app --offline`) | — | **`2.1 s`** | Zero Gradle, zero network |

---

## Quick Start

### Prerequisites

- **JDK 17+** (`JAVA_HOME` set; `javac` required, `jlink` optional for bundled desktop JREs)
- **C++17 compiler** (`g++` / `clang++` on Linux/macOS, MinGW-w64 or MSVC on Windows)
- **Android SDK** (`ANDROID_HOME` or `local.properties` `sdk.dir`) — required for Android builds and Android SDK stub grafting; optional for pure JVM/KMP projects
- **CMake + Ninja** — optional, auto-detected from `PATH` or Android SDK `cmake/` for native C/C++ builds

### 1. Build & Install

```bash
# Windows (MinGW g++ / MSVC -> %LOCALAPPDATA%\spinel\bin)
scripts\install-windows.bat

# Linux / macOS (-> ~/.local/bin)
./scripts/install-unix.sh
```

Verify your toolchain:

```bash
spinel doctor
```

### 2. Run Inside Any Existing Gradle Project

```bash
cd /path/to/your-project

# Incremental compilation (single module + transitive deps)
spinel build :app
spinel build :domain --offline

# Android debug APK + install & launch
spinel apk :app
spinel run :app

# KMP / Compose Desktop build, package (with bundled JRE & natives), and launch
spinel package :desktop:app -Pmy.flag=true --no-zip --offline
spinel run :desktop:app

# Unit tests, bytecode linkage checks, R8 shrinking, and file watching
spinel test :domain --filter MyTest
spinel check :desktop:app --prefix android/
spinel r8 :app --r8-mode DEX --pg-conf app/proguard-rules.pro
spinel watch :app

# Maintenance
spinel status
spinel stop
spinel clean          # --all also clears cached pre-dex / artifacts
```

---

## Current Scope & Limitations

Spinel is built to be **project-agnostic** and works on unmodified Android, Kotlin, and KMP repositories without Gradle, but it intentionally avoids embedding a full Groovy/Kotlin Gradle script runtime:

- **Static DSL parsing:** `settings.gradle[.kts]` and `build.gradle[.kts]` are parsed structurally (version catalogs, `buildSrc` / `includeBuild` helpers, named configurations, `Copy`/`Sync`/`Jar` specs, `sqldelight`, `multiplatformResources`, flavors, `BuildConfig`, and custom `@TaskAction` tasks). Highly imperative custom Gradle plugins or arbitrary runtime `Project` mutation scripts may not be interpreted automatically.
- **Target focus:** Optimized for fast local development, offline clean-clone builds, and desktop/debug packaging. Complex multi-ABI Play Store release bundles or custom AGP bytecode-transform plugins are still best left to CI.

---

## Repository Layout

```text
spinel/
├── CMakeLists.txt                # Cross-platform C++17 build (Windows/Linux/macOS)
├── src/
│   ├── spinel.cpp                # CLI, DAG wave scheduler, incremental cache, APK & desktop packaging
│   ├── project_loader.hpp        # Native Gradle settings/build script & version catalog loader
│   ├── dsl_helpers.hpp           # Dynamic build-logic helper learning & catalog interpolation
│   ├── desktop_dsl.hpp           # SQLDelight, Ivy repos, named configs & packaging DSL parser
│   ├── managed_task_dsl.hpp      # Dynamic DefaultTask, filtered config, zip/jar task DSL parser
│   ├── plugin_codegen.hpp        # Codegen cache digests & Android manifest/resource helpers
│   ├── android_tools.hpp         # Worker auto-compile, AAPT2, AIDL, BuildConfig & host/NDK CMake
│   ├── classpath.hpp             # Typed classpath ordering & deduplication
│   ├── worker_client.hpp         # Persistent TCP RPC client for SpinelWorker
│   ├── doctor.hpp                # `spinel doctor` environment diagnostics
│   ├── toml_parser.hpp           # Zero-dependency Gradle version catalog (.toml) parser
│   ├── tasks.hpp                 # Custom task runner (`spinel.tasks.json`)
│   ├── hash.hpp / json.hpp / process.hpp
├── worker/
│   ├── SpinelWorker.java         # Persistent TCP worker (BTA, javac, D8, R8, APK/desktop packager)
│   ├── MavenResolver.java        # GMM 1.1 attribute matcher + POM + Ivy patternLayout resolver
│   ├── CodegenRunner.java        # MOKO Resources, ViewBinding, Compose Res, KSP, Manifest Merger, R.class
│   ├── SqlDelightRunner.java     # Standalone SQLDelight compiler via isolated URLClassLoader
│   ├── ManagedTaskRunner.java    # ASM + Proxy executor for custom buildSrc @TaskAction tasks
│   ├── AarUnpacker.java          # AAR extraction + ASM R.class synthesis
│   ├── AndroidStubResolver.java  # Android SDK stub extraction & bytecode grafting
│   ├── ArchiveOps.java           # Generic filtered ZIP extraction & JAR repacking
│   ├── GradleTaskRunner.java     # Direct static/concrete task helper invoker
│   └── SpinelTestRunner.java     # JUnit 4/5 test runner
├── tests/
│   ├── test_core.cpp             # C++ unit test suite (DSL, catalogs, hashing, helpers)
│   └── MavenResolverTest.java    # Java unit tests (GMM 1.1, constraints, KMP redirects, ViewBinding)
├── scripts/                      # Build & install scripts for Windows, Linux, and macOS
├── docs/                         # Architecture, CLI reference, benchmarks & roadmap
└── LICENSE                       # MIT
```

## Documentation

- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — Two-process design, worker protocol, memory & GC strategy
- [`docs/USAGE.md`](docs/USAGE.md) — Detailed CLI flags and recipes
- [`docs/BENCHMARKS.md`](docs/BENCHMARKS.md) — Gradle vs `spinel` benchmarks, RAM/disk breakdown, APK analysis
- [`docs/RESEARCH_AND_ROADMAP.md`](docs/RESEARCH_AND_ROADMAP.md) — Engineering research and roadmap

## License

MIT — see [`LICENSE`](LICENSE).
