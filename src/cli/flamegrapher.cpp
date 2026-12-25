// `--flamegraph` writes .flamegraph files for Flamegrapher, an external viewer
// (https://github.com/TurtolBwoah/Flamergrapher). Before such a build, make
// sure it is installed, installing it in this terminal when the user agrees.
#include "cli.hpp"

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <chrono>
#include <format>
#include <iostream>
#include <string>
#include <thread>

namespace cmakeplus::cli {

namespace fs = std::filesystem;

namespace {

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

constexpr std::string_view kScripts = "https://raw.githubusercontent.com/TurtolBwoah/Flamergrapher/main/scripts/";

std::string installCommand() {
    if (kWindows)
        return std::format("powershell -NoProfile -ExecutionPolicy Bypass -Command \"irm {}install.ps1 | iex\"", kScripts);
    return std::format("curl -fsSL {}install.sh | sh", kScripts);
}

bool runInstaller() {
    platform::ProcessSpec spec;
    if (kWindows) {
        spec.exe = "powershell";
        spec.args = {"-NoProfile", "-ExecutionPolicy", "Bypass", "-Command",
                     std::format("irm {}install.ps1 | iex", kScripts)};
    } else {
        spec.exe = "/bin/sh";
        spec.args = {"-c", std::format("if command -v curl >/dev/null 2>&1; then curl -fsSL {0}install.sh; "
                                       "else wget -qO- {0}install.sh; fi | sh",
                                       kScripts)};
    }
    auto rc = platform::runInteractive(spec);
    if (!rc) {
        diag::info("flamegrapher: could not run the installer: {}", rc.error().message);
        return false;
    }
    return *rc == 0;
}

}  // namespace

std::optional<fs::path> findFlamegrapher() {
    if (auto p = platform::findOnPath("flamegrapher")) return p;
    // Freshly installed: the installers' default folders are not on this
    // process's PATH yet.
    std::vector<fs::path> candidates;
    if (kWindows) {
        if (auto local = platform::getEnv("LOCALAPPDATA"))
            candidates.push_back(platform::fromUtf8(*local) / "Programs" / "Flamegrapher" / "flamegrapher.exe");
        if (auto pf = platform::getEnv("ProgramFiles"))
            candidates.push_back(platform::fromUtf8(*pf) / "Flamegrapher" / "flamegrapher.exe");
    } else {
        if (auto home = platform::getEnv("HOME")) {
            candidates.push_back(platform::fromUtf8(*home) / ".local" / "bin" / "flamegrapher");
            candidates.push_back(platform::fromUtf8(*home) / "Applications" / "Flamegrapher.app" / "Contents" / "Resources" /
                                 "bin" / "flamegrapher");
        }
        candidates.emplace_back("/usr/local/bin/flamegrapher");
        candidates.emplace_back("/Applications/Flamegrapher.app/Contents/Resources/bin/flamegrapher");
    }
    if (auto bin = platform::getEnv("FLAMEGRAPHER_BIN_DIR"))
        candidates.insert(candidates.begin(), platform::fromUtf8(*bin) / (kWindows ? "flamegrapher.exe" : "flamegrapher"));
    for (const auto& c : candidates)
        if (platform::statFile(c).exists) return c;
    return std::nullopt;
}

int ensureFlamegrapher(bool install) {
    if (findFlamegrapher()) return kOk;
    const auto autoEnv = platform::getEnv("FLAMEGRAPHER_AUTO_INSTALL");
    install = install || (autoEnv && (*autoEnv == "1" || *autoEnv == "true" || *autoEnv == "yes"));
    if (!install) {
        if (!platform::stdinIsTerminal()) {
            diag::write(diag::Stream::Err,
                        std::format("error: --flamegraph needs Flamegrapher, which is not installed; not building.\n"
                                    "  install it with: {}\n"
                                    "  or pass --install-flamegrapher (or set FLAMEGRAPHER_AUTO_INSTALL=1) to install it first\n",
                                    installCommand()));
            return kUsage;
        }
        diag::write(diag::Stream::Err,
                    "--flamegraph writes a .flamegraph file for Flamegrapher, which is not installed.\n"
                    "Install Flamegrapher now? [Y/n] ");
        std::string answer;
        if (!std::getline(std::cin, answer)) answer = "n";
        const auto first = answer.find_first_not_of(" \t\r");
        const char c = first == std::string::npos ? 'y' : static_cast<char>(answer[first] | 0x20);
        if (c != 'y') {
            diag::write(diag::Stream::Err, std::format("Not building. Install it later with: {}\n", installCommand()));
            return kUsage;
        }
    }
    diag::info("installing Flamegrapher...");
    // GitHub answers 503 now and then, to the script or to the download inside it.
    bool installed = false;
    for (int attempt = 0; attempt < 3 && !installed; ++attempt) {
        if (attempt > 0) std::this_thread::sleep_for(std::chrono::seconds(3));
        installed = runInstaller() && findFlamegrapher();
    }
    if (!installed) {
        diag::write(diag::Stream::Err,
                    std::format("error: Flamegrapher could not be installed; not building.\n  try: {}\n", installCommand()));
        return kUsage;
    }
    diag::info("Flamegrapher installed");
    return kOk;
}

}  // namespace cmakeplus::cli
