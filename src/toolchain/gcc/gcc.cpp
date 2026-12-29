// GCC / Clang option mapping (Doc 4 §4.B.5). M1 ships this minimal backend so
// Windhover can build and test itself on Linux; full Linux support is M4.
#include <windhover/toolchain/toolchain.hpp>

#include "../detail/cache.hpp"
#include "../detail/clang_modules.hpp"

#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <optional>
#include <tuple>

namespace windhover::toolchain {

namespace {

class GccToolchain final : public Toolchain {
public:
    explicit GccToolchain(GccInstall i) : install_(std::move(i)) {
        fp_.hash = install_.fingerprint;
        fp_.version = install_.version;
        fp_.targetTriple = install_.targetTriple;
        if (install_.platform.os.empty()) install_.platform = platformOfTriple(install_.targetTriple);
        naming_ = Naming{".o", "", "lib", ".a", "lib", ".so", false, "", ".gch", false, install_.family == Family::Clang};
        if (format() == ObjectFormat::MachO) {
            naming_.sharedSuffix = ".dylib";
        } else if (format() == ObjectFormat::Coff) {  // MinGW
            naming_.executableSuffix = ".exe";
            naming_.sharedSuffix = ".dll";
            naming_.hasImportLibs = true;
            naming_.importSuffix = ".dll.a";
            naming_.importPrefix = "lib";
        } else if (format() == ObjectFormat::Wasm) {
            naming_.executableSuffix = emscripten() ? ".js" : ".wasm";
        }
        naming_.pchDefinesAfter = install_.family == Family::Gcc;
        // Clang tools that read the header as text do not know the pragma.
        if (!install_.pchPlugin.empty()) naming_.pchEnd = "#ifndef __clang__\n#pragma windhover instantiate\n#endif\n";
    }

    Family family() const noexcept override { return install_.family; }
    Platform platform() const override { return install_.platform; }
    std::vector<std::string> runtimeDllDirs() const override { return install_.runtimeDllDirs; }
    std::vector<std::string> platformFlags() const override {
        auto f = install_.flags;
        f.insert(f.end(), install_.linkFlags.begin(), install_.linkFlags.end());
        return f;
    }
    const ToolFingerprint& fingerprint() const noexcept override { return fp_; }
    const Naming& naming() const noexcept override { return naming_; }
    RspEncoding rspEncoding() const noexcept override { return RspEncoding::Utf8; }
    const std::vector<std::pair<std::string, std::string>>& environment() const noexcept override {
        return env_;
    }

    std::string describe() const override {
        return std::format("{} {} ({})", emscripten() ? "Emscripten" : intel() ? "Intel" : install_.family == Family::Clang ? "Clang" : "GCC",
                           install_.version, install_.targetTriple);
    }

    std::vector<std::string> systemIncludeDirs() const override { return install_.includeDirs; }

    PackageBuildInfo packageBuildInfo() const override {
        PackageBuildInfo p;
        p.cc = install_.cc;
        p.cxx = install_.cxx;
        std::tie(p.arch, p.system) = vcpkgArchAndSystem(install_.targetTriple);
        p.platform = install_.platform;
        p.triple = install_.targetTriple;
        p.sdk = install_.sdk;
        p.minVersion = install_.minVersion;
        p.flags = install_.flags;
        p.linkFlags = install_.linkFlags;
        return p;
    }

    std::vector<std::pair<std::string, std::string>> details() const override {
        const std::string standard = format() == ObjectFormat::Elf && install_.sdk.empty() ? "default (bfd)" : "default";
        std::vector<std::pair<std::string, std::string>> d{
            {"c compiler", install_.cc},
            {"c++ compiler", install_.cxx},
            {"archiver", install_.ar},
            {"linker", install_.linker.empty() ? standard : install_.linker},
            {"lto linker", !install_.ltoLinker ? "none" : install_.ltoLinker->empty() ? standard : *install_.ltoLinker},
            {"version", install_.version},
            {"target", install_.targetTriple},
            {"fast code generator", install_.codegenPlugin.empty() ? "none" : install_.codegenPlugin},
            {"function edits", install_.editPlugin.empty() ? "none" : install_.editPlugin},
            {"pch plugin", install_.pchPlugin.empty() ? "none" : install_.pchPlugin},
            {"fingerprint", fp_.hash.hexPrefix(16)}};
        if (!install_.platform.name.empty()) {
            const auto join = [](const std::vector<std::string>& v) {
                std::string out;
                for (const auto& x : v) out += (out.empty() ? "" : " ") + x;
                return out;
            };
            d.insert(d.begin(), {"platform", install_.platform.name});
            if (!install_.sdk.empty()) d.emplace_back("sdk", install_.sdk);
            d.emplace_back("flags", join(install_.flags));
            d.emplace_back("link flags", join(install_.linkFlags));
            d.emplace_back("runs programs with", !install_.platform.runnable ? "nothing (set runner)" : install_.platform.runner.empty() ? "itself" : join(install_.platform.runner));
        }
        return d;
    }

