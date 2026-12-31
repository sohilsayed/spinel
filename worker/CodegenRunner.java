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
                  .append("import dev.icerock.moko.resources.ResourcePlatformDetails\n")
                  .append("import dev.icerock.moko.resources.StringResource\n")
                  .append("import kotlin.collections.List\n\n")
                  .append("public expect object ").append(className).append(" {\n");
            if (!baseStrings.isEmpty()) {
                common.append("  public object strings : ResourceContainer<StringResource> {\n")
                      .append("    override val __platformDetails: ResourcePlatformDetails\n");
                for (String key : baseStrings.keySet()) {
                    common.append("    public val ").append(sanitizeKotlinId(key)).append(": StringResource\n");
                }
                common.append("    override fun values(): List<StringResource>\n")
                      .append("  }\n");
            }
            if (!basePlurals.isEmpty()) {
                common.append("  public object plurals : ResourceContainer<PluralsResource> {\n")
                      .append("    override val __platformDetails: ResourcePlatformDetails\n");
                for (String key : basePlurals.keySet()) {
                    common.append("    public val ").append(sanitizeKotlinId(key)).append(": PluralsResource\n");
                }
                common.append("    override fun values(): List<PluralsResource>\n")
                      .append("  }\n");
            }
            common.append("}\n");
            writeIfChanged(commonFile, common.toString());

            // 2. Generate target actual MR.kt (androidMain or jvmMain)
            boolean isAndroid = target.equalsIgnoreCase("android");
            String pkgFlat = pkg.replace(".", "");
            String stringsBundleName = "localization/" + pkgFlat + "_mokoBundle";
            String pluralsBundleName = "localization/" + pkgFlat + "_mokoPluralsBundle";

            StringBuilder actual = new StringBuilder(65536);
            actual.append("package ").append(pkg).append("\n\n")
                  .append("import dev.icerock.moko.resources.PluralsResource\n")
                  .append("import dev.icerock.moko.resources.ResourceContainer\n")
                  .append("import dev.icerock.moko.resources.ResourcePlatformDetails\n")
                  .append("import dev.icerock.moko.resources.StringResource\n");
            if (!isAndroid) actual.append("import java.lang.ClassLoader\n");
            actual.append("import kotlin.collections.List\n\n")
                  .append("public actual object ").append(className).append(" {\n");
            if (!isAndroid) {
                actual.append("  private val resourcesClassLoader: ClassLoader = ")
                      .append(className).append("::class.java.classLoader\n");
            }
            if (!baseStrings.isEmpty()) {
                actual.append("  public actual object strings : ResourceContainer<StringResource> {\n");
                if (isAndroid) {
                    actual.append("    public actual override val __platformDetails: ResourcePlatformDetails = ResourcePlatformDetails()\n");
                } else {
                    actual.append("    public actual override val __platformDetails: ResourcePlatformDetails = ResourcePlatformDetails(resourcesClassLoader)\n")
                          .append("    private val stringsBundle: String = \"").append(stringsBundleName).append("\"\n");
                }
                for (String key : baseStrings.keySet()) {
                    String id = sanitizeKotlinId(key);
                    if (isAndroid) {
                        actual.append("    public actual val ").append(id)
                              .append(": StringResource = StringResource(R.string.").append(key).append(")\n");
                    } else {
                        actual.append("    public actual val ").append(id)
                              .append(": StringResource = StringResource(resourcesClassLoader = __platformDetails.resourcesClassLoader, bundleName = stringsBundle, key = \"")
                              .append(key).append("\")\n");
                    }
                }
                actual.append("    public actual override fun values(): List<StringResource> = listOf(");
                int idx = 0;
                for (String key : baseStrings.keySet()) {
                    if (idx++ > 0) actual.append(", ");
                    actual.append(sanitizeKotlinId(key));
                }
                actual.append(")\n  }\n");
            }
            if (!basePlurals.isEmpty()) {
                actual.append("  public actual object plurals : ResourceContainer<PluralsResource> {\n");
                if (isAndroid) {
                    actual.append("    public actual override val __platformDetails: ResourcePlatformDetails = ResourcePlatformDetails()\n");
                } else {
                    actual.append("    public actual override val __platformDetails: ResourcePlatformDetails = ResourcePlatformDetails(resourcesClassLoader)\n")
                          .append("    private val pluralsBundle: String = \"").append(pluralsBundleName).append("\"\n");
                }
                for (String key : basePlurals.keySet()) {
                    String id = sanitizeKotlinId(key);
                    if (isAndroid) {
                        actual.append("    public actual val ").append(id)
                              .append(": PluralsResource = PluralsResource(R.plurals.").append(key).append(")\n");
                    } else {
                        actual.append("    public actual val ").append(id)
                              .append(": PluralsResource = PluralsResource(resourcesClassLoader = __platformDetails.resourcesClassLoader, bundleName = pluralsBundle, key = \"")
                              .append(key).append("\")\n");
                    }
                }
                actual.append("    public actual override fun values(): List<PluralsResource> = listOf(");
                int idx = 0;
                for (String key : basePlurals.keySet()) {
                    if (idx++ > 0) actual.append(", ");
                    actual.append(sanitizeKotlinId(key));
                }
                actual.append(")\n  }\n");
            }
            actual.append("}\n");
            writeIfChanged(targetFile, actual.toString());

            // 3. Emit Android res/values* XMLs OR JVM localization/*.properties bundles
            int emittedRes = 0;
            if (outAndroidResDir != null) {
                if (isAndroid) {
                    try (Stream<Path> dirs = Files.list(mokoResDir)) {
                        for (Path d : dirs.filter(Files::isDirectory).toList()) {
                            String dn = d.getFileName().toString();
                            String outSub = dn.equals("base") ? "values" : ("values-" + dn);
                            Path dstDir = outAndroidResDir.resolve(outSub);
                            try (Stream<Path> xmls = Files.list(d)) {
                                for (Path xf : xmls.filter(p -> Files.isRegularFile(p) && p.toString().endsWith(".xml")).toList()) {
                                    Files.createDirectories(dstDir);
                                    Files.copy(xf, dstDir.resolve(xf.getFileName()), StandardCopyOption.REPLACE_EXISTING);
                                    emittedRes++;
                                }
                            }
                        }
                    }
                } else {
                    Path locDir = outAndroidResDir.resolve("localization");
                    Files.createDirectories(locDir);
                    try (Stream<Path> dirs = Files.list(mokoResDir)) {
                        for (Path d : dirs.filter(Files::isDirectory).sorted().toList()) {
                            String dn = d.getFileName().toString();
                            String locSuffix = mokoLocaleSuffix(dn);
                            LinkedHashMap<String, String> locStrings = new LinkedHashMap<>();
                            LinkedHashMap<String, LinkedHashMap<String, String>> locPlurals = new LinkedHashMap<>();
                            try (Stream<Path> xmls = Files.list(d)) {
                                for (Path xf : xmls.filter(p -> Files.isRegularFile(p) && p.toString().toLowerCase().endsWith(".xml")).sorted().toList()) {
                                    parseAndroidValuesXml(xf, locStrings, locPlurals);
                                }
                            }
                            if (!locStrings.isEmpty()) {
                                StringBuilder pb = new StringBuilder(locStrings.size() * 48);
                                for (var e : locStrings.entrySet()) {
                                    pb.append(e.getKey()).append(" = ").append(escapePropertiesVal(e.getValue())).append('\n');
                                }
                                writeIfChanged(locDir.resolve(pkgFlat + "_mokoBundle" + locSuffix + ".properties"), pb.toString());
                                emittedRes++;
                            }
                            if (!locPlurals.isEmpty()) {
                                StringBuilder pb = new StringBuilder(locPlurals.size() * 96);
                                for (var e : locPlurals.entrySet()) {
                                    for (var qe : e.getValue().entrySet()) {
                                        pb.append(e.getKey()).append('.').append(qe.getKey())
                                          .append(" = ").append(escapePropertiesVal(qe.getValue())).append('\n');
                                    }
                                }
                                writeIfChanged(locDir.resolve(pkgFlat + "_mokoPluralsBundle" + locSuffix + ".properties"), pb.toString());
                                emittedRes++;
                            }
                        }
                    }
                }
            }
            return new Result(0, "strings=" + baseStrings.size() + " plurals=" + basePlurals.size() + " res=" + emittedRes);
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

    private static String mokoLocaleSuffix(String dirName) {
        if (dirName == null || dirName.isEmpty() || dirName.equals("base")) return "";
        String norm = dirName;
        if (norm.startsWith("b+")) norm = norm.substring(2).replace('+', '_');
        norm = norm.replace("-r", "_").replace('-', '_');
        return "_" + norm;
    }

    private static String escapePropertiesVal(String raw) {
        if (raw == null) return "";
        String s = raw.trim();
        if (s.length() >= 2 && s.startsWith("\"") && s.endsWith("\"")) s = s.substring(1, s.length() - 1);
        StringBuilder sb = new StringBuilder(s.length() + 8);
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '\\' && i + 1 < s.length()) {
                char n = s.charAt(i + 1);
                if (n == '\'' || n == '"') { sb.append(n); i++; continue; }
                if (n == 'n') { sb.append("\\n"); i++; continue; }
                if (n == 't') { sb.append("\\t"); i++; continue; }
                sb.append("\\\\");
                continue;
            }
            if (c == '\\') sb.append("\\\\");
            else if (c == '\n') sb.append("\\n");
            else if (c == '\r') continue;
            else if (c == '\t') sb.append("\\t");
            else sb.append(c);
        }
        return sb.toString();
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

    // -------------------------------------------------------------------------
    // Native Gradle-free Android ViewBinding generator (layout XML -> *Binding.java)
    // -------------------------------------------------------------------------
    public static Result runViewBinding(Path resDir, String pkg, Path outJavaDir) {
        if (!Files.isDirectory(resDir) || pkg == null || pkg.isEmpty()) {
            return new Result(0, "no res dir or pkg");
        }
        try {
            // Collect all layout XMLs grouped by base layout name (handles layout/, layout-land/, etc.)
            LinkedHashMap<String, List<Path>> layouts = new LinkedHashMap<>();
            try (Stream<Path> dirs = Files.list(resDir)) {
                for (Path d : dirs.filter(Files::isDirectory).sorted().toList()) {
                    String dn = d.getFileName().toString();
                    if (!dn.equals("layout") && !dn.startsWith("layout-")) continue;
                    try (Stream<Path> files = Files.list(d)) {
                        for (Path f : files.filter(Files::isRegularFile).sorted().toList()) {
                            String fn = f.getFileName().toString();
                            if (!fn.endsWith(".xml")) continue;
                            String base = fn.substring(0, fn.length() - 4);
                            layouts.computeIfAbsent(base, k -> new ArrayList<>()).add(f);
                        }
                    }
                }
            }
            if (layouts.isEmpty()) return new Result(0, "0 layouts");

            DocumentBuilderFactory dbf = DocumentBuilderFactory.newInstance();
            dbf.setFeature("http://xml.org/sax/features/external-general-entities", false);
            dbf.setFeature("http://xml.org/sax/features/external-parameter-entities", false);

            Path pkgDir = outJavaDir.resolve(pkg.replace('.', '/')).resolve("databinding");
            Files.createDirectories(pkgDir);
            int generated = 0;

            for (var entry : layouts.entrySet()) {
                String layoutName = entry.getKey();
                String className = toCamelCase(layoutName, true) + "Binding";
                String rootType = null;
                boolean isMerge = false;
                boolean anyIncluded = false;
                // idCamel -> Java view type
                LinkedHashMap<String, String> fields = new LinkedHashMap<>();
                // idCamel -> Java R.id expression ("R.id.foo" or "android.R.id.empty")
                LinkedHashMap<String, String> idRefs = new LinkedHashMap<>();
                // idCamel names that belong to the root element itself
                HashSet<String> rootFieldIds = new HashSet<>();

                for (Path xmlFile : entry.getValue()) {
                    Document doc = dbf.newDocumentBuilder().parse(xmlFile.toFile());
                    Element root = doc.getDocumentElement();
                    if (root == null) continue;
                    if ("true".equalsIgnoreCase(getToolsAttr(root, "viewBindingIgnore"))) continue;
                    anyIncluded = true;
                    String rTag = root.getTagName();
                    if ("layout".equals(rTag)) {
                        // DataBinding wrapper: find first child element that isn't <data>
                        NodeList nl = root.getChildNodes();
                        for (int i = 0; i < nl.getLength(); i++) {
                            if (nl.item(i) instanceof Element ce && !"data".equals(ce.getTagName())) {
                                root = ce;
                                rTag = ce.getTagName();
                                break;
                            }
                        }
                    }
                    if ("merge".equals(rTag)) {
                        isMerge = true;
                        rootType = "android.view.View";
                    } else {
                        String rt = resolveAndroidViewType(rTag, root, pkg);
                        if (rootType == null) rootType = rt;
                        else if (!rootType.equals(rt)) rootType = "android.view.View";
                    }
                    collectViewBindingFields(root, pkg, fields, idRefs, rootFieldIds, !isMerge);
                }
                if (!anyIncluded) continue;
                if (rootType == null) rootType = "android.view.View";

                StringBuilder sb = new StringBuilder(2048);
                sb.append("package ").append(pkg).append(".databinding;\n\n")
                  .append("import android.view.LayoutInflater;\n")
                  .append("import android.view.View;\n")
                  .append("import android.view.ViewGroup;\n")
                  .append("import androidx.annotation.NonNull;\n")
                  .append("import androidx.annotation.Nullable;\n")
                  .append("import androidx.viewbinding.ViewBinding;\n")
                  .append("import ").append(pkg).append(".R;\n\n")
                  .append("public final class ").append(className).append(" implements ViewBinding {\n")
                  .append("  @NonNull private final ").append(rootType).append(" rootView;\n");
                for (var fe : fields.entrySet()) {
                    sb.append("  @NonNull public final ").append(fe.getValue()).append(" ").append(fe.getKey()).append(";\n");
                }
                sb.append("\n  private ").append(className).append("(@NonNull ").append(rootType).append(" rootView");
                for (var fe : fields.entrySet()) {
                    sb.append(", @NonNull ").append(fe.getValue()).append(" ").append(fe.getKey());
                }
                sb.append(") {\n    this.rootView = rootView;\n");
                for (String k : fields.keySet()) {
                    sb.append("    this.").append(k).append(" = ").append(k).append(";\n");
                }
                sb.append("  }\n\n")
                  .append("  @Override @NonNull public ").append(rootType).append(" getRoot() {\n")
                  .append("    return rootView;\n  }\n\n");

                if (isMerge) {
                    sb.append("  @NonNull public static ").append(className)
                      .append(" inflate(@NonNull LayoutInflater inflater, @NonNull ViewGroup parent) {\n")
                      .append("    inflater.inflate(R.layout.").append(sanitizeKotlinId(layoutName)).append(", parent);\n")
                      .append("    return bind(parent);\n  }\n\n");
                } else {
                    sb.append("  @NonNull public static ").append(className)
                      .append(" inflate(@NonNull LayoutInflater inflater) {\n")
                      .append("    return inflate(inflater, null, false);\n  }\n\n")
                      .append("  @NonNull public static ").append(className)
                      .append(" inflate(@NonNull LayoutInflater inflater, @Nullable ViewGroup parent, boolean attachToParent) {\n")
                      .append("    View root = inflater.inflate(R.layout.").append(sanitizeKotlinId(layoutName)).append(", parent, false);\n")
                      .append("    if (attachToParent && parent != null) { parent.addView(root); }\n")
                      .append("    return bind(root);\n  }\n\n");
                }

                sb.append("  @NonNull public static ").append(className).append(" bind(@NonNull View rootView) {\n");
                for (var fe : fields.entrySet()) {
                    String fname = fe.getKey();
                    String ftype = fe.getValue();
                    String idRef = idRefs.get(fname);
                    if (rootFieldIds.contains(fname)) {
                        sb.append("    ").append(ftype).append(" ").append(fname)
                          .append(" = (").append(ftype).append(") rootView;\n");
                    } else if (ftype.endsWith("Binding")) {
                        sb.append("    View v_").append(fname).append(" = rootView.findViewById(").append(idRef).append(");\n")
                          .append("    ").append(ftype).append(" ").append(fname).append(" = ").append(ftype).append(".bind(v_").append(fname).append(");\n");
                    } else {
                        sb.append("    ").append(ftype).append(" ").append(fname)
                          .append(" = (").append(ftype).append(") rootView.findViewById(").append(idRef).append(");\n");
                    }
                }
                sb.append("    return new ").append(className).append("((").append(rootType).append(") rootView");
                for (String k : fields.keySet()) sb.append(", ").append(k);
                sb.append(");\n  }\n}\n");

                writeIfChanged(pkgDir.resolve(className + ".java"), sb.toString());
                generated++;
            }
            return new Result(0, "generated " + generated + " ViewBinding classes");
        } catch (Throwable t) {
            Result r = new Result(1, "VIEW_BINDING error: " + t.getMessage());
            r.logs.add(t.toString());
            return r;
        }
    }

    private static String getToolsAttr(Element el, String localName) {
        String direct = el.getAttribute("tools:" + localName);
        if (direct != null && !direct.isEmpty()) return direct.trim();
        NamedNodeMap attrs = el.getAttributes();
        if (attrs != null) {
            String suf = ":" + localName;
            for (int i = 0; i < attrs.getLength(); i++) {
                Node n = attrs.item(i);
                String nn = n.getNodeName();
                if (nn != null && nn.endsWith(suf)) {
                    String v = n.getNodeValue();
                    if (v != null && !v.isEmpty()) return v.trim();
                }
            }
        }
        return "";
    }

    private static void collectViewBindingFields(
            Element el, String pkg,
            LinkedHashMap<String, String> fields,
            LinkedHashMap<String, String> idRefs,
            HashSet<String> rootFieldIds,
            boolean isRoot
    ) {
        String idAttr = el.getAttribute("android:id");
        if (idAttr != null && !idAttr.isEmpty()) {
            String[] parsed = parseResourceId(idAttr);
            if (parsed != null) {
                String idExpr = parsed[0];
                String rawId = parsed[1];
                String camel = toCamelCase(rawId, false);
                if (!camel.equals("rootView")) {
                    String vtype = resolveAndroidViewType(el.getTagName(), el, pkg);
                    String prev = fields.get(camel);
                    if (prev == null) fields.put(camel, vtype);
                    else if (!prev.equals(vtype)) fields.put(camel, "android.view.View");
                    idRefs.put(camel, idExpr);
                    if (isRoot) rootFieldIds.add(camel);
                }
            }
        }
        NodeList children = el.getChildNodes();
        for (int i = 0; i < children.getLength(); i++) {
            if (children.item(i) instanceof Element ce) {
                collectViewBindingFields(ce, pkg, fields, idRefs, rootFieldIds, false);
            }
        }
    }

    /** Returns { "R.id.<name>" or "android.R.id.<name>", "<name>" }, or null if not an id reference. */
    private static String[] parseResourceId(String attr) {
        if (attr == null) return null;
        String t = attr.trim();
        String name;
        String prefix;
        if (t.startsWith("@+id/") || t.startsWith("@id/")) {
            int slash = t.indexOf('/');
            name = t.substring(slash + 1).trim();
            prefix = "R.id.";
        } else if (t.startsWith("@android:id/") || t.startsWith("@+android:id/")) {
            int slash = t.indexOf('/');
            name = t.substring(slash + 1).trim();
            prefix = "android.R.id.";
        } else {
            return null;
        }
        if (name.isEmpty()) return null;
        return new String[]{ prefix + name, name };
    }

    private static String resolveAndroidViewType(String tag, Element el, String pkg) {
        if (el != null) {
            String overrideType = getToolsAttr(el, "viewBindingType");
            if (!overrideType.isEmpty()) {
                return resolveViewTagName(overrideType);
            }
        }
        if (tag == null || tag.isEmpty()) return "android.view.View";
        if (tag.equals("include")) {
            String layout = el.getAttribute("layout");
            if (layout != null && layout.startsWith("@layout/")) {
                return pkg + ".databinding." + toCamelCase(layout.substring(8), true) + "Binding";
            }
            return "android.view.View";
        }
        if (tag.equals("view")) {
            String cls = el.getAttribute("class");
            return (cls != null && !cls.isEmpty()) ? cls.replace('$', '.') : "android.view.View";
        }
        if (tag.equals("fragment") || tag.equals("merge") || tag.equals("requestFocus") || tag.equals("tag")) {
            return "android.view.View";
        }
        return resolveViewTagName(tag);
    }

    private static String resolveViewTagName(String tag) {
        if (tag == null || tag.isEmpty()) return "android.view.View";
        if (tag.indexOf('.') >= 0) return tag.replace('$', '.');
        if (tag.equals("View") || tag.equals("ViewStub") || tag.equals("SurfaceView") || tag.equals("TextureView")) {
            return "android.view." + tag;
        }
        if (tag.equals("WebView")) return "android.webkit.WebView";
        return "android.widget." + tag;
    }

    private static String toCamelCase(String snake, boolean upperFirst) {
        StringBuilder sb = new StringBuilder(snake.length());
        boolean cap = upperFirst;
        for (int i = 0; i < snake.length(); i++) {
            char c = snake.charAt(i);
            if (c == '_' || c == '-' || c == '.') {
                cap = true;
            } else if (cap) {
                sb.append(Character.toUpperCase(c));
                cap = false;
            } else {
                sb.append(c);
            }
        }
        String s = sb.toString();
        if (s.isEmpty() || Character.isDigit(s.charAt(0))) s = "_" + s;
        return s;
    }

    // -------------------------------------------------------------------------
    // Fast Gradle-free Android R.java generator (non-final IDs, AGP 8+ compatible)
    // Scans res/ dirs + dependency AAR R.txt files in ~50 ms for compile-time R.class
    // -------------------------------------------------------------------------
    public static Result runRClass(List<Path> resDirs, List<Path> rTxtFiles, List<Path> aarFiles, String pkg, Path outJavaDir) {
        return runRClass(resDirs, rTxtFiles, aarFiles, pkg, outJavaDir, true);
    }

    public static Result runRClass(List<Path> resDirs, List<Path> rTxtFiles, List<Path> aarFiles, String pkg, Path outJavaDir, boolean emitAarR) {
        if (pkg == null || pkg.isEmpty()) return new Result(1, "R_CLASS requires PKG=");
        try {
            // resType -> set of field names (int)
            LinkedHashMap<String, LinkedHashSet<String>> intRes = new LinkedHashMap<>();
            // styleable array names (int[])
            LinkedHashSet<String> styleableArrays = new LinkedHashSet<>();

            DocumentBuilderFactory dbf = DocumentBuilderFactory.newInstance();
            dbf.setFeature("http://xml.org/sax/features/external-general-entities", false);
            dbf.setFeature("http://xml.org/sax/features/external-parameter-entities", false);

            // 1. Scan res/ directories
            for (Path rd : resDirs) {
                if (rd == null || !Files.isDirectory(rd)) continue;
                try (Stream<Path> subdirs = Files.list(rd)) {
                    for (Path sd : subdirs.filter(Files::isDirectory).toList()) {
                        String dn = sd.getFileName().toString();
                        int dash = dn.indexOf('-');
                        String baseType = (dash > 0) ? dn.substring(0, dash) : dn;
                        try (Stream<Path> files = Files.list(sd)) {
                            for (Path f : files.filter(Files::isRegularFile).toList()) {
                                String fn = f.getFileName().toString();
                                if (baseType.equals("values")) {
                                    if (fn.endsWith(".xml")) parseValuesResXml(f, dbf, intRes, styleableArrays);
                                } else {
                                    // File-based resource: drawable, mipmap, layout, menu, xml, raw, anim, font, color, etc.
                                    String name = stripResExtension(fn);
                                    if (!name.isEmpty()) {
                                        intRes.computeIfAbsent(baseType, k -> new LinkedHashSet<>()).add(sanitizeRName(name));
                                    }
                                    if (fn.endsWith(".xml")) {
                                        scanXmlIds(f, intRes.computeIfAbsent("id", k -> new LinkedHashSet<>()));
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // 2. Parse standalone R.txt files
            for (Path rt : rTxtFiles) {
                if (rt == null || !Files.isRegularFile(rt)) continue;
                parseRTxtLines(Files.readAllLines(rt, StandardCharsets.UTF_8), intRes, styleableArrays);
            }

            // 3. Parse R.txt + AndroidManifest.xml directly from dependency .aar files
            // Also emit <aarPkg>/R.java for each library AAR so references like androidx.appcompat.R resolve!
            LinkedHashMap<String, LinkedHashMap<String, LinkedHashSet<String>>> aarIntRes = new LinkedHashMap<>();
            LinkedHashMap<String, LinkedHashSet<String>> aarStyleables = new LinkedHashMap<>();
            for (Path aar : aarFiles) {
                if (aar == null || !Files.isRegularFile(aar)) continue;
                try (java.util.zip.ZipFile zf = new java.util.zip.ZipFile(aar.toFile())) {
                    java.util.zip.ZipEntry rEntry = zf.getEntry("R.txt");
                    if (rEntry == null) continue;
                    List<String> lines = new ArrayList<>();
                    try (BufferedReader br = new BufferedReader(new InputStreamReader(zf.getInputStream(rEntry), StandardCharsets.UTF_8))) {
                        String ln;
                        while ((ln = br.readLine()) != null) lines.add(ln);
                    }
                    if (lines.isEmpty()) continue;
                    // Merge into main app/module R
                    parseRTxtLines(lines, intRes, styleableArrays);
                    if (emitAarR) {
                        // Extract AAR package from AndroidManifest.xml
                        java.util.zip.ZipEntry mEntry = zf.getEntry("AndroidManifest.xml");
                        if (mEntry != null) {
                            String mXml = new String(zf.getInputStream(mEntry).readAllBytes(), StandardCharsets.UTF_8);
                            String aarPkg = extractManifestPackage(mXml);
                            if (!aarPkg.isEmpty() && !aarPkg.equals(pkg)) {
                                parseRTxtLines(lines,
                                    aarIntRes.computeIfAbsent(aarPkg, k -> new LinkedHashMap<>()),
                                    aarStyleables.computeIfAbsent(aarPkg, k -> new LinkedHashSet<>()));
                            }
                        }
                    }
                } catch (Exception ignored) {}
            }

            // 4. Emit main <outJavaDir>/<pkg>/R.java + per-AAR <aarPkg>/R.java
            int totalEntries = writeRJava(outJavaDir, pkg, intRes, styleableArrays);
            int aarRCount = 0;
            for (var ae : aarIntRes.entrySet()) {
                writeRJava(outJavaDir, ae.getKey(), ae.getValue(), aarStyleables.getOrDefault(ae.getKey(), new LinkedHashSet<>()));
                aarRCount++;
            }
            return new Result(0, "generated R.java (" + totalEntries + " entries, +" + aarRCount + " AAR R classes)");
        } catch (Throwable t) {
            Result r = new Result(1, "R_CLASS error: " + t.getMessage());
            r.logs.add(t.toString());
            return r;
        }
    }

    private static void parseRTxtLines(
            List<String> lines,
            LinkedHashMap<String, LinkedHashSet<String>> intRes,
            LinkedHashSet<String> styleableArrays
    ) {
        for (String line : lines) {
            String t = line.trim();
            if (t.isEmpty()) continue;
            String[] parts = t.split("\\s+");
            if (parts.length < 3) continue;
            if (parts[0].equals("int")) {
                intRes.computeIfAbsent(parts[1], k -> new LinkedHashSet<>()).add(sanitizeRName(parts[2]));
            } else if (parts[0].equals("int[]") && parts[1].equals("styleable")) {
                styleableArrays.add(sanitizeRName(parts[2]));
            }
        }
    }

    private static String extractManifestPackage(String xml) {
        int p = xml.indexOf("package=\"");
        if (p < 0) return "";
        int s = p + 9;
        int e = xml.indexOf('"', s);
        return (e > s) ? xml.substring(s, e).trim() : "";
    }

    private static int writeRJava(
            Path outJavaDir, String pkg,
            LinkedHashMap<String, LinkedHashSet<String>> intRes,
            LinkedHashSet<String> styleableArrays
    ) throws IOException {
        Path rFile = outJavaDir.resolve(pkg.replace('.', '/')).resolve("R.java");
        Files.createDirectories(rFile.getParent());
        StringBuilder sb = new StringBuilder(65536);
        sb.append("package ").append(pkg).append(";\n\npublic final class R {\n");
        int nextId = 0x7f010001;
        int totalEntries = 0;

        for (String std : new String[]{"anim", "array", "attr", "bool", "color", "dimen", "drawable", "font", "id", "integer", "layout", "menu", "mipmap", "plurals", "raw", "string", "style", "styleable", "xml"}) {
            intRes.putIfAbsent(std, new LinkedHashSet<>());
        }

        for (var e : intRes.entrySet()) {
            String type = e.getKey();
            if (!type.matches("[a-zA-Z_][a-zA-Z0-9_]*")) continue;
            sb.append("  public static final class ").append(type).append(" {\n");
            if (type.equals("styleable")) {
                for (String arr : styleableArrays) {
                    sb.append("    public static int[] ").append(arr).append(" = new int[0];\n");
                    totalEntries++;
                }
            }
            for (String name : e.getValue()) {
                if (type.equals("styleable") && styleableArrays.contains(name)) continue;
                sb.append("    public static int ").append(name).append(" = ").append(nextId++).append(";\n");
                totalEntries++;
            }
            sb.append("  }\n");
        }
        sb.append("}\n");
        writeIfChanged(rFile, sb.toString());
        return totalEntries;
    }

    private static void parseValuesResXml(
            Path xmlFile, DocumentBuilderFactory dbf,
            LinkedHashMap<String, LinkedHashSet<String>> intRes,
            LinkedHashSet<String> styleableArrays
    ) {
        try {
            Document doc = dbf.newDocumentBuilder().parse(xmlFile.toFile());
            Element root = doc.getDocumentElement();
            if (root == null) return;
            NodeList children = root.getChildNodes();
            for (int i = 0; i < children.getLength(); i++) {
                if (!(children.item(i) instanceof Element el)) continue;
                String tag = el.getTagName();
                String name = el.getAttribute("name");
                if (name == null || name.isEmpty()) continue;
                String sname = sanitizeRName(name);
                if (tag.equals("item")) {
                    String type = el.getAttribute("type");
                    if (type != null && !type.isEmpty()) {
                        intRes.computeIfAbsent(type, k -> new LinkedHashSet<>()).add(sname);
                    }
                } else if (tag.equals("string-array") || tag.equals("integer-array") || tag.equals("array")) {
                    intRes.computeIfAbsent("array", k -> new LinkedHashSet<>()).add(sname);
                } else if (tag.equals("declare-styleable")) {
                    styleableArrays.add(sname);
                    NodeList attrs = el.getElementsByTagName("attr");
                    for (int j = 0; j < attrs.getLength(); j++) {
                        if (attrs.item(j) instanceof Element ael) {
                            String aname = ael.getAttribute("name");
                            if (aname != null && !aname.isEmpty()) {
                                String cleanA = sanitizeRName(aname);
                                intRes.computeIfAbsent("styleable", k -> new LinkedHashSet<>()).add(sname + "_" + cleanA);
                                if (!aname.contains(":")) {
                                    intRes.computeIfAbsent("attr", k -> new LinkedHashSet<>()).add(cleanA);
                                }
                            }
                        }
                    }
                } else {
                    intRes.computeIfAbsent(tag, k -> new LinkedHashSet<>()).add(sname);
                }
            }
        } catch (Exception ignored) {}
    }

    private static void scanXmlIds(Path xmlFile, LinkedHashSet<String> ids) {
        try {
            String txt = Files.readString(xmlFile, StandardCharsets.UTF_8);
            int p = 0;
            while ((p = txt.indexOf("@+id/", p)) >= 0) {
                int s = p + 5;
                int e = s;
                while (e < txt.length()) {
                    char c = txt.charAt(e);
                    if (Character.isLetterOrDigit(c) || c == '_' || c == '.' || c == '-') e++;
                    else break;
                }
                if (e > s) ids.add(sanitizeRName(txt.substring(s, e)));
                p = e;
            }
        } catch (Exception ignored) {}
    }

    private static String stripResExtension(String fn) {
        if (fn.endsWith(".9.png")) return fn.substring(0, fn.length() - 6);
        int dot = fn.lastIndexOf('.');
        return (dot > 0) ? fn.substring(0, dot) : fn;
    }

    private static String sanitizeRName(String raw) {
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
}
