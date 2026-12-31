import org.jetbrains.org.objectweb.asm.*;

import javax.tools.JavaCompiler;
import javax.tools.ToolProvider;
import java.io.*;
import java.lang.annotation.Annotation;
import java.lang.reflect.*;
import java.lang.reflect.Proxy;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;

/**
 * Gradle-free compiler & in-process executor for custom buildSrc / includeBuild
 * abstract DefaultTask @TaskAction classes.
 *
 * Uses a tiny generated org.gradle.api stub set (8 property/task types + annotations),
 * ASM concrete subclass synthesis for abstract managed getters, and a single
 * java.lang.reflect.Proxy InvocationHandler backing RegularFileProperty, DirectoryProperty,
 * ConfigurableFileCollection, Property<T>, and ListProperty<T>.
 */
public final class ManagedTaskRunner {

    private static final String SHIM_VERSION = "v3";

    public static GradleTaskRunner.Result runManagedTask(
            Path spinelHome,
            List<String> repos,
            boolean offline,
            List<Path> sourceDirs,
            List<Path> extraClasspath,
            List<String> mavenDeps,
            String className,
            String methodName,
            Map<String, List<String>> propValues
    ) {
        if (className == null || className.isEmpty()) {
            return new GradleTaskRunner.Result(1, "RUN_MANAGED_TASK requires CLASS=");
        }
        try {
            Path shimDir = ensureGradleApiShimCompiled(spinelHome);
            List<Path> cp = new ArrayList<>();
            cp.add(shimDir);
            if (extraClasspath != null) {
                for (Path p : extraClasspath) {
                    if (p != null && Files.exists(p)) cp.add(p);
                }
            }
            if (mavenDeps != null && !mavenDeps.isEmpty()) {
                MavenResolver resolver = new MavenResolver(spinelHome, repos != null ? repos : Collections.emptyList(), offline);
                List<MavenResolver.Coord> roots = new ArrayList<>();
                for (String dep : mavenDeps) {
                    String[] parts = dep.split(":");
                    if (parts.length >= 3) roots.add(new MavenResolver.Coord(parts[0], parts[1], parts[2], false, Collections.emptySet()));
                }
                if (!roots.isEmpty()) {
                    MavenResolver.ResolveResult rr = resolver.resolve(roots, "jvm", "runtime");
                    for (String f : rr.compileFiles) {
                        Path fp = Paths.get(f);
                        if (Files.isRegularFile(fp)) cp.add(fp);
                    }
                }
            }
            if (sourceDirs != null && !sourceDirs.isEmpty()) {
                Path compiled = ensureSourcesCompiled(spinelHome, sourceDirs, cp);
                cp.add(0, compiled);
            }

            List<URL> urls = new ArrayList<>();
            for (Path p : cp) urls.add(p.toUri().toURL());

            try (ManagedClassLoader cl = new ManagedClassLoader(urls.toArray(new URL[0]), ManagedTaskRunner.class.getClassLoader())) {
                Class<?> taskCls = cl.loadClass(className);
                Object instance;
                if (Modifier.isAbstract(taskCls.getModifiers())) {
                    Class<?> concreteCls = synthesizeConcreteSubclass(taskCls, cl);
                    instance = concreteCls.getDeclaredConstructor().newInstance();
                    wireManagedProperties(instance, taskCls, cl, propValues);
                } else {
                    Constructor<?> ctor = taskCls.getDeclaredConstructor();
                    ctor.setAccessible(true);
                    instance = ctor.newInstance();
                    wireManagedProperties(instance, taskCls, cl, propValues);
                }

                Method action = findActionMethod(taskCls, methodName);
                if (action == null) {
                    return new GradleTaskRunner.Result(1, "No @TaskAction found on " + className);
                }
                action.setAccessible(true);
                action.invoke(instance);
                return new GradleTaskRunner.Result(0, className + "#" + action.getName() + " OK");
            }
        } catch (InvocationTargetException ite) {
            Throwable cause = ite.getCause() != null ? ite.getCause() : ite;
            GradleTaskRunner.Result r = new GradleTaskRunner.Result(1, "ManagedTask threw " + cause.getClass().getSimpleName());
            r.logs.add(cause.toString());
            return r;
        } catch (Throwable t) {
            GradleTaskRunner.Result r = new GradleTaskRunner.Result(1, "RUN_MANAGED_TASK failed");
            r.logs.add(t.toString());
            return r;
        }
    }

