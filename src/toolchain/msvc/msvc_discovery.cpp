// MSVC discovery (Doc 8 §8.1): developer prompt, else vswhere + a cached
// vcvarsall capture, then a /showIncludes probe and a fingerprint.
#include <windhover/toolchain/toolchain.hpp>

#include <windhover/diag/log.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include "../detail/cache.hpp"

#include <algorithm>
#include <format>
#include <set>

namespace windhover::toolchain::detail {

namespace {

namespace fs = std::filesystem;

#ifdef _WIN32
// Variables a compiler or linker process may need. Everything else from the
// user's shell is dropped, so stray CL/_CL_/LINK settings cannot leak into
// builds (Doc 5 §5.12).
const std::set<std::string, std::less<>> kKeepVars{
    "PATH", "INCLUDE", "LIB", "LIBPATH", "EXTERNAL_INCLUDE",
    "VCToolsInstallDir", "VCToolsVersion", "VCToolsRedistDir", "VCINSTALLDIR", "VSINSTALLDIR",
    "VisualStudioVersion", "WindowsSdkDir", "WindowsSDKVersion", "WindowsSdkBinPath",
    "WindowsSDKLibVersion", "WindowsSdkVerBinPath", "UCRTVersion", "UniversalCRTSdkDir",
    "Platform", "VSCMD_ARG_HOST_ARCH", "VSCMD_ARG_TGT_ARCH",
    "SystemRoot", "SystemDrive", "windir", "ComSpec", "PATHEXT", "TEMP", "TMP",
    "NUMBER_OF_PROCESSORS", "PROCESSOR_ARCHITECTURE", "OS"};

// Case-insensitive lookup (Windows environment names are case-insensitive).
std::optional<std::string> lookup(const std::vector<std::pair<std::string, std::string>>& env,
                                  std::string_view key) {
    const std::string k = fp::asciiLower(key);
    for (const auto& [n, v] : env)
        if (fp::asciiLower(n) == k) return v;
    return std::nullopt;
}

std::vector<std::pair<std::string, std::string>> filterEnv(
    const std::vector<std::pair<std::string, std::string>>& env) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& kv : env) {
        const bool keep = std::ranges::any_of(kKeepVars, [&](const std::string& k) {
            return fp::asciiLower(k) == fp::asciiLower(kv.first);
        });
        if (keep) out.push_back(kv);
    }
    std::ranges::sort(out);
    return out;
}

std::string stripTrailingSlash(std::string s) {
    while (!s.empty() && (s.back() == '\\' || s.back() == '/')) s.pop_back();
    return s;
}

std::vector<std::pair<std::string, std::string>> minimalEnvironment() {
    std::vector<std::pair<std::string, std::string>> env;
    for (const char* k : {"SystemRoot", "SystemDrive", "windir", "ComSpec", "PATHEXT", "TEMP", "TMP",
                          "ProgramFiles", "ProgramFiles(x86)", "ProgramW6432", "ProgramData",
                          "CommonProgramFiles", "CommonProgramFiles(x86)", "USERPROFILE",
                          "LOCALAPPDATA", "APPDATA", "NUMBER_OF_PROCESSORS", "PROCESSOR_ARCHITECTURE",
                          "OS", "USERNAME", "COMPUTERNAME"}) {
        if (auto v = platform::getEnv(k)) env.emplace_back(k, *v);
    }
    const std::string root = platform::getEnv("SystemRoot").value_or("C:\\Windows");
    // Without PowerShell: vcvarsall runs it only to set up Visual Studio's vcpkg, which takes up
    // to 20 s and leaves nothing that filterEnv keeps. captureVcvars puts the folder back.
    env.emplace_back("PATH", std::format("{0}\\System32;{0};{0}\\System32\\Wbem", root));
    return env;
}

