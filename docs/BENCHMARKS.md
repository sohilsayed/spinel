# Benchmarks

## Linux (Gradle 9.3.1 vs spinel)

Measured on an unmodified multi-module Jetpack Compose Android app (1,632 files in `:app`, Kotlin 2.4.0) on a 2 vCPU / 7.8 GB RAM Linux VM (Android SDK 36, build-tools 35.0.0):

| Scenario | Gradle 9.3.1 | spinel |
| :--- | :--- | :--- |
| Cold clean compile (`:app`) | 9m 05s | 3m 38s |
| Warm no-op check | 1.98 s | 10 ms (C++ hash) / 321-466 ms (BTA) |
| Warm 1-file edit | 5.98 s | 1.01 s |
| Warm 5-line edit | - | 1.63 s |
| Warm 3-file cross-package edit | - | 6.60 s |
| Add 2 files | - | 1.18 s |
| Delete 2 files | - | 0.72 s |
| Peak RAM (warm worker, `-Xmx1536m`) | 5,453 MB (2 JVMs) | 1,090 MB |
| Output size (`:app`) | ~3.4 GB | 148 MB |

Smaller module (`:domain`, 357 `.kt` files): cold JVM compile 24.54 s, warm no-op 32 ms, warm 1-file edit 771 ms, peak RAM 863 MB, output 7.6 MB.

Debug APK repackaging (106 MiB v2+v3 signed APK, after one-time cold D8 ~95 s): `PACKAGE_APK` 734 ms, `zipalign` 304 ms, `apksigner` 1,530 ms, total 2.59 s.

## Windows PC (Offline Multi-Repo and Desktop)

Measured on an 8-core Windows PC (JDK 17/23, Kotlin BTA 2.4.0, `--offline`, zero Gradle invocations):

- **Desktop packaging (up-to-date check):** 2.1 s
- **Desktop repackaging (`app-classes.jar` + 221 JARs):** 15.8 s
- **Desktop clean-clone `--offline` (9 modules, MOKO `.properties` bundles, SQLDelight, `GenDesktopStubsTask`, CMake/Ninja 410 targets + 4 JNI DLLs, `jlink` JRE):** completed end-to-end with zero network downloads; per-stage timings were 18 ms loader, ~16.8 s MOKO i18n wave, 5.4 s `dex2jvm` + `android-shims`, 38.7 s `bridges:core`, 43.7 s `bridges:data` (incl. SQLDelight), 4.6 s `app` pre-compile, and 15.2 s CMake configure before native compile.
- **Android multi-repo warm checks:** `mangabaka-compose` 24 ms, `canopus` 210 ms, `mihon` (16 modules) 921 ms - 2.99 s.

## Kotlin BTA 2.4.0 JAR Footprint

BTA adds 3.85 MB over `kotlin-compiler-embeddable-2.4.0.jar` (57.56 MB): `kotlin-build-tools-api` 0.30 MB, `kotlin-build-tools-impl` 3.01 MB, `kotlin-build-tools-cri-impl` 0.54 MB.
