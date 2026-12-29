// windhover.build scripts (docs/guide/scripting.md).
#include "catch_amalgamated.hpp"

#include <windhover/diag/render.hpp>
#include <windhover/manifest/manifest.hpp>
#include <windhover/platform/fs.hpp>

#include <format>

using namespace windhover;
using namespace windhover::manifest;
namespace fs = std::filesystem;

namespace {

struct Loaded {
    std::optional<Manifest> m;
    diag::Diagnostics d;
    std::vector<LoadedFile> files;
    std::string text() const {  // the diagnostics, as the user sees them
        diag::SourceMap sm;
        for (const auto& f : files) sm.add(f.displayPath, f.text);
        std::string s;
        for (const auto& e : d.items()) s += diag::render(e, &sm);
        return s;
    }
    std::string code() const { return d.items().empty() ? "" : d.items().front().code; }
};

fs::path project(const std::map<std::string, std::string>& files) {
    static int n = 0;
    const fs::path root = fs::path(WINDHOVER_TEST_TMP) / std::format("script{}", n++);
    fs::remove_all(root);
    for (const auto& [name, text] : files) REQUIRE(platform::atomicWrite(root / name, text));
    return root;
}

Loaded load(const fs::path& root, const ScriptInputs& in = {}) {
    Loaded l;
    l.m = loadWorkspace(root, l.d, l.files, in);
    return l;
}
Loaded script(const std::string& text, const ScriptInputs& in = {}) { return load(project({{"windhover.build", "project(\"p\")\n" + text}}), in); }

std::vector<std::string> values(const StringList& l) {
    std::vector<std::string> v;
    for (const auto& x : l) v.push_back(x.value);
    return v;
}
using Strings = std::vector<std::string>;

// The defines of target t after `body` ran in its block, for one configuration and compiler.
Strings defines(const std::string& body, const std::string& config, const std::string& compiler = "gcc") {
    auto l = script("executable(\"t\") {\n" + body + "\n}");
    INFO(l.text());
    REQUIRE(l.m);
    auto t = applyWhens(l.m->targets.at(0), {"linux", "x86_64", config, compiler, config == "debug"});
    REQUIRE(t);
    return values(t->privateUsage.defines);
}

// The value of an expression, through a define.
std::string eval(const std::string& expression) {
    auto l = script("executable(\"t\") { defines = [str(" + expression + ")] }");
    return l.m ? l.m->targets.at(0).privateUsage.defines.at(0).value : l.code() + " " + l.d.items().front().message;
}

}  // namespace

TEST_CASE("script: functions, loops and blocks describe targets in order") {
    auto l = script(R"(
fn library(name, deps = []) {
    return static_library(name) {
        sources = ["src/${name}/*.cpp"]
        public.includes = ["include/${name}"]
        deps = deps
    }
}
let names = ["zeta", "alpha", "mid"]
for i, n in names {
    library(n, deps = i == 0 ? [] : [names[i - 1]]) { defines += ["INDEX=${i}"] }
}
let app = executable("app", subsystem = "windows") {
    sources = ["main.cpp"]
    deps = names
    unity_exclude = null
}
app.defines += "LATER"
target("alpha").public { defines = ["SEEN"] }
test("t1") { test { timeout = 5; labels = ["fast"] } }
configs.asan { inherits = "debug" }
dependencies { "nlohmann-json" = "*" }
dependencies["fmt"] = { features = ["x"] }
)");
    INFO(l.text());
    REQUIRE(l.m);
    const auto& t = l.m->targets;
    REQUIRE(t.size() == 5);
    CHECK(t[0].name.value == "zeta");
    CHECK(t[1].name.value == "alpha");
    CHECK(t[2].name.value == "mid");
    CHECK(values(t[1].sources) == Strings{"src/alpha/*.cpp"});
    CHECK(values(t[1].deps) == Strings{"zeta"});
    CHECK(values(t[1].publicUsage.includes) == Strings{"include/alpha"});
    CHECK(values(t[1].publicUsage.defines) == Strings{"SEEN"});
    CHECK(values(t[2].privateUsage.defines) == Strings{"INDEX=2"});
    CHECK(t[3].subsystem->value == Subsystem::Windows);
    CHECK(values(t[3].privateUsage.defines) == Strings{"LATER"});
    CHECK(t[4].test->timeout->value == 5);
    CHECK(l.m->configs.at(0).name.value == "asan");
    CHECK(l.m->dependencies.size() == 2);

    // What `wind show` prints is the same project in TOML.
    diag::Diagnostics d;
    auto again = parse(l.m->scriptOutput, "windhover.toml", d);
    REQUIRE(again);
    REQUIRE(again->targets.size() == 5);
    CHECK(values(again->targets[1].publicUsage.defines) == Strings{"SEEN"});
}