diag::Result<std::string> findVsInstall() {
    const std::string pf86 = platform::getEnv("ProgramFiles(x86)").value_or("C:\\Program Files (x86)");
    const fs::path vswhere = platform::fromUtf8(pf86) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe";
    if (!fs::exists(vswhere))
        return diag::fail("E3002", std::format("vswhere.exe not found at '{}'", platform::toUtf8(vswhere)));
    platform::ProcessSpec spec;
    spec.exe = vswhere;
    spec.args = {"-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                 "-latest", "-property", "installationPath", "-utf8", "-nologo"};
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    std::string path = r->output;
    while (!path.empty() && (path.back() == '\n' || path.back() == '\r' || path.back() == ' ')) path.pop_back();
    if (r->exitCode != 0 || path.empty())
        return diag::fail("E3002", "no Visual Studio installation with the C++ x64 tools was found");
    // -latest returns one line; take the first in case of surprises.
    if (auto nl = path.find_first_of("\r\n"); nl != std::string::npos) path.resize(nl);
    return path;
}

diag::Result<std::vector<std::pair<std::string, std::string>>> captureVcvars(const fs::path& vcvarsall,
                                                                             const fs::path& workDir) {
    // cmd.exe does not use CRT quoting rules, so instead of a quoted /c string
    // we run a small batch file. `cmd /u` makes `set` print UTF-16LE, which
    // preserves non-ASCII paths regardless of the console code page.
    const fs::path bat = workDir / "capture-vcvars.bat";
    const std::string script = std::format(
        "@call \"{}\" x64 >nul 2>&1\r\n@if errorlevel 1 exit /b 1\r\n"
        "@set \"PATH=%PATH:\\System32\\Wbem=\\System32\\Wbem;{}\\System32\\WindowsPowerShell\\v1.0%\"\r\n@set\r\n",
        platform::toUtf8(vcvarsall.lexically_normal().make_preferred()),
        platform::getEnv("SystemRoot").value_or("C:\\Windows"));
    if (auto w = platform::atomicWrite(bat, script); !w) return std::unexpected(w.error());
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(platform::getEnv("ComSpec").value_or("C:\\Windows\\System32\\cmd.exe"));
    spec.args = {"/d", "/u", "/c", platform::toUtf8(fs::path(bat).make_preferred())};
    spec.env = minimalEnvironment();
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    std::error_code ec;
    fs::remove(bat, ec);
    if (!r) return std::unexpected(r.error());
    if (r->exitCode != 0)
        return diag::fail("E3003", std::format("vcvarsall.bat failed (exit code {})", r->exitCode));
    return parseSetOutput(utf16leToUtf8(r->output));
}

struct ProbeResult {
    std::string version;
    std::string prefix;
};

diag::Result<ProbeResult> probeCl(const std::string& cl, const std::vector<std::pair<std::string, std::string>>& env,
                                  const fs::path& workDir) {
    const fs::path dir = workDir / "probe";
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (auto w = platform::atomicWrite(dir / "windhover_probe.h", "#pragma once\n"); !w) return std::unexpected(w.error());
    if (auto w = platform::atomicWrite(dir / "windhover_probe.cpp", "#include \"windhover_probe.h\"\nint main() { return 0; }\n"); !w)
        return std::unexpected(w.error());
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(cl);
    // No /nologo: the banner carries the version.
    spec.args = {"/showIncludes", "/c", "windhover_probe.cpp", "/Fowindhover_probe.obj"};
    spec.env = env;
    spec.cwd = dir;
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    if (r->exitCode != 0)
        return diag::fail("E3004", std::format("the MSVC probe compile failed:\n{}", r->output));
    ProbeResult p;
    p.version = parseClVersion(r->output).value_or("");
    p.prefix = parseShowIncludesPrefix(r->output, "windhover_probe.h").value_or("Note: including file:");
    fs::remove_all(dir, ec);
    return p;
}

std::optional<MsvcInstall> fromRecord(const CacheRecord& rec) {
    const auto h = fp::Hash256::fromHex(rec.field("fingerprint"));
    if (!h) return std::nullopt;
    MsvcInstall mi;
    mi.clPath = rec.field("cl");
    mi.linkPath = rec.field("link");
    mi.libPath = rec.field("lib");
    mi.version = rec.field("version");
    mi.vcToolsVersion = rec.field("vctools");
    mi.windowsSdkVersion = rec.field("sdk");
    mi.installationPath = rec.field("install");
    mi.showIncludesPrefix = rec.field("prefix");
    mi.env = rec.env;
    mi.fingerprint = *h;
    return mi;
}
#endif

}  // namespace

