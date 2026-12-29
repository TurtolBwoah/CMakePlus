#include <windhover/toolchain/toolchain.hpp>

#include <windhover/diag/log.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include "detail/cache.hpp"
#include "detail/platform.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <format>
#include <future>
#include <map>
#include <set>

namespace windhover::toolchain {

namespace detail {

namespace {
constexpr std::string_view kMagic = "windhover-toolchain-cache 1";

std::string escape(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out += c;
    }
    return out;
}

std::string unescape(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            ++i;
            switch (s[i]) {
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                default: out += s[i]; break;
            }
        } else {
            out += s[i];
        }
    }
    return out;
}

std::vector<std::string_view> splitTabs(std::string_view line) {
    std::vector<std::string_view> parts;
    while (true) {
        auto t = line.find('\t');
        parts.push_back(line.substr(0, t));
        if (t == std::string_view::npos) break;
        line.remove_prefix(t + 1);
    }
    return parts;
}
}  // namespace

std::optional<CacheRecord> loadCache(const std::filesystem::path& file) {
    auto text = platform::readFile(file);
    if (!text) return std::nullopt;
    std::string_view rest = *text;
    auto nextLine = [&]() -> std::optional<std::string_view> {
        if (rest.empty()) return std::nullopt;
        auto nl = rest.find('\n');
        std::string_view line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
        return line;
    };
    auto first = nextLine();
    if (!first || *first != kMagic) return std::nullopt;
    CacheRecord rec;
    while (auto line = nextLine()) {
        auto parts = splitTabs(*line);
        if (parts.empty() || parts[0].empty()) continue;
        if (parts[0] == "stamp" && parts.size() == 4) {
            FileStamp s;
            s.path = unescape(parts[1]);
            std::from_chars(parts[2].data(), parts[2].data() + parts[2].size(), s.size);
            std::from_chars(parts[3].data(), parts[3].data() + parts[3].size(), s.mtimeNs);
            rec.stamps.push_back(std::move(s));
        } else if (parts[0] == "field" && parts.size() == 3) {
            rec.fields[unescape(parts[1])] = unescape(parts[2]);
        } else if (parts[0] == "env" && parts.size() == 3) {
            rec.env.emplace_back(unescape(parts[1]), unescape(parts[2]));
        } else if (parts[0] == "end") {
            return rec;  // complete record
        }
    }
    return std::nullopt;  // truncated
}

diag::Result<void> storeCache(const std::filesystem::path& file, const CacheRecord& rec) {
    std::string out(kMagic);
    out += '\n';
    for (const auto& s : rec.stamps)
        out += std::format("stamp\t{}\t{}\t{}\n", escape(s.path), s.size, s.mtimeNs);
    for (const auto& [k, v] : rec.fields) out += std::format("field\t{}\t{}\n", escape(k), escape(v));
    for (const auto& [k, v] : rec.env) out += std::format("env\t{}\t{}\n", escape(k), escape(v));
    out += "end\n";
    return platform::atomicWrite(file, out);
}

std::optional<std::filesystem::path> sharedCacheFile(const std::filesystem::path& cacheFile, const std::vector<std::string>& key) {
    const auto dir = platform::userCacheDir();
    if (!dir) return std::nullopt;
    fp::Hasher h;
    for (const auto& k : key) h.field("key", k);
    return *dir / "toolchains" / std::format("{}-{}.txt", cacheFile.stem().string(), h.finish().hexPrefix(16));
}

diag::Result<void> copyRecord(CacheRecord rec, const std::filesystem::path& from, const std::filesystem::path& to) {
    if (const auto plugin = rec.field("pch-plugin"); !plugin.empty()) {
        const auto source = platform::toUtf8(from.parent_path() / plugin);
        const auto target = to.parent_path() / plugin;
        auto bytes = platform::readFile(from.parent_path() / plugin);
        if (!bytes) return std::unexpected(bytes.error());
        if (auto w = platform::atomicWrite(target, *bytes); !w) return w;
        for (auto& s : rec.stamps)
            if (s.path == source) s = stamp(target).value_or(s);
    }
    return storeCache(to, rec);
}

void copyShared(const std::optional<std::filesystem::path>& shared, const std::filesystem::path& cacheFile) {
    const auto rec = shared ? loadCache(*shared) : std::nullopt;
    if (!rec || !stampsValid(*rec)) return;
    diag::debug("using the shared toolchain cache {}", platform::toUtf8(*shared));
    if (auto w = copyRecord(*rec, *shared, cacheFile); !w) diag::debug("toolchain cache not written: {}", w.error().message);
}

std::optional<FileStamp> stamp(const std::filesystem::path& p) {
    const auto st = platform::statFile(p);
    if (!st.exists) return std::nullopt;
    return FileStamp{platform::toUtf8(p), st.size, st.mtimeNs};
}

bool stampsValid(const CacheRecord& rec) {
    if (rec.stamps.empty()) return false;
    return std::ranges::all_of(rec.stamps, [](const FileStamp& s) {
        auto now = stamp(platform::fromUtf8(s.path));
        return now && now->size == s.size && now->mtimeNs == s.mtimeNs;
    });
}

