// MSVC option mapping (Doc 8 §8.3, §8.4). Pure: produces argv only.
#include "../detail/clang_modules.hpp"

#include <kestrel/fp/path.hpp>
#include <kestrel/platform/fs.hpp>
#include <kestrel/toolchain/toolchain.hpp>

#include <algorithm>
#include <format>
#include <optional>
#include <tuple>

namespace kestrel::toolchain {

namespace {

// MSVC and clang-cl share the option mapping; clang-cl differs in the
// compiler, linker and librarian paths and a few flags (Doc 8 §8.3).
class MsvcToolchain final : public Toolchain {
public:
    explicit MsvcToolchain(MsvcInstall i) : install_(std::move(i)) {
        fp_.hash = install_.fingerprint;
        fp_.version = install_.version;
        fp_.targetTriple = "x86_64-pc-windows-msvc";
        naming_ = Naming{".obj", ".exe", "", ".lib", "", ".dll", true, ".lib", ".pch", true};
        compiler_ = install_.clPath;
        linker_ = install_.linkPath;
        archiver_ = install_.libPath;
    }
    explicit MsvcToolchain(ClangClInstall c) : MsvcToolchain(c.msvc) {
        clang_ = std::move(c);
        fp_.hash = clang_->fingerprint;
        fp_.version = clang_->version;
        compiler_ = clang_->clangClPath;
        linker_ = clang_->linkerPath;
        archiver_ = clang_->archiverPath;
        install_.showIncludesPrefix = "Note: including file:";  // clang-cl's is never localized
        naming_.pchExtends = true;
    }

    Family family() const noexcept override { return clang_ ? Family::ClangCl : Family::Msvc; }
    const ToolFingerprint& fingerprint() const noexcept override { return fp_; }
    const Naming& naming() const noexcept override { return naming_; }
    RspEncoding rspEncoding() const noexcept override { return RspEncoding::Utf16LeBom; }
    const std::vector<std::pair<std::string, std::string>>& environment() const noexcept override {
        return install_.env;
    }
    std::string showIncludesPrefix() const override { return install_.showIncludesPrefix; }

    std::string describe() const override {
        if (clang_)
            return std::format("clang-cl {} with {} (MSVC toolset {}, Windows SDK {})", clang_->version,
                               clang_->lldLink ? "lld-link" : "link.exe", install_.vcToolsVersion,
                               install_.windowsSdkVersion);
        return std::format("MSVC {} (toolset {}, Windows SDK {})", install_.version,
                           install_.vcToolsVersion, install_.windowsSdkVersion);
    }

    std::vector<std::string> systemIncludeDirs() const override {
        std::vector<std::string> dirs;
        if (clang_) {
            const auto bin = fp::normalizePath(clang_->clangClPath);
            const auto root = bin.substr(0, bin.rfind("/bin/"));
            for (const auto& v : {std::to_string(majorVersion(clang_->version)), clang_->version})
                if (dirs.empty())
                    if (auto d = std::format("{}/lib/clang/{}/include", root, v); platform::statFile(platform::fromUtf8(d)).exists)
                        dirs.push_back(std::move(d));
            if (dirs.empty()) return {};
        }
        for (const auto& [k, v] : install_.env) {
            if (fp::asciiLower(k) != "include") continue;
            for (std::string_view rest = v; !rest.empty();) {
                const auto end = rest.find(';');
                if (end != 0) dirs.push_back(fp::normalizePath(rest.substr(0, end)));
                rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);
            }
        }
        return dirs;
    }

    PackageBuildInfo packageBuildInfo() const override {
        PackageBuildInfo p;
        p.cc = p.cxx = install_.clPath;
        std::tie(p.arch, p.system) = vcpkgArchAndSystem(fp_.targetTriple);
        // "14.44.35207" -> "14.44"
        const auto& v = install_.vcToolsVersion;
        const auto dot = v.find('.');
        p.msvcToolsetVersion = dot == std::string::npos ? v : v.substr(0, v.find('.', dot + 1));
        p.vsInstallPath = install_.installationPath;
        return p;
    }

