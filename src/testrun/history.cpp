// What `cmakeplus test` remembers between runs, and when a pass still stands.
#include <cmakeplus/testrun/history.hpp>

#include <cmakeplus/exec/deploy.hpp>
#include <cmakeplus/fp/hash.hpp>
#include <cmakeplus/fp/path.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>
#include <set>

namespace cmakeplus::testrun {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kHeader = "cmakeplus-tests 1\n";

std::string signatureText(const std::string& path) {
    const auto s = platform::fileSignature(platform::fromUtf8(path));
    return std::format("{}.{}.{}.{}", s.size, s.mtimeNs, s.changeNs, s.fileId);
}

}  // namespace

History History::load(const fs::path& file) {
    History h;
    const auto text = platform::readFile(file);
    if (!text || !text->starts_with(kHeader)) return h;
    std::string_view rest = std::string_view(*text).substr(kHeader.size());
    while (!rest.empty()) {
        const auto end = rest.find('\n');
        if (end == std::string_view::npos) break;  // cut off
        std::string_view line = rest.substr(0, end);
        rest.remove_prefix(end + 1);
        // passed <tab> milliseconds <tab> program signature <tab> pass key <tab> name
        std::array<std::string_view, 4> f;
        bool ok = true;
        for (auto& field : f) {
            const auto tab = line.find('\t');
            if (tab == std::string_view::npos) {
                ok = false;
                break;
            }
            field = line.substr(0, tab);
            line.remove_prefix(tab + 1);
        }
        Entry e;
        std::int64_t ms = 0;
        if (!ok || std::from_chars(f[1].data(), f[1].data() + f[1].size(), ms).ec != std::errc{}) continue;
        e.passed = f[0] == "1";
        e.work = std::chrono::milliseconds(std::max<std::int64_t>(ms, 0));
        e.program = f[2];
        e.passKey = f[3];
        h.entries_[std::string(line)] = std::move(e);
    }
    return h;
}

diag::Result<void> History::save(const fs::path& file) const {
    std::string out(kHeader);
    for (const auto& [name, e] : entries_)
        out += std::format("{}\t{}\t{}\t{}\t{}\n", e.passed ? 1 : 0, e.work.count(), e.program, e.passKey, name);
    return platform::atomicWriteUnflushed(file, out);
}

void History::apply(TestCase& tc) const {
    const auto it = entries_.find(tc.name);
    if (it == entries_.end()) {
        tc.urgent = true;
        return;
    }
    tc.lastDuration = it->second.work;
    tc.urgent = !it->second.passed || it->second.program != signatureText(tc.exe);
}

bool History::passStands(const TestCase& tc, const std::string& key) const {
    const auto it = entries_.find(tc.name);
    return !key.empty() && it != entries_.end() && it->second.passed && it->second.passKey == key;
}

void History::record(const TestCase& tc, const TestResult& r, const std::string& key) {
    const bool passed = r.status == Status::Passed;
    entries_[tc.name] = {passed, r.work, signatureText(tc.exe), passed ? key : std::string()};
}

