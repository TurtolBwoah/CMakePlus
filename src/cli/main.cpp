#include "cli.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/exec/component.hpp>
#include <windhover/exec/deploy.hpp>
#include <windhover/exec/configure.hpp>
#include <windhover/exec/function_edits.hpp>
#include <windhover/exec/helpers.hpp>
#include <windhover/exec/ninja.hpp>
#include <windhover/fp/tokens.hpp>
#include <windhover/model/model.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>
#include <windhover/platform/breakpoints.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <exception>
#include <format>

#ifdef _WIN32
#include <cwchar>
#endif

namespace windhover::cli {
namespace {

constexpr std::string_view kUsageText = R"(windhover - a simple, fast C++ build system

usage: wind [-C <dir>] [-v] <command> [options]

commands:
  new [<folder>]       start a project in a new folder, or in this one: writes a
                       windhover.toml, and a first program if there are no sources
  run [<target>]       build a program and start it
      -c, --config <name>    configuration
      -- <args...>           pass the remaining arguments to the program
  add <library>...     use a library from vcpkg: downloads vcpkg if there is none,
                       adds it to windhover.toml and installs it; conan:<name>
                       and nuget:<name> take it from Conan or NuGet
      --to <target>          the target that uses it, when there are several
  build [targets...]   build the project (default command)
      -c, --config <name>    configuration (default: the first declared, else debug)
      -j, --jobs <n>         parallel jobs (default: ninja's choice)
      -k, --keep-going       keep building after a failure
      --explain              print why each step runs
      --shard <i>/<n>        only the i-th of n parts of the compiles, on one of
                             several CI machines that share a cache
      --with <host>          let another computer compile too, over SSH (or
                             WINDHOVER_WITH="<host> <host>...")
      --flamegraph[=<file>]  after the build, write a flame graph of step
                             times for Flamegrapher (default:
                             out/<config>/build.flamegraph; .svg/.html/.png
                             names are converted). Offers to install
                             Flamegrapher first if it is missing
      --install-flamegrapher with --flamegraph: install it without asking
      --time-trace[=off]     Clang only: trace every compile (-ftime-trace) so
                             `report` and the flame graph show time per header;
                             stays on for this config until --time-trace=off
  test [tests...]      build and run test targets (type = "test")
      -c, --config <name>    configuration
      -j, --jobs <n>         parallel jobs for building and for running tests
      -l, --label <label>    run only tests with this label (repeatable)
      --exclude-label <l>    skip tests with this label (repeatable)
      --junit <file>         write a JUnit XML report
      --no-build             run without building first
      --rerun                also run tests whose last pass still stands because
                             nothing they declare as inputs changed
      --list                 list the selected tests and exit
      -- <args...>           pass the remaining arguments to every test
  clean                remove build outputs of one config
      -c, --config <name>    configuration to clean
      --all                  remove out/ and .windhover/ entirely
  ide vs               write Visual Studio Open Folder files (.vs/tasks.vs.json,
                       .vs/launch.vs.json, CppProperties.json)
  cache [stats|gc|clear]  Windhover's own build cache ([cache] backend = "windhover"):
                       show its size, trim it to the quota, or empty it
  watch [targets...]   build whenever a file of the project changes, at low
                       priority, until stopped (Ctrl+C); takes build's -c, -j, -k
  warm [branch]        fetch origin's main branch (or another) and build it in a
                       checkout of its own, so that the next pull finds it in
                       the cache; does nothing on battery; takes -c, -j, -k
  ahead <file>         for editors: compile the text on stdin as that file's
                       content; a build after saving it uses the result (Clang)
  fetch                download the remote cache's results for out-of-date
                       steps, without building (e.g. in a git post-merge hook)
      -c, --config <name>
  import [<folder>]    write a windhover.toml for a CMake project (default: the one
                       here): runs CMake with settings it chooses, or reads the
                       CMake build folder you name
      --custom <args...>     run CMake with exactly these options instead, such as
                             --custom -DUSE_SSL=ON; must come last
      -o, --output <file>    where to write it (- for stdout; default:
                             windhover.toml in the project's folder)
      --force                overwrite an existing file
  graph                print the planned actions
      --dot                  print the target graph in Graphviz DOT format
      -c, --config <name>
  explain --cache       what Windhover's own cache stores, and which paths make its
                       keys specific to this machine
  explain <code>       what an error code such as E0101 means and how to fix it
  explain <file|target> what a file is in the build and why building it
                       would (or would not) do work; works for sources,
                       outputs, headers and target names
      -c, --config <name>
  report               where the build time goes: slowest compiles and links,
                       time per target, critical path (the last build's
                       Chrome trace is out/<config>/trace.json)
      -c, --config <name>
      --top <n>              rows per table (default 10)
      --pch                  suggest precompiled headers per target
      --flamegraph[=<file>]  also write the flame graph (.flamegraph) of step times
      --against <commit>     instead: what the changes since a commit or branch
                             do to compile times, and which file is behind it
      --max-slower <s>       with --against: fail above this many seconds
  pch <target>         show the precompiled header suggested for a target
      --apply                write it next to the sources and set pch = ...
  pgo -- <command>     Clang: build programs that record what runs, run the command
                       (a typical use of them), and optimize by what it recorded;
                       faster programs, and faster compiles, because code that
                       never ran is not optimized
      -c, --config <name>    (default release)
  templates [target]   list template instantiations that many compiles repeat
                       (needs a Clang build with --time-trace)
      -c, --config <name>
      --top <n>              at most n templates per target (default 10)
      --apply                instantiate them in one source file of the target,
                             declare them `extern template` in its headers,
                             if that measurably saves compile time, and build
      --share                Windhover Clang, unoptimized code: choose one source file per
                             inline function and template instantiation to compile it
                             for all, write the list next to windhover.toml, and build
  tune                 build the project with other speed settings (precompiled
                       headers, unity builds, an older C++ version), time them
                       in turns, and say which ones make full builds faster
      -c, --config <name>
      -j, --jobs <n>
      --apply                write the winners into windhover.toml
  check --unity        compile every unity chunk, and every chunk member on
                       its own, and report code that is not unity-safe
  check --std-pch      list #define/#undef/#pragma pack lines that come before
                       a standard include (unsafe with std_pch = true)
      -c, --config <name>
  deps [show|install]  dependencies: show resolved usage (default), or
                       force a 'vcpkg install'
  toolchain install    download Windhover Clang, the tuned Clang that Windhover uses
                       by default (Linux x64), into ~/.local/share/windhover
      --force                reinstall it
  options              list the options of the project's windhover.build script
                       with their values
  show                 print what the windhover.build script describes, as TOML
  doctor               show the selected toolchain and environment
  version              print the version

global options:
  -C <dir>             run as if started in <dir>
  -D <name>=<value>    set an option of the project's windhover.build script; it
                       stays set until -D <name>= goes back to the default
  -p, --platform <name>  build for another system, e.g. android-arm64, ios,
                       ios-simulator, linux-riscv64, emscripten, or a target
                       triple; outputs go to out/<platform>/<config>
  -v, --verbose        print commands and more detail
  --log=debug          debug logging
  --refresh-toolchain  re-run toolchain discovery instead of using the cache
  -h, --help           show the most used commands; after a command, only that one
                       (wind help all shows this list)

environment:
  WINDHOVER_TOOLCHAIN       toolchain families to try, e.g. clang-cl (overrides [toolchain] prefer);
                            the default is windhover-clang,gcc,clang on Linux,
                            windhover-clang,msvc,gcc,clang on Windows, clang,gcc on macOS
  WINDHOVER_PLATFORM        the system to build for when --platform is not given
  WINDHOVER_CLANG_DIR       where Windhover Clang is installed
  WINDHOVER_CLANG_AUTO_INSTALL=1  install Windhover Clang without asking when it is missing
  WINDHOVER_CACHE_MODE      read-only or read-write for a [cache] remote (default: write on CI only)
  WINDHOVER_NINJA           ninja to use when none sits next to windhover
  WINDHOVER_CACHE_DIR       folder of the windhover cache (default: the user cache folder)
  WINDHOVER_CACHE_MAX_SIZE  its quota, e.g. 20G (default 10G)
  WINDHOVER_CACHE_VERIFY    share of cache hits to rebuild and compare (default 0.01, remote 0.05)
  WINDHOVER_CACHE_TOKEN     bearer token for an http(s) [cache] remote of the windhover backend
  WINDHOVER_LINKER          GCC/Clang linker: auto, mold, lld, gold, bfd or wild (overrides [toolchain] linker)
  WINDHOVER_TOKEN_CUTOFF    0 recompiles after comment-only edits too (default: skip them)

exit codes: 0 success, 1 build failed, 2 usage or project error, 3 internal
error, 4 tests failed
)";

constexpr std::string_view kShortHelp = R"(windhover - a simple, fast C++ build system

usage: wind <command> [options]

start:
  new [<folder>]       start a project
  import               start from a CMake project
  doctor               show which compiler is used

every day:
  build                build the project (`wind` alone does the same)
  run                  build the program and start it
  test                 build and run the tests
  watch                build whenever a file changes
  clean                remove what was built

often used:
  -c release           with build, run and test: an optimized build
  explain E0101        what an error code means

`wind help build` shows the options of a command, `wind help all` every command.
)";

constexpr auto kCommands = std::to_array<std::string_view>({
    "add", "ahead", "build", "cache", "check", "clean", "deps", "doctor", "explain", "fetch", "graph", "help", "ide", "import", "new",
    "options", "pch", "pgo", "report", "run", "show", "templates", "test", "toolchain", "tune", "version", "warm", "watch"});

// The part of kUsageText about one command.
std::string commandHelp(std::string_view command) {
    std::string out;
    bool inside = false;
    std::string_view rest = kUsageText;
    rest.remove_prefix(rest.find("commands:\n"));
    rest = rest.substr(0, rest.find("\n\n") + 1);
    while (!rest.empty()) {
        const auto line = rest.substr(0, rest.find('\n') + 1);
        rest.remove_prefix(line.size());
        if (line.size() > 2 && line[2] != ' ') inside = line.substr(2).starts_with(command) && line.substr(2 + command.size()).find_first_of(" \n") == 0;
        if (inside) out += line;
    }
    return out;
}

int showHelp(std::string_view command) {
    if (command.empty()) diag::write(diag::Stream::Out, kShortHelp);
    else if (command == "all") diag::write(diag::Stream::Out, kUsageText);
    else diag::write(diag::Stream::Out, std::format("{}\n`wind help all` also lists the options that every command takes.\n", commandHelp(command)));
    return kOk;
}

// The platform that this run names: --config <platform>/<config>, --platform or WINDHOVER_PLATFORM.
std::string namedPlatform(const Session& s, const std::optional<std::string>& config) {
    if (config && config->contains('/')) return std::string(model::configPlatform(*config));
    return s.global.platform ? *s.global.platform : platform::getEnv("WINDHOVER_PLATFORM").value_or("");
}

// Works out the platform (namedPlatform, else [toolchain] platform) and
// puts it in front of the config's name: "debug" -> "android-arm64/debug".
bool selectPlatform(Session& s, const manifest::Manifest* m, std::optional<std::string>& config) {
    std::string name = namedPlatform(s, config);
    if (config && config->contains('/')) config = std::string(model::configBase(*config));
    else if (name.empty() && !s.global.platform && m && m->toolchain.platform) name = m->toolchain.platform->value;
    std::vector<std::string> custom;
    if (m)
        for (const auto& p : m->platforms) custom.push_back(p.name.value);
    auto full = toolchain::platformName(name, custom);
    if (!full) {
        s.report(full.error());
        return false;
    }
    s.platform = *full;
    if (!s.platform.empty()) config = s.platform + "/" + config.value_or(m ? model::configNames(*m).front() : "debug");
    return true;
}

struct Args {
    std::vector<std::string> v;
    std::size_t i = 0;
    bool more() const { return i < v.size(); }
    const std::string& peek() const { return v[i]; }
    std::string next() { return v[i++]; }
};

// `command`: the one that was used wrongly, if it is known.
int usageError(std::string_view msg, std::string_view command = {}) {
    diag::write(diag::Stream::Err, std::format("error: {}\n`wind help{}{}` shows how to use it.\n", msg, command.empty() ? "" : " ", command));
    return kUsage;
}

int unknownCommand(const std::string& command) {
    std::string help = std::format("to build a target of that name, write: wind build {}", command);
    if (const auto d = diag::didYouMean(command, std::vector<std::string>(kCommands.begin(), kCommands.end()))) help = std::format("did you mean 'wind {}'?", *d);
    if (command == "init" || command == "create") help = "did you mean 'wind new'?";
    diag::write(diag::Stream::Err, std::format("error: there is no command '{}'\n  = help: {}\n\n`wind help` lists the commands.\n", command, help));
    return kUsage;
}

int unknownOption(const std::string& option, const std::string& command) {
    std::vector<std::string> known{"--config", "--platform", "--jobs", "--verbose", "--keep-going", "--help"};
    const std::string text = commandHelp(command);
    for (std::size_t at = 0; (at = text.find(" --", at)) != std::string::npos;) {
        const auto end = text.find_first_not_of("abcdefghijklmnopqrstuvwxyz-", ++at);
        if (end > at + 2) known.push_back(text.substr(at, end - at));
    }
    const auto d = diag::didYouMean(option, known);
    diag::write(diag::Stream::Err, std::format("error: 'wind {}' has no option '{}'\n{}\n`wind help {}` lists its options.\n", command, option,
                                               d ? std::format("  = help: did you mean '{}'?\n", *d) : "", command));
    return kUsage;
}

int run(std::vector<std::string> argv) {
    const bool color = platform::installConsoleSink();
    Args a{std::move(argv), 0};
    Session s;
    s.global.color = color;

    // Internal commands used inside build.ninja; never shown in help.
    if (a.more() && a.peek() == "__preserve-mtime") {
        a.next();
        std::vector<std::string> files, cmd;
        while (a.more() && a.peek() != "--") files.push_back(a.next());
        if (a.more()) a.next();
        while (a.more()) cmd.push_back(a.next());
        auto r = exec::runPreservingMtime(files, cmd);
        if (!r) {
            s.report(r.error());
            return kInternal;
        }
        return *r;
    }

    // Windows stand-in for `rm -f outputs && tool` (RspInvocation::removeOutputFirst).
    if (a.more() && a.peek() == "__remove-first") {
        a.next();
        std::vector<std::string> cmd;
        std::error_code ec;
        while (a.more() && a.peek() != "--") std::filesystem::remove(platform::fromUtf8(a.next()), ec);
        if (a.more()) a.next();
        while (a.more()) cmd.push_back(a.next());
        auto r = exec::runPreservingMtime({}, cmd);
        if (!r) {
            s.report(r.error());
            return kInternal;
        }
        return *r;
    }

    if (a.more() && a.peek() == "__footprint") {
        a.next();
        if (!a.more()) return usageError("usage: __footprint <names file> <program> [<argument>...]");
        const std::string names = a.next();
        std::vector<std::string> cmd;
        while (a.more()) cmd.push_back(a.next());
        if (cmd.empty()) return usageError("usage: __footprint <names file> <program> [<argument>...]");
        return platform::runWithBreakpoints(names, cmd);
    }

    // Prints the token-position hash of each file (Doc 19 P3), for tests.
    if (a.more() && a.peek() == "__token-hash") {
        a.next();
        while (a.more()) {
            const std::string f = a.next();
            auto text = platform::readFile(platform::fromUtf8(f));
            auto h = text ? fp::tokenPositionHash(*text) : std::nullopt;
            diag::write(diag::Stream::Out, std::format("{} {}\n", h ? h->hash.hex() : "-", f));
        }
        return kOk;
    }

    if (a.more() && a.peek() == "__cache") {
        a.next();
        std::vector<std::string> args;
        while (a.more()) args.push_back(a.next());
        exec::CachedRun run;
        auto cmd = exec::parseCacheArgs(args, run);
        if (!cmd) {
            s.report(cmd.error());
            return kInternal;
        }
        auto r = exec::runCached(run, *cmd);
        if (!r) {
            s.report(r.error());
            return kInternal;
        }
        return *r;
    }

    if (a.more() && a.peek() == "__edit") {
        a.next();
        std::vector<std::string> args;
        while (a.more()) args.push_back(a.next());
        if (platform::getEnv("WINDHOVER_DEBUG_EDITS")) diag::setLevel(diag::Level::Debug);
        return exec::runEditStep(args);
    }

    if (a.more() && a.peek() == "__helper") return exec::runHelper();

    if (a.more() && a.peek() == "__deploy-dlls") {
        a.next();
        std::vector<std::string> fixed, dirs;
        while (a.more() && a.peek() != "--") fixed.push_back(a.next());
        if (a.more()) a.next();
        while (a.more()) dirs.push_back(a.next());
        if (fixed.size() != 3) return usageError("usage: __deploy-dlls <image> <stamp> <depfile> -- <dirs...>");
        auto r = exec::deployDlls(fixed[0], dirs, fixed[1], fixed[2]);
        if (!r) {
            s.report(r.error());
            return kBuildFailed;
        }
        return kOk;
    }
    if (a.more() && a.peek() == "__elf-interface") {
        a.next();
        std::vector<std::string> f;
        while (a.more()) f.push_back(a.next());
        if (f.size() != 2) return usageError("usage: __elf-interface <library> <interface file>");
        if (auto r = exec::writeElfInterface(f[0], f[1]); !r) {
            s.report(r.error());
            return kBuildFailed;
        }
        return kOk;
    }
    if (a.more() && a.peek() == "__export-symbols") {
        a.next();
        std::vector<std::string> f;
        while (a.more()) f.push_back(a.next());
        if (f.size() != 2) return usageError("usage: __export-symbols <object list> <def file>");
        if (auto r = exec::writeExportDefinitions(f[0], f[1]); !r) {
            s.report(r.error());
            return kBuildFailed;
        }
        return kOk;
    }
    // Runs a test on the connected Android device or emulator, in a folder of its own.
    // shortcut: the test's environment and data files stay here, push them when a project needs it.
    if (a.more() && a.peek() == "__adb-run") {
        a.next();
        std::vector<std::string> f;
        while (a.more()) f.push_back(a.next());
        if (f.size() < 2) return usageError("usage: __adb-run <adb> <program> [args...]");
        const auto program = platform::fromUtf8(f[1]);
        const auto adb = [&](std::vector<std::string> args, bool capture) {
            platform::ProcessSpec spec;
            spec.exe = platform::fromUtf8(f[0]);
            spec.args = std::move(args);
            spec.captureOutput = capture;
            return platform::runProcess(spec);
        };
        const std::string dir = std::format("/data/local/tmp/windhover-{}", std::chrono::system_clock::now().time_since_epoch().count());
        std::vector<std::string> push{"push", f[1]};
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(program.parent_path(), ec))
            if (e.path().extension() == ".so") push.push_back(platform::toUtf8(e.path()));
        push.push_back(dir + "/");
        for (const auto& step : {std::vector<std::string>{"shell", "mkdir -p " + dir}, push}) {
            const auto r = adb(step, true);
            if (r && r->exitCode == 0) continue;
            s.report(diag::makeError("", std::format("adb {} failed: {}", step.front(), r ? r->output : r.error().message)));
            return kInternal;
        }
        // adb passes one string to the device's shell.
        std::string command = std::format("cd {0} && chmod 755 '{1}' && LD_LIBRARY_PATH=. './{1}'", dir, platform::toUtf8(program.filename()));
        for (std::size_t i = 2; i < f.size(); ++i) {
            command += " '";
            for (const char c : f[i]) command += c == '\'' ? std::string("'\\''") : std::string(1, c);
            command += "'";
        }
        const auto r = adb({"shell", command}, false);
        (void)adb({"shell", "rm -rf " + dir}, true);
        return r ? r->exitCode : kInternal;
    }