    std::vector<std::pair<std::string, std::string>> details() const override {
        if (clang_)
            return {{"compiler", clang_->clangClPath},
                    {"version", clang_->version},
                    {"linker", clang_->linkerPath},
                    {"librarian", clang_->archiverPath},
                    {"toolset", install_.vcToolsVersion},
                    {"windows sdk", install_.windowsSdkVersion},
                    {"fingerprint", fp_.hash.hexPrefix(16)}};
        return {{"compiler", install_.clPath},
                {"version", install_.version},
                {"toolset", install_.vcToolsVersion},
                {"windows sdk", install_.windowsSdkVersion},
                {"visual studio", install_.installationPath},
                {"showIncludes prefix", install_.showIncludesPrefix},
                {"fingerprint", fp_.hash.hexPrefix(16)}};
    }

    CompileInvocation compile(const CompileOptions& o, const CompileRequest& r) const override {
        CompileInvocation inv;
        inv.depsStyle = DepsStyle::MsvcShowIncludes;
        auto& a = inv.argv;
        a.push_back(compiler_);
        a.insert(a.end(), {"/nologo", "/showIncludes", "/FC", "/diagnostics:caret"});
        if (o.language == Language::Cxx) {
            // "-x" below says it for clang-cl, which warns about both.
            if (!clang_ || !o.modules) a.push_back("/TP");
            switch (o.cxxStd) {
                case CxxStd::Cxx11:  // cl has no switch below C++14
                case CxxStd::Cxx14: a.push_back("/std:c++14"); break;
                case CxxStd::Cxx17: a.push_back("/std:c++17"); break;
                case CxxStd::Cxx20: a.push_back("/std:c++20"); break;
                // No stable /std:c++23 switch in MSVC 19.4x; c++latest is the documented way.
                case CxxStd::Cxx23:
                case CxxStd::Cxx26: a.push_back("/std:c++latest"); break;
            }
            if (o.exceptions) a.push_back("/EHsc");
            if (!o.rtti) a.push_back("/GR-");
            if (o.conformance) {
                a.insert(a.end(), {"/permissive-", "/Zc:__cplusplus"});
                if (!clang_) a.push_back("/Zc:preprocessor");  // clang's preprocessor already conforms
            }
        } else {
            a.push_back("/TC");
            if (o.cStd) {
                switch (*o.cStd) {
                    case CStd::C11: a.push_back("/std:c11"); break;
                    case CStd::C17: a.push_back("/std:c17"); break;
                    case CStd::C23: a.push_back("/std:clatest"); break;
                }
            }
            if (o.conformance && !clang_) a.push_back("/Zc:preprocessor");
        }
        if (o.utf8) a.push_back("/utf-8");

        // A warning level in compile_options (e.g. /w for third-party code) replaces
        // ours; passing both makes cl print D9025 for every file.
        const bool ownLevel = std::ranges::any_of(o.extraFlags, [](const std::string& f) {
            return f == "/w" || f == "/Wall" || (f.size() == 3 && f.starts_with("/W") && f[2] >= '0' && f[2] <= '4');
        });
        if (!ownLevel) switch (o.warnings) {
            case Warnings::Off: a.push_back("/W0"); break;
            case Warnings::Default: a.push_back("/W3"); break;
            case Warnings::High: a.push_back("/W4"); break;
            // clang-cl's /Wall is -Weverything: far noisier than MSVC's.
            case Warnings::Max:
                if (clang_) a.insert(a.end(), {"/W4", "-Wextra"});
                else a.push_back("/Wall");
                break;
        }
        if (o.warningsAsErrors) a.push_back("/WX");

        switch (o.optimize) {
            case Optimize::None:
                a.push_back("/Od");
                if (!clang_) a.push_back("/RTC1");  // clang-cl accepts and ignores it
                break;
            case Optimize::Size: a.insert(a.end(), {"/O1", "/Gy", "/Gw"}); break;
            case Optimize::Speed: a.insert(a.end(), {"/O2", "/Ob2", "/Gy", "/Gw"}); break;
            case Optimize::Max: a.insert(a.end(), {"/O2", clang_ ? "/Ob2" : "/Ob3", "/Gy", "/Gw"}); break;
        }
        if (o.debugInfo != DebugInfo::None) {
            // D5: no shared PDB, cacheable. cl has no switch for line numbers only.
            a.push_back(clang_ && o.debugInfo == DebugInfo::Lines ? "-gline-tables-only" : "/Z7");
            // No checksums of the sources: see toolchain/gcc. Older ones write
            // the kind that cl does, which exec/checksums can update.
            if (const int v = clang_ ? majorVersion(clang_->version) : 0; v >= 15)
                a.insert(a.end(), {"-Xclang", v >= 21 ? "-gsrc-hash=none" : "-gsrc-hash=sha256"});
            // Hashes of the types, so that lld-link need not compute them in every link.
            if (clang_ && clang_->lldLink) a.push_back("-gcodeview-ghash");
        }
        switch (o.runtime) {
            case Runtime::Dynamic: a.push_back("/MD"); break;
            case Runtime::DynamicDebug: a.push_back("/MDd"); break;
            case Runtime::Static: a.push_back("/MT"); break;
            case Runtime::StaticDebug: a.push_back("/MTd"); break;
        }
        if (!isDebugRuntime(o.runtime)) a.push_back("/DNDEBUG");
        if (o.deterministic) a.push_back("/Brepro");
        // As -ffile-prefix-map. Undocumented; /pathmap does nothing without
        // /experimental:deterministic. exec/objects makes the names in the
        // debug info absolute again.
        if (!clang_ && !o.pathMapRoot.empty()) a.push_back("/d1trimfile:" + o.pathMapRoot + "/");
        if (o.lto != Lto::Off) a.push_back(!clang_ ? "/GL" : o.lto == Lto::Thin ? "-flto=thin" : "-flto");

        for (const auto& d : o.defines) a.push_back("/D" + d);
        bool anyExternal = false;
        for (const auto& inc : o.includes) {
            if (inc.external) {
                a.push_back("/external:I" + inc.path);
                anyExternal = true;
            } else {
                a.push_back("/I" + inc.path);
            }
        }
        if (anyExternal) a.push_back("/external:W0");
        if (o.timeTrace && clang_) a.push_back("/clang:-ftime-trace");
        a.insert(a.end(), o.extraFlags.begin(), o.extraFlags.end());
        if (o.modules && o.language == Language::Cxx) {
            const auto& m = *o.modules;
            if (clang_) {
                appendClangModuleFlags(a, m, majorVersion(clang_->version));
                a.insert(a.end(), {"-x", m.unit != ModuleOptions::Unit::None ? "c++-module" : "c++"});
            } else {
                if (m.unit != ModuleOptions::Unit::None)
                    a.insert(a.end(), {m.unit == ModuleOptions::Unit::Interface ? "/interface" : "/internalPartition", "/ifcOutput", m.bmi});
                for (const auto& [name, bmi] : m.imports) a.insert(a.end(), {"/reference", name + "=" + bmi});
            }
        }
        if (o.pch && !o.pch->base.empty() && o.language == Language::Cxx) {
            // clang-cl. Not /Yc and /Yu: of a precompiled header that /Yc adds to another one,
            // Clang forgets which headers have `#pragma once`.
            if (o.pch->mode == PchOptions::Mode::Create)
                a.insert(a.end(), {"-Xclang", "-include-pch", "-Xclang", o.pch->base, "-Xclang", "-emit-pch", "-Xclang", "-fno-pch-timestamp",
                                   "-Xclang", "-fpch-instantiate-templates"});
            else a.insert(a.end(), {"-Xclang", "-include-pch", "-Xclang", o.pch->file});
        } else if (o.pch && o.language == Language::Cxx) {
            // /Yc compiles a stub source that force-includes the header; /Yu
            // uses the result up to that header (Doc 8 §8.6).
            const bool create = o.pch->mode == PchOptions::Mode::Create;
            a.push_back((create ? "/Yc" : "/Yu") + o.pch->header);
            a.push_back("/Fp" + o.pch->file);
            a.push_back("/FI" + o.pch->header);
            // Without it the object defines a symbol named after its own path,
            // which objects compiled with it in another folder would look for.
            if (create && !clang_ && !o.pathMapRoot.empty()) a.push_back("/Yl-");
            // clang-cl warns about each define that a shared std PCH was built
            // without; the planner only shares it when none of them matter.
            if (clang_ && !create) a.push_back("-Wno-clang-cl-pch");
            // As with Clang: a header rewritten with the same content must not
            // make a restored PCH unusable.
            if (clang_ && create) a.insert(a.end(), {"-Xclang", "-fno-pch-timestamp"});
            // Optimizing every inline function of the headers costs a small project
            // more than its own compiles save (yaml-cpp release: 6.9 s -> 8.1 s).
            if (clang_ && create && o.pch->codegen && o.optimize == Optimize::None) a.push_back("/clang:-fpch-codegen");
        }
        a.push_back("/c");
        a.push_back(r.source);
        a.push_back("/Fo" + r.object);
        return inv;
    }

