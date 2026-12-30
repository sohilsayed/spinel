import java.io.*;
import java.lang.reflect.*;
import java.nio.file.*;
import java.util.*;

/**
 * Lightweight, reflection-based JUnit 5 (Platform) + JUnit 4 test runner.
 * Zero compile-time dependencies on JUnit so it works with any project's test classpath.
 */
public class SpinelTestRunner {
    private static List<String> discoverClassNames(Path classesDir, String filter) throws IOException {
        List<String> out = new ArrayList<>();
        if (!Files.isDirectory(classesDir)) return out;
        try (var stream = Files.walk(classesDir)) {
            stream.filter(Files::isRegularFile)
                  .filter(p -> p.toString().endsWith(".class"))
                  .sorted()
                  .forEach(p -> {
                      String rel = classesDir.relativize(p).toString();
                      if (rel.contains("$")) return; // skip inner/anonymous classes
                      String cls = rel.substring(0, rel.length() - 6).replace('/', '.').replace('\\', '.');
                      if (filter == null || filter.isEmpty() || cls.toLowerCase().contains(filter.toLowerCase())) {
                          out.add(cls);
                      }
                  });
        }
        return out;
    }

    private static boolean hasAnnotation(Class<?> cls, String simpleOrFull) {
        for (var m : cls.getDeclaredMethods()) {
            for (var ann : m.getAnnotations()) {
                String n = ann.annotationType().getName();
                if (n.equals(simpleOrFull) || n.endsWith("." + simpleOrFull)) return true;
            }
        }
        for (var ann : cls.getAnnotations()) {
            String n = ann.annotationType().getName();
            if (n.equals(simpleOrFull) || n.endsWith("." + simpleOrFull)) return true;
        }
        return false;
    }

    private static int runJUnit5(List<Class<?>> j5Classes) {
        if (j5Classes.isEmpty()) return 0;
        try {
            Class<?> launcherFactory = Class.forName("org.junit.platform.launcher.core.LauncherFactory");
            Class<?> reqBuilderCls = Class.forName("org.junit.platform.launcher.core.LauncherDiscoveryRequestBuilder");
            Class<?> selectorsCls = Class.forName("org.junit.platform.engine.discovery.DiscoverySelectors");
            Class<?> selectorCls = Class.forName("org.junit.platform.engine.DiscoverySelector");
            Class<?> summaryListenerCls = Class.forName("org.junit.platform.launcher.listeners.SummaryGeneratingListener");
            Class<?> listenerIface = Class.forName("org.junit.platform.launcher.TestExecutionListener");

            Object reqBuilder = reqBuilderCls.getMethod("request").invoke(null);
            Method selectClass = selectorsCls.getMethod("selectClass", Class.class);
            Method selectorsMethod = reqBuilderCls.getMethod("selectors", Array.newInstance(selectorCls, 0).getClass());

            Object arr = Array.newInstance(selectorCls, j5Classes.size());
            for (int i = 0; i < j5Classes.size(); i++) {
                Array.set(arr, i, selectClass.invoke(null, j5Classes.get(i)));
            }
            selectorsMethod.invoke(reqBuilder, arr);
            Object request = reqBuilderCls.getMethod("build").invoke(reqBuilder);

            Object launcher = launcherFactory.getMethod("create").invoke(null);
            Class<?> launcherIface = Class.forName("org.junit.platform.launcher.Launcher");
            Class<?> reqIface = Class.forName("org.junit.platform.launcher.LauncherDiscoveryRequest");
            Object listener = summaryListenerCls.getDeclaredConstructor().newInstance();
            Object listenerArr = Array.newInstance(listenerIface, 1);
            Array.set(listenerArr, 0, listener);
            launcherIface.getMethod("execute", reqIface, listenerArr.getClass()).invoke(launcher, request, listenerArr);

            Object summary = summaryListenerCls.getMethod("getSummary").invoke(listener);
            Class<?> summaryIface = Class.forName("org.junit.platform.launcher.listeners.TestExecutionSummary");
            long started = (Long) summaryIface.getMethod("getTestsStartedCount").invoke(summary);
            long succeeded = (Long) summaryIface.getMethod("getTestsSucceededCount").invoke(summary);
            long failed = (Long) summaryIface.getMethod("getTestsFailedCount").invoke(summary);
            long skipped = (Long) summaryIface.getMethod("getTestsSkippedCount").invoke(summary);

            System.out.println("[spinel test] JUnit 5: " + succeeded + " passed, " + failed + " failed, " + skipped + " skipped (" + started + " total)");
            if (failed > 0) {
                Class<?> failureIface = Class.forName("org.junit.platform.launcher.listeners.TestExecutionSummary$Failure");
                Class<?> tidCls = Class.forName("org.junit.platform.launcher.TestIdentifier");
                List<?> failures = (List<?>) summaryIface.getMethod("getFailures").invoke(summary);
                for (Object f : failures) {
                    Object tid = failureIface.getMethod("getTestIdentifier").invoke(f);
                    Throwable ex = (Throwable) failureIface.getMethod("getException").invoke(f);
                    System.err.println("  [FAIL] " + tidCls.getMethod("getDisplayName").invoke(tid) + ": " + ex);
                }
            }
            return (failed > 0) ? 1 : 0;
        } catch (Throwable t) {
            System.err.println("[spinel test] JUnit 5 launcher error: " + t);
            return 1;
        }
    }

