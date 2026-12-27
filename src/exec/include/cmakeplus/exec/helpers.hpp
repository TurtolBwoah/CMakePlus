// Other computers that compile for this build (`build --with <host>`).
//
// cmakeplus starts itself on each host over SSH, so there is no server to run
// and no key of its own: who may log in may help. The helper keeps a copy of the
// project's files, runs compiles in it through its own cache with portable keys,
// and sends back the result with the content key of every header it read. That
// goes into this computer's cache, where the `__cache` wrapper looks it up by
// its own files: a result made from other sources, headers or another system is
// never found, and the step is compiled here. So is all that fails there.
#pragma once

#include <cmakeplus/exec/ninja.hpp>
#include <cmakeplus/graph/graph.hpp>

#include <memory>
#include <string>
#include <vector>

namespace cmakeplus::exec {

class Helpers {
public:
    // Connects in the background; a build does not wait for it. `jobs`: compiles
    // at a time on this computer (0: as many as cores). The graph must outlive it.
    [[nodiscard]] static Result<std::unique_ptr<Helpers>> start(const graph::Graph& g, const Tools& tools,
                                                                const std::vector<std::string>& hosts, unsigned jobs);
    virtual ~Helpers() = default;
    // For the wrappers' environment variable kHelpersVariable.
    [[nodiscard]] virtual const std::string& address() const = 0;
    // How many steps Ninja may start: the wrappers wait for a free place here or there.
    [[nodiscard]] virtual unsigned jobs() const = 0;
    // What came of it, for the end of the build ("" if nothing).
    [[nodiscard]] virtual std::string summary() = 0;
};

inline constexpr const char* kHelpersVariable = "CMAKEPLUS_HELPERS";

// The other end: `cmakeplus __helper` on a host, on stdin and stdout.
[[nodiscard]] int runHelper();

}  // namespace cmakeplus::exec