    std::expected<std::string, std::string> stdModuleSource(const CompileOptions& o) const override {
        if (clang_ && majorVersion(clang_->version) < 20)
            return std::unexpected(std::format("clang-cl {} is too old for it (20 or later works; 19 cannot use the initializer_list of Microsoft's std module)", clang_->version));
        if (o.cxxStd < CxxStd::Cxx23) return std::unexpected("import std needs cxx_std = \"c++23\" or later");
        for (const auto& [k, v] : install_.env) {
            if (fp::asciiLower(k) != "vctoolsinstalldir") continue;  // Git Bash upper-cases names
            const auto p = platform::fromUtf8(v) / "modules" / "std.ixx";
            if (platform::statFile(p).exists) return platform::toUtf8(p);
            return std::unexpected(std::format("{} does not exist (Visual Studio 2022 17.5 or later ships it)", platform::toUtf8(p)));
        }
        return std::unexpected("VCToolsInstallDir is not set in the captured MSVC environment");
    }
    std::string bmiSuffix() const override { return clang_ ? ".pcm" : ".ifc"; }
    // link.exe and lib.exe cannot read Clang's LTO objects; lld-link and llvm-lib can.
    bool supportsLto() const override {
        return !clang_ || (clang_->lldLink && clang_->archiverPath.ends_with("llvm-lib.exe"));
    }

