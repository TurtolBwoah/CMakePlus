// Which functions a test ran, and whether any of them changed since: a test
// whose program was linked again need not run when nothing it executes is
// different. x86-64 Linux with GCC or Clang; elsewhere there are no footprints
// and tests run as their programs change.
//
// The functions come from breakpoints: `cmakeplus __footprint` starts the
// test with one on every function and takes each off when it is hit, so the
// test needs no special build and a function costs time once.
//
// They are compared in the object files, where addresses are still names: the
// machine code of every function that ran, and all data it can reach from
// there, contents and names. A test without a changed one takes the same path
// through the same code again.
#pragma once

#include <cmakeplus/graph/graph.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::testrun {

struct Footprint {
    std::vector<std::uint64_t> functions;  // sorted ids
    std::string state;                     // of these functions and what they refer to; "": unknown
    std::string rest;                      // PassKeys::rest of the run

    // The file is empty when there is none or it is damaged: state is "" then.
    [[nodiscard]] static Footprint load(const std::filesystem::path& file);
    [[nodiscard]] diag::Result<void> save(const std::filesystem::path& file) const;
};

// The functions of one object file and what they refer to (exposed for tests).
struct ObjectCode {
    struct Definition {
        std::uint64_t id = 0;         // of its name; for a local one also of the object
        std::uint64_t localName = 0;  // of the name alone; 0 when others can use it
        std::uint64_t content = 0;    // code or data, with names in the place of addresses
        std::uint32_t firstRef = 0, lastRef = 0;
        bool code = false;
        bool readsProgram = false;  // names /proc/self: may read what the footprint does not cover
    };
    struct Reference {
        std::uint64_t id = 0;
        bool inside = false;  // not to a function's start: its code belongs to the referrer
    };
    std::vector<Definition> definitions;
    std::vector<Reference> references;
    std::optional<std::uint64_t> root;  // what takes effect without being called: constructors, for example
};
// nullopt: not a file that this can read (link-time optimization, another machine).
[[nodiscard]] std::optional<ObjectCode> readObjectCode(std::string_view bytes, std::string_view name);
// The id of a function other objects can use.
[[nodiscard]] std::uint64_t symbolId(std::string_view name);

class Footprints {
public:
    explicit Footprints(const graph::Graph& g);
    ~Footprints();
    Footprints(const Footprints&) = delete;
    Footprints& operator=(const Footprints&) = delete;

    // Whether this test can run with breakpoints: a sanitizer's leak check cannot.
    [[nodiscard]] bool usable(const std::string& target) const;
    // Reads the object files of these test targets (all cores).
    void load(std::span<const std::string> targets);
    // The footprint of a run of a loaded target that entered the functions with these names.
    [[nodiscard]] Footprint of(const std::string& target, std::span<const std::string> names) const;
    // What Footprint::state would be now for the same functions.
    [[nodiscard]] std::string stateOf(const std::string& target, std::span<const std::uint64_t> functions) const;

private:
    struct State;
    std::unique_ptr<State> s_;
};

}  // namespace cmakeplus::testrun