TEST_CASE("script: expressions") {
    CHECK(eval("1 + 2 * 3 - 8 / 2 % 3") == "6");
    CHECK(eval("-(2 - 5)") == "3");
    CHECK(eval("(1 < 2 and not (2 >= 3)) or 1 == 2") == "true");
    CHECK(eval("'a' in ['b', 'a'] and 'x' not in {y = 1} and 'bc' in 'abcd'") == "true");
    CHECK(eval("[1, [2]] == [1, [2]] and {a = 1} != {a = 2}") == "true");
    CHECK(eval("join([x * x for x in range(5) if x % 2 == 0], ',')") == "0,4,16");
    CHECK(eval("join(['${k}=${v}' for k, v in {a = 1}], '')") == "${k}=${v}");  // '...' is literal
    CHECK(eval("join([\"${k}=${v}\" for k, v in {a = 1, b = 2}], \" \")") == "a=1 b=2");
    CHECK(eval("\"a${join([\"x\", \"y\"], \"-\")}b\\${c}\"") == "ax-yb${c}");
    CHECK(eval("join(['a', 'b', 'c'] - ['b'] + ['d'], '')") == "acd");
    CHECK(eval("({a = 1} + {a = 2, b = 3}).a") == "2");
    CHECK(eval("['x', 'y'][-1] + upper('z') + trim(' q ')") == "yZq");
    CHECK(eval("replace('a.b.c', '.', '/') + stem('d/e.f.cpp') + dir_name('d/e.f') + file_name('d/e')") == "a/b/ce.fde");
    CHECK(eval("join(split('a,b,,c', ','), '|') + join(sort(unique(['b', 'a', 'b'])), '')") == "a|b||cab");
    CHECK(eval("compare_versions('1.10', '1.9.2')") == "1");
    CHECK(eval("compare_versions('1.0', 'v1') + int('41') + len('ab')") == "43");
    CHECK(eval("get({a = 'x'}, 'b', 'none') + join(keys({k = 1}), '')") == "nonek");
    CHECK(eval("env('WINDHOVER_SURELY_NOT_SET', 'unset')") == "unset");
    CHECK(eval("env('WINDHOVER_SURELY_NOT_SET') == null") == "true");
    CHECK(eval("false and 1 / 0 == 1") == "false");
    // Never a silent conversion or a wrong number.
    CHECK(eval("1 == '1'").starts_with("E0902 cannot compare"));
    CHECK(eval("'1.10' < '1.9'").starts_with("E0902 cannot order"));
    CHECK(eval("'a' + 1").starts_with("E0902 cannot calculate"));
    CHECK(eval("9223372036854775807 + 1") == "E0902 the number is too large");
    CHECK(eval("(-9223372036854775807 - 1) * -1") == "E0902 the number is too large");
    CHECK(eval("(-9223372036854775807 - 1) / -1") == "E0902 the number is too large");
    CHECK(eval("3037000500 * 3037000500") == "E0902 the number is too large");
    CHECK(eval("3037000499 * -3037000499") == "-9223372030926249001");
    CHECK(eval("1 % 0") == "E0902 division by zero");
}

