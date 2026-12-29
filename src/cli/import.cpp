// `wind import [<dir>]` (Doc 10 §10.12).
#include "cli.hpp"
#include "import.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/export/cmake_import.hpp>
#include <windhover/pkg/fileapi.hpp>
#include <windhover/pkg/json.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <format>
#include <set>
#include <sstream>

namespace windhover::cli {

namespace fs = std::filesystem;
namespace fa = pkg::fileapi;

namespace {

// CMAKE_COMMAND from CMakeCache.txt: the cmake that configured the tree.
std::optional<fs::path> cmakeOfTree(const fs::path& build) {
    if (auto text = platform::readFile(build / "CMakeCache.txt")) {
        std::istringstream in(*text);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.starts_with("CMAKE_COMMAND:")) {
                const auto eq = line.find('=');
                if (eq != std::string::npos) {
                    fs::path p = platform::fromUtf8(line.substr(eq + 1));
                    if (platform::statFile(p).exists) return p;
                }
            }
        }
    }
    return platform::findOnPath("cmake");
}

// The arguments of one CMake command call in a generated CTestTestfile.cmake:
// "quoted", [=[bracket]=] and bare words.
std::vector<std::string> cmakeArgs(std::string_view s) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (c == ' ' || c == '\t') {
            ++i;
        } else if (c == '"') {
            std::string v;
            for (++i; i < s.size() && s[i] != '"'; ++i) {
                if (s[i] == '\\' && i + 1 < s.size()) ++i;
                v += s[i];
            }
            ++i;
            out.push_back(std::move(v));
        } else if (c == '[' && s.substr(i).starts_with("[=[")) {
            const auto close = s.find("]=]", i + 3);
            if (close == std::string_view::npos) break;
            out.emplace_back(s.substr(i + 3, close - i - 3));
            i = close + 3;
        } else {
            const auto stop = s.find_first_of(" \t", i);
            out.emplace_back(s.substr(i, stop == std::string_view::npos ? std::string_view::npos : stop - i));
            i = stop == std::string_view::npos ? s.size() : stop;
        }
    }
    return out;
}

// The target of gtest_discover_tests() or catch_discover_tests(), which CTest
// learns the cases of from "<target>[1]_include.cmake" (GoogleTest) or
// "<target>-<hash>_include.cmake" (Catch2), since CMake 4.4 from
// "<target>_<hash>_include.cmake" or "<target>_<hash>_<config>_include.cmake",
// with '_' for what no C name can have; "" for another file.
std::string discoveredTarget(std::string file, const std::map<std::string, std::string>& programs) {
    const auto end = file.rfind("_include");
    if (end == std::string::npos) return {};
    file.resize(end);
    for (const auto& [path, target] : programs) {
        std::string prefix = target + "_";
        for (char& c : prefix)
            if (!std::isalnum(static_cast<unsigned char>(c))) c = '_';
        if (!file.starts_with(prefix)) continue;
        const auto hash = file.substr(prefix.size(), file.find('_', prefix.size()) - prefix.size());
        if (hash.size() >= 6 && hash.find_first_not_of("0123456789abcdef") == std::string::npos) return target;
    }
    const auto cut = file.ends_with(']') ? file.rfind('[') : file.rfind('-');
    if (cut == std::string::npos) return {};
    file.resize(cut);
    const bool known = std::ranges::any_of(programs, [&](const auto& p) { return p.second == file; });
    return known ? file : std::string();
}

