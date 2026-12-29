#include "catch_amalgamated.hpp"

#include <windhover/exec/shared_functions.hpp>
#include <windhover/platform/fs.hpp>

#include <algorithm>
#include <filesystem>

using namespace windhover;
using Names = std::vector<std::string>;

namespace {

// Node 0 uses nodes `uses[0]`, node k is function names[k - 1] and uses uses[k].
exec::ObjectCode object(const Names& names, std::vector<std::vector<std::uint32_t>> uses, bool initializers = false) {
    exec::ObjectCode o;
    o.initializers = initializers;
    o.nodes.emplace_back().uses = uses[0];
    for (std::size_t i = 0; i < names.size(); ++i) {
        auto& n = o.nodes.emplace_back();
        n.name = names[i];
        n.functions = {names[i]};
        n.uses = uses[i + 1];
        n.size = 10;
        n.shareable = true;
    }
    return o;
}

}  // namespace

TEST_CASE("ELF objects: which functions come and go with their users") {
    const auto bytes = platform::readFile(std::filesystem::path(WINDHOVER_SOURCE_DIR) / "tests/unit/exec/elf/shared.o");
    REQUIRE(bytes);
    const auto o = exec::readObjectCode(*bytes);
    REQUIRE(o);
    CHECK_FALSE(o->initializers);
    const auto node = [&](std::string_view name) {
        return static_cast<std::uint32_t>(std::ranges::find(o->nodes, name, &exec::ObjectCode::Node::name) - o->nodes.begin());
    };
    const auto twice = node("_ZNK3BoxIiE5twiceEv"), get = node("_ZNK3BoxIiE3getEv"), counter = node("_Z7counterv"), n = node("_ZZ7countervE1n");
    REQUIRE(std::max({twice, get, counter, n}) < o->nodes.size());
    CHECK(o->nodes[twice].functions == Names{"_ZNK3BoxIiE5twiceEv"});
    CHECK(o->nodes[twice].uses == std::vector{get});
    CHECK(o->nodes[counter].uses == std::vector{n});
    CHECK(o->nodes[counter].shareable);
    CHECK_FALSE(o->nodes[n].shareable);  // a variable
    // global() calls local(), a static function, without a relocation; only local() uses twice().
    const auto& always = o->nodes[0].uses;
    CHECK(std::ranges::contains(always, counter));
    CHECK_FALSE(std::ranges::contains(always, twice));
    CHECK(std::ranges::any_of(always, [&](std::uint32_t k) { return o->nodes[k].uses == std::vector{twice}; }));
}

TEST_CASE("ELF objects: damaged files do no harm") {
    const auto full = platform::readFile(std::filesystem::path(WINDHOVER_SOURCE_DIR) / "tests/unit/exec/elf/shared.o");
    REQUIRE(full);
    for (std::size_t n = 0; n < full->size(); n += 7) (void)exec::readObjectCode(std::string_view(*full).substr(0, n));
    for (std::size_t i = 0; i < full->size(); ++i) {
        std::string damaged = *full;
        damaged[i] = static_cast<char>(damaged[i] ^ 0xff);
        (void)exec::readObjectCode(damaged);
    }
    CHECK_FALSE(exec::readObjectCode("BC\xC0\xDE"));
}

TEST_CASE("shared functions: an owner still needs what it defines") {
    // Both use f, which uses g. Whoever leaves f out no longer has g either.
    const auto a = object({"f", "g"}, {{1}, {2}, {}});
    const auto both = exec::chooseOwners({a, a}, false);
    CHECK(both[0] == Names{"f", "g"});
    CHECK(both[1].empty());
    // The second also calls g itself, and the first got to f before it.
    const auto direct = exec::chooseOwners({a, object({"f", "g"}, {{1, 2}, {2}, {}})}, false);
    for (const std::string f : {"f", "g"}) {
        INFO(f);
        CHECK(std::ranges::count_if(direct, [&](const Names& n) { return std::ranges::contains(n, f); }) == 1);
    }
    // Only one uses h: nothing to share.
    CHECK(exec::chooseOwners({object({"h"}, {{1}, {}}), object({}, {{}})}, false)[0].empty());
    // The compiler wrote g for a use that it then dropped: g cannot count on being there.
    CHECK(exec::chooseOwners({object({"g"}, {{}, {}}), object({"g"}, {{1}, {}})}, false) == std::vector<Names>{{}, {"g"}});
}

TEST_CASE("shared functions: static libraries do not bring in initializers") {
    const auto f = [](bool initializers) { return object({"f"}, {{1}, {}}, initializers); };
    CHECK(exec::chooseOwners({f(true), f(false)}, true) == std::vector<Names>{{}, {"f"}});
    CHECK(exec::chooseOwners({f(true), f(true)}, true) == std::vector<Names>{{}, {}});
    CHECK(exec::chooseOwners({f(true), f(true)}, false) == std::vector<Names>{{"f"}, {}});
}