diag::Result<MsvcInstall> discoverMsvcInstall(const DiscoveryRequest& req) {
#ifndef _WIN32
    (void)req;
    return diag::fail("E3001", "MSVC is only available on Windows");
#else
    const fs::path tcDir = req.stateDir / "toolchains";
    const fs::path cacheFile = tcDir / "msvc.txt";

    // 1. An already initialized developer prompt wins (Doc 8 §8.1, step 2).
    const auto current = platform::currentEnvironment();
    const auto devTools = lookup(current, "VCToolsInstallDir");
    const bool devPrompt = devTools && lookup(current, "INCLUDE") && lookup(current, "LIB");
    const std::string source = devPrompt ? "devprompt:" + *devTools : "vswhere";

    if (!req.refresh) {
        if (auto rec = loadCache(cacheFile); rec && rec->field("source") == source && stampsValid(*rec)) {
            if (auto mi = fromRecord(*rec)) {
                diag::debug("using cached MSVC discovery from {}", platform::toUtf8(cacheFile));
                return std::move(*mi);
            }
        }
    }

    // Shared by all of the user's projects (Doc 8 §8.1). Not for a developer
    // prompt, whose environment belongs to that one shell.
    std::optional<fs::path> sharedFile;
    if (auto dir = platform::userCacheDir(); dir && !devPrompt) sharedFile = *dir / "toolchains" / "msvc.txt";

    std::vector<std::pair<std::string, std::string>> env;
    std::string install;
    CacheRecord rec;
    if (devPrompt) {
        env = filterEnv(current);
        install = lookup(current, "VSINSTALLDIR").value_or("");
    } else {
        auto vs = findVsInstall();
        if (!vs) return std::unexpected(vs.error());
        install = *vs;
        // vswhere has just run, so a newer Visual Studio is noticed here.
        if (auto shared = sharedFile && !req.refresh ? loadCache(*sharedFile) : std::nullopt;
            shared && shared->field("install") == install && stampsValid(*shared)) {
            for (auto& [k, v] : shared->env)  // the temp folder may be another shell's
                if (const auto l = fp::asciiLower(k); l == "temp" || l == "tmp") v = platform::getEnv(k).value_or(v);
            if (auto mi = fromRecord(*shared)) {
                diag::debug("using the shared MSVC discovery from {}", platform::toUtf8(*sharedFile));
                if (auto w = storeCache(cacheFile, *shared); !w)
                    diag::debug("toolchain cache not written: {}", w.error().message);
                return std::move(*mi);
            }
        }
        const fs::path vcvarsall = platform::fromUtf8(install) / "VC" / "Auxiliary" / "Build" / "vcvarsall.bat";
        if (!fs::exists(vcvarsall))
            return diag::fail("E3002", std::format("'{}' does not exist", platform::toUtf8(vcvarsall)));
        diag::info("capturing the MSVC environment (once per toolchain change)...");
        auto captured = captureVcvars(vcvarsall, tcDir);
        if (!captured) return std::unexpected(captured.error());
        env = filterEnv(*captured);
        if (auto s = stamp(vcvarsall)) rec.stamps.push_back(*s);
        const fs::path defaultVer = platform::fromUtf8(install) / "VC" / "Auxiliary" / "Build" /
                                    "Microsoft.VCToolsVersion.default.txt";
        if (auto s = stamp(defaultVer)) rec.stamps.push_back(*s);
        // Optional components with a PATH entry, such as the bundled clang-cl, add a folder here.
        if (auto s = stamp(platform::fromUtf8(install) / "VC" / "Tools")) rec.stamps.push_back(*s);
        // vcvarsall picks the newest Windows SDK: the folder changes when one is added or removed.
        if (auto sdk = lookup(env, "WindowsSdkDir"))
            if (auto s = stamp(platform::fromUtf8(*sdk) / "Include")) rec.stamps.push_back(*s);
    }

    const auto toolsDir = lookup(env, "VCToolsInstallDir");
    if (!toolsDir) return diag::fail("E3003", "the MSVC environment does not define VCToolsInstallDir");
    const fs::path binDir = platform::fromUtf8(stripTrailingSlash(*toolsDir)) / "bin" / "Hostx64" / "x64";
    MsvcInstall mi;
    mi.clPath = platform::toUtf8((binDir / "cl.exe").make_preferred());
    mi.linkPath = platform::toUtf8((binDir / "link.exe").make_preferred());
    mi.libPath = platform::toUtf8((binDir / "lib.exe").make_preferred());
    // generic_u8string gave forward slashes; tools are happy with either, but keep native.
    std::ranges::replace(mi.clPath, '/', '\\');
    std::ranges::replace(mi.linkPath, '/', '\\');
    std::ranges::replace(mi.libPath, '/', '\\');
    mi.vcToolsVersion = lookup(env, "VCToolsVersion").value_or("");
    mi.windowsSdkVersion = stripTrailingSlash(lookup(env, "WindowsSDKVersion").value_or(""));
    mi.installationPath = install;
    mi.env = env;
    if (!fs::exists(platform::fromUtf8(mi.clPath)))
        return diag::fail("E3003", std::format("cl.exe not found at '{}'", mi.clPath));

    auto probe = probeCl(mi.clPath, env, tcDir);
    if (!probe) return std::unexpected(probe.error());
    mi.version = probe->version;
    mi.showIncludesPrefix = probe->prefix;

    // Fingerprint: compiler front/back ends, linker, librarian + version + environment.
    std::vector<std::string> files;
    for (const char* f : {"cl.exe", "c1.dll", "c1xx.dll", "c2.dll", "link.exe", "lib.exe", "mspdbcore.dll"}) {
        const fs::path p = binDir / f;
        if (fs::exists(p)) {
            files.push_back(platform::toUtf8(p));
            if (auto s = stamp(p)) rec.stamps.push_back(*s);
        }
    }
    std::vector<std::pair<std::string, std::string>> extra{{"version", mi.version},
                                                           {"sdk", mi.windowsSdkVersion}};
    for (const auto& [k, v] : env)
        if (k != "TEMP" && k != "TMP") extra.emplace_back("env:" + k, v);
    auto fph = fingerprintFiles(files, extra);
    if (!fph) return std::unexpected(fph.error());
    mi.fingerprint = *fph;

    rec.fields = {{"source", source},  {"cl", mi.clPath},
                  {"link", mi.linkPath}, {"lib", mi.libPath},
                  {"version", mi.version}, {"vctools", mi.vcToolsVersion},
                  {"sdk", mi.windowsSdkVersion}, {"install", mi.installationPath},
                  {"prefix", mi.showIncludesPrefix}, {"fingerprint", fph->hex()}};
    rec.env = env;
    if (auto w = storeCache(cacheFile, rec); !w)
        diag::debug("toolchain cache not written: {}", w.error().message);
    if (sharedFile)
        if (auto w = storeCache(*sharedFile, rec); !w)
            diag::debug("shared toolchain cache not written: {}", w.error().message);
    return mi;
#endif
}