    RspInvocation link(const LinkOptions& o, const LinkRequest& r, const std::string& rspPath) const override {
        RspInvocation inv;
        inv.argv = {linker_, "/nologo", "@" + rspPath};
        std::vector<std::string> args;
        args.push_back("/OUT:" + r.output);
        args.push_back("/MACHINE:X64");
        if (o.kind == BinaryKind::SharedLibrary) {
            args.push_back("/DLL");
            if (!r.importLib.empty()) {
                args.push_back("/IMPLIB:" + r.importLib);
                // link.exe puts an .exp file next to the import library; lld-link writes none.
                std::string exp = r.importLib;
                if (exp.ends_with(".lib")) exp.resize(exp.size() - 4);
                if (!(clang_ && clang_->lldLink)) inv.implicitOutputs.push_back(exp + ".exp");
            }
            if (!r.defFile.empty()) args.push_back("/DEF:" + r.defFile);
        } else {
            args.push_back(o.subsystem == Subsystem::Windows ? "/SUBSYSTEM:WINDOWS" : "/SUBSYSTEM:CONSOLE");
        }
        const bool release = o.optimize != Optimize::None;
        const bool lld = clang_ && clang_->lldLink;
        // lld-link does not link incrementally. An incremental link depends on
        // the previous one, so strict determinism links in full, as does /LTCG.
        const bool incremental = !release && o.debugInfo != DebugInfo::None && !lld && !o.deterministic && o.lto == Lto::Off;
        if (o.debugInfo != DebugInfo::None) {
            args.push_back("/DEBUG:FULL");
            if (!r.pdb.empty()) {
                args.push_back("/PDB:" + r.pdb);
                inv.implicitOutputs.push_back(r.pdb);
            }
        }
        if (o.lto != Lto::Off) {
            if (!clang_) args.push_back("/LTCG");
            else if (o.lto == Lto::Thin && !r.ltoCache.empty()) args.push_back("/lldltocache:" + r.ltoCache);
        }
        if (release) {
            args.insert(args.end(), {"/INCREMENTAL:NO", "/OPT:REF", "/OPT:ICF"});
        } else if (incremental) {
            args.insert(args.end(), {"/INCREMENTAL", "/OPT:NOREF", "/OPT:NOICF"});
            std::string ilk = r.output;
            const auto dot = ilk.find_last_of('.');
            if (dot != std::string::npos && ilk.find_last_of("/\\") < dot) ilk.resize(dot);
            inv.implicitOutputs.push_back(ilk + ".ilk");
        } else {
            // A full link without REF/ICF is the fast Debug mode.
            args.push_back("/INCREMENTAL:NO");
            if (o.debugInfo != DebugInfo::None) args.insert(args.end(), {"/OPT:NOREF", "/OPT:NOICF"});
        }
        // The cache keeps the results of full links: no timestamp in them.
        if (!incremental) args.push_back("/Brepro");
        if (o.deterministic) args.push_back("/PDBALTPATH:%_PDB%");
        // link.exe updates an existing PDB (and the age the binary records).
        inv.removeOutputFirst = !incremental && !lld;
        args.insert(args.end(), o.extraFlags.begin(), o.extraFlags.end());
        args.insert(args.end(), r.objects.begin(), r.objects.end());
        args.insert(args.end(), r.libraries.begin(), r.libraries.end());
        if (o.defaultSystemLibs) {
            // The set Visual Studio and CMake link by default (Doc 8 §8.4).
            for (const char* lib : {"kernel32.lib", "user32.lib", "gdi32.lib", "winspool.lib",
                                    "shell32.lib", "ole32.lib", "oleaut32.lib", "uuid.lib",
                                    "comdlg32.lib", "advapi32.lib"})
                args.emplace_back(lib);
        }
        for (const auto& x : args) {
            inv.rspContent += rspQuote(x, Family::Msvc);
            inv.rspContent += "\r\n";
        }
        return inv;
    }

