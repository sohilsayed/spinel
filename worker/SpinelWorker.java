import com.android.tools.r8.D8;
import com.android.tools.r8.D8Command;
import com.android.tools.r8.Diagnostic;
import com.android.tools.r8.DiagnosticsHandler;
import com.android.tools.r8.OutputMode;
import com.android.tools.r8.R8;
import com.android.tools.r8.R8Command;
import com.android.tools.r8.origin.Origin;
import org.jetbrains.kotlin.buildtools.api.*;
import org.jetbrains.kotlin.buildtools.api.jvm.*;
import org.jetbrains.kotlin.buildtools.api.jvm.operations.*;

import javax.tools.JavaCompiler;
import javax.tools.ToolProvider;
import java.io.*;
import java.net.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.*;
import java.util.zip.*;

/**
 * Project-agnostic, cross-platform persistent JVM worker hosting:
 *  - Kotlin Build Tools API (in-process incremental compilation)
 *  - In-process javac (zero fork)
 *  - In-process D8 (intermediate dexing, per-class-file dexing, and final dex merging)
 *  - Cross-platform APK packager (resources .ap_ + classes*.dex + lib/<abi>/*.so + assets/)
 */
public class SpinelWorker {
    private static class CapturingLogger implements KotlinLogger {
        final List<String> errors = new ArrayList<>();

        @Override public boolean isDebugEnabled() { return false; }

        @Override public void error(String msg, Throwable throwable) {
            if (msg != null && !msg.isEmpty()) errors.add(msg);
            if (throwable != null) {
                StringWriter sw = new StringWriter();
                throwable.printStackTrace(new PrintWriter(sw));
                errors.add(sw.toString());
            }
        }

        @Override public void warn(String msg, Throwable throwable) {}
        @Override public void info(String msg) {}
        @Override public void debug(String msg) {}
        @Override public void lifecycle(String msg) {}
    }

    private static void collectProgramInputs(Path p, boolean includeZipsInDir, List<Path> out) throws IOException {
        if (Files.isRegularFile(p)) {
            String n = p.toString();
            if (n.endsWith(".jar") || n.endsWith(".class") || n.endsWith(".dex") || n.endsWith(".zip")) {
                out.add(p);
            }
            return;
        }
        if (Files.isDirectory(p)) {
            try (var stream = Files.walk(p, FileVisitOption.FOLLOW_LINKS)) {
                stream.filter(Files::isRegularFile).forEach(f -> {
                    String n = f.toString();
                    if (n.endsWith(".class") || n.endsWith(".dex") || (includeZipsInDir && n.endsWith(".zip"))) {
                        out.add(f);
                    }
                });
            }
        }
    }

    private static void writeStoredEntry(ZipOutputStream zos, String name, byte[] bytes, Set<String> written) throws IOException {
        if (!written.add(name)) return;
        ZipEntry ne = new ZipEntry(name);
        ne.setMethod(ZipEntry.STORED);
        ne.setSize(bytes.length);
        ne.setCompressedSize(bytes.length);
        CRC32 crc = new CRC32();
        crc.update(bytes);
        ne.setCrc(crc.getValue());
        zos.putNextEntry(ne);
        zos.write(bytes);
        zos.closeEntry();
    }

    private static void writeDeflatedEntry(ZipOutputStream zos, String name, byte[] bytes, Set<String> written) throws IOException {
        if (!written.add(name)) return;
        ZipEntry ne = new ZipEntry(name);
        ne.setMethod(ZipEntry.DEFLATED);
        zos.putNextEntry(ne);
        zos.write(bytes);
        zos.closeEntry();
    }

    private static void writeStoredFile(ZipOutputStream zos, String name, Path file, Set<String> written, byte[] buf) throws IOException {
        if (!written.add(name)) return;
        long size = 0;
        CRC32 crc = new CRC32();
        try (InputStream is = Files.newInputStream(file)) {
            int r;
            while ((r = is.read(buf)) > 0) {
                crc.update(buf, 0, r);
                size += r;
            }
        }
        ZipEntry ne = new ZipEntry(name);
        ne.setMethod(ZipEntry.STORED);
        ne.setSize(size);
        ne.setCompressedSize(size);
        ne.setCrc(crc.getValue());
        zos.putNextEntry(ne);
        try (InputStream is = Files.newInputStream(file)) {
            int r;
            while ((r = is.read(buf)) > 0) zos.write(buf, 0, r);
        }
        zos.closeEntry();
    }

    private static void writeDeflatedFile(ZipOutputStream zos, String name, Path file, Set<String> written, byte[] buf) throws IOException {
        if (!written.add(name)) return;
        ZipEntry ne = new ZipEntry(name);
        ne.setMethod(ZipEntry.DEFLATED);
        zos.putNextEntry(ne);
        try (InputStream is = Files.newInputStream(file)) {
            int r;
            while ((r = is.read(buf)) > 0) zos.write(buf, 0, r);
        }
        zos.closeEntry();
    }

    /**
     * Fast, zero-dependency Java .class constant-pool reader: extracts all referenced internal class names
     * (CONSTANT_Class_info entries, e.g. "android/os/Bundle") from a classfile byte array.
     */
    private static Set<String> readReferencedClasses(byte[] bytes) {
        Set<String> refs = new HashSet<>();
        try (DataInputStream dis = new DataInputStream(new ByteArrayInputStream(bytes))) {
            if (dis.readInt() != 0xCAFEBABE) return refs;
            dis.readUnsignedShort(); // minor
            dis.readUnsignedShort(); // major
            int cpCount = dis.readUnsignedShort();
            String[] utf8 = new String[cpCount];
            int[] classNameIdx = new int[cpCount];
            Arrays.fill(classNameIdx, -1);
            for (int i = 1; i < cpCount; i++) {
                int tag = dis.readUnsignedByte();
                switch (tag) {
                    case 1: utf8[i] = dis.readUTF(); break;
                    case 3: case 4: dis.skipBytes(4); break;
                    case 5: case 6: dis.skipBytes(8); i++; break; // long/double take 2 slots
                    case 7: classNameIdx[i] = dis.readUnsignedShort(); break;
                    case 8: case 16: case 19: case 20: dis.skipBytes(2); break;
                    case 9: case 10: case 11: case 12: case 17: case 18: dis.skipBytes(4); break;
                    case 15: dis.skipBytes(3); break;
                    default: return refs;
                }
            }
            for (int idx : classNameIdx) {
                if (idx > 0 && idx < cpCount && utf8[idx] != null) {
                    String n = utf8[idx];
                    if (n.startsWith("[")) {
                        int l = n.indexOf('L');
                        if (l >= 0 && n.endsWith(";")) n = n.substring(l + 1, n.length() - 1);
                        else continue;
                    }
                    refs.add(n);
                }
            }
        } catch (IOException ignored) {}
        return refs;
    }

    private static void collectProvidedClasses(Path cpEntry, Set<String> provided) {
        try {
            if (Files.isDirectory(cpEntry)) {
                try (var stream = Files.walk(cpEntry, FileVisitOption.FOLLOW_LINKS)) {
                    stream.filter(Files::isRegularFile).forEach(f -> {
                        String rel = cpEntry.relativize(f).toString().replace('\\', '/');
                        if (rel.endsWith(".class")) provided.add(rel.substring(0, rel.length() - 6));
                    });
                }
            } else if (Files.isRegularFile(cpEntry) &&
                       (cpEntry.toString().endsWith(".jar") || cpEntry.toString().endsWith(".zip"))) {
                try (ZipFile zf = new ZipFile(cpEntry.toFile())) {
                    Enumeration<? extends ZipEntry> en = zf.entries();
                    while (en.hasMoreElements()) {
                        String name = en.nextElement().getName();
                        if (name.endsWith(".class")) provided.add(name.substring(0, name.length() - 6));
                    }
                }
            }
        } catch (IOException ignored) {}
    }

