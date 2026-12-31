#pragma once

#include "dsl_helpers.hpp"
#include "toml_parser.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace spinel {

namespace fs = std::filesystem;

struct SqlDelightDbSpec {
    std::string name;
    std::string package_name;
    std::string dialect_coord; // e.g. "app.cash.sqldelight:sqlite-3-38-dialect:2.2.1"
    std::vector<std::string> src_dirs;
};

struct IvyRepoSpec {
    std::string base_url;
    std::string artifact_pattern; // e.g. "[revision]/mpv-desktop-[classifier].[ext]"
    std::string include_group;
    std::string include_module;

    std::string wire_spec() const {
        return "ivy:" + base_url + "|" + artifact_pattern + "|" + include_group + ":" + include_module;
    }
};

struct NamedConfigSpec {
    std::string name;
    bool transitive = true;
    std::vector<std::string> deps; // raw Maven coords (may contain :classifier@ext)
};

// Parse `ivy(url = "...") { patternLayout { artifact("...") } content { includeModule("g", "m") } }`
inline void parse_ivy_repos_from_block(const std::string& body, std::vector<IvyRepoSpec>& out) {
    size_t pos = 0;
    while ((pos = body.find("ivy(", pos)) != std::string::npos) {
        bool lok = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(body[pos - 1])) && body[pos - 1] != '_');
        if (!lok) { pos += 4; continue; }
        size_t rp = dh_find_matching(body, pos + 3, '(', ')');
        if (rp == std::string::npos) break;
        auto uqs = dh_quoted_strings(body.substr(pos + 4, rp - (pos + 4)));
        size_t lb = rp + 1;
        while (lb < body.size() && std::isspace(static_cast<unsigned char>(body[lb]))) ++lb;
        if (!uqs.empty() && lb < body.size() && body[lb] == '{') {
            size_t rb = dh_find_matching(body, lb, '{', '}');
            if (rb != std::string::npos) {
                std::string ib = body.substr(lb + 1, rb - lb - 1);
                IvyRepoSpec spec;
                spec.base_url = uqs[0];
                if (!spec.base_url.empty() && spec.base_url.back() != '/') spec.base_url.push_back('/');
                size_t ap = ib.find("artifact(");
                if (ap != std::string::npos) {
                    size_t arp = dh_find_matching(ib, ap + 8, '(', ')');
                    if (arp != std::string::npos) {
                        auto aqs = dh_quoted_strings(ib.substr(ap + 9, arp - (ap + 9)));
                        if (!aqs.empty()) spec.artifact_pattern = aqs[0];
                    }
                }
                size_t imp = ib.find("includeModule(");
                if (imp != std::string::npos) {
                    size_t irp = dh_find_matching(ib, imp + 13, '(', ')');
                    if (irp != std::string::npos) {
                        auto iqs = dh_quoted_strings(ib.substr(imp + 14, irp - (imp + 14)));
                        if (iqs.size() >= 2) {
                            spec.include_group = iqs[0];
                            spec.include_module = iqs[1];
                        }
                    }
                }
                if (!spec.base_url.empty() && !spec.artifact_pattern.empty()) {
                    out.push_back(std::move(spec));
                }
                pos = rb + 1;
                continue;
            }
        }
        pos = rp + 1;
    }
}

