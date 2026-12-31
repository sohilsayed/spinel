import org.jetbrains.org.objectweb.asm.ClassWriter;
import org.jetbrains.org.objectweb.asm.MethodVisitor;
import org.jetbrains.org.objectweb.asm.Opcodes;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;
import java.util.regex.*;
import java.util.zip.*;

/**
 * Unpacks an Android AAR into a plain JVM JAR (merging classes.jar + libs/*.jar).
 * When synthesizeR is true (for non-Android JVM/KMP modules consuming AARs),
 * synthesizes <pkg>/R.class + <pkg>/R$<type>.class bytecode directly from the AAR's
 * AndroidManifest.xml and R.txt using bundled ASM so library R references resolve at
 * both compile time and runtime.
 */
public final class AarUnpacker {
    private static final Pattern PKG_PATTERN = Pattern.compile("\\bpackage\\s*=\\s*\"([^\"]+)\"");

    private static final class RIntField {
        final String name;
        final int value;
        RIntField(String name, int value) { this.name = name; this.value = value; }
    }

    private static final class RIntArrayField {
        final String name;
        final int length;
        RIntArrayField(String name, int length) { this.name = name; this.length = length; }
    }

    private static final class RTypeSpec {
        final List<RIntField> intFields = new ArrayList<>();
        final List<RIntArrayField> arrayFields = new ArrayList<>();
    }

