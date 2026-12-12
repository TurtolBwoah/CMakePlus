#include <cmakeplus/profile/profile.hpp>

#include <cmakeplus/fp/path.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <unordered_map>

namespace cmakeplus::profile {

namespace {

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
    std::unordered_map<std::string, graph::ActionId> producer;
    for (const auto& a : g.artifacts())
        if (a.producer.valid()) producer.emplace(lowerIfWindows(fp::relativeTo(a.path, g.meta().root, kWindows)), a.producer);
    std::map<std::uint32_t, Step> byAction;
    for (const auto& e : entries) {
        auto it = producer.find(lowerIfWindows(fp::normalizePath(e.output)));
        if (it == producer.end()) continue;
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
                         "\"args\": {{\"target\": \"{}\", \"output\": \"{}\"}}}}",
                         jsonEscape(a.description), graph::toString(a.kind), s.startMs * 1000, s.durationMs() * 1000, s.lane,
                         jsonEscape(target),
                         a.outputs.empty() ? std::string() : jsonEscape(fp::relativeTo(g.artifact(a.outputs.front()).path, g.meta().root, kWindows)));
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
                                      std::size_t minSources) {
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
        for (const auto& h : t.headers) o += std::format("  {:>3}/{:<3} <{}>\n", h.users, t.sources, h.header);
        if (!t.hasPch) {
            o += "  suggested pch.h:\n    #pragma once\n";
            for (const auto& h : t.headers) o += std::format("    #include <{}>\n", h.header);
            o += std::format("  then set pch = \"<path to pch.h>\" in [target.{}]\n", t.target);
        }
    }
    return o;
}

namespace {

std::string xmlEscape(std::string_view s) {
    std::string o;
    o.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            default:
                // XML 1.0 forbids most control characters, even escaped.
                if (static_cast<unsigned char>(c) < 0x20 && c != '\t' && c != '\n') o += '?';
                else o += c;
        }
    }
    return o;
}

// Sequential blue ramp (light to dark) for a light surface, and the same
// ramp reversed for a dark surface, so short steps recede toward the
// surface in both.
constexpr std::array<std::string_view, 7> kRampLight = {"#cce3fd", "#9dc8f7", "#6aabf1", "#338ced",
                                                        "#2370cd", "#1757ac", "#0e3d7e"};
constexpr std::array<std::string_view, 7> kRampDark = {"#0f4a96", "#1757ac", "#2370cd", "#338ced",
                                                       "#6aabf1", "#9dc8f7", "#cce3fd"};

}  // namespace

