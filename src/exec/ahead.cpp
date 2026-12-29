#include <windhover/exec/ahead.hpp>

#include "cache_step.hpp"

#include <windhover/platform/fs.hpp>

#include <algorithm>
#include <chrono>
#include <format>

namespace windhover::exec {

namespace fs = std::filesystem;

namespace {

fs::path folderOf(const graph::Graph& g) { return platform::fromUtf8(g.meta().buildDir) / "ahead"; }
fs::path noteOf(const graph::Graph& g, const graph::Action& a) {
    return folderOf(g) / (platform::fromUtf8(g.artifact(a.outputs.front()).path).filename().string() + ".note");
}

// The compiler's own command line, without Windhover's wrappers around it.
std::vector<std::string> compilerArgv(const graph::Graph& g, const graph::Action& a, const Tools& tools) {
    std::size_t wrapper = 0;
    auto argv = commandArgv(g, a, tools, &wrapper);
    if (const auto at = std::ranges::find(argv, std::string("__cache")); at != argv.end()) {
        CachedRun run;
        auto cmd = parseCacheArgs(std::vector<std::string>(at + 1, argv.end()), run);
        return cmd ? std::move(*cmd) : std::vector<std::string>();
    }
    argv.erase(argv.begin(), argv.begin() + static_cast<std::ptrdiff_t>(wrapper));
    return argv;
}

std::string stampOf(const platform::FileStat& st) { return std::format("{} {}", st.mtimeNs, st.size); }

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

// Only Clang takes a source's text from another file and still writes the same object.
bool canCompileAhead(const graph::Graph& g, const graph::Action& a) {
    const bool clangCl = g.meta().family == toolchain::Family::ClangCl;
    return a.kind == graph::ActionKind::Compile && (clangCl ? a.hasDeps : g.meta().family == toolchain::Family::Clang && !a.depfile.empty()) && !a.unity &&
           a.rspPath.empty() && a.outputs.size() == 1 && !graph::exportsModule(a) &&
           std::ranges::all_of(a.implicitOutputs, [&](auto o) { return g.artifact(o).path.ends_with(".dwo"); });
}

}  // namespace

Result<std::size_t> compileAhead(const graph::Graph& g, const Tools& tools, const std::string& source, std::string_view text) {
    const fs::path root = platform::fromUtf8(g.meta().root), dir = folderOf(g);
    const auto rel = [&](const std::string& p) { return fp::relativeTo(p, g.meta().root, kWindows); };
    const bool clangCl = g.meta().family == toolchain::Family::ClangCl;
    const auto comparable = [](const std::string& p) { return kWindows ? fp::asciiLower(p) : p; };  // editors write c:, plans C:
    std::size_t made = 0;
    std::error_code ec;
    for (const auto& a : g.actions()) {
        if (!canCompileAhead(g, a) || a.inputs.empty() || comparable(g.artifact(a.inputs.front()).path) != comparable(source)) continue;
        const std::string main = rel(g.artifact(a.inputs.front()).path);
        fs::create_directories(dir, ec);
        const fs::path note = noteOf(g, a);
        // What was compiled before is out of date now. Names are new each time: a build may be taking the old files.
        const std::string stem = note.stem().string() + ".";
        for (const auto& e : fs::directory_iterator(dir, ec))
            if (e.path().filename().string().starts_with(stem)) fs::remove(e.path(), ec);
        const std::string id = std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
        const auto file = [&](std::string_view ext) { return dir / std::format("{}{}{}", stem, id, ext); };
        const fs::path unsaved = file(".txt"), object = file(".o"), depfile = file(".d"), dwo = file(".dwo");
        if (auto w = platform::atomicWriteUnflushed(unsaved, text); !w) return std::unexpected(w.error());
        const std::int64_t started = platform::statFile(unsaved).mtimeNs;

        auto argv = compilerArgv(g, a, tools);
        std::string objectName;
        const auto setNext = [&](std::string_view option, const fs::path& value) {
            const auto it = std::ranges::find(argv, option);
            if (it == argv.end() || it + 1 == argv.end()) return false;
            *(it + 1) = platform::toUtf8(value);
            return true;
        };
        if (clangCl) {
            const auto fo = std::ranges::find_if(argv, [](const std::string& x) { return x.starts_with("/Fo"); });
            if (fo == argv.end()) continue;
            // With debug information the object names itself, as the driver would write it. What stays
            // different is the command line in there, which has the -remap-file of below.
            if (std::ranges::any_of(argv, [](const std::string& x) { return x == "/Z7" || x == "/Zi" || x.starts_with("-g"); }))
                objectName = platform::toUtf8(fs::path(root).make_preferred() / platform::fromUtf8(fo->substr(3)));
            *fo = "/Fo" + platform::toUtf8(object);
        } else if (argv.empty() || !setNext("-o", object) || !setNext("-MF", depfile)) {
            continue;
        }
        const auto cc1 = [&](std::string x) { argv.insert(argv.end(), {"-Xclang", std::move(x)}); };
        cc1("-remap-file");
        cc1(main + ";" + platform::toUtf8(unsaved));
        if (!objectName.empty()) cc1("-object-file-name=" + objectName);
        if (!a.implicitOutputs.empty()) {  // the object names the .dwo where a build will have it
            cc1("-split-dwarf-file");
            cc1(rel(g.artifact(a.implicitOutputs.front()).path));
            cc1("-split-dwarf-output");
            cc1(platform::toUtf8(dwo));
        }
        platform::ProcessSpec spec = stepEnvironment(g);
        spec.exe = platform::fromUtf8(argv.front());
        spec.args.assign(argv.begin() + 1, argv.end());
        spec.cwd = root;
        spec.captureOutput = true;
        spec.stopsWithUs = true;  // the next key press
        const auto ran = platform::runProcess(spec);
        if (!ran) return std::unexpected(ran.error());
        if (ran->exitCode != 0) continue;
        std::vector<std::string> reads;
        if (clangCl) reads = cache::parseShowIncludes(ran->output, g.meta().showIncludesPrefix);
        else if (const auto deps = platform::readFile(depfile)) reads = cache::parseDepfile(*deps);
        else continue;

        std::string o = std::format("windhover-ahead 1\n{:x}\n{}\n{}\n", ninjaCommandHash(ninjaCommand(g, a, tools)),
                                    fp::hashBytes(text).hex(), id);
        for (auto input : a.implicitInputs) reads.push_back(g.artifact(input).path);
        bool changed = false;
        for (const auto& r : reads) {
            if (rel(fp::joinPath(g.meta().root, r)) == main) continue;
            const auto st = platform::statFile(root / platform::fromUtf8(r));
            changed |= !st.exists || st.mtimeNs >= started;
            o += std::format("{} {}\n", stampOf(st), r);
        }
        if (changed) continue;
        if (auto w = platform::atomicWriteUnflushed(note, o + "\n" + ran->output); !w) return std::unexpected(w.error());
        ++made;
    }
    return made;
}

bool compiledAhead(const graph::Graph& g) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(folderOf(g), ec))
        if (e.path().extension() == ".note") return true;
    return false;
}

