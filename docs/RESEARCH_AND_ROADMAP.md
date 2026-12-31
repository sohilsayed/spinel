# Research, Limitations, and Roadmap

## Engineering Findings

### 1. Automatic Package Sharding (Tarjan SCC) Fails on Unmodified Monoliths
Running Tarjan's Strongly Connected Components (SCC) analysis across a 1,598-file (`349`-package) Android `:app` module showed that `1,438` files (**90.0%**) collapse into a single circular SCC, with only `103` files (**6.4%**) in acyclic non-Compose SCCs. Automatic intra-module sharding cannot parallelize unmodified monolithic modules; in-process Kotlin BTA incremental compilation with per-file hashing is the right approach.

### 2. Native Rust `kotlinc` (`qnox/krusty`)
Evaluated [`qnox/krusty`](https://github.com/qnox/krusty) (Apache-2.0): passes the Kotlin JVM `codegen/box` suite and ships a BTA drop-in JAR, but does not yet support Jetpack Compose or Parcelize compiler plugins. Because Spinel talks to Kotlin strictly through the Build Tools API (BTA), swapping backends later is a classpath-level change.

## Current Limitations

- **Static Gradle DSL parsing:** Spinel parses `settings.gradle[.kts]` and `build.gradle[.kts]` structurally in C++ rather than executing Groovy or Kotlin build scripts. Complex imperative logic, dynamic task graphs generated at runtime, or arbitrary third-party Gradle plugins are not executed.
- **Custom `buildSrc` / `includeBuild` tasks:** `ManagedTaskRunner` supports Java `DefaultTask` classes using standard Gradle property types (`Property`, `ListProperty`, `RegularFileProperty`, `DirectoryProperty`, `ConfigurableFileCollection`) and `@TaskAction`. Tasks written in Kotlin (`.kt`) inside `buildSrc` or relying on deep Gradle internal APIs (`Project`, `ExecOperations`, `WorkerExecutor`, `ComponentMetadataRule`) are not yet executed in-process.
- **KMP targets:** Focuses on Android and JVM/Desktop KMP targets. Native (`iosArm64`, `linuxX64`, `mingwX64`), JS, and Wasm targets are not supported.
- **Annotation processors & AGP transforms:** KSP standalone is supported, while legacy `kapt` and custom AGP bytecode-transform plugins (e.g. Hilt/Dagger Gradle plugin transforms, Firebase Crashlytics mapping uploads) are not.
- **Android release packaging:** Debug APKs (AAPT2, AIDL, Manifest Merger, ViewBinding, R.class, two-tier D8, zipalign, apksigner) and R8 shrinking work, but Play Store `.aab` bundles, multi-ABI APK splits, and full release signing configs are better left to Gradle on CI.
- **Groovy `build.gradle` edge cases:** Most testing has focused on Kotlin DSL (`build.gradle.kts`) projects; dynamic Groovy syntax (`ext`, `def`, closures with implicit delegates) has narrower coverage.

## Roadmap

1. **Parser-only Kotlin PSI (`KtsAstReader`):** Replace C++ string/brace scanning for `build.gradle.kts` with `kotlin-compiler-embeddable`'s parser-only PSI inside `SpinelWorker` for cleaner, rock-solid DSL extraction.
2. **Kotlin `buildSrc` task support:** Compile Kotlin `DefaultTask` classes in `ManagedTaskRunner` alongside Java tasks.
3. **Android App Bundle (`.aab`) & multi-ABI splits:** Add `bundletool` / split-APK packaging for release workflows.
4. **Deeper KSP / Hilt integration:** Auto-wire KSP processor classpaths and generated source roots from `ksp(...)` dependencies without manual flags.
