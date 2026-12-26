#pragma once

#include "hash.hpp"
#include "json.hpp"
#include "process.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace spinel {

namespace fs = std::filesystem;

struct CustomTask {
    std::string name;
    std::string description;
    std::string cwd;
    std::vector<std::string> depends_on;
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    std::vector<std::vector<std::string>> steps;
};

struct TaskRegistry {
    fs::path source_file;
    std::map<std::string, CustomTask> tasks;
};

inline fs::path find_tasks_file(const fs::path& proj_root) {
    if (proj_root.empty()) return {};
    for (const auto& rel : {"spinel.tasks.json", ".spinel/tasks.json"}) {
        fs::path p = proj_root / rel;
        if (fs::is_regular_file(p)) return p;
    }
    return {};
}

inline TaskRegistry load_tasks_registry(const fs::path& proj_root) {
    TaskRegistry reg;
    fs::path tf = find_tasks_file(proj_root);
    if (tf.empty()) return reg;
    std::ifstream f(tf);
    if (!f) return reg;
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string text = ss.str();
    JsonParser jp{text};
    JsonVal root = jp.parse();
    if (!jp.ok || root.type != JsonVal::OBJ) {
        std::cerr << "[spinel] WARNING: malformed " << tf.string()
                  << " at byte " << jp.error_pos << ": " << jp.error << "\n";
        return reg;
    }
    reg.source_file = tf;
    const JsonVal* tasks_obj = root.get("tasks");
    if (!tasks_obj || tasks_obj->type != JsonVal::OBJ) return reg;

    for (const auto& [name, tv] : tasks_obj->obj) {
        if (tv.type != JsonVal::OBJ) continue;
        CustomTask ct;
        ct.name = name;
        ct.description = tv.get_str("description");
        ct.cwd = tv.get_str("cwd");
        ct.depends_on = to_str_vec_opt(tv, "dependsOn");
        ct.inputs = to_str_vec_opt(tv, "inputs");
        ct.outputs = to_str_vec_opt(tv, "outputs");
        const JsonVal* cmd_v = tv.get("cmd");
        if (cmd_v && cmd_v->type == JsonVal::ARR) {
            auto c = to_str_vec(*cmd_v);
            if (!c.empty()) ct.steps.push_back(std::move(c));
        }
        const JsonVal* steps_v = tv.get("steps");
        if (steps_v && steps_v->type == JsonVal::ARR) {
            for (const auto& sv : steps_v->arr) {
                auto c = to_str_vec(sv);
                if (!c.empty()) ct.steps.push_back(std::move(c));
            }
        }
        reg.tasks[name] = std::move(ct);
    }
    return reg;
}

inline int run_custom_task(
    const TaskRegistry& reg,
    const std::string& name,
    const fs::path& proj_root,
    const fs::path& out_dir,
    const std::string& self_exe,
    std::set<std::string>& done,
    std::set<std::string>& visiting,
    bool force = false
) {
    if (done.count(name)) return 0;
    auto it = reg.tasks.find(name);
    if (it == reg.tasks.end()) {
        std::cerr << "[spinel] ERROR: unknown task '" << name << "'\n";
        return 2;
    }
    if (!visiting.insert(name).second) {
        std::cerr << "[spinel] ERROR: circular task dependency on '" << name << "'\n";
        return 1;
    }

    const CustomTask& t = it->second;
    for (const auto& dep : t.depends_on) {
        int drc = run_custom_task(reg, dep, proj_root, out_dir, self_exe, done, visiting, force);
        if (drc != 0) return drc;
    }
    visiting.erase(name);

    // Check stat-first incremental cache if inputs & outputs are declared
    fs::path task_cache_dir = out_dir / "_tasks";
    fs::path man_path = task_cache_dir / (safe_mod_name(name) + ".manifest");
    std::map<std::string, std::string> curr_in;
    bool can_skip = !force && !t.inputs.empty() && !t.outputs.empty();
    if (can_skip) {
        for (const auto& o : t.outputs) {
            fs::path op = fs::path(o).is_absolute() ? fs::path(o) : (proj_root / o);
            if (!fs::exists(op)) { can_skip = false; break; }
        }
    }
    if (!t.inputs.empty()) {
        auto prev_in = fs::exists(man_path) ? load_manifest(man_path) : std::map<std::string, std::string>{};
        for (const auto& inp : t.inputs) {
            fs::path ip = fs::path(inp).is_absolute() ? fs::path(inp) : (proj_root / inp);
            if (fs::is_regular_file(ip)) {
                std::string k = ip.string();
                auto pit = prev_in.find(k);
                curr_in[k] = fast_hash_file(k, pit == prev_in.end() ? "" : pit->second);
            } else if (fs::is_directory(ip)) {
                for (const auto& e : fs::recursive_directory_iterator(ip)) {
                    if (e.is_regular_file()) {
                        std::string k = e.path().string();
                        auto pit = prev_in.find(k);
                        curr_in[k] = fast_hash_file(k, pit == prev_in.end() ? "" : pit->second);
                    }
                }
            }
        }
        if (can_skip) {
            if (prev_in.size() != curr_in.size()) {
                can_skip = false;
            } else {
                for (const auto& [k, v] : curr_in) {
                    auto pit = prev_in.find(k);
                    if (pit == prev_in.end() || entry_content_hash(pit->second) != entry_content_hash(v)) {
                        can_skip = false;
                        break;
                    }
                }
            }
        }
    }

    if (can_skip) {
        std::cout << "[spinel] task '" << name << "' UP-TO-DATE\n";
        done.insert(name);
        return 0;
    }

    fs::path cwd = t.cwd.empty() ? proj_root
                 : (fs::path(t.cwd).is_absolute() ? fs::path(t.cwd) : (proj_root / t.cwd));
    auto t0 = std::chrono::steady_clock::now();
    std::cout << "[spinel] Running task '" << name << "'"
              << (t.description.empty() ? "" : (" (" + t.description + ")")) << "...\n";
    for (const auto& step : t.steps) {
        if (step.empty()) continue;
        std::string exe = (step[0] == "spinel") ? self_exe : step[0];
        std::vector<std::string> args(step.begin() + 1, step.end());
        int rc = run_process(exe, args, false, cwd.string());
        if (rc != 0) {
            std::cerr << "[spinel] FAILED task '" << name << "' (exit=" << rc << ")\n";
            return rc;
        }
    }
    if (!t.inputs.empty()) {
        fs::create_directories(task_cache_dir);
        save_manifest(man_path, curr_in);
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0).count();
    std::cout << "[spinel] task '" << name << "' OK in " << ms << " ms\n";
    done.insert(name);
    return 0;
}

} // namespace spinel
