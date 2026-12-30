import java.io.*;
import java.net.URI;
import java.net.http.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.time.Duration;
import java.util.*;
import java.util.concurrent.*;
import java.util.regex.*;
import java.util.stream.Stream;
import javax.xml.parsers.*;
import org.w3c.dom.*;

/**
 * Gradle-free transitive Maven POM + Gradle Module Metadata (.module) resolver.
 *
 * Cache lookup order (reuse-first):
 *   1. Read-only: $GRADLE_USER_HOME/caches/modules-2/files-2.1 (and ~/.gradle/...)
 *   2. Read-only: ~/.m2/repository
 *   3. Read/Write: $SPINEL_HOME/caches/modules-2 (created cleanly on first download)
 */
public final class MavenResolver {

    public static final class Coord {
        public final String group;
        public final String artifact;
        public final String version;
        public final boolean isPlatform;
        public final boolean fromKmpRedirect;
        public final Set<String> exclusions;

        public Coord(String group, String artifact, String version, boolean isPlatform, Set<String> exclusions) {
            this(group, artifact, version, isPlatform, false, exclusions);
        }

        public Coord(String group, String artifact, String version, boolean isPlatform, boolean fromKmpRedirect, Set<String> exclusions) {
            this.group = group;
            this.artifact = artifact;
            this.version = version == null ? "" : version;
            this.isPlatform = isPlatform;
            this.fromKmpRedirect = fromKmpRedirect;
            this.exclusions = exclusions == null ? Collections.emptySet() : exclusions;
        }

        public String ga() { return group + ":" + artifact; }
        public String gav() { return group + ":" + artifact + ":" + version; }
    }

    public static final class ResolveResult {
        public final List<String> compileFiles = new ArrayList<>();
        public final List<String> runtimeFiles = new ArrayList<>();
        public final List<String> warnings = new ArrayList<>();
        public int reusedFromGradle = 0;
        public int reusedFromM2 = 0;
        public int reusedFromSpinel = 0;
        public int downloaded = 0;
    }

    private final List<Path> gradleFiles21Dirs = new ArrayList<>();
    private final Path m2Dir;
    private final Path spinelModulesDir;
    private final List<String> repoUrls;
    private final boolean offline;
    private final HttpClient http;

    private final Map<String, Path> fileCache = new ConcurrentHashMap<>();
    private final Set<String> missingCache = ConcurrentHashMap.newKeySet();
    private final Map<String, PomModel> pomCache = new ConcurrentHashMap<>();
    private final Map<String, Path> gradleFileIndex = new ConcurrentHashMap<>();
    private final Set<String> indexedVersions = ConcurrentHashMap.newKeySet();

    public MavenResolver(Path spinelHome, List<String> repoUrls, boolean offline) {
        this.repoUrls = new ArrayList<>();
        for (String u : repoUrls) {
            if (u != null && (u.startsWith("http://") || u.startsWith("https://"))) {
                this.repoUrls.add(u.endsWith("/") ? u : (u + "/"));
            }
        }
        if (this.repoUrls.isEmpty()) {
            this.repoUrls.add("https://repo.maven.apache.org/maven2/");
            this.repoUrls.add("https://dl.google.com/dl/android/maven2/");
        }
        this.offline = offline;

        String guh = System.getenv("GRADLE_USER_HOME");
        if (guh != null && !guh.isEmpty()) {
            Path p = Paths.get(guh, "caches", "modules-2", "files-2.1");
            if (Files.isDirectory(p)) gradleFiles21Dirs.add(p);
        }
        String home = System.getProperty("user.home", "");
        if (!home.isEmpty()) {
            Path gp = Paths.get(home, ".gradle", "caches", "modules-2", "files-2.1");
            if (Files.isDirectory(gp) && !gradleFiles21Dirs.contains(gp)) gradleFiles21Dirs.add(gp);
            Path m2 = Paths.get(home, ".m2", "repository");
            this.m2Dir = Files.isDirectory(m2) ? m2 : null;
        } else {
            this.m2Dir = null;
        }

        this.spinelModulesDir = spinelHome.resolve("caches").resolve("modules-2");
        this.http = HttpClient.newBuilder()
                .followRedirects(HttpClient.Redirect.NORMAL)
                .connectTimeout(Duration.ofSeconds(15))
                .build();
    }

    /** Locate a Maven artifact file using reuse-first cache lookup, then HTTPS download. */
    public Path locateFile(String group, String artifact, String version, String fileName, ResolveResult stats) {
        if (group.isEmpty() || artifact.isEmpty() || version.isEmpty() || fileName.isEmpty()) return null;
        String key = group + ":" + artifact + ":" + version + ":" + fileName;
        Path cached = fileCache.get(key);
        if (cached != null) return cached;
        if (missingCache.contains(key)) return null;

        // 1. Gradle cache (read-only): <files-2.1>/<group>/<artifact>/<version>/<hash>/<fileName>
        Path gFound = findInGradleCache(group, artifact, version, fileName);
        if (gFound != null) {
            fileCache.put(key, gFound);
            if (stats != null && (fileName.endsWith(".jar") || fileName.endsWith(".aar"))) stats.reusedFromGradle++;
            return gFound;
        }

        String relPath = group.replace('.', '/') + "/" + artifact + "/" + version + "/" + fileName;

        // 2. Maven local ~/.m2/repository (read-only)
        if (m2Dir != null) {
            Path m2File = m2Dir.resolve(relPath);
            if (Files.isRegularFile(m2File)) {
                fileCache.put(key, m2File);
                if (stats != null && (fileName.endsWith(".jar") || fileName.endsWith(".aar"))) stats.reusedFromM2++;
                return m2File;
            }
        }

        // 3. Spinel's own clean modules-2 cache
        Path sFile = spinelModulesDir.resolve(relPath);
        if (Files.isRegularFile(sFile)) {
            fileCache.put(key, sFile);
            if (stats != null && (fileName.endsWith(".jar") || fileName.endsWith(".aar"))) stats.reusedFromSpinel++;
            return sFile;
        }

        // 4. Download over HTTPS into Spinel's modules-2 cache
        if (!offline) {
            for (String repo : repoUrls) {
                String url = repo + relPath;
                if (downloadTo(url, sFile)) {
                    fileCache.put(key, sFile);
                    if (stats != null && (fileName.endsWith(".jar") || fileName.endsWith(".aar"))) stats.downloaded++;
                    return sFile;
                }
            }
        }

        missingCache.add(key);
        return null;
    }

