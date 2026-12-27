// `cmakeplus pch <target> [--apply]` (Doc 18 L6): show the suggested
// precompiled header of one target, or write it and set `pch = ...` in the
// manifest. Never automatic: the user runs it and sees what changed.
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/fp/glob.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <format>

namespace cmakeplus::cli {

namespace fs = std::filesystem;

// The literal folder in front of a sources pattern: "core/src/**/*.cpp" -> "core/src".
std::string literalDir(std::string_view pattern) {
    std::string dir;
    std::size_t start = 0;
    while (true) {
        const auto slash = pattern.find('/', start);
        if (slash == std::string_view::npos) break;
        const auto seg = pattern.substr(start, slash - start);
        if (fp::hasGlobChars(seg)) break;
        dir = std::string(pattern.substr(0, slash));
        start = slash + 1;
    }
    return dir;
}

std::string trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return std::string(s);
}

int cmdPch(Session& s, std::optional<std::string> config, const std::vector<std::string>& args, bool apply) {
    if (args.size() != 1) {
        diag::write(diag::Stream::Err, "usage: cmakeplus pch <target> [--apply] [-c <config>]\n");
        return kUsage;
    }
    const std::string name = args.front();
    const auto mt = std::ranges::find_if(s.manifest->targets, [&](const manifest::Target& t) { return t.name.value == name; });
    if (mt == s.manifest->targets.end()) {
        diag::write(diag::Stream::Err, std::format("error: no target named '{}'\n", name));
        return kUsage;
    }
    const std::string cfg = config.value_or(model::configNames(*s.manifest).front());
    auto p = prepare(s, cfg);
    if (!p) return kUsage;
    const graph::Graph& g = *p->graph;
    std::string log;
    if (auto t = platform::readFile(platform::fromUtf8(g.meta().buildDir) / ".ninja_log")) log = std::move(*t);
    const auto latest = profile::stepsOf(g, profile::latestPerOutput(profile::parseNinjaLog(log)));
    const auto all = pchSuggestions(g, latest);
    const auto sug = std::ranges::find_if(all, [&](const profile::PchSuggestion& x) { return x.target == name; });
    if (sug == all.end()) {
        diag::write(diag::Stream::Out, std::format("no PCH candidates for '{}': it needs 3 or more C++ files that mostly "
                                                   "include the same external <...> headers\n", name));
        return kOk;
    }
    if (!apply || sug->hasPch || mt->pch || mt->pchReuseFrom) {
        diag::write(diag::Stream::Out, profile::pchReport({*sug}, 1));
        if (mt->pch || mt->pchReuseFrom)
            diag::write(diag::Stream::Out, std::format("\n'{}' already sets {}; nothing to apply\n", name, mt->pch ? "pch" : "pch_reuse_from"));
        else if (!apply)
            diag::write(diag::Stream::Out, std::format("\nrun `cmakeplus pch {} --apply` to write this header and set pch in the manifest\n", name));
        return kOk;
    }

    // Where: next to the target's sources, relative to its manifest.
    const fs::path manifestDir = mt->origin ? mt->origin->dir : s.manifest->dir;
    const fs::path manifestFile = manifestDir / "cmakeplus.toml";
    const std::string dir = mt->sources.empty() ? std::string() : literalDir(mt->sources.front().value);
    std::string rel = dir.empty() ? "pch.h" : dir + "/pch.h";
    if (platform::statFile(manifestDir / platform::fromUtf8(rel)).exists)
        rel = dir.empty() ? name + "_pch.h" : std::format("{}/{}_pch.h", dir, name);
    if (platform::statFile(manifestDir / platform::fromUtf8(rel)).exists) {
        diag::write(diag::Stream::Err, std::format("error: '{}' already exists; write the header yourself and set pch\n", rel));
        return kUsage;
    }

    // A project can have only a cmakeplus.build script, which is for its author to edit.
    auto text = platform::statFile(manifestFile).exists ? platform::readFile(manifestFile) : diag::Result<std::string>("");
    if (!text) {
        s.report(text.error());
        return kUsage;
    }
    // Insert `pch = ...` right after the [target.<name>] header line.
    std::string edited;
    bool inserted = false;
    std::size_t lineNo = 0, at = 0;
    std::string_view rest = *text;
    while (!rest.empty()) {
        const auto nl = rest.find('\n');
        const std::string_view line = rest.substr(0, nl == std::string_view::npos ? rest.size() : nl + 1);
        rest.remove_prefix(line.size());
        ++lineNo;
        edited += line;
        const std::string t = trim(line.substr(0, line.find('#')).substr(0, line.find('\n')));
        if (!inserted && (t == std::format("[target.{}]", name) || t == std::format("[target.\"{}\"]", name))) {
            if (!edited.ends_with('\n')) edited += '\n';
            edited += std::format("pch = \"{}\"  # written by cmakeplus pch --apply\n", rel);
            inserted = true;
            at = lineNo + 1;
        }
    }
    if (!inserted) {
        diag::write(diag::Stream::Out, profile::pchReport({*sug}, 1));
        diag::write(diag::Stream::Err, std::format("error: cannot find a [target.{}] line in {}; set pch yourself\n", name,
                                                   platform::toUtf8(manifestFile)));
        return kUsage;
    }
    diag::Diagnostics d;
    manifest::ParseOptions po;
    po.checkReferences = !mt->origin;  // a member's deps may name other members' targets
    if (!manifest::parse(edited, platform::toUtf8(manifestFile), d, po)) {
        s.report(d);
        diag::write(diag::Stream::Err, "error: the edited manifest does not parse; nothing was changed\n");
        return kInternal;
    }

    std::string header = std::format("#pragma once\n// Precompiled header of target {}, written by `cmakeplus pch --apply`.\n"
                                     "// Keep only big, stable headers here: any change rebuilds the whole target.\n", name);
    for (const auto& h : sug->headers) header += std::format("#include <{}>\n", h.header);
    const fs::path headerPath = manifestDir / platform::fromUtf8(rel);
    std::error_code ec;
    fs::create_directories(headerPath.parent_path(), ec);
    if (auto w = platform::atomicWrite(headerPath, header); !w) {
        s.report(w.error());
        return kInternal;
    }
    if (auto w = platform::atomicWrite(manifestFile, edited); !w) {
        s.report(w.error());
        return kInternal;
    }
    const std::string shown = fp::relativeTo(fp::normalizePath(platform::toUtf8(manifestFile)),
                                             fp::normalizePath(platform::toUtf8(s.root)), false);
    diag::write(diag::Stream::Out, std::format("wrote {} ({} header{})\nset pch = \"{}\" in [target.{}] ({}:{})\n", rel,
                                               sug->headers.size(), sug->headers.size() == 1 ? "" : "s", rel, name, shown, at));
    return kOk;
}

}  // namespace cmakeplus::cli
