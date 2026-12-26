# Benchmarks

All measurements below were captured on the unmodified [Chimahon](https://github.com/Chimahon/chimahon) Android app (Kotlin 2.4.0 + Jetpack Compose) on a constrained **2 vCPU / 7.8 GB RAM** Linux machine (Android SDK 36, build-tools 35.0.0).

## 1. Gradle 9.3.1 vs `spinel` + BTA 2.4.0 (`:app` — 1,601 `.kt` + 31 `.java` = 1,632 files)

| Scenario | Gradle 9.3.1 | `spinel` (BTA 2.4.0) | Improvement |
| :--- | :--- | :--- | :--- |
| Cold clean compile (`:app` alone) | `545.90 s` (`9m 05s`) | `217.8 s` (`3m 38s`) | **2.5x faster** |
| Warm no-op check | `1.98 s` | `10 ms` (C++ hash) / `321–466 ms` (BTA) | **~4x–198x faster** |
| Warm 1-file edit (`FFmpegUtils.kt`) | `5.98 s` | `1.01 s` (`1,012 ms`) | **5.9x faster** |
| Warm 5-line code change | — | `1.63 s` | — |
| Warm 3-file cross-package edit (incl. `@Composable` `HomeScreen.kt`) | — | `6.60 s` | — |
| Warm add 2 new files (1 plain + 1 `@Composable`) | — | `1.18 s` | — |
| Warm delete 2 files | — | `0.72 s` | — |
| Peak RAM (warm worker, `-Xmx1536m`) | `5,453 MB` (2 JVMs) | **`1,090 MB`** (`VmHWM`) | **5.0x lower RAM** |
| Build cache / output disk footprint | `~6.3 GB` (`2.9 GB` Gradle home + `3.4 GB` `*/build/`) | **`148 MB`** (`118 MB` classes + `30 MB` IC cache) | **>20x smaller build dir** |

## 2. Smaller Module Benchmark (`:domain` — 357 `.kt` files)

| Metric | `spinel` (BTA 2.4.0) |
| :--- | :--- |
| Cold clean compile (cold JVM) | `24.54 s` |
| Warm no-op | `32 ms` |
| Warm 1-file edit | `771 ms` |
| Peak RAM (`VmHWM`) | `863 MB` |
| Disk output | `7.6 MB` (`4.7 MB` classes + `2.9 MB` IC cache) |

## 3. Kotlin Build Tools API (BTA) 2.4.0 Footprint

BTA adds only **3.85 MB** on top of the standard `kotlin-compiler-embeddable` JAR:

| Artifact | Size |
| :--- | :--- |
| `kotlin-compiler-embeddable-2.4.0.jar` | `57.56 MB` |
| `kotlin-build-tools-api-2.4.0.jar` (0 transitive deps) | `0.30 MB` |
| `kotlin-build-tools-impl-2.4.0.jar` | `3.01 MB` |
| `kotlin-build-tools-cri-impl-2.4.0.jar` | `0.54 MB` |

## 4. Full Debug APK Packaging Breakdown (`chimahon-full-debug.apk`)

Measured on a `106 MiB` (`110.25 MB` decimal) v2+v3 signed debug APK (`apksigner verify --verbose` PASS):

| Step | Time |
| :--- | :--- |
| One-time cold D8 (`14,723` `:app` `.class` files -> 2 DEX files, 2 vCPUs) | `~95 s` |
| No-op compile check | `10 ms` |
| `PACKAGE_APK` (DEX + 25 `.so` libs + resources + assets) | `734 ms` |
| `zipalign -f -p 4` | `304 ms` |
| `apksigner` (v2 + v3) | `1,530 ms` |
| **Total repackage + sign wall time** | **`2.59 s` (`2,586 ms`)** |

### Why This Test APK Is 106 MiB vs Gradle's ~140 MB Debug APK

Our verified test APK contains:
- **`:app` DEX (uncompressed):** `36.38 MB` (`classes.dex` + `classes2.dex` from `:app`'s 14,723 `.class` files)
- **Prebuilt `arm64-v8a` `.so` libraries (uncompressed):** `67.70 MB` (25 libs: `libavcodec.so`, `libgojni.so`, `libavformat.so`, `libmpv.so`, `libLiteRt.so`, `libimagedecoder.so`, etc.)
- **Resources (`resources.ap_`):** `4.66 MB` compressed (`4,474` entries)
- **Assets + signing metadata:** `0.51 MB` compressed

The remaining **~30–34 MB** in Gradle's full `arm64-v8a` debug APK comes from:
1. **Third-party Maven dependency DEX (`classes3.dex`..`classesN.dex`):** Chimahon's `:app` compile classpath has **265 Maven JARs (`229.96 MB` of `.class`/JAR data)** (Compose, AndroidX, Material3, Kotlin stdlib, OkHttp, Coil, Media3, etc.). Unshrunk debug DEX for those libraries + Chimahon's other 15 Gradle submodules (`17.7 MB` of `.class` files across `:data`, `:chimahon`, `:domain`, `:source-api`, `:presentation-core`, etc.) accounts for the bulk of the difference.
2. **NDK-compiled C++ submodules:** Chimahon has 4 `CMakeLists.txt` targets (`chimahon-local-ocr`, `chimahon`, `dictionary-renderer-core`) built with Android NDK `29.0.14206865`, which were not compiled in the disk-constrained test VM.
