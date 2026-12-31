#include "../src/android_tools.hpp"
#include "../src/classpath.hpp"
#include "../src/hash.hpp"
#include "../src/plugin_codegen.hpp"
#include "../src/project_loader.hpp"
#include "../src/toml_parser.hpp"
#include "../src/json.hpp"
#include "../src/process.hpp"
#include "../src/tasks.hpp"

#include <cassert>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::cerr << "[FAIL] " << msg << " (line " << __LINE__ << ")\n"; \
        failures++; \
    } \
} while (0)

static void test_json_parser() {
    // 1. Standard object with escapes, \uXXXX, numbers, booleans, null
    std::string input = R"({
        "str": "hello\n\"world\"\\path",
        "unicode": "A\u0042\u0020\u00e9",
        "num": -42.5e1,
        "flag_t": true,
        "flag_f": false,
        "empty": null,
        "arr": ["one", "two", 3],
        "nested": {"k": "v"}
    })";
    spinel::JsonParser p{input};
    spinel::JsonVal v = p.parse();
    CHECK(p.ok, "valid json parses cleanly");
    CHECK(v.type == spinel::JsonVal::OBJ, "root is object");
    CHECK(v.get_str("str") == "hello\n\"world\"\\path", "string escapes");
    CHECK(v.get_str("unicode") == "AB \xC3\xA9", "unicode \\uXXXX escape");
    CHECK(v.get("num") && v.get("num")->type == spinel::JsonVal::NUM && v.get("num")->num == -425.0, "number parsing");
    CHECK(v.get("flag_t") && v.get("flag_t")->boolean == true, "true boolean");
    CHECK(v.get("flag_f") && v.get("flag_f")->boolean == false, "false boolean");
    CHECK(v.get("empty") && v.get("empty")->type == spinel::JsonVal::NUL, "null value");
    auto arr = spinel::to_str_vec_opt(v, "arr");
    CHECK(arr.size() == 2 && arr[0] == "one" && arr[1] == "two", "to_str_vec filters strings");

    // 2. Malformed JSON must fail cleanly without hanging
    std::string bad1 = R"({"a": [1, 2, ?]})";
    spinel::JsonParser pb1{bad1};
    pb1.parse();
    CHECK(!pb1.ok, "malformed token fails instead of hanging");

    std::string bad2 = R"({"unterminated": "abc)";
    spinel::JsonParser pb2{bad2};
    pb2.parse();
    CHECK(!pb2.ok, "unterminated string fails");

    std::string bad3 = "";
    spinel::JsonParser pb3{bad3};
    pb3.parse();
    CHECK(!pb3.ok, "empty input fails");
}

static void test_path_matching() {
    // Windows backslash vs forward slash, case-insensitive
    CHECK(spinel::path_starts_with_dir(
        "F:\\sohil\\github\\mihon\\domain\\build\\classes\\kotlin\\main",
        "F:\\sohil\\github\\mihon\\domain", true), "windows backslash prefix match");
    CHECK(spinel::path_starts_with_dir(
        "f:/sohil/github/mihon/domain/build/classes",
        "F:\\sohil\\github\\mihon\\domain\\", true), "mixed slash & case match");
    CHECK(!spinel::path_starts_with_dir(
        "F:\\sohil\\github\\mihon\\domain-extra\\build",
        "F:\\sohil\\github\\mihon\\domain", true), "must not match sibling prefix domain-extra");
    CHECK(spinel::path_starts_with_dir(
        "/home/dev/app/core/build/out.jar",
        "/home/dev/app/core", false), "posix prefix match");
    CHECK(!spinel::path_starts_with_dir(
        "/home/dev/app/Core/build/out.jar",
        "/home/dev/app/core", false), "posix case-sensitive mismatch");
}

static void test_topo_sort() {
    std::map<std::string, std::vector<std::string>> dag = {
        {":app", {":domain", ":data"}},
        {":data", {":domain"}},
        {":domain", {}}
    };
    auto res = spinel::topo_sort(dag);
    CHECK(!res.has_cycle, "DAG has no cycle");
    CHECK(res.order.size() == 3, "all 3 nodes present");
    CHECK(res.order[0] == ":domain" && res.order[1] == ":data" && res.order[2] == ":app", "valid topological order");

    std::map<std::string, std::vector<std::string>> cyclic = {
        {":a", {":b"}},
        {":b", {":a"}},
        {":c", {}}
    };
    auto cres = spinel::topo_sort(cyclic);
    CHECK(cres.has_cycle, "cycle detected");
    CHECK(cres.cyclic_nodes.size() == 2, "2 cyclic nodes reported");
}

static void test_win_quoting() {
    CHECK(spinel::quote_win_arg("simple") == "simple", "simple arg unquoted");
    CHECK(spinel::quote_win_arg("C:\\Program Files\\SDK\\zipalign.exe") == "\"C:\\Program Files\\SDK\\zipalign.exe\"", "spaces quoted");
    CHECK(spinel::quote_win_arg("a\"b") == "\"a\\\"b\"", "embedded quote escaped");
    CHECK(spinel::quote_win_arg("C:\\dir with space\\") == "\"C:\\dir with space\\\\\"", "trailing backslash doubled");
}