    private Path findInGradleCache(String group, String artifact, String version, String fileName) {
        String verKey = group + ":" + artifact + ":" + version;
        if (indexedVersions.add(verKey)) {
            for (Path root : gradleFiles21Dirs) {
                Path vDir = root.resolve(group).resolve(artifact).resolve(version);
                if (!Files.isDirectory(vDir)) continue;
                try (Stream<Path> hashes = Files.list(vDir)) {
                    hashes.filter(Files::isDirectory).forEach(hDir -> {
                        try (Stream<Path> files = Files.list(hDir)) {
                            files.filter(Files::isRegularFile).forEach(f -> {
                                String fn = f.getFileName().toString();
                                gradleFileIndex.putIfAbsent(verKey + ":" + fn, f);
                            });
                        } catch (IOException ignored) {}
                    });
                } catch (IOException ignored) {}
            }
        }
        return gradleFileIndex.get(verKey + ":" + fileName);
    }

    private boolean downloadTo(String url, Path dest) {
        try {
            HttpRequest req = HttpRequest.newBuilder(URI.create(url))
                    .timeout(Duration.ofSeconds(30))
                    .header("User-Agent", "spinel/1.0")
                    .GET()
                    .build();
            HttpResponse<byte[]> resp = http.send(req, HttpResponse.BodyHandlers.ofByteArray());
            if (resp.statusCode() == 200) {
                Files.createDirectories(dest.getParent());
                Path tmp = dest.resolveSibling(dest.getFileName().toString() + ".tmp");
                Files.write(tmp, resp.body());
                Files.move(tmp, dest, StandardCopyOption.REPLACE_EXISTING);
                return true;
            }
        } catch (Exception ignored) {}
        return false;
    }

