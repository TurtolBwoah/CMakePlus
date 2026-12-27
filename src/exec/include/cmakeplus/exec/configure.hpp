// The header writer behind [[target.X.configure]] (`cmakeplus __configure`).
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::exec {

using ConfigureValues = std::map<std::string, std::string, std::less<>>;

// A CMake configure_file() template with `values` filled in: #cmakedefine,
// #cmakedefine01, @NAME@ and ${NAME}.
[[nodiscard]] std::string renderConfigureTemplate(std::string_view text, const ConfigureValues& values);

// The macro a check sets: "sys/types.h" -> HAVE_SYS_TYPES_H.
[[nodiscard]] std::string checkMacro(std::string_view name);

struct ConfigureRequest {
    std::string templ, output;
    std::string cc;  // C compiler for the checks
    std::vector<std::string> defines, headers, functions, libraries;
    std::vector<std::string> flags{};  // the platform's, for every check
};

// Runs the checks and writes the header. E0609: the compiler cannot run them.
[[nodiscard]] diag::Result<void> runConfigure(const ConfigureRequest& req);

}  // namespace cmakeplus::exec
