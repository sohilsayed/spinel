import java.io.File

fun jsonEscape(s: String): String {
    val sb = StringBuilder(s.length + 2)
    sb.append('"')
    for (c in s) {
        when (c) {
            '"' -> sb.append("\\\"")
            '\\' -> sb.append("\\\\")
            '\n' -> sb.append("\\n")
            '\r' -> sb.append("\\r")
            '\t' -> sb.append("\\t")
            else -> if (c.code < 0x20) sb.append(String.format("\\u%04x", c.code)) else sb.append(c)
        }
    }
    sb.append('"')
    return sb.toString()
}

fun jsonArray(items: List<String>): String =
    items.joinToString(",", "[", "]") { jsonEscape(it) }

gradle.projectsEvaluated {
    val rootProj = gradle.rootProject
    val outFile = File(
        System.getProperty("spinel.graphOut")
            ?: File(rootProj.projectDir, ".spinel/build-graph.json").absolutePath
    )
    val partsDir = File(outFile.parentFile, "parts")
    val subTasks = mutableListOf<org.gradle.api.tasks.TaskProvider<*>>()

    for (p in rootProj.subprojects.sortedBy { it.path }) {
        val t = p.tasks.register("exportSpinelModule") {
            doLast {
                partsDir.mkdirs()
                val kotlinTask = listOf(
                    "compileKotlinJvm",
                    "compileKotlinDesktop",
                    "compileDebugKotlin",
                    "compileDebugKotlinAndroid",
                    "compileKotlin"
                ).firstNotNullOfOrNull { name -> p.tasks.findByName(name) }

                val javaTask = listOf(
                    "compileJvmMainJava",
                    "compileDesktopMainJava",
                    "compileDebugJavaWithJavac",
                    "compileJava"
                ).firstNotNullOfOrNull { name -> p.tasks.findByName(name) }
                val compileTask = kotlinTask ?: javaTask ?: return@doLast
                val cls = compileTask.javaClass

                val sources = mutableSetOf<String>()
                try {
                    val fc = cls.getMethod("getSources").invoke(compileTask) as org.gradle.api.file.FileCollection
                    fc.files.filter { it.isFile && (it.name.endsWith(".kt") || it.name.endsWith(".java")) }
                        .forEach { sources.add(it.absolutePath) }
                } catch (_: Throwable) {}
                try {
                    val fc = cls.getMethod("getSource").invoke(compileTask) as org.gradle.api.file.FileCollection
                    fc.files.filter { it.isFile && (it.name.endsWith(".kt") || it.name.endsWith(".java")) }
                        .forEach { sources.add(it.absolutePath) }
                } catch (_: Throwable) {}
                // Also capture companion Java sources (e.g., KMP jvmMain/java with withJava())
                if (javaTask != null && javaTask !== compileTask) {
                    try {
                        val fc = javaTask.javaClass.getMethod("getSource").invoke(javaTask) as org.gradle.api.file.FileCollection
                        fc.files.filter { it.isFile && it.name.endsWith(".java") }
                            .forEach { sources.add(it.absolutePath) }
                    } catch (_: Throwable) {}
                }

                // Discover SQLDelight codegen tasks & .sq schema directories for targeted codegen sync
                val sqldelightTasks = mutableListOf<String>()
                val sqldelightDirs = mutableSetOf<String>()
                for (tName in p.tasks.names) {
                    if (tName.startsWith("generate") && tName.endsWith("Interface") &&
                        (tName.contains("Database") || tName.contains("SqlDelight")) &&
                        !tName.contains("Test") && !tName.contains("Release")
                    ) {
                        val st = p.tasks.findByName(tName) ?: continue
                        sqldelightTasks.add(st.path)
                        try {
                            val sfMethod = st.javaClass.methods.firstOrNull {
                                (it.name == "getSourceFolders" || it.name == "getSourceFiles") && it.parameterCount == 0
                            }
                            val sf = sfMethod?.invoke(st)
                            if (sf is org.gradle.api.file.FileCollection) {
                                sf.files.forEach { f ->
                                    val dir = if (f.isDirectory) f else f.parentFile
                                    if (dir != null && dir.isDirectory) sqldelightDirs.add(dir.absolutePath)
                                }
                            } else if (sf is Iterable<*>) {
                                sf.forEach { item ->
                                    if (item is File && item.isDirectory) sqldelightDirs.add(item.absolutePath)
                                }
                            }
                        } catch (_: Throwable) {}
                        if (sqldelightDirs.isEmpty()) {
                            try {
                                st.inputs.files.files.forEach { f ->
                                    if (f.isFile && (f.name.endsWith(".sq") || f.name.endsWith(".sqm"))) {
                                        f.parentFile?.let { d -> sqldelightDirs.add(d.absolutePath) }
                                    } else if (f.isDirectory && f.name.contains("sqldelight", ignoreCase = true)) {
                                        sqldelightDirs.add(f.absolutePath)
                                    }
                                }
                            } catch (_: Throwable) {}
                        }
                    }
                }

                val commonSources = mutableSetOf<String>()
                try {
                    val m = cls.methods.firstOrNull {
                        it.name.startsWith("getCommonSourceSet") && it.parameterCount == 0
                    }
                    if (m != null) {
                        val fc = m.invoke(compileTask) as org.gradle.api.file.FileCollection
                        fc.files.filter { it.isFile && (it.name.endsWith(".kt") || it.name.endsWith(".java")) }
                            .forEach { commonSources.add(it.absolutePath) }
                    }
                } catch (_: Throwable) {}

                val allLibPaths = try {
                    val fc = cls.getMethod("getLibraries").invoke(compileTask) as org.gradle.api.file.FileCollection
                    fc.files.map { it.absolutePath }
                } catch (_: Throwable) {
                    try {
                        val fc = cls.getMethod("getClasspath").invoke(compileTask) as org.gradle.api.file.FileCollection
                        fc.files.map { it.absolutePath }
                    } catch (_: Throwable) { emptyList() }
                }
                val libraries = allLibPaths.filter { path ->
                    File(path).exists() || rootProj.subprojects.any { other ->
                        other.path != p.path && path.startsWith(other.projectDir.absolutePath + File.separator)
                    }
                }.toMutableList()

                // Also capture any raw .aar files from compile configurations (e.g., KMP desktop aar-bridge)
                for (cfgName in listOf("desktopCompileClasspath", "jvmCompileClasspath", "compileClasspath")) {
                    val cfg = p.configurations.findByName(cfgName) ?: continue
                    if (!cfg.isCanBeResolved) continue
                    try {
                        cfg.incoming.artifactView { isLenient = true }.files.forEach { f ->
                            if (f.isFile && f.name.endsWith(".aar") && !libraries.contains(f.absolutePath)) {
                                libraries.add(f.absolutePath)
                            }
                        }
                    } catch (_: Throwable) {}
                }

                val pluginCp = try {
                    val fc = cls.getMethod("getPluginClasspath").invoke(compileTask) as org.gradle.api.file.FileCollection
                    fc.files.filter { it.exists() }.map { it.absolutePath }
                } catch (_: Throwable) { emptyList() }

                val rawArgs = try {
                    val m = cls.getMethod("getSerializedCompilerArgumentsIgnoreClasspathIssues")
                    (m.invoke(compileTask) as List<*>).map { it.toString() }
                } catch (_: Throwable) { emptyList() }

                val depModules = mutableSetOf<String>()
                for (cpEntry in allLibPaths) {
                    for (other in rootProj.subprojects) {
                        if (other.path != p.path && cpEntry.startsWith(other.projectDir.absolutePath + File.separator)) {
                            depModules.add(other.path)
                        }
                    }
                }

                // Phase 4: Android resources, manifest, BuildConfig, AIDL, and NDK/CMake metadata (read-only)
                var applicationId = ""
                var namespace = ""
                var versionCode = ""
                var versionName = ""
                val buildConfigFields = mutableListOf<String>()
                var manifestFile = ""
                val resDirs = mutableListOf<String>()
                val assetsDirs = mutableListOf<String>()
                val aidlDirs = mutableListOf<String>()
                var cmakePath = ""
                try {
                    val androidExt = p.extensions.findByName("android")
                    if (androidExt != null) {
                        val acls = androidExt.javaClass
                        try { namespace = acls.getMethod("getNamespace").invoke(androidExt)?.toString() ?: "" } catch (_: Throwable) {}
                        try {
                            val dc = acls.getMethod("getDefaultConfig").invoke(androidExt)
                            if (dc != null) {
                                try { applicationId = dc.javaClass.getMethod("getApplicationId").invoke(dc)?.toString() ?: "" } catch (_: Throwable) {}
                                try { versionCode = dc.javaClass.getMethod("getVersionCode").invoke(dc)?.toString() ?: "" } catch (_: Throwable) {}
                                try { versionName = dc.javaClass.getMethod("getVersionName").invoke(dc)?.toString() ?: "" } catch (_: Throwable) {}
                                try {
                                    val fields = dc.javaClass.getMethod("getBuildConfigFields").invoke(dc) as? Map<*, *>
                                    fields?.values?.forEach { cf ->
                                        if (cf != null) {
                                            val t = cf.javaClass.getMethod("getType").invoke(cf)?.toString() ?: ""
                                            val n = cf.javaClass.getMethod("getName").invoke(cf)?.toString() ?: ""
                                            val v = cf.javaClass.getMethod("getValue").invoke(cf)?.toString() ?: ""
                                            if (t.isNotEmpty() && n.isNotEmpty()) buildConfigFields.add("$t|$n|$v")
                                        }
                                    }
                                } catch (_: Throwable) {}
                            }
                        } catch (_: Throwable) {}
                        try {
                            val enb = acls.getMethod("getExternalNativeBuild").invoke(androidExt)
                            val cm = enb?.javaClass?.getMethod("getCmake")?.invoke(enb)
                            val cmFile = cm?.javaClass?.getMethod("getPath")?.invoke(cm) as? File
                            if (cmFile != null && cmFile.isFile) cmakePath = cmFile.absolutePath
                        } catch (_: Throwable) {}
                    }
                } catch (_: Throwable) {}
                val mainManifest = File(p.projectDir, "src/main/AndroidManifest.xml")
                if (mainManifest.isFile) manifestFile = mainManifest.absolutePath
                listOf("src/main/res", "src/debug/res").map { File(p.projectDir, it) }
                    .filter { it.isDirectory }.forEach { resDirs.add(it.absolutePath) }
                listOf("src/main/assets", "src/debug/assets").map { File(p.projectDir, it) }
                    .filter { it.isDirectory }.forEach { assetsDirs.add(it.absolutePath) }
                listOf("src/main/aidl", "src/debug/aidl").map { File(p.projectDir, it) }
                    .filter { it.isDirectory }.forEach { aidlDirs.add(it.absolutePath) }
                if (cmakePath.isEmpty()) {
                    listOf("src/main/cpp/CMakeLists.txt", "CMakeLists.txt").map { File(p.projectDir, it) }
                        .firstOrNull { it.isFile }?.let { cmakePath = it.absolutePath }
                }

                // Desktop / JVM application mainClass, JavaExec jvmArgs/systemProperties, workingDir & runtimeClasspath
                var mainClass = ""
                val runJvmArgs = mutableListOf<String>()
                var runWorkingDir = ""
                val runtimeCp = mutableListOf<String>()

                val runTask = listOf("run", "desktopRun", "runJvm")
                    .firstNotNullOfOrNull { name -> p.tasks.findByName(name) as? org.gradle.api.tasks.JavaExec }
                    ?: p.tasks.withType(org.gradle.api.tasks.JavaExec::class.java).firstOrNull {
                        it.name.contains("run", ignoreCase = true)
                    }

                if (runTask != null) {
                    try { mainClass = runTask.mainClass.orNull ?: "" } catch (_: Throwable) {}
                    try { runWorkingDir = runTask.workingDir.absolutePath } catch (_: Throwable) {}
                    try {
                        runTask.jvmArgs?.forEach { a -> if (a.isNotEmpty()) runJvmArgs.add(a) }
                    } catch (_: Throwable) {}
                    try {
                        runTask.systemProperties.forEach { (k, v) ->
                            if (k != null && v != null) runJvmArgs.add("-D$k=$v")
                        }
                    } catch (_: Throwable) {}
                    try {
                        runTask.classpath.files.forEach { f ->
                            if (f.exists() && !runtimeCp.contains(f.absolutePath)) runtimeCp.add(f.absolutePath)
                        }
                    } catch (_: Throwable) {}
                }

                // Generic custom producer task discovery (zero project-specific porting):
                // Inspect dependencies of compileTask & runTask and export any custom producer task
                // with declared outputs as "taskPath|out1|out2|..." so spinel runs it automatically
                // ONLY when one of its outputs is missing on disk.
                val prepTasks = mutableListOf<String>()
                val prepSeen = mutableSetOf<String>()
                fun isStandardBuildTask(name: String): Boolean {
                    val l = name.lowercase()
                    return l.startsWith("compile") || l.startsWith("classes") || l == "jar" ||
                        (l.endsWith("jar") && !l.contains("patch") && !l.contains("strip")) ||
                        l.startsWith("process") || l.contains("processresources") || l.startsWith("check") || l.startsWith("test") ||
                        (l.startsWith("generate") && l.endsWith("interface")) ||
                        l.startsWith("generatemr") || l.startsWith("ksp") || l.startsWith("kapt")
                }
                for (rt in listOfNotNull(compileTask, runTask)) {
                    try {
                        for (dep in rt.taskDependencies.getDependencies(rt)) {
                            if (isStandardBuildTask(dep.name)) continue
                            if (!prepSeen.add(dep.path)) continue
                            val outs = try {
                                dep.outputs.files.files.map { it.absolutePath }.distinct()
                            } catch (_: Throwable) { emptyList() }
                            if (outs.isNotEmpty()) {
                                prepTasks.add(dep.path + "|" + outs.joinToString("|"))
                            }
                        }
                    } catch (_: Throwable) {}
                }

                if (mainClass.isEmpty()) {
                    try {
                        val appExt = p.extensions.findByName("application")
                        if (appExt != null) {
                            val mc = appExt.javaClass.getMethod("getMainClass").invoke(appExt)
                            mainClass = mc?.javaClass?.getMethod("getOrNull")?.invoke(mc)?.toString() ?: ""
                        }
                    } catch (_: Throwable) {}
                }
                if (mainClass.isEmpty()) {
                    try {
                        val composeExt = p.extensions.findByName("compose")
                        val desktop = composeExt?.javaClass?.getMethod("getExtensions")?.invoke(composeExt)
                            ?.let { it.javaClass.getMethod("findByName", String::class.java).invoke(it, "desktop") }
                        val dApp = desktop?.javaClass?.getMethod("getApplication")?.invoke(desktop)
                        mainClass = dApp?.javaClass?.getMethod("getMainClass")?.invoke(dApp)?.toString() ?: ""
                    } catch (_: Throwable) {}
                }
                if (runtimeCp.isEmpty() && mainClass.isNotEmpty()) {
                    for (rcfgName in listOf("jvmRuntimeClasspath", "desktopRuntimeClasspath", "runtimeClasspath")) {
                        val rcfg = p.configurations.findByName(rcfgName) ?: continue
                        if (!rcfg.isCanBeResolved) continue
                        try {
                            rcfg.incoming.artifactView { isLenient = true }.files.forEach { f ->
                                if (f.exists() && !runtimeCp.contains(f.absolutePath)) runtimeCp.add(f.absolutePath)
                            }
                        } catch (_: Throwable) {}
                        if (runtimeCp.isNotEmpty()) break
                    }
                }

                // Android runtime classpath (dynamic DEX dependency scan):
                // compileClasspath omits runtime-only transitive artifacts (e.g.
                // androidx.tracing:tracing), so capture the resolved runtime
                // classpath for APK DEX packaging as well.
                if (runtimeCp.isEmpty() && p.plugins.hasPlugin("com.android.application")) {
                    for (rcfgName in listOf("debugRuntimeClasspath", "runtimeClasspath")) {
                        val rcfg = p.configurations.findByName(rcfgName) ?: continue
                        if (!rcfg.isCanBeResolved) continue
                        try {
                            rcfg.incoming.artifactView { isLenient = true }.files.forEach { f ->
                                if (f.exists() && !runtimeCp.contains(f.absolutePath)) runtimeCp.add(f.absolutePath)
                            }
                        } catch (_: Throwable) {}
                        if (runtimeCp.isNotEmpty()) break
                    }
                }

                // Unit test metadata (for `spinel test` / testDebugUnitTest)
                val testTask = listOf(
                    "compileDebugUnitTestKotlin",
                    "compileDesktopTestKotlin",
                    "compileTestKotlinJvm",
                    "compileTestKotlin",
                    "compileTestJava"
                ).firstNotNullOfOrNull { name -> p.tasks.findByName(name) }

                val testSources = mutableSetOf<String>()
                val testLibraries = mutableListOf<String>()
                val testPluginCp = mutableListOf<String>()
                val testArgs = mutableListOf<String>()
                val testRuntimeCp = mutableListOf<String>()

                if (testTask != null) {
                    val tcls = testTask.javaClass
                    try {
                        val fc = tcls.getMethod("getSources").invoke(testTask) as org.gradle.api.file.FileCollection
                        fc.files.filter { it.isFile && (it.name.endsWith(".kt") || it.name.endsWith(".java")) }
                            .forEach { testSources.add(it.absolutePath) }
                    } catch (_: Throwable) {}
                    try {
                        val fc = tcls.getMethod("getSource").invoke(testTask) as org.gradle.api.file.FileCollection
                        fc.files.filter { it.isFile && (it.name.endsWith(".kt") || it.name.endsWith(".java")) }
                            .forEach { testSources.add(it.absolutePath) }
                    } catch (_: Throwable) {}

                    val rawTestLibs = try {
                        val fc = tcls.getMethod("getLibraries").invoke(testTask) as org.gradle.api.file.FileCollection
                        fc.files.map { it.absolutePath }
                    } catch (_: Throwable) {
                        try {
                            val fc = tcls.getMethod("getClasspath").invoke(testTask) as org.gradle.api.file.FileCollection
                            fc.files.map { it.absolutePath }
                        } catch (_: Throwable) { emptyList() }
                    }
                    rawTestLibs.filter { path ->
                        File(path).exists() || rootProj.subprojects.any { other ->
                            path.startsWith(other.projectDir.absolutePath + File.separator)
                        }
                    }.forEach { testLibraries.add(it) }

                    try {
                        val fc = tcls.getMethod("getPluginClasspath").invoke(testTask) as org.gradle.api.file.FileCollection
                        fc.files.filter { it.exists() }.forEach { testPluginCp.add(it.absolutePath) }
                    } catch (_: Throwable) {}

                    try {
                        val m = tcls.getMethod("getSerializedCompilerArgumentsIgnoreClasspathIssues")
                        (m.invoke(testTask) as List<*>).forEach { testArgs.add(it.toString()) }
                    } catch (_: Throwable) {}

                    for (trCfgName in listOf(
                        "debugUnitTestRuntimeClasspath",
                        "desktopTestRuntimeClasspath",
                        "jvmTestRuntimeClasspath",
                        "testRuntimeClasspath"
                    )) {
                        val trCfg = p.configurations.findByName(trCfgName) ?: continue
                        if (!trCfg.isCanBeResolved) continue
                        try {
                            trCfg.incoming.artifactView { isLenient = true }.files.forEach { f ->
                                if (f.exists() && !testRuntimeCp.contains(f.absolutePath)) testRuntimeCp.add(f.absolutePath)
                            }
                        } catch (_: Throwable) {}
                        if (testRuntimeCp.isNotEmpty()) break
                    }
                }

                val modObj = buildString {
                    append("{")
                    append("\"path\":").append(jsonEscape(p.path)).append(",")
                    append("\"dir\":").append(jsonEscape(p.projectDir.absolutePath)).append(",")
                    append("\"buildDir\":").append(jsonEscape(p.layout.buildDirectory.asFile.get().absolutePath)).append(",")
                    append("\"task\":").append(jsonEscape(compileTask.name)).append(",")
                    append("\"applicationId\":").append(jsonEscape(applicationId)).append(",")
                    append("\"namespace\":").append(jsonEscape(namespace)).append(",")
                    append("\"versionCode\":").append(jsonEscape(versionCode)).append(",")
                    append("\"versionName\":").append(jsonEscape(versionName)).append(",")
                    append("\"mainClass\":").append(jsonEscape(mainClass)).append(",")
                    append("\"runWorkingDir\":").append(jsonEscape(runWorkingDir)).append(",")
                    append("\"runJvmArgs\":").append(jsonArray(runJvmArgs)).append(",")
                    append("\"runtimeClasspath\":").append(jsonArray(runtimeCp)).append(",")
                    append("\"testSources\":").append(jsonArray(testSources.sorted())).append(",")
                    append("\"testClasspath\":").append(jsonArray(testLibraries)).append(",")
                    append("\"testRuntimeClasspath\":").append(jsonArray(testRuntimeCp)).append(",")
                    append("\"testPluginClasspath\":").append(jsonArray(testPluginCp)).append(",")
                    append("\"testArgs\":").append(jsonArray(testArgs)).append(",")
                    append("\"buildConfigFields\":").append(jsonArray(buildConfigFields)).append(",")
                    append("\"manifestFile\":").append(jsonEscape(manifestFile)).append(",")
                    append("\"resDirs\":").append(jsonArray(resDirs)).append(",")
                    append("\"assetsDirs\":").append(jsonArray(assetsDirs)).append(",")
                    append("\"aidlDirs\":").append(jsonArray(aidlDirs)).append(",")
                    append("\"cmakePath\":").append(jsonEscape(cmakePath)).append(",")
                    append("\"sqldelightTasks\":").append(jsonArray(sqldelightTasks.distinct().sorted())).append(",")
                    append("\"sqldelightDirs\":").append(jsonArray(sqldelightDirs.sorted())).append(",")
                    append("\"prepTasks\":").append(jsonArray(prepTasks.sorted())).append(",")
                    append("\"deps\":").append(jsonArray(depModules.sorted())).append(",")
                    append("\"sources\":").append(jsonArray(sources.sorted())).append(",")
                    append("\"commonSources\":").append(jsonArray(commonSources.sorted())).append(",")
                    append("\"classpath\":").append(jsonArray(libraries)).append(",")
                    append("\"pluginClasspath\":").append(jsonArray(pluginCp)).append(",")
                    append("\"args\":").append(jsonArray(rawArgs))
                    append("}")
                }
                val safeName = p.path.replace(":", "_").trimStart('_')
                File(partsDir, "$safeName.json").writeText(modObj)
            }
        }
        subTasks.add(t)
    }

    rootProj.tasks.register("exportSpinelGraph") {
        dependsOn(subTasks)
        doLast {
            outFile.parentFile.mkdirs()
            val modulesJson = partsDir.listFiles()?.filter { it.name.endsWith(".json") }
                ?.sortedBy { it.name }?.map { it.readText() } ?: emptyList()

            val buildFiles = mutableListOf<String>()
            val rootDir = rootProj.projectDir
            listOf("settings.gradle.kts", "build.gradle.kts", "gradle.properties", "local.properties", ".gitmodules")
                .map { File(rootDir, it) }.filter { it.isFile }.forEach { buildFiles.add(it.absolutePath) }
            File(rootDir, "gradle").walkTopDown().filter { it.isFile && (it.name.endsWith(".toml") || it.name.endsWith(".properties")) }
                .forEach { buildFiles.add(it.absolutePath) }
            File(rootDir, "buildSrc").walkTopDown()
                .onEnter { it.name != "build" && it.name != ".gradle" }
                .filter { it.isFile && (it.name.endsWith(".kt") || it.name.endsWith(".kts")) }
                .forEach { buildFiles.add(it.absolutePath) }
            for (p in rootProj.subprojects) {
                val bf = File(p.projectDir, "build.gradle.kts")
                if (bf.isFile) buildFiles.add(bf.absolutePath)
            }

            val fullJson = buildString {
                append("{\n")
                append("  \"rootDir\": ").append(jsonEscape(rootDir.absolutePath)).append(",\n")
                append("  \"graphDeps\": ").append(jsonArray(buildFiles.distinct().sorted())).append(",\n")
                append("  \"modules\": [\n    ")
                append(modulesJson.joinToString(",\n    "))
                append("\n  ]\n}\n")
            }
            outFile.writeText(fullJson)
            println("[spinel-extract] Exported ${modulesJson.size} modules -> ${outFile.absolutePath} (${outFile.length() / 1024} KB)")
        }
    }
}