TEST_CASE("script: variables, lists and dicts") {
    auto l = script(R"(
let a = [1]
let b = a
b += [2, 3]          # a stays as it was
b -= 2
let n = 0
while true {
    n += 1
    if n == 3 { continue }
    if n > 5 { break }
}
fn fib(n) { if n < 2 { return n }
    return fib(n - 1) + fib(n - 2) }
let shared = { includes = ["inc"] }
executable("one") { public = shared }
executable("two") { public = shared; public.includes += ["more"] }
executable("t") { defines = ["${len(a)}", "${join(b, "")}", "${n}", "${fib(12)}"] }
)");
    INFO(l.text());
    REQUIRE(l.m);
    CHECK(values(l.m->targets[2].privateUsage.defines) == Strings{"1", "13", "6", "144"});
    CHECK(values(l.m->targets[0].publicUsage.includes) == Strings{"inc"});
    CHECK(values(l.m->targets[1].publicUsage.includes) == Strings{"inc", "more"});
}

TEST_CASE("script: a variable needs no let outside of blocks") {
    auto l = script(R"(
names = ["a"]
if len(names) == 1 { suffix = "x" } else { suffix = "y" }   # seen after the `if`
for n in names { last = n }
fn local() { inner = "i"; names += ["b"]; return inner }
value = local()
targets = names                                             # close to the key `target`, but no table
executable("t", defines = [suffix, last, value] + targets)
)");
    INFO(l.text());
    REQUIRE(l.m);
    CHECK(values(l.m->targets.at(0).privateUsage.defines) == Strings{"x", "a", "i", "a", "b"});
    CHECK(script("fn f() { inner = 1 }\nf()\nprint(inner)").code() == "E0902");
}

TEST_CASE("script: one string is enough for a list, and a target for its name") {
    auto l = script(R"(
core = static_library("core", "src/core/*.cpp", public = { includes = "include" })
net = static_library("net", ["a.cpp", "b.cpp"], "c.cpp") { public_deps = core }
executable("app", "app/*.cpp") {
    deps = [net]
    deps += core
    defines = "ONE"
    defines += "TWO"
    if config == "release" { defines = "THREE" }
    private { includes = "inc" }
    generate { name = "g"; tool = "py"; args = "x"; args += "y"; outputs = "o.h" }
}
tools.py.find = "python3"
configs.debug = { defines = "D" }
configs.debug.defines += "E"
dependencies = { args = "*", fmt = { version = "*", features = "xchar" } }
)");
    INFO(l.text());
    REQUIRE(l.m);
    const auto &core = l.m->targets.at(0), &net = l.m->targets.at(1), &app = l.m->targets.at(2);
    CHECK(values(core.sources) == Strings{"src/core/*.cpp"});
    CHECK(values(core.publicUsage.includes) == Strings{"include"});
    CHECK(values(net.sources) == Strings{"a.cpp", "b.cpp", "c.cpp"});
    CHECK(values(net.publicDeps) == Strings{"core"});
    CHECK(values(app.deps) == Strings{"net", "core"});
    CHECK(values(app.privateUsage.defines) == Strings{"ONE", "TWO"});
    CHECK(values(app.privateUsage.includes) == Strings{"inc"});
    CHECK(values(app.generates.at(0).args) == Strings{"x", "y"});
    CHECK(values(l.m->tools.at(0).find) == Strings{"python3"});
    CHECK(values(l.m->configs.at(0).defines) == Strings{"D", "E"});
    CHECK(l.m->dependencies.size() == 2);
    auto release = applyWhens(app, {"linux", "x86_64", "release", "gcc", false});
    REQUIRE(release);
    CHECK(values(release->privateUsage.defines) == Strings{"THREE"});
}

TEST_CASE("script: a project without a name has the name of its folder") {
    const auto root = project({{"My Game 2/windhover.build", "executable(\"t\", \"a.cpp\")"}, {"3d/windhover.build", "project.cxx_std = \"c++20\""}});
    CHECK(load(root / "My Game 2").m.value().project.name.value == "my-game-2");
    CHECK(load(root / "3d").m.value().project.name.value == "3d");
}

TEST_CASE("script: conditions on the configuration and the compiler follow the order of the script") {
    const std::string body = R"(
defines = ["A"]
if config == "release" { defines += ["R"] }
else if compiler == "msvc" { defines = ["M"] }
else { defines += "D" }
defines += ["B"]
)";
    CHECK(defines(body, "release") == Strings{"A", "R", "B"});
    CHECK(defines(body, "release", "msvc") == Strings{"A", "R", "B"});
    CHECK(defines(body, "debug", "msvc") == Strings{"M", "B"});
    CHECK(defines(body, "debug") == Strings{"A", "D", "B"});

    // Known parts disappear; nested conditions combine.
    const std::string nested = R"(