static void test_hash_and_manifest() {
    CHECK(spinel::safe_mod_name(":core:common") == "core_common", "safe_mod_name colons");
    CHECK(spinel::hash_str_hex("abc") == spinel::hash_str_hex("abc"), "deterministic hash");
    CHECK(spinel::hash_str_hex("abc") != spinel::hash_str_hex("abd"), "distinct hash");

    fs::path tmp = fs::temp_directory_path() / "spinel_test_manifest.tsv";
    std::map<std::string, std::string> m = {{"__CONFIG__", "1234"}, {"a/b.kt", "deadbeef"}};
    spinel::save_manifest(tmp, m);
    auto loaded = spinel::load_manifest(tmp);
    std::string fh1 = spinel::fast_hash_file(tmp.string());
    std::string fh2 = spinel::fast_hash_file(tmp.string(), fh1);
    fs::remove(tmp);
    CHECK(loaded.size() == 2 && loaded["a/b.kt"] == "deadbeef", "manifest round-trip");
    CHECK(fh1 == fh2 && !spinel::entry_content_hash(fh1).empty(), "stat-first fast_hash_file reuses cached hash");
}

static void test_custom_tasks() {
    fs::path tmp_dir = fs::temp_directory_path() / "spinel_test_tasks_dir";
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir);
    fs::path tf = tmp_dir / "spinel.tasks.json";
    {
        std::ofstream f(tf);
        f << R"({
            "tasks": {
                "prep": { "description": "Prep step", "cmd": ["cmd", "/c", "echo prep"] },
                "build-all": {
                    "description": "Composite pipeline",
                    "dependsOn": ["prep"],
                    "inputs": ["spinel.tasks.json"],
                    "outputs": ["spinel.tasks.json"],
                    "steps": [["spinel", "help"]]
                }
            }
        })";
    }
    auto reg = spinel::load_tasks_registry(tmp_dir);
    CHECK(reg.tasks.size() == 2, "loaded 2 custom tasks");
    CHECK(reg.tasks["build-all"].depends_on.size() == 1 && reg.tasks["build-all"].depends_on[0] == "prep", "dependsOn parsed");
    CHECK(reg.tasks["build-all"].steps.size() == 1 && reg.tasks["build-all"].steps[0][0] == "spinel", "steps parsed");
    fs::remove_all(tmp_dir, ec);
}

static void test_post_tasks_and_android_stubs_json() {
    std::string input = R"({
        "path": ":desktop:app",
        "postTasks": [":desktop:app:resolveAndroidStubs|F:\\proj\\build\\android-stubs\\android-shims-resolved.jar"],
        "androidStubs": {
            "androidJar": "F:\\Sdk\\platforms\\android-36\\android.jar",
            "outputJar": "F:\\proj\\build\\android-stubs\\android-shims-resolved.jar",
            "shimModules": [":desktop:android-shims"],
            "depth": 4,
            "logStubCalls": true
        }
    })";
    spinel::JsonParser p{input};
    spinel::JsonVal v = p.parse();
    CHECK(p.ok && v.type == spinel::JsonVal::OBJ, "androidStubs module json parses");
    auto post = spinel::to_str_vec_opt(v, "postTasks");
    CHECK(post.size() == 1 && post[0].find("resolveAndroidStubs") != std::string::npos, "postTasks parsed");
    const auto* as = v.get("androidStubs");
    CHECK(as && as->type == spinel::JsonVal::OBJ, "androidStubs object present");
    CHECK(as->get_str("outputJar").find("android-shims-resolved.jar") != std::string::npos, "outputJar parsed");
    auto shims = spinel::to_str_vec_opt(*as, "shimModules");
    CHECK(shims.size() == 1 && shims[0] == ":desktop:android-shims", "shimModules parsed");
    CHECK(as->get("depth") && static_cast<int>(as->get("depth")->num) == 4, "depth parsed");
    CHECK(as->get("logStubCalls") && as->get("logStubCalls")->boolean == true, "logStubCalls parsed");
}

static void test_resolve_spinel_home() {
    CHECK(spinel::resolve_spinel_home("E:\\my-spinel", "D:\\.gradle", "C:\\Users\\dev") == fs::path("E:\\my-spinel"),
          "SPINEL_HOME takes highest precedence");
    CHECK(spinel::resolve_spinel_home("", "D:\\.gradle", "C:\\Users\\dev") == fs::path("D:\\.spinel"),
          "GRADLE_USER_HOME places .spinel as sibling");
    CHECK(spinel::resolve_spinel_home("", "D:\\.gradle\\", "C:\\Users\\dev") == fs::path("D:\\.spinel"),
          "GRADLE_USER_HOME trailing slash handled");
    CHECK(spinel::resolve_spinel_home("", "D:\\cache\\gradle-home", "C:\\Users\\dev") == fs::path("D:\\cache\\.spinel"),
          "nested GRADLE_USER_HOME places .spinel as sibling");
    CHECK(spinel::resolve_spinel_home("", "", "C:\\Users\\dev") == fs::path("C:\\Users\\dev\\.spinel"),
          "falls back to user home .spinel when env unset");
    std::string pkey = spinel::project_state_key(fs::path("F:\\sohil\\github\\mihon"));
    CHECK(pkey.rfind("mihon-", 0) == 0 && pkey.size() == 14,
          "project_state_key uses readable folder name plus 8-char hash");
}

