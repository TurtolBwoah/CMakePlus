// `cmakeplus pgo -- <command>`: profile-guided optimization. Programs that
// record what runs, a run of them, and a profile that later builds of the
// configuration use, both to optimize what runs often better and to compile
// what never ran without optimization.
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/fp/path.hpp>
#include <cmakeplus/model/model.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <format>

namespace cmakeplus::cli {

namespace fs = std::filesystem;

namespace {

// The llvm-profdata of the compiler: each version writes its own format.
std::optional<fs::path> findProfdata(const toolchain::Toolchain& tc) {
    std::error_code ec;
    const fs::path cxx = platform::fromUtf8(tc.packageBuildInfo().cxx);
#ifdef _WIN32
    const std::string exe = ".exe";
#else
    const std::string exe;
#endif
    for (const auto& dir : {cxx.parent_path(), fs::canonical(cxx, ec).parent_path()})
        if (platform::statFile(dir / ("llvm-profdata" + exe)).exists) return dir / ("llvm-profdata" + exe);
    const std::string version = tc.fingerprint().version;
    if (auto p = platform::findOnPath("llvm-profdata-" + version.substr(0, version.find('.')))) return p;
    return platform::findOnPath("llvm-profdata");
}

}  // namespace

int cmdPgo(Session& s, const BuildOptions& o, const std::vector<std::string>& command) {
    BuildOptions build = o;
    if (!build.config) build.config = "release";
    const std::string& cfg = *build.config;
    const auto error = [](const std::string& text) {
        diag::write(diag::Stream::Err, "error: " + text + "\n");
        return kUsage;
    };
    const auto resolved = model::resolveConfig(*s.manifest, cfg);
    if (!resolved) {
        s.report(resolved.error());
        return kUsage;
    }
    if (resolved->optimize == manifest::Optimize::None) return error(std::format("'{}' does not optimize; name a configuration that does with -c", cfg));

    s.recordProfile = true;
    auto p = prepare(s, cfg);
    if (!p) return kUsage;
    if (!p->toolchain->supportsPgo()) return error(std::format("`cmakeplus pgo` needs Clang, not {}", p->toolchain->describe()));
    const auto profdata = findProfdata(*p->toolchain);
    if (!profdata) return error(std::format("llvm-profdata was not found next to {} or on PATH", p->toolchain->packageBuildInfo().cxx));
    diag::info("pgo: building programs that record what runs");
    if (const int rc = cmdBuild(s, build); rc != kOk) return rc;

    const fs::path raw = s.root / "out" / cfg / "pgo" / "raw";
    std::error_code ec;
    fs::remove_all(raw, ec);
    fs::create_directories(raw, ec);
    platform::ProcessSpec run;
    run.exe = platform::fromUtf8(command.front());
    if (run.exe.has_parent_path()) run.exe = fs::absolute(run.exe);  // else found on PATH
    run.args.assign(command.begin() + 1, command.end());
    run.env = platform::currentEnvironment();
    std::erase_if(*run.env, [](const auto& v) { return v.first == "LLVM_PROFILE_FILE"; });
    // %4m: programs that run at once, or often, add to the same few files.
    run.env->emplace_back("LLVM_PROFILE_FILE", platform::toUtf8(fs::absolute(raw) / "%4m.profraw"));
    std::ranges::sort(*run.env);
    std::string shown;
    for (const auto& x : command) shown += (shown.empty() ? "" : " ") + x;
    diag::info("pgo: running {}", shown);
    const auto ran = platform::runProcess(run);
    if (!ran) {
        s.report(ran.error());
        return kUsage;
    }
    if (ran->exitCode != 0) return error(std::format("the command failed (exit code {}); no profile was written", ran->exitCode));

    platform::ProcessSpec merge;
    merge.exe = *profdata;
    const fs::path file = profileFile(s, cfg);
    merge.args = {"merge", "-o", platform::toUtf8(file)};
    for (const auto& f : fs::directory_iterator(raw, ec)) merge.args.push_back(platform::toUtf8(f.path()));
    if (merge.args.size() == 3) return error(std::format("the command ran no program that '{}' built, so there is no profile", cfg));
    std::ranges::sort(merge.args.begin() + 3, merge.args.end());
    merge.captureOutput = true;
    const auto merged = platform::runProcess(merge);
    if (!merged) {
        s.report(merged.error());
        return kInternal;
    }
    if (merged->exitCode != 0) {
        diag::write(diag::Stream::Err, merged->output);
        return error("llvm-profdata could not merge the profile");
    }
    fs::remove_all(raw, ec);

    s.recordProfile = false;
    diag::info("pgo: building with the profile");
    if (const int rc = cmdBuild(s, build); rc != kOk) return rc;
    diag::write(diag::Stream::Out, std::format("\nwrote {}: builds of '{}' now optimize what the command ran, and compile functions that never\n"
                                               "ran without optimization. Commit it, run this again now and then, or delete it to stop.\n",
                                               platform::toUtf8(file.filename()), cfg));
    return kOk;
}

}  // namespace cmakeplus::cli