namespace detail {

std::optional<Ahead> takeAhead(const graph::Graph& g, const graph::Action& a, const Tools& tools) {
    if (!canCompileAhead(g, a)) return std::nullopt;
    const fs::path root = platform::fromUtf8(g.meta().root), note = noteOf(g, a);
    const auto text = platform::readFile(note);
    if (!text) return std::nullopt;
    std::string_view rest = *text;
    const auto line = [&] {
        const auto nl = std::min(rest.find('\n'), rest.size());
        const auto l = rest.substr(0, nl);
        rest.remove_prefix(std::min(nl + 1, rest.size()));
        return l;
    };
    if (line() != "windhover-ahead 1" || line() != std::format("{:x}", ninjaCommandHash(ninjaCommand(g, a, tools)))) return std::nullopt;
    const auto saved = fp::hashFile(platform::fromUtf8(g.artifact(a.inputs.front()).path));
    if (!saved || line() != saved->hex()) return std::nullopt;
    const std::string stem = note.stem().string() + "." + std::string(line());
    for (auto l = line(); !l.empty(); l = line()) {  // "<mtime> <size> <path>"
        const auto path = l.find(' ', l.find(' ') + 1);
        if (path == std::string_view::npos) return std::nullopt;
        const auto st = platform::statFile(root / platform::fromUtf8(l.substr(path + 1)));
        if (!st.exists || stampOf(st) != l.substr(0, path)) return std::nullopt;
    }
    std::string depfile;
    if (!a.depfile.empty()) {
        auto deps = platform::readFile(folderOf(g) / (stem + ".d"));
        if (!deps) return std::nullopt;
        depfile = std::move(*deps);
    }
    std::error_code ec;
    const auto move = [&](const char* ext, const std::string& to) {
        const fs::path from = folderOf(g) / (stem + ext), out = platform::fromUtf8(to);
        const auto now = platform::readFile(from);
        if (!now) return false;
        // An unchanged object keeps its time, so that nothing links again (Action::restat).
        if (const auto old = platform::readFile(out); old && *old == *now) return true;
        // Written anew: it must be newer than the source, which was saved after it was compiled.
        return static_cast<bool>(platform::atomicWriteUnflushed(out, *now));
    };
    for (auto o : a.implicitOutputs)
        if (!move(".dwo", g.artifact(o).path)) return std::nullopt;
    if (!move(".o", g.artifact(a.outputs.front()).path)) return std::nullopt;
    fs::remove(note, ec);
    return Ahead{std::move(depfile), std::string(rest)};
}

}  // namespace detail

}  // namespace windhover::exec
