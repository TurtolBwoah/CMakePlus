// The CMake run behind `wind import`: chooses the settings, configures the
// project in a folder of its own and makes the files its build generates.
#include "cli.hpp"
#include "import.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/exec/ninja.hpp>
#include <windhover/pkg/fileapi.hpp>
#include <windhover/pkg/vcpkg.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <sstream>

namespace windhover::cli {

namespace fs = std::filesystem;

namespace {

struct CacheEntry {
    std::string name, type, value;
};

std::vector<CacheEntry> readCache(const fs::path& build) {
    std::vector<CacheEntry> out;
    auto text = platform::readFile(build / "CMakeCache.txt");
    if (!text) return out;
    std::istringstream in(*text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line.starts_with("//")) continue;
        // NAME:TYPE=VALUE; a name with a ':' is quoted.
        const auto from = line[0] == '"' ? line.find('"', 1) : 0;
        const auto colon = from == std::string::npos ? from : line.find(':', from);
        const auto eq = colon == std::string::npos ? colon : line.find('=', colon);
        if (eq == std::string::npos) continue;
        out.push_back({line[0] == '"' ? line.substr(1, from - 1) : line.substr(0, colon), line.substr(colon + 1, eq - colon - 1),
                       line.substr(eq + 1)});
    }
    return out;
}

std::string valueOf(const std::vector<CacheEntry>& cache, std::string_view name) {
    const auto it = std::ranges::find(cache, name, &CacheEntry::name);
    return it == cache.end() ? std::string() : it->value;
}

bool isMultiConfig(const std::vector<CacheEntry>& cache) {
    const std::string g = valueOf(cache, "CMAKE_GENERATOR");
    return g.starts_with("Visual Studio") || g == "Xcode" || g.ends_with("Multi-Config");
}

// The newest folder that `source` was configured in, looking where IDEs and
// people put it: build/, cmake-build-debug/, out/build/x64-Debug/, ../build/.
std::optional<fs::path> existingTree(const fs::path& source, const fs::path& root) {
    std::optional<fs::path> best;
    std::int64_t newest = 0;
    const auto look = [&](const fs::path& dir) {
        const auto st = platform::statFile(dir / "CMakeCache.txt");
        if (!st.exists) return false;
        std::error_code ec;
        if (fs::equivalent(platform::fromUtf8(valueOf(readCache(dir), "CMAKE_HOME_DIRECTORY")), source, ec) && (!best || st.mtimeNs > newest)) {
            best = dir;
            newest = st.mtimeNs;
        }
        return true;
    };
    look(source);
    look(root.parent_path() / "build");
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code ignored;
        if (!it->is_directory(ignored)) continue;
        if (platform::toUtf8(it->path().filename()).starts_with(".") || look(it->path()) || it.depth() >= 2) it.disable_recursion_pending();
    }
    return best;
}

// A CMake script (cmake -C) with the settings of another build folder of the project.
std::string settingsScript(const std::vector<CacheEntry>& cache, const fs::path& build) {
    std::string out;
    for (const auto& [name, type, value] : cache) {
        static const std::vector<std::string_view> kTypes{"BOOL", "STRING", "PATH", "FILEPATH", "UNINITIALIZED"};
        if (!std::ranges::contains(kTypes, type) || value.ends_with("NOTFOUND")) continue;
        // What belongs to the other folder and its generator. FetchContent refuses to share its
        // folder between generators; installed vcpkg packages are fine to share.
        if (name.starts_with("CMAKE_GENERATOR") || name == "CMAKE_BUILD_TYPE" || name == "CMAKE_CONFIGURATION_TYPES" ||
            name == "CMAKE_MAKE_PROGRAM" || name == "FETCHCONTENT_BASE_DIR")
            continue;
        if (name != "VCPKG_INSTALLED_DIR" && value.find(build.generic_string()) != std::string::npos) continue;
        out += std::format("set([==[{}]==] [==[{}]==] CACHE {} \"\")\n", name, value, type == "UNINITIALIZED" ? "STRING" : type);
    }
    return out;
}

// The preset to use: "default", else the first one that CMake offers on this machine.
std::string choosePreset(const fs::path& cmake, const fs::path& source) {
    if (!platform::statFile(source / "CMakePresets.json").exists && !platform::statFile(source / "CMakeUserPresets.json").exists) return {};
    platform::ProcessSpec spec;
    spec.exe = cmake;
    spec.args = {"--list-presets"};
    spec.cwd = source;
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r || r->exitCode != 0) return {};
    std::string first;
    std::istringstream in(r->output);
    std::string line;
    while (std::getline(in, line)) {  //   "name" - description
        const auto a = line.find_first_not_of(' ');
        if (a == std::string::npos || line[a] != '"') continue;
        const std::string name = line.substr(a + 1, line.find('"', a + 1) - a - 1);
        if (name == "default") return name;
        if (first.empty()) first = name;
    }
    return first;
}