diag::Result<fp::Hash256> fingerprintFiles(const std::vector<std::string>& files,
                                           const std::vector<std::pair<std::string, std::string>>& extra) {
    // Compilers are 100 MB and more; the first read also waits for the disk and
    // a virus scanner.
    std::vector<diag::Result<fp::Hash256>> hashes(files.size());
    platform::forEachRange(files.size(), [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i) hashes[i] = fp::hashFile(platform::fromUtf8(files[i]));
    }, 1);
    fp::Hasher h;
    h.field("kind", "toolchain-fingerprint-v1");
    for (std::size_t i = 0; i < files.size(); ++i) {
        if (!hashes[i]) return std::unexpected(hashes[i].error());
        h.field("file", std::filesystem::path(platform::fromUtf8(files[i])).filename().string());
        h.field("content", *hashes[i]);
    }
    for (const auto& [k, v] : extra) h.field(k, v);
    return h.finish();
}

std::vector<std::pair<std::string, std::string>> parseSetOutput(std::string_view text) {
    std::vector<std::pair<std::string, std::string>> env;
    while (!text.empty()) {
        auto nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        auto eq = line.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        env.emplace_back(std::string(line.substr(0, eq)), std::string(line.substr(eq + 1)));
    }
    std::ranges::sort(env);
    return env;
}

std::optional<std::string> parseShowIncludesPrefix(std::string_view output, std::string_view headerName) {
    while (!output.empty()) {
        auto nl = output.find('\n');
        std::string_view line = output.substr(0, nl);
        output = nl == std::string_view::npos ? std::string_view() : output.substr(nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (!line.ends_with(headerName)) continue;
        // The path starts at a drive letter ("C:\") or a UNC prefix ("\\").
        for (std::size_t i = 0; i + 2 < line.size(); ++i) {
            const bool drive = std::isalpha(static_cast<unsigned char>(line[i])) && line[i + 1] == ':' &&
                               (line[i + 2] == '\\' || line[i + 2] == '/');
            const bool unc = line[i] == '\\' && line[i + 1] == '\\';
            if (drive || unc) {
                std::string prefix(line.substr(0, i));
                while (!prefix.empty() && prefix.back() == ' ') prefix.pop_back();
                if (prefix.empty()) return std::nullopt;
                return prefix;
            }
        }
    }
    return std::nullopt;
}

std::optional<std::string> parseClVersion(std::string_view output) {
    // "Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35207 for x64" (localized
    // banners keep the digits). Find the first token of the form N.N.N.
    for (std::size_t i = 0; i < output.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(output[i]))) continue;
        if (i > 0 && (std::isalnum(static_cast<unsigned char>(output[i - 1])) || output[i - 1] == '.'))
            continue;
        std::size_t j = i;
        int dots = 0;
        while (j < output.size() && (std::isdigit(static_cast<unsigned char>(output[j])) || output[j] == '.')) {
            if (output[j] == '.') ++dots;
            ++j;
        }
        std::string_view tok = output.substr(i, j - i);
        while (!tok.empty() && tok.back() == '.') {
            tok.remove_suffix(1);
            --dots;
        }
        if (dots >= 2) return std::string(tok);
        i = j;
    }
    return std::nullopt;
}