    private static int runJUnit4(List<Class<?>> j4Classes) {
        if (j4Classes.isEmpty()) return 0;
        try {
            Class<?> junitCore = Class.forName("org.junit.runner.JUnitCore");
            Class<?>[] arr = j4Classes.toArray(new Class<?>[0]);
            Object result = junitCore.getMethod("runClasses", Class[].class).invoke(null, (Object) arr);
            int runCount = (Integer) result.getClass().getMethod("getRunCount").invoke(result);
            int failCount = (Integer) result.getClass().getMethod("getFailureCount").invoke(result);
            int ignoreCount = (Integer) result.getClass().getMethod("getIgnoreCount").invoke(result);
            int passCount = runCount - failCount;

            System.out.println("[spinel test] JUnit 4: " + passCount + " passed, " + failCount + " failed, " + ignoreCount + " ignored (" + runCount + " total)");
            if (failCount > 0) {
                List<?> failures = (List<?>) result.getClass().getMethod("getFailures").invoke(result);
                for (Object f : failures) {
                    System.err.println("  [FAIL] " + f.toString());
                }
            }
            return (failCount > 0) ? 1 : 0;
        } catch (Throwable t) {
            System.err.println("[spinel test] JUnit 4 runner error: " + t);
            return 1;
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 1) {
            System.err.println("Usage: SpinelTestRunner <test_classes_dir> [--filter <substring>]");
            System.exit(2);
        }
        Path classesDir = Paths.get(args[0]);
        String filter = "";
        for (int i = 1; i + 1 < args.length; i++) {
            if (args[i].equals("--filter")) filter = args[++i];
        }

        List<String> names = discoverClassNames(classesDir, filter);
        List<Class<?>> j5Classes = new ArrayList<>();
        List<Class<?>> j4Classes = new ArrayList<>();
        ClassLoader cl = Thread.currentThread().getContextClassLoader();

        for (String name : names) {
            try {
                Class<?> c = Class.forName(name, false, cl);
                if (c.isInterface() || Modifier.isAbstract(c.getModifiers())) continue;
                if (hasAnnotation(c, "org.junit.jupiter.api.Test") ||
                    hasAnnotation(c, "org.junit.jupiter.params.ParameterizedTest") ||
                    hasAnnotation(c, "org.junit.jupiter.api.TestFactory")) {
                    j5Classes.add(c);
                } else if (hasAnnotation(c, "org.junit.Test") || hasAnnotation(c, "org.junit.runner.RunWith")) {
                    j4Classes.add(c);
                }
            } catch (Throwable ignored) {}
        }

        if (j5Classes.isEmpty() && j4Classes.isEmpty()) {
            System.err.println("[spinel test] ERROR: No JUnit 4/5 test classes found in " + classesDir
                    + (filter.isEmpty() ? "" : (" matching '" + filter + "'")));
            System.exit(1);
        }

        long t0 = System.nanoTime();
        int rc5 = runJUnit5(j5Classes);
        int rc4 = runJUnit4(j4Classes);
        long ms = (System.nanoTime() - t0) / 1_000_000L;
        System.out.println("[spinel test] Completed in " + ms + " ms");
        System.exit((rc5 != 0 || rc4 != 0) ? 1 : 0);
    }
}