    public static boolean unpack(Path aar, Path outJar, boolean synthesizeR) throws IOException {
        if (aar == null || outJar == null || !Files.isRegularFile(aar)) return false;
        if (outJar.getParent() != null) Files.createDirectories(outJar.getParent());

        Path tmp = outJar.resolveSibling(outJar.getFileName().toString() + "." + Thread.currentThread().getId() + ".tmp");
        try (ZipFile zip = new ZipFile(aar.toFile())) {
            ZipEntry classes = zip.getEntry("classes.jar");
            List<ZipEntry> nestedJars = new ArrayList<>();
            Enumeration<? extends ZipEntry> all = zip.entries();
            while (all.hasMoreElements()) {
                ZipEntry ze = all.nextElement();
                String n = ze.getName();
                if (!ze.isDirectory() && n.startsWith("libs/") && n.endsWith(".jar")) {
                    nestedJars.add(ze);
                }
            }

            Map<String, RTypeSpec> rTypes = null;
            String pkg = null;
            if (synthesizeR) {
                ZipEntry manifest = zip.getEntry("AndroidManifest.xml");
                ZipEntry rTxt = zip.getEntry("R.txt");
                if (manifest != null && rTxt != null) {
                    pkg = readManifestPackage(zip, manifest);
                    if (pkg != null && !pkg.isEmpty()) {
                        rTypes = parseRTxt(zip, rTxt, pkg);
                    }
                }
            }

            boolean needSynthR = (rTypes != null && !rTypes.isEmpty());
            if (classes == null && nestedJars.isEmpty() && !needSynthR) {
                return false;
            }

            // Fast path: plain classes.jar with no nested libs/*.jar and no R synthesis
            if (classes != null && nestedJars.isEmpty() && !needSynthR) {
                try (InputStream is = zip.getInputStream(classes)) {
                    Files.copy(is, tmp, StandardCopyOption.REPLACE_EXISTING);
                }
                moveAtomic(tmp, outJar);
                return true;
            }

            Set<String> seen = new HashSet<>();
            try (ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(tmp), 1 << 16))) {
                if (classes != null) copyNestedJar(zip, classes, zos, seen);
                for (ZipEntry lj : nestedJars) copyNestedJar(zip, lj, zos, seen);

                if (needSynthR) {
                    String pkgInternal = pkg.replace('.', '/');
                    String rOuter = pkgInternal + "/R";
                    if (seen.add(rOuter + ".class")) {
                        zos.putNextEntry(new ZipEntry(rOuter + ".class"));
                        zos.write(generateROuter(rOuter, rTypes.keySet()));
                        zos.closeEntry();
                    }
                    for (Map.Entry<String, RTypeSpec> entry : rTypes.entrySet()) {
                        String innerName = rOuter + "$" + entry.getKey();
                        if (!seen.add(innerName + ".class")) continue;
                        zos.putNextEntry(new ZipEntry(innerName + ".class"));
                        zos.write(generateRInner(rOuter, innerName, entry.getKey(), entry.getValue()));
                        zos.closeEntry();
                    }
                }
            }
            moveAtomic(tmp, outJar);
            return true;
        } finally {
            try { Files.deleteIfExists(tmp); } catch (IOException ignored) {}
        }
    }

    private static void copyNestedJar(ZipFile zip, ZipEntry jarEntry, ZipOutputStream zos, Set<String> seen) throws IOException {
        byte[] buf = new byte[8192];
        try (ZipInputStream zis = new ZipInputStream(zip.getInputStream(jarEntry))) {
            ZipEntry e;
            while ((e = zis.getNextEntry()) != null) {
                String en = e.getName();
                if (!seen.add(en)) continue;
                zos.putNextEntry(new ZipEntry(en));
                if (!e.isDirectory()) {
                    int n;
                    while ((n = zis.read(buf)) > 0) zos.write(buf, 0, n);
                }
                zos.closeEntry();
            }
        }
    }

    private static void moveAtomic(Path tmp, Path dst) throws IOException {
        try {
            Files.move(tmp, dst, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
        } catch (IOException ex) {
            Files.move(tmp, dst, StandardCopyOption.REPLACE_EXISTING);
        }
    }

    private static String readManifestPackage(ZipFile zip, ZipEntry manifest) throws IOException {
        try (InputStream is = zip.getInputStream(manifest)) {
            String text = new String(is.readAllBytes(), StandardCharsets.UTF_8);
            Matcher m = PKG_PATTERN.matcher(text);
            return m.find() ? m.group(1).trim() : null;
        }
    }

    private static Map<String, RTypeSpec> parseRTxt(ZipFile zip, ZipEntry rTxt, String pkg) throws IOException {
        Map<String, RTypeSpec> types = new LinkedHashMap<>();
        int pkgHash = (pkg.hashCode() & 0x7F) | 0x01;
        int seq = 1;
        try (BufferedReader br = new BufferedReader(new InputStreamReader(zip.getInputStream(rTxt), StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                line = line.trim();
                if (line.isEmpty()) continue;
                if (line.startsWith("int[] ")) {
                    int s1 = line.indexOf(' ', 6);
                    if (s1 < 0) continue;
                    String type = line.substring(6, s1);
                    int s2 = line.indexOf(' ', s1 + 1);
                    if (s2 < 0) continue;
                    String fieldName = line.substring(s1 + 1, s2);
                    int lb = line.indexOf('{', s2);
                    int rb = line.lastIndexOf('}');
                    int count = 0;
                    if (lb >= 0 && rb > lb) {
                        String inner = line.substring(lb + 1, rb).trim();
                        if (!inner.isEmpty()) {
                            count = 1;
                            for (int i = 0; i < inner.length(); i++) {
                                if (inner.charAt(i) == ',') count++;
                            }
                        }
                    }
                    types.computeIfAbsent(type, k -> new RTypeSpec()).arrayFields.add(new RIntArrayField(fieldName, count));
                } else if (line.startsWith("int ")) {
                    String[] parts = line.split("\\s+");
                    if (parts.length < 4) continue;
                    String type = parts[1];
                    String fieldName = parts[2];
                    String rawVal = parts[3];
                    int val;
                    if ("styleable".equals(type)) {
                        try { val = Integer.decode(rawVal); } catch (NumberFormatException ex) { val = 0; }
                    } else {
                        int parsed = 0;
                        try { parsed = (int) Long.decode(rawVal).longValue(); } catch (NumberFormatException ignored) {}
                        val = (parsed != 0) ? parsed : (0x7f000000 | (pkgHash << 16) | (seq++ & 0xFFFF));
                    }
                    types.computeIfAbsent(type, k -> new RTypeSpec()).intFields.add(new RIntField(fieldName, val));
                }
            }
        }
        return types;
    }

    private static byte[] generateROuter(String rOuter, Set<String> innerTypes) {
        ClassWriter cw = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        cw.visit(Opcodes.V1_8, Opcodes.ACC_PUBLIC | Opcodes.ACC_FINAL | Opcodes.ACC_SUPER, rOuter, null, "java/lang/Object", null);
        for (String t : innerTypes) {
            cw.visitInnerClass(rOuter + "$" + t, rOuter, t, Opcodes.ACC_PUBLIC | Opcodes.ACC_STATIC | Opcodes.ACC_FINAL);
        }
        MethodVisitor init = cw.visitMethod(Opcodes.ACC_PRIVATE, "<init>", "()V", null, null);
        init.visitCode();
        init.visitVarInsn(Opcodes.ALOAD, 0);
        init.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/lang/Object", "<init>", "()V", false);
        init.visitInsn(Opcodes.RETURN);
        init.visitMaxs(0, 0);
        init.visitEnd();
        cw.visitEnd();
        return cw.toByteArray();
    }

    private static byte[] generateRInner(String rOuter, String innerName, String simpleName, RTypeSpec spec) {
        ClassWriter cw = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        cw.visit(Opcodes.V1_8, Opcodes.ACC_PUBLIC | Opcodes.ACC_FINAL | Opcodes.ACC_SUPER, innerName, null, "java/lang/Object", null);
        cw.visitInnerClass(innerName, rOuter, simpleName, Opcodes.ACC_PUBLIC | Opcodes.ACC_STATIC | Opcodes.ACC_FINAL);
        for (RIntField f : spec.intFields) {
            cw.visitField(Opcodes.ACC_PUBLIC | Opcodes.ACC_STATIC, f.name, "I", null, null).visitEnd();
        }
        for (RIntArrayField f : spec.arrayFields) {
            cw.visitField(Opcodes.ACC_PUBLIC | Opcodes.ACC_STATIC, f.name, "[I", null, null).visitEnd();
        }
        MethodVisitor init = cw.visitMethod(Opcodes.ACC_PRIVATE, "<init>", "()V", null, null);
        init.visitCode();
        init.visitVarInsn(Opcodes.ALOAD, 0);
        init.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/lang/Object", "<init>", "()V", false);
        init.visitInsn(Opcodes.RETURN);
        init.visitMaxs(0, 0);
        init.visitEnd();
        if (!spec.intFields.isEmpty() || !spec.arrayFields.isEmpty()) {
            MethodVisitor cl = cw.visitMethod(Opcodes.ACC_STATIC, "<clinit>", "()V", null, null);
            cl.visitCode();
            for (RIntField f : spec.intFields) {
                if (f.value != 0) {
                    pushInt(cl, f.value);
                    cl.visitFieldInsn(Opcodes.PUTSTATIC, innerName, f.name, "I");
                }
            }
            for (RIntArrayField f : spec.arrayFields) {
                pushInt(cl, f.length);
                cl.visitIntInsn(Opcodes.NEWARRAY, Opcodes.T_INT);
                cl.visitFieldInsn(Opcodes.PUTSTATIC, innerName, f.name, "[I");
            }
            cl.visitInsn(Opcodes.RETURN);
            cl.visitMaxs(0, 0);
            cl.visitEnd();
        }
        cw.visitEnd();
        return cw.toByteArray();
    }

    private static void pushInt(MethodVisitor mv, int v) {
        if (v >= -1 && v <= 5) mv.visitInsn(Opcodes.ICONST_0 + v);
        else if (v >= Byte.MIN_VALUE && v <= Byte.MAX_VALUE) mv.visitIntInsn(Opcodes.BIPUSH, v);
        else if (v >= Short.MIN_VALUE && v <= Short.MAX_VALUE) mv.visitIntInsn(Opcodes.SIPUSH, v);
        else mv.visitLdcInsn(v);
    }
}
