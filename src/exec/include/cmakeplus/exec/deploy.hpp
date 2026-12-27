// Runtime DLL deployment (Doc 9 §9.6.1): after a link, copy the DLLs an
// executable or DLL imports, transitively, from the package `bin` folders
// next to it. Imports are read from the PE import tables natively.
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::exec {

using diag::Result;

struct PeImports {
    std::uint16_t machine = 0;      // IMAGE_FILE_MACHINE_* (0x8664 x64, 0xAA64 arm64, 0x14c x86)
    std::vector<std::string> dlls;  // import and delay-load DLL names, in table order
};

// Parses a PE image (EXE or DLL). E4101 if it is not a well-formed PE file.
[[nodiscard]] Result<PeImports> readPeImports(std::string_view bytes);

struct DeployResult {
    std::vector<std::string> deployed;  // absolute source paths of the DLLs copied or already current
    std::vector<std::string> copied;    // the subset that was (re)written
};

// The `__deploy-dlls` wrapper: scans `image`, finds each imported DLL in
// `searchDirs` (first match, names compared case-insensitively), copies it
// next to `image` unless an identical file is already there, and repeats for
// the deployed DLLs. Imports found nowhere (system DLLs) are left to the
// loader. Writes `stamp` (the list of deployed DLLs, only if it changed) and a
// Makefile-style `depfile` naming the source DLLs.
[[nodiscard]] Result<DeployResult> deployDlls(const std::string& image, const std::vector<std::string>& searchDirs,
                                              const std::string& stamp, const std::string& depfile);

// Component builds (Doc 19 P8): the exported interface of an ELF64 shared
// library, the defined global and weak dynamic symbols with their type and
// size, sorted, one per line. nullopt if `image` is not little-endian ELF64.
// `undefined`: gets the names it needs from elsewhere.
[[nodiscard]] std::optional<std::string> elfInterface(std::string_view image, std::vector<std::string>* undefined = nullptr);

// `cmakeplus __elf-interface <so> <out>`: writes the interface of `so` (or,
// for an image it cannot read, its hash) to `out`, only when it changed.
[[nodiscard]] Result<void> writeElfInterface(const std::string& so, const std::string& out);

}  // namespace cmakeplus::exec
