// Which compiles an edit of headers can change (docs/design/adr-011-header-edits.md).
#pragma once

#include <cmakeplus/fp/decls.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace cmakeplus::exec {

struct HeaderChange {
    std::uint32_t file;  // index into HeaderReaders::files
    std::string before;  // its text when the readers were built
    std::string after;
};

struct HeaderReaders {
    struct File {
        std::string path;
        bool project = false;  // otherwise a system or package header, which cannot name anything of the project's
    };
    struct Reader {
        std::vector<std::uint32_t> files;  // everything it read, in that order
        std::string defines;               // from its command line
        std::string object;                // of a build without optimization, where a function that is used has a symbol; or empty
    };
    std::vector<File> files;
    std::vector<Reader> readers;
};

struct HeaderEditPlan {
    std::vector<char> affected;            // per reader; true when in doubt
    std::vector<fp::HeaderEdit> edits;     // per change
    std::string why;                       // for --log=debug, when it gave up on something
};
[[nodiscard]] HeaderEditPlan planHeaderEdits(const std::vector<HeaderChange>& changes, const HeaderReaders& readers);

}  // namespace cmakeplus::exec
