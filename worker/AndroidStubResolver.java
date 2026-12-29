import org.jetbrains.org.objectweb.asm.AnnotationVisitor;
import org.jetbrains.org.objectweb.asm.ClassReader;
import org.jetbrains.org.objectweb.asm.ClassVisitor;
import org.jetbrains.org.objectweb.asm.ClassWriter;
import org.jetbrains.org.objectweb.asm.FieldVisitor;
import org.jetbrains.org.objectweb.asm.Handle;
import org.jetbrains.org.objectweb.asm.Label;
import org.jetbrains.org.objectweb.asm.MethodVisitor;
import org.jetbrains.org.objectweb.asm.Opcodes;
import org.jetbrains.org.objectweb.asm.Type;

import java.io.BufferedOutputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.Deque;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.zip.Deflater;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/**
 * Generic, self-resolving Android SDK stub extractor and shim grafter for JVM/Desktop builds.
 *
 * Scans compiled app classes, hand-written shim classes, and transitively reached runtime
 * library classes (up to configurable depth), computes the closed set of required `android/*`
 * classes from `android.jar`, neutralizes their `RuntimeException("Stub!")` bodies into safe
 * JVM bytecode (real working enums, safe `<init>` super-chaining, fluent `return this`, empty
 * `new T[0]` arrays, optional stub call logging), and grafts missing non-private methods and
 * fields from `android.jar` onto hand-written shim classes without overwriting existing shims.
 */
final class AndroidStubResolver {

    private static final int ASM_API = Opcodes.ASM9;

    static final class Result {
        int extractedClasses;
        int graftedClasses;
        int graftedMethods;
        int graftedFields;
        int copiedShimEntries;
    }

    private static final class ClassMeta {
        final String name;
        final String superName;
        final int access;
        final List<String> interfaces = new ArrayList<>();
        final Map<String, FieldMeta> fields = new LinkedHashMap<>(); // key: name + ":" + desc
        final Map<String, MethodMeta> methods = new LinkedHashMap<>(); // key: name + desc
        final List<String> constructors = new ArrayList<>(); // descriptors of non-private <init>

        ClassMeta(String name, String superName, int access) {
            this.name = name;
            this.superName = superName;
            this.access = access;
        }
    }

    private static final class FieldMeta {
        final int access;
        final String name;
        final String desc;
        final String signature;
        final Object value;

        FieldMeta(int access, String name, String desc, String signature, Object value) {
            this.access = access;
            this.name = name;
            this.desc = desc;
            this.signature = signature;
            this.value = value;
        }
    }

    private static final class MethodMeta {
        final int access;
        final String name;
        final String desc;
        final String signature;
        final String[] exceptions;

        MethodMeta(int access, String name, String desc, String signature, String[] exceptions) {
            this.access = access;
            this.name = name;
            this.desc = desc;
            this.signature = signature;
            this.exceptions = exceptions;
        }
    }

    private static final class LibEntry {
        final ZipFile zip;
        final ZipEntry entry;

        LibEntry(ZipFile zip, ZipEntry entry) {
            this.zip = zip;
            this.entry = entry;
        }
    }

