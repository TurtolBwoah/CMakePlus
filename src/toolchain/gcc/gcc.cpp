// GCC / Clang option mapping (Doc 4 §4.B.5). M1 ships this minimal backend so
// CMake+ can build and test itself on Linux; full Linux support is M4.
#include <cmakeplus/toolchain/toolchain.hpp>

#include "../detail/cache.hpp"
#include "../detail/clang_modules.hpp"

#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <format>
#include <map>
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
        naming_ = Naming{".o", "", "lib", ".a", "lib", ".so", false, "", ".gch", false, install_.family == Family::Clang};
        naming_.pchDefinesAfter = install_.family == Family::Gcc;
        // Clang tools that read the header as text do not know the pragma.
        if (!install_.pchPlugin.empty()) naming_.pchEnd = "#ifndef __clang__\n#pragma cmakeplus instantiate\n#endif\n";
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

    std::vector<std::string> systemIncludeDirs() const override { return install_.includeDirs; }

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
                {"lto linker", !install_.ltoLinker ? "none" : install_.ltoLinker->empty() ? "default (bfd)" : *install_.ltoLinker},
                {"version", install_.version},
                {"target", install_.targetTriple},
                {"pch plugin", install_.pchPlugin.empty() ? "none" : install_.pchPlugin},
                {"fingerprint", fp_.hash.hexPrefix(16)}};
    }

    CompileInvocation compile(const CompileOptions& o, const CompileRequest& r) const override {
        CompileInvocation inv;
        inv.depsStyle = DepsStyle::GccDepfile;
        auto& a = inv.argv;
        if (o.language == Language::Cxx) {
            a.push_back(install_.cxx);
            switch (o.cxxStd) {
                case CxxStd::Cxx11: a.push_back("-std=c++11"); break;
                case CxxStd::Cxx14: a.push_back("-std=c++14"); break;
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
        a.push_back(optimizeFlag(o.optimize));
        if (o.lto != Lto::Off) {
            a.push_back(ltoFlag(o.lto));
            // GCC names its LTO sections with a random number; the object's
            // path instead keeps objects reproducible.
            if (install_.family == Family::Gcc) {
                std::string_view seed = r.object;
                if (!o.pathMapRoot.empty() && seed.starts_with(o.pathMapRoot)) seed.remove_prefix(o.pathMapRoot.size());
                a.push_back(std::format("-frandom-seed={}", seed));
            }
        }
        if (o.debugInfo != DebugInfo::None) {
            a.push_back(o.debugInfo == DebugInfo::Lines ? "-g1" : "-g");
            // No checksums of the sources in debug info, so that an edit to a
            // comment leaves the object as it is and need not compile at all
            // (Doc 19 P3); GCC writes none either. A compile option can turn
            // them on again. Clang accepts "none" since version 21.
            if (install_.family == Family::Clang && majorVersion(install_.version) >= 21) a.insert(a.end(), {"-Xclang", "-gsrc-hash=none"});
        }
        // Split DWARF: the .dwo goes next to the object (same stem). Not for
        // precompiled headers, which have no object.
        const bool split = o.debugInfo == DebugInfo::Split && !(o.pch && o.pch->mode == PchOptions::Mode::Create);
        if (split) {
            a.push_back("-gsplit-dwarf");
            inv.implicitOutputs.push_back(std::filesystem::path(r.object).replace_extension(".dwo").generic_string());
        }
        // The assembler works while the compiler still writes, without a file in
        // between. Clang assembles by itself.
        if (install_.family == Family::Gcc) a.push_back("-pipe");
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
        if (o.modules && o.language == Language::Cxx) {
            const auto& m = *o.modules;
            const bool exports = m.unit != ModuleOptions::Unit::None;
            if (install_.family == Family::Gcc) {
                // GCC reads and writes BMIs where the map file says, and its
                // depfile would hold make rules that Ninja cannot parse.
                a.insert(a.end(), {majorVersion(install_.version) >= 15 ? "-fmodules" : "-fmodules-ts",
                                   "-fmodule-mapper=" + m.mapFile, "-Mno-modules", "-x", "c++"});
                // Everything waits for the std module: 7% sooner with less garbage collection, for 40 MB more memory.
                if (exports && m.name == "std") a.insert(a.end() - 2, "--param=ggc-min-heapsize=524288");
            } else {
                appendClangModuleFlags(a, m, majorVersion(install_.version));
                a.insert(a.end(), {"-x", exports ? "c++-module" : "c++"});
            }
        }
        if (o.pch && o.language == Language::Cxx) {
            if (o.pch->mode == PchOptions::Mode::Create) {
                // Templates the headers use are instantiated once here, not in every
                // source (MSVC always does this, and CMake asks for it too).
                if (install_.family == Family::Clang && majorVersion(install_.version) >= 11)
                    a.push_back("-fpch-instantiate-templates");
                // Clang records each header's mtime in the PCH and refuses it when
                // one differs, although CMake+ rebuilds or restores PCHs by
                // content: a checkout that rewrites a header would break the build.
                if (install_.family == Family::Clang) a.insert(a.end(), {"-Xclang", "-fno-pch-timestamp"});
                if (!o.pch->base.empty()) a.insert(a.end(), {"-Winvalid-pch", "-include", o.pch->base});
                if (!install_.pchPlugin.empty()) a.push_back("-fplugin=" + install_.pchPlugin);
                // The header itself is the translation unit; GCC and Clang write the .gch named by -o.
                a.insert(a.end(), {"-MD", "-MF", r.depfile, "-x", "c++-header", "-c", r.source, "-o", r.object});
                return inv;
            }
            // GCC and Clang look for <header>.gch first; -Winvalid-pch says why one is not used.
            a.insert(a.end(), {"-Winvalid-pch", "-include", o.pch->header});
            if (!o.pch->defines.empty()) a.insert(a.end(), {"-include", o.pch->defines});
        }
        a.insert(a.end(), {"-MD", "-MF", r.depfile, "-c", r.source, "-o", r.object});
        return inv;
    }

    std::expected<std::string, std::string> stdModuleSource(const CompileOptions& o) const override {
        const bool gcc = install_.family == Family::Gcc;
        const bool libcxx = !gcc && std::ranges::find(o.extraFlags, "-stdlib=libc++") != o.extraFlags.end();
        const std::string name = libcxx ? "libc++.modules.json" : "libstdc++.modules.json";
        // The options can choose another standard library (--gcc-install-dir, --sysroot).
        const auto [known, isNew] = stdModuleJson_.try_emplace(o.extraFlags);
        if (isNew) {
            platform::ProcessSpec spec;
            spec.exe = platform::fromUtf8(install_.cxx);
            spec.args = o.extraFlags;
            spec.args.push_back("-print-file-name=" + name);
            spec.captureOutput = true;
            if (auto r = platform::runProcess(spec); r && r->exitCode == 0) {
                std::string p = r->output;
                while (!p.empty() && (p.back() == '\n' || p.back() == '\r')) p.pop_back();
                known->second = p;
            }
        }
        const std::string& json = known->second;
        // The compiler prints the bare name when it finds no such file.
        std::optional<std::string> text;
        if (!json.empty() && json != name)
            if (auto t = platform::readFile(platform::fromUtf8(json))) text = std::move(*t);
        if (!text) {
            if (gcc) return std::unexpected(std::format("{} has no {} (GCC 15 or later ships the std module)", install_.cxx, name));
            if (libcxx) return std::unexpected(std::format("{} has no {} (libc++ 17 or later ships the std module)", install_.cxx, name));
            return std::unexpected(std::format("{} has no {} (libstdc++ 15 or later ships the std module); to use libc++ instead, add "
                                               "\"-stdlib=libc++\" to compile_options and link_options", install_.cxx, name));
        }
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

    std::string bmiSuffix() const override { return install_.family == Family::Gcc ? ".gcm" : ".pcm"; }
    std::optional<std::string> moduleMap(const ModuleOptions& m) const override {
        if (install_.family != Family::Gcc) return std::nullopt;
        std::string text;
        if (m.unit != ModuleOptions::Unit::None) text += m.name + " " + m.bmi + "\n";
        for (const auto& [name, bmi] : m.imports) text += name + " " + bmi + "\n";
        return text;
    }

    bool supportsLto() const override {
        return install_.ltoLinker.has_value();
    }

    RspInvocation link(const LinkOptions& o, const LinkRequest& r, const std::string& rspPath) const override {
        RspInvocation inv;
        inv.argv = {install_.cxx, "@" + rspPath};
        std::vector<std::string> args;
        if (o.kind == BinaryKind::SharedLibrary) {
            args.push_back("-shared");
            if (!r.soname.empty()) args.push_back("-Wl,-soname," + r.soname);
        }
        const bool lto = o.lto != Lto::Off && supportsLto();
        const std::string& linker = lto ? *install_.ltoLinker : install_.linker;
        if (!linker.empty()) args.push_back("-fuse-ld=" + linker);
        if (lto) {
            // The link generates the code, so it gets the optimization level.
            args.push_back(ltoFlag(o.lto));
            args.push_back(optimizeFlag(o.optimize));
            if (!o.pathMapRoot.empty()) args.push_back("-ffile-prefix-map=" + o.pathMapRoot + "=.");
            if (o.lto == Lto::Thin && install_.family == Family::Clang && linker == "lld" && !r.ltoCache.empty())
                // Not -Wl, which splits paths at commas.
                args.insert(args.end(), {"-Xlinker", "--thinlto-cache-dir=" + r.ltoCache});
        }
        // Executables and shared libraries find sibling shared libraries.
        args.push_back("-Wl,-rpath,$ORIGIN");
        if (o.debugInfo != DebugInfo::None) args.push_back("-g");
        // A GDB index: debuggers then need not open every .dwo to start.
        if (o.debugInfo == DebugInfo::Split && !linker.empty()) args.push_back("-Wl,--gdb-index");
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
    static std::string optimizeFlag(Optimize o) {
        switch (o) {
            case Optimize::None: return "-O0";
            case Optimize::Size: return "-Os";
            case Optimize::Speed: return "-O2";
            case Optimize::Max: return "-O3";
        }
        return "-O0";
    }
    std::string ltoFlag(Lto l) const {
        if (install_.family == Family::Gcc) return "-flto=auto";  // auto: the link uses every core
        return l == Lto::Thin ? "-flto=thin" : "-flto";
    }

    GccInstall install_;
    mutable std::map<std::vector<std::string>, std::string> stdModuleJson_;  // the library's modules.json per compile_options
    ToolFingerprint fp_;
    Naming naming_;
    std::vector<std::pair<std::string, std::string>> env_;
};

}  // namespace

std::unique_ptr<Toolchain> makeGcc(GccInstall install) {
    return std::make_unique<GccToolchain>(std::move(install));
}

}  // namespace cmakeplus::toolchain
