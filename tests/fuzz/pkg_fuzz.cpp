// Fuzz target: the JSON reader, usage-file blocks, File API fragments and the
// probe cache format (Doc 9 §9.6), and the COFF archive reader (§9.8).
#include <cstdlib>
#include <cmakeplus/pkg/compat.hpp>
#include <cmakeplus/pkg/json.hpp>
#include <cmakeplus/pkg/probe.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace cmakeplus;
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    if (auto v = pkg::json::parse(text)) {
        (void)v->str("name");
        for (const auto& item : v->items()) (void)item.get("x");
    }
    (void)pkg::parseUsageBlocks(text);
    (void)pkg::splitFragment(text);
    (void)pkg::readLibInfo(text);
    (void)pkg::failIfMismatch(text);
    // The cache format round-trips.
    if (auto s = pkg::deserialize(text)) {
        auto again = pkg::deserialize(pkg::serialize(*s));
        if (!again || pkg::serialize(*again) != pkg::serialize(*s)) std::abort();
    }
    return 0;
}