namespace {

bool addFile(fp::Hasher& h, const std::string& path) {
    h.field("file", path);
    const auto st = platform::statFile(platform::fromUtf8(path));
    if (!st.exists) {
        h.field("missing", "");
        return true;
    }
    const auto hash = fp::hashFile(platform::fromUtf8(path));
    if (hash) h.field("content", *hash);
    return hash.has_value();
}

// A file, or a folder with everything in it.
bool addInput(fp::Hasher& h, const std::string& path) {
    const fs::path p = platform::fromUtf8(path);
    if (!platform::statFile(p).isDirectory) return addFile(h, path);
    std::vector<std::string> files, folders;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(p, fs::directory_options::follow_directory_symlink, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code typeError;
        (it->is_directory(typeError) ? folders : files).push_back(platform::toUtf8(it->path()));
    }
    if (ec) return false;
    std::ranges::sort(files);
    std::ranges::sort(folders);
    h.field("folder", path);
    for (const auto& d : folders) h.field("in", d);
    return std::ranges::all_of(files, [&](const std::string& f) { return addFile(h, f); });
}

#if defined(_WIN32)
// The DLLs the program loads: those next to it by content, with what they
// import; the system's by name, size and time.
bool addLibraries(fp::Hasher& h, const TestCase& tc, const platform::Environment& env) {
    std::string systemRoot = "C:\\Windows";
    for (const auto& [k, v] : env)
        if (fp::asciiLower(k) == "systemroot") systemRoot = v;
    const fs::path system = platform::fromUtf8(systemRoot) / "System32";
    const fs::path bin = platform::fromUtf8(tc.exe).parent_path();
    std::set<std::string> seen;
    std::vector<fs::path> todo{platform::fromUtf8(tc.exe)};
    // The C runtime hides behind api-ms-win-crt-*.dll, which are no files.
    for (const char* name : {"ntdll.dll", "ucrtbase.dll", "ucrtbased.dll"}) h.field(name, signatureText(platform::toUtf8(system / name)));
    while (!todo.empty()) {
        const fs::path image = std::move(todo.back());
        todo.pop_back();
        const auto bytes = platform::readFile(image);
        if (!bytes) return false;
        const auto imports = exec::readPeImports(*bytes);
        if (!imports) return false;
        for (const auto& dll : imports->dlls) {
            if (!seen.insert(fp::asciiLower(dll)).second) continue;
            const fs::path local = bin / platform::fromUtf8(dll);
            if (platform::statFile(local).exists) {
                if (!addFile(h, platform::toUtf8(local))) return false;
                todo.push_back(local);
            } else {
                h.field(dll, signatureText(platform::toUtf8(system / platform::fromUtf8(dll))));
            }
        }
    }
    return true;
}
#elif defined(__linux__)
// The program's loader ("" for a static program); nullopt when it cannot tell.
std::optional<std::string> elfInterpreter(std::string_view b) {
    const auto at = [&]<class T>(std::uint64_t off, T& v) {
        if (off > b.size() || b.size() - off < sizeof v) return false;
        std::memcpy(&v, b.data() + off, sizeof v);
        return true;
    };
    if (!b.starts_with("\x7f" "ELF\x02\x01")) return std::nullopt;  // 64-bit, little-endian
    std::uint64_t phoff = 0;
    std::uint16_t size = 0, count = 0;
    if (!at(32, phoff) || !at(54, size) || !at(56, count)) return std::nullopt;
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t ph = phoff + i * size;
        std::uint32_t type = 0;
        std::uint64_t off = 0, len = 0;
        if (!at(ph, type) || !at(ph + 8, off) || !at(ph + 32, len)) return std::nullopt;
        if (type != 3) continue;  // PT_INTERP
        if (off > b.size() || len > b.size() - off || len < 2) return std::nullopt;
        return std::string(b.substr(off, len - 1));  // without the final NUL
    }
    return std::string();
}