    public ResolveResult resolve(List<Coord> roots, String targetPlatform, String scope) {
        ResolveResult res = new ResolveResult();
        boolean isRuntime = scope.equals("runtime");
        boolean isTest = scope.equals("test");
        boolean isAndroid = targetPlatform.equals("android");

        // Selected highest version per group:artifact
        Map<String, String> selectedVer = new LinkedHashMap<>();
        Map<String, String> managedVer = new HashMap<>(); // from BOMs / dependencyManagement
        Map<String, Set<String>> excludedMap = new HashMap<>();
        Map<String, Boolean> resolvedModuleFlag = new HashMap<>();

        // Seed BOM platforms first
        ArrayDeque<Coord> queue = new ArrayDeque<>();
        Set<String> visitedBoms = new HashSet<>();
        for (Coord r : roots) {
            if (r.isPlatform && !r.version.isEmpty()) {
                collectBomManagedVersions(r.group, r.artifact, r.version, managedVer, visitedBoms);
            }
        }
        for (Coord r : roots) {
            if (r.isPlatform) continue;
            String v = r.version.isEmpty() ? managedVer.getOrDefault(r.ga(), "") : r.version;
            if (v.isEmpty()) {
                res.warnings.add("No version resolved for " + r.ga());
                continue;
            }
            if (shouldReplaceVersion(selectedVer.get(r.ga()), v)) {
                selectedVer.put(r.ga(), v);
                queue.add(new Coord(r.group, r.artifact, v, false, r.exclusions));
            }
        }

        // BFS transitive graph resolution
        int safetyLimit = 2500;
        Set<String> expanded = new HashSet<>();
        while (!queue.isEmpty() && expanded.size() < safetyLimit) {
            Coord cur = queue.removeFirst();
            String activeVer = selectedVer.getOrDefault(cur.ga(), cur.version);
            String expKey = cur.ga() + ":" + activeVer;
            if (!expanded.add(expKey)) continue;

            // Try Gradle Module Metadata (.module) first for accurate KMP/Android variant selection
            ModuleVariant mv = tryParseModuleVariant(cur.group, cur.artifact, activeVer, isAndroid, isRuntime || isTest, res);
            if (mv != null) {
                if (mv.redirectModule != null && !mv.redirectModule.isEmpty()) {
                    // KMP umbrella redirects to platform-specific artifact (e.g. kotlinx-coroutines-core -> -jvm)
                    String[] parts = mv.redirectModule.split(":");
                    if (parts.length >= 2) {
                        String rg = parts[0], ra = parts[1];
                        String rv = (parts.length >= 3 && !parts[2].isEmpty()) ? parts[2] : activeVer;
                        String rga = rg + ":" + ra;
                        if (shouldReplaceVersion(selectedVer.get(rga), rv)) {
                            selectedVer.put(rga, rv);
                            queue.add(new Coord(rg, ra, rv, false, true, cur.exclusions));
                        }
                        resolvedModuleFlag.put(cur.ga(), false); // umbrella has no jar itself
                        continue;
                    }
                }
                resolvedModuleFlag.put(cur.ga(), !mv.fileName.isEmpty());
                for (Coord dep : mv.deps) {
                    if (cur.exclusions.contains(dep.ga()) || cur.exclusions.contains(dep.group + ":*")) continue;
                    if (dep.isPlatform) {
                        String bv = dep.version.isEmpty() ? managedVer.getOrDefault(dep.ga(), "") : dep.version;
                        if (!bv.isEmpty()) collectBomManagedVersions(dep.group, dep.artifact, bv, managedVer, visitedBoms);
                        continue;
                    }
                    String dv = dep.version.isEmpty() ? managedVer.getOrDefault(dep.ga(), "") : dep.version;
                    if (dv.isEmpty()) continue;
                    Set<String> mergedExc = new HashSet<>(cur.exclusions);
                    mergedExc.addAll(dep.exclusions);
                    if (shouldReplaceVersion(selectedVer.get(dep.ga()), dv)) {
                        selectedVer.put(dep.ga(), dv);
                        queue.add(new Coord(dep.group, dep.artifact, dv, false, mergedExc));
                    }
                }
                continue;
            }

            // Fallback to Maven POM
            PomModel pom = loadPom(cur.group, cur.artifact, activeVer);
            if (pom == null) {
                resolvedModuleFlag.put(cur.ga(), true);
                continue;
            }
            for (var me : pom.managedDeps.entrySet()) {
                managedVer.putIfAbsent(me.getKey(), me.getValue());
            }
            for (PomDep imp : pom.bomImports) {
                if (!imp.version.isEmpty() && !imp.version.startsWith("${")) {
                    collectBomManagedVersions(imp.group, imp.artifact, imp.version, managedVer, visitedBoms);
                }
            }
            resolvedModuleFlag.put(cur.ga(), !pom.packaging.equals("pom"));
            for (PomDep dep : pom.deps) {
                if (dep.optional) continue;
                String sc = dep.scope.isEmpty() ? "compile" : dep.scope;
                if (sc.equals("test") || sc.equals("system")) continue;
                if (sc.equals("provided") && !isTest) continue;
                if (sc.equals("runtime") && !isRuntime && !isTest && !pom.hasGradleMetadata && !cur.fromKmpRedirect) continue;
                if (cur.exclusions.contains(dep.ga()) || cur.exclusions.contains(dep.group + ":*")) continue;

                String dv = dep.version;
                if (dv.isEmpty()) dv = managedVer.getOrDefault(dep.ga(), "");
                if (dv.isEmpty() || dv.startsWith("${")) continue;
                if (dep.type.equals("pom")) continue;

                Set<String> mergedExc = new HashSet<>(cur.exclusions);
                mergedExc.addAll(dep.exclusions);
                if (shouldReplaceVersion(selectedVer.get(dep.ga()), dv)) {
                    selectedVer.put(dep.ga(), dv);
                    queue.add(new Coord(dep.group, dep.artifact, dv, false, mergedExc));
                }
            }
        }

        // AGP consistency: Android compileClasspath aligns versions with runtimeClasspath
        // (mirrors AGP's `compileClasspath.shouldResolveConsistentlyWith(runtimeClasspath)`).
        if (isAndroid && !isRuntime && !isTest) {
            Map<String, String> rtVers = resolveRuntimeVersions(roots, isAndroid);
            boolean anyUpgraded = false;
            for (var e : new ArrayList<>(selectedVer.entrySet())) {
                String rv = rtVers.get(e.getKey());
                if (rv != null && shouldReplaceVersion(e.getValue(), rv)) {
                    selectedVer.put(e.getKey(), rv);
                    anyUpgraded = true;
                }
            }
            if (anyUpgraded) {
                for (var e : new ArrayList<>(selectedVer.entrySet())) {
                    String ga = e.getKey();
                    int colon = ga.indexOf(':');
                    if (colon <= 0) continue;
                    String g = ga.substring(0, colon), a = ga.substring(colon + 1), v = e.getValue();
                    ModuleVariant mv = tryParseModuleVariant(g, a, v, isAndroid, false, res);
                    if (mv != null && mv.redirectModule != null && !mv.redirectModule.isEmpty()) {
                        String[] parts = mv.redirectModule.split(":");
                        if (parts.length >= 2) {
                            String rga = parts[0] + ":" + parts[1];
                            String rv = (parts.length >= 3 && !parts[2].isEmpty()) ? parts[2] : v;
                            if (shouldReplaceVersion(selectedVer.get(rga), rv)) {
                                selectedVer.put(rga, rv);
                                resolvedModuleFlag.put(rga, true);
                            }
                        }
                    }
                }
            }
        }

        // Materialize artifact files (.jar / .aar) in parallel (up to 4 threads) for fast cold downloads
        List<Map.Entry<String, String>> toMaterialize = new ArrayList<>();
        for (var e : selectedVer.entrySet()) {
            if (!Boolean.TRUE.equals(resolvedModuleFlag.getOrDefault(e.getKey(), Boolean.TRUE))) continue;
            if (e.getKey().indexOf(':') > 0) toMaterialize.add(e);
        }
        int threads = Math.min(4, Math.max(1, toMaterialize.size()));
        ExecutorService dlPool = Executors.newFixedThreadPool(threads);
        List<Future<Path>> futures = new ArrayList<>(toMaterialize.size());
        for (var e : toMaterialize) {
            final String ga = e.getKey();
            final String ver = e.getValue();
            futures.add(dlPool.submit(() -> {
                int col = ga.indexOf(':');
                String g = ga.substring(0, col);
                String a = ga.substring(col + 1);
                Path art = null;
                ModuleVariant mv = tryParseModuleVariant(g, a, ver, isAndroid, isRuntime || isTest, null);
                if (mv != null && !mv.fileName.isEmpty()) {
                    art = locateFile(g, a, ver, mv.fileName, res);
                }
                if (art == null) {
                    PomModel pom = loadPom(g, a, ver);
                    String ext = (pom != null && pom.packaging.equals("aar")) ? "aar" : "jar";
                    art = locateFile(g, a, ver, a + "-" + ver + "." + ext, res);
                    if (art == null && ext.equals("jar") && isAndroid) {
                        art = locateFile(g, a, ver, a + "-" + ver + ".aar", res);
                    }
                }
                return art;
            }));
        }
        dlPool.shutdown();
        Set<String> seenFiles = new LinkedHashSet<>();
        for (Future<Path> fut : futures) {
            try {
                Path art = fut.get();
                if (art != null && seenFiles.add(art.toString())) {
                    res.compileFiles.add(art.toString());
                    res.runtimeFiles.add(art.toString());
                }
            } catch (Exception ignored) {}
        }
        return res;
    }

