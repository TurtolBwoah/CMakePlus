// `cmakeplus cache [stats|gc|clear]`: CMake+'s own cache (Doc 7).
#include "cli.hpp"

#include <cmakeplus/cache/cache.hpp>
#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <format>

namespace cmakeplus::cli {

int cmdCache(Session& s, const std::vector<std::string>& args) {
    const std::string action = args.empty() ? "stats" : args.front();
    if (args.size() > 1 || (action != "stats" && action != "gc" && action != "clear")) {
        diag::write(diag::Stream::Err, "usage: cmakeplus cache [stats|gc|clear]\n");
        return kUsage;
    }
    const auto root = cache::defaultRoot();
    if (!root) {
        s.report(diag::makeError("E7001", "no cache folder: set CMAKEPLUS_CACHE_DIR"));
        return kUsage;
    }
    cache::Store store(*root);
    auto mib = [](std::uint64_t b) { return std::format("{:.1f} MiB", static_cast<double>(b) / (1 << 20)); };
    if (action == "clear") {
        if (auto r = store.clear(); !r) {
            s.report(r.error());
            return kInternal;
        }
        diag::info("cleared {}", platform::toUtf8(*root));
        return kOk;
    }
    if (action == "gc") {
        const auto r = store.gc(cache::quotaBytes());
        diag::info("cache: {} -> {} (removed {} entries, {} blobs)", mib(r.bytesBefore), mib(r.bytesAfter),
                   r.entriesRemoved, r.blobsRemoved);
        return kOk;
    }
    const auto u = store.usage();
    diag::write(diag::Stream::Out,
                std::format("folder:     {}\nsize:       {} of {}\nresults:    {}\nmanifests:  {}\nblobs:      {}\n",
                            platform::toUtf8(*root), mib(u.bytes), mib(cache::quotaBytes()), u.actions, u.manifests,
                            u.blobs));
    if (const auto q = store.quarantined(); !q.empty()) {
        diag::write(diag::Stream::Out,
                    "\nNot cached after a verification mismatch (a cached output differed from a fresh build;\n"
                    "please report it with the two copies; `cmakeplus cache clear` turns caching back on):\n");
        for (const auto& e : q)
            diag::write(diag::Stream::Out, std::format("  {}  first seen on {}\n    copies: {}\n", e.ruleClass, e.output,
                                                       platform::toUtf8(e.dir)));
    }
    return kOk;
}

}  // namespace cmakeplus::cli