std::string utf16leToUtf8(std::string_view bytes) {
    std::size_t start = 0;
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF &&
        static_cast<unsigned char>(bytes[1]) == 0xFE)
        start = 2;
    std::string out;
    auto put = [&](char32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    };
    for (std::size_t i = start; i + 1 < bytes.size(); i += 2) {
        char32_t u = static_cast<unsigned char>(bytes[i]) | (static_cast<unsigned char>(bytes[i + 1]) << 8);
        if (u >= 0xD800 && u < 0xDC00 && i + 3 < bytes.size()) {
            const char32_t lo =
                static_cast<unsigned char>(bytes[i + 2]) | (static_cast<unsigned char>(bytes[i + 3]) << 8);
            if (lo >= 0xDC00 && lo < 0xE000) {
                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        put(u);
    }
    return out;
}

// ---------------------------------------------------------------- GCC / Clang

namespace {

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

diag::Result<std::string> runCapture(const std::string& exe, std::vector<std::string> args) {
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(exe);
    spec.args = std::move(args);
    spec.captureOutput = true;
    auto r = platform::runProcess(spec);
    if (!r) return std::unexpected(r.error());
    if (r->exitCode != 0)
        return diag::fail("", std::format("'{}' exited with code {}: {}", exe, r->exitCode, trim(r->output)));
    return trim(r->output);
}

std::optional<std::string> resolveTool(const char* envVar, std::string_view fallback) {
    std::string name(fallback);
    if (envVar) {
        if (auto v = platform::getEnv(envVar); v && !v->empty()) name = *v;
    }
    auto p = platform::findOnPath(name);
    if (!p) return std::nullopt;
    // Not canonicalized: clang decides its driver mode (C vs C++) from the
    // name it is invoked by, and clang++ is usually a symlink to clang-NN.
    return platform::toUtf8(std::filesystem::absolute(*p));
}

// The -fuse-ld value to link with (Doc 19 P1): Windhover Clang's own lld, which is
// faster than mold up to 100 MB (bench/measurements.md), else the first of mold, lld, gold
// that links and runs a probe program, or `want` itself; "" keeps the
// compiler default (GNU ld). Probing costs a few compiles once per toolchain
// cache refresh.
// Only for ELF. `run`: whether the probe can run here (not when cross-compiling).
std::string pickLinker(const std::string& cxx, const std::string& want, const std::filesystem::path& dir,
                       const std::vector<std::string>& flags, bool run, bool ownLld = false) {
    if (want == "bfd") return {};
    const bool pinned = !want.empty() && want != "auto";
    std::vector<std::string> candidates{"mold", "lld", "gold"};
    if (ownLld) std::swap(candidates[0], candidates[1]);
    const auto ld = probeLinker(cxx, pinned ? std::vector{want} : candidates, flags, dir, run);
    if (!ld && pinned)
        diag::warn("[toolchain].linker = \"{}\" does not work with {}; using the compiler's default linker", want, cxx);
    return ld.value_or("");
}

// The first linker that reads this compiler's LTO objects; nullopt if none does.
std::optional<std::string> pickLtoLinker(const std::string& cxx, bool clang, const std::string& version,
                                         const std::string& linker, const std::filesystem::path& dir,
                                         std::vector<std::string> flags, bool run) {
    std::vector<std::string> candidates{linker, ""};
    // lld first, the only one with a ThinLTO cache Windhover knows. An older lld may
    // read the probe's objects and still fail on real code, so its version counts.
    if (clang) {
        candidates.insert(candidates.begin(), "lld");
        auto args = flags;
        args.insert(args.end(), {"-fuse-ld=lld", "-Wl,--version"});
        const auto out = runCapture(cxx, args);
        const auto at = out ? out->find("LLD ") : std::string::npos;
        if (at == std::string::npos || std::atoi(out->c_str() + at + 4) < std::atoi(version.c_str()))
            std::erase(candidates, "lld");
    }
    flags.insert(flags.end(), {clang ? "-flto=thin" : "-flto=auto", "-O2"});
    return probeLinker(cxx, candidates, flags, dir, run);
}

// The compiler's own archiver (gcc-ar for GCC, llvm-ar for Clang, version suffix
// and target prefix kept), else the triple's or the plain ar.
std::optional<std::string> findArchiver(const std::string& cxx, bool clang, const std::string& prefix = {}) {
    const auto file = platform::fromUtf8(cxx);
    const std::string base = platform::toUtf8(file.filename());
    const std::string_view driver = clang ? "clang++" : "g++";
#ifdef __APPLE__
    // The system's ar takes no response files and lets no two runs give the same bytes.
    const bool ours = prefix.empty() || prefix.find("apple") != std::string::npos;
    if (ours && (!clang || !platform::statFile(file.parent_path() / "llvm-ar").exists)) return "/usr/bin/libtool";
#endif
    if (const auto at = base.find(driver); at != std::string::npos) {
        const std::string name = base.substr(0, at) + (clang ? "llvm-ar" : "gcc-ar") + base.substr(at + driver.size());
        if (const auto sibling = file.parent_path() / platform::fromUtf8(name); platform::statFile(sibling).exists) return platform::toUtf8(sibling);
        if (auto found = resolveTool(nullptr, name)) return found;
    }
    if (clang) {
        // Intel's compilers keep their LLVM tools in a folder of their own.
        if (const auto own = file.parent_path() / "compiler" / "llvm-ar"; platform::statFile(own).exists) return platform::toUtf8(own);
        if (auto found = resolveTool(nullptr, "llvm-ar")) return found;
    }
    if (!prefix.empty())
        if (auto found = resolveTool(nullptr, prefix + "-ar")) return found;
    return resolveTool(nullptr, "ar");
}

std::string joinLines(const std::vector<std::string>& v) {
    std::string out;
    for (const auto& x : v) out += x + "\n";
    return out;
}

std::vector<std::string> splitLines(std::string_view text) {
    std::vector<std::string> lines;
    while (!text.empty()) {
        const auto nl = text.find('\n');
        lines.emplace_back(text.substr(0, nl));
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
    }
    return lines;
}

// What the compiler defines, by name.
diag::Result<std::map<std::string, std::string>> predefinedMacros(const std::string& cxx, std::vector<std::string> flags,
                                                                  const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (auto w = platform::atomicWrite(dir / "macros.cpp", ""); !w) return std::unexpected(w.error());
    flags.insert(flags.end(), {"-dM", "-E", platform::toUtf8(dir / "macros.cpp")});
    auto text = runCapture(cxx, flags);
    if (!text) return std::unexpected(text.error());
    std::map<std::string, std::string> out;
    for (const auto& line : splitLines(*text)) {
        if (!line.starts_with("#define ")) continue;
        const auto space = line.find(' ', 8);
        out[line.substr(8, space - 8)] = space == std::string::npos ? "" : line.substr(space + 1);
    }
    return out;
}

// The folders where the compiler looks for <header>, one per line; empty: not known.
std::string probeIncludeDirs(const std::string& cxx) {
    const auto text = runCapture(cxx, {"-E", "-v", "-x", "c++", "/dev/null"});
    std::string dirs;
    if (!text) return dirs;
    // Of all that -v prints, in whatever language, only these lines are nothing but a folder.
    for (const auto& line : splitLines(*text))
        if (line.starts_with(" /") && platform::statFile(line.substr(1)).isDirectory) dirs += (dirs.empty() ? "" : "\n") + line.substr(1);
    return dirs;
}
}  // namespace

std::optional<std::string> probeLinker(const std::string& cxx, const std::vector<std::string>& candidates,
                                       const std::vector<std::string>& flags, const std::filesystem::path& dir, bool runs) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto src = dir / "probe.cpp";
    if (!platform::atomicWrite(src, "int main() { return 0; }\n")) return std::nullopt;
    for (const auto& ld : candidates) {
        const auto exe = dir / ("probe-" + ld);
        platform::ProcessSpec spec;
        spec.exe = platform::fromUtf8(cxx);
        spec.args = flags;
        if (!ld.empty()) spec.args.push_back("-fuse-ld=" + ld);
        spec.args.insert(spec.args.end(), {platform::toUtf8(src), "-o", platform::toUtf8(exe)});
        spec.captureOutput = true;
        auto r = platform::runProcess(spec);
        bool works = r && r->exitCode == 0;
        if (works && runs) {
            platform::ProcessSpec run;
            run.exe = exe;
            run.captureOutput = true;
            auto rr = platform::runProcess(run);
            works = rr && rr->exitCode == 0;
        }
        std::filesystem::remove(exe, ec);
        if (works) return ld;
        diag::debug("linker {} not usable with {}", ld.empty() ? "(default)" : ld, cxx);
    }
    return std::nullopt;
}

