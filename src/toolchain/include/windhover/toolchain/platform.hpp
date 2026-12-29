// The system a build is for: this machine, or another one that programs are
// cross-compiled for (`--platform android-arm64`).
#pragma once

#include <windhover/diag/error.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace windhover::toolchain {

enum class ObjectFormat : std::uint8_t { Elf, MachO, Coff, Wasm };

struct Platform {
    std::string name;  // "android-arm64"; empty: this machine
    // As [[when]] cfg names them: "linux", "macos", "ios", "android", "none", ... and
    // "x86_64", "aarch64", "arm", "riscv64", "wasm32", ...
    std::string os, arch;
    bool simulator = false;  // Apple's device simulators
    ObjectFormat format = ObjectFormat::Elf;
    // The command programs are started with (an emulator, node, adb); empty: directly.
    std::vector<std::string> runner{};
    bool runnable = true;  // false: programs cannot start here, and no runner is known

    [[nodiscard]] bool apple() const noexcept { return format == ObjectFormat::MachO; }
    // WebAssembly has none in the usual sense (as in CMake); nor do systems without a loader.
    [[nodiscard]] bool sharedLibraries() const noexcept { return format != ObjectFormat::Wasm && os != "none"; }
};

// [platform.<name>]: a system Windhover does not know, or changes to one it knows.
struct PlatformSettings {
    std::string target;      // triple, e.g. "aarch64-linux-gnu"
    std::string cc, cxx;     // names on PATH or absolute paths
    std::string sysroot;     // absolute
    std::string minVersion;  // Apple: deployment target; Android: API level
    std::vector<std::string> flags;        // for every compile and link
    std::vector<std::string> linkOptions;  // for every link
    std::vector<std::string> runner;

    friend bool operator==(const PlatformSettings&, const PlatformSettings&) = default;
};

// What a target triple says ("aarch64-linux-android24" -> android, aarch64). `runnable`
// and `runner` are not set by it.
[[nodiscard]] Platform platformOfTriple(std::string_view triple);

// The os and arch of a full platform name (platformName), or of `target` where
// [platform.<name>] gives one.
[[nodiscard]] Platform platformNamed(std::string_view name, std::string_view target);

// This machine's, as in Platform.
[[nodiscard]] std::string_view hostOs() noexcept;
[[nodiscard]] std::string_view hostArch() noexcept;

// The full name of a platform: "ios" -> "ios-arm64", "android-aarch64" -> "android-arm64".
// Empty for this machine ("native", "host" or its own name). A target triple stays as it is,
// and so does a name of [platform.<name>] (`custom`). E3010 for others.
[[nodiscard]] diag::Result<std::string> platformName(std::string_view name, const std::vector<std::string>& custom);

}  // namespace windhover::toolchain
