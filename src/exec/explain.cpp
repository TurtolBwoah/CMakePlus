#include <cmakeplus/exec/explain.hpp>
#include <cmakeplus/exec/prepass.hpp>

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/platform/process.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <format>

namespace cmakeplus::exec {

namespace {

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

bool consume(std::string_view& s, std::string_view prefix) {
    if (!s.starts_with(prefix)) return false;
    s.remove_prefix(prefix.size());
    return true;
}

// Drops a trailing " (123 vs 456)" mtime pair.
std::string_view dropMtimes(std::string_view s) {
    if (s.ends_with(")")) {
        const auto open = s.rfind(" (");
        if (open != std::string_view::npos && s.find(" vs ", open) != std::string_view::npos) s = s.substr(0, open);
    }
    return s;
}

// Splits "A older than most recent input B" into A and B.
bool splitOlder(std::string_view s, std::string_view& a, std::string_view& b) {
    constexpr std::string_view kMid = " older than most recent input ";
    const auto p = s.find(kMid);
    if (p == std::string_view::npos) return false;
    a = s.substr(0, p);
    b = s.substr(p + kMid.size());
    return true;
}

std::vector<std::string_view> lines(std::string_view text) {
    std::vector<std::string_view> out;
    while (!text.empty()) {
        const auto nl = text.find('\n');
        std::string_view l = text.substr(0, nl);
        if (l.ends_with('\r')) l.remove_suffix(1);
        out.push_back(l);
        if (nl == std::string_view::npos) break;
        text.remove_prefix(nl + 1);
    }
    return out;
}

Result<std::string> runCaptured(const graph::Graph& g, const Tools& tools, std::vector<std::string> args) {
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(tools.ninja);
    spec.cwd = platform::fromUtf8(g.meta().root);
    spec.args = {"-f", fp::relativeTo(g.meta().buildDir + "/build.ninja", g.meta().root, kWindows)};
    spec.args.insert(spec.args.end(), args.begin(), args.end());
    spec.env = ninjaEnvironment(g);
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    if (r->exitCode != 0) {
        auto e = diag::makeError("E4002", std::format("ninja {} failed (exit code {})", args.front(), r->exitCode));
        e.notes.push_back(r->output);
        return std::unexpected(e);
    }
    return std::move(r->output);
}

}  // namespace

bool rewriteExplainLine(std::string_view line, ExplainReason& out) {
    line = dropMtimes(line);
    std::string_view a, b;
    if (line.ends_with(" is dirty")) return false;
    if (consume(line, "output ")) {
        if (line.ends_with(" doesn't exist")) {
            out = {std::string(line.substr(0, line.size() - 14)), "does not exist yet"};
            return true;
        }
        if (splitOlder(line, a, b)) {
            out = {std::string(a), std::format("is older than its input {}", b)};
            return true;
        }
    } else if (consume(line, "recorded mtime of ") || consume(line, "restat of output ")) {
        if (splitOlder(line, a, b)) {
            out = {std::string(a), std::format("was built before its input {} last changed", b)};
            return true;
        }
    } else if (consume(line, "command line changed for ")) {
        out = {std::string(line), "has a different command line than when it was built (flags or tool changed)"};
        return true;
    } else if (line.ends_with(" has no in-edge and is missing")) {
        out = {std::string(line.substr(0, line.size() - 30)), "is missing and no action creates it"};
        return true;
    } else if (consume(line, "dyndep ")) {
        out = {"", std::format("dyndep {}", line)};
        return true;
    }
    out = {"", std::string(line)};
    return true;
}

DryRun parseDryRun(std::string_view output) {
    DryRun r;
    for (std::string_view l : lines(output)) {
        if (consume(l, "ninja explain: ")) {
            if (l.ends_with(" is dirty")) {
                r.dirty.emplace_back(l.substr(0, l.size() - 9));
                continue;
            }
            ExplainReason reason;
            if (rewriteExplainLine(l, reason)) r.reasons.push_back(std::move(reason));
        } else if (l.starts_with("ninja: ") || l.empty()) {
            continue;
        } else {
            // "[3/4] CXX src/a.cpp" (the status prefix depends on NINJA_STATUS).
            if (l.starts_with('[')) {
                const auto close = l.find("] ");
                if (close != std::string_view::npos) l.remove_prefix(close + 2);
            }
            r.steps.emplace_back(l);
        }
    }
    return r;
}

std::vector<RecordedDeps> parseDeps(std::string_view output) {
    std::vector<RecordedDeps> out;
    for (std::string_view l : lines(output)) {
        if (l.empty()) continue;
        if (l.starts_with("    ")) {
            if (!out.empty()) out.back().inputs.emplace_back(l.substr(4));
            continue;
        }
        // "out/a.o: #deps 2, deps mtime 123 (VALID)"
        const auto colon = l.find(": #deps ");
        if (colon == std::string_view::npos) continue;
        RecordedDeps d;
        d.output = std::string(l.substr(0, colon));
        d.valid = !l.ends_with("(STALE)");
        out.push_back(std::move(d));
    }
    return out;
}

Result<DryRun> dryRun(const graph::Graph& g, const Tools& tools, const std::vector<std::string>& outputs) {
    std::vector<std::string> args{"-n", "-d", "explain"};
    for (const auto& o : outputs) args.push_back(fp::relativeTo(o, g.meta().root, kWindows));
    auto text = runCaptured(g, tools, std::move(args));
    if (!text) return std::unexpected(text.error());
    return parseDryRun(*text);
}

Result<std::vector<RecordedDeps>> recordedDeps(const graph::Graph& g, const Tools& tools,
                                               const std::vector<std::string>& outputs) {
    std::vector<std::string> args{"-t", "deps"};
    for (const auto& o : outputs) args.push_back(fp::relativeTo(o, g.meta().root, kWindows));
    auto text = runCaptured(g, tools, std::move(args));
    if (!text) return std::unexpected(text.error());
    return parseDeps(*text);
}

std::vector<FailedStep> parseFailures(std::string_view output) {
    std::vector<FailedStep> out;
    bool inBlock = false, sawCommand = false;
    for (std::string_view l : lines(output)) {
        if (consume(l, "FAILED: ")) {
            FailedStep f;
            // Outputs are space separated; Ninja escapes spaces in paths with '$'.
            std::string cur;
            for (std::size_t i = 0; i < l.size(); ++i) {
                if (l[i] == '$' && i + 1 < l.size()) {
                    cur += l[++i];
                } else if (l[i] == ' ') {
                    if (!cur.empty()) f.outputs.push_back(std::move(cur));
                    cur.clear();
                } else {
                    cur += l[i];
                }
            }
            if (!cur.empty()) f.outputs.push_back(std::move(cur));
            out.push_back(std::move(f));
            inBlock = true;
            sawCommand = false;
            continue;
        }
        if (!inBlock) continue;
        if (l.starts_with("ninja: ") || (l.starts_with('[') && l.find("] ") != std::string_view::npos)) {
            inBlock = false;
            continue;
        }
        if (!sawCommand) {  // the line after FAILED is the command
            sawCommand = true;
            continue;
        }
        out.back().text += std::string(l) + "\n";
    }
    return out;
}

Result<CapturedRun> runNinjaCaptured(const graph::Graph& g, const Tools& tools, const std::vector<std::string>& outputs,
                                     unsigned jobs) {
    (void)refreshStalePchs(g, tools);
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(tools.ninja);
    spec.cwd = platform::fromUtf8(g.meta().root);
    spec.args = {"-f", fp::relativeTo(g.meta().buildDir + "/build.ninja", g.meta().root, kWindows), "-k", "0"};
    if (jobs) spec.args.insert(spec.args.end(), {"-j", std::to_string(jobs)});
    for (const auto& o : outputs) spec.args.push_back(fp::relativeTo(o, g.meta().root, kWindows));
    spec.env = ninjaEnvironment(g);
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    return CapturedRun{r->exitCode, std::move(r->output)};
}

}  // namespace cmakeplus::exec