    private Map<String, String> resolveRuntimeVersions(List<Coord> roots, boolean isAndroid) {
        Map<String, String> managedVer = new HashMap<>();
        Set<String> visitedBoms = new HashSet<>();
        for (Coord b : roots) {
            if (b.isPlatform && !b.version.isEmpty()) collectBomManagedVersions(b.group, b.artifact, b.version, managedVer, visitedBoms);
        }
        Map<String, String> selectedVer = new LinkedHashMap<>();
        ArrayDeque<Coord> queue = new ArrayDeque<>();
        for (Coord r : roots) {
            if (r.isPlatform) continue;
            String v = r.version.isEmpty() ? managedVer.getOrDefault(r.ga(), "") : r.version;
            if (v.isEmpty()) continue;
            if (shouldReplaceVersion(selectedVer.get(r.ga()), v)) {
                selectedVer.put(r.ga(), v);
                queue.add(new Coord(r.group, r.artifact, v, false, r.exclusions));
            }
        }
        ResolveResult dummy = new ResolveResult();
        Set<String> expanded = new HashSet<>();
        while (!queue.isEmpty() && expanded.size() < 2500) {
            Coord cur = queue.removeFirst();
            String activeVer = selectedVer.getOrDefault(cur.ga(), cur.version);
            if (!expanded.add(cur.ga() + ":" + activeVer)) continue;
            ModuleVariant mv = tryParseModuleVariant(cur.group, cur.artifact, activeVer, isAndroid, true, dummy);
            if (mv != null) {
                if (mv.redirectModule != null && !mv.redirectModule.isEmpty()) {
                    String[] parts = mv.redirectModule.split(":");
                    if (parts.length >= 2) {
                        String rga = parts[0] + ":" + parts[1];
                        String rv = (parts.length >= 3 && !parts[2].isEmpty()) ? parts[2] : activeVer;
                        if (shouldReplaceVersion(selectedVer.get(rga), rv)) {
                            selectedVer.put(rga, rv);
                            queue.add(new Coord(parts[0], parts[1], rv, false, true, cur.exclusions));
                        }
                        continue;
                    }
                }
                for (Coord dep : mv.deps) {
                    if (cur.exclusions.contains(dep.ga()) || cur.exclusions.contains(dep.group + ":*")) continue;
                    if (dep.isPlatform) {
                        String bv = dep.version.isEmpty() ? managedVer.getOrDefault(dep.ga(), "") : dep.version;
                        if (!bv.isEmpty()) collectBomManagedVersions(dep.group, dep.artifact, bv, managedVer, visitedBoms);
                        continue;
                    }
                    String dv = dep.version.isEmpty() ? managedVer.getOrDefault(dep.ga(), "") : dep.version;
                    if (dv.isEmpty()) continue;
                    if (shouldReplaceVersion(selectedVer.get(dep.ga()), dv)) {
                        selectedVer.put(dep.ga(), dv);
                        queue.add(new Coord(dep.group, dep.artifact, dv, false, cur.exclusions));
                    }
                }
                continue;
            }
            PomModel pom = loadPom(cur.group, cur.artifact, activeVer);
            if (pom == null) continue;
            for (var me : pom.managedDeps.entrySet()) managedVer.putIfAbsent(me.getKey(), me.getValue());
            for (PomDep imp : pom.bomImports) {
                if (!imp.version.isEmpty() && !imp.version.startsWith("${")) {
                    collectBomManagedVersions(imp.group, imp.artifact, imp.version, managedVer, visitedBoms);
                }
            }
            for (PomDep dep : pom.deps) {
                if (dep.optional || dep.type.equals("pom")) continue;
                String sc = dep.scope.isEmpty() ? "compile" : dep.scope;
                if (sc.equals("test") || sc.equals("system") || sc.equals("provided")) continue;
                if (cur.exclusions.contains(dep.ga()) || cur.exclusions.contains(dep.group + ":*")) continue;
                String dv = dep.version.isEmpty() ? managedVer.getOrDefault(dep.ga(), "") : dep.version;
                if (dv.isEmpty() || dv.startsWith("${")) continue;
                if (shouldReplaceVersion(selectedVer.get(dep.ga()), dv)) {
                    selectedVer.put(dep.ga(), dv);
                    queue.add(new Coord(dep.group, dep.artifact, dv, false, cur.exclusions));
                }
            }
        }
        return selectedVer;
    }

