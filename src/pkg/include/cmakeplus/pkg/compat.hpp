// Compatibility checks between the project and prebuilt dependency libraries
// (Doc 9 §9.8): the C runtime, _ITERATOR_DEBUG_LEVEL and machine type that
// MSVC records in each object of a static library, read before linking so
// that LNK2038/LNK1112 become early, explained errors.
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::pkg {

struct LibInfo {
    std::vector<std::string> runtimes;     // RuntimeLibrary values, e.g. "MDd_DynamicDebug" (sorted, unique)
    std::vector<std::string> iteratorDebugLevels;  // _ITERATOR_DEBUG_LEVEL values ("0", "2")
    std::vector<std::uint16_t> machines;   // COFF machine types of the members (sorted, unique)
    bool ltcg = false;                     // has /GL (link-time code generation) objects
    bool importOnly = false;               // an import library: no code objects
    friend bool operator==(const LibInfo&, const LibInfo&) = default;
};

// Reads a COFF archive (.lib) or a single COFF object. E3200 if malformed.
[[nodiscard]] diag::Result<LibInfo> readLibInfo(std::string_view bytes);

// The /FAILIFMISMATCH values of a .drectve section's text.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> failIfMismatch(std::string_view drectve);

// readLibInfo for a file, cached in `cacheFile` by path, size and mtime.
[[nodiscard]] diag::Result<LibInfo> libInfo(const std::filesystem::path& lib, const std::filesystem::path& cacheFile);

// MSVC's RuntimeLibrary names: "MD_DynamicRelease", "MDd_DynamicDebug",
// "MT_StaticRelease", "MTd_StaticDebug".
[[nodiscard]] std::string_view runtimeLibraryName(bool staticCrt, bool debug) noexcept;

// COFF machine type for a vcpkg architecture ("x64" -> 0x8664).
[[nodiscard]] std::uint16_t machineFor(std::string_view arch) noexcept;

}  // namespace cmakeplus::pkg
