// Workspaces: a root manifest with [workspace] members, each member a
// directory with its own windhover.toml (Doc 10 §10.3).
#include <windhover/manifest/manifest.hpp>

#include <windhover/fp/path.hpp>
#include <windhover/platform/fs.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>
#include <span>

#include "script.hpp"

namespace windhover::manifest {

namespace fs = std::filesystem;
using diag::SourceLoc;

namespace {
std::string_view presentName(const fs::path& dir, std::string_view name, std::span<const std::string_view> oldNames) {
    std::error_code ec;
    if (fs::is_regular_file(dir / name, ec)) return name;
    for (const auto old : oldNames)
        if (fs::is_regular_file(dir / old, ec)) return old;
    return name;
}
}  // namespace

std::string_view manifestName(const fs::path& dir) {
    // An old manifest next to a new script is a leftover, and the other way round.
    std::error_code ec;
    return fs::is_regular_file(dir / kScriptName, ec) ? kManifestName : presentName(dir, kManifestName, kOldManifestNames);
}

std::string_view scriptName(const fs::path& dir) {
    std::error_code ec;
    return fs::is_regular_file(dir / kManifestName, ec) ? kScriptName : presentName(dir, kScriptName, kOldScriptNames);
}

namespace {

bool hasWildcard(std::string_view s) { return s.find_first_of("*?") != std::string_view::npos; }

// Matches one path segment against a pattern with '*' and '?'.
bool segmentMatch(std::string_view pat, std::string_view s) {
    std::size_t p = 0, i = 0, starP = std::string_view::npos, starI = 0;
    while (i < s.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == s[i])) {
            ++p;
            ++i;
        } else if (p < pat.size() && pat[p] == '*') {
            starP = p++;
            starI = i;
        } else if (starP != std::string_view::npos) {
            p = starP + 1;
            i = ++starI;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

std::vector<std::string> split(std::string_view s) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= s.size()) {
        const auto slash = s.find('/', start);
        const auto end = slash == std::string_view::npos ? s.size() : slash;
        if (end > start) parts.emplace_back(s.substr(start, end - start));
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return parts;
}

diag::Error errorAt(std::string code, std::string message, const SourceLoc& loc, std::string help = {}) {
    diag::Error e = diag::makeError(std::move(code), std::move(message));
    e.loc = loc;
    if (!help.empty()) e.help.push_back(std::move(help));
    return e;
}

std::string where(const SourceLoc& l) { return std::format("{}:{}", l.file, l.line); }

Defaults mergeDefaults(const Defaults& member, const Defaults& root) {
    Defaults d = member;
    if (!d.warnings) d.warnings = root.warnings;
    if (!d.warningsAsErrors) d.warningsAsErrors = root.warningsAsErrors;
    if (!d.exceptions) d.exceptions = root.exceptions;
    if (!d.rtti) d.rtti = root.rtti;
    if (!d.conformance) d.conformance = root.conformance;
    if (!d.utf8) d.utf8 = root.utf8;
    return d;
}

// The manifest of one folder; `prefix` is the folder in display names ("libs/core/" or "").
std::optional<Manifest> loadFolder(const fs::path& dir, const std::string& prefix, diag::Diagnostics& diags,
                                   std::vector<LoadedFile>& files, ParseOptions opts, const ScriptInputs& inputs) {
    const std::string_view manifest = manifestName(dir), script = scriptName(dir);
    const std::string tomlName = prefix + std::string(manifest);
    std::error_code ec;
    const bool haveScript = fs::is_regular_file(dir / script, ec);
    std::optional<std::string> text;
    if (!haveScript || fs::is_regular_file(dir / manifest, ec)) {
        auto t = platform::readFile(dir / manifest);
        if (!t) {
            diags.add(t.error());
            return std::nullopt;
        }
        files.push_back({tomlName, *t});
        text = std::move(*t);
    }
    std::optional<Manifest> m;
    // A fresh collection: the parser fails on *any* error it holds.
    diag::Diagnostics local;
    if (!haveScript) {
        m = parse(*text, tomlName, local, opts);
    } else {
        const std::string display = prefix + std::string(script);
        toml::table base;
        if (text) {
            toml::parse_result r = toml::parse(*text, tomlName);
            if (!r) return parse(*text, tomlName, diags, opts);  // reports the syntax error
            base = std::move(r).table();
        }
        auto result = runScript(dir, display, text ? &base : nullptr, inputs, files);
        if (!result) {
            diags.add(std::move(result.error()));
            return std::nullopt;
        }
        m = parseTable(result->root, display, local, opts);
        if (m) {
            m->options = std::move(result->options);
            m->scriptOutput = std::format("# {}\n{}", display, result->toml);
        }
    }
    for (const auto& e : local.items()) diags.add(e);
    if (m) m->dir = dir;
    return m;
}

}  // namespace

bool hasManifest(const fs::path& dir) {
    std::error_code ec;
    return fs::is_regular_file(dir / manifestName(dir), ec) || fs::is_regular_file(dir / scriptName(dir), ec);
}

std::vector<std::string> expandMembers(const fs::path& root, const StringList& patterns, diag::Diagnostics& diags,
                                       std::vector<std::string>* listed) {
    std::set<std::string> out;
    std::set<std::string> listedSet;
    for (const auto& pat : patterns) {
        const std::string norm = fp::normalizePath(pat.value);
        if (fp::isAbsolutePath(norm) || norm == ".." || norm.starts_with("../")) {
            diags.add(errorAt("E0505",
                              std::format("workspace member '{}' must be a directory inside the workspace root",
                                          pat.value),
                              pat.loc));
            continue;
        }
        if (norm.empty() || norm == ".") continue;  // the root itself is not a member
        std::vector<std::string> current{""};
        for (const auto& seg : split(norm)) {
            std::vector<std::string> next;
            for (const auto& base : current) {
                const fs::path dir = base.empty() ? root : root / platform::fromUtf8(base);
                if (!hasWildcard(seg)) {
                    next.push_back(base.empty() ? seg : base + "/" + seg);
                    continue;
                }
                std::error_code ec;
                listedSet.insert(fp::normalizePath(platform::toUtf8(dir)));
                for (const auto& entry : fs::directory_iterator(dir, ec)) {
                    std::error_code ec2;
                    if (!entry.is_directory(ec2)) continue;
                    const std::string name = platform::toUtf8(entry.path().filename());
                    if (name.starts_with(".") || name == "out") continue;
                    if (segmentMatch(seg, name)) next.push_back(base.empty() ? name : base + "/" + name);
                }
            }
            current = std::move(next);
        }
        bool any = false;
        for (const auto& c : current) {
            if (hasManifest(root / platform::fromUtf8(c))) {
                out.insert(c);
                any = true;
            } else if (!hasWildcard(norm)) {
                diags.add(errorAt("E0503", std::format("workspace member '{}' has no {} or {}", c, kManifestName, kScriptName),
                                  pat.loc));
                any = true;
            }
        }
        if (!any) {
            diag::Error w = diag::makeWarning(
                "W0501", std::format("workspace members pattern '{}' matched no directory with a {}", pat.value,
                                     kManifestName));
            w.loc = pat.loc;
            diags.add(std::move(w));
        }
    }
    if (listed) listed->assign(listedSet.begin(), listedSet.end());
    return {out.begin(), out.end()};
}

std::optional<Manifest> loadWorkspace(const fs::path& root, diag::Diagnostics& diags, std::vector<LoadedFile>& files,
                                      const ScriptInputs& inputs) {
    std::error_code ec;
    const bool haveScript = fs::is_regular_file(root / scriptName(root), ec);
    const std::string rootDisplay(haveScript ? scriptName(root) : manifestName(root));
    // The deps of a workspace root may name targets of members, so references
    // are checked after merging; a plain project's are checked at once, to report them together with
    // the other errors.
    bool maybeWorkspace = haveScript;
    if (!maybeWorkspace)
        if (auto text = platform::readFile(root / manifestName(root))) maybeWorkspace = text->find("workspace") != std::string::npos;
    auto merged = loadFolder(root, "", diags, files, ParseOptions{!maybeWorkspace}, inputs);
    if (!merged) return std::nullopt;
    if (!merged->workspace) {
        if (maybeWorkspace) validateTargetReferences(*merged, diags);
        if (diags.hasErrors()) return std::nullopt;
        return merged;
    }

    const auto memberDirs = expandMembers(root, merged->workspace->members, diags, &merged->listedDirs);
    for (const auto& dm : merged->workspace->defaultMembers) {
        const std::string norm = fp::normalizePath(dm.value);
        if (std::ranges::find(memberDirs, norm) == memberDirs.end())
            diags.add(errorAt("E0504", std::format("default member '{}' is not a workspace member", dm.value), dm.loc,
                              memberDirs.empty() ? std::string() : std::format("members: {}", [&] {
                                  std::string l;
                                  for (const auto& d : memberDirs) l += (l.empty() ? "" : ", ") + d;
                                  return l;
                              }())));
    }

    // Where each target name was first declared, for E0501.
    std::map<std::string, SourceLoc, std::less<>> declared;
    for (const auto& t : merged->targets) declared.emplace(t.name.value, t.name.loc);

    bool ok = true;
    for (const auto& rel : memberDirs) {
        auto mm = loadFolder(root / platform::fromUtf8(rel), rel + "/", diags, files, ParseOptions{false}, inputs);
        if (!mm) {
            ok = false;
            continue;
        }
        const std::string& display = mm->path;
        merged->options.insert(merged->options.end(), mm->options.begin(), mm->options.end());
        merged->scriptOutput += (merged->scriptOutput.empty() || mm->scriptOutput.empty() ? "" : "\n") + mm->scriptOutput;
        // Settings that must be the same for the whole build live in the root.
        if (mm->workspace)
            diags.add(errorAt("E0502", "[workspace] is only allowed in the workspace root manifest", mm->workspace->loc,
                              "nested workspaces are not supported; list the directories in the root's members"));
        if (!mm->configs.empty())
            diags.add(errorAt("E0502",
                              std::format("[configs] in a workspace member; configurations are defined once, in {}",
                                          rootDisplay),
                              mm->configs.front().name.loc));
        if (!mm->toolchain.prefer.empty() || mm->toolchain.linker)
            diags.add(errorAt("E0502",
                              std::format("[toolchain] in a workspace member; the toolchain is chosen once, in {}",
                                          rootDisplay),
                              mm->toolchain.linker ? mm->toolchain.linker->loc : mm->toolchain.prefer.front().loc));

        if (!mm->platforms.empty())
            diags.add(errorAt("E0502", std::format("[platform] in a workspace member; describe platforms once, in {}", rootDisplay),
                              mm->platforms.front().name.loc));
        if (!mm->tools.empty())
            diags.add(errorAt("E0502",
                              std::format("[tools] in a workspace member; declare tools once, in {}", rootDisplay),
                              mm->tools.front().name.loc));
        if (!mm->dependencies.empty())
            diags.add(errorAt("E0502",
                              std::format("[dependencies] in a workspace member; the workspace has one package set, "
                                          "declared in {}", rootDisplay),
                              mm->dependencies.front().name.loc));
        if (mm->cache)
            diags.add(errorAt("E0502", std::format("[cache] in a workspace member; configure caching once, in {}",
                                                   rootDisplay),
                              mm->cache->loc));
        if (mm->vcpkg)
            diags.add(errorAt("E0502", std::format("[vcpkg] in a workspace member; configure vcpkg once, in {}",
                                                   rootDisplay),
                              mm->vcpkg->loc));
        auto origin = std::make_shared<TargetOrigin>();
        origin->relDir = rel;
        origin->dir = root / platform::fromUtf8(rel);
        origin->manifestPath = display;
        origin->defaults = mergeDefaults(mm->defaults, merged->defaults);
        origin->cxxStd = mm->project.cxxStd ? mm->project.cxxStd : merged->project.cxxStd;
        origin->cStd = mm->project.cStd ? mm->project.cStd : merged->project.cStd;

        Member member{rel, display, {}};
        for (auto& t : mm->targets) {
            if (auto [it, inserted] = declared.emplace(t.name.value, t.name.loc); !inserted) {
                diags.add(errorAt("E0501",
                                  std::format("target '{}' defined in {} and {}", t.name.value, where(it->second),
                                              where(t.name.loc)),
                                  t.name.loc, "target names must be unique across the workspace"));
                continue;
            }
            t.origin = origin;
            member.targets.push_back(t.name.value);
            merged->targets.push_back(std::move(t));
        }
        merged->members.push_back(std::move(member));
    }
    if (!ok) return std::nullopt;
    validateTargetReferences(*merged, diags);
    if (diags.hasErrors()) return std::nullopt;
    return merged;
}

std::optional<fs::path> findWorkspaceRoot(const fs::path& manifestDir) {
    fs::path dir = manifestDir;
    while (dir.has_parent_path() && dir.parent_path() != dir) {
        dir = dir.parent_path();
        // Most parents are not workspaces: look for the word before reading all of it.
        const auto mentions = [&](std::string_view name) {
            std::error_code ec;
            const auto text = fs::is_regular_file(dir / name, ec) ? platform::readFile(dir / name) : diag::Result<std::string>("");
            return text && text->find("workspace") != std::string::npos;
        };
        if (!mentions(manifestName(dir)) && !mentions(scriptName(dir))) continue;
        diag::Diagnostics quiet;
        std::vector<LoadedFile> files;
        // shortcut: a script that needs the real output of run() fails here, and its members then build
        // on their own; start the programs here too if that ever happens to someone.
        ScriptInputs look;
        look.quiet = true;
        auto m = loadFolder(dir, "", quiet, files, ParseOptions{false}, look);
        if (!m || !m->workspace) continue;
#ifdef _WIN32
        constexpr bool kCaseInsensitive = true;
#else
        constexpr bool kCaseInsensitive = false;
#endif
        const std::string abs = fp::normalizePath(platform::toUtf8(manifestDir));
        const std::string rel = fp::relativeTo(abs, fp::normalizePath(platform::toUtf8(dir)), kCaseInsensitive);
        if (rel == abs) continue;  // not under dir
        const auto members = expandMembers(dir, m->workspace->members, quiet, nullptr);
        if (std::ranges::find(members, rel) != members.end()) return dir;
    }
    return std::nullopt;
}

}  // namespace windhover::manifest