if config in ["release", "profile"] and 1 < 2 {
    if not (compiler != "clang") { defines += ["RC"] }
    for x in ["1", "2"] { defines += [x] }
}
if debug_assertions or false { defines += ["DA"] }
if config == "release" and false { fail("not reached") }
)";
    CHECK(defines(nested, "profile", "clang") == Strings{"RC", "1", "2"});
    CHECK(defines(nested, "release") == Strings{"1", "2"});
    CHECK(defines(nested, "debug", "clang") == Strings{"DA"});

    // Through a handle, a subtable and a function too.
    auto l = script(R"(
fn strict(t) { if compiler == "msvc" { t.public.compile_options += ["/W4"] } }
let t = static_library("t") { public { compile_options = ["-x"] } }
strict(t)
if config == "release" { t.output_name = "fast"; t.generate { name = "g"; tool = "x"; outputs = ["o.h"] } }
tools.x.find = ["x"]
)");
    INFO(l.text());
    REQUIRE(l.m);
    auto msvc = applyWhens(l.m->targets[0], {"windows", "x86_64", "release", "msvc", false});
    CHECK(values(msvc->publicUsage.compileOptions) == Strings{"-x", "/W4"});
    CHECK(msvc->outputName->value == "fast");
    CHECK(msvc->generates.size() == 1);
    CHECK(applyWhens(l.m->targets[0], {"linux", "x86_64", "debug", "gcc", true})->generates.empty());
}

TEST_CASE("script: what cannot depend on the configuration is an error, not a guess") {
    for (const char* text : {
             "let x = 1\nlet t = executable(\"t\")\nfn f() { x = 2 }\nif config == \"release\" { f() }",
             "if config == \"release\" { executable(\"t\") }",
             "if compiler == \"msvc\" { fail(\"no\") }",
             "if compiler == \"msvc\" { defaults.warnings = \"high\" }",
             "if compiler == \"msvc\" { configs { fast { optimize = \"speed\" } } }",
             "let x = config == \"release\" ? 1 : 2", "if config == \"release\" { x = 1 }",
             "let x = \"out/${config}\"",
             "while config == \"release\" { }",
             "let x = [1 for y in [1] if config == \"release\"]",
             "fn f() { if config == \"release\" { return 1 }\n return 2 }\nlet x = f()",
             "for x in [1] { if config == \"release\" { break } }",
             "executable(\"t\") { if config == \"release\" { defines += [\"X\"] }\n let y = defines }",
             "executable(\"t\") { if config == \"release\" { test { timeout = 1 } } }",
             "executable(\"t\") { output_name = config }",
         }) {
        auto l = script(text);
        INFO(text << "\n" << l.text());
        CHECK_FALSE(l.m);
        CHECK(l.code() == "E0904");
    }
}

