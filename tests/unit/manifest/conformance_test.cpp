// Conformance corpus (Doc 16 §16.4): every valid manifest parses without
// errors; every invalid one produces exactly the diagnostics in its golden
// .expected file. Set CMAKEPLUS_UPDATE_GOLDEN=1 to rewrite the goldens.
#include "catch_amalgamated.hpp"

#include <cmakeplus/diag/render.hpp>
#include <cmakeplus/manifest/manifest.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>

using namespace cmakeplus;
namespace fs = std::filesystem;

namespace {

fs::path corpus() { return fs::path(CMAKEPLUS_SOURCE_DIR) / "tests" / "manifest" / "format-1"; }

std::vector<fs::path> files(const fs::path& dir) {
    std::vector<fs::path> v;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.path().extension() == ".toml") v.push_back(e.path());
    std::ranges::sort(v);
    return v;
}

std::string normalizeNewlines(std::string s) {
    std::erase(s, '\r');
    return s;
}

}  // namespace

TEST_CASE("conformance: valid manifests") {
    const auto list = files(corpus() / "valid");
    CHECK(list.size() >= 15);
    for (const auto& f : list) {
        INFO(f.filename().string());
        auto text = normalizeNewlines(platform::readFile(f).value());
        diag::Diagnostics d;
        auto m = manifest::parse(text, f.filename().string(), d);
        std::string rendered;
        for (const auto& e : d.items()) rendered += diag::render(e);
        INFO(rendered);
        CHECK(m.has_value());
        CHECK_FALSE(d.hasErrors());
    }
}

TEST_CASE("conformance: invalid manifests match golden diagnostics") {
    const bool update = platform::getEnv("CMAKEPLUS_UPDATE_GOLDEN").has_value();
    const auto list = files(corpus() / "invalid");
    CHECK(list.size() >= 20);
    for (const auto& f : list) {
        INFO(f.filename().string());
        auto text = normalizeNewlines(platform::readFile(f).value());
        diag::Diagnostics d;
        diag::SourceMap sm;
        const std::string name = f.filename().string();
        sm.add(name, text);
        auto m = manifest::parse(text, name, d);
        CHECK_FALSE(m.has_value());
        CHECK(d.hasErrors());
        std::string rendered;
        for (const auto& e : d.items()) rendered += diag::render(e, &sm);
        fs::path expected = f;
        expected.replace_extension(".expected");
        if (update) {
            REQUIRE(platform::atomicWrite(expected, rendered));
            continue;
        }
        auto golden = platform::readFile(expected);
        REQUIRE(golden.has_value());
        CHECK(rendered == normalizeNewlines(*golden));
    }
}
