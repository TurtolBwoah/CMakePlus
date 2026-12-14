// Fuzz target: the formats the cache and the graph store read back from disk
// or the network (Doc 7, Doc 3 §3.5): action results, compile manifests,
// remote ActionResult protobufs, depfiles, /showIncludes output, cache spec
// files, size strings, cache URLs and graph.bin. Each entry format must
// round-trip once it decodes.
#include <cmakeplus/cache/cache.hpp>
#include <cmakeplus/cache/remote.hpp>
#include <cmakeplus/exec/ninja.hpp>
#include <cmakeplus/fp/hash.hpp>
#include <cmakeplus/graph/graph.hpp>
#include <cmakeplus/platform/http.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace cmakeplus;
    const std::string_view bytes(reinterpret_cast<const char*>(data), size);
    // Blob files: any bytes decode or are refused; encode/decode round-trips.
    if (auto b = cache::decodeBlob(bytes)) {
        if (cache::decodeBlob(cache::encodeBlob(*b)) != *b) __builtin_trap();
    }
    if (cache::decodeBlob(cache::encodeBlob(bytes)) != std::string(bytes)) __builtin_trap();
    if (auto r = cache::decodeActionResult(bytes)) {
        auto again = cache::decodeActionResult(cache::encode(*r));
        if (!again || *again != *r) __builtin_trap();
    }
    if (auto m = cache::decodeManifest(bytes)) {
        auto again = cache::decodeManifest(cache::encode(*m));
        if (!again || *again != *m) __builtin_trap();
    }
    if (auto p = cache::decodeProto(bytes)) {
        auto again = cache::decodeProto(cache::encodeProto(*p));
        if (!again || *again != *p) __builtin_trap();
    }
    (void)cache::parseDepfile(bytes);
    std::string rest;
    (void)cache::parseShowIncludes(bytes, "Note: including file:", &rest);
    (void)cache::parseSize(bytes);
    (void)platform::parseUrl(bytes);
    exec::CachedRun run;
    (void)exec::readCacheSpec(bytes, run);
    // graph.bin ends in a checksum that random bytes never match: the input
    // is the body, and the checksum is appended so the body reader is reached.
    std::string framed(bytes);
    const fp::Hash256 sum = fp::hashBytes(framed);
    framed.append(reinterpret_cast<const char*>(sum.bytes.data()), sum.bytes.size());
    fp::Hash256 key{};
    if (auto g = graph::Graph::deserialize(framed, key)) {
        const std::string once = g->serialize(key);
        auto again = graph::Graph::deserialize(once, key);
        if (!again || again->serialize(key) != once) __builtin_trap();
    }
    return 0;
}