// Ours with what the compiler needs added: on Windows, the variables of a developer prompt.
std::optional<platform::Environment> compilerEnvironment(const toolchain::Toolchain& tc) {
    if (tc.environment().empty()) return std::nullopt;
    const auto same = [](std::string_view a, std::string_view b) {  // names are case-insensitive there
        return std::ranges::equal(a, b, [](char x, char y) {
            return std::toupper(static_cast<unsigned char>(x)) == std::toupper(static_cast<unsigned char>(y));
        });
    };
    platform::Environment env = platform::currentEnvironment();
    for (const auto& [name, value] : tc.environment()) {
        const auto it = std::ranges::find_if(env, [&](const auto& v) { return same(v.first, name); });
        if (it == env.end()) env.emplace_back(name, value);
        else it->second = same(name, "PATH") ? value + ";" + it->second : value;
    }
    std::ranges::sort(env);
    return env;
}

}  // namespace

std::optional<fs::path> findCmakeProject(const fs::path& dir) {
    // zstd, lz4 and others keep it out of the top folder.
    for (const char* sub : {".", "build/cmake", "cmake"})
        if (platform::statFile(dir / sub / "CMakeLists.txt").exists) return (dir / sub).lexically_normal();
    return std::nullopt;
}

std::optional<ConfiguredBuild> configureForImport(Session& s, const fs::path& source, const fs::path& root,
                                           const std::optional<std::vector<std::string>>& custom) {
    const auto cmake = platform::findOnPath("cmake");
    if (!cmake) {
        auto e = diag::makeError("E3113", "cmake was not found");
        e.withHelp("importing runs CMake once, to see the project as CMake does; install it, or add it to PATH");
        s.report(e);
        return std::nullopt;
    }
    const fs::path build = root / ".windhover-import";

    // Ways to configure, best first; the next one is for when CMake fails.
    struct Attempt {
        std::vector<std::string> args;
        std::string what;
    };
    std::vector<Attempt> attempts;
    // One run then shows debug and release settings apart.
    std::vector<std::string> generator{"-DCMAKE_CONFIGURATION_TYPES=Debug;Release"};
    if (auto ninja = exec::findNinja())
        generator.insert(generator.end(), {"-G", "Ninja Multi-Config", "-DCMAKE_MAKE_PROGRAM=" + platform::fromUtf8(*ninja).generic_string()});
    // The compiler that `wind build` will use, since projects choose options by compiler.
    offerTunedClang({});
    toolchain::DiscoveryRequest req;
    req.stateDir = root / ".windhover";
    std::optional<platform::Environment> env;
    std::vector<std::string> compiler;
    if (auto tc = toolchain::discover(req)) {
        env = compilerEnvironment(**tc);
        const auto info = (*tc)->packageBuildInfo();
        compiler = {"-DCMAKE_C_COMPILER=" + platform::fromUtf8(info.cc).generic_string(),
                    "-DCMAKE_CXX_COMPILER=" + platform::fromUtf8(info.cxx).generic_string()};
    }
    const auto with = [](std::vector<std::string> a, const std::vector<std::string>& b) {
        a.insert(a.end(), b.begin(), b.end());
        return a;
    };

    std::optional<fs::path> tree;
    std::string settings;
    if (custom) {
        const bool chosen = std::ranges::any_of(*custom, [](const std::string& x) { return x.starts_with("-G") || x.starts_with("--preset"); });
        attempts.push_back({chosen ? *custom : with(generator, *custom), " with your options"});
    } else if ((tree = existingTree(source, root)) && *tree != build) {
        const auto cache = readCache(*tree);
        const std::string name = platform::toUtf8(tree->lexically_proximate(root));
        if (isMultiConfig(cache)) {
            diag::info("using the CMake build folder {}", name);
            return ConfiguredBuild{*tree, env};
        }
        settings = settingsScript(cache, *tree);
        attempts.push_back({with({"-C", platform::toUtf8(build / "settings.cmake")}, generator), " with the settings of " + name});
    } else {
        tree.reset();
        if (const std::string preset = choosePreset(*cmake, source); !preset.empty()) {
            const std::string what = std::format(" with the preset '{}'", preset);
            attempts.push_back({with({"--preset", preset}, generator), what});
            attempts.push_back({{"--preset", preset}, what});
        }
        std::vector<std::string> args = generator;
        if (platform::statFile(source / "vcpkg.json").exists)
            if (auto vcpkg = pkg::locateVcpkg({}, {}, root))
                args.push_back("-DCMAKE_TOOLCHAIN_FILE=" + platform::toUtf8(vcpkg->parent_path() / "scripts/buildsystems/vcpkg.cmake"));
        if (!compiler.empty()) attempts.push_back({with(args, compiler), ""});
        attempts.push_back({args, attempts.empty() ? "" : " with its defaults"});
    }

    std::string firstOutput;
    for (std::size_t i = 0; i < attempts.size(); ++i) {
        const auto& [args, what] = attempts[i];
        if (i == 0) diag::info("running CMake{} (this also gets what the project downloads)", what);
        else diag::info("that failed; running CMake{}", what);
        std::error_code ec;
        fs::remove_all(build, ec);
        fs::create_directories(build, ec);
        if (auto w = platform::atomicWrite(build / ".gitignore", "*\n"); !w) {
            s.report(w.error());
            return std::nullopt;
        }
        if (!settings.empty()) (void)platform::atomicWrite(build / "settings.cmake", settings);
        if (auto w = pkg::fileapi::writeQuery(build); !w) {
            s.report(w.error());
            return std::nullopt;
        }
        platform::ProcessSpec spec;
        spec.exe = *cmake;
        spec.env = env;
        spec.args = with(args, {"-S", platform::toUtf8(source), "-B", platform::toUtf8(build)});
        spec.captureOutput = true;
        auto r = platform::runProcess(spec);
        if (r && r->exitCode == 0) return ConfiguredBuild{build, env};
        if (i == 0) firstOutput = r ? r->output : r.error().message;
        diag::verbose("{}", r ? r->output : r.error().message);
    }
    if (tree) {
        diag::info("that failed; using {} itself", platform::toUtf8(tree->lexically_proximate(root)));
        return ConfiguredBuild{*tree, env};
    }
    auto e = diag::makeError("E3132", "CMake could not configure the project");
    // Without the checks before the first error.
    const auto from = firstOutput.find("CMake Error");
    e.withNote(from == std::string::npos ? firstOutput : firstOutput.substr(from));
    // The usual reason after a plain `git clone`.
    if (auto modules = platform::readFile(root / ".gitmodules")) {
        std::istringstream in(*modules);
        std::string line;
        while (std::getline(in, line)) {
            const auto eq = line.find('=');
            std::error_code ec;
            if (eq == std::string::npos || trim(line.substr(0, eq)) != "path") continue;
            const fs::path path = root / platform::fromUtf8(trim(line.substr(eq + 1)));
            if (fs::exists(path, ec) && !fs::is_empty(path, ec)) continue;
            e.withHelp("get the project's Git submodules, which are missing: git submodule update --init --recursive");
            break;
        }
    }
    e.withHelp("install what CMake says is missing, or give it the options that the project needs: wind import --custom -D<NAME>=<VALUE>");
    // Often only the tests or examples need what is missing.
    std::string off;
    for (const auto& [name, type, value] : readCache(build)) {
        if (type != "BOOL" || (value != "ON" && value != "TRUE" && value != "YES" && value != "1") || name.starts_with("CMAKE_") || name.ends_with("PATH")) continue;
        for (const char* part : {"TEST", "EXAMPLE", "SAMPLE", "BENCH", "DOC", "DEMO"})
            if (name.find(part) != std::string::npos) {
                off += std::format(" -D{}=OFF", name);
                break;
            }
    }
    if (!off.empty()) e.withHelp("or leave out parts of the project that you do not need: wind import --custom" + off);
    s.report(e);
    return std::nullopt;
}

