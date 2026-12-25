#include <cmakeplus/toolchain/toolchain.hpp>

#include <cmakeplus/platform/process.hpp>

#include <charconv>

namespace cmakeplus::toolchain {

int majorVersion(std::string_view version) {
    int v = 0;
    std::from_chars(version.data(), version.data() + version.size(), v);
    return v;
}

std::pair<std::string, std::string> vcpkgArchAndSystem(std::string_view triple) {
    std::string arch = "x64";
    if (triple.starts_with("aarch64") || triple.starts_with("arm64")) arch = "arm64";
    else if (triple.starts_with("i386") || triple.starts_with("i686") || triple.starts_with("x86-")) arch = "x86";
    std::string system = "linux";
    if (triple.find("windows") != std::string_view::npos || triple.find("mingw") != std::string_view::npos)
        system = "windows";
    else if (triple.find("apple") != std::string_view::npos || triple.find("darwin") != std::string_view::npos)
        system = "osx";
    return {arch, system};
}

std::vector<std::string> CompileOptions::differencesFrom(const CompileOptions& o) const {
    std::vector<std::string> d;
    auto cmp = [&](bool same, const char* what) {
        if (!same) d.emplace_back(what);
    };
    cmp(cxxStd == o.cxxStd, "C++ standard");
    cmp(cStd == o.cStd, "C standard");
    cmp(optimize == o.optimize, "optimization");
    cmp(debugInfo == o.debugInfo, "debug info");
    cmp(runtime == o.runtime, "runtime library");
    cmp(lto == o.lto, "link-time optimization");
    cmp(warnings == o.warnings && warningsAsErrors == o.warningsAsErrors, "warnings");
    cmp(exceptions == o.exceptions, "exceptions");
    cmp(rtti == o.rtti, "RTTI");
    cmp(conformance == o.conformance, "conformance mode");
    cmp(utf8 == o.utf8, "UTF-8 source charset");
    cmp(deterministic == o.deterministic, "deterministic output");
    cmp(positionIndependent == o.positionIndependent, "position-independent code (-fPIC: static and shared libraries use it, executables do not)");
    cmp(defines == o.defines, "defines");
    cmp(includes == o.includes, "include folders");
    cmp(extraFlags == o.extraFlags, "compile_options");
    return d;
}

std::string_view toString(Family f) noexcept {
    switch (f) {
        case Family::Msvc: return "msvc";
        case Family::ClangCl: return "clang-cl";
        case Family::Clang: return "clang";
        case Family::Gcc: return "gcc";
    }
    return "?";
}

std::string encodeRsp(std::string_view utf8, RspEncoding enc) {
    if (enc == RspEncoding::Utf8) return std::string(utf8);
    // UTF-8 -> UTF-16LE with BOM. Invalid sequences become U+FFFD.
    std::string out = "\xFF\xFE";
    auto put = [&](char16_t u) {
        out += static_cast<char>(u & 0xFF);
        out += static_cast<char>(u >> 8);
    };
    std::size_t i = 0;
    while (i < utf8.size()) {
        const auto c = static_cast<unsigned char>(utf8[i]);
        char32_t cp = 0xFFFD;
        std::size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c >> 5) == 0x6 && i + 1 < utf8.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3F);
            len = 2;
        } else if ((c >> 4) == 0xE && i + 2 < utf8.size()) {
            cp = ((c & 0x0F) << 12) | ((static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(utf8[i + 2]) & 0x3F);
            len = 3;
        } else if ((c >> 3) == 0x1E && i + 3 < utf8.size()) {
            cp = ((c & 0x07) << 18) | ((static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 12) |
                 ((static_cast<unsigned char>(utf8[i + 2]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(utf8[i + 3]) & 0x3F);
            len = 4;
        }
        i += len;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            put(static_cast<char16_t>(0xD800 + (cp >> 10)));
            put(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            put(static_cast<char16_t>(cp));
        }
    }
    return out;
}

std::string rspQuote(std::string_view arg, Family family) {
    if (family == Family::Msvc || family == Family::ClangCl) return platform::quoteArgWindows(arg);
    // GCC/libiberty @file syntax: whitespace separates; '\' escapes any char.
    if (!arg.empty() && arg.find_first_of(" \t\n\r\"'\\") == std::string_view::npos) return std::string(arg);
    std::string out = "\"";
    for (char c : arg) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    out += '"';
    return out;
}

}  // namespace cmakeplus::toolchain
