#include "catch_amalgamated.hpp"

#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace cmakeplus::platform;
namespace fs = std::filesystem;

namespace {
fs::path tmpDir(const char* name) {
    fs::path d = fs::path(CMAKEPLUS_TEST_TMP) / name;
    fs::remove_all(d);
    fs::create_directories(d);
    return d;
}
}  // namespace

TEST_CASE("quoteArgWindows round-trips CommandLineToArgvW rules") {
    CHECK(quoteArgWindows("plain") == "plain");
    CHECK(quoteArgWindows("") == "\"\"");
    CHECK(quoteArgWindows("a b") == "\"a b\"");
    CHECK(quoteArgWindows("a\"b") == "\"a\\\"b\"");
    CHECK(quoteArgWindows("C:\\dir with space\\") == "\"C:\\dir with space\\\\\"");
    CHECK(quoteArgWindows("C:\\no\\space") == "C:\\no\\space");
    CHECK(quoteArgWindows("a\\\\\"b") == "\"a\\\\\\\\\\\"b\"");
}

TEST_CASE("quoteArgPosix") {
    CHECK(quoteArgPosix("plain/path.o") == "plain/path.o");
    CHECK(quoteArgPosix("a b") == "'a b'");
    CHECK(quoteArgPosix("it's") == "'it'\\''s'");
    CHECK(quoteArgPosix("$ORIGIN") == "'$ORIGIN'");
}