// Resolve a catalog library alias like `libs.sqldelight.dialects.sql` or `desktopLibs.coilCoreJvm` to "g:a:v".
inline std::string dh_resolve_catalog_coord(
    const std::string& expr_raw,
    const std::map<std::string, VersionCatalog>& catalogs
) {
    std::string expr = dh_trim(expr_raw);
    size_t dot = expr.find('.');
    if (dot == std::string::npos) return "";
    std::string cat_name = expr.substr(0, dot);
    auto cit = catalogs.find(cat_name);
    if (cit == catalogs.end()) return "";
    std::string rest = expr.substr(dot + 1);
    for (const char* suf : {".asProvider()", ".get()"}) {
        size_t sp = rest.find(suf);
        if (sp != std::string::npos) { rest.resize(sp); break; }
    }
    size_t stop = rest.find_first_of(" \t(),{;");
    if (stop != std::string::npos) rest.resize(stop);
    std::string key = normalize_catalog_alias(rest);
    auto lit = cit->second.libraries.find(key);
    if (lit == cit->second.libraries.end()) {
        std::string dotted;
        for (size_t i = 0; i < rest.size(); ++i) {
            char c = rest[i];
            if (i > 0 && std::isupper(static_cast<unsigned char>(c)) && rest[i - 1] != '.') dotted.push_back('.');
            dotted.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        lit = cit->second.libraries.find(normalize_catalog_alias(dotted));
    }
    if (lit == cit->second.libraries.end()) return "";
    const auto& lib = lit->second;
    return lib.version.empty() ? (lib.group + ":" + lib.name) : (lib.group + ":" + lib.name + ":" + lib.version);
}

// Parse `configurations.create("name") { isTransitive = false }` and `val name by configurations.creating { ... }`
// plus `add("name", dep)` and `dependencies.add(name.name, dep)`.
inline void parse_named_configurations(
    const std::string& src,
    const std::map<std::string, VersionCatalog>& catalogs,
    const std::map<std::string, std::string>& str_vars,
    std::map<std::string, NamedConfigSpec>& out
) {
    // 1. configurations.create("name") { ... }
    size_t pos = 0;
    while ((pos = src.find("configurations.create(", pos)) != std::string::npos) {
        size_t rp = dh_find_matching(src, pos + 21, '(', ')');
        if (rp == std::string::npos) break;
        auto qs = dh_quoted_strings(src.substr(pos + 22, rp - (pos + 22)));
        size_t lb = rp + 1;
        while (lb < src.size() && std::isspace(static_cast<unsigned char>(src[lb]))) ++lb;
        bool trans = true;
        size_t next = rp + 1;
        if (lb < src.size() && src[lb] == '{') {
            size_t rb = dh_find_matching(src, lb, '{', '}');
            if (rb != std::string::npos) {
                std::string cb = src.substr(lb + 1, rb - lb - 1);
                if (cb.find("isTransitive = false") != std::string::npos || cb.find("isTransitive=false") != std::string::npos) trans = false;
                next = rb + 1;
            }
        }
        if (!qs.empty()) {
            auto& nc = out[qs[0]];
            nc.name = qs[0];
            nc.transitive = trans;
        }
        pos = next;
    }
    // 2. val foo by configurations.creating { ... }
    pos = 0;
    while ((pos = src.find("by configurations.creating", pos)) != std::string::npos) {
        size_t ls = src.rfind('\n', pos);
        std::string pref = dh_trim(src.substr(ls == std::string::npos ? 0 : ls + 1, pos - (ls == std::string::npos ? 0 : ls + 1)));
        std::string cname;
        if (pref.rfind("val ", 0) == 0) cname = dh_trim(pref.substr(4));
        size_t lb = pos + 26;
        while (lb < src.size() && std::isspace(static_cast<unsigned char>(src[lb]))) ++lb;
        bool trans = true;
        size_t next = pos + 26;
        if (lb < src.size() && src[lb] == '{') {
            size_t rb = dh_find_matching(src, lb, '{', '}');
            if (rb != std::string::npos) {
                std::string cb = src.substr(lb + 1, rb - lb - 1);
                if (cb.find("isTransitive = false") != std::string::npos || cb.find("isTransitive=false") != std::string::npos) trans = false;
                next = rb + 1;
            }
        }
        if (!cname.empty()) {
            auto& nc = out[cname];
            nc.name = cname;
            nc.transitive = trans;
        }
        pos = next;
    }
    if (out.empty()) return;

    // 3. add("cfgName", dep) or dependencies.add(cfgVar.name, dep)
    pos = 0;
    while ((pos = src.find("add(", pos)) != std::string::npos) {
        bool lok = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(src[pos - 1])) && src[pos - 1] != '_');
        if (!lok) { pos += 4; continue; }
        size_t rp = dh_find_matching(src, pos + 3, '(', ')');
        if (rp == std::string::npos) break;
        std::string inner = src.substr(pos + 4, rp - (pos + 4));
        // Split top-level comma
        int d = 0; bool dq = false, sq = false; size_t comma = std::string::npos;
        for (size_t i = 0; i < inner.size(); ++i) {
            char c = inner[i];
            if (c == '"' && !sq) dq = !dq;
            else if (c == '\'' && !dq) sq = !sq;
            else if (!dq && !sq) {
                if (c == '(' || c == '{') d++;
                else if (c == ')' || c == '}') d--;
                else if (c == ',' && d == 0) { comma = i; break; }
            }
        }
        if (comma != std::string::npos) {
            std::string first = dh_trim(inner.substr(0, comma));
            std::string second = dh_trim(inner.substr(comma + 1));
            std::string cfg;
            if (!first.empty() && (first.front() == '"' || first.front() == '\'')) {
                auto qs = dh_quoted_strings(first);
                if (!qs.empty()) cfg = qs[0];
            } else if (first.size() > 5 && first.compare(first.size() - 5, 5, ".name") == 0) {
                cfg = dh_trim(first.substr(0, first.size() - 5));
            }
            auto it = out.find(cfg);
            if (it != out.end()) {
                std::string coord;
                if (second.find(".get().let") != std::string::npos) {
                    // e.g. desktopLibs.foo.get().let { "${it.group}:${it.name}:${it.version}@aar" }
                    std::string base = dh_resolve_catalog_coord(second.substr(0, second.find(".get().let")), catalogs);
                    if (!base.empty()) {
                        if (second.find("@aar") != std::string::npos) base += "@aar";
                        else if (second.find("@jar") != std::string::npos) base += "@jar";
                        coord = base;
                    }
                } else if (!second.empty() && (second.front() == '"' || second.front() == '\'')) {
                    auto qs = dh_quoted_strings(second);
                    if (!qs.empty()) {
                        // Simple variable interpolation for ${...} and $var
                        std::string s = qs[0];
                        for (const auto& [k, v] : str_vars) {
                            std::string b1 = "${" + k + "}";
                            size_t p1 = 0;
                            while ((p1 = s.find(b1, p1)) != std::string::npos) { s.replace(p1, b1.size(), v); p1 += v.size(); }
                            std::string b2 = "$" + k;
                            size_t p2 = 0;
                            while ((p2 = s.find(b2, p2)) != std::string::npos) {
                                size_t e = p2 + b2.size();
                                if (e >= s.size() || (!std::isalnum(static_cast<unsigned char>(s[e])) && s[e] != '_')) {
                                    s.replace(p2, b2.size(), v);
                                    p2 += v.size();
                                } else {
                                    p2 = e;
                                }
                            }
                        }
                        // Also resolve catalog version expressions like ${desktopLibs.versions.vmpvDesktop.get()}
                        size_t vp = 0;
                        while ((vp = s.find("${", vp)) != std::string::npos) {
                            size_t vc = s.find('}', vp + 2);
                            if (vc == std::string::npos) break;
                            std::string vexpr = dh_trim(s.substr(vp + 2, vc - (vp + 2)));
                            size_t vidx = vexpr.find(".versions.");
                            if (vidx != std::string::npos) {
                                std::string cn = vexpr.substr(0, vidx);
                                std::string vk = vexpr.substr(vidx + 10);
                                size_t gp = vk.find(".get()");
                                if (gp != std::string::npos) vk.resize(gp);
                                auto cit = catalogs.find(cn);
                                if (cit != catalogs.end()) {
                                    auto vit = cit->second.versions.find(normalize_catalog_alias(vk));
                                    if (vit == cit->second.versions.end()) {
                                        std::string dotted;
                                        for (size_t i = 0; i < vk.size(); ++i) {
                                            char c = vk[i];
                                            if (i > 0 && std::isupper(static_cast<unsigned char>(c)) && vk[i - 1] != '.') dotted.push_back('.');
                                            dotted.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
                                        }
                                        vit = cit->second.versions.find(normalize_catalog_alias(dotted));
                                    }
                                    if (vit != cit->second.versions.end()) {
                                        s.replace(vp, vc - vp + 1, vit->second);
                                        vp += vit->second.size();
                                        continue;
                                    }
                                }
                            }
                            vp = vc + 1;
                        }
                        coord = s;
                    }
                } else {
                    coord = dh_resolve_catalog_coord(second, catalogs);
                }
                if (!coord.empty()) it->second.deps.push_back(coord);
            }
        }
        pos = rp + 1;
    }
}

