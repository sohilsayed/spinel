import java.io.*;
import java.lang.reflect.*;
import java.net.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;
import java.util.stream.Stream;
import javax.xml.parsers.*;
import org.w3c.dom.*;

/**
 * Gradle-free in-process codegen runner hosted inside SpinelWorker.
 * Uses MavenResolver (reusing D:\.gradle read-only, downloading missing JARs into $SPINEL_HOME)
 * and isolated URLClassLoaders so zero extra compile-time dependencies are needed.
 *
 * Supported engines:
 *   - MOKO_RES:       Native XML -> MR.kt (commonMain + androidMain/jvmMain) + Android res/ strings/plurals
 *   - MANIFEST_MERGE: com.android.tools.build:manifest-merger Invoker (zero Gradle)
 *   - KSP:            com.google.devtools.ksp:symbol-processing-cmdline KSPJvmMain (zero Gradle)
 *   - COMPOSE_RES:    org.jetbrains.compose:compose-gradle-plugin GeneratedResClassSpecKt (zero Gradle)
 */
public final class CodegenRunner {

    public static final class Result {
        public final int code;
        public final String summary;
        public final List<String> logs = new ArrayList<>();
        public Result(int code, String summary) {
            this.code = code;
            this.summary = summary;
        }
    }

    /**
     * Native Gradle-free MOKO Resources generator:
     * Reads src/commonMain/moko-resources/base/strings.xml & plurals.xml (+ localized folders)
     * and emits commonMain + androidMain/jvmMain MR.kt (or custom resourcesClassName).
     */
    public static Result runMokoResources(
            Path mokoResDir,
            String pkg,
            String className,
            String target, // "android" | "jvm"
            Path outCommonKtDir,
            Path outTargetKtDir,
            Path outAndroidResDir
    ) {
        if (!Files.isDirectory(mokoResDir)) {
            return new Result(0, "no moko-resources dir");
        }
        try {
            LinkedHashMap<String, String> baseStrings = new LinkedHashMap<>();
            LinkedHashMap<String, LinkedHashMap<String, String>> basePlurals = new LinkedHashMap<>();

            Path baseDir = mokoResDir.resolve("base");
            if (Files.isDirectory(baseDir)) {
                try (Stream<Path> s = Files.list(baseDir)) {
                    for (Path f : s.filter(Files::isRegularFile).sorted().toList()) {
                        String fn = f.getFileName().toString().toLowerCase();
                        if (!fn.endsWith(".xml")) continue;
                        parseAndroidValuesXml(f, baseStrings, basePlurals);
                    }
                }
            }
            if (baseStrings.isEmpty() && basePlurals.isEmpty()) {
                return new Result(0, "no string/plural entries");
            }

            String pkgRel = pkg.replace('.', '/');
            Path commonFile = outCommonKtDir.resolve(pkgRel).resolve(className + ".kt");
            Path targetFile = outTargetKtDir.resolve(pkgRel).resolve(className + ".kt");
            Files.createDirectories(commonFile.getParent());
            Files.createDirectories(targetFile.getParent());

            // 1. Generate commonMain expect MR.kt
            StringBuilder common = new StringBuilder(65536);
            common.append("package ").append(pkg).append("\n\n")
                  .append("import dev.icerock.moko.resources.PluralsResource\n")
                  .append("import dev.icerock.moko.resources.ResourceContainer\n")
                  .append("import dev.icerock.moko.resources.StringResource\n\n")
                  .append("public expect object ").append(className).append(" {\n");
            if (!baseStrings.isEmpty()) {
                common.append("  public object strings : ResourceContainer<StringResource> {\n");
                for (String key : baseStrings.keySet()) {
                    common.append("    public val ").append(sanitizeKotlinId(key)).append(": StringResource\n");
                }
                common.append("  }\n");
            }
            if (!basePlurals.isEmpty()) {
                common.append("  public object plurals : ResourceContainer<PluralsResource> {\n");
                for (String key : basePlurals.keySet()) {
                    common.append("    public val ").append(sanitizeKotlinId(key)).append(": PluralsResource\n");
                }
                common.append("  }\n");
            }
            common.append("}\n");
            writeIfChanged(commonFile, common.toString());

            // 2. Generate target actual MR.kt (androidMain or jvmMain)
            StringBuilder actual = new StringBuilder(65536);
            actual.append("package ").append(pkg).append("\n\n")
                  .append("import dev.icerock.moko.resources.PluralsResource\n")
                  .append("import dev.icerock.moko.resources.ResourceContainer\n")
                  .append("import dev.icerock.moko.resources.ResourcePlatformDetails\n")
                  .append("import dev.icerock.moko.resources.StringResource\n")
                  .append("import kotlin.collections.List\n\n")
                  .append("public actual object ").append(className).append(" {\n");
            boolean isAndroid = target.equalsIgnoreCase("android");
            if (!baseStrings.isEmpty()) {
                actual.append("  public actual object strings : ResourceContainer<StringResource> {\n");
                actual.append("    public actual override val __platformDetails: ResourcePlatformDetails = ResourcePlatformDetails()\n");
                for (String key : baseStrings.keySet()) {
                    String id = sanitizeKotlinId(key);
                    if (isAndroid) {
                        actual.append("    public actual val ").append(id)
                              .append(": StringResource = StringResource(R.string.").append(key).append(")\n");
                    } else {
                        actual.append("    public actual val ").append(id)
                              .append(": StringResource = StringResource(\"").append(key)
                              .append("\", \"").append(className).append("_strings\", this::class.java.classLoader)\n");
                    }
                }
                actual.append("    public override fun values(): List<StringResource> = listOf(");
                int idx = 0;
                for (String key : baseStrings.keySet()) {
                    if (idx++ > 0) actual.append(", ");
                    actual.append(sanitizeKotlinId(key));
                }
                actual.append(")\n  }\n");
            }
            if (!basePlurals.isEmpty()) {
                actual.append("  public actual object plurals : ResourceContainer<PluralsResource> {\n");
                actual.append("    public actual override val __platformDetails: ResourcePlatformDetails = ResourcePlatformDetails()\n");
                for (String key : basePlurals.keySet()) {
                    String id = sanitizeKotlinId(key);
                    if (isAndroid) {
                        actual.append("    public actual val ").append(id)
                              .append(": PluralsResource = PluralsResource(R.plurals.").append(key).append(")\n");
                    } else {
                        actual.append("    public actual val ").append(id)
                              .append(": PluralsResource = PluralsResource(\"").append(key)
                              .append("\", \"").append(className).append("_plurals\", this::class.java.classLoader)\n");
                    }
                }
                actual.append("    public override fun values(): List<PluralsResource> = listOf(");
                int idx = 0;
                for (String key : basePlurals.keySet()) {
                    if (idx++ > 0) actual.append(", ");
                    actual.append(sanitizeKotlinId(key));
                }
                actual.append(")\n  }\n");
            }
            actual.append("}\n");
            writeIfChanged(targetFile, actual.toString());

            // 3. Copy XML resources to Android res/values* if requested
            int copiedXml = 0;
            if (outAndroidResDir != null) {
                try (Stream<Path> dirs = Files.list(mokoResDir)) {
                    for (Path d : dirs.filter(Files::isDirectory).toList()) {
                        String dn = d.getFileName().toString();
                        String outSub = dn.equals("base") ? "values" : ("values-" + dn);
                        Path dstDir = outAndroidResDir.resolve(outSub);
                        try (Stream<Path> xmls = Files.list(d)) {
                            for (Path xf : xmls.filter(p -> Files.isRegularFile(p) && p.toString().endsWith(".xml")).toList()) {
                                Files.createDirectories(dstDir);
                                Files.copy(xf, dstDir.resolve(xf.getFileName()), StandardCopyOption.REPLACE_EXISTING);
                                copiedXml++;
                            }
                        }
                    }
                }
            }
            return new Result(0, "strings=" + baseStrings.size() + " plurals=" + basePlurals.size() + " xml=" + copiedXml);
        } catch (Throwable t) {
            Result r = new Result(1, "MOKO_RES failed");
            r.logs.add(t.toString());
            return r;
        }
    }

