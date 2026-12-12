// MSVC option mapping (Doc 8 §8.3, §8.4). Pure: produces argv only.
#include <cmakeplus/toolchain/toolchain.hpp>

#include <format>
#include <tuple>

namespace cmakeplus::toolchain {

namespace {

class MsvcToolchain final : public Toolchain {
public:
    explicit MsvcToolchain(MsvcInstall i) : install_(std::move(i)) {
        fp_.hash = install_.fingerprint;
        fp_.version = install_.version;
        fp_.targetTriple = "x86_64-pc-windows-msvc";
        naming_ = Naming{".obj", ".exe", "", ".lib", "", ".dll", true, ".lib", ".pch", true};
    }

    Family family() const noexcept override { return Family::Msvc; }
    const ToolFingerprint& fingerprint() const noexcept override { return fp_; }
    const Naming& naming() const noexcept override { return naming_; }
    RspEncoding rspEncoding() const noexcept override { return RspEncoding::Utf16LeBom; }
    const std::vector<std::pair<std::string, std::string>>& environment() const noexcept override {
        return install_.env;
    }
    std::string showIncludesPrefix() const override { return install_.showIncludesPrefix; }

    std::string describe() const override {
        return std::format("MSVC {} (toolset {}, Windows SDK {})", install_.version,
                           install_.vcToolsVersion, install_.windowsSdkVersion);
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
        a.push_back(install_.clPath);
        a.insert(a.end(), {"/nologo", "/showIncludes", "/FC", "/diagnostics:caret"});
        if (o.language == Language::Cxx) {
            a.push_back("/TP");
            switch (o.cxxStd) {
                case CxxStd::Cxx17: a.push_back("/std:c++17"); break;
                case CxxStd::Cxx20: a.push_back("/std:c++20"); break;
                // No stable /std:c++23 switch in MSVC 19.4x; c++latest is the documented way.
                case CxxStd::Cxx23:
                case CxxStd::Cxx26: a.push_back("/std:c++latest"); break;
            }
            if (o.exceptions) a.push_back("/EHsc");
            if (!o.rtti) a.push_back("/GR-");
            if (o.conformance) a.insert(a.end(), {"/permissive-", "/Zc:__cplusplus", "/Zc:preprocessor"});
        } else {
            a.push_back("/TC");
            if (o.cStd) {
                switch (*o.cStd) {
                    case CStd::C11: a.push_back("/std:c11"); break;
                    case CStd::C17: a.push_back("/std:c17"); break;
                    case CStd::C23: a.push_back("/std:clatest"); break;
                }
            }
            if (o.conformance) a.push_back("/Zc:preprocessor");
        }
        if (o.utf8) a.push_back("/utf-8");

        switch (o.warnings) {
            case Warnings::Off: a.push_back("/W0"); break;
            case Warnings::Default: a.push_back("/W3"); break;
            case Warnings::High: a.push_back("/W4"); break;
            case Warnings::Max: a.push_back("/Wall"); break;
        }
        if (o.warningsAsErrors) a.push_back("/WX");

        switch (o.optimize) {
            case Optimize::None: a.insert(a.end(), {"/Od", "/RTC1"}); break;
            case Optimize::Size: a.insert(a.end(), {"/O1", "/Gy", "/Gw"}); break;
            case Optimize::Speed: a.insert(a.end(), {"/O2", "/Ob2", "/Gy", "/Gw"}); break;
            case Optimize::Max: a.insert(a.end(), {"/O2", "/Ob3", "/Gy", "/Gw"}); break;
        }
        if (o.debugInfo == DebugInfo::Embedded) a.push_back("/Z7");  // D5: no shared PDB, cacheable
        switch (o.runtime) {
            case Runtime::Dynamic: a.push_back("/MD"); break;
            case Runtime::DynamicDebug: a.push_back("/MDd"); break;
            case Runtime::Static: a.push_back("/MT"); break;
            case Runtime::StaticDebug: a.push_back("/MTd"); break;
        }
        if (!isDebugRuntime(o.runtime)) a.push_back("/DNDEBUG");
        if (o.deterministic) a.push_back("/Brepro");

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
        a.insert(a.end(), o.extraFlags.begin(), o.extraFlags.end());
        if (o.pch && o.language == Language::Cxx) {
            // /Yc compiles a stub source that force-includes the header; /Yu
            // uses the result up to that header (Doc 8 §8.6).
            const bool create = o.pch->mode == PchOptions::Mode::Create;
            a.push_back((create ? "/Yc" : "/Yu") + o.pch->header);
            a.push_back("/Fp" + o.pch->file);
            a.push_back("/FI" + o.pch->header);
        }
        a.push_back("/c");
        a.push_back(r.source);
        a.push_back("/Fo" + r.object);
        return inv;
    }

    RspInvocation link(const LinkOptions& o, const LinkRequest& r, const std::string& rspPath) const override {
        RspInvocation inv;
        inv.argv = {install_.linkPath, "/nologo", "@" + rspPath};
        std::vector<std::string> args;
        args.push_back("/OUT:" + r.output);
        args.push_back("/MACHINE:X64");
        if (o.kind == BinaryKind::SharedLibrary) {
            args.push_back("/DLL");
            if (!r.importLib.empty()) {
                args.push_back("/IMPLIB:" + r.importLib);
                // The .exp file sits next to the import library.
                std::string exp = r.importLib;
                if (exp.ends_with(".lib")) exp.resize(exp.size() - 4);
                inv.implicitOutputs.push_back(exp + ".exp");
            }
        } else {
            args.push_back(o.subsystem == Subsystem::Windows ? "/SUBSYSTEM:WINDOWS" : "/SUBSYSTEM:CONSOLE");
        }
        const bool release = o.optimize != Optimize::None;
        if (o.debugInfo == DebugInfo::Embedded) {
            args.push_back("/DEBUG:FULL");
            if (!r.pdb.empty()) {
                args.push_back("/PDB:" + r.pdb);
                inv.implicitOutputs.push_back(r.pdb);
            }
        }
        if (release) {
            args.insert(args.end(), {"/INCREMENTAL:NO", "/OPT:REF", "/OPT:ICF"});
        } else if (o.debugInfo == DebugInfo::Embedded) {
            args.insert(args.end(), {"/INCREMENTAL", "/OPT:NOREF", "/OPT:NOICF"});
            std::string ilk = r.output;
            const auto dot = ilk.find_last_of('.');
            if (dot != std::string::npos && ilk.find_last_of("/\\") < dot) ilk.resize(dot);
            inv.implicitOutputs.push_back(ilk + ".ilk");
        } else {
            args.push_back("/INCREMENTAL:NO");
        }
        if (o.deterministic) args.insert(args.end(), {"/Brepro", "/PDBALTPATH:%_PDB%"});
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
        inv.argv = {install_.libPath, "/nologo", "@" + rspPath};
        inv.rspContent = rspQuote("/OUT:" + r.output, Family::Msvc) + "\r\n";
        for (const auto& obj : r.objects) inv.rspContent += rspQuote(obj, Family::Msvc) + "\r\n";
        return inv;
    }

private:
    MsvcInstall install_;
    ToolFingerprint fp_;
    Naming naming_;
};

}  // namespace

std::unique_ptr<Toolchain> makeMsvc(MsvcInstall install) {
    return std::make_unique<MsvcToolchain>(std::move(install));
}

}  // namespace cmakeplus::toolchain