void generateForImport(const ConfiguredBuild& configured, bool wholeBuild) {
    const fs::path& build = configured.dir;
    const auto cache = readCache(build);
    const std::string gen = valueOf(cache, "CMAKE_GENERATOR");
    platform::ProcessSpec spec;
    spec.captureOutput = true;
    spec.env = configured.env;
    if (gen.starts_with("Ninja")) {
        const bool multi = gen.ends_with("Multi-Config");
        // For each target, CMake names everything that has to exist before its first compile.
        constexpr std::string_view kRule = "build cmake_object_order_depends_target_";
        const std::string file = multi ? "build-Debug.ninja" : "build.ninja";
        const auto text = platform::readFile(build / (multi ? "CMakeFiles/impl-Debug.ninja" : "build.ninja"));
        if (!text) return;
        spec.exe = platform::fromUtf8(valueOf(cache, "CMAKE_MAKE_PROGRAM"));
        spec.args = {"-C", platform::toUtf8(build), "-f", file, "-k", "0"};
        std::istringstream in(*text);
        std::string line;
        bool any = false;
        while (std::getline(in, line)) {
            if (!line.starts_with(kRule)) continue;
            spec.args.push_back(line.substr(6, line.find(':') - 6));
            any = true;
        }
        if (!any) return;
        platform::ProcessSpec dry = spec;
        dry.args.push_back("-n");
        if (auto r = platform::runProcess(dry); r && r->output.find("no work to do") != std::string::npos) return;
    } else if (wholeBuild) {
        spec.exe = platform::fromUtf8(valueOf(cache, "CMAKE_COMMAND"));
        spec.args = {"--build", platform::toUtf8(build), "--parallel"};
        if (isMultiConfig(cache)) spec.args.insert(spec.args.end(), {"--config", "Debug"});
    } else {
        return;
    }
    diag::info("making the files that the CMake build generates");
    auto r = platform::runProcess(spec);
    if (r && r->exitCode == 0) return;
    diag::warn("CMake could not make all of them; the TODOs name the missing ones (-v shows why)");
    diag::verbose("{}", r ? r->output : r.error().message);
}

}  // namespace windhover::cli
