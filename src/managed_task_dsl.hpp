#pragma once

#include "desktop_dsl.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace spinel {

namespace fs = std::filesystem;

struct ConfigFileSelector {
    std::string config_name;
    std::string match_prefix; // from .startsWith("...")
    std::string match_exact;  // from == "..."
};

struct ManagedTaskDecl {
    std::string var_name;
    std::string class_name; // resolved FQCN
    bool pre_compile = false;
    bool pre_package = false;
    std::string into_rel;   // e.g. "lib-first" or "lib" when wired into a Sync/Copy packaging task
    std::string output_path;
    bool output_is_dir = false;
    std::map<std::string, std::string> props; // propName -> literal/path value
    std::map<std::string, ConfigFileSelector> config_inputs; // propName -> named config file selector
};

struct FilteredConfigRule {
    std::string var_name;
    std::string config_name;
    std::vector<std::string> include_prefixes;
    std::vector<std::string> exclude_prefixes;
    std::string into_rel; // "lib-first" or "lib"
};

struct ZipExtractRule {
    std::string task_name;
    std::string config_name;
    std::string into_dir;
    std::vector<std::string> includes;
    std::vector<std::string> excludes;
    bool flatten = false;
    std::string rename_regex;
    std::string rename_repl;
};

struct RepackJarRule {
    std::string var_name;
    std::string config_name;
    std::string match_prefix;
    std::string dest_dir;
    std::vector<std::string> excludes;
    std::string into_rel;
};

// Generic evaluator for `when { ... contains("win") -> "A" ... contains("mac") -> "B" ... else -> "C" }`
inline bool try_eval_host_os_when(const std::string& block_body, std::string& out_val) {
    if (block_body.find("contains(\"win\")") == std::string::npos &&
        block_body.find("contains(\"mac\")") == std::string::npos &&
        block_body.find("contains(\"linux\")") == std::string::npos) {
        return false;
    }
#ifdef _WIN32
    const char* host_key = "contains(\"win\")";
#elif defined(__APPLE__)
    const char* host_key = "contains(\"mac\")";
#else
    const char* host_key = "contains(\"linux\")";
#endif
    auto pick_branch = [&](const std::string& needle) -> bool {
        size_t p = block_body.find(needle);
        if (p == std::string::npos) return false;
        size_t arrow = block_body.find("->", p);
        if (arrow == std::string::npos) return false;
        size_t nl = block_body.find('\n', arrow);
        std::string rhs = dh_trim(block_body.substr(arrow + 2, nl == std::string::npos ? std::string::npos : nl - (arrow + 2)));
        if (rhs == "null") { out_val.clear(); return true; }
        auto qs = dh_quoted_strings(rhs);
        if (!qs.empty()) { out_val = qs[0]; return true; }
        return false;
    };
    if (pick_branch(host_key)) return true;
    return pick_branch("else");
}

inline std::map<std::string, std::string> parse_kotlin_imports(const std::string& src) {
    std::map<std::string, std::string> imp;
    size_t pos = 0;
    while ((pos = src.find("import ", pos)) != std::string::npos) {
        bool lok = (pos == 0) || (src[pos - 1] == '\n' || src[pos - 1] == '\r' || src[pos - 1] == ';');
        if (!lok) { pos += 7; continue; }
        size_t nl = src.find('\n', pos + 7);
        std::string fq = dh_trim(src.substr(pos + 7, nl == std::string::npos ? std::string::npos : nl - (pos + 7)));
        if (!fq.empty() && fq.back() == ';') fq.pop_back();
        size_t as_pos = fq.find(" as ");
        std::string simple;
        if (as_pos != std::string::npos) {
            simple = dh_trim(fq.substr(as_pos + 4));
            fq = dh_trim(fq.substr(0, as_pos));
        } else {
            size_t dot = fq.rfind('.');
            if (dot != std::string::npos) simple = fq.substr(dot + 1);
        }
        if (!simple.empty() && simple != "*") imp[simple] = fq;
        pos = (nl == std::string::npos) ? src.size() : nl + 1;
    }
    return imp;
}