TEST_CASE("atomicWrite, readFile and writeIfChanged") {
    const fs::path d = tmpDir("atomic");
    const fs::path f = d / "sub" / "file.txt";
    REQUIRE(atomicWrite(f, "hello"));
    CHECK(readFile(f).value() == "hello");
    auto first = statFile(f);
    CHECK(first.exists);
    CHECK(first.size == 5);
    // Unchanged content: not rewritten, mtime preserved.
    {
        const auto r = setMtime(f, first.mtimeNs - 10'000'000'000LL);
        INFO((r ? std::string() : r.error().message));
        REQUIRE(r);
    }
    auto older = statFile(f);
    CHECK(writeIfChanged(f, "hello").value() == false);
    CHECK(statFile(f).mtimeNs == older.mtimeNs);
    CHECK(writeIfChanged(f, "world").value() == true);
    CHECK(readFile(f).value() == "world");
    // No temp files are left behind.
    int count = 0;
    for ([[maybe_unused]] const auto& e : fs::directory_iterator(d / "sub")) ++count;
    CHECK(count == 1);
}

TEST_CASE("statFile and fileSignature agree however a path is spelled") {
    const fs::path d = tmpDir("stat");
    const fs::path f = d / "a.txt";
    REQUIRE(atomicWrite(f, "hello"));
    const auto sig = fileSignature(f);
    REQUIRE(sig.exists);
    CHECK(sig.size == 5);
    CHECK(statFile(f).size == 5);
    CHECK(statFile(f).mtimeNs == sig.mtimeNs);
    // A relative path, dots and a doubled separator (on Windows these are
    // answered through a handle, plain absolute paths by name).
    CHECK(fileSignature(fs::relative(f)) == sig);
    CHECK(fileSignature(d / "." / "a.txt") == sig);
    CHECK(fileSignature(d / ".." / d.filename() / "a.txt") == sig);
    CHECK(fileSignature(fromUtf8(toUtf8(d) + "//a.txt")) == sig);
    CHECK_FALSE(fileSignature(d / "missing").exists);
    CHECK_FALSE(statFile(d / "missing" / "a.txt").exists);
    CHECK_FALSE(statFile(fs::path()).exists);
    const auto dir = statFile(d);
    CHECK(dir.exists);
    CHECK(dir.isDirectory);
    CHECK(dir.size == 0);
    CHECK(fileSignature(fromUtf8(toUtf8(d) + "/")) == fileSignature(d));
    // A new entry changes the directory's signature (shadowing headers, globs).
    const auto before = fileSignature(d);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(atomicWrite(d / "b.txt", "x"));
    CHECK(fileSignature(d) != before);
    // Links are followed (creating them can need a privilege on Windows).
    std::error_code ec;
    fs::create_symlink(f, d / "link", ec);
    if (!ec) CHECK(fileSignature(d / "link") == sig);
    fs::create_directory_symlink(d, d / "loop", ec);
    if (!ec) CHECK(fileSignature(d / "loop" / "a.txt") == sig);
}

TEST_CASE("forEachRange covers every index once") {
    for (const std::size_t n : {std::size_t{0}, std::size_t{1}, std::size_t{255}, std::size_t{10'007}}) {
        std::vector<std::atomic<int>> seen(n);
        forEachRange(n, [&](std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i) ++seen[i];
        });
        CHECK(std::ranges::all_of(seen, [](const auto& c) { return c == 1; }));
    }
}

TEST_CASE("atomicWrite under concurrent readers never exposes a partial file") {
    const fs::path f = tmpDir("concurrent") / "data.bin";
    const std::string a(256 * 1024, 'a'), b(256 * 1024, 'b');
    REQUIRE(atomicWrite(f, a));
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0}, reads{0};
    std::thread reader([&] {
        while (!stop) {
            auto r = readFile(f);
#ifdef _WIN32
            // An open reader blocks MoveFileEx onto the file; a reader that never
            // lets go would make every replace fail, which is not the race tested here.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
            if (!r) continue;  // Windows: the file can be briefly unavailable during the replace
            ++reads;
            if (*r != a && *r != b) ++bad;
        }
    });
    // Count failures instead of REQUIRE: a throw here would destroy a joinable
    // thread, and std::terminate on a Windows runner can hang on an abort dialog.
    int failed = 0;
    for (int i = 0; i < 50; ++i) failed += atomicWrite(f, i % 2 ? a : b) ? 0 : 1;
    // The writes can finish before the reader thread is scheduled at all.
    for (int i = 0; i < 1000 && reads == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    stop = true;
    reader.join();
#ifdef _WIN32
    // A reader that holds the file through all of replaceFile's retries (about
    // 2 s) makes that write fail; partial files are what this test is about.
    CHECK(failed < 5);
#else
    CHECK(failed == 0);
#endif
    CHECK(bad == 0);
    CHECK(reads > 0);
}

TEST_CASE("runProcess captures output and exit code") {
    ProcessSpec spec;
#ifdef _WIN32
    spec.exe = "cmd.exe";
    spec.args = {"/d", "/c", "echo hello& exit 3"};
#else
    spec.exe = "/bin/sh";
    spec.args = {"-c", "echo hello; exit 3"};
#endif
    spec.captureOutput = true;
    auto r = runProcess(spec);
    REQUIRE(r);
    CHECK(r->exitCode == 3);
    CHECK(r->output.starts_with("hello"));
}

TEST_CASE("runProcess passes an explicit environment") {
    ProcessSpec spec;
    Environment env = currentEnvironment();
    env.emplace_back("CMAKEPLUS_TEST_VAR", "value 42");
    spec.env = env;
#ifdef _WIN32
    spec.exe = "cmd.exe";
    spec.args = {"/d", "/c", "echo %CMAKEPLUS_TEST_VAR%"};
#else
    spec.exe = "/bin/sh";
    spec.args = {"-c", "echo $CMAKEPLUS_TEST_VAR"};
#endif
    spec.captureOutput = true;
    auto r = runProcess(spec);
    REQUIRE(r);
    CHECK(r->output.starts_with("value 42"));
}

TEST_CASE("the process tree is killed when the child exits (Job Object / process group)") {
    const fs::path marker = tmpDir("tree") / "grandchild-ran.txt";
    ProcessSpec spec;
#ifdef _WIN32
    // `start /b` leaves a grandchild running after cmd exits; it would create
    // the marker after ~2 seconds unless the job kills it. A script, because
    // cmd does not read the \" quoting that the command line uses.
    const fs::path script = marker.parent_path() / "grandchild.cmd";
    REQUIRE(atomicWrite(script, "@ping -n 3 127.0.0.1 >nul\r\n@echo x> " + marker.string() + "\r\n"));
    spec.exe = "cmd.exe";
    spec.args = {"/d", "/c", "start /b cmd /d /c " + script.string()};
#else
    spec.exe = "/bin/sh";
    spec.args = {"-c", "(sleep 2; echo x > '" + marker.string() + "') >/dev/null 2>&1 &"};
#endif
    spec.timeout = std::chrono::seconds(20);  // a broken command must fail, not hang the suite
    auto r = runProcess(spec);
    REQUIRE(r);
    CHECK_FALSE(r->timedOut);
    std::this_thread::sleep_for(std::chrono::milliseconds(3500));
    CHECK_FALSE(fs::exists(marker));
}

TEST_CASE("runProcess kills the tree and reports a timeout") {
    ProcessSpec spec;
#ifdef _WIN32
    spec.exe = "cmd.exe";
    spec.args = {"/d", "/c", "echo started& ping -n 30 127.0.0.1 >nul"};
#else
    spec.exe = "/bin/sh";
    spec.args = {"-c", "echo started; sleep 30"};
#endif
    spec.captureOutput = true;
    spec.timeout = std::chrono::milliseconds(2000);  // a busy macOS machine took over 300 ms to start the shell
    const auto start = std::chrono::steady_clock::now();
    auto r = runProcess(spec);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    REQUIRE(r);
    CHECK(r->timedOut);
    CHECK(r->output.starts_with("started"));
    CHECK(elapsed < std::chrono::seconds(10));
}

TEST_CASE("runProcess returns when the child exits even if a grandchild holds the output pipe") {
    ProcessSpec spec;
#ifdef _WIN32
    spec.exe = "cmd.exe";
    spec.args = {"/d", "/c", "start /b ping -n 30 127.0.0.1& echo done"};
#else
    spec.exe = "/bin/sh";
    spec.args = {"-c", "sleep 30 & echo done"};
#endif
    spec.captureOutput = true;
    spec.timeout = std::chrono::seconds(20);
    const auto start = std::chrono::steady_clock::now();
    auto r = runProcess(spec);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    REQUIRE(r);
    CHECK_FALSE(r->timedOut);
    CHECK(r->exitCode == 0);
    CHECK(r->output.find("done") != std::string::npos);
    CHECK(elapsed < std::chrono::seconds(10));
}

TEST_CASE("GatedChild waits for the go-ahead") {
    const fs::path d = tmpDir("gate");
    ProcessSpec spec;
#ifdef _WIN32
    // (Only the vendored Ninja reads the handle; the integration tests cover that.)
    spec.exe = "cmd";
    spec.args = {"/c", "if defined GATE exit 7"};
    { REQUIRE(GatedChild::start(spec, "GATE")); }
    auto child = GatedChild::start(spec, "GATE");
    REQUIRE(child);
    CHECK(child->finish() == 7);
#else
    spec.exe = "sh";
    // Leaves with 7 when told to go on, writes nothing when the gate just closes.
    spec.args = {"-c", "eval \"read -r x <&$GATE\"; [ \"$x\" = 1 ] && echo ran > ran && exit 7; exit 0"};
    spec.cwd = d;
    { REQUIRE(GatedChild::start(spec, "GATE")); }
    CHECK_FALSE(statFile(d / "ran").exists);
    auto child = GatedChild::start(spec, "GATE");
    REQUIRE(child);
    CHECK_FALSE(statFile(d / "ran").exists);
    CHECK(child->finish() == 7);
    CHECK(statFile(d / "ran").exists);
#endif
    CHECK(memoryMiB() > 0);
}

TEST_CASE("findOnPath and environment access") {
#ifdef _WIN32
    CHECK(findOnPath("cmd").has_value());
    CHECK(getEnv("SystemRoot").has_value());
#else
    CHECK(findOnPath("sh").has_value());
    CHECK(getEnv("PATH").has_value());
#endif
    CHECK_FALSE(findOnPath("definitely-not-a-real-program-xyz").has_value());
    CHECK_FALSE(getEnv("CMAKEPLUS_SURELY_UNSET_VARIABLE").has_value());
}

TEST_CASE("UTF-8 path conversion round-trips") {
    const std::string s = "dir/\xC3\xA6\xC3\xB8\xC3\xA5/\xE6\x97\xA5\xE6\x9C\xAC.cpp";
    CHECK(toUtf8(fromUtf8(s)) == s);
    const fs::path d = tmpDir("utf8");
    const fs::path f = d / fromUtf8("\xC3\xA6\xC3\xB8\xC3\xA5.txt");
    REQUIRE(atomicWrite(f, "x"));
    CHECK(statFile(f).exists);
}