diag::Result<std::unique_ptr<Toolchain>> discoverGcc(Family family, const DiscoveryRequest& req,
                                                     const std::filesystem::path* binDir, bool intel) {
    const bool clang = family == Family::Clang;
    const std::filesystem::path cacheFile =
        req.stateDir / "toolchains" / (binDir ? "windhover-clang.txt" : intel ? "intel.txt" : clang ? "clang.txt" : "gcc.txt");

    // Relative to the project folder, where compiles run: the same command in every checkout.
    const auto pluginArg = [&](const std::string& name) {
        return name.empty() ? name : platform::toUtf8(req.stateDir.filename() / "toolchains" / name);
    };

    // binDir (Windhover Clang): only the compilers in that folder; CC/CXX do not apply.
    auto inBin = [&](const char* name) -> std::optional<std::string> {
        const auto p = *binDir / name;
        if (!platform::statFile(p).exists) return std::nullopt;
        return platform::toUtf8(p);
    };
    auto cxx = binDir ? inBin("clang++") : resolveTool(nullptr, intel ? "icpx" : clang ? "clang++" : "g++");
    auto cc = binDir ? inBin("clang") : resolveTool(nullptr, intel ? "icx" : clang ? "clang" : "gcc");
    if (binDir && (!cxx || !cc))
        return diag::fail("E3001", std::format("Windhover Clang is not installed in {} (run `wind toolchain install`)",
                                               platform::toUtf8(binDir->parent_path())));
    // CC and CXX count when they name a compiler of this kind.
    const auto named = [&](const std::string& compiler) {
        const bool isIntel = platform::toUtf8(platform::fromUtf8(compiler).stem()).starts_with("ic");  // icx, icpx
        return isIntel ? intel : !intel && (compiler.find("clang") != std::string::npos) == clang;
    };
    if (auto env = platform::getEnv("CXX"); !binDir && env && !env->empty() && named(*env)) cxx = resolveTool("CXX", "");
    if (auto env = platform::getEnv("CC"); !binDir && env && !env->empty() && named(*env)) cc = resolveTool("CC", "");
    if (!cxx || !cc)
        return diag::fail("E3001", std::format("{} was not found on PATH{}", intel ? "icx/icpx" : clang ? "clang/clang++" : "gcc/g++",
                                               intel ? " (run oneAPI's setvars.sh first)" : ""));
    // The archiver: $AR if set, else the compiler's own (gcc-ar for GCC,
    // llvm-ar for Clang, version suffix and target prefix kept), else ar.
    // Plain binutils ar loads every plugin in bfd-plugins on each run (with
    // LLVMgold installed, ~14 ms per archive); gcc-ar names GCC's LTO plugin
    // instead, which also makes GCC LTO archives work.
    std::optional<std::string> ar;
    if (binDir) ar = inBin("llvm-ar");
    if (auto envAr = platform::getEnv("AR"); !ar && envAr && !envAr->empty()) ar = resolveTool("AR", "");
    if (!ar) ar = findArchiver(*cxx, clang);
    if (!ar) return diag::fail("E3001", "'ar' was not found on PATH");
    std::string wantLinker = req.linker;
    if (auto env = platform::getEnv("WINDHOVER_LINKER"); env && !env->empty()) wantLinker = *env;

    // A folder of its own: another windhover may be probing in this project too.
    const auto probeDir = req.stateDir / "toolchains" /
                          std::format("probe-{}", std::chrono::steady_clock::now().time_since_epoch().count());

    // The probes choose among the linkers on PATH: a new one is noticed.
    const auto sharedFile = [&] {
        std::vector<std::string> key{*cxx, *cc, *ar, wantLinker};
        key.push_back("own lld first");
        for (const char* ld : {"ld.mold", "ld.lld", "ld.gold"}) key.push_back(resolveTool(nullptr, ld).value_or(""));
        return sharedCacheFile(cacheFile, key);
    };
    if (!req.refresh && !platform::statFile(cacheFile).exists) {
        copyShared(sharedFile(), cacheFile);
        // GCC cannot load a plugin from a noexec folder: then this project needs a record of its own.
        if (const auto rec = loadCache(cacheFile); rec && !rec->field("pch-plugin").empty() &&
            !runCapture(*cxx, {"-fplugin=" + platform::toUtf8(cacheFile.parent_path() / rec->field("pch-plugin")),
                               "-fsyntax-only", "-x", "c++", "/dev/null"})) {
            std::error_code ec;
            std::filesystem::remove(cacheFile, ec);
        }
    }

    if (!req.refresh) {
        if (auto rec = loadCache(cacheFile); rec && stampsValid(*rec) && rec->field("cxx") == *cxx &&
                                             rec->field("cc") == *cc && rec->field("ar") == *ar &&
                                             rec->field("linker-request") == wantLinker && rec->fields.contains("lto-linker") && rec->fields.contains("pch-plugin") &&
                                             rec->fields.contains("include-dirs") && rec->fields.contains("own-lld") && rec->fields.contains("codegen-plugin") && rec->fields.contains("edit-plugin")) {
            GccInstall gi;
            gi.family = family;
            gi.cc = *cc;
            gi.cxx = *cxx;
            gi.ar = *ar;
            gi.version = rec->field("version");
            gi.targetTriple = rec->field("target");
            gi.linker = rec->field("linker");
            if (const auto lto = rec->field("lto-linker"); lto != "none") gi.ltoLinker = lto;
            gi.pchPlugin = pluginArg(rec->field("pch-plugin"));
            gi.codegenPlugin = rec->field("codegen-plugin");
            gi.editPlugin = rec->field("edit-plugin");
            gi.includeDirs = splitLines(rec->field("include-dirs"));
            if (auto h = fp::Hash256::fromHex(rec->field("fingerprint"))) {
                gi.fingerprint = *h;
                return makeGcc(std::move(gi));
            }
        }
    }

    auto version = runCapture(*cxx, {clang ? "-dumpversion" : "-dumpfullversion"});
    if (!version) return std::unexpected(version.error());
    auto target = runCapture(*cxx, {"-dumpmachine"});
    if (!target) return std::unexpected(target.error());
    const std::string includeDirs = probeIncludeDirs(*cxx);
    // Not part of the fingerprint: compiles do not depend on the linker, and
    // links name it in their arguments (-fuse-ld). Its binary is stamped, so
    // removing or updating it re-probes.
    std::error_code ec;
    const auto ownPlugin = [&](const char* name, const char* option) {
        const auto file = std::filesystem::canonical(platform::fromUtf8(*cxx), ec).parent_path().parent_path() / "lib/kestrel" / name;
        const bool works = clang && platform::statFile(file).exists && runCapture(*cxx, {option + platform::toUtf8(file), "-fsyntax-only", "-x", "c++", "/dev/null"});
        return works ? platform::toUtf8(file) : std::string();
    };
    const std::string codegenPlugin = ownPlugin("tpde-plugin.so", "-fpass-plugin="), editPlugin = ownPlugin("edit-plugin.so", "-fplugin=");
    std::vector<std::string> files{*cxx, *cc, *ar};
    if (!codegenPlugin.empty()) files.push_back(codegenPlugin);
    auto fph = fingerprintFiles(files, {{"version", *version}, {"target", *target}});
    if (!fph) return std::unexpected(fph.error());
    auto plugin = std::async(std::launch::async, [&] {
        return clang ? std::string() : buildPchPlugin(*cxx, *fph, cacheFile.parent_path(), probeDir / "plugin");
    });
    const bool elf = platformOfTriple(*target).format == ObjectFormat::Elf;
    const bool ownLld = binDir && inBin("ld.lld");
    const std::string linker = elf ? pickLinker(*cxx, wantLinker, probeDir, {}, true, ownLld) : std::string();
    const auto ltoLinker = pickLtoLinker(*cxx, clang, *version, linker, probeDir, {}, true);
    const std::string pchPlugin = plugin.get();
    std::filesystem::remove_all(probeDir, ec);

    CacheRecord rec;
    for (const auto& ld : std::set<std::string>{linker, ltoLinker.value_or("")})
        // Clang looks next to itself first (Windhover Clang ships ld.lld there).
        if (auto p = binDir && !ld.empty() ? inBin(("ld." + ld).c_str()) : std::nullopt;
            !ld.empty() && (p || (p = resolveTool(nullptr, "ld." + ld))))
            files.push_back(*p);
    if (!editPlugin.empty()) files.push_back(editPlugin);  // whole compiles do not use it: not in the fingerprint
    if (!pchPlugin.empty()) files.push_back(platform::toUtf8(cacheFile.parent_path() / pchPlugin));
    for (const auto& f : files)
        if (auto s = stamp(platform::fromUtf8(f))) rec.stamps.push_back(*s);
    rec.fields = {{"cxx", *cxx}, {"cc", *cc}, {"ar", *ar}, {"version", *version},
                  {"target", *target}, {"fingerprint", fph->hex()},
                  {"linker", linker}, {"linker-request", wantLinker}, {"own-lld", ownLld ? "1" : ""},
                  {"lto-linker", ltoLinker.value_or("none")}, {"pch-plugin", pchPlugin},
                  {"include-dirs", includeDirs}, {"codegen-plugin", codegenPlugin}, {"edit-plugin", editPlugin}};
    if (auto w = storeCache(cacheFile, rec); !w) diag::debug("toolchain cache not written: {}", w.error().message);
    // Without the plugin, GCC's record may only fit this project's folder.
    if (const auto file = clang || !pchPlugin.empty() ? sharedFile() : std::nullopt)
        if (auto w = copyRecord(rec, cacheFile, *file); !w) diag::debug("shared toolchain cache not written: {}", w.error().message);

    GccInstall gi;
    gi.family = family;
    gi.cc = *cc;
    gi.cxx = *cxx;
    gi.ar = *ar;
    gi.version = *version;
    gi.targetTriple = *target;
    gi.linker = linker;
    gi.ltoLinker = ltoLinker;
    gi.pchPlugin = pluginArg(pchPlugin);
    gi.codegenPlugin = codegenPlugin;
    gi.editPlugin = editPlugin;
    gi.includeDirs = splitLines(includeDirs);
    gi.fingerprint = *fph;
    return makeGcc(std::move(gi));
}

