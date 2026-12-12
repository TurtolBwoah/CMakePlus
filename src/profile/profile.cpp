#include <cmakeplus/profile/profile.hpp>

#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/pkg/json.hpp>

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
        case 'S': return "stored in the cache";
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

struct FlameNode {
    std::string name;
    std::string detail;  // leaves: the step's description; includes: the header's path
    std::uint64_t us = 0;
    bool include = false;  // a header from -ftime-trace (or "(codegen)")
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

// Brendan Gregg's "hot" palette, keyed by the frame name so colors are stable
// between builds.
// Headers use a yellow variant so they stand apart from steps and folders.
std::string flameColor(std::string_view name, bool include = false) {
    std::uint32_t h = 2166136261u;
    for (char c : name) h = (h ^ static_cast<unsigned char>(c)) * 16777619u;
    if (include)
        return std::format("rgb({},{},{})", 195 + (h & 0xFF) * 40 / 255, 195 + ((h >> 8) & 0xFF) * 40 / 255,
                           50 + ((h >> 16) & 0xFF) * 60 / 255);
    const unsigned r = 205 + (h & 0xFF) * 50 / 255;
    const unsigned gr = ((h >> 8) & 0xFF) * 230 / 255;
    const unsigned b = ((h >> 16) & 0xFF) * 55 / 255;
    return std::format("rgb({},{},{})", r, gr, b);
}

constexpr std::string_view kFlameScript = R"JS(
(function () {
  var svg = document.documentElement, W = +svg.getAttribute('data-width'), PAD = 10;
  var frames = Array.prototype.slice.call(document.querySelectorAll('g.f'));
  var details = document.getElementById('details'), reset = document.getElementById('reset');
  var total = +svg.getAttribute('data-total');
  function fit(g, w) {
    var t = g.querySelector('text'), name = g.getAttribute('data-n'), n = Math.floor((w - 6) / 7);
    t.textContent = n < 3 ? '' : (name.length <= n ? name : name.substring(0, n - 2) + '..');
  }
  function show(x0, x1, depth) {
    var scale = (W - 2 * PAD) / (x1 - x0);
    frames.forEach(function (g) {
      var x = +g.getAttribute('data-x'), w = +g.getAttribute('data-w'), d = +g.getAttribute('data-d');
      var r = g.querySelector('rect');
      var visible = d < depth ? (x <= x0 && x + w >= x1) : (x >= x0 && x + w <= x1);
      if (!visible) { g.style.display = 'none'; return; }
      g.style.display = '';
      var px = d < depth ? PAD : PAD + (x - x0) * scale, pw = d < depth ? W - 2 * PAD : w * scale;
      r.setAttribute('x', px); r.setAttribute('width', Math.max(0, pw - 1));
      g.querySelector('text').setAttribute('x', px + 3);
      g.style.opacity = d < depth ? 0.6 : 1;
      fit(g, pw);
    });
  }
  frames.forEach(function (g) {
    g.addEventListener('mouseover', function () { details.textContent = g.getAttribute('data-info'); });
    g.addEventListener('mouseout', function () { details.textContent = ' '; });
    g.addEventListener('click', function () {
      var x = +g.getAttribute('data-x'), w = +g.getAttribute('data-w');
      show(x, x + w, +g.getAttribute('data-d'));
      reset.style.display = '';
    });
  });
  reset.addEventListener('click', function () { show(0, total, 0); reset.style.display = 'none'; });
  show(0, total, 0);
})();
)JS";

}  // namespace