// Test programs, from the CTestTestfile.cmake files CMake generated (they
// name the program even before it is built, unlike `ctest --show-only`).
// Multi-config trees repeat every test per configuration: the first wins.
void readTests(const fs::path& build, const fa::Codemodel& cm, exporter::CmakeImportOptions& opts) {
    // Artifact path (any configuration) -> target name.
    std::map<std::string, std::string> programs;
    // File name -> target: add_test(x ${CMAKE_CURRENT_BINARY_DIR}/x) names a path
    // without the configuration folder.
    std::map<std::string, std::string> byName;
    for (const auto& c : cm.configurations)
        for (const auto& t : c.targets)
            for (const auto& a : t.artifacts) {
                fs::path p = platform::fromUtf8(a);
                if (p.is_relative()) p = cm.buildDir / p;
                programs[p.lexically_normal().generic_string()] = t.name;
                if (t.type == "EXECUTABLE") byName[platform::toUtf8(p.filename())] = t.name;
            }
    std::set<std::string> seen, propsSeen, foreign;
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(build, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (it->is_directory() && it->path().filename() == "CMakeFiles") {
            it.disable_recursion_pending();
            continue;
        }
        if (it->path().filename() == "CTestTestfile.cmake") files.push_back(it->path());
    }
    std::ranges::sort(files);
    for (const auto& file : files) {
        auto text = platform::readFile(file);
        if (!text) continue;
        std::istringstream in(*text);
        std::string line;
        while (std::getline(in, line)) {
            const auto first = line.find_first_not_of(" \t");
            if (first == std::string::npos) continue;
            std::string_view l(line);
            l.remove_prefix(first);
            const bool isAdd = l.starts_with("add_test(");
            const bool isProps = l.starts_with("set_tests_properties(");
            if (l.starts_with("include(")) {
                const auto args = cmakeArgs(l.substr(8, l.rfind(')') - 8));
                const std::string target = args.empty() ? "" : discoveredTarget(platform::toUtf8(platform::fromUtf8(args[0]).filename()), byName);
                if (target.empty() || !seen.insert(target).second) continue;
                exporter::ImportedTest t;
                t.target = t.name = target;
                t.discovered = true;
                opts.tests.push_back(std::move(t));
                continue;
            }
            if (!isAdd && !isProps) continue;
            const auto open = l.find('('), close = l.rfind(')');
            if (close == std::string_view::npos || close < open) continue;
            const auto args = cmakeArgs(l.substr(open + 1, close - open - 1));
            if (args.size() < 2) continue;
            const std::string& name = args[0];
            if (isAdd) {
                if (args[1] == "NOT_AVAILABLE" || !seen.insert(name).second) continue;
                const std::string exe = platform::fromUtf8(args[1]).lexically_normal().generic_string();
                auto p = programs.find(exe);
                if (p == programs.end() && !platform::statFile(platform::fromUtf8(exe)).exists)
                    if (auto n = byName.find(platform::toUtf8(platform::fromUtf8(exe).filename())); n != byName.end())
                        p = programs.emplace(exe, n->second).first;
                if (p == programs.end()) {
                    if (foreign.insert(name).second)
                        opts.foreignTests.push_back(std::format("{} ({})", name, platform::toUtf8(platform::fromUtf8(exe).filename())));
                    continue;
                }
                exporter::ImportedTest t;
                t.target = p->second;
                t.name = name;
                t.args.assign(args.begin() + 2, args.end());
                opts.tests.push_back(std::move(t));
            } else {
                if (!propsSeen.insert(name).second) continue;
                auto t = std::ranges::find_if(opts.tests, [&](const exporter::ImportedTest& x) { return x.name == name; });
                if (t == opts.tests.end()) continue;
                // set_tests_properties(<name> PROPERTIES k v k v ...)
                for (std::size_t i = 2; i + 1 < args.size(); i += 2) {
                    const std::string& k = args[i];
                    const std::string& v = args[i + 1];
                    if (k.starts_with("_")) continue;
                    if (k == "LABELS") {
                        std::size_t pos = 0;
                        while (pos <= v.size()) {
                            const auto semi = v.find(';', pos);
                            const std::string label = v.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
                            if (!label.empty()) t->labels.push_back(label);
                            if (semi == std::string::npos) break;
                            pos = semi + 1;
                        }
                    } else if (k == "WORKING_DIRECTORY") {
                        t->workingDir = v;
                    } else if (k == "TIMEOUT") {
                        try {
                            t->timeout = std::stod(v);
                        } catch (...) {
                            t->otherProperties.push_back(k);
                        }
                    } else {
                        t->otherProperties.push_back(k);
                    }
                }
            }
        }
    }
}

// What CMake records about the C++ compiler in CMakeFiles/<version>/CMakeCXXCompiler.cmake; empty when unknown.
std::string compilerVariable(const fs::path& build, std::string_view name) {
    std::error_code ec;
    for (fs::directory_iterator it(build / "CMakeFiles", ec), end; !ec && it != end; it.increment(ec)) {
        auto text = platform::readFile(it->path() / "CMakeCXXCompiler.cmake");
        if (!text) continue;
        const std::string key = std::format("set({} \"", name);
        const auto at = text->find(key);
        if (at == std::string::npos) continue;
        const auto from = at + key.size();
        const std::string v = text->substr(from, text->find('"', from) - from);
        if (!v.empty()) return v;
    }
    return {};
}

}  // namespace

