import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;

/**
 * Offline Gradle Module Metadata (GMM 1.1) & MavenResolver regression suite.
 * Uses synthetic .module / .pom / .jar / .aar fixtures in an isolated temp cache
 * (zero network, zero dependency on host ~/.gradle or ~/.m2).
 */
public final class MavenResolverTest {
    private static int failures = 0;

    private static void check(boolean cond, String msg) {
        if (!cond) {
            System.err.println("[FAIL] " + msg);
            failures++;
        }
    }

    private static void writeArtifact(Path modulesRoot, String group, String artifact, String version, String fileName, String content) throws IOException {
        Path p = modulesRoot.resolve(group.replace('.', '/')).resolve(artifact).resolve(version).resolve(fileName);
        Files.createDirectories(p.getParent());
        Files.writeString(p, content, StandardCharsets.UTF_8);
    }

    private static boolean containsFile(List<String> files, String suffix) {
        for (String f : files) {
            if (f.replace('\\', '/').endsWith(suffix)) return true;
        }
        return false;
    }

    private static void deleteTree(Path root) throws IOException {
        if (!Files.exists(root)) return;
        try (var s = Files.walk(root)) {
            s.sorted(Comparator.reverseOrder()).forEach(p -> {
                try { Files.deleteIfExists(p); } catch (IOException ignored) {}
            });
        }
    }