    private static final class ManagedClassLoader extends URLClassLoader {
        ManagedClassLoader(URL[] urls, ClassLoader parent) { super(urls, parent); }
        Class<?> defineProxyClass(String name, byte[] bytes) {
            return defineClass(name, bytes, 0, bytes.length);
        }
    }

    private static Method findActionMethod(Class<?> cls, String explicitName) {
        for (Method m : cls.getMethods()) {
            if (explicitName != null && !explicitName.isEmpty()) {
                if (m.getName().equals(explicitName) && m.getParameterCount() == 0) return m;
                continue;
            }
            if (m.getParameterCount() != 0) continue;
            for (Annotation a : m.getAnnotations()) {
                if (a.annotationType().getSimpleName().equals("TaskAction")) return m;
            }
        }
        return null;
    }

    /** Generates an in-memory concrete subclass implementing all abstract 0-arg getters via a Map<String,Object>. */
    private static Class<?> synthesizeConcreteSubclass(Class<?> abstractCls, ManagedClassLoader cl) {
        String superInternal = abstractCls.getName().replace('.', '/');
        String subName = abstractCls.getName() + "$$SpinelManaged";
        String subInternal = superInternal + "$$SpinelManaged";

        ClassWriter cw = new ClassWriter(ClassWriter.COMPUTE_MAXS | ClassWriter.COMPUTE_FRAMES);
        cw.visit(Opcodes.V17, Opcodes.ACC_PUBLIC | Opcodes.ACC_FINAL, subInternal, null, superInternal, null);
        cw.visitField(Opcodes.ACC_PUBLIC | Opcodes.ACC_FINAL, "__spinelProps", "Ljava/util/Map;", null, null).visitEnd();

        // Constructor: super(); this.__spinelProps = new HashMap();
        MethodVisitor init = cw.visitMethod(Opcodes.ACC_PUBLIC, "<init>", "()V", null, null);
        init.visitCode();
        init.visitVarInsn(Opcodes.ALOAD, 0);
        init.visitMethodInsn(Opcodes.INVOKESPECIAL, superInternal, "<init>", "()V", false);
        init.visitVarInsn(Opcodes.ALOAD, 0);
        init.visitTypeInsn(Opcodes.NEW, "java/util/HashMap");
        init.visitInsn(Opcodes.DUP);
        init.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/util/HashMap", "<init>", "()V", false);
        init.visitFieldInsn(Opcodes.PUTFIELD, subInternal, "__spinelProps", "Ljava/util/Map;");
        init.visitInsn(Opcodes.RETURN);
        init.visitMaxs(0, 0);
        init.visitEnd();

        Set<String> emitted = new HashSet<>();
        for (Method m : abstractCls.getMethods()) {
            if (!Modifier.isAbstract(m.getModifiers()) || m.getParameterCount() != 0) continue;
            if (!emitted.add(m.getName())) continue;
            String retDesc = org.jetbrains.org.objectweb.asm.Type.getDescriptor(m.getReturnType());
            String retInternal = org.jetbrains.org.objectweb.asm.Type.getInternalName(m.getReturnType());
            MethodVisitor mv = cw.visitMethod(Opcodes.ACC_PUBLIC, m.getName(), "()" + retDesc, null, null);
            mv.visitCode();
            mv.visitVarInsn(Opcodes.ALOAD, 0);
            mv.visitFieldInsn(Opcodes.GETFIELD, subInternal, "__spinelProps", "Ljava/util/Map;");
            mv.visitLdcInsn(m.getName());
            mv.visitMethodInsn(Opcodes.INVOKEINTERFACE, "java/util/Map", "get", "(Ljava/lang/Object;)Ljava/lang/Object;", true);
            mv.visitTypeInsn(Opcodes.CHECKCAST, retInternal);
            mv.visitInsn(Opcodes.ARETURN);
            mv.visitMaxs(0, 0);
            mv.visitEnd();
        }
        cw.visitEnd();
        return cl.defineProxyClass(subName, cw.toByteArray());
    }