    private void collectBomManagedVersions(String group, String artifact, String version, Map<String, String> managed, Set<String> visited) {
        String key = group + ":" + artifact + ":" + version;
        if (!visited.add(key)) return;
        PomModel pom = loadPom(group, artifact, version);
        if (pom == null) return;
        for (var e : pom.managedDeps.entrySet()) {
            managed.putIfAbsent(e.getKey(), e.getValue());
        }
        for (PomDep imp : pom.bomImports) {
            if (!imp.version.isEmpty() && !imp.version.startsWith("${")) {
                collectBomManagedVersions(imp.group, imp.artifact, imp.version, managed, visited);
            }
        }
    }

    // --- POM Parsing ---

    private static final class PomDep {
        String group = "", artifact = "", version = "", scope = "compile", type = "jar";
        boolean optional = false;
        Set<String> exclusions = new HashSet<>();
        String ga() { return group + ":" + artifact; }
    }

    private static final class PomModel {
        String group = "", artifact = "", version = "", packaging = "jar";
        boolean hasGradleMetadata = false;
        Map<String, String> props = new HashMap<>();
        Map<String, String> managedDeps = new HashMap<>();
        List<PomDep> bomImports = new ArrayList<>();
        List<PomDep> deps = new ArrayList<>();
    }

    private PomModel loadPom(String group, String artifact, String version) {
        String key = group + ":" + artifact + ":" + version;
        if (pomCache.containsKey(key)) return pomCache.get(key);
        Path pomPath = locateFile(group, artifact, version, artifact + "-" + version + ".pom", null);
        if (pomPath == null) return null;

        try {
            String rawPom = Files.readString(pomPath, StandardCharsets.UTF_8);
            DocumentBuilderFactory dbf = DocumentBuilderFactory.newInstance();
            dbf.setFeature("http://apache.org/xml/features/disallow-doctype-decl", false);
            dbf.setFeature("http://xml.org/sax/features/external-general-entities", false);
            dbf.setFeature("http://xml.org/sax/features/external-parameter-entities", false);
            Document doc = dbf.newDocumentBuilder().parse(new ByteArrayInputStream(rawPom.getBytes(StandardCharsets.UTF_8)));
            Element root = doc.getDocumentElement();

            PomModel m = new PomModel();
            m.hasGradleMetadata = rawPom.contains("published-with-gradle-metadata");
            m.group = childText(root, "groupId");
            m.artifact = childText(root, "artifactId");
            m.version = childText(root, "version");
            String pkg = childText(root, "packaging");
            m.packaging = pkg.isEmpty() ? "jar" : pkg;

            // Load parent POM if present
            Element parentEl = firstChild(root, "parent");
            if (parentEl != null) {
                String pg = childText(parentEl, "groupId");
                String pa = childText(parentEl, "artifactId");
                String pv = childText(parentEl, "version");
                if (m.group.isEmpty()) m.group = pg;
                if (m.version.isEmpty()) m.version = pv;
                PomModel parent = loadPom(pg, pa, pv);
                if (parent != null) {
                    m.props.putAll(parent.props);
                    m.managedDeps.putAll(parent.managedDeps);
                    m.bomImports.addAll(parent.bomImports);
                }
            }
            if (m.group.isEmpty()) m.group = group;
            if (m.artifact.isEmpty()) m.artifact = artifact;
            if (m.version.isEmpty()) m.version = version;

            // Properties
            m.props.put("project.groupId", m.group);
            m.props.put("project.artifactId", m.artifact);
            m.props.put("project.version", m.version);
            m.props.put("pom.groupId", m.group);
            m.props.put("pom.artifactId", m.artifact);
            m.props.put("pom.version", m.version);
            Element propsEl = firstChild(root, "properties");
            if (propsEl != null) {
                NodeList children = propsEl.getChildNodes();
                for (int i = 0; i < children.getLength(); i++) {
                    if (children.item(i) instanceof Element pe) {
                        m.props.put(pe.getTagName(), pe.getTextContent().trim());
                    }
                }
            }

            // dependencyManagement
            Element dmEl = firstChild(root, "dependencyManagement");
            if (dmEl != null) {
                Element depsEl = firstChild(dmEl, "dependencies");
                if (depsEl != null) {
                    for (Element d : childElements(depsEl, "dependency")) {
                        PomDep pd = parsePomDep(d, m.props);
                        if (pd.group.isEmpty() || pd.artifact.isEmpty()) continue;
                        if (pd.scope.equals("import") && pd.type.equals("pom")) {
                            m.bomImports.add(pd);
                        } else if (!pd.version.isEmpty()) {
                            m.managedDeps.put(pd.ga(), pd.version);
                        }
                    }
                }
            }

            // Direct dependencies
            Element depsEl = firstChild(root, "dependencies");
            if (depsEl != null) {
                for (Element d : childElements(depsEl, "dependency")) {
                    PomDep pd = parsePomDep(d, m.props);
                    if (!pd.group.isEmpty() && !pd.artifact.isEmpty()) {
                        if (pd.version.isEmpty()) pd.version = m.managedDeps.getOrDefault(pd.ga(), "");
                        m.deps.add(pd);
                    }
                }
            }
            pomCache.put(key, m);
            return m;
        } catch (Exception e) {
            return null;
        }
    }

