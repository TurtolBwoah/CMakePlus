#include <cmakeplus/profile/profile.hpp>

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/pkg/json.hpp>

// Flamegrapher's single-header writer for .flamegraph files, zstd-compressed.
#define FLAMEGRAPHER_IMPLEMENTATION
#define FG_USE_ZSTD
#include <flamegrapher.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <unordered_map>

namespace cmakeplus::profile {

namespace {

// "1.2 ms", "456 ms", "1.23 s" for microseconds.
std::string formatMicros(std::uint64_t us) {
    if (us < 10'000) return std::format("{:.1f} ms", static_cast<double>(us) / 1000.0);
    return formatDuration(us / 1000);
}


#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

std::string lowerIfWindows(std::string s) {
    if (kWindows) std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool toU64(std::string_view s, std::uint64_t& out) {
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() && p == s.data() + s.size();
}

std::string jsonEscape(std::string_view s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\t': o += "\\t"; break;
            case '\r': o += "\\r"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) o += std::format("\\u{:04x}", static_cast<unsigned>(c));
                else o += c;
        }
    }
    return o;
}

std::vector<LogEntry> parseFrom(std::string_view text, std::size_t from) {
    std::vector<LogEntry> out;
    std::size_t pos = from;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) break;  // a partial last line is still being written
        std::string_view line = text.substr(pos, nl - pos);
        pos = nl + 1;
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        // start \t end \t mtime \t output \t hash
        std::string_view f[5];
        std::size_t n = 0;
        while (n < 5) {
            const auto tab = line.find('\t');
            f[n++] = line.substr(0, tab);
            if (tab == std::string_view::npos) break;
            line.remove_prefix(tab + 1);
        }
        if (n != 5) continue;
        LogEntry e;
        if (!toU64(f[0], e.startMs) || !toU64(f[1], e.endMs) || e.endMs < e.startMs || f[3].empty()) continue;
        e.output = std::string(f[3]);
        out.push_back(std::move(e));
    }
    return out;
}

bool knownVersion(std::string_view text) {
    return text.starts_with("# ninja log v5") || text.starts_with("# ninja log v6") || text.starts_with("# ninja log v7");
}

}  // namespace

std::vector<LogEntry> parseNinjaLog(std::string_view text) {
    if (!knownVersion(text)) return {};
    return parseFrom(text, 0);
}

std::vector<LogEntry> lastRun(std::string_view text, std::uint64_t offset) {
    if (!knownVersion(text)) return {};
    if (offset > 0 && offset <= text.size() && text[offset - 1] == '\n') return parseFrom(text, offset);
    auto all = parseFrom(text, 0);
    std::size_t first = all.size();
    while (first > 0 && (first == all.size() || all[first - 1].endMs <= all[first].endMs)) --first;
    all.erase(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(first));
    return all;
}

std::vector<LogEntry> latestPerOutput(const std::vector<LogEntry>& entries) {
    std::map<std::string, std::size_t> last;
    for (std::size_t i = 0; i < entries.size(); ++i) last[entries[i].output] = i;
    std::vector<std::size_t> idx;
    for (const auto& [_, i] : last) idx.push_back(i);
    std::ranges::sort(idx);
    std::vector<LogEntry> out;
    for (auto i : idx) out.push_back(entries[i]);
    return out;
}

std::vector<Step> stepsOf(const graph::Graph& g, const std::vector<LogEntry>& entries) {
    // Only the logged outputs: after a small edit that is a few of thousands.
    std::unordered_map<std::string, graph::ActionId> producer;
    for (const auto& e : entries) producer.try_emplace(lowerIfWindows(fp::joinPath(g.meta().root, e.output)));
    for (const auto& a : g.artifacts())
        if (a.producer.valid())
            if (const auto it = producer.find(lowerIfWindows(a.path)); it != producer.end() && !it->second.valid()) it->second = a.producer;
    std::map<std::uint32_t, Step> byAction;
    for (const auto& e : entries) {
        auto it = producer.find(lowerIfWindows(fp::joinPath(g.meta().root, e.output)));
        if (!it->second.valid()) continue;
        Step& s = byAction[it->second.v];
        if (!s.action.valid() || e.endMs > s.endMs) s = Step{it->second, e.startMs, e.endMs, 0};
    }
    std::vector<Step> steps;
    for (auto& [_, s] : byAction) steps.push_back(s);
    std::ranges::stable_sort(steps, [](const Step& a, const Step& b) {
        return a.startMs != b.startMs ? a.startMs < b.startMs : a.action < b.action;
    });
    std::vector<std::uint64_t> laneEnd;  // greedy: first lane that is free
    for (auto& s : steps) {
        std::uint32_t lane = 0;
        while (lane < laneEnd.size() && laneEnd[lane] > s.startMs) ++lane;
        if (lane == laneEnd.size()) laneEnd.push_back(0);
        laneEnd[lane] = s.endMs;
        s.lane = lane;
    }
    return steps;
}