    @SuppressWarnings("unchecked")
    private static void wireManagedProperties(
            Object instance, Class<?> taskCls, ClassLoader cl, Map<String, List<String>> propValues
    ) throws Exception {
        Map<String, Object> backing = null;
        try {
            Field f = instance.getClass().getField("__spinelProps");
            backing = (Map<String, Object>) f.get(instance);
        } catch (NoSuchFieldException ignored) {}

        for (Method m : taskCls.getMethods()) {
            if (m.getParameterCount() != 0 || !m.getName().startsWith("get") || m.getName().length() <= 3) continue;
            Class<?> rt = m.getReturnType();
            if (!rt.isInterface() || !rt.getName().startsWith("org.gradle.api.")) continue;
            String propName = Character.toLowerCase(m.getName().charAt(3)) + m.getName().substring(4);
            List<String> rawVals = propValues != null ? propValues.get(propName) : null;
            Object propProxy = createGradlePropertyProxy(cl, rt, m.getGenericReturnType(), rawVals);
            if (backing != null) backing.put(m.getName(), propProxy);
        }
    }

    private static Object createGradlePropertyProxy(
            ClassLoader cl, Class<?> iface, java.lang.reflect.Type genericType, List<String> rawVals
    ) throws Exception {
        String rname = iface.getName();
        boolean isFileProp = rname.endsWith("RegularFileProperty") || rname.endsWith("DirectoryProperty");
        boolean isFileColl = rname.endsWith("ConfigurableFileCollection") || rname.endsWith("FileCollection");
        boolean isListProp = rname.endsWith("ListProperty");

        Class<?> elemType = String.class;
        if (genericType instanceof ParameterizedType pt && pt.getActualTypeArguments().length == 1
                && pt.getActualTypeArguments()[0] instanceof Class<?> c) {
            elemType = c;
        }

        final List<File> files = new ArrayList<>();
        final List<Object> listVal = new ArrayList<>();
        final Object[] scalar = new Object[1];

        if (rawVals != null && !rawVals.isEmpty()) {
            if (isFileColl) {
                for (String v : rawVals) files.add(new File(v));
            } else if (isFileProp) {
                scalar[0] = wrapFileSystemLocation(cl, new File(rawVals.get(rawVals.size() - 1)));
            } else if (isListProp) {
                for (String v : rawVals) listVal.add(coerceScalar(v, elemType));
            } else {
                scalar[0] = coerceScalar(rawVals.get(rawVals.size() - 1), elemType);
            }
        }

        return Proxy.newProxyInstance(cl, new Class<?>[]{iface}, (proxy, method, args) -> {
            String mn = method.getName();
            if (isFileColl) {
                switch (mn) {
                    case "getFiles": return new LinkedHashSet<>(files);
                    case "iterator": return files.iterator();
                    case "isEmpty": return files.isEmpty();
                    case "from":
                        if (args != null) {
                            for (Object a : args) {
                                if (a instanceof Object[] arr) {
                                    for (Object x : arr) addFileArg(files, x);
                                } else {
                                    addFileArg(files, a);
                                }
                            }
                        }
                        return proxy;
                    default: return null;
                }
            }
            if (isListProp) {
                switch (mn) {
                    case "get": case "getOrNull": return listVal;
                    case "getOrElse": return listVal.isEmpty() && args != null && args.length == 1 ? args[0] : listVal;
                    case "isPresent": return !listVal.isEmpty();
                    case "set":
                        listVal.clear();
                        if (args != null && args.length == 1 && args[0] instanceof Collection<?> c) listVal.addAll(c);
                        return null;
                    case "add":
                        if (args != null && args.length == 1) listVal.add(args[0]);
                        return null;
                    default: return null;
                }
            }
            switch (mn) {
                case "get": return scalar[0];
                case "getOrNull": return scalar[0];
                case "getOrElse": return scalar[0] != null ? scalar[0] : (args != null && args.length == 1 ? args[0] : null);
                case "isPresent": return scalar[0] != null;
                case "getAsFile":
                    if (scalar[0] != null) {
                        Method gaf = scalar[0].getClass().getMethod("getAsFile");
                        return wrapProvider(cl, gaf.invoke(scalar[0]));
                    }
                    return wrapProvider(cl, null);
                case "set":
                    if (args != null && args.length == 1) {
                        Object v = args[0];
                        if (isFileProp && v instanceof File f) scalar[0] = wrapFileSystemLocation(cl, f);
                        else scalar[0] = v;
                    }
                    return null;
                case "toString": return "SpinelProp(" + scalar[0] + ")";
                default: return null;
            }
        });
    }