    static Result resolve(
        Path androidJar,
        Path outJar,
        List<Path> appClassDirs,
        List<Path> shimClassDirs,
        List<Path> libJars,
        List<String> prefixes,
        int maxDepth,
        boolean logStubCalls
    ) throws IOException {
        if (androidJar == null || !Files.isRegularFile(androidJar)) {
            throw new IOException("android.jar not found: " + androidJar);
        }
        if (prefixes == null || prefixes.isEmpty()) {
            prefixes = Collections.singletonList("android/");
        }
        final List<String> normPrefixes = new ArrayList<>();
        for (String p : prefixes) {
            String n = p.replace('.', '/');
            if (!n.endsWith("/")) n = n + "/";
            normPrefixes.add(n);
        }
        final int depthLimit = Math.max(0, maxDepth);

        // 1. Load all shim classes & resources (hand-written shims take precedence over android.jar)
        Map<String, byte[]> shimClasses = new LinkedHashMap<>();
        Map<String, byte[]> shimResources = new LinkedHashMap<>();
        Map<String, ClassMeta> shimMeta = new HashMap<>();

        for (Path dir : shimClassDirs) {
            if (!Files.isDirectory(dir)) continue;
            try (var stream = Files.walk(dir)) {
                List<Path> files = new ArrayList<>();
                stream.filter(Files::isRegularFile).forEach(files::add);
                files.sort(Comparator.comparing(Path::toString));
                for (Path f : files) {
                    String rel = dir.relativize(f).toString().replace('\\', '/');
                    byte[] bytes = Files.readAllBytes(f);
                    if (rel.endsWith(".class")) {
                        String internal = rel.substring(0, rel.length() - 6);
                        if (!shimClasses.containsKey(internal)) {
                            shimClasses.put(internal, bytes);
                            shimMeta.put(internal, parseMeta(bytes));
                        }
                    } else {
                        shimResources.putIfAbsent(rel, bytes);
                    }
                }
            }
        }

        // 2. Open android.jar and index all classes matching normPrefixes
        List<ZipFile> openLibZips = new ArrayList<>();
        try (ZipFile androidZip = new ZipFile(androidJar.toFile())) {
            Map<String, ZipEntry> androidEntries = new HashMap<>();
            Enumeration<? extends ZipEntry> aEn = androidZip.entries();
            while (aEn.hasMoreElements()) {
                ZipEntry e = aEn.nextElement();
                String name = e.getName();
                if (!e.isDirectory() && name.endsWith(".class")) {
                    String internal = name.substring(0, name.length() - 6);
                    if (matchesPrefix(internal, normPrefixes)) {
                        androidEntries.put(internal, e);
                    }
                }
            }

            // 3. Index runtime library JARs lazily (no full decompression of unused classes)
            Map<String, LibEntry> libIndex = new HashMap<>();
            Path outJarNorm = outJar.toAbsolutePath().normalize();
            Path androidJarNorm = androidJar.toAbsolutePath().normalize();
            for (Path jarPath : libJars) {
                if (!Files.isRegularFile(jarPath)) continue;
                Path norm = jarPath.toAbsolutePath().normalize();
                if (norm.equals(outJarNorm) || norm.equals(androidJarNorm)) continue;
                try {
                    ZipFile zf = new ZipFile(jarPath.toFile());
                    openLibZips.add(zf);
                    Enumeration<? extends ZipEntry> en = zf.entries();
                    while (en.hasMoreElements()) {
                        ZipEntry e = en.nextElement();
                        String name = e.getName();
                        if (!e.isDirectory() && name.endsWith(".class")) {
                            String internal = name.substring(0, name.length() - 6);
                            libIndex.putIfAbsent(internal, new LibEntry(zf, e));
                        }
                    }
                } catch (IOException ignored) {
                    // Skip unreadable/non-zip entries
                }
            }

            // 4. Scan appClassDirs + shimClasses for direct android/* and library class references
            Set<String> neededAndroid = new LinkedHashSet<>();
            Set<String> visitedLib = new HashSet<>();
            Deque<String> currFrontier = new ArrayDeque<>();

            // Seed with all android/* shim classes so their superclasses/signatures are closed too
            for (String shimCls : shimClasses.keySet()) {
                if (matchesPrefix(shimCls, normPrefixes)) {
                    neededAndroid.add(shimCls);
                }
            }

            // Scan app classes
            for (Path dir : appClassDirs) {
                if (!Files.isDirectory(dir)) continue;
                try (var stream = Files.walk(dir)) {
                    stream.filter(p -> Files.isRegularFile(p) && p.toString().endsWith(".class"))
                        .forEach(p -> {
                            try {
                                scanBytecodeRefs(Files.readAllBytes(p), normPrefixes, androidEntries, libIndex, neededAndroid, visitedLib, currFrontier);
                            } catch (Throwable ignored) {}
                        });
                }
            }
            // Scan shim classes
            for (byte[] bytes : shimClasses.values()) {
                try {
                    scanBytecodeRefs(bytes, normPrefixes, androidEntries, libIndex, neededAndroid, visitedLib, currFrontier);
                } catch (Throwable ignored) {}
            }

            // 5. BFS through reached library wrapper classes up to maxDepth
            Deque<String> frontier = currFrontier;
            for (int d = 0; d < depthLimit && !frontier.isEmpty(); d++) {
                Deque<String> nextFrontier = new ArrayDeque<>();
                while (!frontier.isEmpty()) {
                    String libCls = frontier.poll();
                    LibEntry le = libIndex.get(libCls);
                    if (le == null) continue;
                    try {
                        byte[] bytes = readZipEntry(le.zip, le.entry);
                        scanBytecodeRefs(bytes, normPrefixes, androidEntries, libIndex, neededAndroid, visitedLib, nextFrontier);
                    } catch (Throwable ignored) {}
                }
                frontier = nextFrontier;
            }

            // 6. Compute transitive closure inside android.jar (superclasses, interfaces, field/method/exception types, outer classes)
            Map<String, ClassMeta> androidMetaCache = new HashMap<>();
            Map<String, byte[]> androidBytesCache = new HashMap<>();
            Set<String> closedAndroid = new LinkedHashSet<>();
            Deque<String> closureQueue = new ArrayDeque<>(neededAndroid);

            while (!closureQueue.isEmpty()) {
                String cls = closureQueue.poll();
                if (!closedAndroid.add(cls)) continue;
                ZipEntry ze = androidEntries.get(cls);
                if (ze == null) continue;
                byte[] bytes = androidBytesCache.computeIfAbsent(cls, k -> {
                    try {
                        return readZipEntry(androidZip, ze);
                    } catch (IOException ex) {
                        return null;
                    }
                });
                if (bytes == null) continue;
                ClassMeta meta = androidMetaCache.computeIfAbsent(cls, k -> parseMeta(bytes));
                enqueueAndroidType(meta.superName, normPrefixes, androidEntries, closedAndroid, closureQueue);
                for (String iface : meta.interfaces) {
                    enqueueAndroidType(iface, normPrefixes, androidEntries, closedAndroid, closureQueue);
                }
                // Enqueue enclosing outer class if nested (Foo$Bar -> Foo)
                int dollar = cls.lastIndexOf('$');
                if (dollar > 0) {
                    enqueueAndroidType(cls.substring(0, dollar), normPrefixes, androidEntries, closedAndroid, closureQueue);
                }
                for (FieldMeta fm : meta.fields.values()) {
                    enqueueAndroidDescriptor(fm.desc, normPrefixes, androidEntries, closedAndroid, closureQueue);
                }
                for (MethodMeta mm : meta.methods.values()) {
                    enqueueAndroidMethodDescriptor(mm.desc, normPrefixes, androidEntries, closedAndroid, closureQueue);
                    if (mm.exceptions != null) {
                        for (String ex : mm.exceptions) {
                            enqueueAndroidType(ex, normPrefixes, androidEntries, closedAndroid, closureQueue);
                        }
                    }
                }
            }

            // Helper to find a valid superclass constructor descriptor
            final SuperCtorLookup superCtorLookup = (superName) -> {
                if (superName == null || superName.equals("java/lang/Object")) {
                    return "()V";
                }
                // 1. Check hand-written shims first (they are the actual runtime superclass!)
                ClassMeta sm = shimMeta.get(superName);
                if (sm != null && !sm.constructors.isEmpty()) {
                    return pickSimplestCtor(sm.constructors);
                }
                // 2. Check android.jar
                ClassMeta am = androidMetaCache.get(superName);
                if (am == null && androidEntries.containsKey(superName)) {
                    try {
                        byte[] b = readZipEntry(androidZip, androidEntries.get(superName));
                        am = parseMeta(b);
                        androidMetaCache.put(superName, am);
                    } catch (IOException ignored) {}
                }
                if (am != null && !am.constructors.isEmpty()) {
                    return pickSimplestCtor(am.constructors);
                }
                // 3. Check JDK / bootstrap classpath via reflection
                try {
                    Class<?> jdkCls = Class.forName(superName.replace('/', '.'), false, AndroidStubResolver.class.getClassLoader());
                    List<String> ctors = new ArrayList<>();
                    for (var c : jdkCls.getDeclaredConstructors()) {
                        if ((c.getModifiers() & java.lang.reflect.Modifier.PRIVATE) == 0) {
                            ctors.add(Type.getConstructorDescriptor(c));
                        }
                    }
                    if (!ctors.isEmpty()) return pickSimplestCtor(ctors);
                } catch (Throwable ignored) {}
                return "()V";
            };

            // 7. Write output JAR atomically
            Result res = new Result();
            Files.createDirectories(outJar.toAbsolutePath().getParent());
            Path tmpJar = outJar.resolveSibling(outJar.getFileName().toString() + ".tmp");
            Set<String> writtenEntries = new HashSet<>();

            try {
                try (ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(tmpJar), 1 << 20))) {
                    zos.setLevel(Deflater.BEST_SPEED);

                    // 7a. Copy non-class resources from shimClassDirs
                    for (var e : shimResources.entrySet()) {
                        if (!writtenEntries.add(e.getKey())) continue;
                        zos.putNextEntry(new ZipEntry(e.getKey()));
                        zos.write(e.getValue());
                        zos.closeEntry();
                        res.copiedShimEntries++;
                    }

                    // 7b. Write shim classes (grafting missing members from android.jar onto matching android/* shims)
                    for (var e : shimClasses.entrySet()) {
                        String cls = e.getKey();
                        byte[] origBytes = e.getValue();
                        String entryName = cls + ".class";
                        if (!writtenEntries.add(entryName)) continue;

                        byte[] finalBytes = origBytes;
                        if (matchesPrefix(cls, normPrefixes) && androidEntries.containsKey(cls)) {
                            ClassMeta aMeta = androidMetaCache.get(cls);
                            if (aMeta == null) {
                                byte[] ab = readZipEntry(androidZip, androidEntries.get(cls));
                                aMeta = parseMeta(ab);
                                androidMetaCache.put(cls, aMeta);
                            }
                            ClassMeta sMeta = shimMeta.get(cls);
                            GraftOutcome go = graftMissingMembers(origBytes, sMeta, aMeta, shimMeta, superCtorLookup, logStubCalls);
                            if (go.methodsAdded > 0 || go.fieldsAdded > 0) {
                                finalBytes = go.bytes;
                                res.graftedClasses++;
                                res.graftedMethods += go.methodsAdded;
                                res.graftedFields += go.fieldsAdded;
                            }
                        }

                        zos.putNextEntry(new ZipEntry(entryName));
                        zos.write(finalBytes);
                        zos.closeEntry();
                        res.copiedShimEntries++;
                    }

                    // 7c. Write neutralized android.jar classes not already covered by shimClasses
                    List<String> sortedClosed = new ArrayList<>(closedAndroid);
                    Collections.sort(sortedClosed);
                    for (String cls : sortedClosed) {
                        if (shimClasses.containsKey(cls)) continue;
                        byte[] origBytes = androidBytesCache.get(cls);
                        if (origBytes == null) continue;
                        String entryName = cls + ".class";
                        if (!writtenEntries.add(entryName)) continue;

                        ClassMeta meta = androidMetaCache.get(cls);
                        byte[] neutralized = neutralizeAndroidClass(origBytes, meta, superCtorLookup, logStubCalls);
                        zos.putNextEntry(new ZipEntry(entryName));
                        zos.write(neutralized);
                        zos.closeEntry();
                        res.extractedClasses++;
                    }
                }
                Files.move(tmpJar, outJar, StandardCopyOption.REPLACE_EXISTING);
            } catch (Throwable ex) {
                Files.deleteIfExists(tmpJar);
                throw ex;
            }
            return res;
        } finally {
            for (ZipFile zf : openLibZips) {
                try { zf.close(); } catch (IOException ignored) {}
            }
        }
    }

    /**
     * Compile-time companion to [resolve]:
     * 1. Grafts missing non-private methods/fields from [androidJar] onto matching
     *    `android/*` classes in [shimDir], writing the full class set to [outDir].
     * 2. If [androidOnlyJar] is provided and does not yet exist, extracts ONLY
     *    classes matching [prefixes] (default `android/`) from [androidJar] into
     *    [androidOnlyJar] so `kotlinc` can compile against new Android SDK classes
     *    without exposing `java/*`, `javax/*`, or `org/*` from `android.jar`.
     */
    static Result graftCompileShims(
        Path androidJar,
        Path shimDir,
        Path outDir,
        Path androidOnlyJar,
        List<String> prefixes
    ) throws IOException {
        if (androidJar == null || !Files.isRegularFile(androidJar)) {
            throw new IOException("android.jar not found: " + androidJar);
        }
        if (prefixes == null || prefixes.isEmpty()) {
            prefixes = Collections.singletonList("android/");
        }
        final List<String> normPrefixes = new ArrayList<>();
        for (String p : prefixes) {
            String n = p.replace('.', '/');
            if (!n.endsWith("/")) n = n + "/";
            normPrefixes.add(n);
        }

        Result res = new Result();
        Map<String, byte[]> shimClasses = new LinkedHashMap<>();
        Map<String, ClassMeta> shimMeta = new HashMap<>();
        if (shimDir != null && Files.isDirectory(shimDir)) {
            try (var stream = Files.walk(shimDir)) {
                stream.filter(Files::isRegularFile).forEach(f -> {
                    String rel = shimDir.relativize(f).toString().replace('\\', '/');
                    if (rel.endsWith(".class")) {
                        try {
                            String internal = rel.substring(0, rel.length() - 6);
                            byte[] b = Files.readAllBytes(f);
                            shimClasses.put(internal, b);
                            ClassMeta cm = parseMeta(b);
                            if (cm != null) shimMeta.put(internal, cm);
                        } catch (IOException ignored) {}
                    }
                });
            }
        }

        try (ZipFile androidZip = new ZipFile(androidJar.toFile())) {
            Map<String, ZipEntry> androidEntries = new HashMap<>();
            Enumeration<? extends ZipEntry> en = androidZip.entries();
            while (en.hasMoreElements()) {
                ZipEntry ze = en.nextElement();
                String name = ze.getName();
                if (!ze.isDirectory() && name.endsWith(".class")) {
                    androidEntries.put(name.substring(0, name.length() - 6), ze);
                }
            }

            // 1. Build cached android-only API jar (only matching prefixes, never java/*)
            if (androidOnlyJar != null && !Files.isRegularFile(androidOnlyJar)) {
                Files.createDirectories(androidOnlyJar.toAbsolutePath().getParent());
                Path tmpApi = androidOnlyJar.resolveSibling(androidOnlyJar.getFileName().toString() + ".tmp");
                try {
                    try (ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(tmpApi), 1 << 20))) {
                        zos.setLevel(Deflater.BEST_SPEED);
                        for (var e : androidEntries.entrySet()) {
                            if (!matchesPrefix(e.getKey(), normPrefixes)) continue;
                            byte[] bytes = readZipEntry(androidZip, e.getValue());
                            zos.putNextEntry(new ZipEntry(e.getKey() + ".class"));
                            zos.write(bytes);
                            zos.closeEntry();
                            res.extractedClasses++;
                        }
                    }
                    Files.move(tmpApi, androidOnlyJar, StandardCopyOption.REPLACE_EXISTING);
                } catch (Throwable ex) {
                    Files.deleteIfExists(tmpApi);
                    throw ex;
                }
            }

            // 2. Graft missing Android SDK members onto hand-written shim classes -> outDir
            if (outDir != null) {
                Map<String, ClassMeta> androidMetaCache = new HashMap<>();
                SuperCtorLookup superCtorLookup = superName -> {
                    if (superName == null || "java/lang/Object".equals(superName)) return "()V";
                    ClassMeta sm = shimMeta.get(superName);
                    if (sm != null && !sm.constructors.isEmpty()) return pickSimplestCtor(sm.constructors);
                    ClassMeta am = androidMetaCache.get(superName);
                    if (am == null && androidEntries.containsKey(superName)) {
                        try {
                            am = parseMeta(readZipEntry(androidZip, androidEntries.get(superName)));
                            if (am != null) androidMetaCache.put(superName, am);
                        } catch (IOException ignored) {}
                    }
                    if (am != null && !am.constructors.isEmpty()) return pickSimplestCtor(am.constructors);
                    return "()V";
                };

                Files.createDirectories(outDir);
                Set<String> validRelPaths = new HashSet<>();
                for (var e : shimClasses.entrySet()) {
                    String cls = e.getKey();
                    byte[] origBytes = e.getValue();
                    byte[] finalBytes = origBytes;
                    if (matchesPrefix(cls, normPrefixes) && androidEntries.containsKey(cls)) {
                        ClassMeta aMeta = androidMetaCache.get(cls);
                        if (aMeta == null) {
                            aMeta = parseMeta(readZipEntry(androidZip, androidEntries.get(cls)));
                            if (aMeta != null) androidMetaCache.put(cls, aMeta);
                        }
                        ClassMeta sMeta = shimMeta.get(cls);
                        if (aMeta != null && sMeta != null) {
                            GraftOutcome go = graftMissingMembers(origBytes, sMeta, aMeta, shimMeta, superCtorLookup, false);
                            if (go.methodsAdded > 0 || go.fieldsAdded > 0) {
                                finalBytes = go.bytes;
                                res.graftedClasses++;
                                res.graftedMethods += go.methodsAdded;
                                res.graftedFields += go.fieldsAdded;
                            }
                        }
                    }
                    String rel = cls + ".class";
                    validRelPaths.add(rel);
                    Path dst = outDir.resolve(rel);
                    Files.createDirectories(dst.getParent());
                    Files.write(dst, finalBytes);
                    res.copiedShimEntries++;
                }
                // Prune any stale .class files in outDir
                try (var stream = Files.walk(outDir)) {
                    stream.filter(Files::isRegularFile).forEach(f -> {
                        String rel = outDir.relativize(f).toString().replace('\\', '/');
                        if (rel.endsWith(".class") && !validRelPaths.contains(rel)) {
                            try { Files.deleteIfExists(f); } catch (IOException ignored) {}
                        }
                    });
                }
            }
        }
        return res;
    }

    @FunctionalInterface
    private interface SuperCtorLookup {
        String findCtorDesc(String superInternalName);
    }

    private static final class GraftOutcome {
        final byte[] bytes;
        final int methodsAdded;
        final int fieldsAdded;

        GraftOutcome(byte[] bytes, int methodsAdded, int fieldsAdded) {
            this.bytes = bytes;
            this.methodsAdded = methodsAdded;
            this.fieldsAdded = fieldsAdded;
        }
    }

    private static boolean matchesPrefix(String internalName, List<String> prefixes) {
        if (internalName == null) return false;
        for (String p : prefixes) {
            if (internalName.startsWith(p)) return true;
        }
        return false;
    }

    private static byte[] readZipEntry(ZipFile zf, ZipEntry ze) throws IOException {
        try (InputStream is = zf.getInputStream(ze)) {
            ByteArrayOutputStream bos = new ByteArrayOutputStream(Math.max(256, (int) ze.getSize()));
            byte[] buf = new byte[8192];
            int n;
            while ((n = is.read(buf)) > 0) bos.write(buf, 0, n);
            return bos.toByteArray();
        }
    }

    private static ClassMeta parseMeta(byte[] bytes) {
        ClassReader cr = new ClassReader(bytes);
        final ClassMeta[] holder = new ClassMeta[1];
        cr.accept(new ClassVisitor(ASM_API) {
            @Override
            public void visit(int version, int access, String name, String signature, String superName, String[] interfaces) {
                ClassMeta m = new ClassMeta(name, superName, access);
                if (interfaces != null) Collections.addAll(m.interfaces, interfaces);
                holder[0] = m;
            }

            @Override
            public FieldVisitor visitField(int access, String name, String descriptor, String signature, Object value) {
                holder[0].fields.put(name + ":" + descriptor, new FieldMeta(access, name, descriptor, signature, value));
                return null;
            }

            @Override
            public MethodVisitor visitMethod(int access, String name, String descriptor, String signature, String[] exceptions) {
                holder[0].methods.put(name + descriptor, new MethodMeta(access, name, descriptor, signature, exceptions));
                if ("<init>".equals(name) && (access & Opcodes.ACC_PRIVATE) == 0) {
                    holder[0].constructors.add(descriptor);
                }
                return null;
            }
        }, ClassReader.SKIP_CODE | ClassReader.SKIP_DEBUG | ClassReader.SKIP_FRAMES);
        return holder[0];
    }

    private static void scanBytecodeRefs(
        byte[] bytes,
        List<String> prefixes,
        Map<String, ZipEntry> androidEntries,
        Map<String, LibEntry> libIndex,
        Set<String> neededAndroid,
        Set<String> visitedLib,
        Deque<String> nextFrontier
    ) {
        ClassReader cr = new ClassReader(bytes);
        cr.accept(new ClassVisitor(ASM_API) {
            private void recordType(String internal) {
                if (internal == null || internal.isEmpty()) return;
                if (internal.startsWith("[")) {
                    recordDescriptor(internal);
                    return;
                }
                if (matchesPrefix(internal, prefixes)) {
                    if (androidEntries.containsKey(internal)) {
                        neededAndroid.add(internal);
                    }
                } else if (libIndex.containsKey(internal) && visitedLib.add(internal)) {
                    nextFrontier.add(internal);
                }
            }

            private void recordDescriptor(String desc) {
                if (desc == null) return;
                Type t = Type.getType(desc);
                while (t.getSort() == Type.ARRAY) t = t.getElementType();
                if (t.getSort() == Type.OBJECT) recordType(t.getInternalName());
            }

            private void recordMethodDescriptor(String desc) {
                if (desc == null) return;
                Type mt = Type.getMethodType(desc);
                for (Type arg : mt.getArgumentTypes()) {
                    Type a = arg;
                    while (a.getSort() == Type.ARRAY) a = a.getElementType();
                    if (a.getSort() == Type.OBJECT) recordType(a.getInternalName());
                }
                Type ret = mt.getReturnType();
                while (ret.getSort() == Type.ARRAY) ret = ret.getElementType();
                if (ret.getSort() == Type.OBJECT) recordType(ret.getInternalName());
            }

            @Override
            public void visit(int version, int access, String name, String signature, String superName, String[] interfaces) {
                recordType(superName);
                if (interfaces != null) {
                    for (String i : interfaces) recordType(i);
                }
            }

            @Override
            public FieldVisitor visitField(int access, String name, String descriptor, String signature, Object value) {
                recordDescriptor(descriptor);
                return null;
            }

            @Override
            public MethodVisitor visitMethod(int access, String name, String descriptor, String signature, String[] exceptions) {
                recordMethodDescriptor(descriptor);
                if (exceptions != null) {
                    for (String ex : exceptions) recordType(ex);
                }
                return new MethodVisitor(ASM_API) {
                    @Override
                    public void visitTypeInsn(int opcode, String type) {
                        recordType(type);
                    }

                    @Override
                    public void visitFieldInsn(int opcode, String owner, String fname, String fdesc) {
                        recordType(owner);
                        recordDescriptor(fdesc);
                    }

                    @Override
                    public void visitMethodInsn(int opcode, String owner, String mname, String mdesc, boolean isInterface) {
                        recordType(owner);
                        recordMethodDescriptor(mdesc);
                    }

                    @Override
                    public void visitInvokeDynamicInsn(String iname, String idesc, Handle bsm, Object... bsmArgs) {
                        recordMethodDescriptor(idesc);
                        if (bsm != null) recordType(bsm.getOwner());
                        if (bsmArgs != null) {
                            for (Object arg : bsmArgs) {
                                if (arg instanceof Type) {
                                    Type t = (Type) arg;
                                    if (t.getSort() == Type.METHOD) recordMethodDescriptor(t.getDescriptor());
                                    else recordDescriptor(t.getDescriptor());
                                } else if (arg instanceof Handle) {
                                    Handle h = (Handle) arg;
                                    recordType(h.getOwner());
                                    if (h.getDesc().startsWith("(")) recordMethodDescriptor(h.getDesc());
                                    else recordDescriptor(h.getDesc());
                                }
                            }
                        }
                    }

                    @Override
                    public void visitLdcInsn(Object value) {
                        if (value instanceof Type) {
                            Type t = (Type) value;
                            if (t.getSort() == Type.METHOD) recordMethodDescriptor(t.getDescriptor());
                            else recordDescriptor(t.getDescriptor());
                        }
                    }

                    @Override
                    public void visitMultiANewArrayInsn(String descriptor, int numDimensions) {
                        recordDescriptor(descriptor);
                    }

                    @Override
                    public void visitTryCatchBlock(Label start, Label end, Label handler, String type) {
                        if (type != null) recordType(type);
                    }
                };
            }
        }, ClassReader.SKIP_DEBUG | ClassReader.SKIP_FRAMES);
    }

    private static void enqueueAndroidType(
        String internal,
        List<String> prefixes,
        Map<String, ZipEntry> androidEntries,
        Set<String> closedAndroid,
        Deque<String> queue
    ) {
        if (internal == null || internal.isEmpty()) return;
        if (matchesPrefix(internal, prefixes) && androidEntries.containsKey(internal) && !closedAndroid.contains(internal)) {
            queue.add(internal);
        }
    }

    private static void enqueueAndroidDescriptor(
        String desc,
        List<String> prefixes,
        Map<String, ZipEntry> androidEntries,
        Set<String> closedAndroid,
        Deque<String> queue
    ) {
        if (desc == null) return;
        Type t = Type.getType(desc);
        while (t.getSort() == Type.ARRAY) t = t.getElementType();
        if (t.getSort() == Type.OBJECT) {
            enqueueAndroidType(t.getInternalName(), prefixes, androidEntries, closedAndroid, queue);
        }
    }

    private static void enqueueAndroidMethodDescriptor(
        String desc,
        List<String> prefixes,
        Map<String, ZipEntry> androidEntries,
        Set<String> closedAndroid,
        Deque<String> queue
    ) {
        if (desc == null) return;
        Type mt = Type.getMethodType(desc);
        for (Type arg : mt.getArgumentTypes()) {
            Type a = arg;
            while (a.getSort() == Type.ARRAY) a = a.getElementType();
            if (a.getSort() == Type.OBJECT) {
                enqueueAndroidType(a.getInternalName(), prefixes, androidEntries, closedAndroid, queue);
            }
        }
        Type ret = mt.getReturnType();
        while (ret.getSort() == Type.ARRAY) ret = ret.getElementType();
        if (ret.getSort() == Type.OBJECT) {
            enqueueAndroidType(ret.getInternalName(), prefixes, androidEntries, closedAndroid, queue);
        }
    }

    private static String pickSimplestCtor(List<String> ctors) {
        String best = ctors.get(0);
        int bestCount = Type.getArgumentTypes(best).length;
        for (String c : ctors) {
            int n = Type.getArgumentTypes(c).length;
            if (n < bestCount) {
                best = c;
                bestCount = n;
            }
        }
        return best;
    }

    private static byte[] neutralizeAndroidClass(
        byte[] origBytes,
        ClassMeta meta,
        SuperCtorLookup superCtorLookup,
        boolean logStubCalls
    ) {
        boolean isEnum = (meta.access & Opcodes.ACC_ENUM) != 0 && "java/lang/Enum".equals(meta.superName);
        if (isEnum) {
            return neutralizeAndroidEnum(origBytes, meta);
        }

        ClassReader cr = new ClassReader(origBytes);
        ClassWriter cw = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        String superCtorDesc = superCtorLookup.findCtorDesc(meta.superName);

        cr.accept(new ClassVisitor(ASM_API, cw) {
            @Override
            public void visit(int version, int access, String name, String signature, String superName, String[] interfaces) {
                int outVer = Math.min(version, Opcodes.V1_8);
                if (outVer < Opcodes.V1_6) outVer = Opcodes.V1_8;
                super.visit(outVer, access, name, signature, superName, interfaces);
            }

            @Override
            public MethodVisitor visitMethod(int access, String name, String descriptor, String signature, String[] exceptions) {
                MethodVisitor targetMv = super.visitMethod(access, name, descriptor, signature, exceptions);
                if (targetMv == null || (access & (Opcodes.ACC_ABSTRACT | Opcodes.ACC_NATIVE)) != 0) {
                    return targetMv;
                }
                return new MethodVisitor(ASM_API) {
                    @Override
                    public AnnotationVisitor visitAnnotation(String adesc, boolean visible) {
                        return targetMv.visitAnnotation(adesc, visible);
                    }

                    @Override
                    public void visitEnd() {
                        targetMv.visitCode();
                        if ("<clinit>".equals(name)) {
                            targetMv.visitInsn(Opcodes.RETURN);
                        } else if ("<init>".equals(name)) {
                            emitSuperCtorCall(targetMv, meta.superName, superCtorDesc);
                        } else {
                            emitSafeStubBody(targetMv, meta.name, access, name, descriptor, logStubCalls);
                        }
                        targetMv.visitMaxs(0, 0);
                        targetMv.visitEnd();
                    }
                };
            }
        }, ClassReader.SKIP_CODE | ClassReader.SKIP_DEBUG | ClassReader.SKIP_FRAMES);

        return cw.toByteArray();
    }

    private static byte[] neutralizeAndroidEnum(byte[] origBytes, ClassMeta meta) {
        String enumDesc = "L" + meta.name + ";";
        String arrDesc = "[" + enumDesc;
        List<String> constants = new ArrayList<>();
        for (FieldMeta fm : meta.fields.values()) {
            if ((fm.access & Opcodes.ACC_ENUM) != 0 && (fm.access & Opcodes.ACC_STATIC) != 0 && enumDesc.equals(fm.desc)) {
                constants.add(fm.name);
            }
        }

        ClassReader cr = new ClassReader(origBytes);
        ClassWriter cw = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        final boolean[] hasClinit = {false};
        final boolean[] hasEnumCtor = {false};
        final boolean[] hasValuesField = {false};

        cr.accept(new ClassVisitor(ASM_API, cw) {
            @Override
            public void visit(int version, int access, String name, String signature, String superName, String[] interfaces) {
                int outVer = Math.min(version, Opcodes.V1_8);
                if (outVer < Opcodes.V1_6) outVer = Opcodes.V1_8;
                super.visit(outVer, access, name, signature, superName, interfaces);
            }

            @Override
            public FieldVisitor visitField(int access, String name, String descriptor, String signature, Object value) {
                if ("$VALUES".equals(name) && arrDesc.equals(descriptor)) {
                    hasValuesField[0] = true;
                }
                return super.visitField(access, name, descriptor, signature, value);
            }

            @Override
            public MethodVisitor visitMethod(int access, String name, String descriptor, String signature, String[] exceptions) {
                if ("<clinit>".equals(name)) {
                    hasClinit[0] = true;
                    return null; // synthesized in visitEnd
                }
                if ("<init>".equals(name) && "(Ljava/lang/String;I)V".equals(descriptor)) {
                    hasEnumCtor[0] = true;
                    MethodVisitor mv = super.visitMethod(access, name, descriptor, signature, exceptions);
                    mv.visitCode();
                    mv.visitVarInsn(Opcodes.ALOAD, 0);
                    mv.visitVarInsn(Opcodes.ALOAD, 1);
                    mv.visitVarInsn(Opcodes.ILOAD, 2);
                    mv.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/lang/Enum", "<init>", "(Ljava/lang/String;I)V", false);
                    mv.visitInsn(Opcodes.RETURN);
                    mv.visitMaxs(0, 0);
                    mv.visitEnd();
                    return null;
                }
                if ("values".equals(name) && ("()" + arrDesc).equals(descriptor)) {
                    MethodVisitor mv = super.visitMethod(access, name, descriptor, signature, exceptions);
                    mv.visitCode();
                    mv.visitFieldInsn(Opcodes.GETSTATIC, meta.name, "$VALUES", arrDesc);
                    mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, arrDesc, "clone", "()Ljava/lang/Object;", false);
                    mv.visitTypeInsn(Opcodes.CHECKCAST, arrDesc);
                    mv.visitInsn(Opcodes.ARETURN);
                    mv.visitMaxs(0, 0);
                    mv.visitEnd();
                    return null;
                }
                if ("valueOf".equals(name) && ("(Ljava/lang/String;)" + enumDesc).equals(descriptor)) {
                    MethodVisitor mv = super.visitMethod(access, name, descriptor, signature, exceptions);
                    mv.visitCode();
                    mv.visitLdcInsn(Type.getObjectType(meta.name));
                    mv.visitVarInsn(Opcodes.ALOAD, 0);
                    mv.visitMethodInsn(Opcodes.INVOKESTATIC, "java/lang/Enum", "valueOf", "(Ljava/lang/Class;Ljava/lang/String;)Ljava/lang/Enum;", false);
                    mv.visitTypeInsn(Opcodes.CHECKCAST, meta.name);
                    mv.visitInsn(Opcodes.ARETURN);
                    mv.visitMaxs(0, 0);
                    mv.visitEnd();
                    return null;
                }
                MethodVisitor targetMv = super.visitMethod(access, name, descriptor, signature, exceptions);
                if (targetMv == null || (access & (Opcodes.ACC_ABSTRACT | Opcodes.ACC_NATIVE)) != 0) {
                    return targetMv;
                }
                return new MethodVisitor(ASM_API) {
                    @Override
                    public void visitEnd() {
                        targetMv.visitCode();
                        if ("<init>".equals(name)) {
                            targetMv.visitVarInsn(Opcodes.ALOAD, 0);
                            targetMv.visitLdcInsn("");
                            targetMv.visitInsn(Opcodes.ICONST_0);
                            targetMv.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/lang/Enum", "<init>", "(Ljava/lang/String;I)V", false);
                            targetMv.visitInsn(Opcodes.RETURN);
                        } else {
                            emitSafeStubBody(targetMv, meta.name, access, name, descriptor, false);
                        }
                        targetMv.visitMaxs(0, 0);
                        targetMv.visitEnd();
                    }
                };
            }

            @Override
            public void visitEnd() {
                if (!hasValuesField[0]) {
                    FieldVisitor fv = super.visitField(Opcodes.ACC_PRIVATE | Opcodes.ACC_STATIC | Opcodes.ACC_FINAL | Opcodes.ACC_SYNTHETIC, "$VALUES", arrDesc, null, null);
                    if (fv != null) fv.visitEnd();
                }
                if (!hasEnumCtor[0]) {
                    MethodVisitor cv = super.visitMethod(Opcodes.ACC_PRIVATE, "<init>", "(Ljava/lang/String;I)V", null, null);
                    cv.visitCode();
                    cv.visitVarInsn(Opcodes.ALOAD, 0);
                    cv.visitVarInsn(Opcodes.ALOAD, 1);
                    cv.visitVarInsn(Opcodes.ILOAD, 2);
                    cv.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/lang/Enum", "<init>", "(Ljava/lang/String;I)V", false);
                    cv.visitInsn(Opcodes.RETURN);
                    cv.visitMaxs(0, 0);
                    cv.visitEnd();
                }
                // Synthesize real <clinit>() initializing every enum constant + $VALUES array
                MethodVisitor cl = super.visitMethod(Opcodes.ACC_STATIC, "<clinit>", "()V", null, null);
                cl.visitCode();
                for (int i = 0; i < constants.size(); i++) {
                    String cname = constants.get(i);
                    cl.visitTypeInsn(Opcodes.NEW, meta.name);
                    cl.visitInsn(Opcodes.DUP);
                    cl.visitLdcInsn(cname);
                    pushInt(cl, i);
                    cl.visitMethodInsn(Opcodes.INVOKESPECIAL, meta.name, "<init>", "(Ljava/lang/String;I)V", false);
                    cl.visitFieldInsn(Opcodes.PUTSTATIC, meta.name, cname, enumDesc);
                }
                pushInt(cl, constants.size());
                cl.visitTypeInsn(Opcodes.ANEWARRAY, meta.name);
                for (int i = 0; i < constants.size(); i++) {
                    cl.visitInsn(Opcodes.DUP);
                    pushInt(cl, i);
                    cl.visitFieldInsn(Opcodes.GETSTATIC, meta.name, constants.get(i), enumDesc);
                    cl.visitInsn(Opcodes.AASTORE);
                }
                cl.visitFieldInsn(Opcodes.PUTSTATIC, meta.name, "$VALUES", arrDesc);
                cl.visitInsn(Opcodes.RETURN);
                cl.visitMaxs(0, 0);
                cl.visitEnd();
                super.visitEnd();
            }
        }, ClassReader.SKIP_CODE | ClassReader.SKIP_DEBUG | ClassReader.SKIP_FRAMES);

        return cw.toByteArray();
    }

    private static boolean hasInheritedConcreteShimMethod(ClassMeta start, String methodKey, Map<String, ClassMeta> allShimMeta) {
        Set<String> seen = new HashSet<>();
        String curName = start.superName;
        while (curName != null && !curName.equals("java/lang/Object") && seen.add(curName)) {
            ClassMeta sup = allShimMeta.get(curName);
            if (sup == null) break;
            MethodMeta mm = sup.methods.get(methodKey);
            if (mm != null && (mm.access & (Opcodes.ACC_PRIVATE | Opcodes.ACC_STATIC | Opcodes.ACC_ABSTRACT)) == 0) {
                return true;
            }
            curName = sup.superName;
        }
        return false;
    }

    private static boolean hasInheritedShimField(ClassMeta start, String fieldName, Map<String, ClassMeta> allShimMeta) {
        Set<String> seen = new HashSet<>();
        String curName = start.superName;
        while (curName != null && !curName.equals("java/lang/Object") && seen.add(curName)) {
            ClassMeta sup = allShimMeta.get(curName);
            if (sup == null) break;
            for (FieldMeta fm : sup.fields.values()) {
                if (fm.name.equals(fieldName) && (fm.access & (Opcodes.ACC_PRIVATE | Opcodes.ACC_STATIC)) == 0) {
                    return true;
                }
            }
            curName = sup.superName;
        }
        return false;
    }

    private static GraftOutcome graftMissingMembers(
        byte[] shimBytes,
        ClassMeta shimMeta,
        ClassMeta androidMeta,
        Map<String, ClassMeta> allShimMeta,
        SuperCtorLookup superCtorLookup,
        boolean logStubCalls
    ) {
        List<FieldMeta> missingFields = new ArrayList<>();
        for (var e : androidMeta.fields.entrySet()) {
            FieldMeta fm = e.getValue();
            if ((fm.access & Opcodes.ACC_PRIVATE) != 0) continue;
            if (shimMeta.fields.containsKey(e.getKey())) continue;
            if ((fm.access & Opcodes.ACC_STATIC) == 0 && hasInheritedShimField(shimMeta, fm.name, allShimMeta)) continue;
            missingFields.add(fm);
        }

        boolean isShimInterface = (shimMeta.access & Opcodes.ACC_INTERFACE) != 0;
        Set<String> shimParamSigs = new HashSet<>();
        for (MethodMeta sm : shimMeta.methods.values()) {
            int rp = sm.desc.indexOf(')');
            if (rp >= 0) shimParamSigs.add(sm.name + sm.desc.substring(0, rp + 1));
        }
        List<MethodMeta> missingMethods = new ArrayList<>();
        for (var e : androidMeta.methods.entrySet()) {
            MethodMeta mm = e.getValue();
            if ((mm.access & Opcodes.ACC_PRIVATE) != 0) continue;
            if ("<clinit>".equals(mm.name)) continue;
            if (shimMeta.methods.containsKey(e.getKey())) continue;
            // Never graft a method with the same name & parameter list as an existing shim method
            // (different return type causes Kotlin overload resolution ambiguity).
            int rp = mm.desc.indexOf(')');
            if (rp >= 0 && shimParamSigs.contains(mm.name + mm.desc.substring(0, rp + 1))) continue;
            if (isShimInterface && "<init>".equals(mm.name)) continue;
            if (!isShimInterface && !"<init>".equals(mm.name) && (mm.access & Opcodes.ACC_STATIC) == 0
                && hasInheritedConcreteShimMethod(shimMeta, e.getKey(), allShimMeta)) {
                continue;
            }
            missingMethods.add(mm);
        }

        if (missingFields.isEmpty() && missingMethods.isEmpty()) {
            return new GraftOutcome(shimBytes, 0, 0);
        }

        String shimSuperCtorDesc = superCtorLookup.findCtorDesc(shimMeta.superName);
        boolean shimHasNoArgCtor = shimMeta.constructors.contains("()V");

        ClassReader cr = new ClassReader(shimBytes);
        ClassWriter cw = new ClassWriter(cr, ClassWriter.COMPUTE_MAXS);

        cr.accept(new ClassVisitor(ASM_API, cw) {
            @Override
            public void visit(int version, int access, String name, String signature, String superName, String[] interfaces) {
                int outVer = (isShimInterface && version < Opcodes.V1_8) ? Opcodes.V1_8 : version;
                super.visit(outVer, access, name, signature, superName, interfaces);
            }

            @Override
            public void visitEnd() {
                for (FieldMeta fm : missingFields) {
                    FieldVisitor fv = super.visitField(fm.access, fm.name, fm.desc, fm.signature, fm.value);
                    if (fv != null) fv.visitEnd();
                }
                for (MethodMeta mm : missingMethods) {
                    int mAccess = mm.access & ~(Opcodes.ACC_NATIVE | Opcodes.ACC_STRICT);
                    if (isShimInterface) {
                        // Java 8+ static or default interface method (concrete stub body; never ACC_ABSTRACT so existing implementors never break)
                        mAccess = (mAccess | Opcodes.ACC_PUBLIC) & ~(Opcodes.ACC_ABSTRACT | Opcodes.ACC_FINAL | Opcodes.ACC_SYNCHRONIZED);
                    } else if ((shimMeta.access & Opcodes.ACC_ABSTRACT) == 0) {
                        // Concrete shim class cannot receive an abstract grafted method
                        mAccess &= ~Opcodes.ACC_ABSTRACT;
                    }
                    MethodVisitor mv = super.visitMethod(mAccess, mm.name, mm.desc, mm.signature, mm.exceptions);
                    if (mv == null) continue;
                    if ((mAccess & Opcodes.ACC_ABSTRACT) == 0) {
                        mv.visitCode();
                        if ("<init>".equals(mm.name)) {
                            if (shimHasNoArgCtor) {
                                mv.visitVarInsn(Opcodes.ALOAD, 0);
                                mv.visitMethodInsn(Opcodes.INVOKESPECIAL, shimMeta.name, "<init>", "()V", false);
                                mv.visitInsn(Opcodes.RETURN);
                            } else {
                                emitSuperCtorCall(mv, shimMeta.superName, shimSuperCtorDesc);
                            }
                        } else {
                            emitSafeStubBody(mv, shimMeta.name, mAccess, mm.name, mm.desc, logStubCalls);
                        }
                        mv.visitMaxs(0, 0);
                    }
                    mv.visitEnd();
                }
                super.visitEnd();
            }
        }, 0);

        return new GraftOutcome(cw.toByteArray(), missingMethods.size(), missingFields.size());
    }

    private static void emitSuperCtorCall(MethodVisitor mv, String superName, String superCtorDesc) {
        String targetSuper = (superName == null || superName.isEmpty()) ? "java/lang/Object" : superName;
        String desc = (superCtorDesc == null || superCtorDesc.isEmpty()) ? "()V" : superCtorDesc;
        mv.visitVarInsn(Opcodes.ALOAD, 0);
        for (Type arg : Type.getArgumentTypes(desc)) {
            pushDefaultValue(mv, arg);
        }
        mv.visitMethodInsn(Opcodes.INVOKESPECIAL, targetSuper, "<init>", desc, false);
        mv.visitInsn(Opcodes.RETURN);
    }

    private static void emitSafeStubBody(
        MethodVisitor mv,
        String ownerInternal,
        int access,
        String methodName,
        String desc,
        boolean logStubCalls
    ) {
        if (logStubCalls) {
            mv.visitFieldInsn(Opcodes.GETSTATIC, "java/lang/System", "err", "Ljava/io/PrintStream;");
            mv.visitLdcInsn("[android-stub] " + ownerInternal.replace('/', '.') + "." + methodName + desc);
            mv.visitMethodInsn(Opcodes.INVOKEVIRTUAL, "java/io/PrintStream", "println", "(Ljava/lang/String;)V", false);
        }
        Type ret = Type.getReturnType(desc);
        switch (ret.getSort()) {
            case Type.VOID:
                mv.visitInsn(Opcodes.RETURN);
                return;
            case Type.BOOLEAN:
            case Type.BYTE:
            case Type.CHAR:
            case Type.SHORT:
            case Type.INT:
                mv.visitInsn(Opcodes.ICONST_0);
                mv.visitInsn(Opcodes.IRETURN);
                return;
            case Type.LONG:
                mv.visitInsn(Opcodes.LCONST_0);
                mv.visitInsn(Opcodes.LRETURN);
                return;
            case Type.FLOAT:
                mv.visitInsn(Opcodes.FCONST_0);
                mv.visitInsn(Opcodes.FRETURN);
                return;
            case Type.DOUBLE:
                mv.visitInsn(Opcodes.DCONST_0);
                mv.visitInsn(Opcodes.DRETURN);
                return;
            case Type.ARRAY:
                if (ret.getDimensions() == 1) {
                    Type elem = ret.getElementType();
                    mv.visitInsn(Opcodes.ICONST_0);
                    switch (elem.getSort()) {
                        case Type.BOOLEAN: mv.visitIntInsn(Opcodes.NEWARRAY, Opcodes.T_BOOLEAN); break;
                        case Type.BYTE: mv.visitIntInsn(Opcodes.NEWARRAY, Opcodes.T_BYTE); break;
                        case Type.CHAR: mv.visitIntInsn(Opcodes.NEWARRAY, Opcodes.T_CHAR); break;
                        case Type.SHORT: mv.visitIntInsn(Opcodes.NEWARRAY, Opcodes.T_SHORT); break;
                        case Type.INT: mv.visitIntInsn(Opcodes.NEWARRAY, Opcodes.T_INT); break;
                        case Type.LONG: mv.visitIntInsn(Opcodes.NEWARRAY, Opcodes.T_LONG); break;
                        case Type.FLOAT: mv.visitIntInsn(Opcodes.NEWARRAY, Opcodes.T_FLOAT); break;
                        case Type.DOUBLE: mv.visitIntInsn(Opcodes.NEWARRAY, Opcodes.T_DOUBLE); break;
                        default: mv.visitTypeInsn(Opcodes.ANEWARRAY, elem.getInternalName()); break;
                    }
                    mv.visitInsn(Opcodes.ARETURN);
                    return;
                }
                mv.visitInsn(Opcodes.ACONST_NULL);
                mv.visitInsn(Opcodes.ARETURN);
                return;
            case Type.OBJECT:
                // Fluent builder heuristic: non-static methods returning own type return `this`
                if ((access & Opcodes.ACC_STATIC) == 0 && ownerInternal.equals(ret.getInternalName())) {
                    mv.visitVarInsn(Opcodes.ALOAD, 0);
                    mv.visitInsn(Opcodes.ARETURN);
                    return;
                }
                mv.visitInsn(Opcodes.ACONST_NULL);
                mv.visitInsn(Opcodes.ARETURN);
                return;
            default:
                mv.visitInsn(Opcodes.ACONST_NULL);
                mv.visitInsn(Opcodes.ARETURN);
        }
    }

    private static void pushDefaultValue(MethodVisitor mv, Type t) {
        switch (t.getSort()) {
            case Type.BOOLEAN:
            case Type.BYTE:
            case Type.CHAR:
            case Type.SHORT:
            case Type.INT:
                mv.visitInsn(Opcodes.ICONST_0);
                break;
            case Type.LONG:
                mv.visitInsn(Opcodes.LCONST_0);
                break;
            case Type.FLOAT:
                mv.visitInsn(Opcodes.FCONST_0);
                break;
            case Type.DOUBLE:
                mv.visitInsn(Opcodes.DCONST_0);
                break;
            default:
                mv.visitInsn(Opcodes.ACONST_NULL);
                break;
        }
    }

    private static void pushInt(MethodVisitor mv, int v) {
        if (v >= -1 && v <= 5) {
            mv.visitInsn(Opcodes.ICONST_0 + v);
        } else if (v >= Byte.MIN_VALUE && v <= Byte.MAX_VALUE) {
            mv.visitIntInsn(Opcodes.BIPUSH, v);
        } else if (v >= Short.MIN_VALUE && v <= Short.MAX_VALUE) {
            mv.visitIntInsn(Opcodes.SIPUSH, v);
        } else {
            mv.visitLdcInsn(v);
        }
    }
}