    private static void copyJarStrippingNatives(Path srcJar, Path dstJar, String keepOsToken) throws IOException {
        try (ZipFile zf = new ZipFile(srcJar.toFile());
             ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(dstJar), 1 << 18))) {
            Enumeration<? extends ZipEntry> en = zf.entries();
            byte[] buf = new byte[65536];
            while (en.hasMoreElements()) {
                ZipEntry e = en.nextElement();
                String n = e.getName();
                // For sqlite-jdbc / native jars, drop other OS native folders (keep keepOsToken e.g. "Windows")
                if (n.startsWith("org/sqlite/native/") && !n.contains("/" + keepOsToken + "/")) continue;
                ZipEntry ne = new ZipEntry(n);
                zos.putNextEntry(ne);
                if (!e.isDirectory()) {
                    try (InputStream is = zf.getInputStream(e)) {
                        int r;
                        while ((r = is.read(buf)) > 0) zos.write(buf, 0, r);
                    }
                }
                zos.closeEntry();
            }
        }
    }

    private static void zipDirectory(Path dir, Path outZip) throws IOException {
        if (outZip.getParent() != null) Files.createDirectories(outZip.getParent());
        try (ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(outZip), 1 << 20))) {
            byte[] buf = new byte[65536];
            try (var stream = Files.walk(dir)) {
                stream.filter(Files::isRegularFile).sorted().forEach(f -> {
                    try {
                        String rel = dir.relativize(f).toString().replace('\\', '/');
                        zos.putNextEntry(new ZipEntry(rel));
                        try (InputStream is = Files.newInputStream(f)) {
                            int r;
                            while ((r = is.read(buf)) > 0) zos.write(buf, 0, r);
                        }
                        zos.closeEntry();
                    } catch (IOException ex) {
                        throw new UncheckedIOException(ex);
                    }
                });
            }
        }
    }

    private static void packageApk(
            Path resAp,
            List<Path> dexDirs,
            List<Path> soDirs,
            String abi,
            List<Path> assetsDirs,
            List<Path> javaResJars,
            Path outApk,
            boolean compressDex
    ) throws IOException {
        if (outApk.getParent() != null) Files.createDirectories(outApk.getParent());
        Path tmpApk = outApk.resolveSibling(outApk.getFileName().toString() + ".tmp");
        Set<String> written = new HashSet<>();
        byte[] buf = new byte[65536];
        try {
            try (ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(tmpApk), 1 << 20))) {
                zos.setLevel(java.util.zip.Deflater.BEST_SPEED);
                // 1. Copy base resources (.ap_), preserving STORED entries (e.g., resources.arsc)
                try (ZipFile zf = new ZipFile(resAp.toFile())) {
                    Enumeration<? extends ZipEntry> entries = zf.entries();
                    while (entries.hasMoreElements()) {
                        ZipEntry e = entries.nextElement();
                        if (e.getName().startsWith("META-INF/")) continue;
                        if (!written.add(e.getName())) continue;
                        ZipEntry ne = new ZipEntry(e.getName());
                        if (e.getMethod() == ZipEntry.STORED) {
                            ne.setMethod(ZipEntry.STORED);
                            ne.setSize(e.getSize());
                            ne.setCompressedSize(e.getCompressedSize());
                            ne.setCrc(e.getCrc());
                        }
                        zos.putNextEntry(ne);
                        if (!e.isDirectory()) {
                            try (InputStream is = zf.getInputStream(e)) {
                                int r;
                                while ((r = is.read(buf)) > 0) zos.write(buf, 0, r);
                            }
                        }
                        zos.closeEntry();
                    }
                }

                // 2. Add classes*.dex across all dexDirs (streamed, STORED uncompressed by default)
                int dexIdx = 1;
                for (Path dexDir : dexDirs) {
                    if (dexDir == null || !Files.isDirectory(dexDir)) continue;
                    List<Path> dexFiles = new ArrayList<>();
                    try (var stream = Files.list(dexDir)) {
                        stream.filter(p -> p.getFileName().toString().endsWith(".dex"))
                              .sorted(Comparator.comparing(p -> {
                                  String n = p.getFileName().toString();
                                  if (n.equals("classes.dex")) return 1;
                                  if (n.startsWith("classes") && n.endsWith(".dex")) {
                                      try { return Integer.parseInt(n.substring(7, n.length() - 4)); } catch (Exception ignored) {}
                                  }
                                  return 9999;
                              }))
                              .forEach(dexFiles::add);
                    }
                    for (Path df : dexFiles) {
                        String entryName = (dexIdx == 1) ? "classes.dex" : ("classes" + dexIdx + ".dex");
                        dexIdx++;
                        if (compressDex) {
                            writeDeflatedFile(zos, entryName, df, written, buf);
                        } else {
                            writeStoredFile(zos, entryName, df, written, buf);
                        }
                    }
                }

                // 3. Add native .so libraries (streamed STORED uncompressed, 4KB-aligned by zipalign -p 4)
                for (Path sd : soDirs) {
                    if (!Files.isDirectory(sd)) continue;
                    try (var stream = Files.walk(sd, FileVisitOption.FOLLOW_LINKS)) {
                        stream.filter(p -> Files.isRegularFile(p) && p.getFileName().toString().endsWith(".so"))
                              .sorted()
                              .forEach(so -> {
                                  try {
                                      String entryName = "lib/" + abi + "/" + so.getFileName().toString();
                                      writeStoredFile(zos, entryName, so, written, buf);
                                  } catch (IOException ex) {
                                      throw new UncheckedIOException(ex);
                                  }
                              });
                    }
                }

                // 4. Add merged assets/ (streamed)
                for (Path ad : assetsDirs) {
                    if (!Files.isDirectory(ad)) continue;
                    try (var stream = Files.walk(ad, FileVisitOption.FOLLOW_LINKS)) {
                        stream.filter(Files::isRegularFile).sorted().forEach(af -> {
                            try {
                                String rel = ad.relativize(af).toString().replace('\\', '/');
                                writeDeflatedFile(zos, "assets/" + rel, af, written, buf);
                            } catch (IOException ex) {
                                throw new UncheckedIOException(ex);
                            }
                        });
                    }
                }

                // 5. Add Java resources (META-INF/services/* merged, *.kotlin_builtins, okhttp publicsuffixes, etc.)
                if (javaResJars != null && !javaResJars.isEmpty()) {
                    Map<String, LinkedHashSet<String>> mergedServices = new LinkedHashMap<>();
                    for (Path jr : javaResJars) {
                        if (jr == null || !Files.isRegularFile(jr)) continue;
                        try (ZipFile zf = new ZipFile(jr.toFile())) {
                            Enumeration<? extends ZipEntry> entries = zf.entries();
                            while (entries.hasMoreElements()) {
                                ZipEntry e = entries.nextElement();
                                if (e.isDirectory()) continue;
                                String name = e.getName();
                                if (name.endsWith(".class") || name.endsWith(".dex") || name.equals("AndroidManifest.xml") ||
                                    name.equals("resources.arsc") || name.startsWith("res/") || name.startsWith("assets/") ||
                                    name.startsWith("lib/") || name.equals("META-INF/MANIFEST.MF") ||
                                    name.endsWith(".SF") || name.endsWith(".DSA") || name.endsWith(".RSA") || name.endsWith(".EC") ||
                                    name.startsWith("META-INF/versions/")) {
                                    continue;
                                }
                                if (name.startsWith("META-INF/services/")) {
                                    try (InputStream is = zf.getInputStream(e)) {
                                        String content = new String(is.readAllBytes(), StandardCharsets.UTF_8);
                                        LinkedHashSet<String> set = mergedServices.computeIfAbsent(name, k -> new LinkedHashSet<>());
                                        for (String line : content.split("\\r?\\n")) {
                                            String tr = line.trim();
                                            if (!tr.isEmpty()) set.add(tr);
                                        }
                                    }
                                } else if (written.add(name)) {
                                    ZipEntry ne = new ZipEntry(name);
                                    ne.setMethod(ZipEntry.DEFLATED);
                                    zos.putNextEntry(ne);
                                    try (InputStream is = zf.getInputStream(e)) {
                                        int r;
                                        while ((r = is.read(buf)) > 0) zos.write(buf, 0, r);
                                    }
                                    zos.closeEntry();
                                }
                            }
                        } catch (IOException ignored) {}
                    }
                    for (Map.Entry<String, LinkedHashSet<String>> se : mergedServices.entrySet()) {
                        String body = String.join("\n", se.getValue()) + "\n";
                        writeDeflatedEntry(zos, se.getKey(), body.getBytes(StandardCharsets.UTF_8), written);
                    }
                }
            }
            Files.move(tmpApk, outApk, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        } catch (IOException | RuntimeException ex) {
            try { Files.deleteIfExists(tmpApk); } catch (IOException ignored) {}
            throw ex;
        }
    }

    public static void main(String[] args) throws Exception {
        int port = (args.length >= 1) ? Integer.parseInt(args[0]) : 19421;
        long idleTimeoutSec = (args.length >= 2) ? Long.parseLong(args[1]) : 1800L;
        long idleTimeoutMs = idleTimeoutSec * 1000L;

        ServerSocket server = new ServerSocket(port, 16, InetAddress.getByName("127.0.0.1"));
        if (idleTimeoutMs > 0) {
            server.setSoTimeout(30_000);
        }

        KotlinToolchains toolchains = KotlinToolchains.loadImplementation(SpinelWorker.class.getClassLoader());
        JvmPlatformToolchain jvmToolchain = JvmPlatformToolchain.from(toolchains);
        ExecutionPolicy inProcess = toolchains.createInProcessExecutionPolicy();
        JavaCompiler javac = ToolProvider.getSystemJavaCompiler();
        String kotlinVersion = toolchains.getCompilerVersion();

        System.out.println("READY " + server.getLocalPort() + " KOTLIN=" + kotlinVersion + " IDLE_TIMEOUT_S=" + idleTimeoutSec);
        System.out.flush();

        AtomicLong lastActivityMs = new AtomicLong(System.currentTimeMillis());
        AtomicBoolean shutdownRequested = new AtomicBoolean(false);
        Map<String, MavenResolver> resolverCache = new ConcurrentHashMap<>();
        int poolSize = Math.max(2, Math.min(3, Runtime.getRuntime().availableProcessors() / 3));
        ExecutorService pool = Executors.newFixedThreadPool(poolSize);

        try (KotlinToolchains.BuildSession session = toolchains.createBuildSession()) {
            while (!shutdownRequested.get()) {
                Socket accepted;
                try {
                    accepted = server.accept();
                } catch (SocketTimeoutException ste) {
                    if (idleTimeoutMs > 0 && (System.currentTimeMillis() - lastActivityMs.get()) >= idleTimeoutMs) {
                        System.out.println("IDLE_TIMEOUT shutting down");
                        System.out.flush();
                        break;
                    }
                    continue;
                } catch (SocketException se) {
                    if (shutdownRequested.get()) break;
                    throw se;
                }
                lastActivityMs.set(System.currentTimeMillis());

                pool.submit(() -> {
                try (Socket client = accepted;
                     BufferedReader in = new BufferedReader(new InputStreamReader(client.getInputStream(), StandardCharsets.UTF_8));
                     PrintWriter out = new PrintWriter(new OutputStreamWriter(client.getOutputStream(), StandardCharsets.UTF_8), true)) {

                    String cmd = in.readLine();
                    if (cmd == null) return;
                    if (cmd.equals("SHUTDOWN")) {
                        out.println("CODE=0 MS=0");
                        out.println("BYE");
                        shutdownRequested.set(true);
                        try { server.close(); } catch (IOException ignored) {}
                        return;
                    }
                    List<String> lines = new ArrayList<>();
                    String line;
                    while ((line = in.readLine()) != null && !line.equals("END")) {
                        lines.add(line);
                    }

                    long t0 = System.nanoTime();
                    if (cmd.equals("PING")) {
                        out.println("CODE=0 MS=0 PONG KOTLIN=" + kotlinVersion);
                        out.println("DONE");
                    } else if (cmd.equals("BTA_COMPILE")) {
                        try {
                            Path destDir = null, icDir = null, snapDir = null;
                            String mode = "CLEAN";
                            List<Path> sources = new ArrayList<>();
                            List<File> modified = new ArrayList<>();
                            List<File> removed = new ArrayList<>();
                            List<String> kargs = new ArrayList<>();
                            for (String l : lines) {
                                if (l.startsWith("DEST=")) destDir = Paths.get(l.substring(5));
                                else if (l.startsWith("IC_DIR=")) icDir = Paths.get(l.substring(7));
                                else if (l.startsWith("SNAP_DIR=")) snapDir = Paths.get(l.substring(9));
                                else if (l.startsWith("MODE=")) mode = l.substring(5);
                                else if (l.startsWith("SRC=")) sources.add(Paths.get(l.substring(4)));
                                else if (l.startsWith("MOD=")) modified.add(new File(l.substring(4)));
                                else if (l.startsWith("REM=")) removed.add(new File(l.substring(4)));
                                else if (l.startsWith("ARG=")) kargs.add(l.substring(4));
                            }
                            if (destDir == null || icDir == null) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:BTA_COMPILE requires DEST= and IC_DIR=");
                            } else {
                                if (mode.equals("CLEAN")) {
                                    // Clear stale .class and IC cache outputs so deleted sources never linger.
                                    final Path cleanDest = destDir;
                                    final Path cleanIc = icDir;
                                    if (Files.isDirectory(cleanDest)) {
                                        try (var s = Files.walk(cleanDest)) {
                                            s.sorted(Comparator.reverseOrder()).forEach(p -> {
                                                if (!p.equals(cleanDest)) {
                                                    try { Files.deleteIfExists(p); } catch (IOException ignored) {}
                                                }
                                            });
                                        }
                                    }
                                    if (Files.isDirectory(cleanIc)) {
                                        try (var s = Files.walk(cleanIc)) {
                                            s.sorted(Comparator.reverseOrder()).forEach(p -> {
                                                if (!p.equals(cleanIc)) {
                                                    try { Files.deleteIfExists(p); } catch (IOException ignored) {}
                                                }
                                            });
                                        }
                                    }
                                }
                                Files.createDirectories(destDir);
                                Files.createDirectories(icDir);

                                // Compute fast stat-only classpath signature so BTA can skip classpath diffing when unchanged
                                List<Path> cpEntries = extractClasspathEntries(kargs);
                                String cpSig = computeClasspathStatSig(cpEntries);
                                Path cpSigFile = icDir.resolve(".cp-snap.sig");
                                boolean cpUnchanged = false;
                                if (mode.equals("INC") && Files.isRegularFile(cpSigFile)) {
                                    try {
                                        String prevSig = Files.readString(cpSigFile, StandardCharsets.UTF_8).trim();
                                        cpUnchanged = cpSig.equals(prevSig);
                                    } catch (IOException ignored) {}
                                }

                                JvmCompilationOperation.Builder b = jvmToolchain.jvmCompilationOperationBuilder(sources, destDir);
                                b.getCompilerArguments().applyArgumentStrings(kargs);
                                SourcesChanges changes = mode.equals("INC")
                                        ? new SourcesChanges.Known(modified, removed)
                                        : SourcesChanges.ToBeCalculated.INSTANCE;
                                JvmSnapshotBasedIncrementalCompilationConfiguration.Builder icBuilder =
                                        b.snapshotBasedIcConfigurationBuilder(icDir, changes, Collections.emptyList());
                                if (cpUnchanged) {
                                    icBuilder.set(JvmSnapshotBasedIncrementalCompilationConfiguration.ASSURED_NO_CLASSPATH_SNAPSHOT_CHANGES, true);
                                }
                                b.set(JvmCompilationOperation.INCREMENTAL_COMPILATION, icBuilder.build());

                                CapturingLogger logger = new CapturingLogger();
                                CompilationResult res = session.executeOperation(b.build(), inProcess, logger);
                                long ms = (System.nanoTime() - t0) / 1_000_000L;
                                int code = (res == CompilationResult.COMPILATION_SUCCESS) ? 0 : 1;
                                if (code == 0) {
                                    try { Files.writeString(cpSigFile, cpSig, StandardCharsets.UTF_8); } catch (IOException ignored) {}
                                }
                                out.println("CODE=" + code + " MS=" + ms + " RESULT=" + res);
                                if (code != 0) {
                                    List<String> allLines = new ArrayList<>();
                                    for (String err : logger.errors) {
                                        for (String el : err.split("\r?\n")) allLines.add(el);
                                    }
                                    if (allLines.size() <= 60) {
                                        for (String el : allLines) out.println("LOG:" + el);
                                    } else {
                                        for (int i = 0; i < 20; i++) out.println("LOG:" + allLines.get(i));
                                        out.println("LOG:... (" + (allLines.size() - 50) + " lines omitted) ...");
                                        for (int i = allLines.size() - 30; i < allLines.size(); i++) out.println("LOG:" + allLines.get(i));
                                    }
                                }
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("JAVAC")) {
                        try {
                            if (lines.size() < 4) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:JAVAC requires destDir, classpath, jvmTarget, and at least 1 source");
                            } else if (javac == null) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:No system JavaCompiler available (run SpinelWorker with a JDK, not a JRE)");
                            } else {
                                Path destDir = Paths.get(lines.get(0));
                                String cp = lines.get(1);
                                String jvmTarget = lines.get(2);
                                Files.createDirectories(destDir);
                                List<String> jargs = new ArrayList<>();
                                jargs.add("-source"); jargs.add(jvmTarget);
                                jargs.add("-target"); jargs.add(jvmTarget);
                                jargs.add("-proc:none");
                                jargs.add("-nowarn");
                                jargs.add("-d"); jargs.add(destDir.toString());
                                jargs.add("-classpath"); jargs.add(cp);
                                for (int i = 3; i < lines.size(); i++) jargs.add(lines.get(i));

                                ByteArrayOutputStream errBuf = new ByteArrayOutputStream();
                                int rc = javac.run(null, errBuf, errBuf, jargs.toArray(new String[0]));
                                long ms = (System.nanoTime() - t0) / 1_000_000L;
                                out.println("CODE=" + rc + " MS=" + ms);
                                if (rc != 0) {
                                    int shown = 0;
                                    for (String el : errBuf.toString(StandardCharsets.UTF_8).trim().split("\r?\n")) {
                                        out.println("LOG:" + el);
                                        if (++shown >= 30) break;
                                    }
                                }
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("D8")) {
                        try {
                            int minApi = 21;
                            String mode = "INTERMEDIATE"; // INTERMEDIATE | PER_CLASS | MERGE
                            Path outPath = null;
                            List<Path> libs = new ArrayList<>();
                            List<Path> progs = new ArrayList<>();
                            List<Path> cps = new ArrayList<>();
                            boolean includeZipsInDir = false;
                            for (String l : lines) {
                                if (l.startsWith("MODE=")) mode = l.substring(5);
                            }
                            includeZipsInDir = mode.equals("MERGE");
                            for (String l : lines) {
                                if (l.startsWith("MIN_API=")) minApi = Integer.parseInt(l.substring(8));
                                else if (l.startsWith("OUT=")) outPath = Paths.get(l.substring(4));
                                else if (l.startsWith("LIB=")) libs.add(Paths.get(l.substring(4)));
                                else if (l.startsWith("PROG=")) collectProgramInputs(Paths.get(l.substring(5)), includeZipsInDir, progs);
                                else if (l.startsWith("CP=")) {
                                    Path p = Paths.get(l.substring(3));
                                    if (Files.exists(p)) cps.add(p);
                                }
                            }
                            if (outPath == null) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:D8 requires OUT=");
                            } else if (progs.isEmpty()) {
                                out.println("CODE=0 MS=0 PROG_FILES=0");
                            } else {
                                if (outPath.toString().endsWith(".zip")) {
                                    if (outPath.getParent() != null) Files.createDirectories(outPath.getParent());
                                } else {
                                    Files.createDirectories(outPath);
                                }
                                OutputMode outMode = mode.equals("PER_CLASS")
                                        ? OutputMode.DexFilePerClassFile
                                        : OutputMode.DexIndexed;
                                List<String> d8Errors = new ArrayList<>();
                                DiagnosticsHandler d8Diag = new DiagnosticsHandler() {
                                    @Override public void error(Diagnostic error) {
                                        if (d8Errors.size() < 20) d8Errors.add(error.getDiagnosticMessage());
                                    }
                                };
                                D8Command.Builder b = D8Command.builder(d8Diag)
                                        .setMinApiLevel(minApi)
                                        .setIntermediate(!mode.equals("MERGE"))
                                        .setOutput(outPath, outMode);
                                for (Path l : libs) if (Files.isRegularFile(l)) b.addLibraryFiles(l);
                                for (Path p : progs) {
                                    String fn = p.getFileName().toString();
                                    if (!mode.equals("MERGE") && Files.isRegularFile(p) && fn.endsWith(".jar") && !fn.equals("R.jar")) {
                                        // Strip duplicate R.class / R$*.class from library/submodule JARs (app's R.jar provides them)
                                        try (ZipFile zf = new ZipFile(p.toFile())) {
                                            Enumeration<? extends ZipEntry> en = zf.entries();
                                            while (en.hasMoreElements()) {
                                                ZipEntry ze = en.nextElement();
                                                String zname = ze.getName();
                                                if (ze.isDirectory() || !zname.endsWith(".class") || zname.startsWith("META-INF/versions/")) continue;
                                                String base = zname.contains("/") ? zname.substring(zname.lastIndexOf('/') + 1) : zname;
                                                if (base.equals("module-info.class") || base.equals("R.class") || base.startsWith("R$")) continue;
                                                try (InputStream is = zf.getInputStream(ze)) {
                                                    b.addClassProgramData(is.readAllBytes(), Origin.unknown());
                                                }
                                            }
                                        }
                                    } else {
                                        b.addProgramFiles(p);
                                    }
                                }
                                for (Path c : cps) {
                                    if (Files.isRegularFile(c) && c.toString().endsWith(".jar")) b.addClasspathFiles(c);
                                }
                                try {
                                    D8.run(b.build());
                                } catch (Throwable d8t) {
                                    boolean isGlobalSynth = d8Errors.stream().anyMatch(s -> s.contains("global synthetic"));
                                    boolean isCpDup = d8Errors.stream().anyMatch(s -> s.contains("Classpath type already present"));
                                    if (mode.equals("INTERMEDIATE") && (isGlobalSynth || isCpDup)) {
                                        // Retry standalone JAR with setIntermediate(false) for global synthetics
                                        // or without conflicting CP JARs for legacy duplicate classpath types (e.g. org.apache.http)
                                        d8Errors.clear();
                                        D8Command.Builder retry = D8Command.builder(d8Diag)
                                                .setMinApiLevel(minApi)
                                                .setIntermediate(!isGlobalSynth)
                                                .setOutput(outPath, outMode);
                                        for (Path l : libs) if (Files.isRegularFile(l)) retry.addLibraryFiles(l);
                                        for (Path p : progs) {
                                            String fn = p.getFileName().toString();
                                            if (Files.isRegularFile(p) && fn.endsWith(".jar") && !fn.equals("R.jar")) {
                                                try (ZipFile zf = new ZipFile(p.toFile())) {
                                                    Enumeration<? extends ZipEntry> en = zf.entries();
                                                    while (en.hasMoreElements()) {
                                                        ZipEntry ze = en.nextElement();
                                                        String zname = ze.getName();
                                                        if (ze.isDirectory() || !zname.endsWith(".class") || zname.startsWith("META-INF/versions/")) continue;
                                                        String base = zname.contains("/") ? zname.substring(zname.lastIndexOf('/') + 1) : zname;
                                                        if (base.equals("module-info.class") || base.equals("R.class") || base.startsWith("R$")) continue;
                                                        try (InputStream is = zf.getInputStream(ze)) {
                                                            retry.addClassProgramData(is.readAllBytes(), Origin.unknown());
                                                        }
                                                    }
                                                }
                                            } else {
                                                retry.addProgramFiles(p);
                                            }
                                        }
                                        if (!isCpDup) {
                                            for (Path c : cps) {
                                                if (Files.isRegularFile(c) && c.toString().endsWith(".jar")) retry.addClasspathFiles(c);
                                            }
                                        }
                                        try {
                                            D8.run(retry.build());
                                        } catch (Throwable retryT) {
                                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                                            out.println("CODE=1 MS=" + ms);
                                            for (String de : d8Errors) out.println("LOG:D8: " + de);
                                            out.println("LOG:" + retryT.toString());
                                            out.println("DONE");
                                            return;
                                        }
                                    } else {
                                        long ms = (System.nanoTime() - t0) / 1_000_000L;
                                        out.println("CODE=1 MS=" + ms);
                                        for (String de : d8Errors) out.println("LOG:D8: " + de);
                                        out.println("LOG:" + d8t.toString());
                                        out.println("DONE");
                                        return;
                                    }
                                }
                                long ms = (System.nanoTime() - t0) / 1_000_000L;
                                out.println("CODE=0 MS=" + ms + " PROG_FILES=" + progs.size());
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("PACKAGE_APK")) {
                        try {
                            Path resAp = null, outApk = null;
                            String abi = "arm64-v8a";
                            boolean compressDex = false;
                            List<Path> dexDirs = new ArrayList<>();
                            List<Path> soDirs = new ArrayList<>();
                            List<Path> assetsDirs = new ArrayList<>();
                            List<Path> javaResJars = new ArrayList<>();
                            for (String l : lines) {
                                if (l.startsWith("RES=")) resAp = Paths.get(l.substring(4));
                                else if (l.startsWith("DEX_DIR=")) dexDirs.add(Paths.get(l.substring(8)));
                                else if (l.startsWith("OUT=")) outApk = Paths.get(l.substring(4));
                                else if (l.startsWith("ABI=")) abi = l.substring(4);
                                else if (l.equals("COMPRESS_DEX=1")) compressDex = true;
                                else if (l.startsWith("SO_DIR=")) soDirs.add(Paths.get(l.substring(7)));
                                else if (l.startsWith("ASSETS_DIR=")) assetsDirs.add(Paths.get(l.substring(11)));
                                else if (l.startsWith("JAVA_RES_JAR=")) javaResJars.add(Paths.get(l.substring(13)));
                            }
                            if (resAp == null || outApk == null) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:PACKAGE_APK requires RES= and OUT=");
                            } else {
                                packageApk(resAp, dexDirs, soDirs, abi, assetsDirs, javaResJars, outApk, compressDex);
                                long ms = (System.nanoTime() - t0) / 1_000_000L;
                                out.println("CODE=0 MS=" + ms);
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("SIGN_APK")) {
                        try {
                            String ks = null, ksPass = "pass:android", keyPass = "pass:android", inApk = null, outApk = null, minSdkStr = null;
                            for (String l : lines) {
                                if (l.startsWith("KS=")) ks = l.substring(3);
                                else if (l.startsWith("KS_PASS=")) ksPass = l.substring(8);
                                else if (l.startsWith("KEY_PASS=")) keyPass = l.substring(9);
                                else if (l.startsWith("IN=")) inApk = l.substring(3);
                                else if (l.startsWith("OUT=")) outApk = l.substring(4);
                                else if (l.startsWith("MIN_SDK=")) minSdkStr = l.substring(8);
                            }
                            if (ks == null || inApk == null || outApk == null) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:SIGN_APK requires KS=, IN=, OUT=");
                            } else {
                                Class<?> tool = Class.forName("com.android.apksigner.ApkSignerTool");
                                List<String> sargsList = new ArrayList<>(Arrays.asList(
                                        "sign", "--ks", ks, "--ks-pass", ksPass, "--key-pass", keyPass
                                ));
                                if (minSdkStr != null && !minSdkStr.isEmpty()) {
                                    sargsList.add("--min-sdk-version");
                                    sargsList.add(minSdkStr);
                                    try {
                                        if (Integer.parseInt(minSdkStr) >= 24) {
                                            // Android 7.0+ verifies v2/v3 signatures; skipping v1 avoids hashing every entry in the APK
                                            sargsList.add("--v1-signing-enabled");
                                            sargsList.add("false");
                                        }
                                    } catch (NumberFormatException ignored) {}
                                }
                                sargsList.add("--out");
                                sargsList.add(outApk);
                                sargsList.add(inApk);
                                String[] sargs = sargsList.toArray(new String[0]);
                                tool.getMethod("main", String[].class).invoke(null, (Object) sargs);
                                long ms = (System.nanoTime() - t0) / 1_000_000L;
                                out.println("CODE=0 MS=" + ms);
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            Throwable cause = (t instanceof java.lang.reflect.InvocationTargetException && t.getCause() != null)
                                    ? t.getCause() : t;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + cause.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("UNPACK_AAR")) {
                        try {
                            Path aar = null, outJar = null;
                            boolean synthR = false;
                            for (String l : lines) {
                                if (l.startsWith("AAR=")) aar = Paths.get(l.substring(4));
                                else if (l.startsWith("OUT=")) outJar = Paths.get(l.substring(4));
                                else if (l.equals("SYNTH_R=1")) synthR = true;
                            }
                            if (aar == null || outJar == null || !Files.isRegularFile(aar)) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:UNPACK_AAR requires valid AAR= and OUT=");
                            } else {
                                boolean found = AarUnpacker.unpack(aar, outJar, synthR);
                                long ms = (System.nanoTime() - t0) / 1_000_000L;
                                out.println("CODE=" + (found ? 0 : 1) + " MS=" + ms);
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("R8")) {
                        try {
                            int minApi = 26;
                            String mode = "DEX"; // DEX | CLASSFILE
                            Path outPath = null;
                            List<Path> libs = new ArrayList<>();
                            List<Path> progs = new ArrayList<>();
                            List<Path> pgConfs = new ArrayList<>();
                            for (String l : lines) {
                                if (l.startsWith("MIN_API=")) minApi = Integer.parseInt(l.substring(8));
                                else if (l.startsWith("MODE=")) mode = l.substring(5);
                                else if (l.startsWith("OUT=")) outPath = Paths.get(l.substring(4));
                                else if (l.startsWith("LIB=")) libs.add(Paths.get(l.substring(4)));
                                else if (l.startsWith("PROG=")) collectProgramInputs(Paths.get(l.substring(5)), false, progs);
                                else if (l.startsWith("PG_CONF=")) {
                                    Path p = Paths.get(l.substring(8));
                                    if (Files.isRegularFile(p)) pgConfs.add(p);
                                }
                            }
                            if (outPath == null || progs.isEmpty()) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:R8 requires OUT= and at least 1 PROG=");
                            } else {
                                if (outPath.toString().endsWith(".jar") || outPath.toString().endsWith(".zip")) {
                                    if (outPath.getParent() != null) Files.createDirectories(outPath.getParent());
                                } else {
                                    Files.createDirectories(outPath);
                                }
                                OutputMode outMode = mode.equals("CLASSFILE") ? OutputMode.ClassFile : OutputMode.DexIndexed;
                                List<String> r8Errors = new ArrayList<>();
                                DiagnosticsHandler diag = new DiagnosticsHandler() {
                                    @Override public void error(Diagnostic error) {
                                        if (r8Errors.size() < 25) r8Errors.add(error.getDiagnosticMessage());
                                    }
                                };
                                R8Command.Builder b = R8Command.builder(diag)
                                        .setOutput(outPath, outMode);
                                if (!mode.equals("CLASSFILE")) b.setMinApiLevel(minApi);
                                for (Path l : libs) if (Files.exists(l)) b.addLibraryFiles(l);
                                for (Path p : progs) b.addProgramFiles(p);
                                if (!pgConfs.isEmpty()) b.addProguardConfigurationFiles(pgConfs);
                                try {
                                    R8.run(b.build());
                                    long ms = (System.nanoTime() - t0) / 1_000_000L;
                                    out.println("CODE=0 MS=" + ms + " PROG_FILES=" + progs.size());
                                } catch (Throwable r8t) {
                                    long ms = (System.nanoTime() - t0) / 1_000_000L;
                                    out.println("CODE=1 MS=" + ms);
                                    for (String re : r8Errors) out.println("LOG:R8: " + re);
                                    out.println("LOG:" + r8t.toString());
                                }
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("CHECK_LINKAGE")) {
                        try {
                            List<Path> scanDirs = new ArrayList<>();
                            List<Path> cpEntries = new ArrayList<>();
                            List<String> prefixes = new ArrayList<>();
                            for (String l : lines) {
                                if (l.startsWith("SCAN=")) scanDirs.add(Paths.get(l.substring(5)));
                                else if (l.startsWith("CP=")) cpEntries.add(Paths.get(l.substring(3)));
                                else if (l.startsWith("PREFIX=")) prefixes.add(l.substring(7));
                            }
                            if (prefixes.isEmpty()) {
                                prefixes.add("android/");
                                prefixes.add("androidx/");
                            }
                            Set<String> provided = new HashSet<>();
                            for (Path sd : scanDirs) collectProvidedClasses(sd, provided);
                            for (Path cp : cpEntries) collectProvidedClasses(cp, provided);

                            Map<String, String> missing = new TreeMap<>();
                            int scanned = 0;
                            for (Path sd : scanDirs) {
                                if (!Files.isDirectory(sd)) continue;
                                try (var stream = Files.walk(sd, FileVisitOption.FOLLOW_LINKS)) {
                                    List<Path> clsFiles = stream.filter(p -> Files.isRegularFile(p) && p.toString().endsWith(".class")).toList();
                                    for (Path cf : clsFiles) {
                                        scanned++;
                                        String owner = sd.relativize(cf).toString().replace('\\', '/');
                                        for (String ref : readReferencedClasses(Files.readAllBytes(cf))) {
                                            boolean match = false;
                                            for (String pref : prefixes) {
                                                if (ref.startsWith(pref)) { match = true; break; }
                                            }
                                            if (match && !provided.contains(ref)) {
                                                missing.putIfAbsent(ref, owner);
                                            }
                                        }
                                    }
                                }
                            }
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=" + (missing.isEmpty() ? 0 : 1) + " MS=" + ms + " SCANNED=" + scanned + " MISSING=" + missing.size());
                            int shown = 0;
                            for (var e : missing.entrySet()) {
                                out.println("LOG:MISSING " + e.getKey() + " (referenced by " + e.getValue() + ")");
                                if (++shown >= 40) break;
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("PACKAGE_DESKTOP")) {
                        try {
                            Path distDir = null, outZip = null;
                            boolean stripSqlite = false;
                            String keepOs = "Windows";
                            List<Path> classDirs = new ArrayList<>();
                            List<Path> firstJars = new ArrayList<>();
                            List<Path> jars = new ArrayList<>();
                            for (String l : lines) {
                                if (l.startsWith("DIST=")) distDir = Paths.get(l.substring(5));
                                else if (l.startsWith("ZIP=")) outZip = Paths.get(l.substring(4));
                                else if (l.equals("STRIP_SQLITE=1")) stripSqlite = true;
                                else if (l.startsWith("KEEP_OS=")) keepOs = l.substring(8);
                                else if (l.startsWith("CLASSES=")) classDirs.add(Paths.get(l.substring(8)));
                                else if (l.startsWith("FIRST_JAR=")) firstJars.add(Paths.get(l.substring(10)));
                                else if (l.startsWith("JAR=")) jars.add(Paths.get(l.substring(4)));
                            }
                            if (distDir == null) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:PACKAGE_DESKTOP requires DIST=");
                            } else {
                                Path libFirstDir = distDir.resolve("lib-first");
                                Path libDir = distDir.resolve("lib");
                                Files.createDirectories(libFirstDir);
                                Files.createDirectories(libDir);
                                // Pack compiled classes + resource dirs into lib-first/app-classes.jar atomically (BEST_SPEED)
                                if (!classDirs.isEmpty()) {
                                    Path appJar = libFirstDir.resolve("app-classes.jar");
                                    Path appJarTmp = libFirstDir.resolve("app-classes.jar.tmp");
                                    Set<String> seen = new HashSet<>();
                                    Map<String, LinkedHashSet<String>> services = new LinkedHashMap<>();
                                    try {
                                        try (ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(appJarTmp), 1 << 20))) {
                                            zos.setLevel(Deflater.BEST_SPEED);
                                            for (Path cd : classDirs) {
                                                if (!Files.isDirectory(cd)) continue;
                                                try (var stream = Files.walk(cd)) {
                                                    stream.filter(Files::isRegularFile).forEach(f -> {
                                                        try {
                                                            String rel = cd.relativize(f).toString().replace('\\', '/');
                                                            if (rel.startsWith("META-INF/services/") && !rel.endsWith("/")) {
                                                                LinkedHashSet<String> linesSet = services.computeIfAbsent(rel, k -> new LinkedHashSet<>());
                                                                for (String sl : Files.readAllLines(f)) {
                                                                    String trimmed = sl.trim();
                                                                    if (!trimmed.isEmpty() && !trimmed.startsWith("#")) linesSet.add(trimmed);
                                                                }
                                                                return;
                                                            }
                                                            if (!seen.add(rel)) return;
                                                            zos.putNextEntry(new ZipEntry(rel));
                                                            zos.write(Files.readAllBytes(f));
                                                            zos.closeEntry();
                                                        } catch (IOException ex) {
                                                            throw new UncheckedIOException(ex);
                                                        }
                                                    });
                                                }
                                            }
                                            for (var se : services.entrySet()) {
                                                zos.putNextEntry(new ZipEntry(se.getKey()));
                                                StringBuilder sb = new StringBuilder();
                                                for (String impl : se.getValue()) sb.append(impl).append('\n');
                                                zos.write(sb.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
                                                zos.closeEntry();
                                            }
                                        }
                                        Files.move(appJarTmp, appJar, StandardCopyOption.REPLACE_EXISTING);
                                    } catch (Throwable ex) {
                                        Files.deleteIfExists(appJarTmp);
                                        throw ex;
                                    }
                                }
                                int copied = 0;
                                Set<String> expectedFirstJars = new HashSet<>();
                                expectedFirstJars.add("app-classes.jar");
                                for (Path j : firstJars) {
                                    if (!Files.isRegularFile(j)) continue;
                                    String fn = j.getFileName().toString();
                                    expectedFirstJars.add(fn);
                                    Path dst = libFirstDir.resolve(fn);
                                    if (!Files.isRegularFile(dst) || Files.size(dst) != Files.size(j) ||
                                        !Files.getLastModifiedTime(dst).equals(Files.getLastModifiedTime(j))) {
                                        Files.copy(j, dst, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.COPY_ATTRIBUTES);
                                        copied++;
                                    }
                                }
                                try (var firstStream = Files.list(libFirstDir)) {
                                    firstStream.filter(p -> Files.isRegularFile(p) && p.getFileName().toString().endsWith(".jar"))
                                        .forEach(p -> {
                                            if (!expectedFirstJars.contains(p.getFileName().toString())) {
                                                try { Files.deleteIfExists(p); } catch (IOException ignored) {}
                                            }
                                        });
                                }
                                Set<String> expectedJars = new HashSet<>();
                                for (Path j : jars) {
                                    if (!Files.isRegularFile(j)) continue;
                                    String fn = j.getFileName().toString();
                                    if (expectedFirstJars.contains(fn)) continue;
                                    expectedJars.add(fn);
                                    Path dst = libDir.resolve(fn);
                                    if (stripSqlite && fn.startsWith("sqlite-jdbc") && fn.endsWith(".jar")) {
                                        if (!Files.isRegularFile(dst) || Files.getLastModifiedTime(dst).compareTo(Files.getLastModifiedTime(j)) < 0) {
                                            copyJarStrippingNatives(j, dst, keepOs);
                                            copied++;
                                        }
                                    } else {
                                        if (!Files.isRegularFile(dst) || Files.size(dst) != Files.size(j) ||
                                            !Files.getLastModifiedTime(dst).equals(Files.getLastModifiedTime(j))) {
                                            Files.copy(j, dst, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.COPY_ATTRIBUTES);
                                            copied++;
                                        }
                                    }
                                }
                                // Remove stale/shadowed JARs from dist/lib that are no longer on runtimeClasspath
                                try (var libStream = Files.list(libDir)) {
                                    libStream.filter(p -> Files.isRegularFile(p) && p.getFileName().toString().endsWith(".jar"))
                                        .forEach(p -> {
                                            if (!expectedJars.contains(p.getFileName().toString())) {
                                                try { Files.deleteIfExists(p); } catch (IOException ignored) {}
                                            }
                                        });
                                }
                                if (outZip != null) {
                                    Path outZipTmp = outZip.resolveSibling(outZip.getFileName().toString() + ".tmp");
                                    try {
                                        zipDirectory(distDir, outZipTmp);
                                        Files.move(outZipTmp, outZip, StandardCopyOption.REPLACE_EXISTING);
                                    } catch (Throwable ex) {
                                        Files.deleteIfExists(outZipTmp);
                                        throw ex;
                                    }
                                }
                                long ms = (System.nanoTime() - t0) / 1_000_000L;
                                out.println("CODE=0 MS=" + ms + " JARS=" + copied);
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("RUN_TASK")) {
                        try {
                            String clsName = "", methodName = "";
                            List<Path> cp = new ArrayList<>();
                            List<String> posArgs = new ArrayList<>();
                            Map<String, String> props = new LinkedHashMap<>();
                            for (String l : lines) {
                                if (l.startsWith("CLASS=")) clsName = l.substring(6).trim();
                                else if (l.startsWith("METHOD=")) methodName = l.substring(7).trim();
                                else if (l.startsWith("CP=")) cp.add(Paths.get(l.substring(3)));
                                else if (l.startsWith("ARG=")) posArgs.add(l.substring(4));
                                else if (l.startsWith("PROP=")) {
                                    String kv = l.substring(5);
                                    int eq = kv.indexOf('=');
                                    if (eq > 0) props.put(kv.substring(0, eq), kv.substring(eq + 1));
                                }
                            }
                            GradleTaskRunner.Result tr = GradleTaskRunner.runTask(cp, clsName, methodName, posArgs, props);
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=" + tr.code + " MS=" + ms + " " + tr.summary);
                            for (String lg : tr.logs) out.println("LOG:" + lg);
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("EXTRACT_ZIP")) {
                        try {
                            Path archive = null, outDir = null;
                            List<String> includes = new ArrayList<>(), excludes = new ArrayList<>();
                            boolean flatten = false;
                            String renRegex = "", renRepl = "";
                            for (String l : lines) {
                                if (l.startsWith("ARCHIVE=")) archive = Paths.get(l.substring(8));
                                else if (l.startsWith("OUT=")) outDir = Paths.get(l.substring(4));
                                else if (l.startsWith("INCLUDE=")) includes.add(l.substring(8));
                                else if (l.startsWith("EXCLUDE=")) excludes.add(l.substring(8));
                                else if (l.equals("FLATTEN=1")) flatten = true;
                                else if (l.startsWith("RENAME=")) {
                                    String rv = l.substring(7);
                                    int bar = rv.indexOf('|');
                                    if (bar > 0) { renRegex = rv.substring(0, bar); renRepl = rv.substring(bar + 1); }
                                }
                            }
                            int cnt = ArchiveOps.extractZip(archive, outDir, includes, excludes, flatten, renRegex, renRepl);
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=" + (cnt >= 0 ? 0 : 1) + " MS=" + ms + " FILES=" + Math.max(0, cnt));
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("REPACK_JAR")) {
                        try {
                            Path inJar = null, outJar = null;
                            List<String> excludes = new ArrayList<>();
                            for (String l : lines) {
                                if (l.startsWith("IN=")) inJar = Paths.get(l.substring(3));
                                else if (l.startsWith("OUT=")) outJar = Paths.get(l.substring(4));
                                else if (l.startsWith("EXCLUDE=")) excludes.add(l.substring(8));
                            }
                            int kept = ArchiveOps.repackJar(inJar, outJar, excludes);
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=" + (kept >= 0 ? 0 : 1) + " MS=" + ms + " ENTRIES=" + Math.max(0, kept));
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("RUN_MANAGED_TASK")) {
                        try {
                            Path spinelHome = null;
                            boolean offline = false;
                            String clsName = "", methodName = "";
                            List<String> repos = new ArrayList<>();
                            List<Path> srcDirs = new ArrayList<>();
                            List<Path> cp = new ArrayList<>();
                            List<String> deps = new ArrayList<>();
                            Map<String, List<String>> props = new LinkedHashMap<>();
                            for (String l : lines) {
                                if (l.startsWith("SPINEL_HOME=")) spinelHome = Paths.get(l.substring(12));
                                else if (l.equals("OFFLINE=1")) offline = true;
                                else if (l.startsWith("CLASS=")) clsName = l.substring(6).trim();
                                else if (l.startsWith("METHOD=")) methodName = l.substring(7).trim();
                                else if (l.startsWith("REPO=")) repos.add(l.substring(5).trim());
                                else if (l.startsWith("SRC_DIR=")) srcDirs.add(Paths.get(l.substring(8)));
                                else if (l.startsWith("CP=")) cp.add(Paths.get(l.substring(3)));
                                else if (l.startsWith("DEP=")) deps.add(l.substring(4).trim());
                                else if (l.startsWith("PROP=")) {
                                    String kv = l.substring(5);
                                    int eq = kv.indexOf('=');
                                    if (eq > 0) {
                                        String k = kv.substring(0, eq).trim();
                                        String v = kv.substring(eq + 1);
                                        props.computeIfAbsent(k, x -> new ArrayList<>()).add(v);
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
                            GradleTaskRunner.Result tr = ManagedTaskRunner.runManagedTask(
                                    spinelHome, repos, offline, srcDirs, cp, deps, clsName, methodName, props);
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=" + tr.code + " MS=" + ms + " " + tr.summary);
                            for (String lg : tr.logs) out.println("LOG:" + lg);
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("CODEGEN")) {
                        try {
                            String engine = "", pkg = "", clsName = "MR", target = "android", version = "";
                            Path spinelHome = null, inDir = null, outCommon = null, outTarget = null, outRes = null;
                            Path mainManifest = null, outManifest = null;
                            List<Path> libManifests = new ArrayList<>();
                            List<String> repos = new ArrayList<>();
                            List<String> extraArgs = new ArrayList<>();
                            Map<String, String> placeholders = new LinkedHashMap<>();
                            for (String l : lines) {
                                if (l.startsWith("ENGINE=")) engine = l.substring(7).trim();
                                else if (l.startsWith("SPINEL_HOME=")) spinelHome = Paths.get(l.substring(12));
                                else if (l.startsWith("PKG=")) pkg = l.substring(4).trim();
                                else if (l.startsWith("CLASS=")) clsName = l.substring(6).trim();
                                else if (l.startsWith("TARGET=")) target = l.substring(7).trim();
                                else if (l.startsWith("VERSION=")) version = l.substring(8).trim();
                                else if (l.startsWith("IN_DIR=")) inDir = Paths.get(l.substring(7));
                                else if (l.startsWith("OUT_COMMON=")) outCommon = Paths.get(l.substring(11));
                                else if (l.startsWith("OUT_TARGET=")) outTarget = Paths.get(l.substring(11));
                                else if (l.startsWith("OUT_RES=")) outRes = Paths.get(l.substring(8));
                                else if (l.startsWith("MAIN_MANIFEST=")) mainManifest = Paths.get(l.substring(14));
                                else if (l.startsWith("LIB_MANIFEST=")) libManifests.add(Paths.get(l.substring(13)));
                                else if (l.startsWith("OUT_MANIFEST=")) outManifest = Paths.get(l.substring(13));
                                else if (l.startsWith("REPO=")) repos.add(l.substring(5).trim());
                                else if (l.startsWith("ARG=")) extraArgs.add(l.substring(4));
                                else if (l.startsWith("PLACEHOLDER=")) {
                                    String kv = l.substring(12);
                                    int eq = kv.indexOf('=');
                                    if (eq > 0) placeholders.put(kv.substring(0, eq), kv.substring(eq + 1));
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
                            CodegenRunner.Result cr;
                            if (engine.equals("MOKO_RES") && inDir != null && outCommon != null && outTarget != null) {
                                cr = CodegenRunner.runMokoResources(inDir, pkg, clsName, target, outCommon, outTarget, outRes);
                            } else if (engine.equals("MANIFEST_MERGE") && mainManifest != null && outManifest != null) {
                                cr = CodegenRunner.runManifestMerger(spinelHome, repos, version, mainManifest, libManifests, outManifest, placeholders);
                            } else if (engine.equals("COMPOSE_RES") && inDir != null && outCommon != null) {
                                cr = CodegenRunner.runComposeResources(spinelHome, repos, version, pkg, inDir, outCommon);
                            } else if (engine.equals("KSP")) {
                                cr = CodegenRunner.runKspStandalone(spinelHome, repos, version, extraArgs);
                            } else if (engine.equals("VIEW_BINDING") && inDir != null && outCommon != null) {
                                cr = CodegenRunner.runViewBinding(inDir, pkg, outCommon);
                            } else if (engine.equals("R_CLASS") && outCommon != null) {
                                List<Path> rDirs = new ArrayList<>();
                                if (inDir != null) rDirs.add(inDir);
                                List<Path> rTxts = new ArrayList<>();
                                List<Path> aarFiles = new ArrayList<>();
                                boolean emitAarR = true;
                                for (String a : extraArgs) {
                                    if (a.startsWith("RES_DIR=")) rDirs.add(Paths.get(a.substring(8)));
                                    else if (a.startsWith("R_TXT=")) rTxts.add(Paths.get(a.substring(6)));
                                    else if (a.startsWith("AAR=")) aarFiles.add(Paths.get(a.substring(4)));
                                    else if (a.startsWith("EMIT_AAR_R=")) emitAarR = !a.substring(11).equals("0");
                                }
                                cr = CodegenRunner.runRClass(rDirs, rTxts, aarFiles, pkg, outCommon, emitAarR);
                            } else if (engine.equals("SQLDELIGHT") && outCommon != null) {
                                String dialectCoord = "";
                                boolean offlineSq = false;
                                Path rootD = inDir;
                                List<Path> sqDirs = new ArrayList<>();
                                if (inDir != null) sqDirs.add(inDir);
                                for (String a : extraArgs) {
                                    if (a.startsWith("DIALECT=")) dialectCoord = a.substring(8).trim();
                                    else if (a.startsWith("SRC_DIR=")) sqDirs.add(Paths.get(a.substring(8)));
                                    else if (a.startsWith("ROOT_DIR=")) rootD = Paths.get(a.substring(9));
                                    else if (a.equals("OFFLINE=1")) offlineSq = true;
                                }
                                cr = SqlDelightRunner.run(spinelHome, repos, offlineSq, version, dialectCoord, clsName, pkg, rootD, sqDirs, outCommon);
                            } else {
                                cr = new CodegenRunner.Result(1, "Unsupported or incomplete CODEGEN request: " + engine);
                            }
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=" + cr.code + " MS=" + ms + " " + cr.summary);
                            for (String lg : cr.logs) out.println("LOG:" + lg);
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("PACK_CLASSES_JAR")) {
                        try {
                            Path srcDir = null, outJar = null;
                            for (String l : lines) {
                                if (l.startsWith("SRC_DIR=")) srcDir = Paths.get(l.substring(8));
                                else if (l.startsWith("OUT_JAR=")) outJar = Paths.get(l.substring(8));
                            }
                            if (srcDir == null || outJar == null || !Files.isDirectory(srcDir)) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:PACK_CLASSES_JAR requires valid SRC_DIR= and OUT_JAR=");
                            } else {
                                if (outJar.getParent() != null) Files.createDirectories(outJar.getParent());
                                Path tmpJar = outJar.resolveSibling(outJar.getFileName().toString() + ".tmp");
                                int[] count = {0};
                                byte[] buf = new byte[65536];
                                Set<String> seen = new HashSet<>();
                                final Path base = srcDir;
                                try {
                                    try (ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(tmpJar), 1 << 20))) {
                                        try (var stream = Files.walk(base)) {
                                            stream.filter(Files::isRegularFile).sorted().forEach(f -> {
                                                try {
                                                    String rel = base.relativize(f).toString().replace('\\', '/');
                                                    writeStoredFile(zos, rel, f, seen, buf);
                                                    count[0]++;
                                                } catch (IOException ex) {
                                                    throw new UncheckedIOException(ex);
                                                }
                                            });
                                        }
                                    }
                                    Files.move(tmpJar, outJar, StandardCopyOption.REPLACE_EXISTING);
                                } catch (Throwable ex) {
                                    Files.deleteIfExists(tmpJar);
                                    throw ex;
                                }
                                long ms = (System.nanoTime() - t0) / 1_000_000L;
                                out.println("CODE=0 MS=" + ms + " ENTRIES=" + count[0]);
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("RESOLVE_DEPS")) {
                        try {
                            Path spinelHome = null;
                            String platform = "jvm";
                            String scope = "compile";
                            boolean offline = false;
                            List<String> repos = new ArrayList<>();
                            List<MavenResolver.Coord> roots = new ArrayList<>();
                            Set<String> globalExclusions = new HashSet<>();
                            for (String l : lines) {
                                if (l.startsWith("SPINEL_HOME=")) spinelHome = Paths.get(l.substring(12));
                                else if (l.startsWith("PLATFORM=")) platform = l.substring(9).trim();
                                else if (l.startsWith("SCOPE=")) scope = l.substring(6).trim();
                                else if (l.equals("OFFLINE=1")) offline = true;
                                else if (l.startsWith("REPO=")) repos.add(l.substring(5).trim());
                                else if (l.startsWith("EXCL=")) globalExclusions.add(l.substring(5).trim());
                                else if (l.startsWith("DEP=") || l.startsWith("BOM=")) {
                                    boolean isPlat = l.startsWith("BOM=");
                                    String raw = l.substring(4).trim();
                                    String[] segs = raw.split(";");
                                    String coordPart = segs[0].trim();
                                    boolean transitive = true;
                                    Set<String> excls = new HashSet<>();
                                    for (int si = 1; si < segs.length; si++) {
                                        String seg = segs[si].trim();
                                        if (seg.equals("notrans")) transitive = false;
                                        else if (seg.startsWith("excl=")) excls.add(seg.substring(5).trim());
                                    }
                                    String ext = "";
                                    int at = coordPart.lastIndexOf('@');
                                    if (at > 0 && coordPart.indexOf(':', at) < 0) {
                                        ext = coordPart.substring(at + 1).trim();
                                        coordPart = coordPart.substring(0, at);
                                    }
                                    String[] parts = coordPart.split(":");
                                    if (parts.length >= 2) {
                                        String g = parts[0], a = parts[1];
                                        String v = parts.length >= 3 ? parts[2] : "";
                                        String cls = parts.length >= 4 ? parts[3] : "";
                                        roots.add(new MavenResolver.Coord(g, a, v, isPlat, false, transitive, ext, cls, excls));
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
                            String cacheKey = spinelHome.toAbsolutePath() + "|" + offline + "|" + String.join(",", repos);
                            final Path fHome = spinelHome;
                            final boolean fOffline = offline;
                            final List<String> fRepos = new ArrayList<>(repos);
                            MavenResolver resolver = resolverCache.computeIfAbsent(cacheKey, k -> new MavenResolver(fHome, fRepos, fOffline));
                            MavenResolver.ResolveResult r = resolver.resolve(roots, platform, scope, globalExclusions);
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=0 MS=" + ms
                                + " FILES=" + r.compileFiles.size()
                                + " GRADLE=" + r.reusedFromGradle
                                + " M2=" + r.reusedFromM2
                                + " SPINEL=" + r.reusedFromSpinel
                                + " DL=" + r.downloaded);
                            for (String f : r.compileFiles) out.println("FILE:" + f);
                            for (String w : r.warnings) out.println("LOG:WARN: " + w);
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("RESOLVE_ANDROID_STUBS")) {
                        try {
                            Path androidJar = null, outJar = null;
                            List<Path> appClassDirs = new ArrayList<>();
                            List<Path> shimClassDirs = new ArrayList<>();
                            List<Path> libJars = new ArrayList<>();
                            List<String> prefixes = new ArrayList<>();
                            int maxDepth = 4;
                            boolean logStubCalls = false;
                            for (String l : lines) {
                                if (l.startsWith("ANDROID_JAR=")) androidJar = Paths.get(l.substring(12));
                                else if (l.startsWith("OUT_JAR=")) outJar = Paths.get(l.substring(8));
                                else if (l.startsWith("APP_CLASSES=")) appClassDirs.add(Paths.get(l.substring(12)));
                                else if (l.startsWith("SHIM_CLASSES=")) shimClassDirs.add(Paths.get(l.substring(13)));
                                else if (l.startsWith("LIB_JAR=")) libJars.add(Paths.get(l.substring(8)));
                                else if (l.startsWith("PREFIX=")) prefixes.add(l.substring(7));
                                else if (l.startsWith("DEPTH=")) maxDepth = Integer.parseInt(l.substring(6).trim());
                                else if (l.equals("LOG_STUB_CALLS=1")) logStubCalls = true;
                            }
                            if (androidJar == null || outJar == null) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:RESOLVE_ANDROID_STUBS requires ANDROID_JAR= and OUT_JAR=");
                            } else {
                                AndroidStubResolver.Result r = AndroidStubResolver.resolve(
                                    androidJar, outJar, appClassDirs, shimClassDirs, libJars, prefixes, maxDepth, logStubCalls
                                );
                                long ms = (System.nanoTime() - t0) / 1_000_000L;
                                out.println("CODE=0 MS=" + ms
                                    + " EXTRACTED=" + r.extractedClasses
                                    + " GRAFTED=" + r.graftedClasses
                                    + " METHODS=" + r.graftedMethods
                                    + " FIELDS=" + r.graftedFields
                                    + " SHIMS=" + r.copiedShimEntries);
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else if (cmd.equals("GRAFT_COMPILE_SHIMS")) {
                        try {
                            Path androidJar = null, shimDir = null, outDir = null, androidOnlyJar = null;
                            List<String> prefixes = new ArrayList<>();
                            for (String l : lines) {
                                if (l.startsWith("ANDROID_JAR=")) androidJar = Paths.get(l.substring(12));
                                else if (l.startsWith("SHIM_DIR=")) shimDir = Paths.get(l.substring(9));
                                else if (l.startsWith("OUT_DIR=")) outDir = Paths.get(l.substring(8));
                                else if (l.startsWith("ANDROID_ONLY_JAR=")) androidOnlyJar = Paths.get(l.substring(17));
                                else if (l.startsWith("PREFIX=")) prefixes.add(l.substring(7));
                            }
                            if (androidJar == null) {
                                out.println("CODE=1 MS=0");
                                out.println("LOG:GRAFT_COMPILE_SHIMS requires ANDROID_JAR=");
                            } else {
                                AndroidStubResolver.Result r = AndroidStubResolver.graftCompileShims(
                                    androidJar, shimDir, outDir, androidOnlyJar, prefixes
                                );
                                long ms = (System.nanoTime() - t0) / 1_000_000L;
                                out.println("CODE=0 MS=" + ms
                                    + " EXTRACTED=" + r.extractedClasses
                                    + " GRAFTED=" + r.graftedClasses
                                    + " METHODS=" + r.graftedMethods
                                    + " FIELDS=" + r.graftedFields
                                    + " SHIMS=" + r.copiedShimEntries);
                            }
                        } catch (Throwable t) {
                            long ms = (System.nanoTime() - t0) / 1_000_000L;
                            out.println("CODE=1 MS=" + ms);
                            out.println("LOG:" + t.toString());
                        }
                        out.println("DONE");
                    } else {
                        out.println("CODE=1 MS=0");
                        out.println("LOG:Unknown command: " + cmd);
                        out.println("DONE");
                    }
                    lastActivityMs.set(System.currentTimeMillis());
                } catch (IOException ignored) {}
                });
            }
        } finally {
            pool.shutdown();
            try { pool.awaitTermination(5, TimeUnit.SECONDS); } catch (InterruptedException ignored) {}
        }
        if (!server.isClosed()) server.close();
    }

    private static List<Path> extractClasspathEntries(List<String> kargs) {
        List<Path> out = new ArrayList<>();
        for (int i = 0; i + 1 < kargs.size(); i++) {
            if (kargs.get(i).equals("-classpath") || kargs.get(i).equals("-cp")) {
                String cp = kargs.get(i + 1);
                for (String part : cp.split(java.util.regex.Pattern.quote(File.pathSeparator))) {
                    String t = part.trim();
                    if (t.isEmpty()) continue;
                    Path p = Paths.get(t);
                    if (Files.exists(p)) out.add(p);
                }
            }
        }
        return out;
    }

    private static String entryStatToken(Path p) {
        try {
            if (Files.isRegularFile(p)) {
                return p.toAbsolutePath().normalize() + "|" + Files.size(p) + "|" + Files.getLastModifiedTime(p).toMillis();
            } else if (Files.isDirectory(p)) {
                // Fast directory token: count + max mtime of .class files
                long[] stats = {0L, 0L};
                try (var s = Files.walk(p)) {
                    s.filter(Files::isRegularFile).forEach(f -> {
                        stats[0]++;
                        try {
                            long mt = Files.getLastModifiedTime(f).toMillis();
                            if (mt > stats[1]) stats[1] = mt;
                        } catch (IOException ignored) {}
                    });
                }
                return p.toAbsolutePath().normalize() + "|D|" + stats[0] + "|" + stats[1];
            }
        } catch (IOException ignored) {}
        return p.toAbsolutePath().normalize() + "|M";
    }

    private static String sha256Hex16(String input) {
        try {
            java.security.MessageDigest md = java.security.MessageDigest.getInstance("SHA-256");
            byte[] dig = md.digest(input.getBytes(StandardCharsets.UTF_8));
            StringBuilder sb = new StringBuilder(32);
            for (int i = 0; i < 16 && i < dig.length; i++) {
                sb.append(String.format("%02x", dig[i] & 0xff));
            }
            return sb.toString();
        } catch (Exception e) {
            return Integer.toHexString(input.hashCode());
        }
    }

    private static String computeClasspathStatSig(List<Path> cpEntries) {
        StringBuilder sb = new StringBuilder(cpEntries.size() * 64);
        for (Path p : cpEntries) {
            sb.append(entryStatToken(p)).append('\n');
        }
        return sha256Hex16(sb.toString());
    }
}