    CompileInvocation compile(const CompileOptions& o, const CompileRequest& r) const override {
        CompileInvocation inv;
        inv.depsStyle = DepsStyle::GccDepfile;
        auto& a = inv.argv;
        if (o.language == Language::Asm) return assemble(o, r);
        if (o.language == Language::Cxx || o.language == Language::ObjCxx) {
            a.push_back(install_.cxx);
            a.insert(a.end(), install_.flags.begin(), install_.flags.end());
            switch (o.cxxStd) {
                case CxxStd::Cxx11: a.push_back("-std=c++11"); break;
                case CxxStd::Cxx14: a.push_back("-std=c++14"); break;
                case CxxStd::Cxx17: a.push_back("-std=c++17"); break;
                case CxxStd::Cxx20: a.push_back("-std=c++20"); break;
                case CxxStd::Cxx23: a.push_back("-std=c++23"); break;
                case CxxStd::Cxx26: a.push_back("-std=c++2c"); break;
            }
            // The WASI SDK's C++ library has no exceptions.
            if (!o.exceptions || install_.platform.os == "wasi") a.push_back("-fno-exceptions");
            if (!o.rtti) a.push_back("-fno-rtti");
        } else {
            a.push_back(install_.cc);
            a.insert(a.end(), install_.flags.begin(), install_.flags.end());
            if (o.cStd) {
                switch (*o.cStd) {
                    case CStd::C11: a.push_back("-std=c11"); break;
                    case CStd::C17: a.push_back("-std=c17"); break;
                    case CStd::C23: a.push_back("-std=c2x"); break;
                }
            }
        }
        // Without it, Emscripten ends the program at the first throw. C too: longjmp works the same way.
        if (o.exceptions && emscripten()) a.push_back("-fwasm-exceptions");
        switch (o.warnings) {
            case Warnings::Off: a.push_back("-w"); break;
            case Warnings::Default: break;
            case Warnings::High: a.insert(a.end(), {"-Wall", "-Wextra"}); break;
            case Warnings::Max: a.insert(a.end(), {"-Wall", "-Wextra", "-Wpedantic", "-Wconversion"}); break;
        }
        if (o.warningsAsErrors) a.push_back("-Werror");
        a.push_back(optimizeFlag(o.optimize));
        // A precompiled header is the same with and without LTO: targets of both kinds share it.
        if (o.lto != Lto::Off && !(o.pch && o.pch->mode == PchOptions::Mode::Create)) {
            a.push_back(ltoFlag(o.lto));
            if (o.fatLto) a.push_back("-ffat-lto-objects");
            // GCC names its LTO sections with a random number; the object's
            // path instead keeps objects reproducible.
            if (install_.family == Family::Gcc) {
                std::string_view seed = r.object;
                if (!o.pathMapRoot.empty() && seed.starts_with(o.pathMapRoot)) seed.remove_prefix(o.pathMapRoot.size());
                a.push_back(std::format("-frandom-seed={}", seed));
            }
        }
        // Files that TPDE cannot compile fall back to LLVM with a warning. A precompiled header holds no code.
        if (o.fastCodegen && !(o.pch && o.pch->mode == PchOptions::Mode::Create))
            a.insert(a.end(), {"-fpass-plugin=" + install_.codegenPlugin, "-Wno-backend-plugin"});
        // Precompiled headers do not depend on the profile either.
        if (o.pgo != Pgo::Off && !(o.pch && o.pch->mode == PchOptions::Mode::Create)) {
            if (o.pgo == Pgo::Record) {
                a.push_back("-fprofile-generate");
            } else {
                a.push_back("-fprofile-use=" + o.profile);
                // An edited function no longer matches, and is compiled as without a profile.
                a.insert(a.end(), {"-Wno-profile-instr-out-of-date", "-Wno-profile-instr-unprofiled", "-Wno-backend-plugin"});
                // Most code never runs, so optimizing it is wasted: this is what makes these compiles faster.
                if (clangMajor() >= 19 && !appleClang()) a.insert(a.end(), {"-mllvm", "-pgo-cold-func-opt=optnone"});
            }
        }
        if (o.debugInfo != DebugInfo::None) {
            a.push_back(o.debugInfo == DebugInfo::Lines ? "-g1" : "-g");
            // No checksums of the sources in debug info, so that an edit to a
            // comment leaves the object as it is and need not compile at all
            // (Doc 19 P3); GCC writes none either. A compile option can turn
            // them on again. Clang accepts "none" since version 21, but Emscripten
            // and Apple ship snapshots from before the release.
            if (clangMajor() >= (install_.clangMajor ? 22 : 21)) a.insert(a.end(), {"-Xclang", "-gsrc-hash=none"});
        }
        // Split DWARF: the .dwo goes next to the object (same stem). Not for
        // precompiled headers, which have no object.
        const bool split = o.debugInfo == DebugInfo::Split && format() == ObjectFormat::Elf && !(o.pch && o.pch->mode == PchOptions::Mode::Create);
        if (split) {
            a.push_back("-gsplit-dwarf");
            inv.implicitOutputs.push_back(std::filesystem::path(r.object).replace_extension(".dwo").generic_string());
        }
        // The assembler works while the compiler still writes, without a file in
        // between. Clang assembles by itself.
        if (install_.family == Family::Gcc) a.push_back("-pipe");
        if (!isDebugRuntime(o.runtime)) a.push_back("-DNDEBUG");
        if (o.positionIndependent && format() != ObjectFormat::Coff && format() != ObjectFormat::Wasm) a.push_back("-fPIC");
        if (!o.pathMapRoot.empty()) a.push_back("-ffile-prefix-map=" + o.pathMapRoot + "=.");
        // Names from the wrapper's folder (upFrom) are those of the project's root too.
        if (!o.pathMapRoot.empty() && o.pch && install_.family == Family::Gcc)
            if (const std::string dir = o.pch->header.substr(0, o.pch->header.find_last_of('/')); dir.starts_with(o.pathMapRoot + "/"))
                a.push_back(std::format("-ffile-prefix-map={}/{}=.", dir.substr(o.pathMapRoot.size() + 1), upFrom(dir, o.pathMapRoot)));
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
                appendClangModuleFlags(a, m, clangMajor());
                a.insert(a.end(), {"-x", exports ? "c++-module" : "c++"});
            }
        }
        if (o.pch && o.language == Language::Cxx) {
            if (o.pch->mode == PchOptions::Mode::Create) {
                // Templates the headers use are instantiated once here, not in every
                // source (MSVC always does this, and CMake asks for it too).
                if (clangMajor() >= 11)
                    a.push_back("-fpch-instantiate-templates");
                // Clang records each header's mtime in the PCH and refuses it when
                // one differs, although Windhover rebuilds or restores PCHs by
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
            spec.args = install_.flags;
            spec.args.insert(spec.args.end(), o.extraFlags.begin(), o.extraFlags.end());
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

    // Clang writes such objects for ELF only, and lld reads them since version 18.
    bool supportsFatLto() const override {
        if (!supportsLto() || format() != ObjectFormat::Elf) return false;
        return install_.family == Family::Gcc || (clangMajor() >= 18 && *install_.ltoLinker == "lld");
    }

    std::string editPlugin() const override { return install_.editPlugin; }
    bool supportsFastCodegen() const override { return !install_.codegenPlugin.empty(); }

    bool supportsPgo() const override {
        return install_.family == Family::Clang && format() != ObjectFormat::Wasm && install_.platform.runnable;
    }

    bool supportsSharedFunctions() const override {
        if (install_.family != Family::Clang || format() != ObjectFormat::Elf) return false;
        if (!sharedFunctions_) {
            platform::ProcessSpec spec;
            spec.exe = platform::fromUtf8(install_.cxx);
            spec.args = {"-mllvm", "-kestrel-skip-functions=/dev/null", "-fsyntax-only", "-x", "c++", "/dev/null"};
            spec.captureOutput = true;
            const auto r = platform::runProcess(spec);
            sharedFunctions_ = r && r->exitCode == 0;
        }
        return *sharedFunctions_;
    }

    // Apple builds its Clang without C++20 modules; Homebrew's has them.
    bool supportsModules() const override {
        return !appleClang();
    }

    RspInvocation link(const LinkOptions& o, const LinkRequest& r, const std::string& rspPath) const override {
        RspInvocation inv;
        inv.argv = {install_.cxx, "@" + rspPath};
        std::vector<std::string> args;
        if (o.kind == BinaryKind::SharedLibrary) {
            args.push_back(format() == ObjectFormat::MachO ? "-dynamiclib" : "-shared");
            if (!r.soname.empty()) {
                if (format() == ObjectFormat::MachO) args.insert(args.end(), {"-install_name", "@rpath/" + r.soname});
                else args.push_back("-Wl,-soname," + r.soname);
            }
            if (!r.importLib.empty()) args.insert(args.end(), {"-Xlinker", "--out-implib", "-Xlinker", r.importLib});
        }
        args.insert(args.end(), install_.flags.begin(), install_.flags.end());
        args.insert(args.end(), install_.linkFlags.begin(), install_.linkFlags.end());
        if (o.recordProfile) args.push_back("-fprofile-generate");
        const bool lto = o.lto != Lto::Off && supportsLto();
        const std::string& linker = lto ? *install_.ltoLinker : install_.linker;
        if (!linker.empty()) args.push_back("-fuse-ld=" + linker);
        if (lto) {
            // The link generates the code, so it gets the optimization level.
            args.push_back(ltoFlag(o.lto));
            args.push_back(optimizeFlag(o.optimize));
            if (o.fatLto && install_.family == Family::Clang) args.push_back("-ffat-lto-objects");  // else lld takes the ordinary code
            if (!o.pathMapRoot.empty()) args.push_back("-ffile-prefix-map=" + o.pathMapRoot + "=.");
            if (o.lto == Lto::Thin && install_.family == Family::Clang && linker == "lld" && !r.ltoCache.empty())
                // Not -Wl, which splits paths at commas.
                args.insert(args.end(), {"-Xlinker", "--thinlto-cache-dir=" + r.ltoCache});
            else if (o.lto == Lto::Thin && format() == ObjectFormat::MachO && !r.ltoCache.empty())
                args.insert(args.end(), {"-Xlinker", "-cache_path_lto", "-Xlinker", r.ltoCache});
        } else if (o.fatLto) {
            args.push_back("-fno-lto");  // else GCC optimizes the objects that hold both again
        }
        // Executables and shared libraries find sibling shared libraries.
        if (format() == ObjectFormat::Elf && install_.platform.os != "none") args.push_back("-Wl,-rpath,$ORIGIN");
        if (format() == ObjectFormat::MachO) {
            args.push_back("-Wl,-rpath,@loader_path");
            // Else the objects' times are in the program, and a cached one differs. Not in Xcode 13.
            if (!appleClang() || majorVersion(install_.version) >= 14) args.push_back("-Wl,-reproducible");
        }
        if (format() == ObjectFormat::Coff) {
            if (o.kind == BinaryKind::Executable) args.push_back(o.subsystem == Subsystem::Windows ? "-mwindows" : "-mconsole");
            if (o.runtime == Runtime::Static || o.runtime == Runtime::StaticDebug) args.push_back("-static");
            args.push_back("-Wl,--no-insert-timestamp");  // the same input gives the same file
        }
        if (emscripten()) {
            args.push_back("-fwasm-exceptions");
            if (!lto) args.push_back(optimizeFlag(o.optimize));  // its links optimize the JavaScript and the module
            inv.implicitOutputs.push_back(std::filesystem::path(r.output).replace_extension(".wasm").generic_string());
        }
        if (o.debugInfo != DebugInfo::None && !intel()) args.push_back("-g");  // icpx remarks on -g without -O
        // A GDB index: debuggers then need not open every .dwo to start.
        if (o.debugInfo == DebugInfo::Split && !linker.empty() && format() == ObjectFormat::Elf) args.push_back("-Wl,--gdb-index");
        // mold and lld start a thread per core, which costs a small link more than it gains.
        if (r.oneOfMany && !lto && format() == ObjectFormat::Elf && (linker == "mold" || linker == "lld")) args.push_back("-Wl,--threads=1");
        args.insert(args.end(), o.extraFlags.begin(), o.extraFlags.end());
        args.push_back("-o");
        args.push_back(r.output);
        args.insert(args.end(), r.objects.begin(), r.objects.end());
        for (const auto& lib : r.libraries) {
            // "Foundation.framework", or CMake's "-framework Foundation".
            const bool framework = lib.ends_with(".framework") && lib.find('/') == std::string::npos;
            if (framework || lib.starts_with("-framework ")) {
                args.insert(args.end(), {"-framework", framework ? lib.substr(0, lib.size() - 10) : lib.substr(11)});
                continue;
            }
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
        // copying them. Windhover never installs archives, so every one is internal.
        const std::string ar = std::filesystem::path(install_.ar).filename().string();
        const bool llvm = ar.find("llvm-ar") != std::string::npos || ar.starts_with("emar");
        if (ar == "libtool") {  // Apple's: one plain path per line
            inv.argv = {install_.ar, "-static", "-D", "-no_warning_for_no_symbols", "-o", r.output, "-filelist", rspPath};
            inv.removeOutputFirst = true;
            for (const auto& obj : r.objects) inv.rspContent += obj + "\n";
            return inv;
        }
        if (format() == ObjectFormat::MachO) {  // Apple's linker does not read thin archives
            inv.argv = {install_.ar, "qcsD", r.output, "@" + rspPath};
        } else
        inv.argv = llvm ? std::vector<std::string>{install_.ar, "qcsD", "--thin", r.output, "@" + rspPath}
                        : std::vector<std::string>{install_.ar, "qcsDT", r.output, "@" + rspPath};
        inv.removeOutputFirst = true;
        for (const auto& obj : r.objects) inv.rspContent += rspQuote(obj, install_.family) + "\n";
        return inv;
    }

private:
    ObjectFormat format() const noexcept { return install_.platform.format; }
    bool emscripten() const noexcept { return install_.platform.os == "emscripten"; }
    bool appleClang() const {
        return install_.cxx.find(".xctoolchain/") != std::string::npos || install_.cxx.find("/CommandLineTools/") != std::string::npos;
    }
    bool intel() const { return platform::toUtf8(platform::fromUtf8(install_.cxx).stem()).starts_with("ic"); }  // icpx

    // Clang's own version; 0 for GCC.
    int clangMajor() const {
        if (install_.family != Family::Clang) return 0;
        return install_.clangMajor ? install_.clangMajor : majorVersion(install_.version);
    }

    CompileInvocation assemble(const CompileOptions& o, const CompileRequest& r) const {
        CompileInvocation inv;
        auto& a = inv.argv;
        a.push_back(install_.cc);
        a.insert(a.end(), install_.flags.begin(), install_.flags.end());
        if (o.debugInfo != DebugInfo::None && !intel()) a.push_back("-g");
        if (!isDebugRuntime(o.runtime)) a.push_back("-DNDEBUG");
        if (!o.pathMapRoot.empty()) a.push_back("-ffile-prefix-map=" + o.pathMapRoot + "=.");
        for (const auto& d : o.defines) a.push_back("-D" + d);
        for (const auto& inc : o.includes) a.push_back("-I" + inc.path);
        a.insert(a.end(), o.extraFlags.begin(), o.extraFlags.end());
        a.insert(a.end(), {"-x", "assembler-with-cpp", "-MD", "-MF", r.depfile, "-c", r.source, "-o", r.object});
        return inv;
    }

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
    mutable std::optional<bool> sharedFunctions_;
    ToolFingerprint fp_;
    Naming naming_;
    std::vector<std::pair<std::string, std::string>> env_;
};

}  // namespace

std::unique_ptr<Toolchain> makeGcc(GccInstall install) {
    return std::make_unique<GccToolchain>(std::move(install));
}

}  // namespace windhover::toolchain
