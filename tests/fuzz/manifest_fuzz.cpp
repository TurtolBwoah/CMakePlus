// Fuzz target: the manifest parser must never crash, hang or throw, whatever
// the bytes (Doc 12 M2: fuzzing for manifest and depfile parsers).
#include <cmakeplus/manifest/manifest.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace cmakeplus;
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    diag::Diagnostics d;
    auto m = manifest::parse(text, "cmakeplus.toml", d);
    // A manifest that parses must also survive the per-config passes.
    if (m) {
        manifest::CfgContext ctx{"windows", "x86_64", "debug", "msvc", true};
        for (const auto& t : m->targets) (void)manifest::applyWhens(t, ctx);
    }
    return 0;
}
