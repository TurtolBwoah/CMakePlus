#include "catch_amalgamated.hpp"

#include <cmakeplus/manifest/manifest.hpp>

#include <filesystem>
#include <fstream>
#include <map>

using namespace cmakeplus;
using namespace cmakeplus::manifest;
namespace fs = std::filesystem;

namespace {

fs::path makeTree(const std::string& name, const std::map<std::string, std::string>& files) {
    const fs::path root = fs::path(CMAKEPLUS_TEST_TMP) / "ws" / name;
    fs::remove_all(root);
    for (const auto& [rel, text] : files) {
        fs::create_directories((root / rel).parent_path());
        std::ofstream(root / rel, std::ios::binary) << text;
    }
    return root;
}

std::vector<std::string> codes(const diag::Diagnostics& d) {
    std::vector<std::string> v;
    for (const auto& e : d.items()) v.push_back(e.code);
    return v;
}

const char* kLib = "format = 1\n[project]\nname = \"m\"\n";

}  // namespace

TEST_CASE("member patterns expand to directories with a manifest") {
    const auto root = makeTree("expand", {
        {"libs/a/cmakeplus.toml", kLib},
        {"libs/b/cmakeplus.toml", kLib},
        {"libs/notes/readme.txt", "x"},
        {"libs/.hidden/cmakeplus.toml", kLib},
        {"app/cmakeplus.toml", kLib},
        {"tools/x1/cmakeplus.toml", kLib},
        {"tools/y1/cmakeplus.toml", kLib},
    });
    diag::Diagnostics d;
    StringList pats{{"libs/*", {}}, {"app", {}}, {"tools/?1", {}}, {"./app/", {}}};
    std::vector<std::string> listed;
    const auto dirs = expandMembers(root, pats, d, &listed);
    CHECK(codes(d).empty());
    CHECK(dirs == std::vector<std::string>{"app", "libs/a", "libs/b", "tools/x1", "tools/y1"});
    CHECK(listed.size() == 2);  // libs/ and tools/ were listed

    diag::Diagnostics d2;
    (void)expandMembers(root, StringList{{"../x", {}}, {"/abs", {}}, {"nothing/*", {}}, {"libs/notes", {}}}, d2,
                        nullptr);
    CHECK(codes(d2) == std::vector<std::string>{"E0505", "E0505", "W0501", "E0503"});
}

TEST_CASE("loadWorkspace merges members with their origin and defaults") {
    const auto root = makeTree("merge", {
        {"cmakeplus.toml", R"(format = 1
[project]
name = "ws"
cxx_std = "c++23"
[workspace]
members = ["libs/*", "app"]
[defaults]
warnings = "high"
rtti = false
[target.tool]
type = "executable"
deps = ["core"]
)"},
        {"libs/core/cmakeplus.toml", R"(format = 1
[project]
name = "core"
cxx_std = "c++20"
[defaults]
warnings = "max"
[target.core]
type = "static"
)"},
        {"app/cmakeplus.toml", R"(format = 1
[project]
name = "app"
[target.app]
type = "executable"
deps = ["core"]
)"},
    });
    diag::Diagnostics d;
    std::vector<LoadedFile> files;
    auto m = loadWorkspace(root, d, files);
    for (const auto& e : d.items()) UNSCOPED_INFO(e.code << ": " << e.message);
    REQUIRE(m);
    CHECK(files.size() == 3);
    REQUIRE(m->targets.size() == 3);
    CHECK(m->targets[0].name.value == "tool");
    CHECK_FALSE(m->targets[0].origin);
    // Members are loaded in sorted directory order: app, libs/core.
    CHECK(m->targets[1].name.value == "app");
    const auto& core = m->targets[2];
    REQUIRE(core.origin);
    CHECK(core.origin->relDir == "libs/core");
    CHECK(core.origin->manifestPath == "libs/core/cmakeplus.toml");
    CHECK(core.origin->defaults.warnings->value == Warnings::Max);
    CHECK(core.origin->defaults.rtti->value == false);
    CHECK(core.origin->cxxStd->value == CxxStd::Cxx20);
    CHECK(m->targets[1].origin->cxxStd->value == CxxStd::Cxx23);
    REQUIRE(m->members.size() == 2);
    CHECK(m->members[1].targets == std::vector<std::string>{"core"});
}

TEST_CASE("workspace errors") {
    const auto root = makeTree("errors", {
        {"cmakeplus.toml", R"(format = 1
[project]
name = "ws"
[workspace]
members = ["a", "b"]
default_members = ["c"]
[target.x]
type = "static"
)"},
        {"a/cmakeplus.toml", R"(format = 1
[project]
name = "a"
[workspace]
members = []
[configs.fast]
optimize = "speed"
[toolchain]
prefer = ["gcc"]
[cache]
backend = "ccache"
[target.x]
type = "static"
)"},
        {"b/cmakeplus.toml", R"(format = 1
[project]
name = "b"
[target.y]
type = "executable"
deps = ["missing"]
)"},
    });
    diag::Diagnostics d;
    std::vector<LoadedFile> files;
    CHECK_FALSE(loadWorkspace(root, d, files));
    CHECK(codes(d) == std::vector<std::string>{"E0504", "E0502", "E0502", "E0502", "E0502", "E0501", "E0201"});
}

TEST_CASE("findWorkspaceRoot finds the workspace that lists a member") {
    const auto root = makeTree("find", {
        {"cmakeplus.toml", "format = 1\n[project]\nname = \"ws\"\n[workspace]\nmembers = [\"libs/*\"]\n"},
        {"libs/a/cmakeplus.toml", kLib},
        {"other/cmakeplus.toml", kLib},
    });
    auto ws = findWorkspaceRoot(root / "libs" / "a");
    REQUIRE(ws);
    CHECK(fs::equivalent(*ws, root));
    CHECK_FALSE(findWorkspaceRoot(root / "other"));
}