    if (a.more() && a.peek() == "__copy") {
        a.next();
        std::vector<std::string> f;
        while (a.more()) f.push_back(a.next());
        if (f.size() != 2) return usageError("usage: __copy <from> <to>");
        auto text = platform::readFile(platform::fromUtf8(f[0]));
        std::error_code ec;
        std::filesystem::create_directories(platform::fromUtf8(f[1]).parent_path(), ec);
        auto w = text ? platform::writeIfChanged(platform::fromUtf8(f[1]), *text) : std::unexpected(text.error());
        if (!w) {
            s.report(w.error());
            return kBuildFailed;
        }
        return kOk;
    }
    if (a.more() && a.peek() == "__configure") {
        a.next();
        std::vector<std::string> f;
        while (a.more()) f.push_back(a.next());
        if (f.size() < 4) return usageError("usage: __configure <template> <output> <cc> <toolchain id> [-D|-H|-F|-L|-X<value>]...");
        exec::ConfigureRequest req{f[0], f[1], f[2], {}, {}, {}, {}, {}};
        for (std::size_t i = 4; i < f.size(); ++i) {
            const std::string v = f[i].substr(std::min<std::size_t>(2, f[i].size()));
            if (f[i].starts_with("-D")) req.defines.push_back(v);
            else if (f[i].starts_with("-H")) req.headers.push_back(v);
            else if (f[i].starts_with("-F")) req.functions.push_back(v);
            else if (f[i].starts_with("-L")) req.libraries.push_back(v);
            else if (f[i].starts_with("-X")) req.flags.push_back(v);
            else return usageError("__configure: unexpected argument '" + f[i] + "'");
        }
        if (auto r = exec::runConfigure(req); !r) {
            s.report(r.error());
            return kBuildFailed;
        }
        return kOk;
    }
    if (a.more() && a.peek() == "__generate") {
        a.next();
        bool always = false;
        if (a.more() && a.peek() == "--always") always = (a.next(), true);
        std::vector<std::pair<std::string, std::string>> outputs;
        while (a.more() && a.peek() != "--") {
            std::string staged = a.next();
            if (!a.more() || a.peek() == "--") return usageError("__generate: outputs come in pairs");
            outputs.emplace_back(std::move(staged), a.next());
        }
        if (a.more()) a.next();
        std::vector<std::string> cmd;
        while (a.more()) cmd.push_back(a.next());
        auto r = exec::runGenerator(outputs, always, cmd);
        if (!r) {
            s.report(r.error());
            return kInternal;
        }
        return *r;
    }