TEST_CASE("script: errors point at the script") {
    const std::vector<std::pair<const char*, const char*>> cases{
        {"let x = ", "E0901"}, {"let x = [1, 2", "E0901"}, {"x == 1", "E0901"}, {"let if = 1", "E0901"}, {"let x = \"a", "E0901"},
        {"let x = 1 && 2", "E0901"}, {"let x = \"${1\"", "E0901"}, {"let x = 1.5", "E0901"}, {"executable(\"a\") {", "E0901"},
        {"let a = 1 let b = 2", "E0901"}, {"let x = {a = 1, a = 2}", "E0901"}, {"let x = 1 < 2 < 3", "E0901"}, {"else { }", "E0901"},
        {"let x = \"${in:a}\"", "E0901"}, {"let x = $y", "E0901"}, {"f(a = 1, 2)", "E0901"},
        {"print(nme)", "E0902"}, {"count += 1", "E0902"}, {"defualts = { warnings = \"high\" }", "E0902"}, {"executable(\"t\", 1)", "E0902"}, {"executable(\"t\", \"a.cpp\", sources = \"b.cpp\")", "E0902"}, {"let x = 1\nlet x = 2", "E0902"}, {"nothing()", "E0902"}, {"let os = 1", "E0902"},
        {"if 1 { }", "E0902"}, {"if [] { }", "E0902"}, {"for x in 3 { }", "E0902"}, {"let x = [1][1]", "E0902"}, {"let x = {}.a", "E0902"},
        {"fn f(a) { }\nf()", "E0902"}, {"fn f(a) { }\nf(b = 1)", "E0902"}, {"fn f(a) { }\nf(1, a = 1)", "E0902"}, {"break", "E0902"},
        {"executable(\"t\")\nexecutable(\"t\")", "E0902"}, {"target(\"t\")", "E0902"}, {"executable(\"t\") { return }", "E0902"},
        {"executable(\"t\") { when { cfg = \"windows\" } }", "E0902"}, {"let n = 1\nexecutable(\"t\") { n += 1 }", "E0902"}, {"let n = 1\nexecutable(\"t\") { if config == \"a\" { n = 1 } }", "E0902"},
        {"fail(\"stop\", )", "E0903"}, {"while true { }", "E0905"}, {"fn f() { f() }\nf()", "E0905"},
        {"let s = [\"aaaaaaaa\"]\nwhile true { s = s + s }", "E0905"}, {"let s = \"aaaaaaaa\"\nwhile true { s = s + s }", "E0905"},
        {"let s = []\nwhile true { s = [s] }", "E0905"},
        {"read(\"missing\")", "E0906"}, {"include(\"missing\")", "E0906"}, {"run([\"windhover-no-such-program\"])", "E0906"},
        // The manifest parser's own checks, at the script's position.
        {"executable(\"t\") { sorces = [\"a\"] }", "E0101"}, {"executable(\"t\") { sources = 1 }", "E0102"},
        {"executable(\"t\") { deps = [\"u\"] }", "E0201"}, {"defaults.warnings = \"loud\"", "E0103"},
    };
    ScriptInputs in;
    in.maxSteps = 100'000;
    for (const auto& [text, code] : cases) {
        auto l = script(text, in);
        INFO(text << "\n" << l.text());
        CHECK_FALSE(l.m);
        CHECK(l.code() == code);
        REQUIRE(l.d.items().front().loc);
        CHECK(l.d.items().front().loc->file == "windhover.build");
        CHECK(l.d.items().front().loc->line >= 2);
    }

    auto l = script("fn lib(name) {\n    return static_library(nme)\n}\nlib(\"a\")");
    CHECK(l.text() == "error[E0902]: 'nme' has no value\n"
                      " --> windhover.build:3:27\n"
                      "  |\n"
                      "3 |     return static_library(nme)\n"
                      "  |                           ^^^\n"
                      "  = note: in lib(), called at windhover.build:5\n"
                      "  = help: did you mean 'name'?\n");
}

TEST_CASE("script: nesting is limited") {
    CHECK(script("let x = " + std::string(5000, '(')).code() == "E0901");
    CHECK(script("let x = " + std::string(5000, '[')).code() == "E0901");
    CHECK(script("let x = " + std::string(5000, '-') + "1").code() == "E0901");
    std::string sum = "let x = 1", blocks;
    for (int i = 0; i < 5000; ++i) sum += "+1", blocks += "if true {";
    CHECK(script(sum).code() == "E0901");
    CHECK(script(blocks).code() == "E0901");
}

TEST_CASE("script: the system built for") {
    ScriptInputs in;
    in.os = "ios";
    in.arch = "aarch64";
    auto l = script(R"(executable("t") { defines = ["${os} ${arch} ${ios} ${apple} ${unix} ${macos} ${android} ${wasm}"] })", in);
    REQUIRE(l.m);
    CHECK(l.m->targets[0].privateUsage.defines[0].value == "ios aarch64 true true true false false false");
}

