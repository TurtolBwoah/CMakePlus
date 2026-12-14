// GCC / Clang option mapping (Doc 4 §4.B.5). M1 ships this minimal backend so
// CMake+ can build and test itself on Linux; full Linux support is M4.
#include <cmakeplus/toolchain/toolchain.hpp>

#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <format>
#include <optional>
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
                {"linker", install_.linker.empty() ? "default (bfd)" : install_.linker},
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
        if (o.debugInfo != DebugInfo::None) a.push_back("-g");
        // Split DWARF: the .dwo goes next to the object (same stem). Not for
        // precompiled headers, which have no object.
        const bool split = o.debugInfo == DebugInfo::Split && !(o.pch && o.pch->mode == PchOptions::Mode::Create);
        if (split) {
            a.push_back("-gsplit-dwarf");
            inv.implicitOutputs.push_back(std::filesystem::path(r.object).replace_extension(".dwo").generic_string());
        }
        if (!isDebugRuntime(o.runtime)) a.push_back("-DNDEBUG");
        if (o.positionIndependent) a.push_back("-fPIC");
        if (!o.pathMapRoot.empty()) a.push_back("-ffile-prefix-map=" + o.pathMapRoot + "=.");
        if (o.timeTrace && install_.family == Family::Clang) a.push_back("-ftime-trace");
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
        if (o.stdModule && o.language == Language::Cxx) {
            if (o.stdModule->mode == StdModuleOptions::Mode::Build) {
                // One step writes the object (module initializer) and the BMI.
                a.insert(a.end(), {"-Wno-reserved-module-identifier", "-fmodule-output=" + o.stdModule->bmi});
            } else {
                a.push_back("-fmodule-file=std=" + o.stdModule->bmi);
            }
        }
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

    std::expected<std::string, std::string> stdModuleSource(const CompileOptions& o) const override {
        if (install_.family != Family::Clang)
            return std::unexpected("GCC builds of import std are not supported yet (GCC 15's bits/std.cc); use Clang with libc++");
        if (std::ranges::find(o.extraFlags, "-stdlib=libc++") == o.extraFlags.end())
            return std::unexpected("with Clang, import std needs libc++ (libstdc++ has no std module): add \"-stdlib=libc++\" "
                                   "to compile_options and link_options");
        if (!stdModuleJson_) {
            stdModuleJson_ = std::string();
            platform::ProcessSpec spec;
            spec.exe = platform::fromUtf8(install_.cxx);
            spec.args = {"-stdlib=libc++", "-print-file-name=libc++.modules.json"};
            spec.captureOutput = true;
            if (auto r = platform::runProcess(spec); r && r->exitCode == 0) {
                std::string p = r->output;
                while (!p.empty() && (p.back() == '\n' || p.back() == '\r')) p.pop_back();
                stdModuleJson_ = p;
            }
        }
        const std::string& json = *stdModuleJson_;
        // Clang prints the bare name when it finds no such file.
        std::optional<std::string> text;
        if (!json.empty() && json != "libc++.modules.json")
            if (auto t = platform::readFile(platform::fromUtf8(json))) text = std::move(*t);
        if (!text)
            return std::unexpected(std::format("{} has no libc++.modules.json (libc++ 17 or later ships the std module)",
                                               install_.cxx));
        // {"logical-name": "std", "source-path": "../share/libc++/v1/std.cppm", ...}
        const auto at = text->find("\"std\"");
        const auto key = at == std::string::npos ? at : text->find("\"source-path\"", at);
        const auto q1 = key == std::string::npos ? key : text->find('"', text->find(':', key) + 1);
        const auto q2 = q1 == std::string::npos ? q1 : text->find('"', q1 + 1);
        if (q2 == std::string::npos) return std::unexpected(std::format("{} does not list the std module", json));
        const std::filesystem::path src =
            (platform::fromUtf8(json).parent_path() / platform::fromUtf8(text->substr(q1 + 1, q2 - q1 - 1))).lexically_normal();
        if (!platform::statFile(src).exists) return std::unexpected(std::format("{} names {}, which does not exist", json, platform::toUtf8(src)));
        return platform::toUtf8(src);
    }

    RspInvocation link(const LinkOptions& o, const LinkRequest& r, const std::string& rspPath) const override {
        RspInvocation inv;
        inv.argv = {install_.cxx, "@" + rspPath};
        std::vector<std::string> args;
        if (o.kind == BinaryKind::SharedLibrary) {
            args.push_back("-shared");
            if (!r.soname.empty()) args.push_back("-Wl,-soname," + r.soname);
        }
        if (!install_.linker.empty()) args.push_back("-fuse-ld=" + install_.linker);
        // Executables and shared libraries find sibling shared libraries.
        args.push_back("-Wl,-rpath,$ORIGIN");
        if (o.debugInfo != DebugInfo::None) args.push_back("-g");
        // A GDB index: debuggers then need not open every .dwo to start.
        if (o.debugInfo == DebugInfo::Split && !install_.linker.empty()) args.push_back("-Wl,--gdb-index");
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
        // T/--thin (Doc 19 P12): the archive lists member paths instead of
        // copying them. CMake+ never installs archives, so every one is internal.
        const bool llvm = std::filesystem::path(install_.ar).filename().string().find("llvm-ar") != std::string::npos;
        inv.argv = llvm ? std::vector<std::string>{install_.ar, "qcsD", "--thin", r.output, "@" + rspPath}
                        : std::vector<std::string>{install_.ar, "qcsDT", r.output, "@" + rspPath};
        inv.removeOutputFirst = true;
        for (const auto& obj : r.objects) inv.rspContent += rspQuote(obj, install_.family) + "\n";
        return inv;
    }

private:
    GccInstall install_;
    mutable std::optional<std::string> stdModuleJson_;  // libc++.modules.json, looked up once
    ToolFingerprint fp_;
    Naming naming_;
    std::vector<std::pair<std::string, std::string>> env_;
};

}  // namespace

std::unique_ptr<Toolchain> makeGcc(GccInstall install) {
    return std::make_unique<GccToolchain>(std::move(install));
}

}  // namespace cmakeplus::toolchain