    /**
     * Gradle-free Android Manifest Merger via com.android.tools.build:manifest-merger Invoker.
     */
    public static Result runManifestMerger(
            Path spinelHome,
            List<String> repos,
            String mergerVersion,
            Path mainManifest,
            List<Path> libraryManifests,
            Path outManifest,
            Map<String, String> placeholders
    ) {
        try {
            MavenResolver resolver = new MavenResolver(spinelHome, repos, false);
            String ver = (mergerVersion == null || mergerVersion.isEmpty()) ? "32.5.1" : mergerVersion;
            MavenResolver.ResolveResult rr = resolver.resolve(
                    List.of(new MavenResolver.Coord("com.android.tools.build", "manifest-merger", ver, false, Collections.emptySet())),
                    "jvm", "runtime"
            );
            if (rr.compileFiles.isEmpty()) {
                return new Result(1, "Could not resolve com.android.tools.build:manifest-merger:" + ver);
            }
            URL[] urls = new URL[rr.compileFiles.size()];
            for (int i = 0; i < rr.compileFiles.size(); i++) urls[i] = Paths.get(rr.compileFiles.get(i)).toUri().toURL();

            try (URLClassLoader cl = new URLClassLoader(urls, ClassLoader.getPlatformClassLoader())) {
                Class<?> stdLoggerCls = cl.loadClass("com.android.utils.StdLogger");
                Class<?> levelCls = cl.loadClass("com.android.utils.StdLogger$Level");
                Object warnLevel = Enum.valueOf((Class<Enum>) levelCls, "WARNING");
                Object logger = stdLoggerCls.getConstructor(levelCls).newInstance(warnLevel);

                Class<?> mergerCls = cl.loadClass("com.android.manifmerger.ManifestMerger2");
                Class<?> mergeTypeCls = cl.loadClass("com.android.manifmerger.ManifestMerger2$MergeType");
                Object appType = Enum.valueOf((Class<Enum>) mergeTypeCls, "APPLICATION");
                Class<?> iloggerCls = cl.loadClass("com.android.utils.ILogger");

                Method newMerger = mergerCls.getMethod("newMerger", File.class, iloggerCls, mergeTypeCls);
                Object invoker = newMerger.invoke(null, mainManifest.toFile(), logger, appType);

                if (libraryManifests != null && !libraryManifests.isEmpty()) {
                    File[] libArr = libraryManifests.stream().map(Path::toFile).toArray(File[]::new);
                    Method addLibs = invoker.getClass().getMethod("addLibraryManifests", File[].class);
                    addLibs.invoke(invoker, (Object) libArr);
                }
                if (placeholders != null && !placeholders.isEmpty()) {
                    Method setPh = invoker.getClass().getMethod("setPlaceHolderValues", Map.class);
                    setPh.invoke(invoker, placeholders);
                }
                Object report = invoker.getClass().getMethod("merge").invoke(invoker);
                Object resultStatus = report.getClass().getMethod("getResult").invoke(report);
                boolean ok = (Boolean) resultStatus.getClass().getMethod("isSuccess").invoke(resultStatus);
                if (!ok) {
                    Result r = new Result(1, "Manifest merge failed");
                    r.logs.add(report.getClass().getMethod("getReportString").invoke(report).toString());
                    return r;
                }
                Class<?> mergedKindCls = cl.loadClass("com.android.manifmerger.MergingReport$MergedManifestKind");
                Object mergedKind = Enum.valueOf((Class<Enum>) mergedKindCls, "MERGED");
                String mergedXml = (String) report.getClass().getMethod("getMergedDocument", mergedKindCls).invoke(report, mergedKind);
                Files.createDirectories(outManifest.getParent());
                writeIfChanged(outManifest, mergedXml);
                return new Result(0, "merged " + (libraryManifests == null ? 0 : libraryManifests.size()) + " lib manifest(s)");
            }
        } catch (Throwable t) {
            Result r = new Result(1, "MANIFEST_MERGE error");
            r.logs.add(t.toString());
            return r;
        }
    }