    // -D name=value or -Dname=value, before or after the command.
    const auto define = [&](const std::string& x) {
        const std::string v = x.size() > 2 ? x.substr(2) : a.more() ? a.next() : "";
        const auto eq = v.find('=');
        if (eq == std::string::npos || eq == 0 || v.find('\n') != std::string::npos) return false;
        s.global.options[v.substr(0, eq)] = v.substr(eq + 1);
        return true;
    };

    while (a.more()) {
        const std::string& x = a.peek();
        if (x.starts_with("-D")) {
            if (!define(a.next())) return usageError("-D needs <name>=<value>");
        } else if (x == "-C") {
            a.next();
            if (!a.more()) return usageError("-C needs a directory");
            s.global.directory = platform::fromUtf8(a.next());
        } else if (x == "-v" || x == "--verbose") {
            a.next();
            diag::setLevel(diag::Level::Verbose);
        } else if (x.starts_with("--log=")) {
            const std::string lvl = a.next().substr(6);
            diag::setLevel(lvl.starts_with("trace") ? diag::Level::Trace : diag::Level::Debug);
        } else if (x == "--refresh-toolchain") {
            a.next();
            s.global.refreshToolchain = true;
        } else if (x == "-p" || x == "--platform" || x.starts_with("--platform=")) {
            const std::string option = a.next();
            if (option.starts_with("--platform=")) s.global.platform = option.substr(11);
            else if (!a.more()) return usageError(option + " needs a platform, such as android-arm64");
            else s.global.platform = a.next();
        } else if (x == "-h" || x == "--help") {
            return showHelp("");
        } else if (x == "--version") {
            diag::write(diag::Stream::Out, std::format("windhover {}\n", WINDHOVER_VERSION));
            return kOk;
        } else {
            break;
        }
    }
    std::string command = "build";
    if (a.more() && !a.peek().starts_with("-")) command = a.next();

