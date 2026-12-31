# Usage

## Prerequisites

- **C++17 compiler:** `g++` or `clang++` (Linux/macOS), MinGW-w64 `g++` or MSVC (Windows).
- **JDK 17+** (`JAVA_HOME` set; `javac` required, `jlink` optional for bundled desktop JREs).
- **Android SDK** (`ANDROID_HOME` or `local.properties` `sdk.dir`) for Android targets (`android.jar`, `build-tools` for `aapt2`/`aidl`/`zipalign`/`apksigner`, `platform-tools` for `adb`). Optional for pure JVM/KMP projects.
- **CMake + Ninja** (optional, auto-detected from `PATH` or Android SDK `cmake/`) for native C/C++ builds.

## Building and Installing

```bash
# Windows (-> %LOCALAPPDATA%\spinel\bin)
scripts\install-windows.bat

# Linux / macOS (-> ~/.local/bin)
./scripts/install-unix.sh
```

Or build with CMake:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
```

Verify the environment:

```bash
spinel doctor
```

Spinel auto-compiles `worker/*.java` into `$SPINEL_HOME/worker-classes` and starts `SpinelWorker` automatically on first run.

## Commands

Run inside any existing Gradle project directory:

| Command | Description |
| :--- | :--- |
| `spinel build [module]` | Incrementally compile a module and its transitive dependencies |
| `spinel apk [module]` | Build, align, and sign a debug APK (defaults to `:app`) |
| `spinel run [module]` | Build and launch an Android APK via `adb`, or run a JVM desktop `mainClass` |
| `spinel package [module]` | Build and package a JVM/Compose desktop distribution (`lib-first/`, `lib/`, `native/`, `res/`, `jre/`, zip) |
| `spinel test [module]` | Compile and run JUnit 4/5 unit tests |
| `spinel check [module]` | Run in-process bytecode linkage check (`--prefix <pkg/>`) |
| `spinel r8 [module]` | Run in-process R8 shrinking (`--r8-mode DEX\|CLASSFILE --pg-conf <file>`) |
| `spinel watch [module]` | Watch source files and incrementally recompile on save |
| `spinel tasks [module]` | List custom tasks from `spinel.tasks.json` |
| `spinel clean [--all]` | Remove `build/spinel` (`--all` also clears Spinel's shared caches) |
| `spinel doctor` | Check JDK, Android SDK, Kotlin BTA, CMake/Ninja, caches, and `PATH` |
| `spinel status` | Check if `SpinelWorker` is running |
| `spinel stop` | Shut down `SpinelWorker` |

## Common Options

| Option | Description |
| :--- | :--- |
| `--offline` | Use only local caches (`$GRADLE_USER_HOME`, `~/.m2`, `$SPINEL_HOME`) with zero network requests |
| `-Pkey=value` | Pass Gradle project property overrides (used by conditional `settings.gradle.kts` / `build.gradle.kts`) |
| `--variant <name>` | Target build variant / flavor (default: `debug`) |
| `--out <dir>` | Explicit output directory (default: `<project>/build/spinel`) |
| `--verbose` / `-v` | Show dependency resolution, codegen, and worker RPC details |
| `--force` | Force repackaging even when inputs appear up-to-date |
| `--no-zip` | Skip creating the `.zip` archive during `spinel package` |
| `--strip-natives` | Strip non-host OS native binaries from packaged JARs |
| `--jlink-modules <list>` | Comma-separated JDK modules for `jlink` (auto-read from `jlinkModules` if declared in build script) |
| `--aapt2` / `--ndk` | Force incremental AAPT2 resource or NDK CMake compilation |
| `--compress-dex` | Deflate `classes*.dex` in APKs (~35% smaller APK vs `STORED`) |
| `--no-sign` | Skip APK signing |
| `--filter <pattern>` | Filter unit tests in `spinel test` |
| `--port <port>` | Worker TCP port (default: `19421`) |
| `--worker-xmx <size>` | Override auto-tuned JVM heap size (e.g. `2048m`, `4g`) |
| `--idle-timeout <sec>` | Worker idle auto-shutdown timeout in seconds (default: `1800`, `0` = never) |
| `--backend-threads <n>` | Kotlin JVM IR backend threads (default: `1`) |
| `--no-autostart` | Fail instead of auto-starting `SpinelWorker` |

## Examples

```bash
# Offline incremental Android build
spinel build :app --offline

# Build, install, and launch Android debug APK
spinel run :app

# Offline desktop distribution without zipping
spinel package :desktop:app -Pmy.desktop=true --no-zip --offline

# Run a single test class
spinel test :domain --filter ParserTest

# Check desktop bytecode for stray android/* references
spinel check :desktop:app --prefix android/
```
