// Module options that Clang and clang-cl share.
#pragma once

#include <cmakeplus/toolchain/toolchain.hpp>

namespace cmakeplus::toolchain {

// Everything but "-x c++-module", which has to come right before the source.
inline void appendClangModuleFlags(std::vector<std::string>& a, const ModuleOptions& m, int version) {
    if (m.unit != ModuleOptions::Unit::None) {
        // One step writes the object (module initializer) and the BMI.
        a.push_back("-fmodule-output=" + m.bmi);
        if (m.name == "std") {
            a.push_back("-Wno-reserved-module-identifier");
        } else if (version >= 17) {
            // Importers take line numbers for debug info from the text of the
            // interface and its headers. With the text in the BMI they stay
            // right when a comment changed since and the BMI was kept (Doc 19 P3).
            a.insert(a.end(), {"-Xclang", "-fmodules-embed-all-files"});
        }
    }
    // shortcut: about 100 bytes per module on the command line, too long for Windows (32 KB) from
    // some 300 imported modules on; use a response file then.
    for (const auto& [name, bmi] : m.imports) a.push_back("-fmodule-file=" + name + "=" + bmi);
}

}  // namespace cmakeplus::toolchain
