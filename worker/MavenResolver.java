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
        public final boolean transitive;
        public final String ext;
        public final String classifier;
        public final Set<String> exclusions;

        public Coord(String group, String artifact, String version, boolean isPlatform, Set<String> exclusions) {
            this(group, artifact, version, isPlatform, false, true, "", "", exclusions);
        }

        public Coord(String group, String artifact, String version, boolean isPlatform, boolean fromKmpRedirect, Set<String> exclusions) {
            this(group, artifact, version, isPlatform, fromKmpRedirect, true, "", "", exclusions);
        }

        public Coord(String group, String artifact, String version, boolean isPlatform, boolean fromKmpRedirect,
                     boolean transitive, String ext, Set<String> exclusions) {
            this(group, artifact, version, isPlatform, fromKmpRedirect, transitive, ext, "", exclusions);
        }

        public Coord(String group, String artifact, String version, boolean isPlatform, boolean fromKmpRedirect,
                     boolean transitive, String ext, String classifier, Set<String> exclusions) {
            this.group = group;
            this.artifact = artifact;
            this.version = version == null ? "" : version;
            this.isPlatform = isPlatform;
            this.fromKmpRedirect = fromKmpRedirect;
            this.transitive = transitive;
            this.ext = ext == null ? "" : ext;
            this.classifier = classifier == null ? "" : classifier;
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

    private static final class IvyRepo {
        final String baseUrl;
        final String pattern;
        final String includeGa;
        IvyRepo(String baseUrl, String pattern, String includeGa) {
            this.baseUrl = baseUrl.endsWith("/") ? baseUrl : (baseUrl + "/");
            this.pattern = pattern;
            this.includeGa = includeGa == null ? "" : includeGa;
        }
        boolean matches(String g, String a) {
            return includeGa.isEmpty() || includeGa.equals(":") || includeGa.equals(g + ":" + a);
        }
        String expand(String g, String a, String v, String classifier, String ext) {
            return baseUrl + pattern
                    .replace("[organisation]", g)
                    .replace("[organization]", g)
                    .replace("[module]", a)
                    .replace("[artifact]", a)
                    .replace("[revision]", v)
                    .replace("[classifier]", classifier == null ? "" : classifier)
                    .replace("[ext]", ext == null ? "jar" : ext);
        }
    }

    private final List<Path> gradleFiles21Dirs = new ArrayList<>();
    private final Path m2Dir;
    private final Path spinelModulesDir;
    private final List<String> repoUrls;
    private final List<IvyRepo> ivyRepos = new ArrayList<>();
    private final boolean offline;
    private final HttpClient http;

    private final Map<String, Path> fileCache = new ConcurrentHashMap<>();
    private final Set<String> missingCache = ConcurrentHashMap.newKeySet();
    private final Map<String, PomModel> pomCache = new ConcurrentHashMap<>();
    private final Map<String, Optional<Map<String, Object>>> moduleJsonCache = new ConcurrentHashMap<>();
    private final Map<String, Path> gradleFileIndex = new ConcurrentHashMap<>();
    private final Set<String> indexedVersions = ConcurrentHashMap.newKeySet();

    public MavenResolver(Path spinelHome, List<String> repoUrls, boolean offline) {
        this(spinelHome, repoUrls, offline, false);
    }

    public MavenResolver(Path spinelHome, List<String> repoUrls, boolean offline, boolean isolatedCacheOnly) {
        this.repoUrls = new ArrayList<>();
        for (String u : repoUrls) {
            if (u == null) continue;
            if (u.startsWith("ivy:")) {
                String[] parts = u.substring(4).split("\\|", -1);
                if (parts.length >= 2 && !parts[0].isEmpty() && !parts[1].isEmpty()) {
                    ivyRepos.add(new IvyRepo(parts[0], parts[1], parts.length >= 3 ? parts[2] : ""));
                }
            } else if (u.startsWith("http://") || u.startsWith("https://")) {
                this.repoUrls.add(u.endsWith("/") ? u : (u + "/"));
            }
        }
        if (this.repoUrls.isEmpty()) {
            this.repoUrls.add("https://repo.maven.apache.org/maven2/");
            this.repoUrls.add("https://dl.google.com/dl/android/maven2/");
        }
        this.offline = offline;

        Path foundM2 = null;
        if (!isolatedCacheOnly) {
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
                if (Files.isDirectory(m2)) foundM2 = m2;
            }
        }
        this.m2Dir = foundM2;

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

        // 4. Download over HTTPS into Spinel's modules-2 cache (Maven repos, then Ivy patternLayout repos)
        if (!offline) {
            for (String repo : repoUrls) {
                String url = repo + relPath;
                if (downloadTo(url, sFile)) {
                    fileCache.put(key, sFile);
                    if (stats != null && (fileName.endsWith(".jar") || fileName.endsWith(".aar") || fileName.endsWith(".zip"))) stats.downloaded++;
                    return sFile;
                }
            }
            if (!ivyRepos.isEmpty()) {
                int dot = fileName.lastIndexOf('.');
                String ext = (dot > 0) ? fileName.substring(dot + 1) : "jar";
                String stem = (dot > 0) ? fileName.substring(0, dot) : fileName;
                String prefix = artifact + "-" + version + "-";
                String cls = stem.startsWith(prefix) ? stem.substring(prefix.length()) : "";
                for (IvyRepo ir : ivyRepos) {
                    if (!ir.matches(group, artifact)) continue;
                    String url = ir.expand(group, artifact, version, cls, ext);
                    if (downloadTo(url, sFile)) {
                        fileCache.put(key, sFile);
                        if (stats != null) stats.downloaded++;
                        return sFile;
                    }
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

    private final Set<String> loggedDownloadErrors = ConcurrentHashMap.newKeySet();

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
        } catch (Exception e) {
            String host = URI.create(url).getHost();
            String errKey = (host != null ? host : url) + ":" + e.getClass().getSimpleName();
            if (loggedDownloadErrors.add(errKey)) {
                String msg = e.getMessage();
                Throwable cause = e.getCause();
                if (cause != null && cause.getMessage() != null && !cause.getMessage().isEmpty()) {
                    msg = (msg == null || msg.isEmpty()) ? cause.getMessage() : (msg + " (" + cause.getMessage() + ")");
                }
                System.err.println("[spinel maven] WARN: failed to fetch " + url + ": "
                        + e.getClass().getSimpleName() + (msg != null ? (": " + msg) : ""));
            }
        }
        return false;
    }

    private static final class GraphState {
        final Map<String, String> selectedVer = new LinkedHashMap<>();
        final Map<String, String> managedVer = new HashMap<>();       // BOMs & dependencyManagement
        final Map<String, String> constraints = new HashMap<>();      // GMM dependencyConstraints (apply if selected)
        final Map<String, Boolean> resolvedModuleFlag = new HashMap<>();
        final Map<String, String> variantFileName = new HashMap<>();  // ga -> resolved .module file name
        final Map<String, String> forcedExt = new HashMap<>();        // ga -> explicit @aar/@jar/@zip extension
        final Map<String, String> forcedClassifier = new HashMap<>(); // ga -> explicit classifier (e.g. windows-x86_64)
        final Map<String, Set<String>> activeExclusions = new HashMap<>();
        final Set<String> globalExclusions = new HashSet<>();
        final Set<String> visitedBoms = new HashSet<>();
        final Set<String> expanded = new HashSet<>();
        final ArrayDeque<Coord> queue = new ArrayDeque<>();
        final List<Coord> pendingVersionless = new ArrayList<>();
    }

    private void drainPendingVersionless(GraphState st) {
        if (st.pendingVersionless.isEmpty()) return;
        Iterator<Coord> it = st.pendingVersionless.iterator();
        while (it.hasNext()) {
            Coord p = it.next();
            String v = st.constraints.getOrDefault(p.ga(), st.managedVer.getOrDefault(p.ga(), ""));
            if (!v.isEmpty()) {
                it.remove();
                enqueueNode(st, p.group, p.artifact, v, false, p.transitive, p.ext, p.exclusions);
            }
        }
    }

    private static boolean isExcluded(Set<String> exclusions, String group, String artifact) {
        if (exclusions == null || exclusions.isEmpty()) return false;
        return exclusions.contains(group + ":" + artifact)
                || exclusions.contains(group + ":*")
                || exclusions.contains("*:" + artifact)
                || exclusions.contains("*:*");
    }

    private void recordConstraint(GraphState st, String ga, String ver) {
        if (ga.isEmpty() || ver == null || ver.isEmpty() || ver.startsWith("${")) return;
        String prevC = st.constraints.get(ga);
        if (shouldReplaceVersion(prevC, ver)) {
            st.constraints.put(ga, ver);
        }
        String prevM = st.managedVer.get(ga);
        if (prevM == null || shouldReplaceVersion(prevM, ver)) {
            st.managedVer.put(ga, ver);
        }
        // Per Gradle semantics: a constraint upgrades an already-selected node immediately and re-expands it.
        String curSel = st.selectedVer.get(ga);
        if (curSel != null && shouldReplaceVersion(curSel, ver)) {
            st.selectedVer.put(ga, ver);
            int col = ga.indexOf(':');
            if (col > 0) {
                st.queue.add(new Coord(ga.substring(0, col), ga.substring(col + 1), ver, false,
                        st.activeExclusions.getOrDefault(ga, Collections.emptySet())));
            }
        }
        drainPendingVersionless(st);
    }

    private String applyConstraint(GraphState st, String ga, String candidateVer) {
        String c = st.constraints.get(ga);
        if (c != null && !c.isEmpty() && shouldReplaceVersion(candidateVer, c)) {
            return c;
        }
        return candidateVer;
    }

    private void enqueueNode(GraphState st, String group, String artifact, String ver, boolean fromKmpRedirect, Set<String> exclusions) {
        enqueueNode(st, group, artifact, ver, fromKmpRedirect, true, "", exclusions);
    }

    private void enqueueNode(GraphState st, String group, String artifact, String ver, boolean fromKmpRedirect,
                             boolean transitive, String ext, Set<String> exclusions) {
        enqueueNode(st, group, artifact, ver, fromKmpRedirect, transitive, ext, "", exclusions);
    }

    private void enqueueNode(GraphState st, String group, String artifact, String ver, boolean fromKmpRedirect,
                             boolean transitive, String ext, String classifier, Set<String> exclusions) {
        if (isExcluded(st.globalExclusions, group, artifact)) return;
        String ga = group + ":" + artifact;
        String effVer = applyConstraint(st, ga, ver);
        if (effVer == null || effVer.isEmpty()) return;
        if (ext != null && !ext.isEmpty()) st.forcedExt.put(ga, ext);
        if (classifier != null && !classifier.isEmpty()) st.forcedClassifier.put(ga, classifier);
        if (shouldReplaceVersion(st.selectedVer.get(ga), effVer)) {
            st.selectedVer.put(ga, effVer);
            st.activeExclusions.put(ga, exclusions == null ? Collections.emptySet() : exclusions);
            st.queue.add(new Coord(group, artifact, effVer, false, fromKmpRedirect, transitive, ext, classifier, exclusions));
        }
    }

    private void runGraphBfs(GraphState st, boolean isAndroid, boolean isRuntime, boolean isTest, ResolveResult stats) {
        final int safetyLimit = 3000;
        while (!st.queue.isEmpty() && st.expanded.size() < safetyLimit) {
            Coord cur = st.queue.removeFirst();
            String activeVer = st.selectedVer.getOrDefault(cur.ga(), cur.version);
            String expKey = cur.ga() + ":" + activeVer + (cur.transitive ? "" : ":notrans");
            if (!st.expanded.add(expKey)) continue;

            if (!cur.transitive && !cur.ext.isEmpty()) {
                st.resolvedModuleFlag.put(cur.ga(), true);
                st.forcedExt.put(cur.ga(), cur.ext);
                continue;
            }

            // Try Gradle Module Metadata (.module) first via spec-compliant Attribute Matching
            ModuleVariant mv = tryParseModuleVariant(cur.group, cur.artifact, activeVer, isAndroid, isRuntime || isTest, stats);
            if (mv != null) {
                // Always apply variant dependencyConstraints first (even on redirects or dependency-only variants)
                for (var ce : mv.constraints.entrySet()) {
                    recordConstraint(st, ce.getKey(), ce.getValue());
                }
                if (mv.redirectModule != null && !mv.redirectModule.isEmpty()) {
                    String[] parts = mv.redirectModule.split(":");
                    if (parts.length >= 2) {
                        String rg = parts[0], ra = parts[1];
                        String rv = (parts.length >= 3 && !parts[2].isEmpty()) ? parts[2] : activeVer;
                        enqueueNode(st, rg, ra, rv, true, cur.transitive, "", "", cur.exclusions);
                        st.resolvedModuleFlag.put(cur.ga(), false); // umbrella has no jar itself
                        st.variantFileName.remove(cur.ga());
                        continue;
                    }
                }
                boolean hasFile = !mv.fileName.isEmpty();
                st.resolvedModuleFlag.put(cur.ga(), hasFile);
                if (hasFile) st.variantFileName.put(cur.ga(), mv.fileName);
                else st.variantFileName.remove(cur.ga());

                if (!cur.transitive) continue;

                for (Coord dep : mv.deps) {
                    if (isExcluded(cur.exclusions, dep.group, dep.artifact)) continue;
                    if (dep.isPlatform) {
                        String bv = dep.version.isEmpty() ? st.managedVer.getOrDefault(dep.ga(), "") : dep.version;
                        if (!bv.isEmpty()) collectBomManagedVersions(dep.group, dep.artifact, bv, st, isAndroid, isRuntime || isTest);
                        continue;
                    }
                    String dv = dep.version.isEmpty() ? st.managedVer.getOrDefault(dep.ga(), "") : dep.version;
                    if (dv.isEmpty()) continue;
                    Set<String> mergedExc = new HashSet<>(cur.exclusions);
                    mergedExc.addAll(dep.exclusions);
                    enqueueNode(st, dep.group, dep.artifact, dv, false, mergedExc);
                }
                continue;
            }

            if (!cur.transitive) {
                st.resolvedModuleFlag.put(cur.ga(), true);
                continue;
            }

            // Fallback to Maven POM
            PomModel pom = loadPom(cur.group, cur.artifact, activeVer);
            if (pom == null) {
                st.resolvedModuleFlag.put(cur.ga(), true);
                continue;
            }
            for (var me : pom.managedDeps.entrySet()) {
                st.managedVer.putIfAbsent(me.getKey(), me.getValue());
            }
            for (PomDep imp : pom.bomImports) {
                if (!imp.version.isEmpty() && !imp.version.startsWith("${")) {
                    collectBomManagedVersions(imp.group, imp.artifact, imp.version, st, isAndroid, isRuntime || isTest);
                }
            }
            drainPendingVersionless(st);
            st.resolvedModuleFlag.put(cur.ga(), !pom.packaging.equals("pom"));
            for (PomDep dep : pom.deps) {
                if (dep.optional) continue;
                String sc = dep.scope.isEmpty() ? "compile" : dep.scope;
                if (sc.equals("test") || sc.equals("system")) continue;
                if (sc.equals("provided") && !isTest) continue;
                if (sc.equals("runtime") && !isRuntime && !isTest && !pom.hasGradleMetadata && !cur.fromKmpRedirect) continue;
                if (isExcluded(cur.exclusions, dep.group, dep.artifact)) continue;

                String dv = dep.version;
                if (dv.isEmpty()) dv = st.managedVer.getOrDefault(dep.ga(), "");
                if (dv.isEmpty() || dv.startsWith("${")) continue;
                if (dep.type.equals("pom")) continue;

                Set<String> mergedExc = new HashSet<>(cur.exclusions);
                mergedExc.addAll(dep.exclusions);
                enqueueNode(st, dep.group, dep.artifact, dv, false, mergedExc);
            }
        }
    }

    private GraphState seedGraph(List<Coord> roots, boolean isAndroid, boolean isRuntime, boolean isTest,
                                 Set<String> globalExclusions, ResolveResult res) {
        GraphState st = new GraphState();
        if (globalExclusions != null) st.globalExclusions.addAll(globalExclusions);
        for (Coord r : roots) {
            if (r.isPlatform && !r.version.isEmpty()) {
                collectBomManagedVersions(r.group, r.artifact, r.version, st, isAndroid, isRuntime || isTest);
            }
        }
        for (Coord r : roots) {
            if (r.isPlatform) continue;
            if (isExcluded(st.globalExclusions, r.group, r.artifact)) continue;
            String v = r.version.isEmpty() ? st.managedVer.getOrDefault(r.ga(), "") : r.version;
            if (v.isEmpty()) {
                st.pendingVersionless.add(r);
                continue;
            }
            enqueueNode(st, r.group, r.artifact, v, false, r.transitive, r.ext, r.classifier, r.exclusions);
        }
        return st;
    }

    public ResolveResult resolve(List<Coord> roots, String targetPlatform, String scope) {
        return resolve(roots, targetPlatform, scope, Collections.emptySet());
    }

    public ResolveResult resolve(List<Coord> roots, String targetPlatform, String scope, Set<String> globalExclusions) {
        ResolveResult res = new ResolveResult();
        boolean isRuntime = scope.equals("runtime");
        boolean isTest = scope.equals("test");
        boolean isAndroid = targetPlatform.equals("android");

        GraphState st = seedGraph(roots, isAndroid, isRuntime, isTest, globalExclusions, res);
        runGraphBfs(st, isAndroid, isRuntime, isTest, res);
        drainPendingVersionless(st);
        runGraphBfs(st, isAndroid, isRuntime, isTest, res);

        // AGP consistency: Android compileClasspath aligns versions with runtimeClasspath
        // (mirrors AGP's `compileClasspath.shouldResolveConsistentlyWith(runtimeClasspath)`).
        // Fixpoint loop: when runtime alignment bumps a version, re-enqueue it so newly
        // introduced transitive dependencies of the upgraded version are also resolved.
        if (isAndroid && !isRuntime && !isTest) {
            ResolveResult dummy = new ResolveResult();
            GraphState rtState = seedGraph(roots, true, true, false, globalExclusions, null);
            runGraphBfs(rtState, true, true, false, dummy);

            // Also propagate any runtime constraints/managed versions to still-pending versionless roots
            for (var ce : rtState.constraints.entrySet()) recordConstraint(st, ce.getKey(), ce.getValue());
            for (var me : rtState.managedVer.entrySet()) st.managedVer.putIfAbsent(me.getKey(), me.getValue());
            drainPendingVersionless(st);
            if (!st.queue.isEmpty()) runGraphBfs(st, true, false, false, res);

            for (int iter = 0; iter < 3; iter++) {
                boolean anyUpgraded = false;
                for (var e : new ArrayList<>(st.selectedVer.entrySet())) {
                    String ga = e.getKey();
                    String rv = rtState.selectedVer.get(ga);
                    if (rv != null && shouldReplaceVersion(e.getValue(), rv)) {
                        st.selectedVer.put(ga, rv);
                        int col = ga.indexOf(':');
                        if (col > 0) {
                            st.queue.add(new Coord(ga.substring(0, col), ga.substring(col + 1), rv, false,
                                    st.activeExclusions.getOrDefault(ga, Collections.emptySet())));
                        }
                        anyUpgraded = true;
                    }
                }
                if (!anyUpgraded) break;
                runGraphBfs(st, true, false, false, res);
            }
        }

        for (Coord p : st.pendingVersionless) {
            res.warnings.add("No version resolved for " + p.ga());
        }

        // Materialize artifact files (.jar / .aar) in parallel (up to 4 threads) for fast cold downloads
        List<Map.Entry<String, String>> toMaterialize = new ArrayList<>();
        for (var e : st.selectedVer.entrySet()) {
            if (!Boolean.TRUE.equals(st.resolvedModuleFlag.getOrDefault(e.getKey(), Boolean.TRUE))) continue;
            if (e.getKey().indexOf(':') > 0) toMaterialize.add(e);
        }
        int threads = Math.min(4, Math.max(1, toMaterialize.size()));
        ExecutorService dlPool = Executors.newFixedThreadPool(threads);
        List<Future<Path>> futures = new ArrayList<>(toMaterialize.size());
        for (var e : toMaterialize) {
            final String ga = e.getKey();
            final String ver = e.getValue();
            final String cachedFile = st.variantFileName.get(ga);
            final String fExt = st.forcedExt.get(ga);
            final String fCls = st.forcedClassifier.get(ga);
            futures.add(dlPool.submit(() -> {
                int col = ga.indexOf(':');
                String g = ga.substring(0, col);
                String a = ga.substring(col + 1);
                Path art = null;
                if (fCls != null && !fCls.isEmpty()) {
                    String extUse = (fExt != null && !fExt.isEmpty()) ? fExt : "jar";
                    art = locateFile(g, a, ver, a + "-" + ver + "-" + fCls + "." + extUse, res);
                }
                if (art == null && fExt != null && !fExt.isEmpty()) {
                    art = locateFile(g, a, ver, a + "-" + ver + "." + fExt, res);
                    if (art == null && fExt.equals("aar")) {
                        // Some KMP Android variants publish `<artifact>-release.aar` or `<artifact>.aar`
                        ModuleVariant mv = tryParseModuleVariant(g, a, ver, true, isRuntime || isTest, null);
                        if (mv != null && !mv.fileName.isEmpty()) {
                            art = locateFile(g, a, ver, mv.fileName, res);
                        }
                    }
                }
                if (art == null && cachedFile != null && !cachedFile.isEmpty()) {
                    art = locateFile(g, a, ver, cachedFile, res);
                }
                if (art == null) {
                    ModuleVariant mv = tryParseModuleVariant(g, a, ver, isAndroid, isRuntime || isTest, null);
                    if (mv != null && !mv.fileName.isEmpty()) {
                        art = locateFile(g, a, ver, mv.fileName, res);
                    }
                }
                if (art == null) {
                    PomModel pom = loadPom(g, a, ver);
                    String ext = (pom != null && pom.packaging.equals("aar")) ? "aar" : "jar";
                    art = locateFile(g, a, ver, a + "-" + ver + "." + ext, res);
                    if (art == null && ext.equals("jar") && (isAndroid || "aar".equals(fExt))) {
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

    private void collectBomManagedVersions(String group, String artifact, String version, GraphState st, boolean isAndroid, boolean isRuntime) {
        String key = group + ":" + artifact + ":" + version;
        if (!st.visitedBoms.add(key)) return;
        // 1. Check GMM (.module) platform variant dependencyConstraints (e.g. Compose BOM, Kotlin BOM)
        Map<String, Object> modJson = loadModuleJson(group, artifact, version, null);
        if (modJson != null) {
            List<Object> variants = MiniJson.asList(modJson.get("variants"));
            for (Object vo : variants) {
                Map<String, Object> vmap = MiniJson.asMap(vo);
                if (vmap == null) continue;
                Map<String, String> attrs = MiniJson.asStringMap(vmap.get("attributes"));
                String cat = attrs.getOrDefault("org.gradle.category", "");
                if (!cat.equals("platform") && !cat.equals("enforced-platform")) continue;
                String usage = attrs.getOrDefault("org.gradle.usage", "");
                if (!usage.isEmpty() && !usage.equals(isRuntime ? "java-runtime" : "java-api")
                        && !usage.equals(isRuntime ? "kotlin-runtime" : "kotlin-api")) {
                    // Still accept api-elements when runtime-elements is missing, handled below if needed
                    if (!(usage.equals("java-api") || usage.equals("java-runtime"))) continue;
                }
                for (var ce : parseGmmConstraints(vmap).entrySet()) {
                    st.managedVer.putIfAbsent(ce.getKey(), ce.getValue());
                }
                for (Coord dep : parseGmmDeps(vmap)) {
                    if (dep.isPlatform && !dep.version.isEmpty()) {
                        collectBomManagedVersions(dep.group, dep.artifact, dep.version, st, isAndroid, isRuntime);
                    }
                }
            }
        }
        // 2. Maven POM dependencyManagement + BOM imports
        PomModel pom = loadPom(group, artifact, version);
        if (pom == null) return;
        for (var e : pom.managedDeps.entrySet()) {
            st.managedVer.putIfAbsent(e.getKey(), e.getValue());
        }
        for (PomDep imp : pom.bomImports) {
            if (!imp.version.isEmpty() && !imp.version.startsWith("${")) {
                collectBomManagedVersions(imp.group, imp.artifact, imp.version, st, isAndroid, isRuntime);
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

    // --- Spec-Compliant Gradle Module Metadata (GMM 1.1) Attribute Matcher ---

    private static final class ModuleVariant {
        String fileName = "";
        String redirectModule = "";
        List<Coord> deps = new ArrayList<>();
        Map<String, String> constraints = new LinkedHashMap<>();
    }

    private static final Set<String> KNOWN_CONSUMER_ATTRS = Set.of(
        "org.gradle.category",
        "org.gradle.usage",
        "org.gradle.status",
        "org.gradle.libraryelements",
        "org.gradle.dependency.bundling",
        "org.gradle.jvm.version",
        "org.gradle.jvm.environment",
        "org.jetbrains.kotlin.platform.type",
        "com.android.build.api.attributes.BuildTypeAttr",
        "com.android.build.api.attributes.AgpVersionAttr",
        "org.jetbrains.kotlin.gradle.plugin.KotlinPlatformType"
    );

    private Map<String, Object> loadModuleJson(String group, String artifact, String version, ResolveResult stats) {
        String key = group + ":" + artifact + ":" + version;
        Optional<Map<String, Object>> cached = moduleJsonCache.get(key);
        if (cached != null) return cached.orElse(null);
        Path mp = locateFile(group, artifact, version, artifact + "-" + version + ".module", stats);
        if (mp == null) {
            moduleJsonCache.put(key, Optional.empty());
            return null;
        }
        try {
            String raw = Files.readString(mp, StandardCharsets.UTF_8);
            Map<String, Object> parsed = MiniJson.asMap(MiniJson.parse(raw));
            moduleJsonCache.put(key, Optional.ofNullable(parsed));
            return parsed;
        } catch (Exception e) {
            moduleJsonCache.put(key, Optional.empty());
            return null;
        }
    }

    private static boolean hasNonDefaultCapability(Map<String, Object> variant, String compGroup, String compModule) {
        List<Object> caps = MiniJson.asList(variant.get("capabilities"));
        if (caps.isEmpty()) return false;
        for (Object co : caps) {
            Map<String, Object> cm = MiniJson.asMap(co);
            if (cm == null) continue;
            String cg = MiniJson.asString(cm.get("group"));
            String cn = MiniJson.asString(cm.get("name"));
            if (!cg.equals(compGroup) || !cn.equals(compModule)) {
                return true;
            }
        }
        return false;
    }

    private static int parseIntOr(String s, int def) {
        if (s == null || s.isEmpty()) return def;
        try { return Integer.parseInt(s.trim()); } catch (NumberFormatException e) { return def; }
    }

    private static String extractGmmVersion(Map<String, Object> depObj) {
        Map<String, Object> verObj = MiniJson.asMap(depObj.get("version"));
        if (verObj == null) return "";
        String v = MiniJson.asString(verObj.get("strictly"));
        if (v.isEmpty()) v = MiniJson.asString(verObj.get("requires"));
        if (v.isEmpty()) v = MiniJson.asString(verObj.get("prefers"));
        return cleanVersionSpec(v);
    }

    private static List<Coord> parseGmmDeps(Map<String, Object> variant) {
        List<Coord> out = new ArrayList<>();
        for (Object dobj : MiniJson.asList(variant.get("dependencies"))) {
            Map<String, Object> dm = MiniJson.asMap(dobj);
            if (dm == null) continue;
            String dg = MiniJson.asString(dm.get("group"));
            String da = MiniJson.asString(dm.get("module"));
            if (dg.isEmpty() || da.isEmpty()) continue;
            String dv = extractGmmVersion(dm);
            Map<String, String> dAttrs = MiniJson.asStringMap(dm.get("attributes"));
            String dCat = dAttrs.getOrDefault("org.gradle.category", "");
            boolean isPlat = dCat.equals("platform") || dCat.equals("enforced-platform");
            Set<String> excs = new HashSet<>();
            for (Object eo : MiniJson.asList(dm.get("excludes"))) {
                Map<String, Object> em = MiniJson.asMap(eo);
                if (em == null) continue;
                String eg = MiniJson.asString(em.get("group"));
                String emod = MiniJson.asString(em.get("module"));
                if (!eg.isEmpty() && !emod.isEmpty()) excs.add(eg + ":" + emod);
            }
            out.add(new Coord(dg, da, dv, isPlat, excs));
        }
        return out;
    }

    private static Map<String, String> parseGmmConstraints(Map<String, Object> variant) {
        Map<String, String> out = new LinkedHashMap<>();
        for (Object cobj : MiniJson.asList(variant.get("dependencyConstraints"))) {
            Map<String, Object> cm = MiniJson.asMap(cobj);
            if (cm == null) continue;
            String cg = MiniJson.asString(cm.get("group"));
            String ca = MiniJson.asString(cm.get("module"));
            String cv = extractGmmVersion(cm);
            if (!cg.isEmpty() && !ca.isEmpty() && !cv.isEmpty()) {
                String ga = cg + ":" + ca;
                if (shouldReplaceVersion(out.get(ga), cv)) {
                    out.put(ga, cv);
                }
            }
        }
        return out;
    }

    private static final class CandidateVariant {
        final Map<String, Object> obj;
        final Map<String, String> attrs;
        final String name;
        final int usageRank;
        final int platformRank;
        final int buildTypeRank;
        final int elementsRank;
        final int bundlingRank;
        final int jvmVersion;
        final int extraAttrCount;
        final int payloadRank;

        CandidateVariant(Map<String, Object> obj, Map<String, String> attrs, String name,
                         int usageRank, int platformRank, int buildTypeRank, int elementsRank,
                         int bundlingRank, int jvmVersion, int extraAttrCount, int payloadRank) {
            this.obj = obj;
            this.attrs = attrs;
            this.name = name;
            this.usageRank = usageRank;
            this.platformRank = platformRank;
            this.buildTypeRank = buildTypeRank;
            this.elementsRank = elementsRank;
            this.bundlingRank = bundlingRank;
            this.jvmVersion = jvmVersion;
            this.extraAttrCount = extraAttrCount;
            this.payloadRank = payloadRank;
        }
    }

    private ModuleVariant tryParseModuleVariant(String group, String artifact, String version, boolean isAndroid, boolean isRuntime, ResolveResult stats) {
        Map<String, Object> root = loadModuleJson(group, artifact, version, stats);
        if (root == null) return null;

        List<Object> variants = MiniJson.asList(root.get("variants"));
        if (variants.isEmpty()) return null;

        Map<String, Object> comp = MiniJson.asMap(root.get("component"));
        String compGroup = comp != null ? MiniJson.asString(comp.get("group")) : group;
        String compModule = comp != null ? MiniJson.asString(comp.get("module")) : artifact;
        if (compGroup.isEmpty()) compGroup = group;
        if (compModule.isEmpty()) compModule = artifact;

        int maxJvm = Math.max(21, Runtime.version().feature());
        List<CandidateVariant> compatible = new ArrayList<>();

        for (Object vo : variants) {
            Map<String, Object> vObj = MiniJson.asMap(vo);
            if (vObj == null) continue;

            String name = MiniJson.asString(vObj.get("name"));
            Map<String, String> attrs = MiniJson.asStringMap(vObj.get("attributes"));

            // Step 1: Gradle Compatibility Filtering (purely attribute & capability driven)
            if (hasNonDefaultCapability(vObj, compGroup, compModule)) continue;
            if (attrs.containsKey("org.gradle.docstype")) continue;

            String category = attrs.getOrDefault("org.gradle.category", "");
            if (!category.isEmpty() && !category.equals("library")) continue;

            String usage = attrs.getOrDefault("org.gradle.usage", "");
            if (!usage.isEmpty() && !usage.equals("java-api") && !usage.equals("java-runtime")
                    && !usage.equals("kotlin-api") && !usage.equals("kotlin-runtime")) {
                continue;
            }

            String platType = attrs.getOrDefault("org.jetbrains.kotlin.platform.type", "");
            String targetEnv = attrs.getOrDefault("org.gradle.jvm.environment", "");
            if (isAndroid) {
                if (!platType.isEmpty() && !platType.equals("androidJvm") && !platType.equals("jvm")) continue;
                if (!targetEnv.isEmpty() && !targetEnv.equals("android") && !targetEnv.equals("standard-jvm")) continue;
            } else {
                if (!platType.isEmpty() && !platType.equals("jvm")) continue;
                if (!targetEnv.isEmpty() && !targetEnv.equals("standard-jvm")) continue;
            }

            String jvmVerStr = attrs.getOrDefault("org.gradle.jvm.version", "");
            int jvmVer = parseIntOr(jvmVerStr, 0);
            if (jvmVer > maxJvm) continue;

            // Legacy attribute-less fallback guard only when variant has zero attributes
            if (attrs.isEmpty()) {
                String nl = name.toLowerCase();
                if (nl.contains("source") || nl.contains("javadoc") || nl.contains("metadata")) continue;
            }

            // Step 2: Precedence-ordered Disambiguation ranks (higher is better)
            int usageRank;
            if (!isRuntime) {
                if (usage.equals("java-api") || usage.equals("kotlin-api")) usageRank = 3;
                else if (usage.equals("java-runtime") || usage.equals("kotlin-runtime")) usageRank = 1;
                else usageRank = 2;
            } else {
                if (usage.equals("java-runtime") || usage.equals("kotlin-runtime")) usageRank = 3;
                else if (usage.equals("java-api") || usage.equals("kotlin-api")) usageRank = 1;
                else usageRank = 2;
            }

            int platformRank;
            if (isAndroid) {
                if (platType.equals("androidJvm") || targetEnv.equals("android")) platformRank = 3;
                else if (platType.equals("jvm") || targetEnv.equals("standard-jvm")) platformRank = 2;
                else platformRank = 1;
            } else {
                if (platType.equals("jvm") || targetEnv.equals("standard-jvm")) platformRank = 3;
                else platformRank = 1;
            }

            String buildType = attrs.getOrDefault("com.android.build.api.attributes.BuildTypeAttr", "");
            int buildTypeRank = 0;
            if (isAndroid) {
                if (buildType.equals("debug")) buildTypeRank = 3;
                else if (buildType.equals("release")) buildTypeRank = 2;
                else if (buildType.isEmpty()) buildTypeRank = 1;
                else buildTypeRank = 0;
            }

            String libElem = attrs.getOrDefault("org.gradle.libraryelements", "");
            int elementsRank;
            if (isAndroid) {
                elementsRank = libElem.equals("aar") ? 3 : (libElem.equals("jar") || libElem.equals("classes") ? 2 : (libElem.isEmpty() ? 1 : 0));
            } else {
                elementsRank = (libElem.equals("jar") || libElem.equals("classes")) ? 3 : (libElem.isEmpty() ? 2 : (libElem.equals("aar") ? 1 : 0));
            }

            String bundling = attrs.getOrDefault("org.gradle.dependency.bundling", "");
            int bundlingRank = bundling.equals("external") ? 2 : (bundling.isEmpty() ? 1 : 0);

            // Step 3: Extra unrequested attributes count (lower is better per Gradle spec)
            int extraAttrs = 0;
            for (String k : attrs.keySet()) {
                if (!KNOWN_CONSUMER_ATTRS.contains(k)) extraAttrs++;
            }

            boolean hasPayload = vObj.containsKey("available-at")
                    || !MiniJson.asList(vObj.get("files")).isEmpty()
                    || !MiniJson.asList(vObj.get("dependencies")).isEmpty()
                    || !MiniJson.asList(vObj.get("dependencyConstraints")).isEmpty();
            int payloadRank = hasPayload ? 1 : 0;

            compatible.add(new CandidateVariant(
                    vObj, attrs, name, usageRank, platformRank, buildTypeRank,
                    elementsRank, bundlingRank, jvmVer, extraAttrs, payloadRank));
        }

        if (compatible.isEmpty()) return null;

        compatible.sort((a, b) -> {
            int c;
            if ((c = Integer.compare(b.platformRank, a.platformRank)) != 0) return c;
            if ((c = Integer.compare(b.usageRank, a.usageRank)) != 0) return c;
            if ((c = Integer.compare(b.buildTypeRank, a.buildTypeRank)) != 0) return c;
            if ((c = Integer.compare(a.extraAttrCount, b.extraAttrCount)) != 0) return c; // fewer extra attrs wins
            if ((c = Integer.compare(b.bundlingRank, a.bundlingRank)) != 0) return c;
            if ((c = Integer.compare(b.elementsRank, a.elementsRank)) != 0) return c;
            if ((c = Integer.compare(b.jvmVersion, a.jvmVersion)) != 0) return c;
            if ((c = Integer.compare(b.payloadRank, a.payloadRank)) != 0) return c;
            return a.name.compareTo(b.name);
        });

        Map<String, Object> bestVar = compatible.get(0).obj;
        ModuleVariant out = new ModuleVariant();
        out.constraints.putAll(parseGmmConstraints(bestVar));

        // 1. available-at redirect (common in KMP umbrella modules)
        Map<String, Object> avail = MiniJson.asMap(bestVar.get("available-at"));
        if (avail != null) {
            String rg = MiniJson.asString(avail.get("group"));
            String ra = MiniJson.asString(avail.get("module"));
            String rv = MiniJson.asString(avail.get("version"));
            if (!rg.isEmpty() && !ra.isEmpty()) {
                out.redirectModule = rg + ":" + ra + ":" + rv;
                return out;
            }
        }

        // 2. Pick primary jar/aar file name
        for (Object fo : MiniJson.asList(bestVar.get("files"))) {
            Map<String, Object> fm = MiniJson.asMap(fo);
            if (fm == null) continue;
            String fn = MiniJson.asString(fm.get("name"));
            if ((fn.endsWith(".jar") || fn.endsWith(".aar"))
                    && !fn.endsWith("-sources.jar") && !fn.endsWith("-javadoc.jar")) {
                out.fileName = fn;
                break;
            }
        }

        // 3. Dependencies inside the chosen variant
        out.deps.addAll(parseGmmDeps(bestVar));
        return out;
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

    // --- Zero-Dependency RFC 8259 JSON Parser for Gradle Module Metadata (.module) ---

    static final class MiniJson {
        private final String src;
        private int pos = 0;

        private MiniJson(String src) { this.src = src; }

        static Object parse(String json) {
            if (json == null || json.isEmpty()) return null;
            MiniJson p = new MiniJson(json);
            return p.readValue();
        }

        @SuppressWarnings("unchecked")
        static Map<String, Object> asMap(Object o) {
            return (o instanceof Map) ? (Map<String, Object>) o : null;
        }

        @SuppressWarnings("unchecked")
        static List<Object> asList(Object o) {
            return (o instanceof List) ? (List<Object>) o : Collections.emptyList();
        }

        static String asString(Object o) {
            if (o == null) return "";
            if (o instanceof String s) return s;
            if (o instanceof Number || o instanceof Boolean) return o.toString();
            return "";
        }

        static Map<String, String> asStringMap(Object o) {
            Map<String, Object> m = asMap(o);
            if (m == null || m.isEmpty()) return Collections.emptyMap();
            Map<String, String> out = new LinkedHashMap<>();
            for (var e : m.entrySet()) {
                String v = asString(e.getValue());
                if (!v.isEmpty()) out.put(e.getKey(), v);
            }
            return out;
        }

        private void skipWs() {
            while (pos < src.length()) {
                char c = src.charAt(pos);
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n') pos++;
                else break;
            }
        }

        private Object readValue() {
            skipWs();
            if (pos >= src.length()) return null;
            char c = src.charAt(pos);
            if (c == '{') return readObject();
            if (c == '[') return readArray();
            if (c == '"') return readString();
            if (c == 't' && src.startsWith("true", pos)) { pos += 4; return Boolean.TRUE; }
            if (c == 'f' && src.startsWith("false", pos)) { pos += 5; return Boolean.FALSE; }
            if (c == 'n' && src.startsWith("null", pos)) { pos += 4; return null; }
            return readNumber();
        }

        private Map<String, Object> readObject() {
            Map<String, Object> map = new LinkedHashMap<>();
            pos++; // '{'
            skipWs();
            if (pos < src.length() && src.charAt(pos) == '}') { pos++; return map; }
            while (pos < src.length()) {
                skipWs();
                if (pos >= src.length() || src.charAt(pos) != '"') break;
                String key = readString();
                skipWs();
                if (pos >= src.length() || src.charAt(pos) != ':') break;
                pos++; // ':'
                Object val = readValue();
                map.put(key, val);
                skipWs();
                if (pos < src.length() && src.charAt(pos) == ',') { pos++; continue; }
                if (pos < src.length() && src.charAt(pos) == '}') { pos++; break; }
                break;
            }
            return map;
        }

        private List<Object> readArray() {
            List<Object> list = new ArrayList<>();
            pos++; // '['
            skipWs();
            if (pos < src.length() && src.charAt(pos) == ']') { pos++; return list; }
            while (pos < src.length()) {
                list.add(readValue());
                skipWs();
                if (pos < src.length() && src.charAt(pos) == ',') { pos++; continue; }
                if (pos < src.length() && src.charAt(pos) == ']') { pos++; break; }
                break;
            }
            return list;
        }

        private String readString() {
            pos++; // '"'
            StringBuilder sb = new StringBuilder();
            while (pos < src.length()) {
                char c = src.charAt(pos++);
                if (c == '"') return sb.toString();
                if (c == '\\' && pos < src.length()) {
                    char e = src.charAt(pos++);
                    switch (e) {
                        case '"', '\\', '/' -> sb.append(e);
                        case 'b' -> sb.append('\b');
                        case 'f' -> sb.append('\f');
                        case 'n' -> sb.append('\n');
                        case 'r' -> sb.append('\r');
                        case 't' -> sb.append('\t');
                        case 'u' -> {
                            if (pos + 4 <= src.length()) {
                                try {
                                    sb.append((char) Integer.parseInt(src.substring(pos, pos + 4), 16));
                                    pos += 4;
                                } catch (NumberFormatException ex) {
                                    sb.append("\\u");
                                }
                            }
                        }
                        default -> sb.append(e);
                    }
                } else {
                    sb.append(c);
                }
            }
            return sb.toString();
        }

        private Object readNumber() {
            int start = pos;
            if (pos < src.length() && src.charAt(pos) == '-') pos++;
            boolean isFloat = false;
            while (pos < src.length()) {
                char c = src.charAt(pos);
                if (c >= '0' && c <= '9') { pos++; }
                else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') { isFloat = true; pos++; }
                else break;
            }
            String numStr = src.substring(start, pos);
            if (numStr.isEmpty()) { pos++; return null; }
            try {
                return isFloat ? Double.parseDouble(numStr) : Long.parseLong(numStr);
            } catch (NumberFormatException e) {
                return numStr;
            }
        }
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
