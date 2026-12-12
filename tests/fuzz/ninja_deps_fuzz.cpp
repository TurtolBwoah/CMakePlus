// Fuzz target: the .ninja_deps reader used by the input pre-pass, and the
// toolchain-capture parsers (vcvarsall `set` output, /showIncludes probe,
// cl banner), which read text produced by other programs, and the PE import
// reader used for DLL deployment.
#include <cmakeplus/exec/deploy.hpp>
#include <cmakeplus/exec/prepass.hpp>

#include "../../src/toolchain/detail/cache.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace cmakeplus;
    const std::string_view bytes(reinterpret_cast<const char*>(data), size);
    (void)exec::parseNinjaDeps(bytes);
    (void)exec::readPeImports(bytes);
    (void)toolchain::detail::parseSetOutput(bytes);
    (void)toolchain::detail::parseShowIncludesPrefix(bytes, "probe.h");
    (void)toolchain::detail::parseClVersion(bytes);
    return 0;
}