int cmdImport(Session& s, std::vector<std::string> args, const std::optional<std::string>& output, bool force,
              const std::optional<std::vector<std::string>>& custom) {
    if (!args.empty() && args.front() == "cmake") args.erase(args.begin());  // the only thing to import from
    if (args.size() > 1) {
        diag::write(diag::Stream::Err, "usage: wind import [<folder>] [-o <file>|-] [--force] [--custom <CMake options>...]\n");
        return kUsage;
    }
    std::error_code ec;
    const std::string given = !args.empty() ? args.front() : s.global.directory.empty() ? "." : platform::toUtf8(s.global.directory);
    fs::path dir = fs::absolute(platform::fromUtf8(given), ec).lexically_normal();
    if (!dir.has_filename()) dir = dir.parent_path();  // "x/"
    // A project (its sources), or a CMake build folder.
    const auto project = findCmakeProject(dir);
    if (!project && (custom || !platform::statFile(dir / "CMakeCache.txt").exists)) {
        auto e = diag::makeError("E3130", std::format("'{}' has no CMakeLists.txt{}", given, custom ? "" : " and is not a CMake build folder"));
        e.withHelp("run `wind import` in the folder with the project's CMakeLists.txt, or name that folder");
        s.report(e);
        return kUsage;
    }
    std::optional<fs::path> outFile;  // empty: standard output, or next to the sources of a build folder
    if (output ? *output != "-" : project.has_value())
        outFile = output ? fs::absolute(platform::fromUtf8(*output), ec).lexically_normal() : dir / "windhover.toml";
    const auto refuse = [&](const fs::path& path) {
        if (force || !platform::statFile(path).exists) return false;
        auto e = diag::makeError("E3131", std::format("{} already exists", platform::toUtf8(path)));
        e.withHelp("pass --force to overwrite it, or -o <file> to write somewhere else");
        s.report(e);
        return true;
    };
    if (outFile && refuse(*outFile)) return kUsage;  // before CMake runs

    ConfiguredBuild configured{dir, {}};
    if (project) {
        auto c = configureForImport(s, *project, output && outFile ? outFile->parent_path() : dir, custom);
        if (!c) return kBuildFailed;
        configured = std::move(*c);
    }
    const fs::path& build = configured.dir;
    // Ask CMake for the File API reply when the tree does not have ours yet.
    const fs::path query = build / ".cmake" / "api" / "v1" / "query";
    bool needConfigure = !fa::hasReply(build);
    for (const char* kind : {"codemodel-v2", "cache-v2", "cmakeFiles-v1"})
        if (!platform::statFile(query / kind).exists) needConfigure = true;
    const auto cmake = cmakeOfTree(build);
    if (needConfigure) {
        if (auto w = fa::writeQuery(build); !w) {
            s.report(w.error());
            return kInternal;
        }
        if (!cmake) {
            auto e = diag::makeError("E3113", "cmake was not found, and the build tree needs one more configure");
            e.withHelp(std::format("run 'cmake {}' once, then import again", platform::toUtf8(build)));
            s.report(e);
            return kUsage;
        }
        diag::info("running cmake once to get the File API reply");
        platform::ProcessSpec spec;
        spec.exe = *cmake;
        spec.args = {platform::toUtf8(build)};
        spec.captureOutput = true;
        auto r = platform::runProcess(spec);
        if (!r || r->exitCode != 0) {
            auto e = diag::makeError("E3112", "re-running cmake on the build tree failed");
            if (r) e.withNote(r->output);
            s.report(e);
            return kBuildFailed;
        }
    }
    auto cm = fa::read(build);
    if (!cm) {
        s.report(cm.error());
        return kInternal;
    }
    const bool missing = std::ranges::any_of(cm->configurations.empty() ? std::vector<fa::Target>() : cm->configurations.front().targets, [&](const fa::Target& t) {
        return std::ranges::any_of(t.sources, [&](const fa::Source& x) {
            return x.generated && !x.path.ends_with(".rule") && !platform::statFile(cm->sourceDir / platform::fromUtf8(x.path)).exists;
        });
    });
    generateForImport(configured, project && missing);
    exporter::CmakeImportOptions opts;
    readTests(build, *cm, opts);
    opts.compilerCxxStandard = compilerVariable(build, "CMAKE_CXX_STANDARD_COMPUTED_DEFAULT");
    for (const char* id : {"CMAKE_CXX_COMPILER_ID", "CMAKE_CXX_SIMULATE_ID"})  // the second: clang-cl
        if (compilerVariable(build, id) == "MSVC") opts.msvc = true;
    if (!outFile && !output) {
        outFile = cm->sourceDir / "windhover.toml";
        if (refuse(*outFile)) return kUsage;
    }
    // In a folder above the CMake project: paths start there.
    if (const fs::path root = outFile ? outFile->parent_path() : dir;
        (outFile || project) && !cm->sourceDir.lexically_normal().lexically_relative(root).generic_string().starts_with(".."))
        opts.root = root;
    if (project && (!outFile || outFile->parent_path() == dir) && build == dir / ".windhover-import") {
        opts.again = "wind import -o -";
        if (custom) {
            opts.again += " --custom";
            for (const auto& x : *custom) opts.again += " " + platform::quoteArg(x);
        }
    }
    const auto result = exporter::importCmake(*cm, opts);
    if (!outFile) {
        diag::write(diag::Stream::Out, result.toml);
        return kOk;
    }
    if (auto w = platform::atomicWrite(*outFile, result.toml); !w) {
        s.report(w.error());
        return kInternal;
    }
    const std::size_t todos = result.todos.size();
    diag::info("wrote {}: {} target{}{}", platform::toUtf8(*outFile), result.targets, result.targets == 1 ? "" : "s",
               todos == 0 ? "; now run `wind build`"
                          : std::format(", {} TODO{} in it for what could not be carried over; now run `wind build`", todos, todos == 1 ? "" : "s"));
    return kOk;
}

}  // namespace windhover::cli
