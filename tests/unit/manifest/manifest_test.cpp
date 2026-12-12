#include "catch_amalgamated.hpp"

#include <cmakeplus/manifest/manifest.hpp>

using namespace cmakeplus;
using namespace cmakeplus::manifest;

namespace {
std::optional<Manifest> parseOk(std::string_view text) {
    diag::Diagnostics d;
    auto m = parse(text, "cmakeplus.toml", d);
    for (const auto& e : d.items()) UNSCOPED_INFO(e.code << ": " << e.message);
    REQUIRE(m.has_value());
    return m;
}

std::vector<std::string> codes(std::string_view text) {
    diag::Diagnostics d;
    (void)parse(text, "cmakeplus.toml", d);
    std::vector<std::string> v;
    for (const auto& e : d.items()) v.push_back(e.code);
    return v;
}
}  // namespace

TEST_CASE("targets and configs keep declaration order") {
    auto m = parseOk(R"(format = 1
[project]
name = "p"
[configs.zeta]
optimize = "size"
[configs.alpha]
inherits = "zeta"
[target.zz]
type = "static"
[target.aa]
type = "executable"
deps = ["zz"]
)");
    REQUIRE(m->configs.size() == 2);
    CHECK(m->configs[0].name.value == "zeta");
    CHECK(m->configs[1].name.value == "alpha");
    REQUIRE(m->targets.size() == 2);
    CHECK(m->targets[0].name.value == "zz");
    CHECK(m->targets[1].name.value == "aa");
}

TEST_CASE("top-level flags are private; subtables set visibility") {
    auto m = parseOk(R"(format = 1
[project]
name = "p"
[target.t]
type = "static"
includes = ["priv"]
defines = ["PRIV"]
[target.t.public]
includes = ["pub"]
[target.t.interface]
defines = ["IFACE"]
)");
    const auto& t = m->targets.at(0);
    REQUIRE(t.privateUsage.includes.size() == 1);
    CHECK(t.privateUsage.includes[0].value == "priv");
    CHECK(t.privateUsage.defines[0].value == "PRIV");
    CHECK(t.publicUsage.includes[0].value == "pub");
    CHECK(t.interfaceUsage.defines[0].value == "IFACE");
}

TEST_CASE("values carry source locations") {
    auto m = parseOk("format = 1\n[project]\nname = \"p\"\n[target.t]\ntype = \"static\"\nsources = [\"a.cpp\", \"b.cpp\"]\n");
    const auto& s = m->targets.at(0).sources;
    REQUIRE(s.size() == 2);
    CHECK(s[1].loc.line == 6);
    CHECK(s[1].loc.col == 21);
    CHECK(m->targets[0].name.loc.line == 4);
}

TEST_CASE("all problems are reported, not just the first") {
    auto c = codes(R"(format = 1
[project]
name = "p"
[target.a]
type = "executable"
srcs = ["x"]
deps = ["nope"]
[target.b]
type = "bogus"
)");
    CHECK(c == std::vector<std::string>{"E0101", "E0103", "E0201"});
}

TEST_CASE("unimplemented schema keys get E0004, not E0101") {
    CHECK(codes("format = 1\n[project]\nname = \"p\"\n[vcpkg]\nbaseline = \"x\"\n") == std::vector<std::string>{"E0004"});
    CHECK(codes("format = 1\n[project]\nname = \"p\"\n[target.t]\ntype = \"interface\"\n") ==
          std::vector<std::string>{"E0004"});
}

TEST_CASE("did-you-mean help on unknown keys") {
    diag::Diagnostics d;
    (void)parse("format = 1\n[project]\nname = \"p\"\n[target.t]\ntype = \"static\"\npublic_dep = []\n", "m", d);
    REQUIRE(d.items().size() == 1);
    REQUIRE(d.items()[0].help.size() == 1);
    CHECK(d.items()[0].help[0] == "did you mean 'public_deps'?");
}

TEST_CASE("test targets and their [test] table") {
    auto m = parseOk(R"(format = 1
[project]
name = "p"
[target.unit]
type = "test"
[target.unit.test]
args = ["-s"]
timeout = 10
working_dir = "data"
labels = ["a", "b"]
[target.bare]
type = "test"
)");
    REQUIRE(m->targets.size() == 2);
    CHECK(m->targets[0].type.value == TargetType::Test);
    REQUIRE(m->targets[0].test);
    CHECK(m->targets[0].test->timeout->value == 10);
    CHECK(m->targets[0].test->workingDir->value == "data");
    CHECK(m->targets[0].test->labels.size() == 2);
    CHECK_FALSE(m->targets[1].test);
}

TEST_CASE("test table errors") {
    CHECK(codes(R"(format = 1
[project]
name = "p"
[target.app]
type = "executable"
[target.app.test]
timeout = 5
)") == std::vector<std::string>{"E0109"});
    CHECK(codes(R"(format = 1
[project]
name = "p"
[target.t]
type = "test"
[target.t.test]
timeout = 0
retries = 3
)") == std::vector<std::string>{"E0103", "E0101"});
    CHECK(codes(R"(format = 1
[project]
name = "p"
[target.lib]
type = "static"
deps = ["t"]
[target.t]
type = "test"
)") == std::vector<std::string>{"E0203"});
}