    private PomDep parsePomDep(Element el, Map<String, String> props) {
        PomDep d = new PomDep();
        d.group = interp(childText(el, "groupId"), props);
        d.artifact = interp(childText(el, "artifactId"), props);
        d.version = cleanVersionSpec(interp(childText(el, "version"), props));
        String sc = childText(el, "scope");
        if (!sc.isEmpty()) d.scope = sc;
        String tp = childText(el, "type");
        if (!tp.isEmpty()) d.type = tp;
        d.optional = childText(el, "optional").equalsIgnoreCase("true");
        Element exs = firstChild(el, "exclusions");
        if (exs != null) {
            for (Element ex : childElements(exs, "exclusion")) {
                String eg = childText(ex, "groupId");
                String ea = childText(ex, "artifactId");
                if (!eg.isEmpty() && !ea.isEmpty()) d.exclusions.add(eg + ":" + ea);
            }
        }
        return d;
    }

    private static String interp(String s, Map<String, String> props) {
        if (s == null || !s.contains("${")) return s == null ? "" : s;
        String cur = s;
        for (int pass = 0; pass < 4 && cur.contains("${"); pass++) {
            Matcher m = Pattern.compile("\\$\\{([^}]+)}").matcher(cur);
            StringBuilder sb = new StringBuilder();
            boolean changed = false;
            while (m.find()) {
                String rep = props.get(m.group(1));
                if (rep != null) {
                    m.appendReplacement(sb, Matcher.quoteReplacement(rep));
                    changed = true;
                } else {
                    m.appendReplacement(sb, Matcher.quoteReplacement(m.group(0)));
                }
            }
            m.appendTail(sb);
            cur = sb.toString();
            if (!changed) break;
        }
        return cur;
    }

    private static String cleanVersionSpec(String v) {
        if (v == null) return "";
        v = v.trim();
        // Handle Maven range like [1.2.3] or [1.2.3,2.0) -> extract first concrete version
        if ((v.startsWith("[") || v.startsWith("(")) && v.length() > 2) {
            int comma = v.indexOf(',');
            int end = (comma > 1) ? comma : Math.max(v.indexOf(']'), v.indexOf(')'));
            if (end > 1) return v.substring(1, end).trim();
        }
        return v;
    }

    // --- Minimal Gradle Module Metadata (.module) Variant Picker ---

    private static final class ModuleVariant {
        String fileName = "";
        String redirectModule = "";
        List<Coord> deps = new ArrayList<>();
    }

    private ModuleVariant tryParseModuleVariant(String group, String artifact, String version, boolean isAndroid, boolean isRuntime, ResolveResult stats) {
        Path mp = locateFile(group, artifact, version, artifact + "-" + version + ".module", stats);
        if (mp == null) return null;
        try {
            String json = Files.readString(mp, StandardCharsets.UTF_8);
            int vIdx = json.indexOf("\"variants\"");
            if (vIdx < 0) return null;
            int arrStart = json.indexOf('[', vIdx);
            int arrEnd = findMatching(json, arrStart, '[', ']');
            if (arrStart < 0 || arrEnd < 0) return null;

            List<String> variants = splitJsonObjectsInArray(json.substring(arrStart + 1, arrEnd));
            String bestVar = null;
            int bestScore = -1;
            for (String vObj : variants) {
                String name = jsonStringField(vObj, "name");
                String nl = name.toLowerCase();
                Map<String, String> attrs = jsonObjectStringFields(vObj, "attributes");

                // Skip non-library/documentation/metadata/platform-incompatible variants via GMM attributes first
                String category = attrs.getOrDefault("org.gradle.category", "");
                if (category.equals("documentation") || category.equals("verification") ||
                    category.equals("platform") || category.equals("enforced-platform")) {
                    continue;
                }
                String usage = attrs.getOrDefault("org.gradle.usage", "");
                String platType = attrs.getOrDefault("org.jetbrains.kotlin.platform.type", "");
                String buildType = attrs.getOrDefault("com.android.build.api.attributes.BuildTypeAttr", "");
                String targetEnv = attrs.getOrDefault("org.gradle.jvm.environment", "");

                if (!platType.isEmpty() && !platType.equals("jvm") && !platType.equals("androidJvm")) continue;
                if (nl.contains("source") || nl.contains("javadoc") || nl.contains("metadata") ||
                    nl.contains("ios") || nl.contains("macos") || nl.contains("linux") ||
                    nl.contains("mingw") || nl.contains("js") || nl.contains("wasm") ||
                    nl.contains("tvos") || nl.contains("watchos") || nl.contains("native")) {
                    continue;
                }
                if (!usage.isEmpty() && !usage.equals("java-api") && !usage.equals("java-runtime") &&
                    !usage.equals("kotlin-api") && !usage.equals("kotlin-runtime")) {
                    continue;
                }

                int score = 0;
                boolean wantsApi = !isRuntime;
                if (isAndroid) {
                    if (platType.equals("androidJvm") || targetEnv.equals("android")) score += 60;
                    else if (platType.equals("jvm") || targetEnv.equals("standard-jvm")) score += 30;
                    else if (nl.contains("android")) score += 40;
                    else if (nl.contains("jvm")) score += 20;

                    if (buildType.equals("debug")) score += 8;
                    else if (buildType.equals("release")) score += 6;
                    else if (nl.contains("release")) score += 4;
                } else {
                    if (platType.equals("androidJvm") || targetEnv.equals("android")) continue;
                    if (platType.equals("jvm") || targetEnv.equals("standard-jvm")) score += 60;
                    else if (nl.contains("jvm")) score += 40;
                    else if (nl.contains("android")) continue;
                }

                if (wantsApi) {
                    if (usage.equals("java-api") || usage.equals("kotlin-api")) score += 25;
                    else if (nl.contains("api")) score += 15;
                } else {
                    if (usage.equals("java-runtime") || usage.equals("kotlin-runtime")) score += 25;
                    else if (nl.contains("runtime")) score += 15;
                }
                if (category.equals("library")) score += 5;
                if (nl.contains("compile")) score += 3;

                if (score > bestScore && (vObj.contains("\"files\"") || vObj.contains("\"available-at\"") || vObj.contains("\"dependencies\""))) {
                    bestScore = score;
                    bestVar = vObj;
                }
            }
            if (bestVar == null) return null;

            ModuleVariant out = new ModuleVariant();
            // available-at redirect (common in KMP umbrella modules)
            int availIdx = bestVar.indexOf("\"available-at\"");
            if (availIdx >= 0) {
                int os = bestVar.indexOf('{', availIdx);
                int oe = findMatching(bestVar, os, '{', '}');
                if (os >= 0 && oe > os) {
                    String ab = bestVar.substring(os, oe + 1);
                    String rg = jsonStringField(ab, "group");
                    String ra = jsonStringField(ab, "module");
                    String rv = jsonStringField(ab, "version");
                    if (!rg.isEmpty() && !ra.isEmpty()) {
                        out.redirectModule = rg + ":" + ra + ":" + rv;
                        return out;
                    }
                }
            }

            // Pick jar/aar file name
            int fIdx = bestVar.indexOf("\"files\"");
            if (fIdx >= 0) {
                int fs = bestVar.indexOf('[', fIdx);
                int fe = findMatching(bestVar, fs, '[', ']');
                if (fs >= 0 && fe > fs) {
                    for (String fo : splitJsonObjectsInArray(bestVar.substring(fs + 1, fe))) {
                        String fn = jsonStringField(fo, "name");
                        if (fn.endsWith(".jar") || fn.endsWith(".aar")) {
                            out.fileName = fn;
                            break;
                        }
                    }
                }
            }

            // Dependencies inside the chosen variant
            int dIdx = bestVar.indexOf("\"dependencies\"");
            if (dIdx >= 0) {
                int ds = bestVar.indexOf('[', dIdx);
                int de = findMatching(bestVar, ds, '[', ']');
                if (ds >= 0 && de > ds) {
                    for (String dobj : splitJsonObjectsInArray(bestVar.substring(ds + 1, de))) {
                        String dg = jsonStringField(dobj, "group");
                        String dm = jsonStringField(dobj, "module");
                        String dv = "";
                        int verIdx = dobj.indexOf("\"version\"");
                        if (verIdx >= 0) {
                            int vs = dobj.indexOf('{', verIdx);
                            int ve = findMatching(dobj, vs, '{', '}');
                            if (vs >= 0 && ve > vs) {
                                String vb = dobj.substring(vs, ve + 1);
                                dv = jsonStringField(vb, "requires");
                                if (dv.isEmpty()) dv = jsonStringField(vb, "strictly");
                                if (dv.isEmpty()) dv = jsonStringField(vb, "prefers");
                            }
                        }
                        boolean isPlat = dobj.contains("\"platform\"");
                        if (!dg.isEmpty() && !dm.isEmpty()) {
                            out.deps.add(new Coord(dg, dm, dv, isPlat, Collections.emptySet()));
                        }
                    }
                }
            }
            return out;
        } catch (Exception e) {
            return null;
        }
    }