// The shared libraries the loader finds for the program, by content.
bool addLibraries(fp::Hasher& h, const TestCase& tc, const platform::Environment& env) {
    const auto bytes = platform::readFile(platform::fromUtf8(tc.exe));
    if (!bytes) return false;
    const auto loader = elfInterpreter(*bytes);
    if (!loader) return false;
    if (loader->empty()) return true;
    platform::ProcessSpec spec;
    spec.exe = platform::fromUtf8(*loader);
    spec.args = {"--list", tc.exe};
    spec.cwd = platform::fromUtf8(tc.workingDir);
    spec.env = env;
    spec.captureOutput = true;
    spec.timeout = std::chrono::seconds(10);
    const auto r = platform::runProcess(spec);
    if (!r || r->timedOut || r->exitCode != 0) return false;
    // "\tlibfmt.so.9 => /usr/lib/libfmt.so.9 (0x00007f...)"; the vDSO has no path.
    std::vector<std::string> libraries;
    std::string_view rest = r->output;
    while (!rest.empty()) {
        const auto end = std::min(rest.find('\n'), rest.size());
        std::string_view line = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (line.contains("not found")) return false;
        const auto address = line.rfind(" (0x");
        if (address == std::string_view::npos) continue;
        line = line.substr(0, address);
        if (const auto arrow = line.find(" => "); arrow != std::string_view::npos) line.remove_prefix(arrow + 4);
        while (line.starts_with('\t') || line.starts_with(' ')) line.remove_prefix(1);
        if (line.contains('/')) libraries.push_back(platform::toUtf8(platform::fromUtf8(tc.workingDir) / platform::fromUtf8(line)));
    }
    return std::ranges::all_of(libraries, [&](const std::string& l) { return addFile(h, l); });
}
#elif defined(__APPLE__)
// The libraries the program names, and those that they name: the project's by content. The
// system's are no files; they change with the system.
bool addLibraries(fp::Hasher& h, const TestCase& tc, const platform::Environment& env) {
    // They would replace libraries unseen.
    if (std::ranges::any_of(env, [](const auto& v) { return v.first.starts_with("DYLD_"); })) return false;
    h.field("system", signatureText("/System/Library/CoreServices/SystemVersion.plist"));
    std::set<std::string> seen;
    std::vector<std::string> todo{tc.exe};
    while (!todo.empty()) {
        platform::ProcessSpec spec;
        spec.exe = "/usr/bin/otool";
        spec.args = {"-L", todo.back()};
        spec.captureOutput = true;
        todo.pop_back();
        const auto r = platform::runProcess(spec);
        if (!r || r->exitCode != 0) return false;
        std::string_view rest = r->output;
        while (!rest.empty()) {
            // "\t@rpath/libshapes.dylib (compatibility version 0.0.0, current version 0.0.0)"
            const auto end = std::min(rest.find('\n'), rest.size());
            std::string_view line = rest.substr(0, end);
            rest.remove_prefix(std::min(end + 1, rest.size()));
            const auto version = line.find(" (compatibility");
            if (!line.starts_with('\t') || version == std::string_view::npos) continue;
            std::string name(line.substr(1, version - 1));
            if (name.starts_with("/usr/lib/") || name.starts_with("/System/")) {
                h.field("library", name);
                continue;
            }
            // CMake+ gives programs one rpath: their own folder.
            for (const std::string_view prefix : {"@rpath/", "@loader_path/", "@executable_path/"})
                if (name.starts_with(prefix)) name = platform::toUtf8(platform::fromUtf8(tc.exe).parent_path() / platform::fromUtf8(std::string_view(name).substr(prefix.size())));
            if (!seen.insert(name).second) continue;
            if (!addFile(h, name)) return false;
            todo.push_back(name);
        }
    }
    return true;
}
#else
bool addLibraries(fp::Hasher&, const TestCase&, const platform::Environment&) { return false; }
#endif

}  // namespace

std::string passKey(const TestCase& tc, const platform::Environment& env) {
    if (!tc.inputs) return {};
    fp::Hasher h;
    h.field("version", 1);
    h.field("exe", tc.exe);
    for (const auto& a : tc.runner) h.field("runner", a);
    for (const auto& a : tc.args) h.field("arg", a);
    h.field("cwd", tc.workingDir);
    for (const auto& [k, v] : env) {
        // The shell's own bookkeeping: differs from one command to the next.
        if (k == "_" || k == "SHLVL" || k == "PWD" || k == "OLDPWD") continue;
        h.field("env", k);
        h.field("is", v);
    }
    const auto add = [&](const std::string& p) { return addInput(h, p); };
    if (!addFile(h, tc.exe) || !std::ranges::all_of(tc.runtimeFiles, add) || !std::ranges::all_of(*tc.inputs, add) ||
        !addLibraries(h, tc, env))
        return {};
    return h.finish().hex();
}

}  // namespace cmakeplus::testrun
