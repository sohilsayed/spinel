# Architecture

`spinel` splits the build system into two small, decoupled processes so you get native-speed orchestration and file-change detection without paying Gradle's 2-JVM daemon overhead:

1. **`spinel` (C++17 binary, ~120 KB):** Parses `build-graph.json`, topologically sorts modules, computes fast FNV-1a content hashes against `files.manifest` to detect added/modified/deleted source files, auto-tunes compiler threading to the host device, and dispatches only changed work over localhost TCP.
2. **`SpinelWorker` (single persistent JVM):** Keeps Kotlin Build Tools API (BTA) 2.4.0, `kotlinc`, `javac`, D8, and the ZIP/APK packager warm in one JVM heap, avoiding JVM cold-start and classloading overhead on every edit.

```mermaid
flowchart LR
    G["Gradle Project (unmodified)"] -->|"one-time init script"| J["build-graph.json"]
    J --> C["spinel (C++17)"]
    C -->|"FNV-1a diff vs files.manifest"| C
    C -->|"TCP 127.0.0.1"| W["SpinelWorker (1 persistent JVM)"]
    W --> BTA["BTA 2.4.0 (Kotlin IC)"]
    W --> JV["javac (ToolProvider)"]
    W --> D8["D8 (Dex / Merge)"]
    W --> PK["PACKAGE_APK (ZIP/STORED)"]
    PK --> ZA["zipalign + apksigner"]
    ZA --> APK["Signed Debug APK"]
```

## 1. Read-Only Graph Extraction (`extractor/spinel-extract.gradle.kts`)

Instead of maintaining a second set of build files (like Bazel `BUILD` files), you run Gradle **once** (or whenever dependencies/modules change) with `--init-script spinel-extract.gradle.kts`. It inspects Gradle's resolved tasks in memory and writes `build-graph.json` containing:
- Module names and inter-module dependency edges.
- Source roots (`.kt` and `.java` files).
- Resolved compile classpaths (JARs and sibling module outputs).
- Kotlin compiler arguments and compiler plugins (Compose, Serialization, Parcelize, etc.).

No files in the target repository are modified.

## 2. C++17 Orchestrator (`src/spinel.cpp`)

- **Topological Sort:** Uses Kahn's algorithm on the module dependency graph so upstream modules compile before dependents (or targets a single module via `--module`).
- **Incremental Diffing (`files.manifest`):** Hashes every source file with 64-bit FNV-1a and compares against `<out>/<module>/files.manifest`.
  - If zero files changed and outputs exist, it skips the JVM entirely (~10 ms total wall time).
  - If files were added, modified, or removed, it sends the exact `MODIFIED` and `REMOVED` file lists to `SpinelWorker` so BTA runs an incremental compilation (`SourcesChanges.Known`) instead of rescanning the entire source tree.
- **Cross-Platform Hardware Auto-Tuning:**
  - **Windows (`#ifdef _WIN32`):** Uses Winsock2 (`ws2_32`), `GlobalMemoryStatusEx` for physical RAM, `;` classpath separators, and `.exe`/`.bat` suffixes for Android build-tools (`zipalign.exe`, `apksigner.bat`).
  - **Linux:** Reads `/proc/meminfo` (`MemTotal`) and `std::thread::hardware_concurrency()`.
  - **macOS:** Uses `sysctl` (`hw.memsize`) and `std::thread::hardware_concurrency()`.
  - Automatically computes `-Xbackend-threads` from available CPU cores and RAM so low-RAM laptops don't OOM while high-core desktops saturate their CPUs.

## 3. Persistent JVM Worker (`worker/SpinelWorker.java`)

`SpinelWorker` listens on `127.0.0.1:<port>` using a simple line-oriented text protocol (`COMMAND` -> key/value lines -> `END` -> `CODE=<code> MS=<ms> [...]`, optional `LOG:<msg>` lines, then `DONE`).

Supported commands:
- **`PING`:** Lightweight health check returning `CODE=0 MS=0 PONG KOTLIN=<ver>`. Used by `spinel --status` and auto-start readiness polling.
- **`BTA_COMPILE`:** Invokes Kotlin Build Tools API 2.4.0 (`JvmPlatformToolchain`) in-process with `-Xuse-fast-jar-file-system` and raw `.class` directory output. Supports both `CLEAN` and `INC` (incremental) modes with persistent IC caches on disk and captures compiler diagnostics via `KotlinLogger`.
- **`JAVAC`:** Compiles `.java` sources in-process via `ToolProvider.getSystemJavaCompiler()`, avoiding a `javac` subprocess fork.
- **`D8`:** Runs `com.android.tools.r8.D8` in-process in three modes:
  - `INTERMEDIATE`: Dexes third-party JARs or submodule classes into cached `.dex.zip` archives.
  - `PER_CLASS`: Emits per-class `.dex` files for only the `.class` files modified since the last build.
  - `MERGE`: Merges per-class `.dex` files + pre-dexed third-party JARs + submodule `.dex.zip`s into final `classes*.dex`.
- **`PACKAGE_APK`:** Pure-Java cross-platform APK assembler (no `zip` CLI dependency). Copies `resources.ap_`, adds `classes*.dex` and `lib/<abi>/*.so` entries as **uncompressed (`ZipEntry.STORED`)** with CRC32 precomputed (matching Android's modern `useLegacyPackaging = false` requirement for direct mmap loading), and deflates `assets/`.
- **`SHUTDOWN`:** Cleanly closes the server socket and exits `0` (invoked by `spinel --shutdown --port <p>`). `SpinelWorker` also supports an automatic idle shutdown timeout (default `1800`s).

## 4. Memory & GC Strategy

Gradle runs two heavyweight JVMs simultaneously (the Gradle daemon + the Kotlin compiler daemon), routinely hitting 4–5.5 GB RSS on large Compose apps. `spinel` eliminates the Gradle daemon completely and runs the single `SpinelWorker` JVM with:

```text
-Xmx1536m -XX:+UseG1GC -XX:+UseStringDeduplication -XX:SoftRefLRUPolicyMSPerMB=0
```

- `-XX:SoftRefLRUPolicyMSPerMB=0` forces G1GC to reclaim compiler AST/PSI soft references aggressively between incremental compilations instead of letting the heap balloon.
- `-XX:+UseStringDeduplication` collapses duplicate symbol/descriptor strings across thousands of `.class` and Compose IR nodes.
- For **cold clean builds** of very large modules (1,500+ Compose files), give the worker `-Xmx3g` or `-Xmx4g`; for **warm incremental development**, `-Xmx1536m` keeps peak RSS (`VmHWM`) around **1.09 GB**.