// Parse `prepareRelease` `into("lib") { exclude(...) }` JAR exclusion globs & `val jlinkModules = "..."`.
inline void parse_packaging_meta_from_script(
    const std::string& src,
    std::string& out_jlink_modules,
    std::vector<std::string>& out_lib_excludes
) {
    // 1. jlinkModules = "..."
    if (out_jlink_modules.empty()) {
        size_t jp = src.find("jlinkModules");
        if (jp != std::string::npos) {
            size_t nl = src.find('\n', jp);
            auto qs = dh_quoted_strings(src.substr(jp, nl == std::string::npos ? std::string::npos : nl - jp));
            if (!qs.empty() && qs[0].find("java.base") != std::string::npos) {
                out_jlink_modules = qs[0];
            }
        }
    }
    // 2. Inside `from(main.runtimeDependencyFiles...) { into("lib"); exclude(...) }`
    size_t pos = 0;
    while ((pos = src.find("runtimeDependencyFiles", pos)) != std::string::npos) {
        size_t lb = src.find('{', pos + 22);
        size_t nl = src.find('\n', pos + 22);
        if (lb != std::string::npos && (nl == std::string::npos || lb < nl + 8)) {
            size_t rb = dh_find_matching(src, lb, '{', '}');
            if (rb != std::string::npos) {
                std::string blk = src.substr(lb + 1, rb - lb - 1);
                if (blk.find("into(\"lib\")") != std::string::npos) {
                    size_t ep = 0;
                    while ((ep = blk.find("exclude(", ep)) != std::string::npos) {
                        size_t erp = dh_find_matching(blk, ep + 7, '(', ')');
                        if (erp == std::string::npos) break;
                        for (const auto& q : dh_quoted_strings(blk.substr(ep + 8, erp - (ep + 8)))) {
                            if (std::find(out_lib_excludes.begin(), out_lib_excludes.end(), q) == out_lib_excludes.end()) {
                                out_lib_excludes.push_back(q);
                            }
                        }
                        ep = erp + 1;
                    }
                }
                pos = rb + 1;
                continue;
            }
        }
        pos += 22;
    }
}