    public static void main(String[] args) throws Exception {
        Path tmpHome = Files.createTempDirectory("spinel-maven-test-");
        Path mods = tmpHome.resolve("caches").resolve("modules-2");
        try {
            // 1. Dependency-only GMM variant (compose.material3 style: no "files", no "available-at")
            writeArtifact(mods, "org.example", "ui-umbrella", "1.0.0", "ui-umbrella-1.0.0.module", """
                {
                  "formatVersion": "1.1",
                  "component": { "group": "org.example", "module": "ui-umbrella", "version": "1.0.0" },
                  "variants": [
                    {
                      "name": "ohosArm64ApiElements",
                      "attributes": {
                        "org.gradle.category": "library",
                        "org.gradle.usage": "kotlin-api",
                        "org.jetbrains.kotlin.platform.type": "ohos"
                      },
                      "files": [{ "name": "ui-umbrella-ohos-1.0.0.klib" }]
                    },
                    {
                      "name": "androidTestFixturesApiElements",
                      "attributes": {
                        "org.gradle.category": "library",
                        "org.gradle.usage": "java-api",
                        "org.jetbrains.kotlin.platform.type": "androidJvm"
                      },
                      "capabilities": [
                        { "group": "org.example", "name": "ui-umbrella-test-fixtures", "version": "1.0.0" }
                      ],
                      "files": [{ "name": "ui-umbrella-test-fixtures-1.0.0.jar" }]
                    },
                    {
                      "name": "androidApiElements",
                      "attributes": {
                        "org.gradle.category": "library",
                        "org.gradle.usage": "java-api",
                        "org.jetbrains.kotlin.platform.type": "androidJvm",
                        "org.gradle.jvm.environment": "android"
                      },
                      "dependencies": [
                        {
                          "group": "org.example",
                          "module": "ui-android-impl",
                          "version": { "requires": "1.0.0" },
                          "excludes": [
                            { "group": "org.banned", "module": "unwanted" }
                          ]
                        }
                      ]
                    }
                  ]
                }
                """);
            writeArtifact(mods, "org.example", "ui-android-impl", "1.0.0", "ui-android-impl-1.0.0.module", """
                {
                  "formatVersion": "1.1",
                  "component": { "group": "org.example", "module": "ui-android-impl", "version": "1.0.0" },
                  "variants": [
                    {
                      "name": "debugApiElements",
                      "attributes": {
                        "org.gradle.category": "library",
                        "org.gradle.usage": "java-api",
                        "org.gradle.jvm.environment": "android",
                        "com.android.build.api.attributes.BuildTypeAttr": "debug"
                      },
                      "files": [{ "name": "ui-android-impl-1.0.0.aar" }],
                      "dependencies": [
                        { "group": "org.banned", "module": "unwanted", "version": { "requires": "1.0.0" } }
                      ]
                    }
                  ]
                }
                """);
            writeArtifact(mods, "org.example", "ui-android-impl", "1.0.0", "ui-android-impl-1.0.0.aar", "PK");
            writeArtifact(mods, "org.banned", "unwanted", "1.0.0", "unwanted-1.0.0.jar", "PK");

            MavenResolver r1 = new MavenResolver(tmpHome, Collections.emptyList(), true, true);
            MavenResolver.ResolveResult res1 = r1.resolve(
                    List.of(new MavenResolver.Coord("org.example", "ui-umbrella", "1.0.0", false, Collections.emptySet())),
                    "android", "compile");
            check(containsFile(res1.compileFiles, "ui-android-impl-1.0.0.aar"),
                    "dependency-only GMM variant resolves transitive Android AAR");
            check(!containsFile(res1.compileFiles, "ui-umbrella-test-fixtures-1.0.0.jar"),
                    "non-default capability (testFixtures) rejected automatically");
            check(!containsFile(res1.compileFiles, "unwanted-1.0.0.jar"),
                    "GMM dependency-level exclude honored");

            // 2. GMM dependencyConstraints + .module-based BOM
            writeArtifact(mods, "org.example", "my-bom", "2.0.0", "my-bom-2.0.0.module", """
                {
                  "formatVersion": "1.1",
                  "component": { "group": "org.example", "module": "my-bom", "version": "2.0.0" },
                  "variants": [
                    {
                      "name": "apiElements",
                      "attributes": { "org.gradle.category": "platform", "org.gradle.usage": "java-api" },
                      "dependencyConstraints": [
                        { "group": "org.example", "module": "managed-lib", "version": { "requires": "2.5.0" } }
                      ]
                    }
                  ]
                }
                """);
            writeArtifact(mods, "org.example", "managed-lib", "2.5.0", "managed-lib-2.5.0.jar", "PK");
            writeArtifact(mods, "org.example", "constraint-holder", "1.0.0", "constraint-holder-1.0.0.module", """
                {
                  "formatVersion": "1.1",
                  "component": { "group": "org.example", "module": "constraint-holder", "version": "1.0.0" },
                  "variants": [
                    {
                      "name": "apiElements",
                      "attributes": { "org.gradle.category": "library", "org.gradle.usage": "java-api" },
                      "files": [{ "name": "constraint-holder-1.0.0.jar" }],
                      "dependencyConstraints": [
                        { "group": "org.example", "module": "managed-lib", "version": { "strictly": "2.6.0" } },
                        { "group": "org.example", "module": "unused-constrained", "version": { "requires": "9.9.9" } }
                      ]
                    }
                  ]
                }
                """);
            writeArtifact(mods, "org.example", "constraint-holder", "1.0.0", "constraint-holder-1.0.0.jar", "PK");
            writeArtifact(mods, "org.example", "managed-lib", "2.6.0", "managed-lib-2.6.0.jar", "PK");
            writeArtifact(mods, "org.example", "unused-constrained", "9.9.9", "unused-constrained-9.9.9.jar", "PK");

            MavenResolver r2 = new MavenResolver(tmpHome, Collections.emptyList(), true, true);
            MavenResolver.ResolveResult res2 = r2.resolve(
                    List.of(
                            new MavenResolver.Coord("org.example", "my-bom", "2.0.0", true, Collections.emptySet()),
                            new MavenResolver.Coord("org.example", "managed-lib", "", false, Collections.emptySet()),
                            new MavenResolver.Coord("org.example", "constraint-holder", "1.0.0", false, Collections.emptySet())
                    ),
                    "jvm", "compile");
            check(containsFile(res2.compileFiles, "managed-lib-2.6.0.jar"),
                    "GMM BOM seeds versionless dep and dependencyConstraint upgrades it 2.5.0 -> 2.6.0");
            check(!containsFile(res2.compileFiles, "unused-constrained-9.9.9.jar"),
                    "unselected dependencyConstraint is not added as a dependency");

            // 3. AGP compile<->runtime alignment fixpoint re-expansion
            // Root depends on app-mid:1.0.0 whose compile API pulls core-lib:1.0.0,
            // while runtimeElements pulls core-lib:2.0.0, and core-lib:2.0.0 adds a NEW compile dep extra-api:1.0.0.
            writeArtifact(mods, "org.example", "app-mid", "1.0.0", "app-mid-1.0.0.module", """
                {
                  "formatVersion": "1.1",
                  "component": { "group": "org.example", "module": "app-mid", "version": "1.0.0" },
                  "variants": [
                    {
                      "name": "androidApiElements",
                      "attributes": { "org.gradle.category": "library", "org.gradle.usage": "java-api", "org.gradle.jvm.environment": "android" },
                      "files": [{ "name": "app-mid-1.0.0.jar" }],
                      "dependencies": [
                        { "group": "org.example", "module": "core-lib", "version": { "requires": "1.0.0" } }
                      ]
                    },
                    {
                      "name": "androidRuntimeElements",
                      "attributes": { "org.gradle.category": "library", "org.gradle.usage": "java-runtime", "org.gradle.jvm.environment": "android" },
                      "files": [{ "name": "app-mid-1.0.0.jar" }],
                      "dependencies": [
                        { "group": "org.example", "module": "core-lib", "version": { "requires": "2.0.0" } }
                      ]
                    }
                  ]
                }
                """);
            writeArtifact(mods, "org.example", "app-mid", "1.0.0", "app-mid-1.0.0.jar", "PK");
            writeArtifact(mods, "org.example", "core-lib", "1.0.0", "core-lib-1.0.0.jar", "PK");
            writeArtifact(mods, "org.example", "core-lib", "2.0.0", "core-lib-2.0.0.module", """
                {
                  "formatVersion": "1.1",
                  "component": { "group": "org.example", "module": "core-lib", "version": "2.0.0" },
                  "variants": [
                    {
                      "name": "apiElements",
                      "attributes": { "org.gradle.category": "library", "org.gradle.usage": "java-api" },
                      "files": [{ "name": "core-lib-2.0.0.jar" }],
                      "dependencies": [
                        { "group": "org.example", "module": "extra-api", "version": { "requires": "1.0.0" } }
                      ]
                    }
                  ]
                }
                """);
            writeArtifact(mods, "org.example", "core-lib", "2.0.0", "core-lib-2.0.0.jar", "PK");
            writeArtifact(mods, "org.example", "extra-api", "1.0.0", "extra-api-1.0.0.jar", "PK");

            MavenResolver r3 = new MavenResolver(tmpHome, Collections.emptyList(), true, true);
            MavenResolver.ResolveResult res3 = r3.resolve(
                    List.of(new MavenResolver.Coord("org.example", "app-mid", "1.0.0", false, Collections.emptySet())),
                    "android", "compile");
            check(containsFile(res3.compileFiles, "core-lib-2.0.0.jar"),
                    "AGP alignment bumps core-lib 1.0.0 -> 2.0.0 on Android compile");
            check(containsFile(res3.compileFiles, "extra-api-1.0.0.jar"),
                    "fixpoint re-expansion pulls transitive compile dep extra-api:1.0.0 added in core-lib:2.0.0");

            // 4. KMP available-at redirect + extra-attribute tie-breaker
            writeArtifact(mods, "org.example", "kmp-mod", "1.0.0", "kmp-mod-1.0.0.module", """
                {
                  "formatVersion": "1.1",
                  "component": { "group": "org.example", "module": "kmp-mod", "version": "1.0.0" },
                  "variants": [
                    {
                      "name": "jvmSpecialApiElements",
                      "attributes": {
                        "org.gradle.category": "library",
                        "org.gradle.usage": "java-api",
                        "org.jetbrains.kotlin.platform.type": "jvm",
                        "com.example.customFlavor": "experimental"
                      },
                      "files": [{ "name": "kmp-mod-experimental-1.0.0.jar" }]
                    },
                    {
                      "name": "jvmApiElements",
                      "attributes": {
                        "org.gradle.category": "library",
                        "org.gradle.usage": "java-api",
                        "org.jetbrains.kotlin.platform.type": "jvm"
                      },
                      "available-at": {
                        "group": "org.example",
                        "module": "kmp-mod-jvm",
                        "version": "1.0.0"
                      }
                    }
                  ]
                }
                """);
            writeArtifact(mods, "org.example", "kmp-mod-jvm", "1.0.0", "kmp-mod-jvm-1.0.0.jar", "PK");

            MavenResolver r4 = new MavenResolver(tmpHome, Collections.emptyList(), true, true);
            MavenResolver.ResolveResult res4 = r4.resolve(
                    List.of(new MavenResolver.Coord("org.example", "kmp-mod", "1.0.0", false, Collections.emptySet())),
                    "jvm", "compile");
            check(containsFile(res4.compileFiles, "kmp-mod-jvm-1.0.0.jar"),
                    "fewer extra attributes wins and follows available-at KMP redirect");
            check(!containsFile(res4.compileFiles, "kmp-mod-experimental-1.0.0.jar"),
                    "extra-attribute variant loses tie-breaker");

            // 5. Deferred versionless root resolved via transitive dependencyConstraints (lifecycle-viewmodel-compose pattern)
            writeArtifact(mods, "org.example", "lifecycle-core", "2.11.0", "lifecycle-core-2.11.0.module", """
                {
                  "formatVersion": "1.1",
                  "component": { "group": "org.example", "module": "lifecycle-core", "version": "2.11.0" },
                  "variants": [
                    {
                      "name": "apiElements",
                      "attributes": { "org.gradle.category": "library", "org.gradle.usage": "java-api" },
                      "files": [{ "name": "lifecycle-core-2.11.0.jar" }],
                      "dependencyConstraints": [
                        { "group": "org.example", "module": "lifecycle-compose", "version": { "requires": "2.11.0" } }
                      ]
                    }
                  ]
                }
                """);
            writeArtifact(mods, "org.example", "lifecycle-core", "2.11.0", "lifecycle-core-2.11.0.jar", "PK");
            writeArtifact(mods, "org.example", "lifecycle-compose", "2.11.0", "lifecycle-compose-2.11.0.jar", "PK");

            MavenResolver r5 = new MavenResolver(tmpHome, Collections.emptyList(), true, true);
            MavenResolver.ResolveResult res5 = r5.resolve(
                    List.of(
                            new MavenResolver.Coord("org.example", "lifecycle-compose", "", false, Collections.emptySet()),
                            new MavenResolver.Coord("org.example", "lifecycle-core", "2.11.0", false, Collections.emptySet())
                    ),
                    "android", "compile");
            check(containsFile(res5.compileFiles, "lifecycle-compose-2.11.0.jar"),
                    "versionless root resolves via transitive dependencyConstraint");
            check(res5.warnings.isEmpty(),
                    "resolved deferred versionless root emits zero warnings");

            // 6. CodegenRunner ViewBinding regression: @android:id/*, tools:viewBindingType, tools:viewBindingIgnore
            Path vbRes = tmpHome.resolve("vb-res");
            Path vbOut = tmpHome.resolve("vb-out");
            Files.createDirectories(vbRes.resolve("layout"));
            Files.createDirectories(vbRes.resolve("layout-land"));
            Files.writeString(vbRes.resolve("layout/sample_panel.xml"), """
                <FrameLayout xmlns:android="http://schemas.android.com/apk/res/android"
                    xmlns:tools="http://schemas.android.com/tools">
                    <TextView android:id="@android:id/empty" />
                    <com.google.android.material.bottomnavigation.BottomNavigationView
                        android:id="@+id/navigation_view"
                        tools:viewBindingType="com.google.android.material.navigation.NavigationBarView" />
                </FrameLayout>
                """, StandardCharsets.UTF_8);
            Files.writeString(vbRes.resolve("layout-land/sample_panel.xml"), """
                <FrameLayout xmlns:android="http://schemas.android.com/apk/res/android"
                    xmlns:tools="http://schemas.android.com/tools">
                    <com.google.android.material.navigationrail.NavigationRailView
                        android:id="@+id/navigation_view"
                        tools:viewBindingType="com.google.android.material.navigation.NavigationBarView" />
                </FrameLayout>
                """, StandardCharsets.UTF_8);
            Files.writeString(vbRes.resolve("layout/ignored_layout.xml"), """
                <FrameLayout xmlns:android="http://schemas.android.com/apk/res/android"
                    xmlns:tools="http://schemas.android.com/tools"
                    tools:viewBindingIgnore="true">
                    <TextView android:id="@+id/never_generated" />
                </FrameLayout>
                """, StandardCharsets.UTF_8);
            CodegenRunner.Result vbResOut = CodegenRunner.runViewBinding(vbRes, "demo.app", vbOut);
            check(vbResOut.code == 0, "ViewBinding codegen succeeds");
            Path genBinding = vbOut.resolve("demo/app/databinding/SamplePanelBinding.java");
            check(Files.isRegularFile(genBinding), "SamplePanelBinding.java generated");
            check(!Files.exists(vbOut.resolve("demo/app/databinding/IgnoredLayoutBinding.java")),
                    "tools:viewBindingIgnore skips layout");
            String gb = Files.readString(genBinding, StandardCharsets.UTF_8);
            check(gb.contains("public final android.widget.TextView empty;") && gb.contains("findViewById(android.R.id.empty)"),
                    "@android:id/empty generates android.R.id.empty binding field");
            check(gb.contains("public final com.google.android.material.navigation.NavigationBarView navigationView;"),
                    "tools:viewBindingType preserved across layout and layout-land");

            // 7. Non-transitive KMP umbrella still follows GMM available-at redirect without pulling transitive deps
            writeArtifact(mods, "org.example", "kmp-notrans", "1.0.0", "kmp-notrans-1.0.0.module", """
                {
                  "formatVersion": "1.1",
                  "component": { "group": "org.example", "module": "kmp-notrans", "version": "1.0.0" },
                  "variants": [
                    {
                      "name": "jvmRuntimeElements",
                      "attributes": { "org.gradle.category": "library", "org.gradle.usage": "java-runtime", "org.jetbrains.kotlin.platform.type": "jvm" },
                      "available-at": { "group": "org.example", "module": "kmp-notrans-jvm", "version": "1.0.0" }
                    }
                  ]
                }
                """);
            writeArtifact(mods, "org.example", "kmp-notrans-jvm", "1.0.0", "kmp-notrans-jvm-1.0.0.module", """
                {
                  "formatVersion": "1.1",
                  "component": { "group": "org.example", "module": "kmp-notrans-jvm", "version": "1.0.0" },
                  "variants": [
                    {
                      "name": "jvmRuntimeElements",
                      "attributes": { "org.gradle.category": "library", "org.gradle.usage": "java-runtime", "org.jetbrains.kotlin.platform.type": "jvm" },
                      "files": [{ "name": "kmp-notrans-jvm-1.0.0.jar" }],
                      "dependencies": [
                        { "group": "org.example", "module": "should-not-pull", "version": { "requires": "1.0.0" } }
                      ]
                    }
                  ]
                }
                """);
            writeArtifact(mods, "org.example", "kmp-notrans-jvm", "1.0.0", "kmp-notrans-jvm-1.0.0.jar", "PK");
            writeArtifact(mods, "org.example", "should-not-pull", "1.0.0", "should-not-pull-1.0.0.jar", "PK");
            MavenResolver r7 = new MavenResolver(tmpHome, Collections.emptyList(), true, true);
            MavenResolver.ResolveResult res7 = r7.resolve(
                    List.of(new MavenResolver.Coord("org.example", "kmp-notrans", "1.0.0", false, false, false, "", Collections.emptySet())),
                    "jvm", "runtime");
            check(containsFile(res7.compileFiles, "kmp-notrans-jvm-1.0.0.jar"),
                    "non-transitive KMP umbrella follows available-at to kmp-notrans-jvm-1.0.0.jar");
            check(!containsFile(res7.compileFiles, "should-not-pull-1.0.0.jar"),
                    "non-transitive KMP redirect still blocks transitive dependencies");

            if (failures == 0) {
                System.out.println("[PASS] All MavenResolver GMM 1.1 tests passed!");
            } else {
                System.err.println("[FAIL] " + failures + " MavenResolver test(s) failed.");
                System.exit(1);
            }
        } finally {
            deleteTree(tmpHome);
        }
    }
}
