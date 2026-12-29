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

fun collectCopySpecPatterns(spec: Any?, includes: MutableSet<String>, excludes: MutableSet<String>) {
    if (spec == null) return
    try {
        val inc = spec.javaClass.getMethod("getIncludes").invoke(spec) as? Iterable<*>
        inc?.forEach { if (it != null) includes.add(it.toString()) }
    } catch (_: Throwable) {}
    try {
        val exc = spec.javaClass.getMethod("getExcludes").invoke(spec) as? Iterable<*>
        exc?.forEach { if (it != null) excludes.add(it.toString()) }
    } catch (_: Throwable) {}
    try {
        val children = spec.javaClass.getMethod("getChildren").invoke(spec) as? Iterable<*>
        children?.forEach { collectCopySpecPatterns(it, includes, excludes) }
    } catch (_: Throwable) {}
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
                val filteredJarsJson = mutableListOf<String>()
                val normSep = File.separatorChar
                fun normPath(s: String): String = s.replace('\\', '/').lowercase()
                for (cpEntry in allLibPaths) {
                    val bestOther = rootProj.subprojects
                        .filter { other -> other.path != p.path && cpEntry.startsWith(other.projectDir.absolutePath + normSep) }
                        .maxByOrNull { it.projectDir.absolutePath.length }
                    if (bestOther != null) {
                        depModules.add(bestOther.path)
                        if (cpEntry.endsWith(".jar", ignoreCase = true)) {
                            val normCp = normPath(cpEntry)
                            try {
                                val matchingJar = bestOther.tasks
                                    .withType(org.gradle.api.tasks.bundling.Jar::class.java)
                                    .firstOrNull { jt ->
                                        try {
                                            normPath(jt.archiveFile.get().asFile.absolutePath) == normCp
                                        } catch (_: Throwable) { false }
                                    }
                                if (matchingJar != null) {
                                    val incs = linkedSetOf<String>()
                                    val excs = linkedSetOf<String>()
                                    collectCopySpecPatterns(matchingJar.rootSpec, incs, excs)
                                    if (incs.isNotEmpty() || excs.isNotEmpty()) {
                                        filteredJarsJson.add(
                                            "{\"origPath\":" + jsonEscape(cpEntry) +
                                                ",\"dep\":" + jsonEscape(bestOther.path) +
                                                ",\"includes\":" + jsonArray(incs.toList()) +
                                                ",\"excludes\":" + jsonArray(excs.toList()) + "}"
                                        )
                                    }
                                }
                            } catch (_: Throwable) {}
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
                            if ((f.exists() || f.name.endsWith(".jar", ignoreCase = true)) && !runtimeCp.contains(f.absolutePath)) {
                                runtimeCp.add(f.absolutePath)
                            }
                        }
                    } catch (_: Throwable) {}
                }

                // Infer active variant source root directories from resolved sources
                // so spinel can live-scan for added/renamed/deleted files without re-extracting.
                val sourceDirs = mutableSetOf<String>()
                val projDirNorm = p.projectDir.absolutePath.replace('\\', '/').trimEnd('/') + "/src/"
                for (srcPath in sources) {
                    val norm = srcPath.replace('\\', '/')
                    if (norm.startsWith(projDirNorm, ignoreCase = true)) {
                        val rel = norm.substring(projDirNorm.length)
                        val segs = rel.split('/')
                        if (segs.size >= 2 && (segs[1].equals("java", true) || segs[1].equals("kotlin", true))) {
                            val rootDir = File(p.projectDir, "src/${segs[0]}/${segs[1]}")
                            if (rootDir.isDirectory) sourceDirs.add(rootDir.absolutePath)
                        }
                    }
                }

                // Generic custom producer task discovery (zero project-specific porting):
                // - prepTasks: custom producer tasks that do NOT depend on compileTask (run before Spinel compiles if outputs missing)
                // - postTasks: custom producer tasks on runTask that transitively depend on compileTask (run after Spinel compiles)
                val prepTasks = mutableListOf<String>()
                val prepSeen = mutableSetOf<String>()
                val postTasks = mutableListOf<String>()
                val postSeen = mutableSetOf<String>()
                val customTasks = mutableListOf<String>()
                val customSeen = mutableSetOf<String>()
                var androidStubsJson = ""
                fun cleanField(s: String?): String =
                    (s ?: "").replace('\t', ' ').replace('\r', ' ').replace('\n', ' ').trim()
                fun isStandardBuildTask(name: String): Boolean {
                    val l = name.lowercase()
                    return l.startsWith("compile") || l.startsWith("classes") || l == "jar" ||
                        l.startsWith("bundlelib") ||
                        (l.endsWith("jar") && !l.contains("patch") && !l.contains("strip") && !l.contains("stub") && !l.contains("resolve")) ||
                        l.startsWith("process") || l.contains("processresources") || l.startsWith("check") || l.startsWith("test") ||
                        (l.startsWith("generate") && l.endsWith("interface")) ||
                        l.startsWith("generatemr") || l.startsWith("ksp") || l.startsWith("kapt")
                }
                fun dependsTransitivelyOnCompile(task: org.gradle.api.Task): Boolean {
                    // Walk task.dependsOn locally without calling taskDependencies.getDependencies(),
                    // which can deadlock Gradle 9's BuildScopedTaskResolver during task execution.
                    val visited = HashSet<String>()
                    val queue = ArrayDeque<org.gradle.api.Task>()
                    val localPrefix = if (p.path == ":") ":" else p.path + ":"
                    fun isCompileName(n: String): Boolean {
                        val simple = n.substringAfterLast(':')
                        val l = simple.lowercase()
                        return n == compileTask.path || simple == compileTask.name ||
                            l.startsWith("compile") || l == "classes" || l.endsWith("classes")
                    }
                    fun enqueueItem(item: Any?, outFound: BooleanArray) {
                        when (item) {
                            null -> {}
                            is org.gradle.api.Task -> {
                                if (isCompileName(item.path)) { outFound[0] = true; return }
                                if (item.project === p && !visited.contains(item.path)) queue.add(item)
                            }
                            is org.gradle.api.tasks.TaskProvider<*> -> {
                                if (isCompileName(item.name)) { outFound[0] = true; return }
                                val resolved = try { p.tasks.findByName(item.name) } catch (_: Throwable) { null }
                                if (resolved != null && !visited.contains(resolved.path)) queue.add(resolved)
                            }
                            is CharSequence -> {
                                val s = item.toString()
                                if (isCompileName(s)) { outFound[0] = true; return }
                                val localName = when {
                                    !s.contains(':') -> s
                                    s.startsWith(localPrefix) -> s.removePrefix(localPrefix)
                                    else -> null
                                }
                                if (localName != null && !localName.contains(':')) {
                                    val resolved = try { p.tasks.findByName(localName) } catch (_: Throwable) { null }
                                    if (resolved != null && !visited.contains(resolved.path)) queue.add(resolved)
                                }
                            }
                            is Iterable<*> -> item.forEach { if (!outFound[0]) enqueueItem(it, outFound) }
                            is Array<*> -> item.forEach { if (!outFound[0]) enqueueItem(it, outFound) }
                        }
                    }
                    val found = booleanArrayOf(false)
                    queue.add(task)
                    while (queue.isNotEmpty() && visited.size < 200) {
                        val cur = queue.removeFirst()
                        if (!visited.add(cur.path)) continue
                        if (isCompileName(cur.path)) return true
                        try {
                            for (rawDep in cur.dependsOn) {
                                enqueueItem(rawDep, found)
                                if (found[0]) return true
                            }
                        } catch (_: Throwable) {}
                    }
                    return false
                }
                fun resolveFileProp(obj: Any?): String {
                    if (obj == null) return ""
                    if (obj is File) return obj.absolutePath
                    if (obj is String) return obj
                    return try {
                        val asFile = obj.javaClass.getMethod("getAsFile").invoke(obj)
                        val v = asFile?.javaClass?.getMethod("getOrNull")?.invoke(asFile) as? File
                        v?.absolutePath ?: ""
                    } catch (_: Throwable) {
                        try {
                            val v = obj.javaClass.getMethod("getOrNull").invoke(obj)
                            when (v) {
                                is File -> v.absolutePath
                                is String -> v
                                else -> v?.toString() ?: ""
                            }
                        } catch (_: Throwable) { "" }
                    }
                }
                fun tryExtractAndroidStubsFromTask(dep: org.gradle.api.Task) {
                    if (androidStubsJson.isNotEmpty()) return
                    try {
                        val dc = dep.javaClass
                        val ajMethod = dc.methods.firstOrNull { it.name == "getAndroidJar" && it.parameterCount == 0 } ?: return
                        val ojMethod = dc.methods.firstOrNull { (it.name == "getOutputJar" || it.name == "getOutJar") && it.parameterCount == 0 } ?: return
                        val aj = resolveFileProp(ajMethod.invoke(dep))
                        val oj = resolveFileProp(ojMethod.invoke(dep))
                        if (oj.isEmpty()) return
                        val shims = mutableListOf<String>()
                        try {
                            val smMethod = dc.methods.firstOrNull { it.name == "getShimModules" && it.parameterCount == 0 }
                            val smVal = smMethod?.invoke(dep)
                            val smIter = if (smVal is Iterable<*>) smVal else try {
                                smVal?.javaClass?.getMethod("getOrNull")?.invoke(smVal) as? Iterable<*>
                            } catch (_: Throwable) { null }
                            smIter?.forEach { item -> if (item != null) shims.add(item.toString()) }
                        } catch (_: Throwable) {}
                        var depthVal = 4
                        try {
                            val dm = dc.methods.firstOrNull { (it.name == "getDepth" || it.name == "getMaxDepth") && it.parameterCount == 0 }
                            val dv = dm?.invoke(dep)
                            val unwrapped = try { dv?.javaClass?.getMethod("getOrNull")?.invoke(dv) } catch (_: Throwable) { dv }
                            if (unwrapped is Number && unwrapped.toInt() > 0) depthVal = unwrapped.toInt()
                        } catch (_: Throwable) {}
                        androidStubsJson = buildString {
                            append("{")
                            append("\"androidJar\":").append(jsonEscape(aj)).append(",")
                            append("\"outputJar\":").append(jsonEscape(oj)).append(",")
                            append("\"shimModules\":").append(jsonArray(shims)).append(",")
                            append("\"depth\":").append(depthVal).append(",")
                            append("\"logStubCalls\":false")
                            append("}")
                        }
                    } catch (_: Throwable) {}
                }
                fun isBuiltinPlumbingTask(task: org.gradle.api.Task): Boolean {
                    val n = task.name
                    val l = n.lowercase()
                    if (l.startsWith("exportspinel") || l == "build" || l == "clean" || l == "check" ||
                        l == "assemble" || l == "classes" || l == "testclasses" || l == "jar" ||
                        l == "run" || l == "desktoprun" || l == "runjvm" || l == "help" || l == "tasks" ||
                        l == "projects" || l == "properties" || l == "dependencies" || l == "dependencyinsight" ||
                        l == "buildenvironment" || l == "components" || l == "dependentcomponents" || l == "model" ||
                        l == "outgoingvariants" || l == "resolvableconfigurations" || l == "javatoolchains" ||
                        l == "updatedaemonjvm" || l == "wrapper" || l == "init" || l == "preparekotlinbuildscriptmodel" ||
                        l == "distzip" || l == "disttar" || l == "installdist" || l == "startscripts" ||
                        l.contains("processresources") || l.startsWith("compile") || l.startsWith("assemble") ||
                        l.startsWith("publish") || l.startsWith("sign") || l.startsWith("generatemetadata") ||
                        l.startsWith("generatepom") || l.startsWith("test") || l.startsWith("ksp") || l.startsWith("kapt")
                    ) return true
                    val cn = task.javaClass.name.removeSuffix("_Decorated")
                    val builtinPrefixes = listOf(
                        "com.android.build.", "org.jetbrains.kotlin.", "org.gradle.api.tasks.diagnostics.",
                        "org.gradle.buildinit.", "org.gradle.api.tasks.wrapper.", "org.gradle.api.tasks.compile.",
                        "org.gradle.api.tasks.testing.", "org.gradle.api.tasks.javadoc.", "org.gradle.language.",
                        "org.gradle.api.plugins.", "org.gradle.api.publish.", "org.gradle.plugins.signing.",
                        "org.gradle.jvm.toolchain.", "org.gradle.buildconfiguration.",
                        "app.cash.sqldelight.", "dev.icerock.gradle.", "org.jetbrains.compose.",
                        "com.google.devtools.ksp.", "org.jlleitschuh.gradle."
                    )
                    if (builtinPrefixes.any { cn.startsWith(it) }) return true
                    return false
                }
                // Optional explicit `ext["spinel.androidStubs"]` map convention
                try {
                    if (p.extensions.extraProperties.has("spinel.androidStubs")) {
                        val cfg = p.extensions.extraProperties.get("spinel.androidStubs") as? Map<*, *>
                        if (cfg != null) {
                            val aj = resolveFileProp(cfg["androidJar"])
                            val oj = resolveFileProp(cfg["outputJar"])
                            val shims = (cfg["shimModules"] as? Iterable<*>)?.mapNotNull { it?.toString() } ?: emptyList()
                            val depthVal = (cfg["depth"] as? Number)?.toInt() ?: 4
                            val logCalls = (cfg["logStubCalls"] as? Boolean) ?: false
                            if (oj.isNotEmpty()) {
                                androidStubsJson = buildString {
                                    append("{")
                                    append("\"androidJar\":").append(jsonEscape(aj)).append(",")
                                    append("\"outputJar\":").append(jsonEscape(oj)).append(",")
                                    append("\"shimModules\":").append(jsonArray(shims)).append(",")
                                    append("\"depth\":").append(depthVal).append(",")
                                    append("\"logStubCalls\":").append(logCalls)
                                    append("}")
                                }
                            }
                        }
                    }
                } catch (_: Throwable) {}

                for (rt in listOfNotNull(compileTask, runTask)) {
                    val isRunRoot = (runTask != null && rt === runTask)
                    try {
                        for (dep in rt.taskDependencies.getDependencies(rt)) {
                            if (isStandardBuildTask(dep.name)) continue
                            val outs = try {
                                dep.outputs.files.files.map { it.absolutePath }.distinct()
                            } catch (_: Throwable) { emptyList() }
                            if (outs.isEmpty()) continue
                            val isPost = isRunRoot && dependsTransitivelyOnCompile(dep)
                            if (isPost) {
                                tryExtractAndroidStubsFromTask(dep)
                                if (postSeen.add(dep.path)) {
                                    postTasks.add(dep.path + "|" + outs.joinToString("|"))
                                    if (customSeen.add(dep.path)) {
                                        customTasks.add(
                                            listOf(dep.path, cleanField(dep.group), cleanField(dep.description), "post", outs.joinToString("|"))
                                                .joinToString("\t")
                                        )
                                    }
                                }
                            } else {
                                if (prepSeen.add(dep.path)) {
                                    prepTasks.add(dep.path + "|" + outs.joinToString("|"))
                                    if (customSeen.add(dep.path)) {
                                        customTasks.add(
                                            listOf(dep.path, cleanField(dep.group), cleanField(dep.description), "prep", outs.joinToString("|"))
                                                .joinToString("\t")
                                        )
                                    }
                                }
                            }
                        }
                    } catch (_: Throwable) {}
                }
                // Also discover readable standalone custom tasks declared in this subproject
                for (tName in p.tasks.names.sorted()) {
                    try {
                        val task = p.tasks.findByName(tName) ?: continue
                        if (customSeen.contains(task.path)) continue
                        if (isBuiltinPlumbingTask(task)) continue
                        val outs = try {
                            task.outputs.files.files.map { it.absolutePath }.distinct()
                        } catch (_: Throwable) { emptyList() }
                        if (customSeen.add(task.path)) {
                            customTasks.add(
                                listOf(task.path, cleanField(task.group), cleanField(task.description), "custom", outs.joinToString("|"))
                                    .joinToString("\t")
                            )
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
                                if ((f.exists() || f.name.endsWith(".jar", ignoreCase = true)) && !runtimeCp.contains(f.absolutePath)) {
                                    runtimeCp.add(f.absolutePath)
                                }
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
                                if ((f.exists() || f.name.endsWith(".jar", ignoreCase = true)) && !runtimeCp.contains(f.absolutePath)) {
                                    runtimeCp.add(f.absolutePath)
                                }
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
                    append("\"postTasks\":").append(jsonArray(postTasks.sorted())).append(",")
                    if (androidStubsJson.isNotEmpty()) {
                        append("\"androidStubs\":").append(androidStubsJson).append(",")
                    }
                    append("\"customTasks\":").append(jsonArray(customTasks.sorted())).append(",")
                    append("\"sourceDirs\":").append(jsonArray(sourceDirs.sorted())).append(",")
                    append("\"deps\":").append(jsonArray(depModules.sorted())).append(",")
                    if (filteredJarsJson.isNotEmpty()) {
                        append("\"filteredJars\":[").append(filteredJarsJson.joinToString(",")).append("],")
                    }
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

            val rootCustomTasks = mutableListOf<String>()
            val rootSkip = setOf(
                "exportspinelgraph", "build", "clean", "check", "assemble", "help", "tasks",
                "projects", "properties", "dependencies", "dependencyinsight", "buildenvironment",
                "components", "dependentcomponents", "model", "outgoingvariants",
                "resolvableconfigurations", "javatoolchains", "updatedaemonjvm", "wrapper", "init",
                "preparekotlinbuildscriptmodel"
            )
            for (tName in rootProj.tasks.names.sorted()) {
                try {
                    val l = tName.lowercase()
                    if (l in rootSkip || l.startsWith("exportspinel")) continue
                    val task = rootProj.tasks.findByName(tName) ?: continue
                    val cn = task.javaClass.name.removeSuffix("_Decorated")
                    if (cn.startsWith("com.android.build.") || cn.startsWith("org.jetbrains.kotlin.") ||
                        cn.startsWith("org.gradle.api.tasks.diagnostics.") || cn.startsWith("org.gradle.buildinit.") ||
                        cn.startsWith("org.gradle.api.tasks.wrapper.") || cn.startsWith("org.gradle.api.plugins.") ||
                        cn.startsWith("org.gradle.jvm.toolchain.") || cn.startsWith("org.gradle.buildconfiguration.")) continue
                    val grp = (task.group ?: "").replace('\t', ' ').replace('\r', ' ').replace('\n', ' ').trim()
                    val desc = (task.description ?: "").replace('\t', ' ').replace('\r', ' ').replace('\n', ' ').trim()
                    val outs = try { task.outputs.files.files.map { it.absolutePath }.distinct() } catch (_: Throwable) { emptyList() }
                    rootCustomTasks.add(listOf(task.path, grp, desc, "custom", outs.joinToString("|")).joinToString("\t"))
                } catch (_: Throwable) {}
            }

            val fullJson = buildString {
                append("{\n")
                append("  \"rootDir\": ").append(jsonEscape(rootDir.absolutePath)).append(",\n")
                append("  \"graphDeps\": ").append(jsonArray(buildFiles.distinct().sorted())).append(",\n")
                append("  \"rootCustomTasks\": ").append(jsonArray(rootCustomTasks.sorted())).append(",\n")
                append("  \"modules\": [\n    ")
                append(modulesJson.joinToString(",\n    "))
                append("\n  ]\n}\n")
            }
            outFile.writeText(fullJson)
            println("[spinel-extract] Exported ${modulesJson.size} modules -> ${outFile.absolutePath} (${outFile.length() / 1024} KB)")
        }
    }
}