diag::Result<std::unique_ptr<Toolchain>> discoverPlatform(const DiscoveryRequest& req) {
    const std::string& name = req.platform;  // empty: this Mac
    const std::filesystem::path cacheFile = req.stateDir / "toolchains" / std::format("platform-{}.txt", name.empty() ? "native" : name);
    const std::string wantLinker = platform::getEnv("WINDHOVER_LINKER").value_or(req.linker);
    const std::string request = platformRequest(name, req.settings, req.prefer) + "\n" + wantLinker +
                                "\n" + (name.empty() ? platform::getEnv("MACOSX_DEPLOYMENT_TARGET").value_or("") : "");
    const auto shared = sharedCacheFile(cacheFile, {request});

    const auto install = [&](const CacheRecord& rec) -> std::unique_ptr<Toolchain> {
        const auto hash = fp::Hash256::fromHex(rec.field("fingerprint"));
        if (rec.field("request") != request || !hash) return nullptr;
        GccInstall gi;
        gi.family = rec.field("family") == "clang" ? Family::Clang : Family::Gcc;
        gi.cc = rec.field("cc"), gi.cxx = rec.field("cxx"), gi.ar = rec.field("ar");
        gi.version = rec.field("version");
        gi.targetTriple = rec.field("target");
        gi.linker = rec.field("linker");
        if (const auto lto = rec.field("lto-linker"); lto != "none") gi.ltoLinker = lto;
        gi.clangMajor = majorVersion(rec.field("clang-major"));
        gi.flags = splitLines(rec.field("flags"));
        gi.linkFlags = splitLines(rec.field("link-flags"));
        gi.sdk = rec.field("sdk"), gi.sdkVersion = rec.field("sdk-version"), gi.minVersion = rec.field("min-version");
        gi.runtimeDllDirs = splitLines(rec.field("runtime-dirs"));
        gi.platform = platformOfTriple(gi.targetTriple);
        gi.platform.name = name;
        gi.platform.runner = splitLines(rec.field("runner"));
        gi.platform.runnable = rec.field("runnable") == "1";
        gi.fingerprint = *hash;
        return makeGcc(std::move(gi));
    };
    if (!req.refresh) {
        if (!platform::statFile(cacheFile).exists) copyShared(shared, cacheFile);
        if (auto rec = loadCache(cacheFile); rec && stampsValid(*rec))
            if (auto tc = install(*rec)) return tc;
    }

    auto tools = name.empty() ? findNativeAppleTools() : findPlatformTools(name, req.settings, req.prefer);
    if (!tools) return std::unexpected(tools.error());
    auto flags = tools->flags;
    const auto probeDir = req.stateDir / "toolchains" /
                          std::format("probe-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    struct Cleanup {
        const std::filesystem::path& dir;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{probeDir};
    auto macros = predefinedMacros(tools->cxx, flags, probeDir);
    if (!macros) return std::unexpected(macros.error().withNote(std::format("while looking at the compiler for {}", name)));
    const bool clang = macros->contains("__clang__");
    // A Clang from PATH compiles for every system, but knows only this one's libraries.
    if (tools->sdk.empty() && std::ranges::any_of(flags, [](const auto& f) { return f.starts_with("--target="); }) &&
        platformOfTriple(tools->triple).os != "none") {
        auto args = flags;
        args.insert(args.end(), {"-fsyntax-only", platform::toUtf8(probeDir / "libraries.cpp")});
        if (platform::atomicWrite(probeDir / "libraries.cpp", "#include <string>\n") && !runCapture(tools->cxx, args)) {
            auto e = diag::makeError("E3011", std::format("Clang found no C++ library for {}", tools->triple));
            e.withHelp(std::format("install a GCC for {}, or set sysroot in [platform.{}] to a folder with the system's headers and libraries", tools->triple, name));
            return std::unexpected(std::move(e));
        }
    }
    const auto ask = [&](const char* what) {
        auto args = flags;
        args.emplace_back(what);
        auto r = runCapture(tools->cxx, args);
        // Emscripten talks before it answers.
        if (r) r->erase(0, r->find_last_of('\n') + 1);
        return r;
    };
    auto version = ask(clang ? "-dumpversion" : "-dumpfullversion");
    if (!version) return std::unexpected(version.error());
    auto target = ask("-dumpmachine");
    if (!target) return std::unexpected(target.error());
    // GCC's -dumpmachine does not know of -m32; Apple's clang leaves out the simulator.
    const std::string triple = !tools->triple.empty() ? tools->triple : *target;
    if (tools->ar.empty()) {
        auto ar = findArchiver(tools->cxx, clang, triple);
        if (!ar) return diag::fail("E3011", std::format("no archiver (ar) for {} was found", name));
        tools->ar = *ar;
    }
    Platform p = platformOfTriple(triple);
    const auto link = [&] {
        auto all = flags;
        all.insert(all.end(), tools->linkFlags.begin(), tools->linkFlags.end());
        return all;
    }();
    // Only ELF systems have several linkers, and Android's comes with the NDK.
    const bool choose = p.format == ObjectFormat::Elf && p.os != "android" && p.os != "none";
    const std::string linker = choose ? pickLinker(tools->cxx, wantLinker, probeDir, link, false) : std::string();
    const auto ltoLinker = p.os == "none" ? std::nullopt : choose || !clang
        ? pickLtoLinker(tools->cxx, clang, *version, linker, probeDir, link, false)
        : [&] {
              auto lto = link;
              lto.insert(lto.end(), {"-flto=thin", "-O2"});
              return probeLinker(tools->cxx, {""}, lto, probeDir, false);  // the SDK's own
          }();
    setRunner(p, *tools, req.settings);
    std::vector<std::string> runtimeDirs;
    if (p.format == ObjectFormat::Coff)
        for (const char* dll : {"libstdc++-6.dll", "libgcc_s_seh-1.dll", "libgcc_s_dw2-1.dll", "libwinpthread-1.dll", "libc++.dll", "libunwind.dll"}) {
            auto args = flags;
            args.push_back(std::format("-print-file-name={}", dll));
            // A name that comes back without a folder was not found.
            const auto file = platform::fromUtf8(runCapture(tools->cxx, args).value_or("")).lexically_normal();
            const std::string dir = platform::toUtf8(file.parent_path());
            if (!dir.empty() && std::ranges::find(runtimeDirs, dir) == runtimeDirs.end()) runtimeDirs.push_back(dir);
        }

    auto fph = fingerprintFiles({tools->cxx, tools->cc, tools->ar}, {{"version", *version}, {"target", triple}, {"sdk", tools->sdkVersion}});
    if (!fph) return std::unexpected(fph.error());
    int clangMajor = clang ? std::atoi((*macros)["__clang_major__"].c_str()) : 0;
    // Until 21, Apple counted differently: 17 is LLVM 19, 16 is LLVM 17.
    if (macros->contains("__apple_build_version__") && clangMajor < 21) clangMajor += clangMajor >= 17 ? 2 : 1;
    CacheRecord rec;
    std::vector<std::string> files{tools->cxx, tools->cc, tools->ar};
    files.insert(files.end(), tools->stamps.begin(), tools->stamps.end());
    for (const auto& ld : std::set<std::string>{linker, ltoLinker.value_or("")})
        if (auto path = ld.empty() ? std::nullopt : resolveTool(nullptr, "ld." + ld)) files.push_back(*path);
    for (const auto& f : files)
        if (auto s = stamp(platform::fromUtf8(f))) rec.stamps.push_back(*s);
    rec.fields = {{"request", request}, {"family", clang ? "clang" : "gcc"}, {"cxx", tools->cxx}, {"cc", tools->cc}, {"ar", tools->ar},
                  {"version", *version}, {"target", triple}, {"fingerprint", fph->hex()}, {"linker", linker},
                  {"lto-linker", ltoLinker.value_or("none")}, {"clang-major", std::to_string(clangMajor)},
                  {"flags", joinLines(flags)}, {"link-flags", joinLines(tools->linkFlags)}, {"sdk", tools->sdk},
                  {"sdk-version", tools->sdkVersion}, {"min-version", tools->minVersion}, {"runner", joinLines(p.runner)}, {"runtime-dirs", joinLines(runtimeDirs)},
                  {"runnable", p.runnable ? "1" : "0"}};
    if (auto w = storeCache(cacheFile, rec); !w) diag::debug("toolchain cache not written: {}", w.error().message);
    if (shared)
        if (auto w = copyRecord(rec, cacheFile, *shared); !w) diag::debug("shared toolchain cache not written: {}", w.error().message);
    return install(rec);
}

}  // namespace detail