void applyCacheStatus(const graph::Graph& g, std::vector<Step>& steps, std::string_view lines) {
    std::unordered_map<std::string, char> byOutput;
    while (!lines.empty()) {
        const auto nl = lines.find('\n');
        const std::string_view line = lines.substr(0, nl);
        lines = nl == std::string_view::npos ? std::string_view() : lines.substr(nl + 1);
        if (line.size() < 3 || line[1] != ' ') continue;
        byOutput[std::string(line.substr(2))] = line[0];  // later lines win
    }
    if (byOutput.empty()) return;
    for (auto& s : steps) {
        const auto& a = g.action(s.action);
        if (a.outputs.empty()) continue;
        const std::string& abs = g.artifact(a.outputs.front()).path;
        auto it = byOutput.find(abs);
        if (it == byOutput.end()) it = byOutput.find(fp::relativeTo(abs, g.meta().root, kWindows));
        if (it != byOutput.end()) s.cache = it->second;
    }
}

std::string_view cacheStatusText(char code) {
    switch (code) {
        case 'H': return "restored from the cache";
        case 'R': return "restored from the remote cache";
        case 'N': return "done by another computer";
        case 'S': return "stored in the cache";
        case 'I': return "half compiled: the code means the same as before";
        case 'U': return "stored in the cache and uploaded";
        case 'M': return "not cacheable";
        case 'F': return "cache: failed";
        case 'V': return "cache: VERIFICATION MISMATCH";
        case 'Q': return "not cached: its kind of step failed cache verification";
        default: return "";
    }
}

std::string chromeTrace(const graph::Graph& g, const std::vector<Step>& steps) {
    std::string o = "{\"displayTimeUnit\": \"ms\", \"traceEvents\": [\n";
    std::uint32_t lanes = 0;
    for (const auto& s : steps) lanes = std::max(lanes, s.lane + 1);
    o += std::format("  {{\"name\": \"process_name\", \"ph\": \"M\", \"pid\": 1, \"args\": {{\"name\": \"cmakeplus {} ({})\"}}}}",
                     jsonEscape(g.meta().projectName), jsonEscape(g.meta().config));
    for (std::uint32_t l = 0; l < lanes; ++l)
        o += std::format(",\n  {{\"name\": \"thread_name\", \"ph\": \"M\", \"pid\": 1, \"tid\": {}, \"args\": {{\"name\": \"slot {}\"}}}}", l, l + 1);
    for (const auto& s : steps) {
        const auto& a = g.action(s.action);
        std::string target;
        if (a.target < g.targets().size()) target = g.targets()[a.target].name;
        o += std::format(",\n  {{\"name\": \"{}\", \"cat\": \"{}\", \"ph\": \"X\", \"ts\": {}, \"dur\": {}, \"pid\": 1, \"tid\": {}, "
                         "\"args\": {{\"target\": \"{}\", \"output\": \"{}\"{}}}}}",
                         jsonEscape(a.description), graph::toString(a.kind), s.startMs * 1000, s.durationMs() * 1000, s.lane,
                         jsonEscape(target),
                         a.outputs.empty() ? std::string() : jsonEscape(fp::relativeTo(g.artifact(a.outputs.front()).path, g.meta().root, kWindows)),
                         s.cache ? std::format(", \"cache\": \"{}\"", cacheStatusText(s.cache)) : std::string());
    }
    o += "\n]}\n";
    return o;
}

CriticalPath criticalPath(const graph::Graph& g, const std::vector<Step>& steps) {
    std::vector<std::uint64_t> cost(g.actions().size(), 0);
    for (const auto& s : steps) cost[s.action.v] = s.durationMs();
    std::vector<std::uint64_t> finish(g.actions().size(), 0);
    std::vector<graph::ActionId> via(g.actions().size());
    for (auto id : g.topoOrder()) {
        const auto& a = g.action(id);
        std::uint64_t start = 0;
        auto consider = [&](graph::ArtifactId in) {
            const auto p = g.producerOf(in);
            if (p.valid() && finish[p.v] > start) {
                start = finish[p.v];
                via[id.v] = p;
            }
        };
        for (auto in : a.inputs) consider(in);
        for (auto in : a.implicitInputs) consider(in);
        for (auto in : a.orderOnly) consider(in);
        finish[id.v] = start + cost[id.v];
    }
    CriticalPath cp;
    graph::ActionId end;
    for (std::uint32_t i = 0; i < finish.size(); ++i)
        if (!end.valid() || finish[i] > finish[end.v]) end = graph::ActionId{i};
    if (!end.valid() || finish[end.v] == 0) return cp;
    cp.totalMs = finish[end.v];
    for (auto a = end; a.valid(); a = via[a.v])
        if (cost[a.v] > 0) cp.chain.push_back(a);
    std::ranges::reverse(cp.chain);
    return cp;
}