inline fs::path mt_resolve_path(
    const std::string& raw,
    const fs::path& root_dir,
    const fs::path& mod_dir,
    const std::map<std::string, fs::path>& path_vars
) {
    std::string e = dh_trim(raw);
    if (e.empty()) return {};
    for (const char* suf : {".get().asFile", ".asFile"}) {
        size_t len = std::char_traits<char>::length(suf);
        if (e.size() > len && e.compare(e.size() - len, len, suf) == 0) {
            e = dh_trim(e.substr(0, e.size() - len));
        }
    }
    if (auto vit = path_vars.find(e); vit != path_vars.end()) return vit->second;
    if (e.find("buildDirectory") != std::string::npos) {
        auto qs = dh_quoted_strings(e);
        fs::path p = qs.empty() ? (mod_dir / "build") : (mod_dir / "build" / qs[0]);
        p.make_preferred();
        return p;
    }
    if (e.size() > 5 && e.compare(e.size() - 5, 5, "Dir()") == 0) return root_dir;
    if (e.front() == '"' || e.front() == '\'') {
        auto qs = dh_quoted_strings(e);
        if (!qs.empty()) {
            fs::path p = fs::path(qs[0]).is_absolute() ? fs::path(qs[0]) : (mod_dir / qs[0]);
            p.make_preferred();
            return p;
        }
    }
    size_t rpos = e.find(".resolve(");
    if (rpos != std::string::npos) {
        std::string base = dh_trim(e.substr(0, rpos));
        size_t rp = dh_find_matching(e, rpos + 8, '(', ')');
        if (rp != std::string::npos) {
            auto qs = dh_quoted_strings(e.substr(rpos + 9, rp - (rpos + 9)));
            if (!qs.empty()) {
                fs::path bd = root_dir;
                if (base == "projectDir") bd = mod_dir;
                else if (auto bit = path_vars.find(base); bit != path_vars.end()) bd = bit->second;
                fs::path full = bd / qs[0];
                full.make_preferred();
                return full;
            }
        }
    }
    return {};
}

