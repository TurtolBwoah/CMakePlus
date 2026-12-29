// Windhover Clang (tools/clang-fork): the tuned Clang build Windhover prefers by
// default. `wind toolchain install` downloads it; a build that would use
// it while it is missing offers to install it first, and asks once more
// before the user goes without it.
#include "cli.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/fp/hash.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <format>
#include <iostream>
#include <string>

namespace windhover::cli {

namespace fs = std::filesystem;

namespace {

// SHA-256 of the published archive; WINDHOVER_CLANG_SHA256 overrides it.
// Speeds are measured in tools/clang-fork/README.md.
#ifdef _WIN32
constexpr std::string_view kUrl =
    "https://github.com/TurtolBwoah/Windhover/releases/download/clang-{0}/cmakeplus-clang-{0}-windows-x64.zip";
constexpr std::string_view kSha256 = "930c7f73bdbd55d87e6d88b94058f4f97baff2e712f99e988716ddffd3abce09";
constexpr std::string_view kSize = "59 MB";
constexpr std::string_view kSpeedup = "about 20% faster than the official LLVM release";
constexpr std::string_view kCompiler = "clang-cl.exe";
#else
constexpr std::string_view kUrl =
    "https://github.com/TurtolBwoah/Windhover/releases/download/clang-{0}/kestrel-clang-{0}-linux-x64.tar.xz";
constexpr std::string_view kSha256 = "4b285b9fae3403b61242891b360eeeef861d204aa4844e9d96d80d53df12d183";
constexpr std::string_view kSize = "65 MB";
constexpr std::string_view kSpeedup = "about twice as fast as GCC and 30% faster than a plain Clang build";
constexpr std::string_view kCompiler = "clang++";
#endif

bool installed(const fs::path& dir) { return platform::statFile(dir / "bin" / kCompiler).exists; }

// Windows: System32's tar is bsdtar, which unpacks zip files (Git's GNU tar,
// often first on PATH, cannot).
std::optional<fs::path> findTar() {
#ifdef _WIN32
    if (auto root = platform::getEnv("SystemRoot")) {
        const auto t = platform::fromUtf8(*root) / "System32" / "tar.exe";
        if (platform::statFile(t).exists) return t;
    }
    return std::nullopt;
#else
    return platform::findOnPath("tar");
#endif
}

fs::path declinedStamp(const fs::path& dir) { return dir.parent_path() / "declined"; }

bool envOn(const char* name) {
    const auto v = platform::getEnv(name);
    return v && (*v == "1" || *v == "true" || *v == "yes");
}

// Reads a y/n answer; an empty line means `dflt`.
bool ask(std::string_view question, bool dflt) {
    diag::write(diag::Stream::Err, std::format("{} [{}] ", question, dflt ? "Y/n" : "y/N"));
    std::string answer;
    if (!std::getline(std::cin, answer)) return false;
    const auto first = answer.find_first_not_of(" \t\r");
    if (first == std::string::npos) return dflt;
    return (answer[first] | 0x20) == 'y';
}

int run(const fs::path& exe, std::vector<std::string> args) {
    platform::ProcessSpec spec;
    spec.exe = exe;
    spec.args = std::move(args);
    auto rc = platform::runInteractive(spec);
    if (!rc) {
        diag::info("could not run {}: {}", platform::toUtf8(exe), rc.error().message);
        return -1;
    }
    return *rc;
}

}  // namespace

int installTunedClang(bool force) {
    if (!toolchain::tunedClangOffered()) {
        diag::write(diag::Stream::Err, "error: Windhover Clang is only published for Linux x64 and Windows x64\n");
        return kUsage;
    }
    const auto dir = toolchain::tunedClangDir();
    if (!dir) {
        diag::write(diag::Stream::Err, "error: no home folder to install Windhover Clang in (set WINDHOVER_CLANG_DIR)\n");
        return kUsage;
    }
    std::error_code ec;
    if (installed(*dir) && !force) {
        diag::info("Windhover Clang {} is already installed in {}", toolchain::kTunedClangVersion, platform::toUtf8(*dir));
        fs::remove(declinedStamp(*dir), ec);
        return kOk;
    }
    const std::string url = platform::getEnv("WINDHOVER_CLANG_URL").value_or(
        std::vformat(kUrl, std::make_format_args(toolchain::kTunedClangVersion)));
    const std::string want = platform::getEnv("WINDHOVER_CLANG_SHA256").value_or(std::string(kSha256));
    if (want.empty()) {
        diag::write(diag::Stream::Err, "error: this windhover has no checksum for a Windhover Clang download "
                                       "(set WINDHOVER_CLANG_URL and WINDHOVER_CLANG_SHA256)\n");
        return kUsage;
    }
    const auto curl = platform::findOnPath("curl");
    const auto tar = findTar();
    if (!curl || !tar) {
        diag::write(diag::Stream::Err, "error: installing Windhover Clang needs the curl and tar programs\n");
        return kUsage;
    }

    const fs::path tmp = fs::path(dir->string() + ".partial");
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp / "x", ec);
    const fs::path archive = tmp / "clang-archive";  // tar -xf detects .tar.xz or .zip from the content
    diag::info("downloading Windhover Clang {} from {}", toolchain::kTunedClangVersion, url);
    if (run(*curl, {"-fL", "--retry", "3", "--progress-bar", "-o", platform::toUtf8(archive), url}) != 0) {
        diag::write(diag::Stream::Err, "error: the Windhover Clang download failed\n");
        fs::remove_all(tmp, ec);
        return kUsage;
    }
    auto bytes = platform::readFile(archive);
    if (!bytes || fp::sha256(*bytes).hex() != want) {
        diag::write(diag::Stream::Err, std::format("error: the Windhover Clang download does not match its checksum "
                                                   "(expected sha256 {}); nothing installed\n", want));
        fs::remove_all(tmp, ec);
        return kUsage;
    }
    bytes = {};
    if (run(*tar, {"-xf", platform::toUtf8(archive), "-C", platform::toUtf8(tmp / "x"), "--strip-components=1"}) != 0 ||
        !installed(tmp / "x")) {
        diag::write(diag::Stream::Err, "error: the Windhover Clang archive could not be unpacked; nothing installed\n");
        fs::remove_all(tmp, ec);
        return kUsage;
    }
    fs::remove_all(*dir, ec);
    fs::create_directories(dir->parent_path(), ec);
    fs::rename(tmp / "x", *dir, ec);
    fs::remove_all(tmp, ec);
    if (ec || !installed(*dir)) {
        diag::write(diag::Stream::Err, std::format("error: could not move Windhover Clang into {}: {}\n",
                                                   platform::toUtf8(*dir), ec.message()));
        return kInternal;
    }
    fs::remove(declinedStamp(*dir), ec);
    diag::info("Windhover Clang {} installed in {}", toolchain::kTunedClangVersion, platform::toUtf8(*dir));
    return kOk;
}