std::vector<std::string> angleIncludes(std::string_view src) {
    std::vector<std::string> out;
    bool inBlock = false;
    while (!src.empty()) {
        const auto nl = src.find('\n');
        std::string_view line = src.substr(0, nl);
        src = nl == std::string_view::npos ? std::string_view{} : src.substr(nl + 1);
        // Drop block comments (possibly spanning lines) and line comments.
        std::string text;
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (inBlock) {
                if (line.compare(i, 2, "*/") == 0) {
                    inBlock = false;
                    ++i;
                }
                continue;
            }
            if (line.compare(i, 2, "/*") == 0) {
                inBlock = true;
                ++i;
                continue;
            }
            if (line.compare(i, 2, "//") == 0) break;
            text += line[i];
        }
        std::string_view t = text;
        auto skipWs = [&] {
            while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.remove_prefix(1);
        };
        skipWs();
        if (!t.starts_with('#')) continue;
        t.remove_prefix(1);
        skipWs();
        if (!t.starts_with("include")) continue;
        t.remove_prefix(7);
        skipWs();
        if (!t.starts_with('<')) continue;
        const auto close = t.find('>');
        if (close == std::string_view::npos || close == 1) continue;
        out.emplace_back(t.substr(1, close - 1));
    }
    return out;
}

std::vector<PchSuggestion> suggestPch(const graph::Graph& g, const std::map<std::string, std::vector<std::string>>& includes,
                                      const std::vector<Step>& latest,
                                      const std::function<bool(std::uint32_t, const std::string&)>& isProjectHeader,
                                      std::size_t minSources, const std::map<std::uint32_t, CompileTrace>& traces) {
    std::vector<std::uint64_t> ms(g.actions().size(), 0);
    for (const auto& st : latest) ms[st.action.v] = st.durationMs();
    std::vector<PchSuggestion> out(g.targets().size());
    std::vector<std::map<std::string, std::size_t>> counts(g.targets().size());
    for (std::size_t i = 0; i < g.targets().size(); ++i) out[i].target = g.targets()[i].name;
    for (std::uint32_t id = 0; id < g.actions().size(); ++id) {
        const auto& a = g.actions()[id];
        if (a.target >= out.size()) continue;
        auto& sug = out[a.target];
        if (a.kind == graph::ActionKind::Pch) sug.hasPch = true;
        if (a.kind != graph::ActionKind::Compile || a.inputs.empty() || a.description.starts_with("CC ")) continue;
        std::vector<std::string> files;
        if (a.unity) {
            for (auto in : a.implicitInputs)
                if (g.artifact(in).kind == graph::ArtifactKind::Source) files.push_back(g.artifact(in).path);
        } else {
            files.push_back(g.artifact(a.inputs.front()).path);
        }
        sug.compileMs += ms[id];
        for (const auto& f : files) {
            ++sug.sources;
            const auto it = includes.find(f);
            if (it == includes.end()) continue;
            std::set<std::string> seen(it->second.begin(), it->second.end());
            for (const auto& h : seen) ++counts[a.target][h];
        }
    }
    std::vector<PchSuggestion> result;
    for (std::size_t i = 0; i < out.size(); ++i) {
        auto& sug = out[i];
        if (sug.sources < minSources) continue;
        for (const auto& [h, n] : counts[i])
            if (n * 2 >= sug.sources && !(isProjectHeader && isProjectHeader(static_cast<std::uint32_t>(i), h)))
                sug.headers.push_back({h, n});
        if (sug.headers.empty()) continue;
        // Measured cost: the outermost include of a file ending in /<header>
        // in each traced compile of the target.
        bool measured = false;
        for (const auto& [id, t] : traces) {
            if (id >= g.actions().size() || g.actions()[id].target != i) continue;
            for (auto& c : sug.headers) {
                const std::string tail = "/" + c.header;
                for (const auto& inc : t.includes) {
                    if (!inc.path.ends_with(tail)) continue;
                    bool nested = false;  // inside another match (a header including itself by another name)
                    for (auto p = inc.parent; p >= 0 && static_cast<std::size_t>(p) < t.includes.size();
                         p = t.includes[static_cast<std::size_t>(p)].parent)
                        nested |= t.includes[static_cast<std::size_t>(p)].path.ends_with(tail);
                    if (nested) continue;
                    c.us += inc.us;
                    measured = true;
                }
            }
        }
        if (measured)
            std::ranges::stable_sort(sug.headers, [](const PchCandidate& a, const PchCandidate& b) { return a.us > b.us; });
        else
            std::ranges::stable_sort(sug.headers, [](const PchCandidate& a, const PchCandidate& b) { return a.users > b.users; });
        result.push_back(std::move(sug));
    }
    std::ranges::stable_sort(result, [](const PchSuggestion& a, const PchSuggestion& b) { return a.compileMs > b.compileMs; });
    return result;
}