std::string flameGraphSvg(const graph::Graph& g, const std::vector<Step>& latest, const std::vector<Step>& lastRun,
                          const std::map<std::uint32_t, CompileTrace>& traces) {
    constexpr int kWidth = 1200, kPad = 10, kFrame = 17, kTop = 50, kBottom = 34;
    std::set<std::uint32_t> ran;
    std::unordered_map<std::uint32_t, char> cacheOf;
    for (const auto& s : lastRun) {
        ran.insert(s.action.v);
        if (s.cache) cacheOf[s.action.v] = s.cache;
    }

    std::vector<FlameNode> nodes(1);
    nodes[0].name = "all";
    std::size_t maxDepth = 0;
    auto child = [&](std::size_t parent, const std::string& name) {
        auto it = nodes[parent].kids.find(name);
        if (it == nodes[parent].kids.end()) {
            it = nodes[parent].kids.emplace(name, nodes.size()).first;
            nodes.emplace_back().name = name;
        }
        return it->second;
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
        maxDepth = std::max(maxDepth, path.size());

        // -ftime-trace: the includes above the file, scaled to the step (the
        // trace and the step's wall time differ by process start-up).
        const auto t = traces.find(s.action.v);
        if (t == traces.end() || t->second.totalUs == 0 || stepUs == 0) continue;
        const CompileTrace& tr = t->second;
        const double f = std::min(1.0, static_cast<double>(stepUs) / static_cast<double>(tr.totalUs));
        auto scaled = [&](std::uint64_t us) { return static_cast<std::uint64_t>(static_cast<double>(us) * f); };
        std::vector<std::size_t> nodeOf(tr.includes.size());
        std::vector<std::size_t> depthOf(tr.includes.size());
        for (std::size_t i = 0; i < tr.includes.size(); ++i) {
            const auto& inc = tr.includes[i];
            const bool top = inc.parent < 0 || static_cast<std::size_t>(inc.parent) >= i;
            const std::size_t parent = top ? at : nodeOf[static_cast<std::size_t>(inc.parent)];
            const std::size_t k = child(parent, headerLabel(inc.path, g.meta().root));
            nodes[k].us += scaled(inc.us);
            nodes[k].include = true;
            nodes[k].detail = inc.path;
            ++nodes[k].steps;
            nodes[k].ran |= fresh;
            nodeOf[i] = k;
            depthOf[i] = (top ? path.size() : depthOf[static_cast<std::size_t>(inc.parent)]) + 1;
            maxDepth = std::max(maxDepth, depthOf[i]);
        }
        if (tr.backendUs > 0) {
            const std::size_t k = child(at, "(codegen)");
            nodes[k].us += scaled(tr.backendUs);
            nodes[k].include = true;
            nodes[k].detail = "optimization and code generation";
            ++nodes[k].steps;
            nodes[k].ran |= fresh;
            maxDepth = std::max(maxDepth, path.size() + 1);
        }
    }
    const std::uint64_t total = std::max<std::uint64_t>(1, nodes[0].us);
    const int height = kTop + static_cast<int>(maxDepth + 1) * kFrame + kBottom;
    const double scale = static_cast<double>(kWidth - 2 * kPad) / static_cast<double>(total);

    std::string frames;
    // Depth-first; children widest first.
    struct Item {
        std::size_t node;
        std::uint64_t x;
        std::size_t depth;
    };
    std::vector<Item> stack{{0, 0, 0}};
    while (!stack.empty()) {
        const Item it = stack.back();
        stack.pop_back();
        const FlameNode& n = nodes[it.node];
        const double px = kPad + static_cast<double>(it.x) * scale;
        const double pw = static_cast<double>(n.us) * scale;
        const int y = height - kBottom - static_cast<int>(it.depth + 1) * kFrame;
        const double pct = 100.0 * static_cast<double>(n.us) / static_cast<double>(total);
        std::string info = std::format("{}: {}, {:.1f}%", it.node == 0 ? "all steps" : n.name, formatMicros(n.us), pct);
        if (n.include) {
            if (n.steps > 1) info += std::format(" (in {} compiles)", n.steps);
            if (n.detail != n.name) info += std::format(" | {}", n.detail);
        } else {
            if (n.steps > 1 || n.detail.empty()) info += std::format(" ({} step{})", n.steps, n.steps == 1 ? "" : "s");
            if (!n.detail.empty() && n.kids.empty()) info += std::format(" | {}", n.detail);
        }
        if (!lastRun.empty()) info += n.ran ? " | ran in the last build" : " | up to date in the last build";
        const std::string label = it.node == 0 ? std::string("all steps") : n.name;
        const std::size_t fitChars = pw > 6 ? static_cast<std::size_t>((pw - 6) / 7) : 0;
        std::string shown;
        if (fitChars >= 3) shown = label.size() <= fitChars ? label : label.substr(0, fitChars - 2) + "..";
        frames += std::format(
            "<g class=\"f\" data-n=\"{0}\" data-x=\"{1}\" data-w=\"{2}\" data-d=\"{3}\" data-info=\"{4}\">"
            "<title>{4}</title><rect x=\"{5:.2f}\" y=\"{6}\" width=\"{7:.2f}\" height=\"{8}\" rx=\"2\" fill=\"{9}\"/>"
            "<text x=\"{10:.2f}\" y=\"{11}\">{12}</text></g>\n",
            xmlEscape(label), it.x, n.us, it.depth, xmlEscape(info), px, y, std::max(0.0, pw - 1), kFrame - 1,
            it.node == 0 ? std::string("rgb(240,72,60)") : flameColor(n.name, n.include), px + 3, y + kFrame - 5, xmlEscape(shown));
        std::vector<std::size_t> kids;
        for (const auto& [_, k] : n.kids) kids.push_back(k);
        std::ranges::stable_sort(kids, [&](std::size_t a, std::size_t b) { return nodes[a].us > nodes[b].us; });
        // Children start at the parent's left edge, widest first; pushed in
        // reverse so the widest is drawn first.
        std::vector<Item> next;
        std::uint64_t x = it.x;
        for (auto k : kids) {
            next.push_back({k, x, it.depth + 1});
            x += nodes[k].us;
        }
        for (auto r = next.rbegin(); r != next.rend(); ++r) stack.push_back(*r);
    }

    std::string out = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"{0}\" height=\"{1}\" viewBox=\"0 0 {0} {1}\" "
        "data-width=\"{0}\" data-total=\"{2}\">\n"
        "<defs><linearGradient id=\"bg\" x1=\"0\" y1=\"0\" x2=\"0\" y2=\"1\">"
        "<stop offset=\"5%\" stop-color=\"#eeeeee\"/><stop offset=\"95%\" stop-color=\"#eeeeb0\"/></linearGradient></defs>\n"
        "<style>\n"
        "  text {{ font: 12px Verdana, 'DejaVu Sans', sans-serif; fill: #000; }}\n"
        "  g.f {{ cursor: pointer; }} g.f:hover rect {{ stroke: #000; stroke-width: 0.5; }}\n"
        "  g.f text {{ pointer-events: none; }}\n"
        "  #reset {{ cursor: pointer; }}\n"
        "</style>\n"
        "<rect width=\"100%\" height=\"100%\" fill=\"url(#bg)\"/>\n"
        "<text x=\"{3}\" y=\"24\" text-anchor=\"middle\" font-size=\"17\" style=\"font-size:17px\">Build flame graph: {4} ({5})</text>\n"
        "<text x=\"{3}\" y=\"40\" text-anchor=\"middle\" fill=\"#555\" style=\"fill:#555\">width = time of each step (latest run), "
        "{6} steps, {7} in total. Click a frame to zoom.</text>\n"
        "<text id=\"reset\" x=\"{8}\" y=\"24\" style=\"display:none\">Reset zoom</text>\n"
        "<text id=\"details\" x=\"{8}\" y=\"{9}\"> </text>\n",
        kWidth, height, total, kWidth / 2, xmlEscape(g.meta().projectName), xmlEscape(g.meta().config), latest.size(),
        formatMicros(nodes[0].us), kPad, height - 12);
    out += frames;
    out += "<script type=\"text/ecmascript\"><![CDATA[";
    out += kFlameScript;
    out += "]]></script>\n</svg>\n";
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
        std::size_t restored = 0, stored = 0;
        std::uint64_t restoredMs = 0;
        for (const auto& s : last) {
            if (s.cache == 'H' || s.cache == 'R') ++restored, restoredMs += s.durationMs();
            if (s.cache == 'S' || s.cache == 'U') ++stored;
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
    std::vector<Span> sources;
    bool any = false;
    for (const auto& e : events->items()) {
        if (!e.isObject() || e.str("ph") != "X") continue;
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
        } else if (name == "Source") {
            const auto* args = e.get("args");
            const std::string_view detail = args ? args->str("detail") : std::string_view();
            if (!detail.empty()) sources.push_back({num(e, "ts"), dur, fp::normalizePath(detail)});
        }
    }
    if (!any) return std::nullopt;
    // Nest by time: an include is inside the one that was open when it started.
    std::ranges::stable_sort(sources, [](const Span& a, const Span& b) { return a.ts != b.ts ? a.ts < b.ts : a.dur > b.dur; });
    std::vector<std::size_t> open;
    t.includes.reserve(sources.size());
    for (auto& s : sources) {
        while (!open.empty()) {
            const auto& o = sources[open.back()];
            if (s.ts >= o.ts + o.dur || s.ts + s.dur > o.ts + o.dur) open.pop_back();
            else break;
        }
        CompileTrace::Include inc;
        inc.path = std::move(s.path);
        inc.us = s.dur;
        inc.parent = open.empty() ? -1 : static_cast<std::int32_t>(open.back());
        open.push_back(t.includes.size());
        t.includes.push_back(std::move(inc));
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
    for (const auto& [_, t] : traces) {
        std::set<std::string_view> seen;  // a header counts once per compile
        for (const auto& inc : t.includes) {
            auto& c = by[inc.path];
            c.us += inc.us;
            if (seen.insert(inc.path).second) ++c.compiles;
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
        out += std::format("  {:>9}  {:>8}  {:>9}  {}\n", formatMicros(c.us), c.compiles,
                           formatMicros(c.compiles ? c.us / c.compiles : 0), headerLabel(c.path, root));
    }
    out += "  (total includes the headers each one includes; a header is parsed once per compile)\n";
    return out;
}

}  // namespace cmakeplus::profile
