// GCC / Clang option mapping (Doc 4 §4.B.5). M1 ships this minimal backend so
// CMake+ can build and test itself on Linux; full Linux support is M4.
#include <cmakeplus/toolchain/toolchain.hpp>

#include <format>
#include <tuple>

namespace cmakeplus::toolchain {

namespace {

class GccToolchain final : public Toolchain {
public:
    explicit GccToolchain(GccInstall i) : install_(std::move(i)) {
        fp_.hash = install_.fingerprint;
        fp_.version = install_.version;
        fp_.targetTriple = install_.targetTriple;
        naming_ = Naming{".o", "", "lib", ".a", "lib", ".so", false, "", ".gch", false};
    }

    Family family() const noexcept override { return install_.family; }
    const ToolFingerprint& fingerprint() const noexcept override { return fp_; }
    const Naming& naming() const noexcept override { return naming_; }
    RspEncoding rspEncoding() const noexcept override { return RspEncoding::Utf8; }
    const std::vector<std::pair<std::string, std::string>>& environment() const noexcept override {
        return env_;
    }

    std::string describe() const override {
        return std::format("{} {} ({})", install_.family == Family::Clang ? "Clang" : "GCC",
                           install_.version, install_.targetTriple);
    }

    PackageBuildInfo packageBuildInfo() const override {
        PackageBuildInfo p;
        p.cc = install_.cc;
        p.cxx = install_.cxx;
        std::tie(p.arch, p.system) = vcpkgArchAndSystem(install_.targetTriple);
        return p;
    }

    std::vector<std::pair<std::string, std::string>> details() const override {
        return {{"c compiler", install_.cc},
                {"c++ compiler", install_.cxx},
                {"archiver", install_.ar},
                {"version", install_.version},
                {"target", install_.targetTriple},
                {"fingerprint", fp_.hash.hexPrefix(16)}};
    }

    CompileInvocation compile(const CompileOptions& o, const CompileRequest& r) const override {
        CompileInvocation inv;
        inv.depsStyle = DepsStyle::GccDepfile;
        auto& a = inv.argv;
        if (o.language == Language::Cxx) {
            a.push_back(install_.cxx);
            switch (o.cxxStd) {
                case CxxStd::Cxx17: a.push_back("-std=c++17"); break;
                case CxxStd::Cxx20: a.push_back("-std=c++20"); break;
                case CxxStd::Cxx23: a.push_back("-std=c++23"); break;
                case CxxStd::Cxx26: a.push_back("-std=c++2c"); break;
            }
            if (!o.exceptions) a.push_back("-fno-exceptions");
            if (!o.rtti) a.push_back("-fno-rtti");
        } else {
            a.push_back(install_.cc);
            if (o.cStd) {
                switch (*o.cStd) {
                    case CStd::C11: a.push_back("-std=c11"); break;
                    case CStd::C17: a.push_back("-std=c17"); break;
                    case CStd::C23: a.push_back("-std=c2x"); break;
                }
            }
        }
        switch (o.warnings) {
            case Warnings::Off: a.push_back("-w"); break;
            case Warnings::Default: break;
            case Warnings::High: a.insert(a.end(), {"-Wall", "-Wextra"}); break;
            case Warnings::Max: a.insert(a.end(), {"-Wall", "-Wextra", "-Wpedantic", "-Wconversion"}); break;
        }
        if (o.warningsAsErrors) a.push_back("-Werror");
        switch (o.optimize) {
            case Optimize::None: a.push_back("-O0"); break;
            case Optimize::Size: a.push_back("-Os"); break;
            case Optimize::Speed: a.push_back("-O2"); break;
            case Optimize::Max: a.push_back("-O3"); break;
        }
        if (o.debugInfo == DebugInfo::Embedded) a.push_back("-g");
        if (!isDebugRuntime(o.runtime)) a.push_back("-DNDEBUG");
        if (o.positionIndependent) a.push_back("-fPIC");
        for (const auto& d : o.defines) a.push_back("-D" + d);
        for (const auto& inc : o.includes) {
            if (inc.external) {
                a.push_back("-isystem");
                a.push_back(inc.path);
            } else {
                a.push_back("-I" + inc.path);
            }
        }
        a.insert(a.end(), o.extraFlags.begin(), o.extraFlags.end());
        if (o.pch && o.language == Language::Cxx) {
            if (o.pch->mode == PchOptions::Mode::Create) {
                // The header itself is the translation unit; GCC and Clang write the .gch named by -o.
                a.insert(a.end(), {"-MD", "-MF", r.depfile, "-x", "c++-header", "-c", r.source, "-o", r.object});
                return inv;
            }
            // GCC and Clang look for <header>.gch first; -Winvalid-pch says why one is not used.
            a.insert(a.end(), {"-Winvalid-pch", "-include", o.pch->header});
        }
        a.insert(a.end(), {"-MD", "-MF", r.depfile, "-c", r.source, "-o", r.object});
        return inv;
    }

    RspInvocation link(const LinkOptions& o, const LinkRequest& r, const std::string& rspPath) const override {
        RspInvocation inv;
        inv.argv = {install_.cxx, "@" + rspPath};
        std::vector<std::string> args;
        if (o.kind == BinaryKind::SharedLibrary) {
            args.push_back("-shared");
            if (!r.soname.empty()) args.push_back("-Wl,-soname," + r.soname);
        }
        // Executables and shared libraries find sibling shared libraries.
        args.push_back("-Wl,-rpath,$ORIGIN");
        if (o.debugInfo == DebugInfo::Embedded) args.push_back("-g");
        args.insert(args.end(), o.extraFlags.begin(), o.extraFlags.end());
        args.push_back("-o");
        args.push_back(r.output);
        args.insert(args.end(), r.objects.begin(), r.objects.end());
        for (const auto& lib : r.libraries) {
            // Bare names ("m", "pthread") become -l flags; paths are passed as is.
            if (lib.find('/') == std::string::npos && lib.find('.') == std::string::npos && !lib.starts_with("-"))
                args.push_back("-l" + lib);
            else
                args.push_back(lib);
        }
        for (const auto& x : args) inv.rspContent += rspQuote(x, install_.family) + "\n";
        return inv;
    }

    RspInvocation archive(const ArchiveRequest& r, const std::string& rspPath) const override {
        RspInvocation inv;
        // D: deterministic (zero timestamps/uids). ar updates in place, so the
        // executor deletes the old archive first.
        inv.argv = {install_.ar, "qcsD", r.output, "@" + rspPath};
        inv.removeOutputFirst = true;
        for (const auto& obj : r.objects) inv.rspContent += rspQuote(obj, install_.family) + "\n";
        return inv;
    }

private:
    GccInstall install_;
    ToolFingerprint fp_;
    Naming naming_;
    std::vector<std::pair<std::string, std::string>> env_;
};

}  // namespace

std::unique_ptr<Toolchain> makeGcc(GccInstall install) {
    return std::make_unique<GccToolchain>(std::move(install));
}

}  // namespace cmakeplus::toolchain
