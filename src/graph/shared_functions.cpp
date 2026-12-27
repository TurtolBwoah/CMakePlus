#include <cmakeplus/graph/shared_functions.hpp>

#include <cmakeplus/fp/hash.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <format>
#include <set>

namespace cmakeplus::graph {

namespace {

// The options that say what code comes out of a compile. A file built for AVX2,
// say, must not define functions for the others. nullopt: not one to share with.
std::optional<std::string> codeOptions(const Action& a) {
    std::string out;
    std::string_view optimize = "-O0";
    for (std::size_t i = 1; i < a.argv.size(); ++i) {
        const std::string_view x = a.argv[i];
        const auto is = [&](std::initializer_list<std::string_view> names) { return std::ranges::contains(names, x); };
        if (is({"-I", "-isystem", "-iquote", "-idirafter", "-include", "-include-pch", "-o", "-MF", "-MT", "-MQ", "-c"})) {
            ++i;
            continue;
        }
        if (x == "-mllvm" && i + 1 < a.argv.size() && a.argv[i + 1].starts_with("-cmakeplus-")) {  // shareFunctions() was here
            ++i;
            continue;
        }
        const bool define = x.starts_with("-D");
        if (x.starts_with("-flto") || x.starts_with("-fmodule") || x.starts_with("-fprofile") || x.starts_with("-fsanitize")) return std::nullopt;
        if (x.starts_with("-O")) optimize = x;
        // Defines that change what the standard library's functions do.
        else if (define && !x.starts_with("-DNDEBUG") && !x.starts_with("-D_GLIBCXX") && !x.starts_with("-D_LIBCPP")) continue;
        else if (x.starts_with("-I") || x.starts_with("-W") || x.starts_with("-M") || x.starts_with("-fdiagnostics") || x.starts_with("-fcolor")) continue;
        else out += std::string(x) + "\n";
    }
    // Optimized code differs with what the compiler can see and inline.
    return optimize == "-O0" ? std::optional(out) : std::nullopt;
}

std::string bytesOf(const std::vector<std::uint64_t>& hashes) {
    std::string out;
    out.reserve(hashes.size() * 8);
    for (const auto h : hashes)
        for (int i = 0; i < 8; ++i) out += static_cast<char>(h >> (8 * i));
    return out;
}

void sortUnique(std::vector<std::uint64_t>& v) {
    std::ranges::sort(v);
    v.erase(std::ranges::unique(v).begin(), v.end());
}

}  // namespace

bool sharesFunctions(const Graph& g) {
    return std::ranges::any_of(g.meta().files, [](const auto& f) { return f.first.ends_with(".functions"); });
}

std::uint64_t functionHash(std::string_view symbol) {
    const auto h = fp::hashBytes(symbol);
    std::uint64_t v = 0;
    for (int i = 8; i-- > 0;) v = (v << 8) | h.bytes[static_cast<std::size_t>(i)];
    return v;
}

std::string shareName(const Action& compile, std::span<const Artifact> artifacts, const GraphMeta& meta) {
    const auto& path = artifacts[compile.outputs.front().v].path;
    return path.starts_with(meta.buildDir + "/") ? path.substr(meta.buildDir.size() + 1) : path;
}

std::vector<ShareGroup> shareGroups(std::span<const Action> actions, std::span<const Artifact> artifacts, const GraphMeta& meta) {
    if (meta.family != toolchain::Family::Clang) return {};
    std::map<ArtifactId, std::vector<std::uint32_t>> links;  // object -> where it goes, ascending
    for (std::uint32_t i = 0; i < actions.size(); ++i)
        if (actions[i].kind == ActionKind::Link || actions[i].kind == ActionKind::Archive)
            for (const auto id : actions[i].inputs)
                if (artifacts[id.v].kind == ArtifactKind::Object) links[id].push_back(i);
    std::map<std::pair<std::vector<std::uint32_t>, std::string>, ShareGroup> groups;
    for (std::uint32_t i = 0; i < actions.size(); ++i) {
        const Action& a = actions[i];
        if (a.kind != ActionKind::Compile || a.unity || a.inputs.empty() || a.outputs.size() != 1) continue;
        const auto to = links.find(a.outputs.front());
        if (to == links.end()) continue;
        auto options = codeOptions(a);
        if (!options) continue;
        auto& g = groups[{to->second, std::move(*options)}];
        g.compiles.push_back(i);
        g.archived = std::ranges::any_of(to->second, [&](std::uint32_t l) { return actions[l].kind == ActionKind::Archive; });
    }
    std::vector<ShareGroup> out;
    for (auto& [_, g] : groups)
        if (g.compiles.size() > 1) out.push_back(std::move(g));
    return out;
}

void GraphBuilder::shareFunctions(const model::SharedFunctions& shared) {
    if (shared.owned.empty()) return;
    std::set<std::string> written;
    const auto list = [&](const std::vector<std::uint64_t>& hashes) {
        std::string bytes = bytesOf(hashes);
        std::string path = std::format("{}/shared/{}.functions", meta_.buildDir, fp::hashBytes(bytes).hexPrefix(16));
        if (written.insert(path).second) addFile(path, std::move(bytes));
        return path;
    };
    for (const auto& g : shareGroups(actions_, artifacts_, meta_)) {
        std::vector<std::uint64_t> skip;
        for (const auto i : g.compiles)
            if (const auto it = shared.owned.find(shareName(actions_[i], artifacts_, meta_)); it != shared.owned.end())
                skip.insert(skip.end(), it->second.begin(), it->second.end());
        if (skip.empty()) continue;
        sortUnique(skip);
        const std::string skipFile = list(skip);
        for (const auto i : g.compiles) {
            std::vector<std::uint64_t> keep;
            for (const auto* from : {&shared.owned, &shared.kept})
                if (const auto it = from->find(shareName(actions_[i], artifacts_, meta_)); it != from->end())
                    keep.insert(keep.end(), it->second.begin(), it->second.end());
            sortUnique(keep);
            // The names of the lists say what is in them, so a change compiles again.
            auto& argv = actions_[i].argv;
            argv.insert(argv.end(), {"-mllvm", "-cmakeplus-skip-functions=" + skipFile});
            if (!keep.empty()) argv.insert(argv.end(), {"-mllvm", "-cmakeplus-keep-functions=" + list(keep)});
        }
    }
}

std::string serializeFunctions(const FunctionsByObject& f) {
    std::string out;
    for (const auto& [object, hashes] : f) {
        out += object + "\n";
        for (std::size_t i = 0; i < hashes.size(); ++i)
            out += std::format("{}{:016x}{}", i % 6 ? "" : " ", hashes[i], i % 6 == 5 || i + 1 == hashes.size() ? "\n" : " ");
    }
    return out;
}

FunctionsByObject parseFunctions(std::string_view text) {
    FunctionsByObject out;
    std::vector<std::uint64_t>* into = nullptr;
    while (!text.empty()) {
        const auto nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty() || line.starts_with('#')) continue;
        if (!line.starts_with(' ')) {
            into = &out[std::string(line)];
            continue;
        }
        while (into && line.size() >= 17) {
            std::uint64_t v = 0;
            const auto [end, ec] = std::from_chars(line.data() + 1, line.data() + 17, v, 16);
            if (ec == std::errc() && end == line.data() + 17) into->push_back(v);
            line.remove_prefix(17);
        }
    }
    return out;
}

}  // namespace cmakeplus::graph
