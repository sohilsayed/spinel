#pragma once

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace spinel {

inline std::string normalize_path_cmp(std::string p, bool case_insensitive =
#ifdef _WIN32
    true
#else
    false
#endif
) {
    for (char& c : p) {
        if (c == '\\') c = '/';
        else if (case_insensitive && c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

inline bool path_starts_with_dir(const std::string& entry, const std::string& dir, bool case_insensitive =
#ifdef _WIN32
    true
#else
    false
#endif
) {
    std::string e = normalize_path_cmp(entry, case_insensitive);
    std::string d = normalize_path_cmp(dir, case_insensitive);
    if (d.empty() || e.size() <= d.size()) return false;
    return e.compare(0, d.size(), d) == 0 && e[d.size()] == '/';
}

inline std::string quote_win_arg(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
        return arg;
    }
    std::string out;
    out.push_back('"');
    for (size_t i = 0; i < arg.size(); ) {
        size_t num_bs = 0;
        while (i < arg.size() && arg[i] == '\\') {
            ++num_bs;
            ++i;
        }
        if (i == arg.size()) {
            out.append(num_bs * 2, '\\');
            break;
        } else if (arg[i] == '"') {
            out.append(num_bs * 2 + 1, '\\');
            out.push_back('"');
            ++i;
        } else {
            out.append(num_bs, '\\');
            out.push_back(arg[i]);
            ++i;
        }
    }
    out.push_back('"');
    return out;
}

inline std::string build_win_cmdline(const std::string& exe, const std::vector<std::string>& args) {
    std::string cmd = quote_win_arg(exe);
    for (const auto& a : args) {
        cmd.push_back(' ');
        cmd += quote_win_arg(a);
    }
    return cmd;
}

inline bool ends_with_ci(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    size_t off = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

inline int run_process(
    const std::string& exe,
    const std::vector<std::string>& args,
    bool background = false,
    const std::string& working_dir = ""
) {
#ifdef _WIN32
    std::string cmdline;
    if (ends_with_ci(exe, ".bat") || ends_with_ci(exe, ".cmd")) {
        // cmd.exe /d /c "..." strips the single outer pair of quotes cleanly
        cmdline = "cmd.exe /d /c \"" + build_win_cmdline(exe, args) + "\"";
    } else {
        cmdline = build_win_cmdline(exe, args);
    }
    std::vector<char> buf(cmdline.begin(), cmdline.end());
    buf.push_back('\0');

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    DWORD flags = background ? (CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP) : 0;
    BOOL inherit = background ? FALSE : TRUE;
    if (background) {
        si.dwFlags |= STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
    }
    const char* cwd_ptr = working_dir.empty() ? nullptr : working_dir.c_str();

    if (!CreateProcessA(nullptr, buf.data(), nullptr, nullptr, inherit, flags, nullptr, cwd_ptr, &si, &pi)) {
        return -1;
    }
    if (background) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 0;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exit_code);
#else
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (!working_dir.empty()) {
            (void)chdir(working_dir.c_str());
        }
        if (background) {
            setsid();
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                if (devnull > 2) close(devnull);
            }
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char*>(exe.c_str()));
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp(exe.c_str(), argv.data());
        _exit(127);
    }
    if (background) return 0;
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
#endif
}

struct TopoResult {
    bool has_cycle = false;
    std::vector<std::string> order;
    std::vector<std::string> cyclic_nodes;
};

inline TopoResult topo_sort(const std::map<std::string, std::vector<std::string>>& deps_map) {
    std::map<std::string, int> indeg;
    std::map<std::string, std::vector<std::string>> rev;
    for (const auto& [p, _] : deps_map) indeg[p] = 0;
    for (const auto& [p, deps] : deps_map) {
        std::set<std::string> uniq(deps.begin(), deps.end());
        for (const auto& d : uniq) {
            if (deps_map.count(d)) {
                indeg[p]++;
                rev[d].push_back(p);
            }
        }
    }
    std::vector<std::string> q;
    for (const auto& [p, deg] : indeg) {
        if (deg == 0) q.push_back(p);
    }
    TopoResult res;
    size_t head = 0;
    while (head < q.size()) {
        std::string u = q[head++];
        res.order.push_back(u);
        for (const auto& v : rev[u]) {
            if (--indeg[v] == 0) q.push_back(v);
        }
    }
    if (res.order.size() != deps_map.size()) {
        res.has_cycle = true;
        for (const auto& [p, deg] : indeg) {
            if (deg > 0) res.cyclic_nodes.push_back(p);
        }
    }
    return res;
}

} // namespace spinel