// Parse all generic managed tasks, filtered config rules, zip-extract tasks, and jar-repack tasks from build.gradle.kts.
inline void parse_managed_and_packaging_tasks(
    const std::string& src,
    const fs::path& root_dir,
    const fs::path& mod_dir,
    const std::map<std::string, fs::path>& path_vars,
    const std::map<std::string, NamedConfigSpec>& named_configs,
    const std::set<std::string>& known_task_classes, // FQCNs compiled from buildSrc / includeBuild
    std::vector<ManagedTaskDecl>& out_managed,
    std::vector<FilteredConfigRule>& out_filtered_configs,
    std::vector<ZipExtractRule>& out_zip_extracts,
    std::vector<RepackJarRule>& out_repack_jars
) {
    auto imports = parse_kotlin_imports(src);

    // 1. Parse `val <var> by tasks.registering(<Class>::class) { ... }`
    {
        size_t pos = 0;
        while ((pos = src.find("tasks.registering(", pos)) != std::string::npos) {
            size_t lp = pos + 17;
            size_t rp = dh_find_matching(src, lp, '(', ')');
            if (rp == std::string::npos) break;
            std::string cls_expr = dh_trim(src.substr(lp + 1, rp - lp - 1));
            size_t lb = rp + 1;
            while (lb < src.size() && std::isspace(static_cast<unsigned char>(src[lb]))) ++lb;
            if (lb >= src.size() || src[lb] != '{') { pos = rp + 1; continue; }
            size_t rb = dh_find_matching(src, lb, '{', '}');
            if (rb == std::string::npos) break;

            size_t ls = src.rfind('\n', pos);
            std::string pref = dh_trim(src.substr(ls == std::string::npos ? 0 : ls + 1, pos - (ls == std::string::npos ? 0 : ls + 1)));
            std::string var_name;
            if (pref.rfind("val ", 0) == 0) {
                size_t ns = 4;
                while (ns < pref.size() && std::isspace(static_cast<unsigned char>(pref[ns]))) ++ns;
                size_t ne = ns;
                while (ne < pref.size() && (std::isalnum(static_cast<unsigned char>(pref[ne])) || pref[ne] == '_')) ++ne;
                var_name = pref.substr(ns, ne - ns);
            }
            std::string body = src.substr(lb + 1, rb - lb - 1);

            // Handle Jar::class repacking tasks (e.g. `from(zipTree(var)) { exclude(...) }`)
            if (cls_expr == "Jar::class" && !var_name.empty() && body.find("zipTree(") != std::string::npos) {
                RepackJarRule rj;
                rj.var_name = var_name;
                for (const auto& [cn, _] : named_configs) {
                    size_t cp = body.find(cn + ".files");
                    if (cp != std::string::npos) {
                        rj.config_name = cn;
                        size_t sw = body.find("startsWith(", cp);
                        if (sw != std::string::npos && sw < cp + 120) {
                            auto qs = dh_quoted_strings(body.substr(sw, 80));
                            if (!qs.empty()) rj.match_prefix = qs[0];
                        }
                        break;
                    }
                }
                size_t ddp = body.find("destinationDirectory.set(");
                if (ddp != std::string::npos) {
                    size_t drp = dh_find_matching(body, ddp + 24, '(', ')');
                    if (drp != std::string::npos) {
                        fs::path dp = mt_resolve_path(body.substr(ddp + 25, drp - (ddp + 25)), root_dir, mod_dir, path_vars);
                        if (!dp.empty()) rj.dest_dir = dp.string();
                    }
                }
                size_t ep = 0;
                while ((ep = body.find("exclude(", ep)) != std::string::npos) {
                    size_t erp = dh_find_matching(body, ep + 7, '(', ')');
                    if (erp == std::string::npos) break;
                    for (const auto& q : dh_quoted_strings(body.substr(ep + 8, erp - (ep + 8)))) {
                        rj.excludes.push_back(q);
                    }
                    ep = erp + 1;
                }
                if (!rj.config_name.empty() && !rj.dest_dir.empty()) {
                    out_repack_jars.push_back(std::move(rj));
                }
                pos = rb + 1;
                continue;
            }

            // Custom DefaultTask classes declared in buildSrc / includeBuild
            if (cls_expr.size() > 7 && cls_expr.compare(cls_expr.size() - 7, 7, "::class") == 0) {
                std::string raw_cls = dh_trim(cls_expr.substr(0, cls_expr.size() - 7));
                std::string fqcn = (raw_cls.find('.') != std::string::npos)
                                 ? raw_cls
                                 : (imports.count(raw_cls) ? imports[raw_cls] : raw_cls);
                if (!var_name.empty() && (known_task_classes.empty() || known_task_classes.count(fqcn))) {
                    ManagedTaskDecl mt;
                    mt.var_name = var_name;
                    mt.class_name = fqcn;
                    // Collect local path vals inside task body (e.g. `val mihonRoot = mihonDir()`)
                    auto local_paths = path_vars;
                    size_t vp = 0;
                    while ((vp = body.find("val ", vp)) != std::string::npos) {
                        size_t ns = vp + 4;
                        while (ns < body.size() && (body[ns] == ' ' || body[ns] == '\t')) ++ns;
                        size_t ne = ns;
                        while (ne < body.size() && (std::isalnum(static_cast<unsigned char>(body[ne])) || body[ne] == '_')) ++ne;
                        std::string vn = body.substr(ns, ne - ns);
                        size_t eq = body.find('=', ne);
                        size_t nl = body.find('\n', ne);
                        if (!vn.empty() && eq != std::string::npos && (nl == std::string::npos || eq < nl)) {
                            std::string rhs = dh_trim(body.substr(eq + 1, nl == std::string::npos ? std::string::npos : nl - (eq + 1)));
                            fs::path lp2 = mt_resolve_path(rhs, root_dir, mod_dir, local_paths);
                            if (!lp2.empty()) local_paths[vn] = lp2;
                        }
                        vp = ne;
                    }
                    // Parse `<prop>.set(...)`
                    size_t sp = 0;
                    while ((sp = body.find(".set(", sp)) != std::string::npos) {
                        size_t srp = dh_find_matching(body, sp + 4, '(', ')');
                        if (srp == std::string::npos) break;
                        size_t ps = sp;
                        while (ps > 0 && (std::isalnum(static_cast<unsigned char>(body[ps - 1])) || body[ps - 1] == '_')) --ps;
                        std::string pname = body.substr(ps, sp - ps);
                        std::string arg = dh_trim(body.substr(sp + 5, srp - (sp + 5)));
                        if (!pname.empty()) {
                            fs::path pval = mt_resolve_path(arg, root_dir, mod_dir, local_paths);
                            if (!pval.empty()) {
                                mt.props[pname] = pval.string();
                                if (pname == "outputDir" || pname == "outputJar" || pname == "outputFile") {
                                    mt.output_path = pval.string();
                                    mt.output_is_dir = (pname == "outputDir" || arg.find(".dir(") != std::string::npos);
                                }
                            } else if (!arg.empty() && (arg.front() == '"' || arg.front() == '\'')) {
                                auto qs = dh_quoted_strings(arg);
                                if (!qs.empty()) mt.props[pname] = qs[0];
                            } else if (arg == "true" || arg == "false" ||
                                       std::all_of(arg.begin(), arg.end(), [](unsigned char c) { return std::isdigit(c); })) {
                                mt.props[pname] = arg;
                            }
                        }
                        sp = srp + 1;
                    }
                    // Parse `<prop>.fileProvider(<cfg>.elements.map { ... startsWith("...") / == "..." })`
                    size_t fpp = 0;
                    while ((fpp = body.find(".fileProvider(", fpp)) != std::string::npos) {
                        size_t frp = dh_find_matching(body, fpp + 13, '(', ')');
                        if (frp == std::string::npos) break;
                        size_t ps = fpp;
                        while (ps > 0 && (std::isalnum(static_cast<unsigned char>(body[ps - 1])) || body[ps - 1] == '_')) --ps;
                        std::string pname = body.substr(ps, fpp - ps);
                        std::string farg = body.substr(fpp + 14, frp - (fpp + 14));
                        size_t edot = farg.find(".elements");
                        if (!pname.empty() && edot != std::string::npos) {
                            ConfigFileSelector sel;
                            sel.config_name = dh_trim(farg.substr(0, edot));
                            size_t sw = farg.find("startsWith(");
                            if (sw != std::string::npos) {
                                size_t swrp = dh_find_matching(farg, sw + 10, '(', ')');
                                if (swrp != std::string::npos) {
                                    auto qs = dh_quoted_strings(farg.substr(sw + 11, swrp - (sw + 11)));
                                    if (!qs.empty()) sel.match_prefix = qs[0];
                                }
                            } else {
                                size_t eq2 = farg.find("==");
                                if (eq2 != std::string::npos) {
                                    auto qs = dh_quoted_strings(farg.substr(eq2 + 2));
                                    if (!qs.empty()) sel.match_exact = qs[0];
                                }
                            }
                            if (!sel.config_name.empty()) mt.config_inputs[pname] = std::move(sel);
                        }
                        fpp = frp + 1;
                    }
                    out_managed.push_back(std::move(mt));
                }
            }
            pos = rb + 1;
        }
    }

    // 2. Parse filtered named-config file providers: `val <var> = <cfg>.elements.map { ... filter { ... } }`
    {
        size_t pos = 0;
        while ((pos = src.find(".elements.map", pos)) != std::string::npos) {
            size_t ls = src.rfind('\n', pos);
            std::string pref = dh_trim(src.substr(ls == std::string::npos ? 0 : ls + 1, pos - (ls == std::string::npos ? 0 : ls + 1)));
            size_t eq = pref.find('=');
            if (pref.rfind("val ", 0) == 0 && eq != std::string::npos) {
                std::string vname = dh_trim(pref.substr(4, eq - 4));
                std::string cfg = dh_trim(pref.substr(eq + 1));
                size_t lb = src.find('{', pos + 13);
                if (lb != std::string::npos && named_configs.count(cfg)) {
                    size_t rb = dh_find_matching(src, lb, '{', '}');
                    if (rb != std::string::npos) {
                        std::string mb = src.substr(lb + 1, rb - lb - 1);
                        FilteredConfigRule fcr;
                        fcr.var_name = vname;
                        fcr.config_name = cfg;
                        // Case A: listOf("p1", "p2", ...).any { ... startsWith(it) }
                        size_t lp = mb.find("listOf(");
                        if (lp != std::string::npos) {
                            size_t lrp = dh_find_matching(mb, lp + 6, '(', ')');
                            if (lrp != std::string::npos) {
                                fcr.include_prefixes = dh_quoted_strings(mb.substr(lp + 7, lrp - (lp + 7)));
                            }
                        }
                        // Case B: direct `startsWith("x")` vs `!it.name.startsWith("y")`
                        size_t sp = 0;
                        while ((sp = mb.find("startsWith(", sp)) != std::string::npos) {
                            size_t srp = dh_find_matching(mb, sp + 10, '(', ')');
                            if (srp == std::string::npos) break;
                            auto qs = dh_quoted_strings(mb.substr(sp + 11, srp - (sp + 11)));
                            if (!qs.empty()) {
                                size_t back = (sp > 20) ? (sp - 20) : 0;
                                std::string before = mb.substr(back, sp - back);
                                if (before.find('!') != std::string::npos) fcr.exclude_prefixes.push_back(qs[0]);
                                else fcr.include_prefixes.push_back(qs[0]);
                            }
                            sp = srp + 1;
                        }
                        out_filtered_configs.push_back(std::move(fcr));
                        pos = rb + 1;
                        continue;
                    }
                }
            }
            pos += 13;
        }
    }

    // 3. Wire compileKotlin* dependsOn(<managedTaskVar>) -> pre_compile = true
    {
        size_t pos = 0;
        while ((pos = src.find("tasks.named(", pos)) != std::string::npos) {
            size_t rp = dh_find_matching(src, pos + 11, '(', ')');
            if (rp == std::string::npos) break;
            auto nqs = dh_quoted_strings(src.substr(pos + 12, rp - (pos + 12)));
            size_t lb = rp + 1;
            while (lb < src.size() && std::isspace(static_cast<unsigned char>(src[lb]))) ++lb;
            if (!nqs.empty() && nqs[0].rfind("compileKotlin", 0) == 0 && lb < src.size() && src[lb] == '{') {
                size_t rb = dh_find_matching(src, lb, '{', '}');
                if (rb != std::string::npos) {
                    std::string cb = src.substr(lb + 1, rb - lb - 1);
                    for (auto& mt : out_managed) {
                        if (cb.find("dependsOn(" + mt.var_name + ")") != std::string::npos ||
                            cb.find(mt.var_name) != std::string::npos) {
                            mt.pre_compile = true;
                        }
                    }
                    pos = rb + 1;
                    continue;
                }
            }
            pos = rp + 1;
        }
    }

    // 4. Scan `register<Sync|Copy>("...") { ... }` for:
    //    (a) zipTree extraction tasks from named configs -> out_zip_extracts
    //    (b) `from(<var>[.map...]) { into("lib-first"|"lib") }` -> wire ManagedTaskDecl / FilteredConfigRule / RepackJarRule
    for (const std::string& marker : {std::string("register<Sync>"), std::string("register<Copy>")}) {
        size_t pos = 0;
        while ((pos = src.find(marker, pos)) != std::string::npos) {
            size_t lp = src.find('(', pos + marker.size());
            if (lp == std::string::npos) break;
            size_t rp = dh_find_matching(src, lp, '(', ')');
            if (rp == std::string::npos) break;
            auto tqs = dh_quoted_strings(src.substr(lp + 1, rp - lp - 1));
            size_t lb = src.find('{', rp + 1);
            if (lb == std::string::npos) break;
            size_t rb = dh_find_matching(src, lb, '{', '}');
            if (rb == std::string::npos) break;
            std::string tname = tqs.empty() ? "sync" : tqs[0];
            std::string body = src.substr(lb + 1, rb - lb - 1);

            // (a) zipTree extraction from a named configuration
            if (body.find("zipTree(") != std::string::npos) {
                ZipExtractRule zr;
                zr.task_name = tname;
                for (const auto& [cn, _] : named_configs) {
                    if (body.find(cn + ".files") != std::string::npos) { zr.config_name = cn; break; }
                }
                // Find target `into(dirVar)` (top-level into that resolves to a path_var or buildDirectory)
                size_t ip = 0;
                while ((ip = body.find("into(", ip)) != std::string::npos) {
                    size_t irp = dh_find_matching(body, ip + 4, '(', ')');
                    if (irp == std::string::npos) break;
                    fs::path dst = mt_resolve_path(body.substr(ip + 5, irp - (ip + 5)), root_dir, mod_dir, path_vars);
                    if (!dst.empty()) zr.into_dir = dst.string();
                    ip = irp + 1;
                }
                size_t incp = 0;
                while ((incp = body.find("include(", incp)) != std::string::npos) {
                    size_t incrp = dh_find_matching(body, incp + 7, '(', ')');
                    if (incrp == std::string::npos) break;
                    for (const auto& q : dh_quoted_strings(body.substr(incp + 8, incrp - (incp + 8)))) zr.includes.push_back(q);
                    incp = incrp + 1;
                }
                if (body.find("path = name") != std::string::npos) zr.flatten = true;
                size_t renp = body.find("rename(");
                if (renp != std::string::npos) {
                    size_t renrp = dh_find_matching(body, renp + 6, '(', ')');
                    if (renrp != std::string::npos) {
                        std::string rargs = body.substr(renp + 7, renrp - (renp + 7));
                        // Handle Kotlin raw triple-quoted string `"""regex""", "repl"`
                        size_t tq1 = rargs.find("\"\"\"");
                        if (tq1 != std::string::npos) {
                            size_t tq2 = rargs.find("\"\"\"", tq1 + 3);
                            if (tq2 != std::string::npos) {
                                zr.rename_regex = rargs.substr(tq1 + 3, tq2 - (tq1 + 3));
                                auto rqs = dh_quoted_strings(rargs.substr(tq2 + 3));
                                if (!rqs.empty()) zr.rename_repl = rqs[0];
                            }
                        } else {
                            auto rqs = dh_quoted_strings(rargs);
                            if (rqs.size() >= 2) { zr.rename_regex = rqs[0]; zr.rename_repl = rqs[1]; }
                        }
                    }
                }
                if (!zr.config_name.empty() && !zr.into_dir.empty()) {
                    out_zip_extracts.push_back(std::move(zr));
                }
            }

            // (b) Packaging `from(...) { into("lib-first"|"lib") }` wiring
            size_t fp = 0;
            while ((fp = body.find("from(", fp)) != std::string::npos) {
                size_t frp = dh_find_matching(body, fp + 4, '(', ')');
                if (frp == std::string::npos) break;
                std::string fexpr = dh_trim(body.substr(fp + 5, frp - (fp + 5)));
                size_t blks = frp + 1;
                while (blks < body.size() && std::isspace(static_cast<unsigned char>(body[blks]))) ++blks;
                std::string into_rel;
                if (blks < body.size() && body[blks] == '{') {
                    size_t blke = dh_find_matching(body, blks, '{', '}');
                    if (blke != std::string::npos) {
                        std::string fb = body.substr(blks + 1, blke - blks - 1);
                        size_t ip = fb.find("into(");
                        if (ip != std::string::npos) {
                            size_t irp = dh_find_matching(fb, ip + 4, '(', ')');
                            if (irp != std::string::npos) {
                                auto iqs = dh_quoted_strings(fb.substr(ip + 5, irp - (ip + 5)));
                                if (!iqs.empty()) into_rel = iqs[0];
                            }
                        }
                        fp = blke + 1;
                    } else {
                        fp = frp + 1;
                    }
                } else {
                    fp = frp + 1;
                }
                if (into_rel == "lib-first" || into_rel == "lib") {
                    for (auto& mt : out_managed) {
                        if (fexpr == mt.var_name || fexpr.rfind(mt.var_name + ".", 0) == 0) {
                            mt.pre_package = true;
                            mt.into_rel = into_rel;
                        }
                    }
                    for (auto& fc : out_filtered_configs) {
                        if (fexpr == fc.var_name) fc.into_rel = into_rel;
                    }
                    for (auto& rj : out_repack_jars) {
                        if (fexpr == rj.var_name || fexpr.rfind(rj.var_name + ".", 0) == 0) rj.into_rel = into_rel;
                    }
                }
            }
            pos = rb + 1;
        }
    }
}

} // namespace spinel