std::string pchReport(const std::vector<PchSuggestion>& s, std::size_t top) {
    if (s.empty())
        return "No PCH candidates: no target has 3 or more C++ files that mostly include the same external <...> headers.\n";
    std::string o = "PCH candidates: external <...> headers that at least half of a target's C++ files include directly.\n"
                    "A precompiled header helps most for big, stable headers (the standard library, SDKs, packages).\n";
    for (std::size_t i = 0; i < std::min(top, s.size()); ++i) {
        const auto& t = s[i];
        o += std::format("\n{}: {} C++ file{}{}{}\n", t.target, t.sources, t.sources == 1 ? "" : "s",
                         t.compileMs ? std::format(", {} of compile time", formatDuration(t.compileMs)) : std::string(),
                         t.hasPch ? " (already has a pch)" : "");
        for (const auto& h : t.headers)
            o += std::format("  {:>3}/{:<3} <{}>{}\n", h.users, t.sources, h.header,
                             h.us ? std::format("  ({} parsing, -ftime-trace)", formatMicros(h.us)) : std::string());
        if (!t.hasPch) {
            o += "  suggested pch.h:\n    #pragma once\n";
            for (const auto& h : t.headers) o += std::format("    #include <{}>\n", h.header);
            o += std::format("  then set pch = \"<path to pch.h>\" in [target.{}]\n", t.target);
        }
    }
    return o;
}

