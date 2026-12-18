// Fuzz target: the .ninja_deps reader used by the input pre-pass, and the
// toolchain-capture parsers (vcvarsall `set` output, /showIncludes probe,
// cl banner), which read text produced by other programs, and the PE import
// reader used for DLL deployment, and the `ninja -n -d explain` / `-t deps`
// output parsers behind `cmakeplus explain`, and the .ninja_log reader of
// the profiler.
#include <cstdlib>
#include <cmakeplus/exec/deploy.hpp>
#include <cmakeplus/exec/explain.hpp>
#include <cmakeplus/exec/prepass.hpp>
#include <cmakeplus/profile/profile.hpp>

#include "../../src/toolchain/detail/cache.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace cmakeplus;
    const std::string_view bytes(reinterpret_cast<const char*>(data), size);
    (void)exec::parseNinjaDeps(bytes);
    (void)exec::readPeImports(bytes);
    (void)exec::parseDryRun(bytes);
    (void)exec::parseDeps(bytes);
    (void)exec::parseFailures(bytes);
    (void)profile::latestPerOutput(profile::parseNinjaLog(bytes));
    (void)profile::lastRun(bytes, size / 2);
    (void)profile::lastRun(bytes);
    (void)profile::angleIncludes(bytes);
    if (auto t = profile::parseTimeTrace(bytes)) {
        std::map<std::uint32_t, profile::CompileTrace> m{{0, *t}};
        (void)profile::headerReport(profile::headerCosts(m), 1, t->totalUs, "/src", 5);
        for (const auto& inc : t->includes)
            if (inc.parent >= 0 && static_cast<std::size_t>(inc.parent) >= t->includes.size()) std::abort();
    }
    (void)toolchain::detail::parseSetOutput(bytes);
    (void)toolchain::detail::parseShowIncludesPrefix(bytes, "probe.h");
    (void)toolchain::detail::parseClVersion(bytes);
    return 0;
}
