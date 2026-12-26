#pragma once
// `[defaults] project_pch`: precompiled headers of the project's own headers,
// picked by reading the sources (docs/design/adr-009). A source uses one only
// when it includes every header in it anyway, and when no macro could make a
// header mean something else because it now comes first. So nothing new becomes
// visible to a source, and an edit to a header rebuilds what it rebuilt before.

#include <cmakeplus/model/model.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::model {

// What the preprocessor lines of a file say, as far as they can be told
// without running the compiler.
struct HeaderScan {
    enum class Kind : std::uint8_t { Include, Define, Undef, Pack };
    struct Item {
        Kind kind = Kind::Include;
        bool quoted = false;  // Include: "name", not <name>
        // Always reached when the file is read; Include: and not inside braces
        // (`extern "C" { #include ... }`).
        bool sure = false;
        bool nested = false;  // inside braces
        std::string name;     // Include: the header; Define, Undef: the macro
        friend bool operator==(const Item&, const Item&) = default;
    };
    std::vector<Item> items;                // in file order; lines of other platforms left out
    std::vector<std::uint64_t> identifiers; // hashes (macroId) of all identifiers, sorted
    std::size_t codeBytes = 0;              // without comments, white space and directives
    bool guarded = false;                   // including it twice does nothing
};
struct ScanTarget {
    bool windows = false, apple = false, msvc = false, clang = false;
    std::string os{};  // as [[when]] names it; empty: not known
    std::string arch;  // as vcpkg names it ("x64", "arm64"); empty: not known
    std::optional<bool> debugRuntime{};  // Windows: whether the compiler defines _DEBUG; empty: not known
    // All macros that the project defines (macroId), if that is known: then
    // others count as undefined, except for names a library or compiler may use.
    const std::set<std::uint64_t>* macros = nullptr;
    const std::set<std::uint64_t>* defined = nullptr;  // and those that are always defined
    bool baseline = false;  // no flag turns on more than the oldest x64 processor has
};
[[nodiscard]] HeaderScan scanHeader(std::string_view text, const ScanTarget& target);
[[nodiscard]] std::uint64_t macroId(std::string_view name) noexcept;

// The choice, kept in the build folder: later plans only repair it, because
// a precompiled header that changes compiles everything that uses it again.
struct ProjectPchState {
    struct Group {
        std::string key;                 // the compile settings it was made for
        std::vector<std::string> roots;  // absolute, in include order
        std::set<std::string> sources;   // absolute
        std::optional<std::size_t> base{};  // adds to that one of `groups`, before it, with the same key
        friend bool operator==(const Group&, const Group&) = default;
    };
    std::vector<Group> groups;
    std::map<std::string, std::size_t> decided;                 // settings already looked at -> sources then
    std::map<std::string, std::vector<std::string>> stdHeaders; // by target
    std::map<std::string, std::string> files;                   // scanned file -> scanFingerprint
    friend bool operator==(const ProjectPchState&, const ProjectPchState&) = default;

    [[nodiscard]] std::string serialize() const;
    [[nodiscard]] static ProjectPchState parse(std::string_view text);  // damaged: empty
};
// Of the lines the choice depends on.
[[nodiscard]] std::string scanFingerprint(const HeaderScan& scan);

// Fills in ProjectModel::projectPchs and SourceFile::projectPch. `unsafe`:
// sources that did not compile with one. `scanCache`: a folder that keeps what
// was read in system headers (Windows); empty: none.
void chooseProjectPchs(ProjectModel& pm, const toolchain::Toolchain& tc, const std::set<std::string>& unsafe,
                       ProjectPchState& state, const std::filesystem::path& scanCache = {});

[[nodiscard]] ScanTarget scanTargetOf(const toolchain::Toolchain& tc, std::optional<bool> debugRuntime = {});

// The compile settings that a precompiled header of standard headers depends
// on: without include folders and without defines that they cannot test.
[[nodiscard]] toolchain::CompileOptions stdPchOptions(const toolchain::CompileOptions& c);
// True when one of the include folders holds a file named like one of the
// standard headers: then <name> may resolve to that file.
[[nodiscard]] bool shadowsStdHeader(const toolchain::CompileOptions& c, const std::vector<std::string>& headers);

}  // namespace cmakeplus::model
