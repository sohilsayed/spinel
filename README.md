# spinel

A fast, low-RAM build tool for existing Android, Kotlin, and KMP projects.

Spinel reads `settings.gradle[.kts]`, `build.gradle[.kts]`, `gradle/*.versions.toml`, and `buildSrc`/`includeBuild` conventions directly, without running Gradle or modifying your project.

## Usage

Run `spinel` inside any existing Gradle project:

```bash
spinel doctor                          # check JDK, Android SDK, Kotlin BTA, CMake
spinel build :app                      # incremental compile (+ transitive deps)
spinel build :app --offline            # use local caches only
spinel apk :app                        # build aligned, signed debug APK
spinel run :app                        # build, install, and launch via adb
spinel package :desktop:app --no-zip   # package JVM/Compose desktop distribution
spinel test :domain --filter MyTest    # compile and run JUnit 4/5 tests
spinel watch :app                      # recompile incrementally on save
spinel status                          # check background worker
spinel stop                            # shut down background worker
```

## How it works

Spinel splits the build into a small C++17 CLI and a single persistent JVM worker (`127.0.0.1:19421`, started automatically and shut down after an idle timeout):

- The C++17 binary parses Gradle settings, build scripts, and TOML catalogs, hashes source files against `files.manifest`, schedules modules in topological waves, and runs native tools (`aapt2`, `aidl`, `cmake`/`ninja`, `jlink`, `zipalign`, `apksigner`, `adb`).
- The JVM worker keeps Kotlin Build Tools API (BTA) 2.4.0, `javac`, D8, and R8 warm in one heap, and handles dependency resolution (GMM 1.1, Maven POM, Ivy `patternLayout`, reusing `~/.gradle` and `~/.m2` read-only), codegen (MOKO Resources, SQLDelight, ViewBinding, Compose Resources, KSP, Manifest Merger, `R.class`), custom `buildSrc` `@TaskAction` tasks, and APK/desktop packaging.

## Benchmarks

Measured on a multi-module Jetpack Compose Android app (1,632 files in `:app`, 2 vCPU / 7.8 GB RAM Linux):

| Scenario | Gradle 9.3.1 | spinel |
| :--- | :--- | :--- |
| Cold compile (`:app`) | 9m 05s | 3m 38s |
| Warm 1-file edit | 5.98 s | 1.01 s |
| Warm no-op check | 1.98 s | 10 ms |
| Peak RAM (warm worker) | 5.45 GB | 1.09 GB |
| Build output size (`:app`) | ~3.4 GB | 148 MB |
| Repackage + sign 106 MB debug APK | - | 2.59 s |

Full numbers and breakdown are in [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

## Install

Requires a C++17 compiler (`g++`, `clang++`, or MSVC) and JDK 17+ (`JAVA_HOME`). An Android SDK is only needed for Android targets.

```bash
# Windows
scripts\install-windows.bat

# Linux / macOS
./scripts/install-unix.sh
```

Or build directly with CMake:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
```

## Limitations

Spinel parses Gradle files statically rather than executing Groovy or Kotlin build scripts. Standard setups (version catalogs, flavors, `BuildConfig`, `sqldelight`, `multiplatformResources`, `Copy`/`Sync`/`Jar` tasks, named configurations, and custom `@TaskAction` classes) work automatically, while heavy custom Gradle plugins or complex CI release pipelines are better left to Gradle.

## Docs

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- [docs/USAGE.md](docs/USAGE.md)
- [docs/BENCHMARKS.md](docs/BENCHMARKS.md)
- [docs/RESEARCH_AND_ROADMAP.md](docs/RESEARCH_AND_ROADMAP.md)

## License

[MIT](LICENSE)
