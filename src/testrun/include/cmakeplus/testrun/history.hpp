// What `cmakeplus test` remembers between runs (out/<config>/tests.txt): how
// long each test took and whether it passed, to order the next run; and for a
// test that declares its `inputs`, a hash of them, so that its pass can stand.
#pragma once

#include <cmakeplus/fp/hash.hpp>
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/testrun/testrun.hpp>

#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <string>

namespace cmakeplus::testrun {

class History {
public:
    // Empty when there is no file or it is damaged: tests then just run.
    [[nodiscard]] static History load(const std::filesystem::path& file);
    [[nodiscard]] diag::Result<void> save(const std::filesystem::path& file) const;

    // Fills in lastDuration, failedLast and urgent.
    void apply(TestCase& tc) const;
    // True when the test passed last time with this passKeys().local.
    [[nodiscard]] bool passStands(const TestCase& tc, const std::string& key) const;
    [[nodiscard]] bool passedLast(const TestCase& tc) const;
    // `key`: the test's passKeys().local if it was the same before and after the run, else "".
    void record(const TestCase& tc, const TestResult& r, const std::string& key);

private:
    struct Entry {
        bool passed = false;
        std::chrono::milliseconds work{0};
        std::string program;  // signature of the executable
        std::string passKey;
    };
    std::map<std::string, Entry> entries_;  // by test name
};

struct PassKeys {
    std::string local;                   // for the History; "": the test must run
    std::string rest;                    // like local, without the program itself
    std::optional<fp::Hash256> shared;   // for the cache, when `root` is given
};

// Hashes of everything a test with declared `inputs` depends on: the contents
// of its program, shared libraries, runtime files and inputs, its arguments,
// folder and environment. Empty when it declares none or one cannot be read or
// found out: the test must run.
//
// Other folders and machines can use the shared one: paths under `root` (when
// it is not "") are relative to it, and of the environment only the variables
// count whose names are in the program or its libraries, and those that the
// loader, the C and C++ libraries and the test frameworks read.
[[nodiscard]] PassKeys passKeys(const TestCase& tc, const platform::Environment& env, const std::optional<std::string>& root = std::nullopt);

}  // namespace cmakeplus::testrun