    if (command == "version") {
        diag::write(diag::Stream::Out, std::format("windhover {}\n", WINDHOVER_VERSION));
        return kOk;
    }
    if (command == "help") {
        const std::string topic = a.more() ? a.next() : "";
        return topic.empty() || topic == "all" || std::ranges::find(kCommands, topic) != kCommands.end() ? showHelp(topic == "help" ? "" : topic) : unknownCommand(topic);
    }

    if (command == "__tune") {  // one build of `tune`
        if (a.v.size() - a.i < 2) return usageError("usage: __tune <config> <jobs> [<setting>=<value>]...");
        const std::string config = a.next(), jobs = a.next();
        unsigned j = 0;
        (void)std::from_chars(jobs.data(), jobs.data() + jobs.size(), j);
        std::vector<std::string> settings;
        while (a.more()) settings.push_back(a.next());
        return loadProject(s) ? buildForTuning(s, config, j, settings) : kUsage;
    }

    if (std::ranges::find(kCommands, command) == kCommands.end()) return unknownCommand(command);

    BuildOptions bo;
    TestOptions to;
    std::vector<std::string> programArgs;
    bool all = false, dot = false;
    std::size_t top = 10;
    bool reportPch = false;
    std::optional<std::string> against;
    std::optional<double> maxSlower;
    bool checkUnity = false, checkStdPch = false, explainCache = false;
    bool apply = false;
    bool share = false;
    std::vector<std::string> pgoCommand;
    std::optional<std::string> importOutput;
    bool importForce = false;
    std::optional<std::vector<std::string>> importCustom;
    bool force = false;
    std::string addTo;
    while (a.more()) {
        const std::string x = a.next();
        auto value = [&](std::string_view what) -> std::optional<std::string> {
            if (!a.more()) return std::nullopt;
            (void)what;
            return a.next();
        };
        if (x == "-h" || x == "--help") {
            return showHelp(command);
        } else if (x == "-c" || x == "--config") {
            auto v = value("config");
            if (!v) return usageError(x + " needs a config name", command);
            bo.config = *v;
        } else if (x.starts_with("--config=")) {
            bo.config = x.substr(9);
        } else if (x == "-p" || x == "--platform") {
            auto v = value("platform");
            if (!v) return usageError(x + " needs a platform, such as android-arm64", command);
            s.global.platform = *v;
        } else if (x.starts_with("--platform=")) {
            s.global.platform = x.substr(11);
        } else if (x == "-j" || x == "--jobs" || (x.starts_with("-j") && x.size() > 2)) {
            std::string n = x.size() > 2 && x[1] == 'j' ? x.substr(2) : value("jobs").value_or("");
            unsigned j = 0;
            auto [p, ec] = std::from_chars(n.data(), n.data() + n.size(), j);
            if (ec != std::errc() || p != n.data() + n.size()) return usageError("-j needs a number", command);
            bo.jobs = j;
        } else if (command == "import" && x == "--custom") {
            importCustom.emplace();
            while (a.more()) importCustom->push_back(a.next());
            if (std::ranges::any_of(*importCustom, [](const std::string& v) { return v.starts_with("-B") || v.starts_with("-S"); }))
                return usageError("--custom takes no -S or -B: name the project's folder before it", command);
        } else if (command == "import" && x.starts_with("-D")) {
            return usageError("CMake options go after --custom, as in `wind import --custom " + x + "`", command);
        } else if (x.starts_with("-D")) {
            if (!define(x)) return usageError("-D needs <name>=<value>", command);
        } else if (x == "-k" || x == "--keep-going") {
            bo.keepGoing = true;
        } else if (x == "-v" || x == "--verbose") {
            bo.verbose = true;
            diag::setLevel(diag::Level::Verbose);
        } else if (command == "build" && x == "--explain") {
            bo.explain = true;
        } else if (command == "build" && (x == "--with" || x.starts_with("--with="))) {
            const std::string host = x.size() > 7 ? x.substr(7) : value("with").value_or("");
            if (host.empty()) return usageError("--with needs a host that `ssh` can reach", command);
            bo.with.push_back(host);
        } else if (command == "build" && (x == "--shard" || x.starts_with("--shard="))) {
            const std::string v = x.size() > 8 ? x.substr(8) : value("shard").value_or("");
            const char* const end = v.data() + v.size();
            const auto i = std::from_chars(v.data(), end, bo.shard);
            const auto n = i.ptr != end && *i.ptr == '/' ? std::from_chars(i.ptr + 1, end, bo.shards) : i;
            if (n.ec != std::errc() || n.ptr != end || bo.shard < 1 || bo.shard > bo.shards)
                return usageError("--shard needs a part and a number of parts, such as 2/4", command);
        } else if ((command == "build" || command == "report") && (x == "--flamegraph" || x.starts_with("--flamegraph="))) {
            bo.flamegraph = x.size() > 12 ? x.substr(13) : std::string();
            if (x.size() > 12 && bo.flamegraph->empty()) return usageError("--flamegraph= needs a file name", command);
        } else if ((command == "build" || command == "report") && x == "--install-flamegrapher") {
            bo.installFlamegrapher = true;
        } else if (command == "build" && (x == "--time-trace" || x == "--time-trace=on" || x == "--time-trace=off")) {
            s.timeTrace = x != "--time-trace=off";
        } else if ((command == "pch" || command == "templates" || command == "tune") && x == "--apply") {
            apply = true;
        } else if (command == "templates" && x == "--share") {
            share = true;
        } else if (command == "add" && x == "--to") {
            auto v = value("to");
            if (!v) return usageError("--to needs a target name", command);
            addTo = *v;
        } else if (command == "import" && (x == "-o" || x == "--output")) {
            auto v = value("output");
            if (!v) return usageError(x + " needs a file name (or - for stdout)", command);
            importOutput = *v;
        } else if (command == "import" && x == "--force") {
            importForce = true;
        } else if (command == "toolchain" && x == "--force") {
            force = true;
        } else if (command == "check" && x == "--unity") {
            checkUnity = true;
        } else if (command == "explain" && x == "--cache") {
            explainCache = true;
        } else if (command == "check" && x == "--std-pch") {
            checkStdPch = true;
        } else if (command == "report" && x == "--pch") {
            reportPch = true;
        } else if (command == "report" && x == "--against") {
            against = value("against");
            if (!against) return usageError("--against needs a commit or branch", command);
        } else if (command == "report" && x == "--max-slower") {
            auto v = value("max-slower");
            char* end = nullptr;
            const double n = v ? std::strtod(v->c_str(), &end) : 0;
            if (!v || v->empty() || *end != '\0' || !(n >= 0)) return usageError("--max-slower needs a number of seconds", command);
            maxSlower = n;
        } else if ((command == "report" || command == "templates") && x == "--top") {
            auto v = value("top");
            unsigned n = 0;
            if (!v || std::from_chars(v->data(), v->data() + v->size(), n).ec != std::errc() || n == 0)
                return usageError("--top needs a positive number", command);
            top = n;
        } else if (x == "--all") {
            all = true;
        } else if (x == "--dot") {
            dot = true;
        } else if (command == "test" && (x == "-l" || x == "--label" || x == "--exclude-label" || x == "--junit")) {
            auto v = value("value");
            if (!v) return usageError(x + " needs a value", command);
            if (x == "--junit") to.junit = platform::fromUtf8(*v);
            else (x == "--exclude-label" ? to.excludeLabels : to.labels).push_back(*v);
        } else if (command == "test" && x == "--no-build") {
            to.noBuild = true;
        } else if (command == "test" && x == "--rerun") {
            to.rerun = true;
        } else if (command == "test" && x == "--list") {
            to.list = true;
        } else if (command == "pgo" && x == "--") {
            while (a.more()) pgoCommand.push_back(a.next());
        } else if (command == "run" && x == "--") {
            while (a.more()) programArgs.push_back(a.next());
        } else if (command == "test" && x == "--") {
            while (a.more()) to.extraArgs.push_back(a.next());
        } else if (x.starts_with("-")) {
            return unknownOption(x, command);
        } else {
            bo.targets.push_back(x);
        }
    }

