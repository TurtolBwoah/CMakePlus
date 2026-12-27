// `cmakeplus report --against <commit>`: what the edits since a commit do to
// compile times, and which changed file is behind it. Compiles a sample of the
// files that the edits reach as they are and as they were, both at once, so
// that a slow or busy computer slows both.
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/exec/prepass.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <set>

namespace cmakeplus::cli {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t kSample = 12;  // compiles measured per kind
const std::string kNew = "(new source files)", kGone = "(removed source files)";
constexpr double kNoise = 0.02;      // smaller differences say nothing

std::string firstLine(const std::string& s) { return trim(std::string_view(s).substr(0, s.find('\n'))); }

// The output of a git command run in `dir`; nullopt after an error (`why` holds git's words).
std::optional<std::string> git(const fs::path& dir, std::vector<std::string> args, std::string* why = nullptr) {
    const auto exe = platform::findOnPath("git");
    if (!exe) {
        if (why) *why = "git is not on PATH";
        return std::nullopt;
    }
    platform::ProcessSpec spec;
    spec.exe = *exe;
    // Its warnings about line ends would mix with the output.
    spec.args = {"-C", platform::toUtf8(dir), "-c", "core.safecrlf=false"};
    spec.args.insert(spec.args.end(), std::make_move_iterator(args.begin()), std::make_move_iterator(args.end()));
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (r && r->exitCode == 0) return std::move(r->output);
    if (why) *why = firstLine(r ? r->output : r.error().message);
    return std::nullopt;
}

// A path for comparing: MSVC reports headers in the case that the source wrote.
std::string folded(std::string path) {
#ifdef _WIN32
    std::ranges::transform(path, path.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
#endif
    return path;
}

struct Tree {
    Session s;
    std::string config;
    std::optional<Prepared> p;
    std::map<std::string, std::vector<std::string>> deps;  // by output, relative to the root; the inputs also folded
    std::map<std::string, const graph::Action*> compiles;  // by output

    [[nodiscard]] const graph::Graph& g() const { return *p->graph; }
    [[nodiscard]] std::string relative(std::string_view path) const {
        const std::string& root = g().meta().root;
        #ifdef _WIN32
        return std::string(fp::relativeTo(fp::joinPath(root, path), root, true));
#else
        return std::string(fp::relativeTo(fp::joinPath(root, path), root, false));
#endif
    }
    void index() {
        for (const auto& a : g().actions())
            if (a.kind == graph::ActionKind::Compile || a.kind == graph::ActionKind::Pch) compiles[relative(g().artifact(a.outputs.front()).path)] = &a;
    }
    void readDeps() {
        deps.clear();
        for (const auto& [out, in] : exec::readNinjaDeps(g().meta().buildDir + "/.ninja_deps")) {
            auto& list = deps[relative(out)];
            for (const auto& i : in) list.push_back(folded(relative(i)));
            std::ranges::sort(list);
        }
    }
    // The command without this tree's own folder.
    [[nodiscard]] std::string command(const graph::Action& a) const {
        std::string all;
        for (const auto& arg : a.argv) all += arg + '\n';
        for (std::size_t at = 0; (at = all.find(g().meta().root, at)) != std::string::npos;) all.erase(at, g().meta().root.size());
        return all;
    }
    // Every file the compile reads, also through its precompiled header.
    [[nodiscard]] std::set<std::string> reads(const std::string& output) const {
        std::set<std::string> out;
        const auto visit = [&](auto&& self, const std::string& o) -> void {
            if (const auto d = deps.find(o); d != deps.end()) out.insert(d->second.begin(), d->second.end());
            const auto a = compiles.find(o);
            if (a == compiles.end()) return;
            for (const auto* list : {&a->second->inputs, &a->second->implicitInputs})
                for (const auto id : *list) {
                    const std::string path = relative(g().artifact(id).path);
                    if (out.insert(folded(path)).second && compiles.contains(path)) self(self, path);
                }
        };
        visit(visit, output);
        return out;
    }
};

// The files that the lines added to `file` since `commit` include, as written.
std::string addedIncludes(const fs::path& root, const std::string& commit, const std::string& file) {
    const auto diff = git(root, {"diff", "-U0", commit, "--", file});
    std::string out;
    std::size_t count = 0;
    for (std::string_view rest = diff ? std::string_view(*diff) : std::string_view(); !rest.empty();) {
        const auto nl = rest.find('\n');
        std::string line = trim(rest.substr(0, nl));
        rest.remove_prefix(nl == std::string_view::npos ? rest.size() : nl + 1);
        if (!line.starts_with('+')) continue;
        line = trim(line.substr(1));
        if (!line.starts_with('#')) continue;
        line = trim(line.substr(1));
        if (!line.starts_with("include")) continue;
        line = trim(line.substr(7));
        const auto end = line.empty() ? std::string::npos : line.find(line.front() == '<' ? '>' : '"', 1);
        if (end == std::string::npos) continue;
        if (++count <= 4) out += (out.empty() ? "now includes " : ", ") + line.substr(0, end + 1);
    }
    return count > 4 ? out + std::format(" and {} more", count - 4) : out;
}

struct Pair {
    std::string output;
    const graph::Action *was = nullptr, *is = nullptr;  // one can be missing
};

std::string seconds(double s, bool sign = false) { return sign ? std::format("{:+.2f} s", s) : std::format("{:.2f} s", s); }

}  // namespace

int cmdReportAgainst(Session& s, const BuildOptions& o, const std::string& ref, std::optional<double> maxSlower) {
    std::string why;
    auto commit = git(s.root, {"merge-base", ref, "HEAD"}, &why);  // so that the other side's own commits do not count
    if (!commit) {
        diag::write(diag::Stream::Err, std::format("error: cannot compare with '{}': {}\n", ref, why.empty() ? "no commit in common (a shallow clone?)" : why));
        return kUsage;
    }
    *commit = firstLine(*commit);
    const std::string config = o.config.value_or(model::configNames(*s.manifest).front());

    Tree now;
    now.config = config;
    BuildOptions build = o;
    build.config = config;
    if (const int rc = cmdBuild(s, build); rc != kOk) return rc;  // for the headers that each file reads
    now.p = prepare(s, config);
    if (!now.p) return kUsage;
    now.index();
    now.readDeps();

    const fs::path scratch = s.root / ".cmakeplus" / "against", checkout = scratch / "tree";
    const auto cleanUp = [&] {
        (void)git(s.root, {"worktree", "remove", "--force", platform::toUtf8(checkout)});
        std::error_code ec;
        fs::remove_all(scratch, ec);
        (void)git(s.root, {"worktree", "prune"});
    };
    struct Finally {
        const decltype(cleanUp)& f;
        ~Finally() { f(); }
    };
    cleanUp();  // what an interrupted run left
    const Finally atEnd{cleanUp};
    std::error_code ec;
    fs::create_directories(scratch, ec);
    const auto prefix = git(s.root, {"rev-parse", "--show-prefix"});
    if (!prefix || !git(s.root, {"worktree", "add", "--detach", platform::toUtf8(checkout), *commit}, &why)) {
        diag::write(diag::Stream::Err, std::format("error: cannot check out {}: {}\n", *commit, why));
        return kUsage;
    }
    // shortcut: git submodules stay empty in the checkout; run `git submodule update` there when a project needs them
    Tree old;
    old.config = config;
    old.s.global = s.global;
    old.s.global.directory = checkout / platform::fromUtf8(firstLine(*prefix));
    old.s.platform = s.platform;
    if (!platform::statFile(old.s.global.directory / manifest::kManifestName).exists) {
        diag::write(diag::Stream::Err, std::format("error: {} has no {} in this folder\n", commit->substr(0, 12), manifest::kManifestName));
        return kUsage;
    }
    if (!loadProject(old.s) || !(old.p = prepare(old.s, config))) return kUsage;
    old.index();
    const auto make = [&](Tree& t, std::vector<std::string> outputs) {
        for (auto& out : outputs) out = fp::joinPath(t.g().meta().root, out);
        return outputs.empty() ? int{kOk} : buildOutputs(t.s, *t.p, t.config, build, std::move(outputs));
    };

    std::map<std::string, std::string> changed;  // folded -> as git writes it
    if (const auto names = git(s.root, {"diff", "--name-only", "--relative", "-z", *commit}))
        for (std::string_view rest = *names; rest.contains('\0'); rest.remove_prefix(rest.find('\0') + 1)) {
            const std::string name(rest.substr(0, rest.find('\0')));
            changed.emplace(folded(name), name);
        }

    std::vector<Pair> headers, edited, fresh, gone;  // precompiled headers first: their users wait for them
    std::set<std::string> dirtyPch;
    std::vector<std::string> oldPch;
    for (const auto& [out, a] : old.compiles)
        if (a->kind == graph::ActionKind::Pch) oldPch.push_back(out);
    if (const int rc = make(old, oldPch); rc != kOk) return rc;
    old.readDeps();
    std::map<std::string, std::size_t> readers;  // changed file -> compiles
    for (const bool pch : {true, false})
        for (const auto& [out, a] : now.compiles) {
            if ((a->kind == graph::ActionKind::Pch) != pch || !a->rspPath.empty() || graph::exportsModule(*a)) continue;
            const auto was = old.compiles.find(out);
            const auto reads = now.reads(out);
            const bool isNew = was == old.compiles.end();
            bool reached = isNew || now.command(*a) != old.command(*was->second) || (pch && now.deps[out] != old.deps[out]);
            for (const auto& r : reads) {
                reached |= dirtyPch.contains(r);
                if (const auto c = changed.find(r); c != changed.end()) {
                    reached = true;
                    if (!isNew) ++readers[c->second];
                }
            }
            if (!reached) continue;
            if (pch) dirtyPch.insert(folded(out));
            (isNew ? fresh : pch ? headers : edited).push_back({out, isNew ? nullptr : was->second, a});
        }
    readers[kNew] = fresh.size();
    for (const auto& [out, a] : old.compiles)
        if (!now.compiles.contains(out) && a->rspPath.empty() && !graph::exportsModule(*a)) gone.push_back({out, a, nullptr});
    readers[kGone] = gone.size();
    if (headers.empty() && edited.empty() && fresh.empty() && gone.empty()) {
        diag::write(diag::Stream::Out, std::format("no compile reads anything that changed since {}\n", commit->substr(0, 12)));
        return kOk;
    }

    // What each side needs for its sample, such as generated sources.
    const auto sampled = [](std::vector<Pair>& all) {
        std::vector<Pair> some;
        const std::size_t n = std::min(kSample, all.size());
        for (std::size_t i = 0; i < n; ++i) some.push_back(all[(2 * i + 1) * all.size() / (2 * n)]);
        return some;
    };
    struct Group {
        double weight = 0;  // compiles that each sampled one stands for
        std::vector<Pair> pairs;
    };
    std::vector<Group> groups;
    std::vector<std::string> needed;
    std::size_t count = 0, measured = 0;
    for (auto* all : {&headers, &edited, &fresh, &gone}) {
        Group group{0, sampled(*all)};
        if (group.pairs.empty()) continue;
        group.weight = static_cast<double>(all->size()) / static_cast<double>(group.pairs.size());
        for (const auto& p : group.pairs)
            if (p.was) needed.push_back(p.output);
        count += all->size();
        measured += group.pairs.size();
        groups.push_back(std::move(group));
    }
    if (const int rc = make(old, needed); rc != kOk) return rc;

    diag::info("timing {} of the {} compiles that the changes since {} reach, before and after at the same time", measured, count, commit->substr(0, 12));
    const std::string dir = fp::normalizePath(platform::toUtf8(scratch));
    double total[2] = {0, 0};
    std::map<std::string, double> behind;  // changed file -> seconds in the compiles that read it
    for (const auto& group : groups)
        for (const auto& pair : group.pairs) {
            double best[2] = {HUGE_VAL, HUGE_VAL};
            std::string failure;
            for (int round = 0; round < 3; ++round) {
                double took[2] = {0, 0};
                std::string error[2];
                parallel(2, [&](std::size_t v) {
                    const auto* a = v ? pair.is : pair.was;
                    if (!a) return;
                    const auto spec = compileLike((v ? now : old).g(), *a, std::format("{}/{}.out", dir, v), "", {});
                    const auto start = std::chrono::steady_clock::now();
                    const auto r = platform::runProcess(spec);
                    took[v] = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                    if (!r || r->exitCode != 0) error[v] = r ? r->output + ' ' : r.error().message;
                });
                failure = error[0] + error[1];
                if (!failure.empty()) break;
                for (int v : {0, 1}) best[v] = std::min(best[v], took[v]);
            }
            if (!failure.empty()) {
                diag::write(diag::Stream::Err, std::format("error: could not compile {} on its own:\n{}\n", pair.output, failure));
                return kBuildFailed;
            }
            for (int v : {0, 1}) total[v] += best[v] * group.weight;
            const double more = (best[1] - best[0]) * group.weight;
            if (!pair.was || !pair.is) {
                behind[pair.is ? kNew : kGone] += more;
                continue;
            }
            for (const auto& r : now.reads(pair.output))
                if (const auto c = changed.find(r); c != changed.end()) behind[c->second] += more;
        }

    const double slower = total[1] - total[0];
    const bool noise = std::abs(slower) < kNoise * total[0];
    std::string text = std::format("compile time of what the changes since {} reach ({} compile{}): {} before, {} now ({}{})\n", commit->substr(0, 12), count,
                                   count == 1 ? "" : "s", seconds(total[0]), seconds(total[1]), seconds(slower, true),
                                   total[0] > 0 ? std::format(", {:+.1f}%", slower / total[0] * 100) : "");
    std::vector<std::pair<double, std::string>> rows;
    for (const auto& [file, sec] : behind) rows.emplace_back(-std::abs(sec), file);
    std::ranges::sort(rows);
    if (noise) {
        text += "that is within what timings vary by\n";
    } else if (!rows.empty()) {
        text += std::format("\n{:>10}  {:>8}  {}\n", "change", "compiles", "changed file that they read");
        for (std::size_t i = 0; i < std::min<std::size_t>(rows.size(), 10); ++i) {
            const auto& file = rows[i].second;
            const std::string added = file.starts_with('(') ? "" : addedIncludes(s.root, *commit, file);
            text += std::format("{:>10}  {:>8}  {}{}\n", seconds(behind.at(file), true), readers[file], file, added.empty() ? "" : " (" + added + ")");
        }
    }
    diag::write(diag::Stream::Out, text);
    if (maxSlower && !noise && slower > *maxSlower) {
        diag::write(diag::Stream::Err, std::format("error: that is more than the {} that --max-slower allows\n", seconds(*maxSlower)));
        return kBuildFailed;
    }
    return kOk;
}

}  // namespace cmakeplus::cli