bool tunedClangOffered() noexcept {
#if (defined(__linux__) && defined(__x86_64__)) || (defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__)))
    return true;
#else
    return false;
#endif
}

namespace {
// Where programs keep their data for this user.
std::optional<std::filesystem::path> dataDir() {
    std::filesystem::path base;
#ifdef _WIN32
    if (auto l = platform::getEnv("LOCALAPPDATA"); l && !l->empty()) base = platform::fromUtf8(*l);
    else return std::nullopt;
#else
    if (auto x = platform::getEnv("XDG_DATA_HOME"); x && !x->empty()) base = platform::fromUtf8(*x);
    else if (auto h = platform::getEnv("HOME"); h && !h->empty()) base = platform::fromUtf8(*h) / ".local" / "share";
    else return std::nullopt;
#endif
    return base;
}
}  // namespace

std::optional<std::filesystem::path> ownVcpkgDir() {
    const auto base = dataDir();
    if (!base) return std::nullopt;
    return *base / "windhover" / "vcpkg";
}

std::optional<std::filesystem::path> ownNugetDir() {
    const auto base = dataDir();
    if (!base) return std::nullopt;
    return *base / "windhover" / "nuget";
}

std::optional<std::filesystem::path> tunedClangDir() {
    if (auto d = platform::getEnv("WINDHOVER_CLANG_DIR"); d && !d->empty()) return platform::fromUtf8(*d);
    const auto found = dataDir();
    if (!found) return std::nullopt;
    const std::filesystem::path base = *found;
    const auto dir = [&](const char* name) { return base / name / "clang" / std::string(kTunedClangVersion); };
    // One installed under a former name serves too.
    std::error_code ec;
    for (const char* name : {"windhover", "kestrel", "cmakeplus"})
        if (std::filesystem::exists(dir(name), ec)) return dir(name);
    return dir("windhover");
}