    std::string depsAction = "show";
    if (command == "deps" && !bo.targets.empty()) {
        depsAction = bo.targets.front();
        if (bo.targets.size() > 1 || (depsAction != "show" && depsAction != "install"))
            return usageError("usage: wind deps [show|install]", command);
    }
    // These work without a windhover.toml (they write one).
    if (command == "new") return bo.targets.size() > 1 ? usageError("usage: wind new [<folder>]", command) : cmdNew(s, bo.targets);
    if (command == "import") return cmdImport(s, bo.targets, importOutput, importForce, importCustom);
    if (command == "cache") return cmdCache(s, bo.targets);
    if (command == "ahead") {
        if (bo.targets.size() != 1) return usageError("usage: wind ahead [-c <config>] <file>  (the text on stdin)", command);
        return cmdAhead(s, bo.config, bo.targets.front());
    }
    if (command == "toolchain") {
        if (bo.targets.size() != 1 || bo.targets.front() != "install")
            return usageError("usage: wind toolchain install [--force]", command);
        return installTunedClang(force);
    }
    if (command == "clean") {
        // Cleaning must work even when the manifest is broken.
        if (!findRoot(s)) return kUsage;
        diag::Diagnostics ignored;
        std::vector<manifest::LoadedFile> files;
        auto inputs = scriptInputs(s);
        inputs.quiet = true;
        auto m = manifest::loadWorkspace(s.root, ignored, files, inputs);
        if (const auto text = platform::readFile(s.root / manifest::manifestName(s.root)); !m && text)
            m = manifest::parse(*text, "windhover.toml", ignored, {.checkReferences = false});
        if (!selectPlatform(s, m ? &*m : nullptr, bo.config)) return kUsage;
        return cmdClean(s, bo.config, all);
    }
    // The error index needs no project.
    if (command == "explain" && bo.targets.size() == 1 && diag::looksLikeCode(bo.targets.front())) {
        const auto* c = diag::findCode(bo.targets.front());
        if (!c) {
            s.report(diag::makeError("", std::format("'{}' is not a windhover error code", bo.targets.front())));
            return kUsage;
        }
        diag::write(diag::Stream::Out, std::format("{}: {}\n\n{}\n", c->code, c->title, c->text));
        return kOk;
    }
    // --flamegraph needs the Flamegrapher viewer: offer to install it before building.
    if (bo.flamegraph && (command == "build" || command == "report"))
        if (const int rc = ensureFlamegrapher(bo.installFlamegrapher); rc != kOk) return rc;
    if (command == "doctor" && !findRoot(s, false)) {
        if (!selectPlatform(s, nullptr, bo.config)) return kUsage;
        return cmdDoctor(s);
    }
    // A script sees the system it is run for. [toolchain] platform and the target of a
    // [platform.<name>] are known only once it has run, so then it runs again.
    s.platform = toolchain::platformName(namedPlatform(s, bo.config), {}).value_or("");
    const auto assumed = toolchain::platformNamed(s.platform, {});
    if (!loadProject(s) || !selectPlatform(s, &*s.manifest, bo.config)) return kUsage;
    if (!s.manifest->scriptOutput.empty())
        if (const auto in = scriptInputs(s); (in.os != assumed.os || in.arch != assumed.arch) && !loadProject(s)) return kUsage;
    if (command == "build") return cmdBuild(s, bo);
    if (command == "run") {
        if (bo.targets.size() > 1) return usageError(std::format("arguments for the program go after --, as in: wind run {} -- {}", bo.targets[0], bo.targets[1]), command);
        return cmdRun(s, bo, programArgs);
    }
    if (command == "watch") return cmdWatch(s, bo);
    if (command == "warm") {
        if (bo.targets.size() > 1) return usageError("usage: wind warm [-c <config>] [-j N] [-k] [branch]", command);
        return cmdWarm(s, bo);
    }
    if (command == "test") {
        to.build = bo;
        return cmdTest(s, to);
    }
    if (command == "doctor") return cmdDoctor(s);
    if (command == "show" || command == "options") {
        if (!bo.targets.empty()) return usageError(command + " takes no arguments", command);
        return command == "show" ? cmdShow(s) : cmdOptions(s);
    }
    if (command == "add")
        return bo.targets.empty() ? usageError("usage: wind add <library>... [--to <target>]", command) : cmdAdd(s, bo.targets, addTo);
    if (command == "deps") return cmdDeps(s, depsAction);
    if (command == "fetch") {
        if (!bo.targets.empty()) return usageError("usage: wind fetch [-c <config>]", command);
        return cmdFetch(s, bo.config);
    }
    if (command == "tune") {
        if (!bo.targets.empty()) return usageError("usage: wind tune [--apply] [-c <config>] [-j <n>]", command);
        return cmdTune(s, bo, apply);
    }
    if (command == "pch") return cmdPch(s, bo.config, bo.targets, apply);
    if (command == "pgo") {
        if (!bo.targets.empty() || pgoCommand.empty()) return usageError("usage: wind pgo [-c <config>] -- <command> [<argument>...]", command);
        return cmdPgo(s, bo, pgoCommand);
    }
    if (command == "templates") {
        if (share) {
            if (!bo.targets.empty() || apply) return usageError("usage: wind templates --share [-c <config>]", command);
            return cmdShareFunctions(s, bo);
        }
        if (bo.targets.size() > 1 || (apply && bo.targets.empty()))
            return usageError("usage: wind templates [<target> [--apply]] [--top <n>] [-c <config>]", command);
        return cmdTemplates(s, bo, top, apply);
    }
    if (command == "check") {
        if (checkUnity == checkStdPch || !bo.targets.empty())
            return usageError("usage: wind check --unity|--std-pch [-c <config>]", command);
        if (checkStdPch) return cmdCheckStdPch(s, bo.config);
        return cmdCheckUnity(s, bo.config, bo.jobs);
    }
    if (command == "report") {
        if (!bo.targets.empty()) return usageError("report takes no arguments", command);
        if (maxSlower && !against) return usageError("--max-slower needs --against <commit>", command);
        if (against) return cmdReportAgainst(s, bo, *against, maxSlower);
        return cmdReport(s, bo.config, top, reportPch, bo.flamegraph);
    }
    if (command == "explain" && explainCache) {
        if (!bo.targets.empty()) return usageError("usage: wind explain --cache [-c <config>]", command);
        return cmdExplainCache(s, bo.config);
    }
    if (command == "explain") return cmdExplain(s, bo.config, bo.targets);
    if (command == "ide") return cmdIde(s, bo.targets);
    return cmdGraph(s, bo.config, dot);
}

void writeCrashReport(const char* what) {
    diag::write(diag::Stream::Err,
                std::format("internal error: {}\nThis is a bug in windhover. Please report it.\n", what));
    if (auto dir = platform::userCacheDir()) {
        const auto now = std::chrono::system_clock::now().time_since_epoch().count();
        const auto file = *dir / "crash" / std::format("crash-{}.txt", now);
        if (platform::atomicWrite(file, std::format("windhover {}\n{}\n", WINDHOVER_VERSION, what)))
            diag::write(diag::Stream::Err, std::format("crash report: {}\n", platform::toUtf8(file)));
    }
}

}  // namespace
}  // namespace windhover::cli

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        const auto u8 = std::filesystem::path(argv[i]).u8string();  // native separators kept
        args.emplace_back(u8.begin(), u8.end());
    }
#else
int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
#endif
    try {
        const int rc = windhover::cli::run(std::move(args));
        if (const auto& code = windhover::cli::firstIndexedCode(); !code.empty())
            windhover::diag::write(windhover::diag::Stream::Err,
                                   std::format("\nFor more about this error, run `wind explain {}`.\n", code));
        // Without the destructors of what is left: the system frees it faster.
        std::fflush(nullptr);
        std::_Exit(rc);
    } catch (const std::exception& e) {
        windhover::cli::writeCrashReport(e.what());
    } catch (...) {
        windhover::cli::writeCrashReport("unknown exception");
    }
    return windhover::cli::kInternal;
}