    /**
     * Gradle-free Compose Multiplatform Resources generator via
     * org.jetbrains.compose.resources.GeneratedResClassSpecKt (zero Gradle types!).
     */
    public static Result runComposeResources(
            Path spinelHome,
            List<String> repos,
            String composeVersion,
            String pkg,
            Path composeResDir,
            Path outKtDir
    ) {
        if (!Files.isDirectory(composeResDir)) {
            return new Result(0, "no composeResources dir");
        }
        try {
            MavenResolver resolver = new MavenResolver(spinelHome, repos, false);
            String ver = (composeVersion == null || composeVersion.isEmpty()) ? "1.12.2" : composeVersion;
            MavenResolver.ResolveResult rr = resolver.resolve(
                    List.of(new MavenResolver.Coord("org.jetbrains.compose", "compose-gradle-plugin", ver, false, Collections.emptySet())),
                    "jvm", "runtime"
            );
            if (rr.compileFiles.isEmpty()) {
                return new Result(1, "Could not resolve org.jetbrains.compose:compose-gradle-plugin:" + ver);
            }
            URL[] urls = new URL[rr.compileFiles.size()];
            for (int i = 0; i < rr.compileFiles.size(); i++) urls[i] = Paths.get(rr.compileFiles.get(i)).toUri().toURL();

            try (URLClassLoader cl = new URLClassLoader(urls, CodegenRunner.class.getClassLoader())) {
                Class<?> specKt = cl.loadClass("org.jetbrains.compose.resources.GeneratedResClassSpecKt");
                Method getResSpec = specKt.getMethod("getResFileSpec", String.class, String.class, String.class, boolean.class);
                Object resFileSpec = getResSpec.invoke(null, pkg, "composeResources/" + pkg + "/", "Res", true);
                Files.createDirectories(outKtDir);
                resFileSpec.getClass().getMethod("writeTo", Path.class).invoke(resFileSpec, outKtDir);
                return new Result(0, "Compose Res.kt generated (" + pkg + ")");
            }
        } catch (Throwable t) {
            Result r = new Result(1, "COMPOSE_RES error");
            r.logs.add(t.toString());
            return r;
        }
    }

