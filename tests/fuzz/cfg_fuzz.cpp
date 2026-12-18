// Fuzz target: cfg expressions, generate placeholders and glob matching.
#include <cstdlib>
#include <cmakeplus/manifest/cfg.hpp>
#include <cmakeplus/manifest/manifest.hpp>
#include <cmakeplus/model/glob.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace cmakeplus;
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    if (auto e = manifest::parseCfg(text, {})) {
        manifest::CfgContext ctx{"linux", "x86_64", "release", "gcc", false};
        (void)manifest::evalCfg(*e, ctx);
        // Canonical text parses back to the same canonical text.
        auto again = manifest::parseCfg(manifest::toString(*e), {});
        if (!again || manifest::toString(*again) != manifest::toString(*e)) std::abort();
    }
    (void)manifest::findPlaceholders(text);
    // Split into pattern and path at the first newline.
    const auto nl = text.find('\n');
    if (nl != std::string_view::npos) {
        (void)model::globMatch(text.substr(0, nl), text.substr(nl + 1), false);
        (void)model::globMatch(text.substr(0, nl), text.substr(nl + 1), true);
    }
    return 0;
}