    private static void addFileArg(List<File> dst, Object a) {
        if (a instanceof File f) dst.add(f);
        else if (a instanceof Path p) dst.add(p.toFile());
        else if (a instanceof String s) dst.add(new File(s));
        else if (a instanceof Collection<?> c) { for (Object x : c) addFileArg(dst, x); }
    }

    private static Object wrapFileSystemLocation(ClassLoader cl, File file) throws Exception {
        Class<?> regIface = cl.loadClass("org.gradle.api.file.RegularFile");
        Class<?> dirIface = cl.loadClass("org.gradle.api.file.Directory");
        return Proxy.newProxyInstance(cl, new Class<?>[]{regIface, dirIface}, (p, m, a) -> {
            if (m.getName().equals("getAsFile")) return file;
            if (m.getName().equals("file") && a != null && a.length == 1) return wrapFileSystemLocation(cl, new File(file, a[0].toString()));
            if (m.getName().equals("dir") && a != null && a.length == 1) return wrapFileSystemLocation(cl, new File(file, a[0].toString()));
            if (m.getName().equals("toString")) return file.getAbsolutePath();
            return null;
        });
    }

    private static Object wrapProvider(ClassLoader cl, Object val) throws Exception {
        Class<?> provIface = cl.loadClass("org.gradle.api.provider.Provider");
        return Proxy.newProxyInstance(cl, new Class<?>[]{provIface}, (p, m, a) -> {
            switch (m.getName()) {
                case "get": case "getOrNull": return val;
                case "getOrElse": return val != null ? val : (a != null && a.length == 1 ? a[0] : null);
                case "isPresent": return val != null;
                default: return null;
            }
        });
    }

    private static Object coerceScalar(String raw, Class<?> target) {
        if (target == Integer.class || target == int.class) return Integer.parseInt(raw);
        if (target == Long.class || target == long.class) return Long.parseLong(raw);
        if (target == Boolean.class || target == boolean.class) return Boolean.parseBoolean(raw);
        if (target == File.class) return new File(raw);
        if (target == Path.class) return Paths.get(raw);
        return raw;
    }

    /** Compiles buildSrc / build-logic Java sources into a content-hashed cache dir. */
    private static Path ensureSourcesCompiled(Path spinelHome, List<Path> srcDirs, List<Path> cp) throws Exception {
        List<Path> javaFiles = new ArrayList<>();
        StringBuilder sig = new StringBuilder(SHIM_VERSION).append('\n');
        for (Path d : srcDirs) {
            if (!Files.isDirectory(d)) continue;
            try (var s = Files.walk(d)) {
                s.filter(p -> Files.isRegularFile(p) && p.toString().endsWith(".java"))
                 .sorted().forEach(p -> {
                     // Skip Gradle resolution rules that need full ComponentMetadataRule APIs
                     try {
                         String txt = Files.readString(p, StandardCharsets.UTF_8);
                         if (txt.contains("ComponentMetadataRule") || txt.contains("AttributeCompatibilityRule")) return;
                         javaFiles.add(p);
                         sig.append(p).append('|').append(Files.size(p)).append('|')
                            .append(Files.getLastModifiedTime(p).toMillis()).append('\n');
                     } catch (IOException ignored) {}
                 });
            }
        }
        String key = hashHex(sig.toString());
        Path outDir = spinelHome.resolve("managed-tasks").resolve(key);
        Path stamp = outDir.resolve(".ok");
        if (Files.isRegularFile(stamp)) return outDir;

        Files.createDirectories(outDir);
        if (javaFiles.isEmpty()) {
            Files.writeString(stamp, "empty", StandardCharsets.UTF_8);
            return outDir;
        }
        JavaCompiler javac = ToolProvider.getSystemJavaCompiler();
        if (javac == null) throw new IllegalStateException("JDK javac required to compile managed build-logic tasks");

        StringBuilder cpStr = new StringBuilder();
        for (Path p : cp) {
            if (cpStr.length() > 0) cpStr.append(File.pathSeparator);
            cpStr.append(p.toAbsolutePath());
        }
        List<String> args = new ArrayList<>();
        args.add("-cp"); args.add(cpStr.toString());
        args.add("-d"); args.add(outDir.toString());
        args.add("-encoding"); args.add("UTF-8");
        for (Path jf : javaFiles) args.add(jf.toString());

        ByteArrayOutputStream errBuf = new ByteArrayOutputStream();
        int rc = javac.run(null, null, errBuf, args.toArray(new String[0]));
        if (rc != 0) {
            throw new IllegalStateException("Failed to compile build-logic tasks:\n" + errBuf.toString(StandardCharsets.UTF_8));
        }
        Files.writeString(stamp, "ok", StandardCharsets.UTF_8);
        return outDir;
    }

