import java.io.*;
import java.lang.annotation.Annotation;
import java.lang.reflect.*;
import java.net.*;
import java.nio.file.*;
import java.util.*;

/**
 * Lightweight in-process runner for custom Gradle / build-logic tasks without a Gradle daemon.
 *
 * Supports two execution modes over an isolated URLClassLoader (built from compiled build-logic
 * classes + MavenResolver-fetched deps such as org.ow2.asm:asm or dev.gradleplugins:gradle-api):
 *   1. Direct static method invocation (e.g. `chimahon.build.PatchCoilJvm#patch(Path, Path)`)
 *   2. Concrete DefaultTask / POJO instantiation + @TaskAction discovery & invocation,
 *      populating setter/property fields from key=value pairs.
 */
public final class GradleTaskRunner {

    public static final class Result {
        public final int code;
        public final String summary;
        public final List<String> logs = new ArrayList<>();
        public Result(int code, String summary) {
            this.code = code;
            this.summary = summary;
        }
    }

    public static Result runTask(
            List<Path> classpathEntries,
            String className,
            String methodName,          // optional: if empty, discovers @TaskAction
            List<String> positionalArgs,
            Map<String, String> props
    ) {
        if (className == null || className.isEmpty()) {
            return new Result(1, "RUN_TASK requires CLASS=");
        }
        try {
            List<URL> urls = new ArrayList<>();
            for (Path p : classpathEntries) {
                if (p != null && Files.exists(p)) urls.add(p.toUri().toURL());
            }
            try (URLClassLoader cl = new URLClassLoader(urls.toArray(new URL[0]), GradleTaskRunner.class.getClassLoader())) {
                Class<?> cls = cl.loadClass(className);

                // Mode 1: Direct static method call (e.g. PatchCoilJvm.patch(Path, Path))
                if (methodName != null && !methodName.isEmpty()) {
                    for (Method m : cls.getDeclaredMethods()) {
                        if (!m.getName().equals(methodName)) continue;
                        if (!Modifier.isStatic(m.getModifiers())) continue;
                        Class<?>[] ptypes = m.getParameterTypes();
                        if (ptypes.length != positionalArgs.size()) continue;
                        Object[] coerced = new Object[ptypes.length];
                        boolean ok = true;
                        for (int i = 0; i < ptypes.length; i++) {
                            coerced[i] = coerceArg(positionalArgs.get(i), ptypes[i]);
                            if (coerced[i] == null && ptypes[i].isPrimitive()) { ok = false; break; }
                        }
                        if (!ok) continue;
                        m.setAccessible(true);
                        m.invoke(null, coerced);
                        return new Result(0, className + "." + methodName + " OK");
                    }
                }

                // Mode 2: Concrete task class with @TaskAction
                if (Modifier.isAbstract(cls.getModifiers())) {
                    Result r = new Result(1, "Abstract task class requires concrete implementation or static entrypoint: " + className);
                    r.logs.add("Hint: pass METHOD=<staticMethod> on the helper class (e.g. PatchCoilJvm#patch) or use a concrete task class.");
                    return r;
                }
                Constructor<?> ctor = cls.getDeclaredConstructor();
                ctor.setAccessible(true);
                Object instance = ctor.newInstance();

                // Populate matching setters / fields from props
                for (Map.Entry<String, String> pe : props.entrySet()) {
                    applyProperty(instance, cls, pe.getKey(), pe.getValue());
                }

                Method action = null;
                for (Method m : cls.getMethods()) {
                    if (methodName != null && !methodName.isEmpty() && m.getName().equals(methodName) && m.getParameterCount() == 0) {
                        action = m;
                        break;
                    }
                    for (Annotation ann : m.getAnnotations()) {
                        if (ann.annotationType().getSimpleName().equals("TaskAction") && m.getParameterCount() == 0) {
                            action = m;
                            break;
                        }
                    }
                    if (action != null) break;
                }
                if (action == null) {
                    return new Result(1, "No @TaskAction or matching method found on " + className);
                }
                action.setAccessible(true);
                action.invoke(instance);
                return new Result(0, className + "#" + action.getName() + " OK");
            }
        } catch (InvocationTargetException ite) {
            Throwable cause = ite.getCause() != null ? ite.getCause() : ite;
            Result r = new Result(1, "Task threw " + cause.getClass().getSimpleName());
            r.logs.add(cause.toString());
            return r;
        } catch (Throwable t) {
            Result r = new Result(1, "RUN_TASK failed");
            r.logs.add(t.toString());
            return r;
        }
    }

    private static void applyProperty(Object instance, Class<?> cls, String name, String value) throws Exception {
        String cap = Character.toUpperCase(name.charAt(0)) + name.substring(1);
        for (Method m : cls.getMethods()) {
            if (m.getName().equals("set" + cap) && m.getParameterCount() == 1) {
                Object arg = coerceArg(value, m.getParameterTypes()[0]);
                m.setAccessible(true);
                m.invoke(instance, arg);
                return;
            }
        }
        // Try Gradle Property-style getter: getFoo().set(value)
        for (Method m : cls.getMethods()) {
            if (m.getName().equals("get" + cap) && m.getParameterCount() == 0) {
                Object prop = m.invoke(instance);
                if (prop != null) {
                    for (Method sm : prop.getClass().getMethods()) {
                        if (sm.getName().equals("set") && sm.getParameterCount() == 1) {
                            Class<?> pt = sm.getParameterTypes()[0];
                            if (pt == File.class || pt == Path.class || pt == String.class || pt == Object.class) {
                                sm.invoke(prop, coerceArg(value, pt));
                                return;
                            }
                        }
                    }
                }
            }
        }
    }

    private static Object coerceArg(String raw, Class<?> target) {
        if (target == String.class || target == Object.class) return raw;
        if (target == Path.class) return Paths.get(raw);
        if (target == File.class) return new File(raw);
        if (target == int.class || target == Integer.class) return Integer.parseInt(raw);
        if (target == long.class || target == Long.class) return Long.parseLong(raw);
        if (target == boolean.class || target == Boolean.class) return Boolean.parseBoolean(raw);
        return null;
    }
}