static void test_toml_and_project_loader() {
    // 1. Parse version catalog TOML (strings, inline tables, version.ref, bundles, BOM, plugins)
    std::string toml = R"(
[versions]
kotlin = "2.4.0"
okhttp = "5.3.2"
coroutines = { require = "1.10.1" }

[libraries]
jsoup = "org.jsoup:jsoup:1.22.2"
okhttp-core = { module = "com.squareup.okhttp3:okhttp", version.ref = "okhttp" }
okhttp-logging = { module = "com.squareup.okhttp3:logging-interceptor", version.ref = "okhttp" }
coil-bom = { module = "io.coil-kt.coil3:coil-bom", version = "3.5.0" }
coil-core = { module = "io.coil-kt.coil3:coil" }
coroutines-core = { group = "org.jetbrains.kotlinx", name = "kotlinx-coroutines-core", version.ref = "coroutines" }

[bundles]
okhttp = [
    "okhttp-core",
    "okhttp-logging",
]

[plugins]
serialization = { id = "org.jetbrains.kotlin.plugin.serialization", version.ref = "kotlin" }
)";
    auto cat = spinel::parse_version_catalog_str("libs", toml);
    CHECK(cat.versions["kotlin"] == "2.4.0", "toml version parsed");
    CHECK(cat.versions["coroutines"] == "1.10.1", "toml rich version parsed");
    CHECK(cat.libraries["jsoup"].coord() == "org.jsoup:jsoup:1.22.2", "toml string coord");
    CHECK(cat.libraries["okhttp.core"].coord() == "com.squareup.okhttp3:okhttp:5.3.2", "toml version.ref normalized alias");
    CHECK(cat.libraries["coil.core"].group == "io.coil-kt.coil3" && cat.libraries["coil.core"].version.empty(), "toml versionless BOM lib");
    CHECK(cat.libraries["coroutines.core"].coord() == "org.jetbrains.kotlinx:kotlinx-coroutines-core:1.10.1", "toml group/name/version.ref");
    CHECK(cat.bundles["okhttp"].size() == 2, "toml multiline bundle parsed");
    CHECK(cat.plugins["serialization"].id == "org.jetbrains.kotlin.plugin.serialization", "toml plugin parsed");

    // 2. Typesafe project accessor conversion
    CHECK(spinel::typesafe_accessor_to_project_path("sourceApi") == ":source-api", "typesafe camelCase accessor");
    CHECK(spinel::typesafe_accessor_to_project_path("core.common") == ":core:common", "typesafe nested accessor");

    // 3. Full synthetic multi-module Gradle project loaded without Gradle
    fs::path root = fs::temp_directory_path() / "spinel_test_native_proj";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "gradle");
    fs::create_directories(root / "core" / "src" / "main" / "kotlin");
    fs::create_directories(root / "app" / "src" / "main" / "kotlin");
    {
        std::ofstream f(root / "gradle" / "libs.versions.toml");
        f << toml;
    }
    {
        std::ofstream f(root / "settings.gradle.kts");
        f << R"(
dependencyResolutionManagement {
    repositories {
        mavenCentral()
        google()
        maven("https://www.jitpack.io")
    }
}
rootProject.name = "DemoApp"
val includeExtra = providers.gradleProperty("demo.extra").orNull == "true"
if (includeExtra) {
    include(":extra")
} else {
    include(":core", ":app")
}
)";
    }
    {
        std::ofstream f(root / "core" / "build.gradle.kts");
        f << R"(
plugins {
    kotlin("jvm")
}
kotlin {
    compilerOptions {
        jvmTarget.set(JvmTarget.JVM_21)
        freeCompilerArgs.add("-opt-in=kotlin.RequiresOptIn")
    }
}
dependencies {
    implementation(libs.jsoup)
}
)";
    }
    {
        std::ofstream f(root / "app" / "build.gradle.kts");
        f << R"(
plugins {
    kotlin("jvm")
    id("application")
}
application {
    mainClass = "demo.MainKt"
}
dependencies {
    implementation(projects.core)
    implementation(platform(libs.coil.bom))
    implementation(libs.coil.core)
    implementation(libs.bundles.okhttp)
}
)";
    }
    auto proj = spinel::load_gradle_project(root);
    CHECK(proj.root_name == "DemoApp", "settings rootProject.name");
    CHECK(proj.kotlin_version == "2.4.0", "kotlin version detected from TOML");
    CHECK(proj.repos.size() == 3, "3 maven repos parsed");
    CHECK(proj.modules.size() == 2 && proj.modules.count(":core") && proj.modules.count(":app"), "conditional include parsed");
    const auto& core_m = proj.modules.at(":core");
    CHECK(core_m.jvm_target == "21", "jvmTarget JVM_21 parsed");
    CHECK(core_m.maven_deps.size() == 1 && core_m.maven_deps[0].coord() == "org.jsoup:jsoup:1.22.2", "core maven dep parsed");
    const auto& app_m = proj.modules.at(":app");
    CHECK(app_m.main_class == "demo.MainKt", "application mainClass parsed");
    CHECK(app_m.project_deps.size() == 1 && app_m.project_deps[0] == ":core", "typesafe projects.core dep parsed");
    CHECK(app_m.maven_deps.size() == 4, "platform + BOM lib + 2 bundle libs parsed");
    CHECK(app_m.maven_deps[0].is_platform, "platform() flag preserved");

    // 4. Explicit setSrcDirs/srcDir().exclude(), custom *Impl helper, and CopySpec parsing
    fs::create_directories(root / "shared" / "src" / "main" / "kotlin");
    fs::create_directories(root / "distmod" / "build" / "native-libs");
    {
        std::ofstream f(root / "distmod" / "build.gradle.kts");
        f << R"(
plugins {
    id("org.jetbrains.kotlin.multiplatform")
}
kotlin {
    jvm("desktop")
    sourceSets {
        val commonMain by getting {
            kotlin {
                val ex = arrayOf("SkipMe.kt")
                srcDir(rootDir.resolve("shared/src/main/kotlin")).exclude(*ex)
            }
            dependencies {
                desktopJarImpl(libs.jsoup, "aar")
            }
        }
    }
}
tasks.register<Copy>("prepareRelease") {
    from(layout.buildDirectory.dir("native-libs")) {
        into("native")
        include("*.dll")
    }
}
)";
    }
    spinel::LoadedModule dm;
    dm.path = ":distmod";
    dm.dir = root / "distmod";
    spinel::parse_build_script_into_module(spinel::pl_read_file(root / "distmod" / "build.gradle.kts"), root, proj.catalogs, dm);
    CHECK(dm.kmp_jvm_target_name == "desktop", "jvm(\"desktop\") target name parsed");
    CHECK(dm.explicit_source_roots.size() == 1 && dm.explicit_source_roots[0].excludes.size() == 1 &&
          dm.explicit_source_roots[0].excludes[0] == "SkipMe.kt", "srcDir().exclude(*ex) parsed");
    CHECK(dm.maven_deps.size() == 1 && dm.maven_deps[0].coord() == "org.jsoup:jsoup:1.22.2", "custom *Impl dep helper parsed");
    CHECK(dm.copy_rules.size() == 1 && dm.copy_rules[0].into_rel == "native" &&
          dm.copy_rules[0].includes.size() == 1 && dm.copy_rules[0].includes[0] == "*.dll", "CopySpec parsed");
    fs::remove_all(root, ec);
}