TEST_CASE("script: options") {
    const std::string text = R"(
let gui = option("gui", true, "With windows")
let jobs = option("jobs", 4)
let backend = option("backend", "gl", "Renderer", choices = ["gl", "vk"])
executable("t") { defines = ["${gui} ${jobs + 1} ${backend}"] }
)";
    ScriptInputs in;
    const auto define = [&] {
        auto l = script(text, in);
        return l.m ? l.m->targets[0].privateUsage.defines[0].value : l.code();
    };
    CHECK(define() == "true 5 gl");
    in.options = {{"gui", "OFF"}, {"jobs", "7"}, {"backend", "vk"}};
    CHECK(define() == "false 8 vk");
    CHECK(script(text, in).m->options.at(0).defaultValue == "true");
    in.options = {{"gui", "maybe"}};
    CHECK(define() == "E0907");
    in.options = {{"backend", "dx"}};
    CHECK(define() == "E0907");
}

TEST_CASE("script: files, includes and a windhover.toml next to it") {
    const auto root = project({
        {"windhover.toml", "format = 1\n[project]\nname = \"p\"\n[target.base]\ntype = \"static\"\ndefines = [\"TOML\"]\n"
                           "[[target.base.when]]\ncfg = 'config = \"release\"'\ndefines = [\"REL\"]\n"},
        {"windhover.build", "include(\"tools/rules.build\")\ninclude(\"tools/rules.build\")\n"
                            "target(\"base\").defines += [\"SCRIPT\"]\n"
                            "for f in glob(\"tests/*.cpp\") { unit(f) }\n"
                            "let info = read_toml(\"info.toml\")\n"
                            "executable(\"app\") { defines = [trim(read(\"VERSION\")), info.a.b, \"${exists(\"nope\")}\"] }\n"},
        {"tools/rules.build", "include(\"more.build\")\nfn unit(f) { test(stem(f), sources = [f], deps = [lib]) }\n"},
        {"tools/more.build", "let lib = \"base\"\n"},
        {"tests/b.cpp", ""}, {"tests/a.cpp", ""}, {"VERSION", "1.2\n"}, {"info.toml", "[a]\nb = \"B\"\n"},
    });
    auto l = load(root);
    INFO(l.text());
    REQUIRE(l.m);
    REQUIRE(l.m->targets.size() == 4);
    CHECK(l.m->targets[1].name.value == "a");
    CHECK(values(l.m->targets[2].sources) == Strings{"tests/b.cpp"});
    CHECK(values(l.m->targets[3].privateUsage.defines) == Strings{"1.2", "B", "false"});
    CHECK(l.files.size() == 4);
    CHECK(l.files[3].displayPath == "tools/more.build");
    // The script comes after the [[when]] blocks of the TOML.
    auto t = applyWhens(l.m->targets[0], {"linux", "x86_64", "release", "gcc", false});
    CHECK(values(t->privateUsage.defines) == Strings{"TOML", "REL", "SCRIPT"});
    // A new file changes what the script made, and with it the no-op key.
    const std::string before = l.m->scriptOutput;
    REQUIRE(platform::atomicWrite(root / "tests/c.cpp", ""));
    CHECK(load(root).m->scriptOutput != before);

    auto bad = load(project({{"windhover.build", "include(\"a.build\")"}, {"a.build", "\nlet x = y"}}));
    REQUIRE(bad.d.items().front().loc);
    CHECK(bad.d.items().front().loc->file == "a.build");
    CHECK(bad.d.items().front().loc->line == 2);
}

TEST_CASE("script: workspaces") {
    const auto root = project({
        {"windhover.build", "project(\"ws\", cxx_std = \"c++20\")\nworkspace.members = [\"libs/*\", \"app\"]\n"},
        {"libs/core/windhover.build", "include(\"../../rules.build\")\nproject(\"core\")\nlib(\"core\")\n"},
        {"app/windhover.toml", "format = 1\n[project]\nname = \"app\"\n[target.app]\ntype = \"executable\"\ndeps = [\"core\"]\n"},
        {"rules.build", "fn lib(name) { return static_library(name, sources = [\"*.cpp\"]) }\n"},
    });
    auto l = load(root);
    INFO(l.text());
    REQUIRE(l.m);
    CHECK(l.m->members.size() == 2);
    CHECK(l.m->targets.at(1).name.value == "core");
    CHECK(l.m->targets.at(1).origin->relDir == "libs/core");
    CHECK(findWorkspaceRoot(root / "libs" / "core") == root);
    CHECK(findWorkspaceRoot(root / "app") == root);
}