    /** Generates & caches minimal org.gradle.api stub interfaces/annotations once per SPINEL_HOME. */
    private static Path ensureGradleApiShimCompiled(Path spinelHome) throws Exception {
        Path base = spinelHome.resolve("gradle-api-shim-" + SHIM_VERSION);
        Path clsDir = base.resolve("classes");
        Path stamp = clsDir.resolve(".ok");
        if (Files.isRegularFile(stamp)) return clsDir;

        Path srcDir = base.resolve("src");
        Map<String, String> stubs = new LinkedHashMap<>();
        stubs.put("org/gradle/api/logging/Logger.java", "package org.gradle.api.logging; public interface Logger { default void lifecycle(String m, Object... a){} default void info(String m, Object... a){} default void warn(String m, Object... a){} default void error(String m, Object... a){} default void debug(String m, Object... a){} }");
        stubs.put("org/gradle/api/DefaultTask.java", "package org.gradle.api; import org.gradle.api.logging.Logger; public abstract class DefaultTask { private static final Logger L = new Logger(){}; public Logger getLogger(){ return L; } }");
        stubs.put("org/gradle/api/GradleException.java", "package org.gradle.api; public class GradleException extends RuntimeException { public GradleException(String m){super(m);} public GradleException(String m,Throwable c){super(m,c);} }");
        stubs.put("org/gradle/api/provider/Provider.java", "package org.gradle.api.provider; public interface Provider<T> { T get(); T getOrNull(); T getOrElse(T def); boolean isPresent(); }");
        stubs.put("org/gradle/api/provider/Property.java", "package org.gradle.api.provider; public interface Property<T> extends Provider<T> { void set(T v); }");
        stubs.put("org/gradle/api/provider/ListProperty.java", "package org.gradle.api.provider; import java.util.*; public interface ListProperty<T> extends Provider<List<T>> { void set(Iterable<? extends T> v); void add(T v); }");
        stubs.put("org/gradle/api/file/FileSystemLocation.java", "package org.gradle.api.file; import java.io.File; public interface FileSystemLocation { File getAsFile(); }");
        stubs.put("org/gradle/api/file/RegularFile.java", "package org.gradle.api.file; public interface RegularFile extends FileSystemLocation {}");
        stubs.put("org/gradle/api/file/Directory.java", "package org.gradle.api.file; public interface Directory extends FileSystemLocation { RegularFile file(String p); Directory dir(String p); }");
        stubs.put("org/gradle/api/file/RegularFileProperty.java", "package org.gradle.api.file; import java.io.File; import org.gradle.api.provider.*; public interface RegularFileProperty extends Property<RegularFile> { void set(File f); Provider<File> getAsFile(); }");
        stubs.put("org/gradle/api/file/DirectoryProperty.java", "package org.gradle.api.file; import java.io.File; import org.gradle.api.provider.*; public interface DirectoryProperty extends Property<Directory> { void set(File f); Provider<File> getAsFile(); }");
        stubs.put("org/gradle/api/file/FileCollection.java", "package org.gradle.api.file; import java.io.File; import java.util.Set; public interface FileCollection extends Iterable<File> { Set<File> getFiles(); boolean isEmpty(); }");
        stubs.put("org/gradle/api/file/ConfigurableFileCollection.java", "package org.gradle.api.file; public interface ConfigurableFileCollection extends FileCollection { ConfigurableFileCollection from(Object... paths); }");
        stubs.put("org/gradle/api/artifacts/transform/TransformParameters.java", "package org.gradle.api.artifacts.transform; public interface TransformParameters { interface None extends TransformParameters {} }");
        stubs.put("org/gradle/api/artifacts/transform/TransformOutputs.java", "package org.gradle.api.artifacts.transform; import java.io.File; public interface TransformOutputs { File file(Object path); File dir(Object path); }");
        stubs.put("org/gradle/api/artifacts/transform/TransformAction.java", "package org.gradle.api.artifacts.transform; public interface TransformAction<T extends TransformParameters> { void transform(TransformOutputs outputs); }");
        stubs.put("org/gradle/api/artifacts/transform/InputArtifact.java", "package org.gradle.api.artifacts.transform; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface InputArtifact {}");
        stubs.put("org/gradle/api/tasks/TaskAction.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface TaskAction {}");
        stubs.put("org/gradle/api/tasks/Input.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface Input {}");
        stubs.put("org/gradle/api/tasks/InputFile.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface InputFile {}");
        stubs.put("org/gradle/api/tasks/InputFiles.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface InputFiles {}");
        stubs.put("org/gradle/api/tasks/OutputFile.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface OutputFile {}");
        stubs.put("org/gradle/api/tasks/OutputDirectory.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface OutputDirectory {}");
        stubs.put("org/gradle/api/tasks/Optional.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface Optional {}");
        stubs.put("org/gradle/api/tasks/Internal.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface Internal {}");
        stubs.put("org/gradle/api/tasks/CacheableTask.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface CacheableTask {}");
        stubs.put("org/gradle/api/tasks/Classpath.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface Classpath {}");
        stubs.put("org/gradle/api/tasks/PathSensitivity.java", "package org.gradle.api.tasks; public enum PathSensitivity { ABSOLUTE, RELATIVE, NAME_ONLY, NONE }");
        stubs.put("org/gradle/api/tasks/PathSensitive.java", "package org.gradle.api.tasks; import java.lang.annotation.*; @Retention(RetentionPolicy.RUNTIME) public @interface PathSensitive { PathSensitivity value(); }");

        List<String> jcArgs = new ArrayList<>();
        Files.createDirectories(clsDir);
        jcArgs.add("-d"); jcArgs.add(clsDir.toString());
        for (var e : stubs.entrySet()) {
            Path p = srcDir.resolve(e.getKey());
            Files.createDirectories(p.getParent());
            Files.writeString(p, e.getValue(), StandardCharsets.UTF_8);
            jcArgs.add(p.toString());
        }
        JavaCompiler javac = ToolProvider.getSystemJavaCompiler();
        if (javac == null) throw new IllegalStateException("JDK javac required to compile gradle-api-shim");
        ByteArrayOutputStream errBuf = new ByteArrayOutputStream();
        int rc = javac.run(null, null, errBuf, jcArgs.toArray(new String[0]));
        if (rc != 0) throw new IllegalStateException("gradle-api-shim compile failed:\n" + errBuf.toString(StandardCharsets.UTF_8));
        Files.writeString(stamp, SHIM_VERSION, StandardCharsets.UTF_8);
        return clsDir;
    }

    private static String hashHex(String s) {
        try {
            byte[] d = java.security.MessageDigest.getInstance("SHA-256").digest(s.getBytes(StandardCharsets.UTF_8));
            StringBuilder sb = new StringBuilder(16);
            for (int i = 0; i < 8; i++) sb.append(String.format("%02x", d[i] & 0xff));
            return sb.toString();
        } catch (Exception e) {
            return Integer.toHexString(s.hashCode());
        }
    }
}