static void test_typed_classpath() {
    spinel::TypedClasspath cp;
    cp.add("/sdk/android.jar", spinel::CpKind::BootSdk, ":app");
    cp.add("/out/source_api/R.jar", spinel::CpKind::ProjectR, ":source-api");
    cp.add("/out/domain/classes.jar", spinel::CpKind::ProjectClasses, ":domain");
    cp.add("/cache/okhttp-5.3.2.jar", spinel::CpKind::ExternalLib, "okhttp-5.3.2");
    CHECK(!cp.has_own_r(":app"), "dependency ProjectR must not satisfy :app own R check");
    cp.add("/out/app/R.jar", spinel::CpKind::OwnGeneratedR, ":app");
    CHECK(cp.has_own_r(":app"), "OwnGeneratedR satisfies :app own R check");
    auto dex = cp.dex_candidates();
    CHECK(dex.size() == 2, "dex_candidates filters out BootSdk, ProjectR, and OwnGeneratedR");
    CHECK(dex[0].kind == spinel::CpKind::ProjectClasses && dex[1].kind == spinel::CpKind::ExternalLib,
          "dex_candidates preserves ProjectClasses and ExternalLib in order");
    CHECK(spinel::artifact_key("/cache/foo-1.2.3-api.jar") == "foo-1.2.3", "artifact_key strips -api suffix");
    spinel::LoadedProject lp;
    CHECK(lp.non_transitive_r_class() == true, "non_transitive_r_class defaults to true (AGP 8+)");
    lp.properties["android.nonTransitiveRClass"] = "false";
    CHECK(lp.non_transitive_r_class() == false, "non_transitive_r_class honors gradle.properties=false");
}