std::vector<std::string> discoveryOrder(const std::vector<std::string>& prefer) {
    std::vector<std::string> order = prefer;
    // WINDHOVER_TOOLCHAIN=clang-cl (one family, or a comma-separated list)
    // overrides [toolchain] prefer for one shell or CI job.
    if (auto env = platform::getEnv("WINDHOVER_TOOLCHAIN"); env && !env->empty()) {
        order.clear();
        std::string_view rest = *env;
        while (!rest.empty()) {
            const auto comma = rest.find(',');
            std::string name(rest.substr(0, comma));
            std::erase(name, ' ');
            if (!name.empty()) order.push_back(name == "kestrel-clang" || name == "cmakeplus-clang" ? "windhover-clang" : name);  // its former names
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        }
    }
    if (order.empty()) {
#ifdef _WIN32
        order = {"msvc", "gcc", "clang"};
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
        order = {"clang", "gcc"};  // on a Mac, /usr/bin/g++ is Clang too
#else
        order = {"gcc", "clang"};
#endif
        if (tunedClangOffered()) order.insert(order.begin(), "windhover-clang");
    }
    return order;
}

Result<std::unique_ptr<Toolchain>> discover(const DiscoveryRequest& req) {
    if (!req.platform.empty()) return detail::discoverPlatform(req);
    const std::vector<std::string> order = discoveryOrder(req.prefer);
    std::vector<std::string> failures;
    for (const auto& name : order) {
        Result<std::unique_ptr<Toolchain>> r = diag::fail("", "");
        if (name == "msvc") {
#ifdef _WIN32
            r = detail::discoverMsvc(req);
#else
            failures.push_back("msvc: only available on Windows");
            continue;
#endif
        } else if (name == "gcc") {
            r = detail::discoverGcc(Family::Gcc, req);
        } else if (name == "clang") {
#ifdef __APPLE__
            // Xcode's, unless CXX names another one. /usr/bin/clang++ only passes on to it.
            if (const auto cxx = platform::getEnv("CXX").value_or(""); cxx.empty() || cxx == "c++" || cxx == "clang++" || cxx.starts_with("/usr/bin/")) {
                r = detail::discoverPlatform(req);
            } else
#endif
            r = detail::discoverGcc(Family::Clang, req);
        } else if (name == "intel") {
            r = detail::discoverGcc(Family::Clang, req, nullptr, true);
        } else if (name == "windhover-clang") {
            const auto dir = tunedClangDir();
            if (!dir) {
                failures.push_back("windhover-clang: no home folder to install it in");
                continue;
            }
            const auto bin = *dir / "bin";
#ifdef _WIN32
            r = detail::discoverClangCl(req, &bin);  // clang-cl with the MSVC headers, libraries and linker
#else
            r = detail::discoverGcc(Family::Clang, req, &bin);
#endif
        } else if (name == "clang-cl") {
            r = detail::discoverClangCl(req);
        } else {
            failures.push_back(std::format("{}: unknown toolchain family", name));
            continue;
        }
        if (r) return r;
        failures.push_back(std::format("{}: {}", name, r.error().message));
    }
    diag::Error e = diag::makeError("E3001", "no usable C++ toolchain found");
    for (const auto& f : failures) e.notes.push_back(f);
#ifdef _WIN32
    e.help.push_back("install Visual Studio 2022 (17.10 or newer) or the Build Tools with the "
                     "\"Desktop development with C++\" workload");
#else
#ifdef __APPLE__
    e.help.push_back("install the command line tools: xcode-select --install");
#else
    e.help.push_back("install g++ or clang++");
#endif
#endif
    return std::unexpected(std::move(e));
}

}  // namespace windhover::toolchain