std::string heatmapSvg(const graph::Graph& g, const std::vector<Step>& latest, const std::vector<Step>& lastRun,
                       std::size_t top) {
    constexpr int kWidth = 1100, kLabel = 220, kCell = 18, kGap = 2, kPad = 20;
    constexpr int kCols = (kWidth - kLabel - kPad) / (kCell + kGap);
    constexpr std::size_t kBins = kRampLight.size();

    std::set<std::uint32_t> ran;
    for (const auto& s : lastRun) ran.insert(s.action.v);
    struct Group {
        std::string name;
        std::uint64_t totalMs = 0;
        std::vector<const Step*> steps;
    };
    std::map<std::string, Group> byName;
    std::uint64_t maxMs = 1, minMs = UINT64_MAX, totalMs = 0;
    for (const auto& s : latest) {
        const auto& a = g.action(s.action);
        const std::string name = a.target < g.targets().size() ? g.targets()[a.target].name : std::string("(project)");
        auto& grp = byName[name];
        grp.name = name;
        grp.totalMs += s.durationMs();
        grp.steps.push_back(&s);
        maxMs = std::max(maxMs, s.durationMs());
        minMs = std::min(minMs, std::max<std::uint64_t>(1, s.durationMs()));
        totalMs += s.durationMs();
    }
    std::vector<Group*> groups;
    for (auto& [_, grp] : byName) {
        std::ranges::stable_sort(grp.steps, [](const Step* a, const Step* b) { return a->durationMs() > b->durationMs(); });
        groups.push_back(&grp);
    }
    std::ranges::stable_sort(groups, [](const Group* a, const Group* b) { return a->totalMs > b->totalMs; });

    // Log scale from the shortest to the longest step, in kBins equal steps.
    minMs = std::min(minMs, maxMs);
    const double logMin = std::log(static_cast<double>(minMs));
    const double span = std::log(static_cast<double>(maxMs)) - logMin;
    auto binOf = [&](std::uint64_t ms) -> std::size_t {
        if (span <= 0) return kBins - 1;
        const double f = (std::log(static_cast<double>(std::max<std::uint64_t>(1, ms))) - logMin) / span;
        return std::min(kBins - 1, static_cast<std::size_t>(std::max(0.0, f) * static_cast<double>(kBins)));
    };
    auto binLow = [&](std::size_t i) {
        return static_cast<std::uint64_t>(std::exp(logMin + span * static_cast<double>(i) / static_cast<double>(kBins)));
    };
    // Outlines only say something when part of the build ran.
    const bool outline = !ran.empty() && ran.size() < latest.size();

    std::vector<const Step*> slowest;
    for (const auto& s : latest) slowest.push_back(&s);
    std::ranges::stable_sort(slowest, [](const Step* a, const Step* b) { return a->durationMs() > b->durationMs(); });
    if (slowest.size() > top) slowest.resize(top);

    std::string body;
    int y = 96;
    for (const Group* grp : groups) {
        const int rows = std::max<int>(1, static_cast<int>((grp->steps.size() + kCols - 1) / kCols));
        body += std::format("<text class=\"ink\" x=\"{}\" y=\"{}\" font-weight=\"600\">{}</text>\n", kPad, y + 13,
                            xmlEscape(grp->name));
        body += std::format("<text class=\"ink2\" x=\"{}\" y=\"{}\" text-anchor=\"end\">{}<title>{} step{}</title></text>\n",
                            kLabel - 12, y + 13, formatDuration(grp->totalMs), grp->steps.size(),
                            grp->steps.size() == 1 ? "" : "s");
        for (std::size_t i = 0; i < grp->steps.size(); ++i) {
            const Step& s = *grp->steps[i];
            const int cx = kLabel + static_cast<int>(i % kCols) * (kCell + kGap);
            const int cy = y + static_cast<int>(i / kCols) * (kCell + kGap);
            const bool fresh = outline && ran.contains(s.action.v);
            body += std::format("<rect class=\"b{}{}\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" rx=\"3\">"
                                "<title>{}: {}{}</title></rect>\n",
                                binOf(s.durationMs()), fresh ? " ran" : "", cx, cy, kCell, kCell,
                                xmlEscape(g.action(s.action).description), formatDuration(s.durationMs()),
                                fresh ? " (ran in the last build)" : "");
        }
        y += rows * (kCell + kGap) + 4;
    }

    // Legend: the bins with their lower bounds, and the outline meaning.
    std::string legend;
    const int ly = 52;
    legend += std::format("<text class=\"ink2\" x=\"{}\" y=\"{}\">step time</text>\n", kPad, ly + 13);
    for (std::size_t i = 0; i < kBins; ++i) {
        const int lx = kLabel + static_cast<int>(i) * 80;
        legend += std::format("<rect class=\"b{}\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" rx=\"3\"/>\n", i, lx, ly,
                              kCell, kCell);
        legend += std::format("<text class=\"ink2\" x=\"{}\" y=\"{}\">{}{}</text>\n", lx + kCell + 4, ly + 13,
                              i == 0 ? "" : "\xE2\x89\xA5", formatDuration(binLow(i)));
    }
    const int ox = kLabel + static_cast<int>(kBins) * 80 + 8;
    if (outline) legend += std::format("<rect class=\"b0 ran\" x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" rx=\"3\"/>\n", ox, ly, kCell,
                          kCell);
    if (outline)
        legend += std::format("<text class=\"ink2\" x=\"{}\" y=\"{}\">ran in the last build</text>\n", ox + kCell + 4,
                              ly + 13);

    std::string list;
    y += 10;
    list += std::format("<text class=\"ink\" x=\"{}\" y=\"{}\" font-weight=\"600\">Slowest steps</text>\n", kPad, y + 13);
    y += 22;
    for (const Step* s : slowest) {
        const auto& a = g.action(s->action);
        const std::string target = a.target < g.targets().size() ? g.targets()[a.target].name : std::string("(project)");
        list += std::format("<text class=\"ink\" x=\"{}\" y=\"{}\" text-anchor=\"end\">{}</text>"
                            "<text class=\"ink\" x=\"{}\" y=\"{}\">{} <tspan class=\"ink2\">[{}]</tspan></text>\n",
                            kPad + 70, y + 13, formatDuration(s->durationMs()), kPad + 82, y + 13,
                            xmlEscape(a.description), xmlEscape(target));
        y += 18;
    }
    const int height = y + kPad;

    std::string style = "  svg { font: 12px system-ui, -apple-system, 'Segoe UI', sans-serif; }\n"
                        "  .bg { fill: #ffffff; } .ink { fill: #191919; } .ink2 { fill: #666666; }\n"
                        "  .ran { stroke: #191919; stroke-width: 2; }\n";
    for (std::size_t i = 0; i < kBins; ++i) style += std::format("  .b{} {{ fill: {}; }}\n", i, kRampLight[i]);
    style += "  @media (prefers-color-scheme: dark) {\n"
             "    .bg { fill: #191919; } .ink { fill: #efefef; } .ink2 { fill: #9c9c9c; }\n"
             "    .ran { stroke: #efefef; }\n";
    for (std::size_t i = 0; i < kBins; ++i) style += std::format("    .b{} {{ fill: {}; }}\n", i, kRampDark[i]);
    style += "  }\n";

    std::string out = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"{0}\" height=\"{1}\" viewBox=\"0 0 {0} {1}\">\n"
        "<style>\n{2}</style>\n<rect class=\"bg\" width=\"100%\" height=\"100%\"/>\n"
        "<text class=\"ink\" x=\"{3}\" y=\"28\" font-size=\"16\" font-weight=\"600\">Build heatmap: {4} ({5})</text>\n"
        "<text class=\"ink2\" x=\"{3}\" y=\"44\">{6} step{7}, {8} of step time in total; latest time of each step, "
        "{9} ran in the last build. Hover a cell for its step.</text>\n",
        kWidth, height, style, kPad, xmlEscape(g.meta().projectName), xmlEscape(g.meta().config), latest.size(),
        latest.size() == 1 ? "" : "s", formatDuration(totalMs), ran.size());
    out += legend;
    out += body;
    out += list;
    out += "</svg>\n";
    return out;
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

}  // namespace cmakeplus::profile
