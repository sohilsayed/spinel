#include "../src/hash.hpp"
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

int main() {
    test_json_parser();
    test_path_matching();
    test_topo_sort();
    test_win_quoting();
    test_hash_and_manifest();
    test_custom_tasks();
    test_post_tasks_and_android_stubs_json();
    if (failures == 0) {
        std::cout << "[PASS] All spinel core tests passed!\n";
        return 0;
    }
    std::cerr << "[FAIL] " << failures << " test(s) failed.\n";
    return 1;
}