void offerTunedClang(const std::vector<std::string>& prefer) {
    if (!toolchain::tunedClangOffered()) return;
    const auto order = toolchain::discoveryOrder(prefer);
    if (order.empty() || order.front() != "windhover-clang") return;  // the user chose other compilers
    const auto dir = toolchain::tunedClangDir();
    if (!dir || installed(*dir) || platform::statFile(declinedStamp(*dir)).exists) return;
    if (envOn("WINDHOVER_CLANG_AUTO_INSTALL")) {
        (void)installTunedClang(false);
        return;
    }
    if (!platform::stdinIsTerminal()) {
        // Quiet in scripts and CI, so their output does not change.
        diag::verbose("Windhover Clang (builds {}) is not installed, so the system compiler is used; "
                   "`wind toolchain install` adds it",
                   kSpeedup);
        return;
    }
    diag::write(diag::Stream::Err,
                std::format("Windhover builds with Windhover Clang by default: a tuned build of Clang {} that compiles {}, "
                            "and produces the same code. It is not installed yet (a {} download).\n",
                            toolchain::kTunedClangVersion, kSpeedup, kSize));
    if (ask("Install Windhover Clang now?", true) ||
        !ask("Are you sure you don't want to include Windhover Clang? It is heavily recommended. Build without it?", false)) {
        if (installTunedClang(false) != kOk) diag::info("building with the system compiler instead");
        return;
    }
    std::error_code ec;
    fs::create_directories(dir->parent_path(), ec);
    (void)platform::writeIfChanged(declinedStamp(*dir), "declined\n");
    diag::info("building with the system compiler; install Windhover Clang later with `wind toolchain install`");
}

}  // namespace windhover::cli