    private static boolean shouldReplaceVersion(String existing, String candidate) {
        if (existing == null || existing.isEmpty()) return true;
        if (candidate == null || candidate.isEmpty()) return false;
        return compareVersions(candidate, existing) > 0;
    }

    public static int compareVersions(String a, String b) {
        if (a.equals(b)) return 0;
        String[] ta = a.split("[.\\-_+]");
        String[] tb = b.split("[.\\-_+]");
        int n = Math.max(ta.length, tb.length);
        for (int i = 0; i < n; i++) {
            String sa = i < ta.length ? ta[i] : "";
            String sb = i < tb.length ? tb[i] : "";
            if (sa.equals(sb)) continue;
            boolean na = isDigits(sa), nb = isDigits(sb);
            if (na && nb) {
                int cmp = Long.compare(Long.parseLong(sa), Long.parseLong(sb));
                if (cmp != 0) return cmp;
            } else if (na != nb) {
                return na ? 1 : -1; // stable numeric release > alpha/beta/rc qualifier
            } else {
                int cmp = sa.compareToIgnoreCase(sb);
                if (cmp != 0) return cmp;
            }
        }
        return 0;
    }

    private static boolean isDigits(String s) {
        if (s.isEmpty() || s.length() > 12) return false;
        for (int i = 0; i < s.length(); i++) if (!Character.isDigit(s.charAt(i))) return false;
        return true;
    }

    private static Element firstChild(Element parent, String tag) {
        NodeList nl = parent.getChildNodes();
        for (int i = 0; i < nl.getLength(); i++) {
            if (nl.item(i) instanceof Element el && el.getTagName().equals(tag)) return el;
        }
        return null;
    }

    private static List<Element> childElements(Element parent, String tag) {
        List<Element> out = new ArrayList<>();
        NodeList nl = parent.getChildNodes();
        for (int i = 0; i < nl.getLength(); i++) {
            if (nl.item(i) instanceof Element el && el.getTagName().equals(tag)) out.add(el);
        }
        return out;
    }

    private static String childText(Element parent, String tag) {
        Element el = firstChild(parent, tag);
        return el == null ? "" : el.getTextContent().trim();
    }