    /**
     * Gradle-free KSP standalone runner via com.google.devtools.ksp:symbol-processing-cmdline (KSPJvmMain).
     */
    public static Result runKspStandalone(
            Path spinelHome,
            List<String> repos,
            String kspVersion,
            List<String> kspArgs
    ) {
        try {
            MavenResolver resolver = new MavenResolver(spinelHome, repos, false);
            MavenResolver.ResolveResult rr = resolver.resolve(
                    List.of(
                            new MavenResolver.Coord("com.google.devtools.ksp", "symbol-processing-cmdline", kspVersion, false, Collections.emptySet()),
                            new MavenResolver.Coord("com.google.devtools.ksp", "symbol-processing-aa", kspVersion, false, Collections.emptySet())
                    ),
                    "jvm", "runtime"
            );
            if (rr.compileFiles.isEmpty()) {
                return new Result(1, "Could not resolve KSP standalone " + kspVersion);
            }
            URL[] urls = new URL[rr.compileFiles.size()];
            for (int i = 0; i < rr.compileFiles.size(); i++) urls[i] = Paths.get(rr.compileFiles.get(i)).toUri().toURL();
            try (URLClassLoader cl = new URLClassLoader(urls, ClassLoader.getPlatformClassLoader())) {
                Class<?> mainCls = cl.loadClass("com.google.devtools.ksp.cmdline.KSPJvmMain");
                Method main = mainCls.getMethod("main", String[].class);
                main.invoke(null, (Object) kspArgs.toArray(new String[0]));
                return new Result(0, "KSP " + kspVersion + " OK");
            }
        } catch (Throwable t) {
            Result r = new Result(1, "KSP error");
            r.logs.add(t.toString());
            return r;
        }
    }

    private static void parseAndroidValuesXml(
            Path xmlFile,
            Map<String, String> strings,
            Map<String, LinkedHashMap<String, String>> plurals
    ) throws Exception {
        DocumentBuilderFactory dbf = DocumentBuilderFactory.newInstance();
        dbf.setFeature("http://xml.org/sax/features/external-general-entities", false);
        dbf.setFeature("http://xml.org/sax/features/external-parameter-entities", false);
        Document doc = dbf.newDocumentBuilder().parse(xmlFile.toFile());
        NodeList children = doc.getDocumentElement().getChildNodes();
        for (int i = 0; i < children.getLength(); i++) {
            if (!(children.item(i) instanceof Element el)) continue;
            String tag = el.getTagName();
            String name = el.getAttribute("name");
            if (name == null || name.isEmpty()) continue;
            if (tag.equals("string")) {
                strings.put(name, el.getTextContent());
            } else if (tag.equals("plurals")) {
                LinkedHashMap<String, String> items = plurals.computeIfAbsent(name, k -> new LinkedHashMap<>());
                NodeList pItems = el.getElementsByTagName("item");
                for (int j = 0; j < pItems.getLength(); j++) {
                    if (pItems.item(j) instanceof Element pel) {
                        String q = pel.getAttribute("quantity");
                        if (!q.isEmpty()) items.put(q, pel.getTextContent());
                    }
                }
            }
        }
    }

    private static String sanitizeKotlinId(String raw) {
        StringBuilder sb = new StringBuilder(raw.length());
        for (int i = 0; i < raw.length(); i++) {
            char c = raw.charAt(i);
            if (Character.isLetterOrDigit(c) || c == '_') sb.append(c);
            else sb.append('_');
        }
        String s = sb.toString();
        if (s.isEmpty() || Character.isDigit(s.charAt(0))) s = "_" + s;
        return s;
    }

    private static void writeIfChanged(Path file, String content) throws IOException {
        if (Files.isRegularFile(file)) {
            String prev = Files.readString(file, StandardCharsets.UTF_8);
            if (prev.equals(content)) return;
        }
        Files.writeString(file, content, StandardCharsets.UTF_8);
    }
}
