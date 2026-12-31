import java.io.*;
import java.lang.reflect.*;
import java.lang.reflect.Proxy;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.*;
import java.util.*;

/**
 * Gradle-free standalone SQLDelight codegen runner hosted inside SpinelWorker.
 * Resolves app.cash.sqldelight:gradle-plugin + dialect via MavenResolver in an
 * isolated URLClassLoader (platform parent so bundled IntelliJ PSI never clashes
 * with SpinelWorker's kotlin-compiler-embeddable) and invokes SqlDelightEnvironment.
 */
public final class SqlDelightRunner {

    public static CodegenRunner.Result run(
            Path spinelHome,
            List<String> repos,
            boolean offline,
            String sqldelightVersion,
            String dialectCoord,
            String dbClassName,
            String packageName,
            Path rootDir,
            List<Path> srcDirs,
            Path outDir
    ) {
        if (dbClassName == null || dbClassName.isEmpty() || packageName == null || packageName.isEmpty() || outDir == null) {
            return new CodegenRunner.Result(1, "SQLDELIGHT requires CLASS=, PKG=, and OUT_COMMON=");
        }
        String ver = (sqldelightVersion == null || sqldelightVersion.isEmpty()) ? "2.2.1" : sqldelightVersion;
        String dia = (dialectCoord == null || dialectCoord.isEmpty())
                ? ("app.cash.sqldelight:sqlite-3-38-dialect:" + ver)
                : dialectCoord;
        try {
            MavenResolver resolver = new MavenResolver(spinelHome, repos, offline);
            List<MavenResolver.Coord> roots = new ArrayList<>();
            roots.add(new MavenResolver.Coord("app.cash.sqldelight", "gradle-plugin", ver, false, Collections.emptySet()));
            roots.add(new MavenResolver.Coord("app.cash.sqldelight", "core", ver, false, Collections.emptySet()));
            roots.add(new MavenResolver.Coord("app.cash.sqldelight", "dialect-api", ver, false, Collections.emptySet()));
            roots.add(new MavenResolver.Coord("app.cash.sqldelight", "compiler-env", ver, false, Collections.emptySet()));
            String[] dp = dia.split(":");
            if (dp.length >= 2) {
                String dv = (dp.length >= 3 && !dp[2].isEmpty()) ? dp[2] : ver;
                roots.add(new MavenResolver.Coord(dp[0], dp[1], dv, false, Collections.emptySet()));
            }
            MavenResolver.ResolveResult rr = resolver.resolve(roots, "jvm", "runtime");
            if (rr.compileFiles.isEmpty()) {
                return new CodegenRunner.Result(1, "Could not resolve SQLDelight compiler artifacts (" + ver + ")");
            }

            List<URL> urls = new ArrayList<>();
            for (String f : rr.compileFiles) {
                Path p = Paths.get(f);
                if (Files.isRegularFile(p) && f.endsWith(".jar")) {
                    urls.add(p.toUri().toURL());
                }
            }

            Files.createDirectories(outDir);
            ClassLoader prevTccl = Thread.currentThread().getContextClassLoader();
            try (URLClassLoader cl = new URLClassLoader(urls.toArray(new URL[0]), ClassLoader.getPlatformClassLoader())) {
                Thread.currentThread().setContextClassLoader(cl);

                Class<?> dialectIface = cl.loadClass("app.cash.sqldelight.dialect.api.SqlDelightDialect");
                Object dialect = null;
                ServiceLoader<?> sl = ServiceLoader.load(dialectIface, cl);
                for (Object cand : sl) {
                    dialect = cand;
                    break;
                }
                if (dialect == null) {
                    return new CodegenRunner.Result(1, "No SqlDelightDialect ServiceLoader provider found for " + dia);
                }

                Class<?> sfIface = cl.loadClass("app.cash.sqldelight.core.SqlDelightSourceFolder");
                Class<?> cuIface = cl.loadClass("app.cash.sqldelight.core.SqlDelightCompilationUnit");
                Class<?> propsIface = cl.loadClass("app.cash.sqldelight.core.SqlDelightDatabaseProperties");
                Class<?> envCls = cl.loadClass("app.cash.sqldelight.core.SqlDelightEnvironment");
                Class<?> fn1Iface = cl.loadClass("kotlin.jvm.functions.Function1");
                Object ktUnit = cl.loadClass("kotlin.Unit").getField("INSTANCE").get(null);

                List<File> srcFiles = new ArrayList<>();
                Set<Object> sfProxies = new LinkedHashSet<>();
                for (Path sd : srcDirs) {
                    if (sd == null || !Files.isDirectory(sd)) continue;
                    final File f = sd.toAbsolutePath().normalize().toFile();
                    srcFiles.add(f);
                    sfProxies.add(Proxy.newProxyInstance(cl, new Class<?>[]{sfIface}, (proxy, method, args) -> {
                        switch (method.getName()) {
                            case "getFolder": return f;
                            case "getDependency": return Boolean.FALSE;
                            case "hashCode": return f.hashCode();
                            case "equals": return proxy == args[0];
                            case "toString": return f.getPath();
                            default: return null;
                        }
                    }));
                }
                if (srcFiles.isEmpty()) {
                    return new CodegenRunner.Result(0, "no .sq source dirs");
                }

                final File outFile = outDir.toAbsolutePath().normalize().toFile();
                final File rootFile = (rootDir != null ? rootDir : outDir).toAbsolutePath().normalize().toFile();

                Object cuProxy = Proxy.newProxyInstance(cl, new Class<?>[]{cuIface}, (proxy, method, args) -> {
                    switch (method.getName()) {
                        case "getName": return "main";
                        case "getSourceFolders": return sfProxies;
                        case "getOutputDirectoryFile": return outFile;
                        case "hashCode": return outFile.hashCode();
                        case "equals": return proxy == args[0];
                        case "toString": return "CompilationUnit(main)";
                        default: return null;
                    }
                });

                List<Object> cuList = Collections.singletonList(cuProxy);
                Object propsProxy = Proxy.newProxyInstance(cl, new Class<?>[]{propsIface}, (proxy, method, args) -> {
                    switch (method.getName()) {
                        case "getPackageName": return packageName;
                        case "getClassName": return dbClassName;
                        case "getCompilationUnits": return cuList;
                        case "getDependencies": return Collections.emptyList();
                        case "getDeriveSchemaFromMigrations": return Boolean.FALSE;
                        case "getTreatNullAsUnknownForEquality": return Boolean.FALSE;
                        case "getRootDirectory": return rootFile;
                        case "getGenerateAsync": return Boolean.FALSE;
                        case "hashCode": return (packageName + "." + dbClassName).hashCode();
                        case "equals": return proxy == args[0];
                        case "toString": return packageName + "." + dbClassName;
                        default: return null;
                    }
                });

                Constructor<?> ctor = envCls.getConstructor(
                        propsIface, cuIface, boolean.class, dialectIface, String.class, List.class, List.class
                );
                String rawModName = (rootFile != null && rootFile.getName() != null && !rootFile.getName().isEmpty())
                        ? rootFile.getName().replaceAll("[^A-Za-z0-9_]", "_")
                        : "db";
                if (rawModName.equals(dbClassName) || Character.isDigit(rawModName.charAt(0))) {
                    rawModName = rawModName.toLowerCase(Locale.ROOT) + "_impl";
                }
                Object env = ctor.newInstance(
                        propsProxy, cuProxy, Boolean.FALSE, dialect, rawModName, srcFiles, Collections.emptyList()
                );

                List<String> logs = new ArrayList<>();
                Object loggerFn = Proxy.newProxyInstance(cl, new Class<?>[]{fn1Iface}, (proxy, method, args) -> {
                    if (method.getName().equals("invoke") && args != null && args.length == 1 && args[0] != null) {
                        if (logs.size() < 30) logs.add(args[0].toString());
                    }
                    return ktUnit;
                });

                Method genMethod = envCls.getMethod("generateSqlDelightFiles", fn1Iface);
                Object status = genMethod.invoke(env, loggerFn);
                if (status != null && status.getClass().getName().endsWith("$Failure")) {
                    CodegenRunner.Result fail = new CodegenRunner.Result(1, "SQLDelight failed for " + dbClassName);
                    try {
                        @SuppressWarnings("unchecked")
                        List<String> errs = (List<String>) status.getClass().getMethod("getErrors").invoke(status);
                        if (errs != null) fail.logs.addAll(errs);
                    } catch (Throwable ignored) {}
                    fail.logs.addAll(logs);
                    return fail;
                }

                long ktCount = 0;
                try (var s = Files.walk(outDir)) {
                    ktCount = s.filter(p -> Files.isRegularFile(p) && p.toString().endsWith(".kt")).count();
                }
                return new CodegenRunner.Result(0, "db=" + dbClassName + " kt=" + ktCount);
            } finally {
                Thread.currentThread().setContextClassLoader(prevTccl);
            }
        } catch (InvocationTargetException ite) {
            Throwable cause = ite.getCause() != null ? ite.getCause() : ite;
            CodegenRunner.Result r = new CodegenRunner.Result(1, "SQLDelight threw " + cause.getClass().getSimpleName());
            r.logs.add(cause.toString());
            return r;
        } catch (Throwable t) {
            CodegenRunner.Result r = new CodegenRunner.Result(1, "SQLDelight failed");
            r.logs.add(t.toString());
            return r;
        }
    }
}
