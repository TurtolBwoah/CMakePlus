// Private: finding the compilers and SDKs of platforms.
#pragma once

#include <cmakeplus/toolchain/platform.hpp>

#include <string>
#include <vector>

namespace cmakeplus::toolchain::detail {

struct PlatformTools {
    std::string cxx, cc, ar;             // absolute; ar empty: the compiler's own
    std::string triple;                  // empty: what the compiler says
    std::vector<std::string> flags;      // for every compile and link
    std::vector<std::string> linkFlags;  // for every link
    std::string sdk, sdkVersion;         // the NDK, SDK or sysroot
    std::string minVersion;
    std::vector<std::string> stamps;     // files that tell when the SDK changes
};

[[nodiscard]] diag::Result<PlatformTools> findPlatformTools(const std::string& name, const PlatformSettings& s,
                                                            const std::vector<std::string>& prefer);

// Xcode's compiler for this Mac.
[[nodiscard]] diag::Result<PlatformTools> findNativeAppleTools();

// Whether and how programs for `p` start on this machine.
void setRunner(Platform& p, const PlatformTools& t, const PlatformSettings& s);

// "aarch64-linux-gnu-g++-14" -> "aarch64-linux-gnu-gcc-14".
[[nodiscard]] std::string cCompilerFor(const std::string& cxx);

// Everything the search depends on, as text.
[[nodiscard]] std::string platformRequest(const std::string& name, const PlatformSettings& s, const std::vector<std::string>& prefer);

}  // namespace cmakeplus::toolchain::detail
