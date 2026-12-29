#include <windhover/diag/codes.hpp>

#include <algorithm>
#include <array>
#include <cctype>

namespace windhover::diag {

namespace {

// Sorted by code (checked by the unit test).
constexpr std::array kIndex = std::to_array<CodeInfo>({
    // ---- E00xx: the manifest as a whole
    {"E0001", "Missing or unsupported format",
     "Every windhover.toml starts with `format = 1`. The number says which version of the file format the\n"
     "manifest uses, so that a newer windhover can read old manifests and an older one refuses new ones.\n"
     "Fix: add `format = 1`, or upgrade windhover if the manifest asks for a newer format."},
    {"E0002", "Key requires a newer format",
     "The key exists, but only from a later format version (for example 'modules' needs format = 2).\n"
     "Fix: remove the key, or raise `format` once your windhover supports that version."},
    {"E0004", "Part of the format, not implemented yet",
     "The key or value is reserved by the format, but this version of windhover does not implement it.\n"
     "Fix: remove it for now; it is accepted as soon as a windhover release implements it."},
    {"E0005", "Invalid TOML",
     "windhover.toml is not valid TOML (a missing quote or bracket, a duplicate key, ...). The message\n"
     "points at where the parser stopped. Fix the syntax there; see https://toml.io for the rules."},
    {"E0006", "No windhover.toml or windhover.build found",
     "windhover looks for one of them in the current folder and its parents (or in the folder given\n"
     "with -C). Fix: run it inside a project, pass -C <folder>, or start a project with `wind new`.\n"
     "(In a CMake project, `wind import` writes a windhover.toml.)"},
    {"E0010", "Not part of the build",
     "`wind explain` was given a file or target name that the build of this config does not know.\n"
     "Check the spelling and the config (-c); a source excluded by a [[when]] block or a glob is not part\n"
     "of the build either."},

    // ---- E01xx: keys and values
    {"E0101", "Unknown key",
     "Unknown keys are errors, not warnings, so that a typo such as 'include' for 'includes' cannot be\n"
     "silently ignored. The help line suggests the closest known key. Fix the spelling, or remove the key."},
    {"E0102", "Wrong type",
     "The key has a value of the wrong TOML type, for example a string where an array of strings is\n"
     "expected (`sources = \"a.cpp\"` instead of `sources = [\"a.cpp\"]`). The help line shows the expected form."},
    {"E0103", "Invalid value",
     "The value is not one of those the key accepts, or is out of range. The message lists the accepted\n"
     "values, for example `runtime = \"dynamic\" | \"dynamic-debug\" | \"static\" | \"static-debug\"`."},
    {"E0104", "Invalid name",
     "Names of tools, packages (vcpkg ports) and features have a restricted alphabet: tools use letters,\n"
     "digits, '_' and '-'; vcpkg ports and features use lowercase letters, digits and '-'. Rename it."},
    {"E0105", "Config inherits from an unknown config",
     "`[configs.<name>] inherits = \"<base>\"` must name a config that exists: one declared in [configs],\n"
     "or the built-in debug and release. Fix the name, or declare the base config."},
    {"E0106", "Cyclic config inheritance",
     "A config inherits from itself, directly or through other configs. Break the cycle so that every\n"
     "chain of 'inherits' ends at a config that inherits from nothing."},
    {"E0107", "Unknown config",
     "The config named with -c (or by a command) does not exist. The help line lists the known configs:\n"
     "those declared in [configs] plus the built-in debug and release."},
    {"E0108", "Missing required key",
     "A table is missing a key it cannot do without: [project] itself, 'members' in [workspace], 'find'\n"
     "in a [tools.<name>] table, and so on. The help line shows an example to add."},
    {"E0109", "[test] on a target that is not a test",
     "The [target.<name>.test] table (arguments, labels, timeout of a test run) is only allowed on targets\n"
     "with type = \"test\". Set the type to \"test\", or remove the table."},
    {"E0110", "Invalid version or path",
     "A package version must be a vcpkg version such as \"1.14.1\" (a minimum) or \"*\"; ranges are not\n"
     "supported. Paths in a manual package must be relative to its installed triplet folder,\n"
     "those in a prebuilt one to the manifest.\n"
     "[cache] backend = \"windhover\" is built in and takes no 'program'."},

    // ---- E02xx: references between targets and packages
    {"E0201", "Unknown target",
     "A 'deps' entry, pch_reuse_from or a test name refers to a target that does not exist (in this\n"
     "manifest or, in a workspace, any member). The help line suggests the closest name."},
    {"E0202", "Name is both a target and a package",
     "The name in 'deps' or 'packages' matches a local target and a package, so it is ambiguous. Write\n"
     "'pkg:<name>' for the package, or rename the target."},
    {"E0203", "Linking an executable or a test",
     "Only libraries can be linked. To run an executable during the build, use it as the tool of a\n"
     "[[generate]] step (its target needs host_tool = true)."},
    {"E0204", "Package not in [dependencies]",
     "A target uses a package that is not declared in [dependencies]. Declare it there (with a version or\n"
     "\"*\"), so that it is installed and its version recorded."},

    // ---- E03xx: sources and files
    {"E0310", "Glob matches build outputs",
     "A sources pattern reaches into out/ or a generated folder. Generated files change during the build,\n"
     "so they must be declared by the step that writes them: use [[target.<name>.generate]]."},
    {"E0311", "Sources pattern outside the project",
     "Sources patterns are relative to the folder of the manifest and may not leave the project (no\n"
     "absolute paths, no leading '..'). Move the files into the project, or use a workspace member."},
    {"E0312", "File type windhover cannot compile yet",
     "Sources may be C and C++ files (.c, .cpp, .cc, .cxx; headers are allowed and not compiled).\n"
     "Other types (assembly, resources, module interface units) are not supported yet: add the file to\n"
     "'exclude', or narrow the glob."},
    {"E0314", "PCH header does not exist",
     "The 'pch' key must name an existing header, relative to the manifest's folder. Fix the path, or\n"
     "create it with `wind pch <target> --apply`."},

    // ---- E04xx: conditions and merging
    {"E0401", "Invalid cfg expression",
     "A [[when]] cfg expression could not be parsed. Use all(...), any(...), not(...), or a key such as\n"
     "windows, linux, or config = \"release\"; strings are quoted."},
    {"E0402", "Unknown cfg key",
     "The cfg expression uses a key windhover does not know. Known keys: os, arch, config, toolchain, and\n"
     "the flags windows, linux, macos, ios, android, apple, wasm, unix, debug_assertions."},
    {"E0411", "'type' in a conditional block",
     "A target's type is the same for every configuration and platform, so it cannot be set in a [[when]]\n"
     "block or a config override. Set it once, at the top of the target."},
    {"E0420", "Conflicting values from two [[when]] blocks",
     "Two [[when]] blocks that both match set the same scalar key to different values. windhover treats\n"
     "this as an error instead of letting the last one win. Make the conditions exclusive."},
    {"E0421", "A define with two values",
     "`NAME` and `NAME=value` (or two different values) are defined at the same level. Keep one, or move\n"
     "one into a [[when]] block or another visibility (public / private)."},
    {"E0422", "Both 'pch' and 'pch_reuse_from'",
     "A target either has its own precompiled header ('pch') or reuses another target's\n"
     "('pch_reuse_from'), not both. Remove one."},
    {"E0423", "Invalid pch_reuse_from",
     "pch_reuse_from must name another target that has a 'pch'. A target cannot reuse its own header."},
    {"E0424", "PCH reuse with different compile flags",
     "A precompiled header can only be used by compiles with the same flags (defines, standard, warnings,\n"
     "-fPIC, ...). The message lists what differs. Align the settings, or give the target its own 'pch'.\n"
     "On Linux an optimized executable cannot reuse a library's PCH because -fPIC differs."},
    {"E0425", "std_pch with pch or pch_reuse_from",
     "std_pch = true makes a precompiled header of the standard headers a target includes; it cannot be\n"
     "combined with 'pch' or 'pch_reuse_from'. Put the standard headers into your own pch.h instead."},
    {"E0426", "import_std needs C++23",
     "`import std;` is part of C++23. Set cxx_standard = 23 (or later) on the target, or remove import_std."},
    {"E0427", "A module declared twice",
     "Two sources of one target declare the same C++20 module or partition (`export module name;`). A name\n"
     "stands for one interface; rename one of them, or keep one out of the target with `exclude`."},
    {"E0428", "C++20 modules with Apple's Clang",
     "The Clang in Xcode is built without C++20 modules. Upstream Clang has them: `brew install llvm`."},

    // ---- E05xx: workspaces
    {"E0501", "Duplicate target name in a workspace",
     "Target names must be unique across all workspace members, because deps refer to targets by name.\n"
     "Rename one of them."},
    {"E0502", "Root-only setting in a workspace member",
     "[workspace], [configs], [toolchain], [tools], [dependencies], [vcpkg] and [cache] are chosen once for\n"
     "the whole build, in the workspace root's manifest. Move the setting there."},
    {"E0503", "Workspace member has no manifest",
     "A folder listed in [workspace] members has no windhover.toml and no windhover.build. Add one, or remove the folder from\n"
     "the list."},
    {"E0504", "Default member is not a member",
     "Every entry of [workspace] default_members must also be matched by 'members'."},
    {"E0505", "Workspace member outside the root",
     "Members are folders inside the workspace root, given as relative paths (globs allowed). Absolute\n"
     "paths and '..' are not allowed."},

    // ---- E06xx: generated files
    {"E0601", "Invalid [[generate]] outputs or placeholders",
     "A generate step's outputs are relative to the target's generated folder, and every ${out:...} in\n"
     "its arguments must name one of them. Fix the path or add the file to 'outputs'."},
    {"E0602", "Unknown generate tool",
     "The tool of a [[generate]] step must be declared in [tools] (a program found on PATH) or be an\n"
     "executable target with host_tool = true."},
    {"E0603", "Tool not found",
     "A [tools.<name>] program was not found on PATH under any of the names in 'find'. Install it, add\n"
     "its folder to PATH, or list the name it has on this machine (for example python3 and python)."},
    {"E0604", "Two generate steps with the same name",
     "Generate step names must be unique within a target. Rename one."},
    {"E0605", "host_tool on a target that is not an executable",
     "Only executables can run during the build. Remove host_tool, or make the target an executable."},
    {"E0606", "Generator did not produce an output",
     "A [[generate]] step finished successfully but did not write one of its declared outputs. Check the\n"
     "${out:...} argument the tool writes to, or remove the file from 'outputs'."},
    {"E0607", "Two generate steps write one file",
     "Every generated file has one step that writes it. A for_each step runs once per file, so its\n"
     "'outputs' need ${stem} or ${name}, and two matching files need different names."},
    {"E0608", "runtime_dir on a library",
     "runtime_dir copies generated files next to a program, so it belongs to the executable (or test)\n"
     "that reads them."},
    {"E0609", "Configure checks cannot run",
     "The C compiler failed on a program that should always work, so check_headers and check_functions\n"
     "of a [[configure]] step have no answer. Check the compiler and the check_libraries."},

    // ---- E07xx: packages and ABI settings
    {"E0701", "Contradictory ABI settings",
     "A config's runtime library does not match what [vcpkg] requires, for example release_in_debug = true\n"
     "with a debug runtime. Change the config's runtime, or the [vcpkg] setting."},
    {"E0702", "Version without a baseline",
     "A dependency has a version constraint, but [vcpkg] has no baseline (the registry commit that\n"
     "versions are resolved against). Set [vcpkg] baseline, or write \"*\" to use the vcpkg checkout's ports."},
    {"E0703", "Condition vcpkg cannot express",
     "A [[when]] condition on a dependency could not be translated into a vcpkg platform expression.\n"
     "Use os/arch conditions, or move the dependency out of the conditional block."},
    {"E0704", "Configs need different vcpkg triplets",
     "Two configs use different runtime kinds (static and dynamic), so they need different vcpkg\n"
     "triplets. Build them separately (-c), or give them the same runtime kind."},
    {"E0705", "Keys of different library sources mixed",
     "A dependency with 'pkg_config' is a library installed on the system. Only 'link' and 'platform' go\n"
     "with it, and only 'platform' with 'prebuilt' and 'nuget'. 'conan' also takes 'options'. The other\n"
     "keys belong to vcpkg packages."},

    // ---- E08xx: cache
    {"E0801", "[cache] program not found",
     "The [cache] backend (sccache or ccache) or its 'program' was not found. Install it, fix the path,\n"
     "or use backend = \"windhover\" (the built-in cache)."},

    // ---- E09xx: windhover.build scripts
    {"E0901", "Syntax error in a script",
     "A windhover.build script cannot be read at the marked place. A statement ends with its line, except\n"
     "inside ( ) and [ ]. A variable is created with `let x = 1` and written without a '$', except\n"
     "inside \"...\", where ${x} puts it into the text."},
    {"E0902", "Error in a script",
     "A windhover.build script did something that does not work: a name that does not exist, a value of the\n"
     "wrong type, a missing argument. Values are never converted silently; str(x) and int(x) convert.\n"
     "The notes of the message say which functions were being called."},
    {"E0903", "The script stopped the build",
     "The project's windhover.build script called fail() with this message."},
    {"E0904", "Depends on the configuration",
     "One run of a script describes every configuration and compiler, so it does not know which one is being\n"
     "built. `if config == \"release\" { ... }` and `if compiler == \"msvc\" { ... }` work inside a target,\n"
     "where they change its settings only for that configuration. Variables, the list of targets and\n"
     "messages cannot depend on them. The operating system (os, windows, linux) is known everywhere."},
    {"E0905", "The script runs for too long",
     "A script stopped at a safety limit: a loop or a function that calls itself does not end, or lists are\n"
     "nested too deeply."},
    {"E0906", "File or program of a script failed",
     "read(), read_toml() or include() could not read a file, or the program of run() failed. Paths are\n"
     "relative to the project folder, and for include() to the file that contains it.\n"
     "run([...], default = \"...\") goes on with the default instead."},
    {"E0907", "Unknown option or invalid value",
     "-D <name>=<value> sets an option that the windhover.build script declares with option(). The name is\n"
     "not declared, or the value does not fit. `wind options` lists the options."},

    // ---- E2xxx: the build graph
    {"E2001", "Dependency cycle",
     "Targets (or build steps) depend on each other in a cycle, so there is no order to build them in.\n"
     "The message lists the cycle; remove one of the dependencies."},
    {"E2002", "Two steps write the same file",
     "Every file in the build has exactly one step that writes it. Two targets or generate steps produce\n"
     "the same path; rename one output."},
    {"E2101", "Undeclared generated input",
     "A compile read a file in the build folder that no step declares, or that its target is not ordered\n"
     "after. It may have worked by luck (the file happened to exist), but the next clean or parallel build\n"
     "can fail or use a stale copy. Declare the file in the outputs of the [[generate]] step that writes\n"
     "it, and make the reading target depend on the target that generates it."},

    // ---- E3xxx: toolchains and packages
    {"E3001", "No C++ toolchain found",
     "No usable compiler was found: GCC or Clang on PATH (Linux, macOS), or Visual Studio with the C++\n"
     "tools (Windows). `wind doctor` shows what was found; [toolchain] prefer or WINDHOVER_TOOLCHAIN\n"
     "chooses among several."},
    {"E3002", "Visual Studio not found",
     "windhover uses vswhere.exe to find a Visual Studio installation with the \"Desktop development with\n"
     "C++\" workload (x64 tools). Install it, or the Build Tools for Visual Studio."},
    {"E3003", "MSVC environment setup failed",
     "Running vcvarsall.bat failed or did not define the expected variables. Repair the Visual Studio\n"
     "installation; `wind doctor` shows which installation was used."},
    {"E3004", "Compiler probe failed",
     "A test compile (or --version) with the selected compiler failed. The output is shown; it is usually\n"
     "a broken installation or a missing component."},
    {"E3005", "import std is not available",
     "The toolchain has no std module source: GCC needs version 15; Clang needs libstdc++ 15, or libc++ 17\n"
     "(-stdlib=libc++ in compile_options and link_options); MSVC needs Visual Studio 2022 17.5; clang-cl 20."},
    {"E3006", "Portable cache keys not supported by this toolchain",
     "[cache] portable = true needs reliable path mapping in the compiler (-ffile-prefix-map on GCC and\n"
     "Clang, /d1trimfile on MSVC). It is refused for toolchains without it rather than silently falling back."},
    {"E3010", "Unknown platform",
     "--platform, [toolchain] platform or WINDHOVER_PLATFORM names a system that Windhover does not know. Use a\n"
     "system and an architecture (android-arm64, ios-simulator, linux-riscv64, emscripten), a target triple\n"
     "(aarch64-linux-gnu), or describe the platform in [platform.<name>]."},
    {"E3011", "No compiler for the platform",
     "Building for another system needs its compiler or SDK: the Android NDK (ANDROID_NDK_HOME), Xcode on a\n"
     "Mac, the Emscripten SDK (EMSDK), the WASI SDK (WASI_SDK_PATH), or a GCC or Clang for its target triple.\n"
     "[platform.<name>] can name a compiler and sysroot."},
    {"E3012", "Programs of this platform cannot run here",
     "The program is built for another system, and no emulator or device to run them on was found. Install one\n"
     "(qemu-user for Linux, wine for Windows, adb for Android, node for Emscripten, wasmtime for WASI), or set\n"
     "runner in [platform.<name>] to the command that starts a program."},
    {"E3100", "vcpkg not found",
     "Dependencies are installed with vcpkg. Set VCPKG_ROOT, or [vcpkg] root, to a vcpkg checkout."},
    {"E3101", "vcpkg install failed",
     "vcpkg could not install a port. Its output is shown; the build log of the failing port is in the\n"
     "vcpkg buildtrees folder it names."},
    {"E3102", "Dependency missing from vcpkg.json",
     "With [vcpkg] manifest = \"user\" you maintain vcpkg.json yourself, and every [dependencies] entry must\n"
     "be listed there. Add it, or let windhover generate vcpkg.json."},
    {"E3103", "vcpkg.json conflict",
     "windhover generates vcpkg.json unless [vcpkg] manifest = \"user\". A vcpkg.json that it did not\n"
     "generate is never overwritten: set manifest = \"user\" to keep yours, or delete it."},
    {"E3110", "Package does not export the CMake target",
     "The package's CMake config does not define the target named in the dependency's 'targets'. The\n"
     "message lists the targets it does define."},
    {"E3111", "Package usage could not be resolved",
     "None of the alternatives in the package's usage file resolved, and it has no CMake config to read.\n"
     "Describe it by hand with includes / libs in [dependencies.<name>]."},
    {"E3112", "CMake File API error",
     "windhover reads CMake's File API replies (for package probes and `import`). The build tree has\n"
     "no reply, or the query could not be written. Re-run cmake on that build tree."},
    {"E3113", "cmake not found",
     "cmake is needed once to read the usage of some packages, and by `import`. Install it or add it\n"
     "to PATH; the result is cached, so later builds do not need it."},
    {"E3114", "Package not resolved",
     "A target uses a package that the dependency step did not resolve, usually after an earlier error.\n"
     "Fix the first error, or run `wind deps` to see the packages."},
    {"E3115", "pkg-config module not found",
     "pkg-config does not know a module named in a dependency's 'pkg_config'. Install the library's\n"
     "development package, or add the folder of its .pc file to PKG_CONFIG_PATH."},
    {"E3116", "pkg-config not found",
     "A dependency uses 'pkg_config', and neither pkg-config nor pkgconf is on PATH. Install one, or set\n"
     "the PKG_CONFIG environment variable to its path."},
    {"E3117", "Conan not found",
     "A dependency uses 'conan', and the conan program is not on PATH. Install it with `pipx install conan`."},
    {"E3118", "Conan failed",
     "`conan install` could not get or build a library: its message follows. Check the name and version on\n"
     "https://conan.io/center. Libraries without a ready binary are compiled, which may need more tools."},
    {"E3119", "NuGet package not usable",
     "A dependency uses 'nuget', and the package could not be downloaded or read. Only packages made for C++\n"
     "work, on Windows, with Visual Studio's compiler or clang-cl."},
    {"E3120", "Invalid CPS file",
     "A Common Package Specification (.cps) file could not be used: invalid JSON, or missing required\n"
     "fields (name, components, cps_path or prefix)."},
    {"E3130", "Not a CMake project",
     "`wind import` works in a folder with a CMakeLists.txt (also in build/cmake or cmake), or on a CMake\n"
     "build folder (with CMakeCache.txt) that was configured. Run it there, or name the folder."},
    {"E3131", "File already exists",
     "`wind import` does not overwrite an existing windhover.toml. Pass --force, or -o to write\n"
     "elsewhere (- for the terminal)."},
    {"E3132", "CMake could not configure the project",
     "`wind import` runs CMake on the project, and CMake failed: its message follows. Usually a library is\n"
     "not installed, or the project needs an option. Give options with `wind import --custom -DNAME=VALUE`,\n"
     "or configure the project yourself and run `wind import <build folder>`."},
    {"E3190", "Invalid JSON",
     "A JSON file windhover reads (vcpkg.json, CPS, File API replies) is not valid JSON. The offset of the\n"
     "problem is in the message."},
    {"E3200", "Invalid library file",
     "A library (.lib or .a) of a dependency could not be read as an archive. It may be truncated or not\n"
     "a library at all."},
    {"E3201", "Dependency built with another runtime library",
     "MSVC: a dependency's objects were compiled for another C runtime (/MD, /MDd, /MT, /MTd) than this\n"
     "config uses. Linking them causes LNK2038 errors or crashes. Rebuild the dependency for this config\n"
     "(vcpkg: the triplet), or change the config's runtime."},
    {"E3202", "Dependency built with another _ITERATOR_DEBUG_LEVEL",
     "MSVC: debug and release standard library types have different layouts. A dependency was built\n"
     "with another _ITERATOR_DEBUG_LEVEL than this config. Use the matching debug or release build of it."},
    {"E3204", "Dependency built for another machine type",
     "A dependency's objects are for another architecture (for example x86 instead of x64). Use a vcpkg\n"
     "triplet for this architecture."},

    // ---- E4xxx: running the build
    {"E4001", "ninja not found",
     "windhover runs builds with Ninja, which ships next to windhover. Reinstall windhover, or put ninja\n"
     "on PATH."},
    {"E4002", "ninja tool failed",
     "A ninja query that `explain` uses failed. Its output is shown; a broken build.ninja is rewritten by\n"
     "the next `wind build`."},
    {"E4101", "Invalid PE image",
     "Windows: a DLL or executable to be deployed next to a program could not be read. It may be\n"
     "truncated or not a Windows binary."},
    {"E4102", "Cannot read an object's symbols",
     "Windows, link_mode = \"component\": each static library is built as a DLL that exports the functions\n"
     "found in its object files. This object holds no readable symbols, for example because a\n"
     "compile_options entry turns on link-time optimization."},
    {"E4103", "Variable used across DLLs",
     "Windows, link_mode = \"component\": a program or library uses a global variable or static data member\n"
     "of another library directly. Functions cross DLLs without changes, variables do not, so the linker\n"
     "reports the variable as unresolved. Put it behind a function that returns a reference to it, or\n"
     "define it in the header with `inline` if each DLL may have its own copy (constants)."},

    // ---- E7xxx: the build cache
    {"E7001", "Cache folder problem",
     "Windhover's own cache could not use its folder: none could be determined, or a file could not be\n"
     "created or removed. Set WINDHOVER_CACHE_DIR to a writable folder."},

    // ---- Warnings
    {"W0301", "Sources glob matched nothing",
     "A sources pattern matched no file. It is often a typo in the pattern or the folder; a target with no\n"
     "sources at all is still built."},
    {"W0302", "Cache keys stay absolute",
     "With a shared [cache] remote, only checkouts at the same path share entries, because this toolchain's\n"
     "keys contain absolute paths. Build at a fixed path on every machine, or use a toolchain with path\n"
     "mapping and [cache] portable = true."},
    {"W0501", "Workspace pattern matched nothing",
     "A [workspace] members pattern matched no folder that has a windhover.toml."},
    {"W3200", "Library not checked",
     "A dependency's library could not be read for the ABI checks (E3201-E3204); the build goes on without\n"
     "them for that library."},
    {"W3203", "Dependency uses link-time code generation",
     "MSVC: the library contains /GL objects. The linker then restarts with /LTCG, which is slow and needs\n"
     "the same toolset version that compiled them. Prefer a dependency build without /GL."},
});

constexpr bool sortedIndex() {
    for (std::size_t i = 1; i < kIndex.size(); ++i)
        if (!(kIndex[i - 1].code < kIndex[i].code)) return false;
    return true;
}
static_assert(sortedIndex(), "keep the error index sorted by code");

}  // namespace

std::span<const CodeInfo> codeIndex() noexcept { return kIndex; }

bool looksLikeCode(std::string_view s) noexcept {
    if (s.size() != 5) return false;
    const char k = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    if (k != 'E' && k != 'W') return false;
    return std::all_of(s.begin() + 1, s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

const CodeInfo* findCode(std::string_view code) noexcept {
    if (!looksLikeCode(code)) return nullptr;
    char key[5];
    key[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(code[0])));
    std::copy(code.begin() + 1, code.end(), key + 1);
    const std::string_view k(key, 5);
    const auto it = std::lower_bound(kIndex.begin(), kIndex.end(), k,
                                     [](const CodeInfo& c, std::string_view v) { return c.code < v; });
    return it != kIndex.end() && it->code == k ? &*it : nullptr;
}

}  // namespace windhover::diag