// Parse `sqldelight { databases { create("Name") { packageName.set("..."); dialect(...); srcDirs.from(...) } } }`
inline void parse_sqldelight_dbs(
    const std::string& src,
    const fs::path& root_dir,
    const fs::path& mod_dir,
    const std::map<std::string, VersionCatalog>& catalogs,
    std::vector<SqlDelightDbSpec>& out_dbs
) {
    size_t sp = src.find("sqldelight");
    if (sp == std::string::npos) return;
    size_t slb = src.find('{', sp + 10);
    if (slb == std::string::npos) return;
    size_t srb = dh_find_matching(src, slb, '{', '}');
    if (srb == std::string::npos) return;
    std::string sbody = src.substr(slb + 1, srb - slb - 1);

    size_t cp = 0;
    while ((cp = sbody.find("create(", cp)) != std::string::npos) {
        size_t crp = dh_find_matching(sbody, cp + 6, '(', ')');
        if (crp == std::string::npos) break;
        auto nqs = dh_quoted_strings(sbody.substr(cp + 7, crp - (cp + 7)));
        size_t lb = sbody.find('{', crp + 1);
        if (lb == std::string::npos) break;
        size_t rb = dh_find_matching(sbody, lb, '{', '}');
        if (rb == std::string::npos) break;
        if (!nqs.empty()) {
            std::string body = sbody.substr(lb + 1, rb - lb - 1);
            SqlDelightDbSpec db;
            db.name = nqs[0];
            size_t pp = body.find("packageName");
            if (pp != std::string::npos) {
                size_t nl = body.find('\n', pp);
                auto pqs = dh_quoted_strings(body.substr(pp, nl == std::string::npos ? std::string::npos : nl - pp));
                if (!pqs.empty()) db.package_name = pqs[0];
            }
            size_t dp = body.find("dialect(");
            if (dp != std::string::npos) {
                size_t drp = dh_find_matching(body, dp + 7, '(', ')');
                if (drp != std::string::npos) {
                    std::string darg = dh_trim(body.substr(dp + 8, drp - (dp + 8)));
                    auto dqs = dh_quoted_strings(darg);
                    if (!dqs.empty()) db.dialect_coord = dqs[0];
                    else db.dialect_coord = dh_resolve_catalog_coord(darg, catalogs);
                }
            }
            size_t sdp = 0;
            while ((sdp = body.find("srcDirs", sdp)) != std::string::npos) {
                size_t lp = body.find('(', sdp + 7);
                size_t nl = body.find('\n', sdp + 7);
                if (lp != std::string::npos && (nl == std::string::npos || lp < nl)) {
                    size_t rp = dh_find_matching(body, lp, '(', ')');
                    if (rp != std::string::npos) {
                        std::string a = body.substr(lp + 1, rp - lp - 1);
                        auto qs = dh_quoted_strings(a);
                        for (const auto& q : qs) {
                            fs::path p;
                            if (a.find("Dir().resolve") != std::string::npos || a.find("rootDir") != std::string::npos) {
                                p = root_dir / q;
                            } else {
                                p = fs::path(q).is_absolute() ? fs::path(q) : (mod_dir / q);
                            }
                            p.make_preferred();
                            db.src_dirs.push_back(p.string());
                        }
                        sdp = rp + 1;
                        continue;
                    }
                }
                sdp += 7;
            }
            if (db.src_dirs.empty()) {
                fs::path def_sq = mod_dir / "src" / "main" / "sqldelight";
                if (fs::is_directory(def_sq)) db.src_dirs.push_back(def_sq.string());
            }
            if (!db.name.empty() && !db.package_name.empty()) {
                out_dbs.push_back(std::move(db));
            }
        }
        cp = rb + 1;
    }
}

} // namespace spinel
