# Research Findings & Roadmap

## Verified Engineering Findings (What Worked vs. Dead Ends)

### 1. Why Automatic Package Sharding (Tarjan SCC) Fails on Unmodified Monoliths
We ran Tarjan's Strongly Connected Components (SCC) analysis across `:app`'s `1,598` `.kt` files (`349` packages) to test whether a build tool could automatically split a monolithic `:app` module into parallel compilation units without modifying source code.
- **Result:** `1,438` files (**90.0%**) across `302` packages collapse into **one single circular SCC**. Only `103` files (**6.4%**) are acyclic non-Compose SCCs.
- **Conclusion:** Automatic module sharding cannot speed up unmodified monolithic `:app` modules. In-process Kotlin BTA incremental compilation + per-file hashing is the right architecture for unmodified projects.

### 2. Native Rust `kotlinc` (`qnox/krusty`) Status
We evaluated [`qnox/krusty`](https://github.com/qnox/krusty) ([krustythecompiler.dev](https://krustythecompiler.dev/), Apache-2.0):
- Passes `100.0%` (`10,081 / 10,081`) of the Kotlin JVM `codegen/box` test suite, supports `kotlinx.serialization`, and ships a Kotlin BTA drop-in JAR.
- **Current blocker:** Does not yet support **Jetpack Compose** or **Parcelize** compiler plugins, which modern Android apps require.
- **Takeaway:** Because `spinel` talks to Kotlin strictly through the **Build Tools API (BTA)** interface, swapping `kotlinc` for `krusty` later will be a classpath-level drop-in once Compose plugin support lands.

### 3. Debug vs. Release Split
- **Local dev (`spinel`):** Unshrunk debug builds with uncompressed `.dex`/`.so`, fast incremental BTA compilation, and 2.5-second repackaging.
- **Release (`Gradle` on GitHub Actions):** R8 full-mode shrinking, multi-ABI splits (`armeabi-v7a`, `arm64-v8a`, `x86`, `x86_64`), and release signing remain on CI where cold build time and RAM don't block local iteration.

## Current Limitations & Roadmap

1. **Automated Pre-Dex Cache for Third-Party JARs & Submodules:**
   - Today, you pass pre-dexed dependency `.dex` files via `--dex-dir`.
   - Next step: Add a `spinel --predex-deps` command that hashes each JAR in `build-graph.json`, dexes each JAR once into a shared cache (`~/.spinel/dex-cache/`), and merges them automatically with `:app` via `D8 MERGE`.
2. **Per-Class Incremental D8 Pipeline:**
   - `SpinelWorker` already supports `D8 PER_CLASS` and `D8 MERGE`. Wiring `spinel.cpp` to re-dex only the `.class` files modified by the last `BTA_COMPILE` call will bring full edit-to-installable-APK turnaround down to **~3–5 seconds**.
3. **Optional NDK / CMake Integration:**
   - Detect `CMakeLists.txt` targets during extraction and invoke `cmake`/`ninja` only when C/C++ sources change, caching `.so` outputs per ABI.
4. **AAPT2 Resource Compilation:**
   - Add incremental `aapt2 compile` + `aapt2 link` when `res/` files change so `resources.ap_` never needs a Gradle fallback during UI resource edits.
5. **Auto-Managed Worker Lifecycle:**
   - Automatically spawn `SpinelWorker` in the background on first `spinel` invocation (with idle timeout) instead of requiring a separate terminal command.
