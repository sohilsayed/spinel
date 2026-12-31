# Architecture

Spinel splits the build into two decoupled processes to avoid running both the Gradle daemon and Kotlin compiler daemon at the same time:

1. **`spinel` (C++17 CLI):** Parses Gradle files and TOML catalogs natively, computes FNV-1a file hashes against `files.manifest`, schedules modules in topological waves, and runs native CLI tools (`aapt2`, `aidl`, `cmake`, `ninja`, `jlink`, `zipalign`, `apksigner`, `adb`).
2. **`SpinelWorker` (single persistent JVM):** Listens on `127.0.0.1:19421` (auto-started on demand, auto-exits after idle timeout) and keeps Kotlin BTA 2.4.0, `javac`, D8, R8, Maven/GMM resolution, codegen, and packaging warm in one heap.

```mermaid
flowchart LR
    P["Gradle Project (unmodified)"] --> C["spinel (C++17)"]
    C -->|"FNV-1a diff vs files.manifest"| C
    C -->|"TCP 127.0.0.1:19421"| W["SpinelWorker (1 JVM)"]
    W --> MR["MavenResolver (GMM 1.1 / POM / Ivy)"]
    W --> CG["Codegen (MOKO, SQLDelight, ViewBinding, KSP, R.class)"]
    W --> BTA["Kotlin BTA 2.4.0 + javac"]
    W --> D8["D8 / R8 + APK / Desktop Packager"]
```

## 1. Native Project Loader (`src/project_loader.hpp`, `src/desktop_dsl.hpp`, `src/managed_task_dsl.hpp`, `src/dsl_helpers.hpp`, `src/toml_parser.hpp`)

Instead of invoking Gradle or maintaining separate build files, Spinel reads the project directly:

- `gradle.properties`, `local.properties`, and CLI `-P` overrides.
- `gradle/*.versions.toml` and custom catalogs declared in `settings.gradle[.kts]`.
- `settings.gradle[.kts]` (`include`, `projectDir`, `includeBuild`, `repositories`, `ivy` `patternLayout` repos, conditionals).
- `buildSrc/` and `includeBuild/` convention plugins, helper functions, and `@TaskAction` Java task classes.
- Per-module `build.gradle[.kts]` files (plugins, `android {}`, flavors, `BuildConfig`, `sourceSets`, `dependencies`, named configurations, `sqldelight`, `multiplatformResources`, `Copy`/`Sync`/`Jar` specs, and custom `DefaultTask` registrations).

## 2. Incremental Orchestration (`src/spinel.cpp`, `src/classpath.hpp`)

- **Wave scheduler:** Kahn's topological sort groups independent modules into parallel waves. Pure-codegen modules (MOKO, SQLDelight, pre-compile managed tasks) are kept in the graph even on a clean checkout with empty `build/` directories.
- **Content hashing:** Each module's sources, classpath signature, and compiler flags are hashed into `build/spinel/<module>/files.manifest`. Clean modules skip the JVM worker entirely.
- **Typed classpath:** `TypedClasspath` orders boot SDK, project classes, external JARs, and unpacked AARs deterministically and deduplicates conflicting versions.
- **Hardware auto-tuning:** Detects CPU cores and available RAM on Windows (`GlobalMemoryStatusEx`), Linux (`/proc/meminfo`), and macOS (`sysctl`) to pick `-Xmx` and wave concurrency automatically.

## 3. Persistent JVM Worker (`worker/`)

`SpinelWorker` uses a line-oriented TCP protocol (`COMMAND` -> `KEY=VALUE` lines -> `END` -> `CODE=<code> MS=<ms> ...`, optional `LOG:` / `FILE:` lines, then `DONE`).

Key components:

- **`SpinelWorker.java`:** Dispatcher for `PING`, `SHUTDOWN`, `BTA_COMPILE`, `JAVAC`, `D8`, `R8`, `PACKAGE_APK`, `PACKAGE_DESKTOP`, `CHECK_LINKAGE`, `RUN_TESTS`, `RESOLVE_DEPS`, `UNPACK_AAR`, `GRAFT_COMPILE_SHIMS`, `RESOLVE_ANDROID_STUBS`, `CODEGEN`, `RUN_TASK`, `RUN_MANAGED_TASK`, `EXTRACT_ZIP`, `REPACK_JAR`, and `PACK_CLASSES_JAR`.
- **`MavenResolver.java`:** Spec-compliant Gradle Module Metadata (GMM 1.1) 6-step attribute matcher, `dependencyConstraints`, BOM resolution, KMP `available-at` redirects (including non-transitive roots), POM fallback, classifiers, and Ivy `patternLayout` repos. Reuses `$GRADLE_USER_HOME` and `~/.m2` read-only before downloading into `$SPINEL_HOME/caches/modules-2`.
- **`CodegenRunner.java` & `SqlDelightRunner.java`:** In-process generators for MOKO Resources (Android XML + JVM `.properties` bundles), SQLDelight (in an isolated `URLClassLoader` so IntelliJ PSI never clashes with `kotlin-compiler-embeddable`), ViewBinding, Compose Resources, KSP, Android Manifest Merger, and `R.java` / `R.class`.
- **`ManagedTaskRunner.java`:** Compiles custom `buildSrc`/`includeBuild` `DefaultTask` Java classes against a small cached `org.gradle.api` stub set, synthesizes concrete subclasses for abstract managed getters with ASM, wires properties via `java.lang.reflect.Proxy`, and runs `@TaskAction` in-process.
- **`AarUnpacker.java` & `AndroidStubResolver.java`:** Extracts AAR `classes.jar` + synthesizes `<pkg>/R.class` via ASM; extracts and grafts Android SDK stubs for JVM desktop bridges.
- **`ArchiveOps.java`:** Filtered ZIP/AAR extraction (`EXTRACT_ZIP`) and JAR entry-exclusion repacking (`REPACK_JAR`).

## 4. Memory and GC

Spinel runs a single JVM with:

```text
-XX:+UseG1GC -XX:+UseStringDeduplication -XX:SoftRefLRUPolicyMSPerMB=0
```

`-XX:SoftRefLRUPolicyMSPerMB=0` lets G1GC reclaim compiler AST/PSI soft references between incremental builds instead of holding multi-gigabyte heaps. Heap size (`-Xmx`) is auto-tuned from available host RAM (capped at `4096m`) and can be overridden with `--worker-xmx`.