    RspInvocation archive(const ArchiveRequest& r, const std::string& rspPath) const override {
        RspInvocation inv;
        inv.argv = {archiver_, "/nologo", "@" + rspPath};
        // lib.exe stamps members with the time; an incremental link.exe uses
        // those stamps to find changed members, so only strict builds drop them.
        if (r.deterministic && !clang_) inv.argv.insert(inv.argv.begin() + 2, "/Brepro");
        // Without it lib.exe notices /GL objects late and starts over.
        if (r.lto != Lto::Off && !clang_) inv.argv.insert(inv.argv.begin() + 2, "/LTCG");
        inv.rspContent = rspQuote("/OUT:" + r.output, Family::Msvc) + "\r\n";
        for (const auto& obj : r.objects) inv.rspContent += rspQuote(obj, Family::Msvc) + "\r\n";
        return inv;
    }

private:
    MsvcInstall install_;
    std::optional<ClangClInstall> clang_;
    std::string compiler_, linker_, archiver_;
    ToolFingerprint fp_;
    Naming naming_;
};

}  // namespace

// x64 COFF object with one function that nothing calls, in a section that sorts
// behind all other code (.text$zzz).
std::string msvcLastFunctionObject() {
    static constexpr unsigned char kObject[] = {
        // file header: x64, 3 sections, 3 symbols
        0x64, 0x86, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc7, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        // .text$zzz
        0x2f, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00,
        0x8c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x50, 0x60,
        // .xdata
        0x2e, 0x78, 0x64, 0x61, 0x74, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
        0x95, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x30, 0x40,
        // .pdata
        0x2e, 0x70, 0x64, 0x61, 0x74, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00,
        0x9d, 0x00, 0x00, 0x00, 0xa9, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x40, 0x00, 0x30, 0x40,
        // sub rsp, 28h; add rsp, 28h; ret
        0x48, 0x83, 0xec, 0x28, 0x48, 0x83, 0xc4, 0x28, 0xc3,
        // its unwind info
        0x01, 0x04, 0x01, 0x00, 0x04, 0x42, 0x00, 0x00,
        // its .pdata entry with relocations: begin, end, unwind info
        0x00, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
        0x03, 0x00, 0x04, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03, 0x00, 0x08, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x03, 0x00,
        // symbols: .text$zzz, .xdata, kestrel_last_function
        0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x2e, 0x78,
        0x64, 0x61, 0x74, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x0e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x20, 0x00, 0x03, 0x00,
        // string table
        0x26, 0x00, 0x00, 0x00, 0x2e, 0x74, 0x65, 0x78, 0x74, 0x24, 0x7a, 0x7a, 0x7a, 0x00, 0x63, 0x6d, 0x61, 0x6b, 0x65, 0x70,
        0x6c, 0x75, 0x73, 0x5f, 0x6c, 0x61, 0x73, 0x74, 0x5f, 0x66, 0x75, 0x6e, 0x63, 0x74, 0x69, 0x6f, 0x6e, 0x00,
    };
    return {std::begin(kObject), std::end(kObject)};
}

std::unique_ptr<Toolchain> makeMsvc(MsvcInstall install) {
    return std::make_unique<MsvcToolchain>(std::move(install));
}

std::unique_ptr<Toolchain> makeClangCl(ClangClInstall install) {
    return std::make_unique<MsvcToolchain>(std::move(install));
}

}  // namespace kestrel::toolchain