static void test_plugin_codegen_and_res_cache() {
    // 1. Catalog plugin alias resolution + lowercase normalization
    std::string toml = R"(
[plugins]
about-libraries = { id = "com.mikepenz.aboutLibraries.plugin", version = "11.0.0" }
)";
    std::map<std::string, spinel::VersionCatalog> cats;
    cats["libs"] = spinel::parse_version_catalog_str("libs", toml);

    fs::path tmp = fs::temp_directory_path() / "spinel_test_plugin_codegen";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp / "src" / "main" / "res" / "values-ar");
    fs::create_directories(tmp / "src" / "main" / "res" / "values-b+zh+Hans");
    {
        std::ofstream mf(tmp / "src" / "main" / "AndroidManifest.xml");
        mf << R"(<manifest><application android:localeConfig="@xml/custom_locales" android:backupRules="@xml/missing_backup"/></manifest>)";
    }
    spinel::LoadedModule lm;
    lm.path = ":app";
    lm.dir = tmp;
    lm.manifest_file = (tmp / "src" / "main" / "AndroidManifest.xml").string();
    lm.res_dirs.push_back((tmp / "src" / "main" / "res").string());
    std::string script = R"(
plugins {
    id("com.android.application")
    alias(libs.plugins.aboutLibraries)
}
android {
    defaultConfig {
        resValue("string", "app_label", "Spinel & Co")
    }
    androidResources {
        generateLocaleConfig = true
    }
}
)";
    spinel::parse_build_script_into_module(script, tmp, cats, lm);
    CHECK(lm.has_plugin("com.mikepenz.aboutlibraries.plugin"), "catalog camelCase plugin alias resolves to normalized lowercase ID");
    CHECK(lm.res_values.size() == 1 && lm.res_values[0] == "string|app_label|Spinel & Co", "resValue parsed from defaultConfig");
    CHECK(lm.generate_locale_config, "androidResources.generateLocaleConfig parsed");

    fs::path synth = tmp / "gen-res";
    bool ok = spinel::synthesize_android_resources(lm, {tmp / "src" / "main" / "res"}, synth);
    CHECK(ok, "synthesize_android_resources returns true");
    CHECK(fs::is_regular_file(synth / "raw" / "aboutlibraries.json"), "registry generates aboutlibraries.json");
    CHECK(fs::is_regular_file(synth / "xml" / "custom_locales.xml"), "generic manifest localeConfig name honored");
    std::string lc_body = spinel::pl_read_file(synth / "xml" / "custom_locales.xml");
    CHECK(lc_body.find("android:name=\"ar\"") != std::string::npos &&
          lc_body.find("android:name=\"zh-Hans\"") != std::string::npos, "BCP-47 locales scanned into custom_locales.xml");
    std::string rv_body = spinel::pl_read_file(synth / "values" / "spinel_res_values.xml");
    CHECK(rv_body.find("Spinel &amp; Co") != std::string::npos, "resValue XML-escaped properly");

    // 2. Manifest missing-resource pre-check catches @xml/missing_backup while passing @xml/custom_locales
    auto missing = spinel::find_missing_manifest_file_refs(
        spinel::pl_read_file(lm.manifest_file), {tmp / "src" / "main" / "res", synth});
    CHECK(missing.size() == 1 && missing[0] == "@xml/missing_backup", "manifest pre-check flags only missing @xml/@raw refs");

    // 3. Codegen input digest + cache hit check
    fs::path gen_r = tmp / "gen-r";
    fs::create_directories(gen_r);
    { std::ofstream jf(gen_r / "R.java"); jf << "public final class R {}"; }
    std::string sig1 = spinel::compute_codegen_inputs_sig({tmp / "src" / "main" / "res", synth}, {}, {"r-v1", "demo.app"});
    spinel::save_codegen_sig(gen_r / ".r.sig", sig1);
    std::vector<std::string> cached;
    CHECK(spinel::is_codegen_cache_fresh(gen_r / ".r.sig", sig1, gen_r, cached) && cached.size() == 1,
          "codegen cache returns cached R.java on matching digest");
    std::string sig2 = spinel::compute_codegen_inputs_sig({tmp / "src" / "main" / "res", synth}, {}, {"r-v1", "demo.other"});
    std::vector<std::string> cached2;
    CHECK(!spinel::is_codegen_cache_fresh(gen_r / ".r.sig", sig2, gen_r, cached2),
          "codegen cache invalidates on digest mismatch");

    // 4. Variant-aware build/generated/ directory filtering + productFlavors + androidComponents + optIn
    std::vector<std::string> flvs = {"github", "fdroid", "playstore"};
    CHECK(spinel::is_generated_dir_for_active_variant("debug", "debug", "", {}), "debug dir kept for debug variant");
    CHECK(!spinel::is_generated_dir_for_active_variant("release", "debug", "", {}), "lowercase release dir rejected for debug variant");
    CHECK(!spinel::is_generated_dir_for_active_variant("Release", "debug", "", {}), "Release dir rejected for debug variant");
    CHECK(spinel::is_generated_dir_for_active_variant("githubDebug", "debug", "github", flvs), "active flavor debug dir kept");
    CHECK(!spinel::is_generated_dir_for_active_variant("playstoreDebug", "debug", "github", flvs), "inactive flavor debug dir rejected");
    CHECK(!spinel::is_generated_dir_for_active_variant("generateSafeArgsPlaystoreDebug", "debug", "github", flvs), "inactive SafeArgs dir rejected");
    CHECK(spinel::is_generated_dir_for_active_variant("generateSafeArgsGithubDebug", "debug", "github", flvs), "active SafeArgs dir kept");

    spinel::LoadedModule fm;
    fm.path = ":app";
    fm.dir = tmp;
    fs::create_directories(tmp / "src" / "shared" / "java");
    std::string fscript = R"(