diag::Result<std::unique_ptr<Toolchain>> discoverMsvc(const DiscoveryRequest& req) {
    auto mi = discoverMsvcInstall(req);
    if (!mi) return std::unexpected(mi.error());
    return makeMsvc(std::move(*mi));
}

std::optional<std::string> parseClangVersion(std::string_view output) {
    // "clang version 19.1.5" (LLVM) or "... clang version 17.0.3 (...)" (vendor builds).
    const auto at = output.find("clang version ");
    if (at == std::string_view::npos) return std::nullopt;
    auto line = output.substr(at + 14);
    if (auto nl = line.find_first_of("\r\n"); nl != std::string_view::npos) line = line.substr(0, nl);
    return parseClVersion(line);
}

diag::Result<std::unique_ptr<Toolchain>> discoverClangCl(const DiscoveryRequest& req, const fs::path* tunedBin) {
#ifndef _WIN32
    (void)req;
    (void)tunedBin;
    return diag::fail("E3001", "clang-cl is only supported on Windows (it needs the MSVC headers and libraries)");
#else
    if (tunedBin && !fs::exists(*tunedBin / "clang-cl.exe"))
        return diag::fail("E3001", std::format("Windhover Clang is not installed in {} (run `wind toolchain install`)",
                                               platform::toUtf8(tunedBin->parent_path())));
    // clang-cl compiles against the MSVC environment, so that comes first.
    auto msvc = discoverMsvcInstall(req);
    if (!msvc) return std::unexpected(msvc.error());

    // clang-cl.exe: on the MSVC environment's PATH (vcvars adds VS's bundled
    // LLVM), then on ours, then the LLVM installer's default location.
    // tunedBin (Windhover Clang): only the clang-cl in that folder.
    std::optional<fs::path> clangCl;
    if (tunedBin) {
        clangCl = *tunedBin / "clang-cl.exe";
    } else if (auto path = lookup(msvc->env, "PATH")) {
        std::string_view rest = *path;
        while (!clangCl && !rest.empty()) {
            const auto semi = rest.find(';');
            const std::string dir(rest.substr(0, semi));
            rest = semi == std::string_view::npos ? std::string_view{} : rest.substr(semi + 1);
            if (!dir.empty() && fs::exists(platform::fromUtf8(dir) / "clang-cl.exe"))
                clangCl = platform::fromUtf8(dir) / "clang-cl.exe";
        }
    }
    if (!clangCl) clangCl = platform::findOnPath("clang-cl");
    if (!clangCl) {
        const fs::path llvm = platform::fromUtf8(platform::getEnv("ProgramFiles").value_or("C:\\Program Files")) /
                              "LLVM" / "bin" / "clang-cl.exe";
        if (fs::exists(llvm)) clangCl = llvm;
    }
    if (!clangCl)
        return diag::fail("E3001", "clang-cl.exe was not found (install the \"C++ Clang tools for Windows\" "
                                   "Visual Studio component, or LLVM)");
    const fs::path binDir = clangCl->parent_path();
    ClangClInstall ci;
    ci.clangClPath = platform::toUtf8(clangCl->lexically_normal().make_preferred());
    const fs::path lld = binDir / "lld-link.exe", llvmLib = binDir / "llvm-lib.exe";
    ci.lldLink = fs::exists(lld);
    ci.linkerPath = ci.lldLink ? platform::toUtf8(lld.lexically_normal().make_preferred()) : msvc->linkPath;
    ci.archiverPath = fs::exists(llvmLib) ? platform::toUtf8(llvmLib.lexically_normal().make_preferred()) : msvc->libPath;

    const fs::path cacheFile = req.stateDir / "toolchains" / (tunedBin ? "windhover-clang.txt" : "clang-cl.txt");
    const auto sharedFile = [&] {
        return sharedCacheFile(cacheFile, {ci.clangClPath, ci.linkerPath, ci.archiverPath, msvc->fingerprint.hex()});
    };
    if (!req.refresh && !fs::exists(cacheFile)) copyShared(sharedFile(), cacheFile);
    if (!req.refresh) {
        if (auto rec = loadCache(cacheFile); rec && stampsValid(*rec) && rec->field("clang-cl") == ci.clangClPath &&
                                             rec->field("msvc") == msvc->fingerprint.hex()) {
            if (auto h = fp::Hash256::fromHex(rec->field("fingerprint"))) {
                ci.version = rec->field("version");
                ci.fingerprint = *h;
                ci.msvc = std::move(*msvc);
                return makeClangCl(std::move(ci));
            }
        }
    }
    platform::ProcessSpec spec;
    spec.exe = *clangCl;
    spec.args = {"--version"};
    spec.env = msvc->env;
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    if (r->exitCode != 0) return diag::fail("E3004", std::format("'{} --version' failed:\n{}", ci.clangClPath, r->output));
    ci.version = parseClangVersion(r->output).value_or("");

    CacheRecord rec;
    std::vector<std::string> files{ci.clangClPath, ci.linkerPath, ci.archiverPath};
    for (const auto& f : files)
        if (auto s = stamp(platform::fromUtf8(f))) rec.stamps.push_back(*s);
    auto fph = fingerprintFiles(files, {{"version", ci.version}, {"msvc", msvc->fingerprint.hex()}});
    if (!fph) return std::unexpected(fph.error());
    ci.fingerprint = *fph;
    rec.fields = {{"clang-cl", ci.clangClPath}, {"msvc", msvc->fingerprint.hex()}, {"version", ci.version},
                  {"fingerprint", fph->hex()}};
    if (auto w = storeCache(cacheFile, rec); !w) diag::debug("toolchain cache not written: {}", w.error().message);
    if (const auto file = sharedFile())
        if (auto w = storeCache(*file, rec); !w) diag::debug("shared toolchain cache not written: {}", w.error().message);
    ci.msvc = std::move(*msvc);
    return makeClangCl(std::move(ci));
#endif
}

}  // namespace windhover::toolchain::detail
