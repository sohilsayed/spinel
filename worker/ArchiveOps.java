import java.io.*;
import java.nio.file.*;
import java.util.*;
import java.util.regex.Pattern;
import java.util.zip.*;

/**
 * Generic archive utilities for SpinelWorker:
 *  - extractZip: unpacks a .zip/.aar/.jar into an output directory with optional
 *    Ant-glob include/exclude filters, flatten-to-filename, and regex rename.
 *  - repackJar: repacks a .jar/.zip excluding entries matching Ant-glob patterns.
 */
public final class ArchiveOps {

    public static int extractZip(
            Path archive,
            Path outDir,
            List<String> includes,
            List<String> excludes,
            boolean flatten,
            String renameRegex,
            String renameRepl
    ) throws IOException {
        if (archive == null || outDir == null || !Files.isRegularFile(archive)) return -1;
        Files.createDirectories(outDir);
        Pattern renPat = (renameRegex != null && !renameRegex.isEmpty()) ? Pattern.compile(renameRegex) : null;
        int extracted = 0;
        byte[] buf = new byte[32768];
        try (ZipFile zf = new ZipFile(archive.toFile())) {
            Enumeration<? extends ZipEntry> entries = zf.entries();
            while (entries.hasMoreElements()) {
                ZipEntry ze = entries.nextElement();
                if (ze.isDirectory()) continue;
                String rel = ze.getName().replace('\\', '/');
                while (rel.startsWith("/")) rel = rel.substring(1);
                if (!passesFilters(rel, includes, excludes)) continue;

                String outRel = rel;
                if (flatten) {
                    int sl = outRel.lastIndexOf('/');
                    if (sl >= 0) outRel = outRel.substring(sl + 1);
                }
                if (renPat != null) {
                    int sl = outRel.lastIndexOf('/');
                    String dirPart = (sl >= 0) ? outRel.substring(0, sl + 1) : "";
                    String fnPart = (sl >= 0) ? outRel.substring(sl + 1) : outRel;
                    outRel = dirPart + renPat.matcher(fnPart).replaceAll(renameRepl == null ? "" : renameRepl);
                }
                if (outRel.isEmpty()) continue;

                Path dst = outDir.resolve(outRel).normalize();
                if (!dst.startsWith(outDir.normalize())) continue; // ZipSlip guard
                if (dst.getParent() != null) Files.createDirectories(dst.getParent());
                try (InputStream is = zf.getInputStream(ze);
                     OutputStream os = new BufferedOutputStream(Files.newOutputStream(dst), 32768)) {
                    int n;
                    while ((n = is.read(buf)) > 0) os.write(buf, 0, n);
                }
                extracted++;
            }
        }
        return extracted;
    }

    public static int repackJar(Path inJar, Path outJar, List<String> excludes) throws IOException {
        if (inJar == null || outJar == null || !Files.isRegularFile(inJar)) return -1;
        if (outJar.getParent() != null) Files.createDirectories(outJar.getParent());
        Path tmp = outJar.resolveSibling(outJar.getFileName().toString() + "." + Thread.currentThread().getId() + ".tmp");
        int kept = 0;
        byte[] buf = new byte[32768];
        Set<String> seen = new HashSet<>();
        try {
            try (ZipFile zf = new ZipFile(inJar.toFile());
                 ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(Files.newOutputStream(tmp), 1 << 16))) {
                zos.setLevel(Deflater.BEST_SPEED);
                Enumeration<? extends ZipEntry> entries = zf.entries();
                while (entries.hasMoreElements()) {
                    ZipEntry ze = entries.nextElement();
                    String rel = ze.getName().replace('\\', '/');
                    if (rel.endsWith("/") && ze.isDirectory()) continue;
                    if (!passesFilters(rel, Collections.emptyList(), excludes)) continue;
                    if (!seen.add(rel)) continue;
                    zos.putNextEntry(new ZipEntry(rel));
                    try (InputStream is = zf.getInputStream(ze)) {
                        int n;
                        while ((n = is.read(buf)) > 0) zos.write(buf, 0, n);
                    }
                    zos.closeEntry();
                    kept++;
                }
            }
            Files.move(tmp, outJar, StandardCopyOption.REPLACE_EXISTING);
        } finally {
            try { Files.deleteIfExists(tmp); } catch (IOException ignored) {}
        }
        return kept;
    }

    private static boolean passesFilters(String rel, List<String> includes, List<String> excludes) {
        if (includes != null && !includes.isEmpty()) {
            boolean ok = false;
            for (String p : includes) {
                if (matchesGlob(rel, p)) { ok = true; break; }
            }
            if (!ok) return false;
        }
        if (excludes != null) {
            for (String p : excludes) {
                if (matchesGlob(rel, p)) return false;
            }
        }
        return true;
    }

    private static boolean matchesGlob(String s, String pat) {
        return matchRec(s, 0, pat.replace('\\', '/'), 0);
    }

    private static boolean matchRec(String s, int si, String p, int pi) {
        while (pi < p.length()) {
            if (pi + 1 < p.length() && p.charAt(pi) == '*' && p.charAt(pi + 1) == '*') {
                int np = pi + 2;
                if (np < p.length() && p.charAt(np) == '/') np++;
                if (np == p.length()) return true;
                for (int k = si; k <= s.length(); k++) {
                    if (matchRec(s, k, p, np)) return true;
                }
                return false;
            }
            if (p.charAt(pi) == '*') {
                int np = pi + 1;
                for (int k = si; k <= s.length(); k++) {
                    if (k > si && s.charAt(k - 1) == '/') break;
                    if (matchRec(s, k, p, np)) return true;
                }
                return false;
            }
            if (si >= s.length()) return false;
            if (p.charAt(pi) == '?' && s.charAt(si) != '/') { si++; pi++; continue; }
            if (p.charAt(pi) == s.charAt(si)) { si++; pi++; continue; }
            return false;
        }
        return si == s.length();
    }
}