android {
    productFlavors {
        create("github") {
            resValue("bool", "enable_updater", "true")
        }
        create("playstore") {
            resValue("bool", "enable_updater", "false")
        }
    }
    sourceSets {
        named("github") {
            kotlin.directories.add("src/shared/java")
        }
    }
}
androidComponents {
    onVariants { variant ->
        variant.buildConfigFields?.putAll(mapOf("IS_CI_BUILD" to BuildConfigField("boolean", false, null)))
        variant.resValues.put(variant.makeResValueKey("bool", "enable_lastfm"), ResValue("false", null))
    }
}
kotlin {
    compilerOptions {
        optIn.add("kotlin.RequiresOptIn")
    }
}
)";
    spinel::parse_build_script_into_module(fscript, tmp, cats, fm);
    spinel::select_active_variant(fm, "debug");
    CHECK(fm.active_flavor == "github", "default active_flavor selects first declared flavor");
    CHECK(fm.res_values.size() == 2, "androidComponents makeResValueKey + active flavor resValue collected");
    CHECK(fm.build_config_fields.size() == 1 && fm.build_config_fields[0] == "boolean|IS_CI_BUILD|false", "androidComponents BuildConfigField parsed");
    CHECK(std::find(fm.free_compiler_args.begin(), fm.free_compiler_args.end(), "-opt-in=kotlin.RequiresOptIn") != fm.free_compiler_args.end(), "optIn.add mapped to -opt-in");
    CHECK(!fm.source_dirs.empty(), "flavor sourceSet kotlin.directories.add merged");

    // 5. Exported filtered Jar configuration (`artifacts { add("bridgeApiElements", apiJar) }`) + consumer binding
    spinel::LoadedModule shim_m;
    shim_m.path = ":desktop:android-shims";
    shim_m.dir = tmp;
    spinel::parse_build_script_into_module(R"(
val apiJar by tasks.registering(Jar::class) {
    from(sourceSets.main.get().output) {
        exclude("androidx/**", "tachiyomi/**")
    }
}
artifacts {
    add("bridgeApiElements", apiJar)
}
)", tmp, cats, shim_m);
    CHECK(shim_m.config_artifacts.count("bridgeApiElements") == 1 &&
          shim_m.config_artifacts["bridgeApiElements"].excludes.size() == 2,
          "exported Jar configuration artifact excludes parsed");

    spinel::LoadedModule bridge_m;
    bridge_m.path = ":desktop:bridges:core";
    bridge_m.dir = tmp;
    spinel::parse_build_script_into_module(R"(
dependencies {
    compileOnly(project(":desktop:android-shims", configuration = "bridgeApiElements"))
}
)", tmp, cats, bridge_m);
    CHECK(bridge_m.project_dep_configs[":desktop:android-shims"] == "bridgeApiElements",
          "project(..., configuration = ...) recorded on consumer");

    // 6. Dynamic build-logic dep helper learning, catalog val interpolation, non-transitive edges, Sync copy rules
    std::map<std::string, spinel::DepHelperSpec> helpers;
    spinel::extract_dep_helpers_from_kotlin_src(R"(
fun KotlinDependencyHandler.desktopJarImpl(dep: Provider<MinimalExternalModuleDependency>, ext: String = "jar") {
    val d = dep.get()
    implementation("${d.group}:${d.name}:${d.version}@$ext") { isTransitive = false }
}
)", helpers);
    CHECK(helpers.count("desktopJarImpl") == 1 && !helpers["desktopJarImpl"].transitive && helpers["desktopJarImpl"].default_ext == "jar",
          "build-logic dep helper transitivity and default ext learned dynamically");

    std::string toml2 = R"(
