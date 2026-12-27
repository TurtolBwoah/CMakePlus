// Building for another system: which compiler, flags and SDK each platform
// needs, and how its programs run here.
#include <cmakeplus/toolchain/platform.hpp>

#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include "detail/cache.hpp"
#include "detail/platform.hpp"

#include <algorithm>
#include <array>
#include <format>

namespace cmakeplus::toolchain {

namespace {

// One spelling per architecture.
std::string normalArch(std::string_view a) {
    if (a == "arm64" || a == "aarch64" || a == "arm64e") return "aarch64";
    if (a == "x86_64" || a == "amd64" || a == "x64") return "x86_64";
    if (a == "x86" || (a.size() == 4 && a[0] == 'i' && a.ends_with("86"))) return "x86";
    if (a == "arm64_32" || a == "armeb") return std::string(a);
    if (a.starts_with("arm") || a.starts_with("thumb")) return "arm";
    if (a == "powerpc64le") return "ppc64le";
    if (a == "powerpc64") return "ppc64";
    if (a == "powerpc") return "ppc";
    if (a == "mipsisa64r6el") return "mips64el";
    return std::string(a);
}

constexpr std::array<std::string_view, 20> kArchs{
    "aarch64", "arm64_32", "arm", "x86_64", "x86", "riscv64", "riscv32", "ppc64le", "ppc64", "ppc", "s390x", "loongarch64", "mips", "mipsel",
    "mips64", "mips64el", "sparc64", "wasm32", "wasm64", "avr"};

bool isArch(std::string_view a) { return std::ranges::find(kArchs, normalArch(a)) != kArchs.end(); }

// In platform names: "arm64" rather than "aarch64".
std::string nameArch(std::string_view arch) { return arch == "aarch64" ? "arm64" : std::string(arch); }

struct Os {
    std::string_view name;
    std::string_view archs;  // the first is what a name without one means; "" = this machine's
    std::string_view sdk = {}, simulatorSdk = {};  // Apple
    std::string_view triple = {};                  // Apple: the system in a triple
    std::string_view minVersion = {};
};

// The Apple defaults are the first systems whose C++ library has std::format.
constexpr std::array kSystems{
    Os{"linux", ""},
    Os{"windows", "x86_64"},
    Os{"macos", "", "macosx", {}, "macosx", "13.3"},
    Os{"ios", "aarch64", "iphoneos", "iphonesimulator", "ios", "16.3"},
    Os{"tvos", "aarch64", "appletvos", "appletvsimulator", "tvos", "16.3"},
    Os{"watchos", "aarch64", "watchos", "watchsimulator", "watchos", "9.3"},
    Os{"visionos", "aarch64", "xros", "xrsimulator", "xros", "1.0"},
    Os{"android", "aarch64", {}, {}, {}, "24"},
    Os{"freebsd", "x86_64"},
    Os{"openbsd", "x86_64"},
    Os{"netbsd", "x86_64"},
    Os{"emscripten", "wasm32"},
    Os{"wasi", "wasm32"},
};

struct Name {
    const Os* os = nullptr;
    bool simulator = false;
    std::string arch;
};

std::optional<Name> parseName(std::string_view name) {
    const auto dash = name.find('-');
    const auto os = std::ranges::find(kSystems, name.substr(0, dash), &Os::name);
    if (os == kSystems.end()) return std::nullopt;
    Name n{&*os, false, std::string(os->archs.empty() ? hostArch() : os->archs)};
    std::string_view rest = dash == std::string_view::npos ? std::string_view() : name.substr(dash + 1);
    if (!os->simulatorSdk.empty() && (rest == "simulator" || rest.starts_with("simulator-"))) {
        n.simulator = true;
        n.arch = hostArch();
        rest.remove_prefix(std::min<std::size_t>(rest.size(), 10));
    } else if (dash != std::string_view::npos && rest.empty()) {
        return std::nullopt;
    }
    if (rest.empty()) return n;
    if (!isArch(rest)) return std::nullopt;
    n.arch = normalArch(rest);
    if (os->archs == "wasm32" && n.arch != "wasm32") return std::nullopt;
    return n;
}

std::optional<std::string> tool(const std::filesystem::path& dir, std::string_view name) {
#ifdef _WIN32
    for (const std::string_view suffix : {".exe", ".bat", ".cmd", ""}) {
#else
    for (const std::string_view suffix : {""}) {
#endif
        const auto p = dir / platform::fromUtf8(std::string(name) + std::string(suffix));
        if (const auto st = platform::statFile(p); st.exists && !st.isDirectory) return platform::toUtf8(p);
    }
    return std::nullopt;
}

std::optional<std::string> onPath(const std::string& name) {
    const auto p = platform::findOnPath(name);
    if (!p) return std::nullopt;
    return platform::toUtf8(std::filesystem::absolute(*p));
}

std::optional<std::filesystem::path> envDir(const char* name) {
    const auto v = platform::getEnv(name);
    if (!v || v->empty()) return std::nullopt;
    return platform::fromUtf8(*v);
}

diag::Unexpected missing(std::string message, std::string help) {
    diag::Error e = diag::makeError("E3011", std::move(message));
    e.help.push_back(std::move(help));
    return std::unexpected(std::move(e));
}

// ---- Android

// The triple that the NDK's clang and vcpkg use, without the API level.
std::string androidTriple(const std::string& arch) {
    if (arch == "arm") return "armv7a-linux-androideabi";
    if (arch == "x86") return "i686-linux-android";
    return arch + "-linux-android";
}

// The newest of the NDKs that Android Studio keeps side by side in <sdk>/ndk/<version>.
std::optional<std::filesystem::path> newestNdk(const std::filesystem::path& sdk) {
    std::error_code ec;
    std::vector<std::pair<std::vector<int>, std::filesystem::path>> found;
    for (const auto& e : std::filesystem::directory_iterator(sdk / "ndk", ec)) {
        std::vector<int> version(1, 0);
        for (const char c : platform::toUtf8(e.path().filename())) {
            if (c == '.') version.push_back(0);
            else if (c >= '0' && c <= '9') version.back() = version.back() * 10 + (c - '0');
        }
        if (std::filesystem::is_directory(e.path() / "toolchains" / "llvm" / "prebuilt", ec)) found.emplace_back(std::move(version), e.path());
    }
    if (found.empty()) return std::nullopt;
    return std::ranges::max_element(found)->second;
}

std::optional<std::filesystem::path> findNdk() {
    for (const char* v : {"ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "ANDROID_NDK"})
        if (auto d = envDir(v)) return d;
    std::vector<std::filesystem::path> sdks;
    for (const char* v : {"ANDROID_HOME", "ANDROID_SDK_ROOT"})
        if (auto d = envDir(v)) sdks.push_back(*d);
    if (auto h = envDir("HOME")) sdks.insert(sdks.end(), {*h / "Android" / "Sdk", *h / "Library" / "Android" / "sdk"});
    if (auto l = envDir("LOCALAPPDATA")) sdks.push_back(*l / "Android" / "Sdk");
    for (const auto& s : sdks)
        if (auto n = newestNdk(s)) return n;
    return std::nullopt;
}

diag::Result<detail::PlatformTools> androidTools(const Name& n, const PlatformSettings& s) {
    const auto ndk = findNdk();
    if (!ndk) return missing("the Android NDK was not found", "install it with Android Studio or sdkmanager, or set ANDROID_NDK_HOME to its folder");
    std::error_code ec;
    detail::PlatformTools t;
    // One folder, named after the machine the NDK runs on.
    for (const auto& host : std::filesystem::directory_iterator(*ndk / "toolchains" / "llvm" / "prebuilt", ec)) {
        const auto bin = host.path() / "bin";
        const auto cxx = tool(bin, "clang++"), cc = tool(bin, "clang"), ar = tool(bin, "llvm-ar");
        if (cxx && cc && ar) t.cxx = *cxx, t.cc = *cc, t.ar = *ar;
    }
    if (t.cxx.empty()) return missing(std::format("there is no compiler in the Android NDK at {}", platform::toUtf8(*ndk)), "set ANDROID_NDK_HOME to a complete NDK (r23 or newer)");
    t.minVersion = s.minVersion.empty() ? std::string(n.arch == "riscv64" ? "35" : n.os->minVersion) : s.minVersion;
    t.triple = androidTriple(n.arch) + t.minVersion;
    t.flags = {"--target=" + t.triple};
    t.linkFlags = {"-static-libstdc++"};  // the system has no C++ library for programs; as with CMake
    t.sdk = platform::toUtf8(*ndk);
    t.stamps = {platform::toUtf8(*ndk / "source.properties")};
    return t;
}

// ---- Apple

diag::Result<std::string> xcrun(const std::string& sdk, std::vector<std::string> args) {
    args.insert(args.begin(), {"--sdk", sdk});
    platform::ProcessSpec spec;
    spec.exe = "xcrun";
    spec.args = args;
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r || r->exitCode != 0)
        return missing(std::format("Xcode has no SDK '{}'", sdk),
                       sdk == "macosx" ? "install the command line tools: xcode-select --install"
                                       : "install Xcode with this platform, and select it: sudo xcode-select -s /Applications/Xcode.app");
    std::string out = r->output;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out.substr(out.find_last_of('\n') + 1);
}

diag::Result<detail::PlatformTools> appleTools(const Name& n, const PlatformSettings& s) {
    if (hostOs() != "macos") return missing(std::format("building for {} needs a Mac with Xcode", n.os->name), "or set cxx and sysroot in [platform.<name>] for another Apple toolchain, such as osxcross");
    const std::string sdk(n.simulator ? n.os->simulatorSdk : n.os->sdk);
    detail::PlatformTools t;
    for (const auto& [out, what] : {std::pair{&t.cxx, "clang++"}, std::pair{&t.cc, "clang"}, std::pair{&t.ar, "libtool"}}) {
        auto p = xcrun(sdk, {"--find", what});
        if (!p) return std::unexpected(p.error());
        *out = *p;
    }
    auto root = xcrun(sdk, {"--show-sdk-path"});
    if (!root) return std::unexpected(root.error());
    auto version = xcrun(sdk, {"--show-sdk-version"});
    if (!version) return std::unexpected(version.error());
    t.sdk = s.sysroot.empty() ? *root : s.sysroot;
    t.sdkVersion = *version;
    t.minVersion = s.minVersion.empty() ? std::string(n.os->minVersion) : s.minVersion;
    const std::string arch = n.arch == "aarch64" ? "arm64" : n.arch == "x86" ? "i386" : n.arch;
    t.triple = std::format("{}-apple-{}{}{}", arch, n.os->triple, t.minVersion, n.simulator ? "-simulator" : "");
    t.flags = {"--target=" + t.triple, "-isysroot", t.sdk};
    // The links of /var/db move when another Xcode is selected.
    t.stamps = {t.sdk + "/SDKSettings.json", "/var/db/xcode_select_link"};
    return t;
}

// ---- WebAssembly

diag::Result<detail::PlatformTools> emscriptenTools() {
    std::vector<std::filesystem::path> dirs;
    if (auto d = envDir("EMSDK")) dirs.push_back(*d / "upstream" / "emscripten");
    if (auto d = envDir("EMSCRIPTEN_ROOT")) dirs.push_back(*d);
    if (auto p = onPath("em++")) dirs.push_back(platform::fromUtf8(*p).parent_path());
    for (const auto& d : dirs) {
        const auto cxx = tool(d, "em++"), cc = tool(d, "emcc"), ar = tool(d, "emar");
        if (!cxx || !cc || !ar) continue;
        detail::PlatformTools t;
        t.cxx = *cxx, t.cc = *cc, t.ar = *ar;
        t.triple = "wasm32-unknown-emscripten";
        t.sdk = platform::toUtf8(d);
        // em++ is a script: an update of the SDK changes these.
        t.stamps = {platform::toUtf8(d / "emscripten-version.txt")};
        return t;
    }
    return missing("Emscripten was not found", "install the Emscripten SDK (https://emscripten.org), and run its emsdk_env script or set EMSDK to its folder");
}

diag::Result<detail::PlatformTools> wasiTools() {
    std::vector<std::filesystem::path> dirs;
    if (auto d = envDir("WASI_SDK_PATH")) dirs.push_back(*d);
    dirs.push_back("/opt/wasi-sdk");
    for (const auto& d : dirs) {
        const auto cxx = tool(d / "bin", "clang++"), cc = tool(d / "bin", "clang"), ar = tool(d / "bin", "llvm-ar");
        if (!cxx || !cc || !ar) continue;
        detail::PlatformTools t;
        t.cxx = *cxx, t.cc = *cc, t.ar = *ar;
        t.triple = "wasm32-wasip1";
        t.flags = {"--target=" + t.triple};
        t.sdk = platform::toUtf8(d);
        return t;
    }
    return missing("the WASI SDK was not found", "install it (https://github.com/WebAssembly/wasi-sdk) and set WASI_SDK_PATH to its folder");
}

// ---- everything with a target triple

std::string gnuTriple(const Name& n) {
    if (n.os->name == "windows") return (n.arch == "x86" ? std::string("i686") : n.arch) + "-w64-mingw32";
    if (n.os->name != "linux") return n.arch + "-unknown-" + std::string(n.os->name);
    if (n.arch == "arm") return "arm-linux-gnueabihf";
    if (n.arch == "x86") return "i686-linux-gnu";
    if (n.arch == "ppc64le") return "powerpc64le-linux-gnu";
    if (n.arch == "ppc64") return "powerpc64-linux-gnu";
    if (n.arch == "ppc") return "powerpc-linux-gnu";
    if (n.arch == "mips64" || n.arch == "mips64el") return n.arch + "-linux-gnuabi64";
    return n.arch + "-linux-gnu";
}

// A GCC or Clang named after the triple, else Clang, which compiles for every target.
diag::Result<detail::PlatformTools> tripleTools(const std::string& triple, const PlatformSettings& s, const std::vector<std::string>& prefer) {
    detail::PlatformTools t;
    t.triple = triple;
    const auto sysroot = [&] {
        if (!s.sysroot.empty()) t.flags.push_back("--sysroot=" + s.sysroot);
        t.sdk = s.sysroot;
    };
    std::vector<std::string> families{"gcc", "clang"};
    for (const auto& p : prefer) {
        if (p == "clang" || p == "cmakeplus-clang") families = {"clang", "gcc"};
        if (p == "clang" || p == "cmakeplus-clang" || p == "gcc") break;
    }
    for (const auto& family : families) {
        const bool clang = family == "clang";
        for (const std::string& prefix : clang ? std::vector<std::string>{triple + "-", ""} : std::vector<std::string>{triple + "-"}) {
            const auto cxx = onPath(prefix + (clang ? "clang++" : "g++")), cc = onPath(prefix + (clang ? "clang" : "gcc"));
            if (!cxx || !cc) continue;
            t.cxx = *cxx, t.cc = *cc;
            if (prefix.empty()) t.flags.push_back("--target=" + triple);
            sysroot();
            return t;
        }
    }
    return missing(std::format("no compiler for {} was found", triple),
                   std::format("install {0}-g++ (on Debian and Ubuntu: apt install g++-{1}) or Clang", triple, [&] {
                       std::string package = triple;
                       if (package.ends_with("-w64-mingw32")) return std::string("mingw-w64");
                       std::ranges::replace(package, '_', '-');
                       return package;
                   }()));
}

// ---- running

std::vector<std::string> findRunner(const Platform& p, const detail::PlatformTools& t) {
    const auto first = [](std::initializer_list<std::string> names) -> std::vector<std::string> {
        for (const auto& n : names)
            if (auto f = onPath(n)) return {*f};
        return {};
    };
    if (p.simulator) return {"xcrun", "simctl", "spawn", "booted"};
    if (p.os == "android") {
        auto adb = onPath("adb");
        for (const char* v : {"ANDROID_HOME", "ANDROID_SDK_ROOT"})
            if (auto d = envDir(v); d && !adb) adb = tool(*d / "platform-tools", "adb");
        if (!adb) return {};
        return {"__adb-run", *adb};
    }
    if (p.os == "emscripten") {
        if (auto n = platform::getEnv("EMSDK_NODE"); n && !n->empty()) return {*n};
        return first({"node"});
    }
    if (p.os == "wasi") {
        auto r = first({"wasmtime"});
        if (!r.empty()) r.insert(r.end(), {"run", "--dir=."});
        return r;
    }
    if (p.os == "windows") return first({"wine64", "wine"});
    if (p.os == "linux" && hostOs() == "linux") {
        const std::string qemu = "qemu-" + (p.arch == "x86" ? std::string("i386") : p.arch);
        auto r = first({qemu, qemu + "-static"});
        if (r.empty()) return r;
        // Where Debian and Fedora keep the libraries of cross-compiled programs.
        for (const auto& dir : {t.sdk, "/usr/" + t.triple, "/usr/" + t.triple + "/sys-root"})
            if (!dir.empty() && platform::statFile(platform::fromUtf8(dir) / "lib").exists) {
                r.insert(r.end(), {"-L", dir});
                break;
            }
        return r;
    }
    return {};
}

}  // namespace

std::string_view hostOs() noexcept {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__FreeBSD__)
    return "freebsd";
#elif defined(__OpenBSD__)
    return "openbsd";
#elif defined(__NetBSD__)
    return "netbsd";
#elif defined(__ANDROID__)
    return "android";
#else
    return "linux";
#endif
}

std::string_view hostArch() noexcept {
#if defined(_M_ARM64) || defined(__aarch64__)
    return "aarch64";
#elif defined(_M_IX86) || defined(__i386__)
    return "x86";
#elif defined(__arm__)
    return "arm";
#elif defined(__riscv) && __riscv_xlen == 64
    return "riscv64";
#elif defined(__powerpc64__) && defined(__LITTLE_ENDIAN__)
    return "ppc64le";
#elif defined(__s390x__)
    return "s390x";
#elif defined(__loongarch64)
    return "loongarch64";
#else
    return "x86_64";
#endif
}

Platform platformOfTriple(std::string_view triple) {
    Platform p;
    const auto has = [&](std::string_view s) { return triple.find(s) != std::string_view::npos; };
    p.arch = normalArch(triple.substr(0, triple.find('-')));
    p.simulator = triple.ends_with("-simulator");
    p.os = "none";
    if (has("windows") || has("mingw")) p.os = "windows", p.format = ObjectFormat::Coff;
    else if (has("cygwin")) p.os = "cygwin", p.format = ObjectFormat::Coff;
    else if (has("apple")) {
        p.format = ObjectFormat::MachO;
        p.os = has("-ios") ? "ios" : has("-tvos") ? "tvos" : has("-watchos") ? "watchos" : has("-xros") || has("-visionos") ? "visionos" : "macos";
    } else if (has("emscripten")) p.os = "emscripten", p.format = ObjectFormat::Wasm;
    else if (has("wasi")) p.os = "wasi", p.format = ObjectFormat::Wasm;
    else if (p.arch.starts_with("wasm")) p.format = ObjectFormat::Wasm;
    else if (has("android")) p.os = "android";
    else
        for (const std::string_view os : {"linux", "freebsd", "openbsd", "netbsd", "dragonfly", "solaris", "haiku", "qnx"})
            if (has(os)) p.os = os;
    return p;
}

Platform platformNamed(std::string_view name, std::string_view target) {
    Platform p;
    const auto n = parseName(name);
    if (!target.empty()) p = platformOfTriple(target);
    else if (name.empty()) p.os = hostOs(), p.arch = hostArch();
    else if (n) p.os = n->os->name, p.arch = n->arch;
    else p = platformOfTriple(name);
    return p;
}

diag::Result<std::string> platformName(std::string_view name, const std::vector<std::string>& custom) {
    if (std::ranges::find(custom, name) != custom.end()) return std::string(name);
    if (name.empty() || name == "native" || name == "host") return std::string();
    if (const auto n = parseName(name)) {
        std::string full(n->os->name);
        if (n->simulator) full += "-simulator";
        if (n->os->archs != "wasm32") full += "-" + nameArch(n->arch);
        if (std::ranges::find(custom, full) == custom.end() && n->os->name == hostOs() && n->arch == hostArch() && !n->simulator) return std::string();
        return full;
    }
    // A triple: "aarch64-linux-gnu", "arm-none-eabi".
    const auto dash = name.find('-');
    const bool plain = std::ranges::all_of(name, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.'; });
    if (plain && dash != std::string_view::npos && isArch(name.substr(0, dash)) && !isArch(name.substr(dash + 1))) return std::string(name);
    diag::Error e = diag::makeError("E3010", std::format("unknown platform '{}'", name));
    std::vector<std::string> known(custom);
    std::string list;
    for (const auto& os : kSystems) {
        known.emplace_back(os.name);
        list += (list.empty() ? "" : ", ") + std::string(os.name);
    }
    for (const auto& c : custom) list += ", " + c;
    if (auto d = diag::didYouMean(std::string(name.substr(0, dash)), known)) e.help.push_back(std::format("did you mean '{}'?", *d));
    e.help.push_back(std::format("known systems: {}; add an architecture, as in android-arm64 or linux-riscv64, or name a target triple", list));
    return std::unexpected(std::move(e));
}

namespace detail {

diag::Result<PlatformTools> findPlatformTools(const std::string& name, const PlatformSettings& s, const std::vector<std::string>& prefer) {
    const auto n = parseName(name);
    diag::Result<PlatformTools> t = [&]() -> diag::Result<PlatformTools> {
        if (!s.cxx.empty() || !s.cc.empty()) {
            PlatformTools own;
            const auto resolve = [&](const std::string& given, std::string& out) -> std::optional<diag::Error> {
                if (auto p = onPath(given)) return out = *p, std::nullopt;
                return diag::makeError("E3011", std::format("the compiler '{}' of [platform.{}] was not found", given, name));
            };
            const std::string& cxx = s.cxx.empty() ? s.cc : s.cxx;
            if (auto e = resolve(cxx, own.cxx)) return std::unexpected(std::move(*e));
            if (auto e = resolve(s.cc.empty() ? cCompilerFor(own.cxx) : s.cc, own.cc)) return std::unexpected(std::move(*e));
            own.triple = s.target;
            const std::string file = platform::toUtf8(platform::fromUtf8(own.cxx).filename());
            // A plain clang builds for this machine unless told otherwise.
            if (!s.target.empty() && file.find("clang") != std::string::npos && !file.starts_with(s.target)) own.flags.push_back("--target=" + s.target);
            if (!s.sysroot.empty() && s.target.find("apple") != std::string::npos) {
                own.flags.emplace_back("-isysroot");
                own.flags.push_back(s.sysroot);
            } else if (!s.sysroot.empty()) {
                own.flags.push_back("--sysroot=" + s.sysroot);
            }
            own.sdk = s.sysroot;
            return own;
        }
        if (n && !n->os->sdk.empty()) return appleTools(*n, s);
        if (n && n->os->name == "android") return androidTools(*n, s);
        if (n && n->os->name == "emscripten") return emscriptenTools();
        if (n && n->os->name == "wasi") return wasiTools();
        const std::string triple = !s.target.empty() ? s.target : n ? gnuTriple(*n) : name;
        if (n && n->os->name.ends_with("bsd") && s.sysroot.empty())
            return missing(std::format("building for {} needs a copy of its /usr/include, /usr/lib and /lib", n->os->name),
                           std::format("unpack them from its base system, and set sysroot in [platform.{}]", name));
        if (!n && s.target.empty() && !isArch(name.substr(0, name.find('-'))))
            return missing(std::format("[platform.{}] does not say which compiler to use", name), "set target to a triple such as \"arm-none-eabi\", or cxx to a compiler");
        return tripleTools(triple, s, prefer);
    }();
    if (!t) return t;
    t->flags.insert(t->flags.end(), s.flags.begin(), s.flags.end());
    t->linkFlags.insert(t->linkFlags.end(), s.linkOptions.begin(), s.linkOptions.end());
    return t;
}

diag::Result<PlatformTools> findNativeAppleTools() {
    PlatformSettings s;
    s.minVersion = platform::getEnv("MACOSX_DEPLOYMENT_TARGET").value_or("");
    const bool pinned = !s.minVersion.empty();
    auto t = appleTools(*parseName("macos"), s);
    // Without a pinned version, for this very system, like Clang and CMake.
    if (t && !pinned) {
        t->flags.erase(t->flags.begin());
        t->triple.clear();
        t->minVersion.clear();
    }
    return t;
}

void setRunner(Platform& p, const PlatformTools& t, const PlatformSettings& s) {
    p.runner = s.runner;
    const bool sameArch = p.arch == hostArch() || (p.arch == "x86" && hostArch() == "x86_64" && p.os != "macos") ||
                          (p.arch == "x86_64" && hostArch() == "aarch64" && p.os == "macos");  // Rosetta
    if (p.runner.empty() && !(p.os == hostOs() && sameArch && !p.simulator)) {
        p.runner = findRunner(p, t);
        p.runnable = !p.runner.empty();
    }
}

std::string cCompilerFor(const std::string& cxx) {
    const auto slash = cxx.find_last_of("/\\");
    const std::size_t from = slash == std::string::npos ? 0 : slash + 1;
    // Longest first: "clang++" holds "g++".
    for (const auto& [plus, plain] : {std::pair{"clang++", "clang"}, std::pair{"g++", "gcc"}, std::pair{"icpx", "icx"}, std::pair{"em++", "emcc"},
                                      std::pair{"nvc++", "nvc"}, std::pair{"c++", "cc"}})
        if (const auto at = cxx.rfind(plus); at != std::string::npos && at >= from)
            return cxx.substr(0, at) + plain + cxx.substr(at + std::string_view(plus).size());
    return cxx;
}

std::string platformRequest(const std::string& name, const PlatformSettings& s, const std::vector<std::string>& prefer) {
    std::string r = name;
    const auto add = [&](std::string_view v) { r += '\n', r += v; };
    for (const auto* v : {&s.target, &s.cc, &s.cxx, &s.sysroot, &s.minVersion}) add(*v);
    for (const auto* list : {&s.flags, &s.linkOptions, &s.runner, &prefer}) {
        add("-");
        for (const auto& v : *list) add(v);
    }
    // What the search looks at.
    for (const char* v : {"PATH", "ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "ANDROID_NDK", "ANDROID_HOME", "ANDROID_SDK_ROOT", "EMSDK", "EMSDK_NODE",
                          "EMSCRIPTEN_ROOT", "WASI_SDK_PATH", "DEVELOPER_DIR", "TOOLCHAINS", "SDKROOT", "HOME", "LOCALAPPDATA"})
        add(platform::getEnv(v).value_or(""));
    return r;
}

}  // namespace detail

}  // namespace cmakeplus::toolchain
