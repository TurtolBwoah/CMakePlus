#include "catch_amalgamated.hpp"

#include <cmakeplus/diag/codes.hpp>
#include <cmakeplus/diag/error.hpp>
#include <cmakeplus/diag/render.hpp>

using namespace cmakeplus::diag;

TEST_CASE("editDistance") {
    CHECK(editDistance("", "") == 0);
    CHECK(editDistance("include", "includes") == 1);
    CHECK(editDistance("kitten", "sitting") == 3);
    CHECK(editDistance("ABC", "abc") == 0);  // case-insensitive
}

TEST_CASE("didYouMean suggests close candidates only") {
    const std::vector<std::string> keys{"includes", "defines", "sources", "deps"};
    CHECK(didYouMean("include", keys) == "includes");
    CHECK(didYouMean("source", keys) == "sources");
    CHECK(didYouMean("dep", keys) == "deps");
    CHECK_FALSE(didYouMean("whatever", keys).has_value());
    CHECK_FALSE(didYouMean("sources", keys).has_value());  // exact match is not a typo
}

TEST_CASE("render prints code, location, snippet, caret, notes and help") {
    SourceMap sm;
    sm.add("cmakeplus.toml", "format = 1\n\n[target.game]\ninclude = [\"x\"]\n");
    Error e = makeError("E0101", "unknown key 'include' in [target.game]");
    e.loc = SourceLoc{"cmakeplus.toml", 4, 1, 7};
    e.help.push_back("did you mean 'includes'?");
    const std::string out = render(e, &sm);
    CHECK(out ==
          "error[E0101]: unknown key 'include' in [target.game]\n"
          " --> cmakeplus.toml:4:1\n"
          "  |\n"
          "4 | include = [\"x\"]\n"
          "  | ^^^^^^^\n"
          "  = help: did you mean 'includes'?\n");
}

TEST_CASE("render without a source map or location") {
    Error e = makeWarning("W0301", "glob matched no files");
    e.notes.push_back("a note");
    CHECK(render(e) == "warning[W0301]: glob matched no files\n  = note: a note\n");
}

TEST_CASE("Diagnostics tracks errors vs warnings") {
    Diagnostics d;
    d.add(makeWarning("W1", "w"));
    CHECK_FALSE(d.hasErrors());
    d.add(makeError("E1", "e"));
    CHECK(d.hasErrors());
    CHECK(d.items().size() == 2);
}

TEST_CASE("diag: error index") {
    using namespace cmakeplus::diag;
    const auto all = codeIndex();
    REQUIRE(all.size() > 50);
    for (const auto& c : all) {
        CHECK(looksLikeCode(c.code));
        CHECK_FALSE(c.title.empty());
        CHECK_FALSE(c.text.empty());
        CHECK(findCode(c.code) == &c);
    }
    REQUIRE(findCode("e0101"));
    CHECK(findCode("e0101")->code == "E0101");
    CHECK(findCode("E9999") == nullptr);
    CHECK(findCode("E01") == nullptr);
    CHECK(looksLikeCode("W0301"));
    CHECK_FALSE(looksLikeCode("E010a"));
    CHECK_FALSE(looksLikeCode("src/a.cpp"));
}