namespace {

struct FlameNode {
    std::string name;
    std::string detail;  // leaves: the step's description; includes: the header's path
    std::uint64_t us = 0;
    std::string category;  // "header" for -ftime-trace includes, "codegen" for the backend
    std::size_t steps = 0;
    bool ran = false;  // a step under it ran in the last build
    std::map<std::string, std::size_t> kids;
};

// The flame graph path of a step: target, then the source path's folders and
// file for compiles, or one frame ("LINK app") for other steps.
std::vector<std::string> flamePath(const graph::Graph& g, const graph::Action& a) {
    std::vector<std::string> path;
    path.push_back(a.target < g.targets().size() ? g.targets()[a.target].name : std::string("(project)"));
    const auto sp = a.description.find(' ');
    const std::string kind = sp == std::string::npos ? a.description : a.description.substr(0, sp);
    const std::string rest = sp == std::string::npos ? std::string() : a.description.substr(sp + 1);
    if (a.kind == graph::ActionKind::Compile && !rest.empty()) {
        std::size_t start = 0;
        while (start < rest.size()) {
            const auto slash = rest.find('/', start);
            path.push_back(rest.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
            if (slash == std::string::npos) break;
            start = slash + 1;
        }
    } else {
        const auto slash = rest.find_last_of('/');
        path.push_back(rest.empty() ? kind : kind + " " + (slash == std::string::npos ? rest : rest.substr(slash + 1)));
    }
    return path;
}

}  // namespace

std::vector<FlameFrame> flameGraphTree(const graph::Graph& g, const std::vector<Step>& latest,
                                       const std::vector<Step>& lastRun,
                                       const std::map<std::uint32_t, CompileTrace>& traces) {
    std::set<std::uint32_t> ran;
    std::unordered_map<std::uint32_t, char> cacheOf;
    for (const auto& s : lastRun) {
        ran.insert(s.action.v);
        if (s.cache) cacheOf[s.action.v] = s.cache;
    }

    std::vector<FlameNode> nodes(1);
    nodes[0].name = "all steps";
    auto child = [&](std::size_t parent, const std::string& name) {
        // The index, not an iterator: MSVC's std::map may be copied when `nodes` grows.
        const auto [it, added] = nodes[parent].kids.emplace(name, nodes.size());
        const std::size_t index = it->second;
        if (added) nodes.emplace_back().name = name;
        return index;
    };
    for (const auto& s : latest) {
        const auto& a = g.action(s.action);
        const auto path = flamePath(g, a);
        const bool fresh = ran.contains(s.action.v);
        const std::uint64_t stepUs = s.durationMs() * 1000;
        std::size_t at = 0;
        nodes[0].us += stepUs;
        ++nodes[0].steps;
        nodes[0].ran |= fresh;
        for (const auto& name : path) {
            at = child(at, name);
            nodes[at].us += stepUs;
            ++nodes[at].steps;
            nodes[at].ran |= fresh;
        }
        // A step whose path ends at an existing folder frame keeps both; the
        // last step's description wins for the tooltip.
        nodes[at].detail = a.description;
        if (auto c = cacheOf.find(s.action.v); c != cacheOf.end())
            nodes[at].detail += std::format(" ({})", cacheStatusText(c->second));

        // -ftime-trace: the includes above the file, scaled to the step (the
        // trace and the step's wall time differ by process start-up).
        const auto t = traces.find(s.action.v);
        if (t == traces.end() || t->second.totalUs == 0 || stepUs == 0) continue;
        const CompileTrace& tr = t->second;
        const double f = std::min(1.0, static_cast<double>(stepUs) / static_cast<double>(tr.totalUs));
        auto scaled = [&](std::uint64_t us) { return static_cast<std::uint64_t>(static_cast<double>(us) * f); };
        std::vector<std::size_t> nodeOf(tr.includes.size());
        for (std::size_t i = 0; i < tr.includes.size(); ++i) {
            const auto& inc = tr.includes[i];
            const bool top = inc.parent < 0 || static_cast<std::size_t>(inc.parent) >= i;
            const std::size_t parent = top ? at : nodeOf[static_cast<std::size_t>(inc.parent)];
            const std::size_t k = child(parent, headerLabel(inc.path, g.meta().root));
            nodes[k].us += scaled(inc.us);
            nodes[k].category = "header";
            nodes[k].detail = inc.path;
            ++nodes[k].steps;
            nodes[k].ran |= fresh;
            nodeOf[i] = k;
        }
        if (tr.backendUs > 0) {
            const std::size_t k = child(at, "(codegen)");
            nodes[k].us += scaled(tr.backendUs);
            nodes[k].category = "codegen";
            nodes[k].detail = "optimization and code generation";
            ++nodes[k].steps;
            nodes[k].ran |= fresh;
        }
    }

    std::vector<FlameFrame> out;
    out.reserve(nodes.size());
    for (const auto& n : nodes) {
        FlameFrame f;
        f.name = n.name;
        f.detail = n.detail == n.name ? std::string() : n.detail;
        if (!lastRun.empty() && n.category.empty()) {
            const std::string_view note = n.ran ? "ran in the last build" : "up to date in the last build";
            f.detail = f.detail.empty() ? std::string(note) : std::format("{} | {}", f.detail, note);
        }
        f.category = n.category;
        f.us = n.us;
        f.steps = n.steps;
        for (const auto& [_, k] : n.kids) f.children.push_back(k);
        std::ranges::stable_sort(f.children, [&](std::size_t a, std::size_t b) { return nodes[a].us > nodes[b].us; });
        out.push_back(std::move(f));
    }
    return out;
}

std::string flameGraphFile(const graph::Graph& g, const std::vector<Step>& latest, const std::vector<Step>& lastRun,
                           const std::map<std::uint32_t, CompileTrace>& traces) {
    const auto frames = flameGraphTree(g, latest, lastRun, traces);
    fg_writer* w = fg_new(std::format("Build flame graph: {} ({})", g.meta().projectName, g.meta().config).c_str());
    fg_set_root_name(w, frames[0].name.c_str());
    if (!lastRun.empty()) {
        std::uint64_t begin = UINT64_MAX, end = 0;
        for (const auto& s : lastRun) {
            begin = std::min(begin, s.startMs);
            end = std::max(end, s.endMs);
        }
        if (end > begin) fg_set_wall_ns(w, (end - begin) * 1'000'000);
    }
    // Frame times are inclusive already: add to each frame only.
    std::vector<std::pair<std::size_t, std::uint32_t>> stack{{0, 0}};
    while (!stack.empty()) {
        const auto [i, id] = stack.back();
        stack.pop_back();
        const FlameFrame& f = frames[i];
        fg_add(w, id, f.us * 1000, f.steps, 0);
        if (!f.detail.empty()) fg_set_detail(w, id, f.detail.c_str());
        if (!f.category.empty()) fg_set_category(w, id, fg_category(w, f.category.c_str()));
        for (auto k : f.children) stack.emplace_back(k, fg_child(w, id, frames[k].name.c_str()));
    }
    unsigned char* buf = nullptr;
    std::size_t len = 0;
    std::string bytes;
    if (fg_write_buffer(w, &buf, &len) == 0) bytes.assign(reinterpret_cast<const char*>(buf), len);
    std::free(buf);
    fg_free(w);
    return bytes;
}

std::string formatDuration(std::uint64_t ms) {
    if (ms < 1000) return std::format("{} ms", ms);
    if (ms < 60'000) return std::format("{:.2f} s", static_cast<double>(ms) / 1000.0);
    return std::format("{}m{:02}s", ms / 60'000, (ms / 1000) % 60);
}

std::string report(const graph::Graph& g, const std::vector<Step>& last, const std::vector<Step>& latest,
                   const ReportOptions& o) {
    std::string out;
    auto targetOf = [&](const graph::Action& a) -> std::string {
        return a.target < g.targets().size() ? g.targets()[a.target].name : std::string("-");
    };
    auto line = [&](const Step& s) {
        const auto& a = g.action(s.action);
        out += std::format("  {:>9}  {}  [{}]\n", formatDuration(s.durationMs()), a.description, targetOf(a));
    };
    if (latest.empty()) return "No timings yet: run `cmakeplus build` first.\n";

    if (!last.empty()) {
        std::uint64_t begin = UINT64_MAX, end = 0, work = 0;
        for (const auto& s : last) {
            begin = std::min(begin, s.startMs);
            end = std::max(end, s.endMs);
            work += s.durationMs();
        }
        const std::uint64_t wall = end - begin;
        out += std::format("Last build: {} step{} in {} (work {}, parallelism {:.1f}x)\n", last.size(),
                           last.size() == 1 ? "" : "s", formatDuration(wall), formatDuration(work),
                           wall ? static_cast<double>(work) / static_cast<double>(wall) : 1.0);
        std::size_t restored = 0, stored = 0;
        std::uint64_t restoredMs = 0;
        for (const auto& s : last) {
            if (s.cache == 'H' || s.cache == 'R') ++restored, restoredMs += s.durationMs();
            if (s.cache == 'S' || s.cache == 'I' || s.cache == 'U') ++stored;
        }
        if (restored || stored)
            out += std::format("  cache: {} step{} restored ({}), {} stored\n", restored, restored == 1 ? "" : "s",
                               formatDuration(restoredMs), stored);
        const auto cp = criticalPath(g, last);
        if (!cp.chain.empty()) out += std::format("  its critical path: {} over {} step{}\n", formatDuration(cp.totalMs),
                                                 cp.chain.size(), cp.chain.size() == 1 ? "" : "s");
        out += "\n";
    }

    auto topOf = [&](auto pred, std::string_view title) {
        std::vector<Step> v;
        for (const auto& s : latest)
            if (pred(g.action(s.action).kind)) v.push_back(s);
        if (v.empty()) return;
        std::ranges::stable_sort(v, [](const Step& a, const Step& b) { return a.durationMs() > b.durationMs(); });
        out += std::format("{} (latest timing of each):\n", title);
        for (std::size_t i = 0; i < std::min(o.top, v.size()); ++i) line(v[i]);
        out += "\n";
    };
    topOf([](graph::ActionKind k) { return k == graph::ActionKind::Compile; }, "Slowest compiles");
    topOf([](graph::ActionKind k) { return k == graph::ActionKind::Link || k == graph::ActionKind::Archive; },
          "Slowest links and archives");
    topOf([](graph::ActionKind k) { return k == graph::ActionKind::Generate; }, "Slowest generators");

    // Time per target.
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> perTarget;  // compile, other
    std::uint64_t total = 0;
    for (const auto& s : latest) {
        const auto& a = g.action(s.action);
        auto& t = perTarget[targetOf(a)];
        (a.kind == graph::ActionKind::Compile ? t.first : t.second) += s.durationMs();
        total += s.durationMs();
    }
    std::vector<std::pair<std::string, std::pair<std::uint64_t, std::uint64_t>>> rows(perTarget.begin(), perTarget.end());
    std::ranges::stable_sort(rows, [](const auto& a, const auto& b) {
        return a.second.first + a.second.second > b.second.first + b.second.second;
    });
    out += "Time per target (compile + link/archive/other):\n";
    for (std::size_t i = 0; i < std::min(o.top, rows.size()); ++i)
        out += std::format("  {:>9}  {}  ({} compile, {} other)\n", formatDuration(rows[i].second.first + rows[i].second.second),
                           rows[i].first, formatDuration(rows[i].second.first), formatDuration(rows[i].second.second));
    out += "\n";

    const auto cp = criticalPath(g, latest);
    std::size_t known = latest.size(), withWork = 0;
    for (const auto& a : g.actions()) withWork += a.argv.empty() ? 0 : 1;
    out += std::format("Critical path of a full build (estimated from {} of {} actions' latest timings): {} of {} total work\n",
                       known, withWork, formatDuration(cp.totalMs), formatDuration(total));
    out += std::format("  best possible parallel speedup: {:.1f}x\n",
                       cp.totalMs ? static_cast<double>(total) / static_cast<double>(cp.totalMs) : 1.0);
    for (auto id : cp.chain) {
        Step s{};
        for (const auto& x : latest)
            if (x.action == id) s = x;
        line(s);
    }
    return out;
}

// ---- Clang -ftime-trace

std::optional<CompileTrace> parseTimeTrace(std::string_view text) {
    auto doc = pkg::json::parse(text);
    if (!doc || !doc->isObject()) return std::nullopt;
    const auto* events = doc->get("traceEvents");
    if (!events || !events->isArray()) return std::nullopt;
    auto num = [](const pkg::json::Value& e, std::string_view key) -> std::uint64_t {
        const auto* v = e.get(key);
        if (!v || v->kind != pkg::json::Value::Kind::Number || !(v->number >= 0) || v->number > 1e15) return 0;
        return static_cast<std::uint64_t>(v->number);
    };
    struct Span {
        std::uint64_t ts, dur;
        std::string path;
    };
    CompileTrace t;
    std::vector<Span> sources, insts, functions;
    // Clang 20+ writes "Source" as async begin/end pairs ("b"/"e", the detail
    // on the begin) instead of complete events.
    struct Mark {
        std::uint64_t ts;
        bool end;
        std::string id, path;
    };
    std::vector<Mark> marks;
    bool any = false;
    for (const auto& e : events->items()) {
        if (!e.isObject()) continue;
        if (const auto ph = e.str("ph"); (ph == "b" || ph == "e") && e.str("name") == "Source") {
            const auto* id = e.get("id");
            std::string key = !id ? std::string()
                              : id->kind == pkg::json::Value::Kind::Number ? std::format("{}", id->number)
                                                                           : std::string(id->string);
            const auto* args = e.get("args");
            const std::string_view detail = args ? args->str("detail") : std::string_view();
            marks.push_back({num(e, "ts"), ph == "e", std::move(key), detail.empty() ? std::string() : fp::normalizePath(detail)});
            continue;
        }
        if (e.str("ph") != "X") continue;
        const auto name = e.str("name");
        if (name.starts_with("Total ")) continue;  // per-name sums on their own rows
        const auto dur = num(e, "dur");
        if (name == "ExecuteCompiler") {
            t.totalUs = std::max(t.totalUs, dur);
            any = true;
        } else if (name == "Frontend") {
            t.frontendUs += dur;
        } else if (name == "Backend") {
            t.backendUs += dur;
        } else if (name == "InstantiateClass" || name == "InstantiateFunction") {
            const auto* args = e.get("args");
            const std::string_view detail = args ? args->str("detail") : std::string_view();
            if (detail.empty()) continue;
            insts.push_back({num(e, "ts"), dur, std::string(detail)});
            if (name == "InstantiateFunction") functions.push_back(insts.back());
        } else if (name == "Source") {
            const auto* args = e.get("args");
            const std::string_view detail = args ? args->str("detail") : std::string_view();
            if (!detail.empty()) sources.push_back({num(e, "ts"), dur, fp::normalizePath(detail)});
        }
    }
    if (!any) return std::nullopt;
    // Pair async begins and ends per id in time order (an end first on a tie).
    std::ranges::stable_sort(marks, [](const Mark& a, const Mark& b) { return a.ts != b.ts ? a.ts < b.ts : a.end > b.end; });
    std::map<std::string, std::vector<const Mark*>> begun;
    for (const auto& m : marks) {
        auto& stack = begun[m.id];
        if (!m.end) {
            stack.push_back(&m);
        } else if (!stack.empty()) {
            const Mark* b = stack.back();
            stack.pop_back();
            if (!b->path.empty()) sources.push_back({b->ts, m.ts - std::min(m.ts, b->ts), b->path});
        }
    }
    // Nest by time: an include is inside the one that was open when it started.
    // Sorts the spans and calls add(span, parent index or -1) for each.
    auto nest = [](std::vector<Span>& spans, auto add) {
        std::ranges::stable_sort(spans, [](const Span& a, const Span& b) { return a.ts != b.ts ? a.ts < b.ts : a.dur > b.dur; });
        std::vector<std::size_t> open;
        for (std::size_t i = 0; i < spans.size(); ++i) {
            while (!open.empty()) {
                const auto& o = spans[open.back()];
                if (spans[i].ts >= o.ts + o.dur || spans[i].ts + spans[i].dur > o.ts + o.dur) open.pop_back();
                else break;
            }
            add(spans[i], open.empty() ? -1 : static_cast<std::int32_t>(open.back()));
            open.push_back(i);
        }
    };
    t.includes.reserve(sources.size());
    nest(sources, [&](Span& s, std::int32_t parent) { t.includes.push_back({std::move(s.path), s.dur, parent}); });
    nest(functions, [&](Span& s, std::int32_t parent) { t.functions.push_back({std::move(s.path), s.dur, parent}); });
    // Instantiations nest too (one triggers others); only the outermost
    // ones count, so nothing is counted twice.
    std::ranges::stable_sort(insts, [](const Span& a, const Span& b) { return a.ts != b.ts ? a.ts < b.ts : a.dur > b.dur; });
    std::uint64_t openUntil = 0;
    for (auto& s : insts) {
        if (s.ts < openUntil) continue;
        openUntil = s.ts + s.dur;
        t.instantiations.push_back({std::move(s.path), s.dur});
    }
    return t;
}

std::string timeTracePath(const graph::Graph& g, const graph::Action& a) {
    if (a.kind != graph::ActionKind::Compile || a.outputs.empty()) return {};
    auto traced = [](std::string_view s) {
        return s.find("-ftime-trace") != std::string_view::npos;
    };
    if (!std::ranges::any_of(a.argv, traced) && !traced(a.rspContent)) return {};
    std::string out = g.artifact(a.outputs.front()).path;
    const auto slash = out.find_last_of('/');
    const auto dot = out.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) out.resize(dot);
    return out + ".json";
}

std::string headerLabel(std::string_view path, std::string_view root) {
    if (!root.empty()) {
        std::string rel = fp::relativeTo(path, root, false);
        if (rel != path) return rel;
    }
    if (const auto i = path.rfind("/include/"); i != std::string_view::npos && i + 9 < path.size())
        return std::string(path.substr(i + 9));
    return std::string(path);
}

std::vector<HeaderCost> headerCosts(const std::map<std::uint32_t, CompileTrace>& traces) {
    std::unordered_map<std::string, HeaderCost> by;
    std::unordered_map<std::string, std::map<std::string, std::uint64_t>> viaUs;  // header -> includer -> time
    for (const auto& [_, t] : traces) {
        std::set<std::string_view> seen;  // a header counts once per compile
        for (const auto& inc : t.includes) {
            auto& c = by[inc.path];
            c.us += inc.us;
            if (seen.insert(inc.path).second) ++c.compiles;
            viaUs[inc.path][inc.parent < 0 ? std::string() : t.includes[static_cast<std::size_t>(inc.parent)].path] += inc.us;
        }
    }
    for (auto& [path, parents] : viaUs) {
        auto& c = by[path];
        for (const auto& [parent, us] : parents)
            if (us > c.viaUs || (us == c.viaUs && parent < c.via)) {
                c.via = parent;
                c.viaUs = us;
            }
    }
    std::vector<HeaderCost> out;
    out.reserve(by.size());
    for (auto& [path, c] : by) {
        c.path = path;
        out.push_back(std::move(c));
    }
    std::ranges::sort(out, [](const HeaderCost& a, const HeaderCost& b) { return a.us != b.us ? a.us > b.us : a.path < b.path; });
    return out;
}

std::string headerReport(const std::vector<HeaderCost>& costs, std::size_t traced, std::uint64_t totalUs,
                         std::string_view root, std::size_t top) {
    std::string out = std::format("\nMost expensive headers ({} traced compile{}, {} compiling; Clang -ftime-trace):\n",
                                  traced, traced == 1 ? "" : "s", formatMicros(totalUs));
    if (costs.empty()) return out + "  (no include took longer than the trace granularity)\n";
    out += std::format("  {:>9}  {:>8}  {:>9}  {}\n", "total", "compiles", "average", "header");
    for (std::size_t i = 0; i < costs.size() && i < top; ++i) {
        const auto& c = costs[i];
        out += std::format("  {:>9}  {:>8}  {:>9}  {}", formatMicros(c.us), c.compiles,
                           formatMicros(c.compiles ? c.us / c.compiles : 0), headerLabel(c.path, root));
        // The one include to cut: most of the time comes through another header.
        if (!c.via.empty() && c.us && c.viaUs * 2 > c.us)
            out += std::format("  ({}% via {})", c.viaUs * 100 / c.us, headerLabel(c.via, root));
        out += '\n';
    }
    out += "  (total includes the headers each one includes; a header is parsed once per compile)\n";
    return out;
}

std::vector<TemplateCost> templateCosts(const std::map<std::uint32_t, CompileTrace>& traces, bool families) {
    std::unordered_map<std::string, TemplateCost> by;
    for (const auto& [_, t] : traces) {
        std::set<std::string> seen;
        for (const auto& i : t.instantiations) {
            std::string key = families ? i.name.substr(0, i.name.find('<')) : i.name;
            auto& c = by[key];
            c.us += i.us;
            if (seen.insert(key).second) ++c.compiles;
        }
    }
    std::vector<TemplateCost> out;
    out.reserve(by.size());
    for (auto& [name, c] : by) {
        c.name = name;
        out.push_back(std::move(c));
    }
    std::ranges::sort(out, [](const TemplateCost& a, const TemplateCost& b) { return a.us != b.us ? a.us > b.us : a.name < b.name; });
    return out;
}

std::string templateReport(const std::vector<TemplateCost>& families, const std::vector<TemplateCost>& each,
                           std::uint64_t totalUs, std::size_t top) {
    if (families.empty()) return {};
    std::uint64_t sum = 0;
    for (const auto& f : families) sum += f.us;
    std::string out = std::format("\nMost expensive templates ({} instantiating, {}% of compiling):\n", formatMicros(sum),
                                  totalUs ? sum * 100 / totalUs : 0);
    auto rows = [&](const std::vector<TemplateCost>& list) {
        out += std::format("  {:>9}  {:>8}  {}\n", "total", "compiles", "template");
        for (std::size_t i = 0; i < list.size() && i < top; ++i) {
            std::string name = list[i].name;
            if (name.size() > 100) name = name.substr(0, 97) + "...";
            out += std::format("  {:>9}  {:>8}  {}\n", formatMicros(list[i].us), list[i].compiles, name);
        }
    };
    rows(families);
    out += "  By instantiation:\n";
    rows(each);
    out += "  (an instantiation repeated in many compiles can be instantiated once instead:\n"
           "   `cmakeplus templates` lists the ones that can, per target)\n";
    return out;
}

}  // namespace cmakeplus::profile