    private static int findMatching(String s, int openIdx, char openCh, char closeCh) {
        if (openIdx < 0 || openIdx >= s.length() || s.charAt(openIdx) != openCh) return -1;
        int depth = 0;
        boolean inStr = false, esc = false;
        for (int i = openIdx; i < s.length(); i++) {
            char c = s.charAt(i);
            if (esc) { esc = false; continue; }
            if (inStr) {
                if (c == '\\') esc = true;
                else if (c == '"') inStr = false;
                continue;
            }
            if (c == '"') inStr = true;
            else if (c == openCh) depth++;
            else if (c == closeCh) {
                depth--;
                if (depth == 0) return i;
            }
        }
        return -1;
    }

    private static List<String> splitJsonObjectsInArray(String body) {
        List<String> out = new ArrayList<>();
        int i = 0;
        while (i < body.length()) {
            int s = body.indexOf('{', i);
            if (s < 0) break;
            int e = findMatching(body, s, '{', '}');
            if (e < 0) break;
            out.add(body.substring(s, e + 1));
            i = e + 1;
        }
        return out;
    }

    private static String jsonStringField(String obj, String key) {
        String pat = "\"" + key + "\"";
        int idx = obj.indexOf(pat);
        if (idx < 0) return "";
        int col = obj.indexOf(':', idx + pat.length());
        if (col < 0) return "";
        int q1 = obj.indexOf('"', col + 1);
        if (q1 < 0) return "";
        int q2 = q1 + 1;
        while (q2 < obj.length()) {
            if (obj.charAt(q2) == '\\') { q2 += 2; continue; }
            if (obj.charAt(q2) == '"') break;
            q2++;
        }
        return q2 < obj.length() ? obj.substring(q1 + 1, q2) : "";
    }

    private static Map<String, String> jsonObjectStringFields(String parentObj, String key) {
        Map<String, String> map = new HashMap<>();
        String pat = "\"" + key + "\"";
        int idx = parentObj.indexOf(pat);
        if (idx < 0) return map;
        int col = parentObj.indexOf(':', idx + pat.length());
        if (col < 0) return map;
        int s = parentObj.indexOf('{', col + 1);
        int e = findMatching(parentObj, s, '{', '}');
        if (s < 0 || e <= s) return map;
        String body = parentObj.substring(s + 1, e);
        int i = 0;
        while (i < body.length()) {
            int k1 = body.indexOf('"', i);
            if (k1 < 0) break;
            int k2 = body.indexOf('"', k1 + 1);
            if (k2 < 0) break;
            String k = body.substring(k1 + 1, k2);
            int c = body.indexOf(':', k2 + 1);
            if (c < 0) break;
            int p = c + 1;
            while (p < body.length() && Character.isWhitespace(body.charAt(p))) p++;
            if (p < body.length() && body.charAt(p) == '"') {
                int v2 = p + 1;
                while (v2 < body.length()) {
                    if (body.charAt(v2) == '\\') { v2 += 2; continue; }
                    if (body.charAt(v2) == '"') break;
                    v2++;
                }
                if (v2 < body.length()) {
                    map.put(k, body.substring(p + 1, v2));
                    i = v2 + 1;
                    continue;
                }
            }
            int nextComma = body.indexOf(',', p);
            i = nextComma < 0 ? body.length() : nextComma + 1;
        }
        return map;
    }

    /**
     * Standalone zero-dependency CLI entrypoint so Spinel can bootstrap Kotlin BTA + R8
     * on a brand-new PC with zero Gradle installed (requires only JDK 17+).
     */
    public static void main(String[] args) {
        Path spinelHome = null;
        String platform = "jvm";
        String scope = "runtime";
        boolean offline = false;
        List<String> repos = new ArrayList<>();
        List<Coord> roots = new ArrayList<>();

        for (int i = 0; i < args.length; i++) {
            String a = args[i];
            if (a.equals("--spinel-home") && i + 1 < args.length) spinelHome = Paths.get(args[++i]);
            else if (a.equals("--platform") && i + 1 < args.length) platform = args[++i];
            else if (a.equals("--scope") && i + 1 < args.length) scope = args[++i];
            else if (a.equals("--offline")) offline = true;
            else if (a.equals("--repo") && i + 1 < args.length) repos.add(args[++i]);
            else if ((a.equals("--dep") || a.equals("--bom")) && i + 1 < args.length) {
                boolean isPlat = a.equals("--bom");
                String[] parts = args[++i].split(":");
                if (parts.length >= 2) {
                    roots.add(new Coord(parts[0], parts[1], parts.length >= 3 ? parts[2] : "", isPlat, Collections.emptySet()));
                }
            }
        }
        if (spinelHome == null) {
            String envSh = System.getenv("SPINEL_HOME");
            String guh = System.getenv("GRADLE_USER_HOME");
            if (envSh != null && !envSh.isEmpty()) spinelHome = Paths.get(envSh);
            else if (guh != null && !guh.isEmpty()) {
                Path gp = Paths.get(guh).getParent();
                spinelHome = (gp != null ? gp : Paths.get(guh)).resolve(".spinel");
            } else {
                spinelHome = Paths.get(System.getProperty("user.home", ".")).resolve(".spinel");
            }
        }
        MavenResolver resolver = new MavenResolver(spinelHome, repos, offline);
        ResolveResult res = resolver.resolve(roots, platform, scope);
        System.err.println("[spinel bootstrap] Resolved " + res.compileFiles.size()
                + " JAR(s) (gradle=" + res.reusedFromGradle + ", m2=" + res.reusedFromM2
                + ", spinel=" + res.reusedFromSpinel + ", downloaded=" + res.downloaded + ")");
        for (String f : res.compileFiles) System.out.println(f);
        System.exit(res.compileFiles.isEmpty() ? 1 : 0);
    }
}