[libraries]
markdown-coil = { module = "com.mikepenz:multiplatform-markdown-renderer-coil3", version = "0.39.2" }
ui-aar = { module = "androidx.core:core", version = "1.18.0" }
)";
    std::map<std::string, spinel::VersionCatalog> cats2;
    cats2["libs"] = spinel::parse_version_catalog_str("libs", toml2);
    spinel::LoadedModule dm;
    dm.path = ":desktop:app";
    dm.dir = tmp;
    spinel::parse_build_script_into_module(R"(
val nativeOut = layout.buildDirectory.dir("native-libs")
val resDirs = listOf("app/src/main/res")
dependencies {
    val mc = libs.markdown.coil.get()
    implementation("${mc.group}:${mc.name}:${mc.version}") {
        exclude(group = "io.coil-kt.coil3")
    }
    desktopJarImpl(libs.ui.aar, "aar")
}
configurations.named("jvmCompileClasspath") {
    exclude(group = "dev.icerock.moko", module = "resources-jvm")
}
tasks.register<Sync>("prepareRelease") {
    from(nativeOut) { include("Chimahon.exe") }
    for (dir in resDirs) {
        from(dir) { into("res"); include("drawable*/**") }
    }
}
)", tmp, cats2, dm, helpers);
    CHECK(dm.maven_deps.size() == 2, "both interpolated val dep and helper dep parsed");
    CHECK(dm.maven_deps[0].artifact == "multiplatform-markdown-renderer-coil3" &&
          dm.maven_deps[0].excludes.size() == 1 && dm.maven_deps[0].excludes[0] == "io.coil-kt.coil3:*",
          "val catalog interpolation + exclude block parsed");
    CHECK(!dm.maven_deps[1].transitive && dm.maven_deps[1].ext == "aar",
          "learned helper marks dep non-transitive with @aar ext");
    CHECK(dm.global_excludes.size() == 1 && dm.global_excludes[0] == "dev.icerock.moko:resources-jvm",
          "CompileClasspath global exclude parsed");
    CHECK(dm.copy_rules.size() == 2 && dm.copy_rules[1].into_rel == "res",
          "register<Sync> and for-loop resDirs copy rules parsed");

    // 7. Sprint 1 & 2 DSL: MOKO resourcesSourceSets, SQLDelight DBs, Ivy repos, named configs, packaging meta
    std::vector<spinel::IvyRepoSpec> ivys;
    spinel::parse_ivy_repos_from_block(R"(
ivy(url = "https://github.com/Chimahon/aniyomi-mpv-lib/releases/download") {
    patternLayout { artifact("[revision]/mpv-desktop-[classifier].[ext]") }
    content { includeModule("io.github.chimahon", "mpv-desktop") }
}
)", ivys);
    CHECK(ivys.size() == 1 && ivys[0].include_module == "mpv-desktop" &&
          ivys[0].wire_spec().find("ivy:https://") == 0,
          "ivy patternLayout repo parsed");

    spinel::LoadedModule sq_mod;
    sq_mod.path = ":desktop:bridges:data";
    sq_mod.dir = tmp;
    spinel::parse_build_script_into_module(R"(
sqldelight {
    databases {
        create("Database") {
            packageName.set("tachiyomi.data")
            dialect("app.cash.sqldelight:sqlite-3-38-dialect:2.3.2")
            srcDirs.from(mihonDir().resolve("data/src/main/sqldelight"))
        }
    }
}
multiplatformResources {
    resourcesPackage.set("tachiyomi.i18n")
    resourcesSourceSets.named("commonMain") {
        setSrcDirs(listOf(mihonDir().resolve("i18n/src/commonMain/moko-resources")))
    }
}
val mpvNative by configurations.creating { isTransitive = false }
dependencies {
    add("mpvNative", "io.github.chimahon:mpv-desktop:1.0:windows-x86_64@zip")
}
val jlinkModules = "java.base,java.desktop,java.sql"
tasks.register<Sync>("prepareRelease") {
    from(main.runtimeDependencyFiles!!) {
        into("lib")
        exclude("android-shims*.jar", "icu4j-*.jar")
    }
}
)", tmp, cats2, sq_mod, helpers);
    CHECK(sq_mod.sqldelight_dbs.size() == 1 && sq_mod.sqldelight_dbs[0].name == "Database" &&
          sq_mod.sqldelight_dbs[0].package_name == "tachiyomi.data",
          "sqldelight database block parsed");
    CHECK(sq_mod.moko_res_pkg == "tachiyomi.i18n" &&
          !sq_mod.moko_res_dir.empty() && sq_mod.moko_res_dir.find("moko-resources") != std::string::npos,
          "MOKO resourcesPackage.set() and resourcesSourceSets setSrcDirs parsed");
    CHECK(sq_mod.named_configs.count("mpvNative") == 1 && !sq_mod.named_configs["mpvNative"].transitive &&
          sq_mod.named_configs["mpvNative"].deps.size() == 1,
          "named configuration + add() parsed");
    CHECK(sq_mod.jlink_modules == "java.base,java.desktop,java.sql" && sq_mod.pkg_lib_excludes.size() == 2,
          "jlinkModules and prepareRelease lib excludes parsed");

    // 8. Fully dynamic ManagedTaskDecl, FilteredConfigRule, ZipExtractRule, RepackJarRule, and host-OS when
    std::set<std::string> known_tasks = {"example.build.GenStubsTask", "example.build.PatchLibTask"};
    spinel::LoadedModule dyn_mod;
    dyn_mod.path = ":desktop:app";
    dyn_mod.dir = tmp;
    spinel::parse_build_script_into_module(R"(
import example.build.GenStubsTask
import example.build.PatchLibTask

val osClassifier = when {
    osName.contains("win") -> "win-x64"
    osName.contains("mac") -> "mac-arm64"
    else -> "linux-x64"
}
val patchCfg = configurations.create("patchCfg") { isTransitive = false }
val overrideCfg = configurations.create("overrideCfg")
val nativeZipCfg by configurations.creating { isTransitive = false }
val stripCfg = configurations.create("stripCfg") { isTransitive = false }
dependencies {
    add("patchCfg", "com.example:foo:1.0")
    add("overrideCfg", "com.example:bar:2.0")
    add(nativeZipCfg.name, "com.example:native:1.0:$osClassifier@zip")
    add("stripCfg", "com.example:big:3.0")
}
val genStubs by tasks.registering(GenStubsTask::class) {
    rootDirProp.set(rootDir)
    outputDir.set(layout.buildDirectory.dir("generated/stubs"))
}
tasks.named("compileKotlinJvm") { dependsOn(genStubs) }

val patchFoo by tasks.registering(PatchLibTask::class) {
    inputJar.fileProvider(patchCfg.elements.map { elems ->
        elems.single { it.asFile.name.startsWith("foo-") }.asFile
    })
    outputJar.set(layout.buildDirectory.file("generated/foo-patched.jar"))
}
val overrideFiles = overrideCfg.elements.map { elems ->
    elems.map { it.asFile }.filter {
        it.name.startsWith("bar-") && !it.name.startsWith("bar-old-")
    }
}
val nativeOutDir = layout.buildDirectory.dir("native-zip")
val extractNative = tasks.register<Sync>("extractNative") {
    from(nativeZipCfg.files.map { zipTree(it) }) {
        include("*.dll", "*.so")
        eachFile { path = name }
    }
    into(nativeOutDir)
}
val stripBig by tasks.registering(Jar::class) {
    val bigJar = stripCfg.files.single { it.name.startsWith("big-") }
    destinationDirectory.set(layout.buildDirectory.dir("stripped-big"))
    from(zipTree(bigJar)) { exclude("unused/**") }
}
tasks.register<Sync>("prepareRelease") {
    from(overrideFiles) { into("lib-first") }
    from(patchFoo.map { it.outputJar.get().asFile }) { into("lib-first") }
    from(stripBig.map { it.archiveFile }) { into("lib") }
}
)", tmp, cats2, dyn_mod, helpers, known_tasks);
    CHECK(dyn_mod.managed_tasks.size() == 2, "both custom ManagedTaskDecls parsed dynamically");
    CHECK(dyn_mod.managed_tasks[0].pre_compile && dyn_mod.managed_tasks[0].output_is_dir,
          "compileKotlinJvm dependsOn wires pre_compile managed task");
    CHECK(dyn_mod.managed_tasks[1].pre_package && dyn_mod.managed_tasks[1].into_rel == "lib-first" &&
          dyn_mod.managed_tasks[1].config_inputs.count("inputJar") == 1 &&
          dyn_mod.managed_tasks[1].config_inputs["inputJar"].match_prefix == "foo-",
          "fileProvider selector + prepareRelease into(lib-first) wired dynamically");
    CHECK(dyn_mod.filtered_configs.size() == 1 && dyn_mod.filtered_configs[0].into_rel == "lib-first" &&
          dyn_mod.filtered_configs[0].include_prefixes.size() == 1 && dyn_mod.filtered_configs[0].exclude_prefixes.size() == 1,
          "filtered named-config rule parsed and wired to lib-first");
    CHECK(dyn_mod.zip_extracts.size() == 1 && dyn_mod.zip_extracts[0].config_name == "nativeZipCfg" &&
          dyn_mod.zip_extracts[0].flatten && dyn_mod.zip_extracts[0].includes.size() == 2,
          "zipTree Sync extraction task parsed dynamically");
    CHECK(dyn_mod.repack_jars.size() == 1 && dyn_mod.repack_jars[0].into_rel == "lib" &&
          dyn_mod.repack_jars[0].match_prefix == "big-" && dyn_mod.repack_jars[0].excludes.size() == 1,
          "Jar repack/strip task parsed and wired dynamically");
    CHECK(dyn_mod.named_configs["nativeZipCfg"].deps.size() == 1 &&
          (dyn_mod.named_configs["nativeZipCfg"].deps[0].find("win-x64") != std::string::npos ||
           dyn_mod.named_configs["nativeZipCfg"].deps[0].find("linux-x64") != std::string::npos ||
           dyn_mod.named_configs["nativeZipCfg"].deps[0].find("mac-arm64") != std::string::npos),
          "host-OS when expression evaluated into named config dep");

    fs::remove_all(tmp, ec);
}

int main() {
    test_json_parser();
    test_path_matching();
    test_topo_sort();
    test_win_quoting();
    test_hash_and_manifest();
    test_custom_tasks();
    test_post_tasks_and_android_stubs_json();
    test_resolve_spinel_home();
    test_toml_and_project_loader();
    test_typed_classpath();
    test_plugin_codegen_and_res_cache();
    if (failures == 0) {
        std::cout << "[PASS] All spinel core tests passed!\n";
        return 0;
    }
    std::cerr << "[FAIL] " << failures << " test(s) failed.\n";
    return 1;
}
