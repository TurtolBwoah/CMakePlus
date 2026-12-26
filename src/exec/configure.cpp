// `cmakeplus __configure`: writes the header of a [[target.X.configure]] step
// from a CMake configure_file() template, checking headers and functions with
// the build's C compiler.
#include <cmakeplus/exec/configure.hpp>

#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/process.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <functional>

namespace cmakeplus::exec {

namespace fs = std::filesystem;

namespace {

bool isNameChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// CMake's if(): these values are false.
bool isTrue(const std::string& v) {
    std::string u = v;
    for (char& c : u) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return !(u.empty() || u == "0" || u == "OFF" || u == "NO" || u == "FALSE" || u == "N" || u == "IGNORE" ||
             u == "NOTFOUND" || u.ends_with("-NOTFOUND"));
}

// Replaces @NAME@ and ${NAME}; names without a value become empty, as in CMake.
std::string substitute(std::string_view s, const ConfigureValues& values) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        const bool brace = s[i] == '$' && i + 1 < s.size() && s[i + 1] == '{';
        if (brace || s[i] == '@') {
            const std::size_t begin = i + (brace ? 2 : 1);
            std::size_t end = begin;
            while (end < s.size() && isNameChar(s[end])) ++end;
            if (end > begin && end < s.size() && s[end] == (brace ? '}' : '@')) {
                if (auto it = values.find(s.substr(begin, end - begin)); it != values.end()) out += it->second;
                i = end + 1;
                continue;
            }
        }
        out += s[i++];
    }
    return out;
}

struct Checker {
    const ConfigureRequest& req;
    fs::path dir;

    bool msvc() const {
        std::string n = platform::toUtf8(platform::fromUtf8(req.cc).stem());
        for (char& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return n == "cl" || n == "clang-cl";
    }

    diag::Result<platform::ProcessResult> compile(const std::string& source, std::vector<std::string> args) const {
        if (auto w = platform::atomicWrite(dir / "check.c", source); !w) return std::unexpected(w.error());
        platform::ProcessSpec spec;
        spec.exe = platform::fromUtf8(req.cc);
        spec.args = req.flags;
        spec.args.insert(spec.args.end(), args.begin(), args.end());
        spec.cwd = dir;
        spec.captureOutput = true;
        return platform::runProcess(spec);
    }

    // One preprocessor run answers for every header.
    diag::Result<std::vector<bool>> headers() const {
        std::string src;
        for (std::size_t i = 0; i < req.headers.size(); ++i)
            src += std::format("#if __has_include(<{}>)\ncmakeplus_has_{}_\n#endif\n", req.headers[i], i);
        auto r = compile(src, {msvc() ? "/E" : "-E", "check.c"});
        if (!r) return std::unexpected(r.error());
        if (r->exitCode != 0) return diag::fail("E0609", "the C compiler cannot check headers:\n" + r->output);
        std::vector<bool> found;
        for (std::size_t i = 0; i < req.headers.size(); ++i)
            found.push_back(r->output.find(std::format("cmakeplus_has_{}_", i)) != std::string::npos);
        return found;
    }

    // Whether a program that uses functions [first, last) links.
    diag::Result<bool> links(std::size_t first, std::size_t last) const {
        std::string src, use;
        for (std::size_t i = first; i < last; ++i) {
            src += std::format("char {}(void);\n", req.functions[i]);
            use += std::format("    (char (*)(void)){},\n", req.functions[i]);
        }
        src += "char (*volatile cmakeplus_use[])(void) = {\n" + use + "    0};\nint main(void) { return cmakeplus_use[0] != 0; }\n";
        std::vector<std::string> args;
        if (msvc()) {
            args = {"/nologo", "/Oi-", "/w", "check.c", "/Fecheck.exe"};
            for (const auto& l : req.libraries) args.push_back(l);
        } else {
            args = {"-w", "-fno-builtin", "check.c", "-o", "check.out"};
            for (const auto& l : req.libraries) args.push_back(l.starts_with("-") ? l : "-l" + l);
        }
        auto r = compile(src, std::move(args));
        if (!r) return std::unexpected(r.error());
        return r->exitCode == 0;
    }

    // One link when every function exists; halves the list when one is missing.
    diag::Result<void> functions(std::size_t first, std::size_t last, std::vector<bool>& found) const {
        auto ok = links(first, last);
        if (!ok) return std::unexpected(ok.error());
        if (*ok) {
            std::fill(found.begin() + static_cast<std::ptrdiff_t>(first), found.begin() + static_cast<std::ptrdiff_t>(last), true);
            return {};
        }
        if (last - first <= 1) return {};
        const std::size_t mid = first + (last - first) / 2;
        if (auto r = functions(first, mid, found); !r) return r;
        return functions(mid, last, found);
    }
};

}  // namespace

std::string checkMacro(std::string_view name) {
    std::string out = "HAVE_";
    for (char c : name) out += isNameChar(c) ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : '_';
    return out;
}

std::string renderConfigureTemplate(std::string_view text, const ConfigureValues& values) {
    std::string out;
    while (!text.empty()) {
        const auto nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        const bool cr = line.ends_with('\r');
        if (cr) line.remove_suffix(1);

        // [indent] # [indent] cmakedefine[01] NAME rest
        std::size_t i = line.find_first_not_of(" \t");
        std::size_t word = std::string_view::npos;
        if (i != std::string_view::npos && line[i] == '#') word = line.find_first_not_of(" \t", i + 1);
        if (word != std::string_view::npos && line.substr(word).starts_with("cmakedefine")) {
            std::size_t at = word + 11;
            const bool zeroOne = line.substr(at).starts_with("01");
            if (zeroOne) at += 2;
            const std::size_t name = line.find_first_not_of(" \t", at);
            if (name != std::string_view::npos && name > at) {
                std::size_t end = name;
                while (end < line.size() && isNameChar(line[end])) ++end;
                const std::string_view key = line.substr(name, end - name);
                const auto it = values.find(key);
                const bool on = it != values.end() && isTrue(it->second);
                const std::string head(line.substr(0, word));  // keeps "#  " indentation
                if (zeroOne) out += std::format("{}define {} {}", head, key, on ? 1 : 0);
                else if (on) out += std::format("{}define {}{}", head, key, substitute(line.substr(end), values));
                else out += std::format("/* {}undef {} */", head, key);
                out += cr ? "\r\n" : "\n";
                continue;
            }
        }
        out += substitute(line, values);
        if (nl != std::string_view::npos) out += cr ? "\r\n" : "\n";
    }
    return out;
}

diag::Result<void> runConfigure(const ConfigureRequest& req) {
    auto text = platform::readFile(platform::fromUtf8(req.templ));
    if (!text) return std::unexpected(text.error());
    ConfigureValues values;

    const fs::path out = platform::fromUtf8(req.output);
    Checker c{req, fs::absolute(out).parent_path() / (out.filename().string() + ".checks")};
    std::error_code ec;
    fs::create_directories(c.dir, ec);
    if (!req.headers.empty()) {
        auto found = c.headers();
        if (!found) return std::unexpected(found.error());
        for (std::size_t i = 0; i < found->size(); ++i)
            if ((*found)[i]) values[checkMacro(req.headers[i])] = "1";
    }
    if (!req.functions.empty()) {
        // Without this, a compiler that cannot link would look like a system without functions.
        auto sane = c.links(0, 0);
        if (!sane) return std::unexpected(sane.error());
        if (!*sane) return diag::fail("E0609", std::format("'{}' cannot link a C program with the check_libraries", req.cc));
        std::vector<bool> found(req.functions.size());
        if (auto r = c.functions(0, found.size(), found); !r) return r;
        for (std::size_t i = 0; i < found.size(); ++i)
            if (found[i]) values[checkMacro(req.functions[i])] = "1";
    }
    fs::remove_all(c.dir, ec);

    // Written values win over checks.
    for (const auto& d : req.defines) {
        const auto eq = d.find('=');
        values[d.substr(0, eq)] = eq == std::string::npos ? "1" : d.substr(eq + 1);
    }
    return platform::atomicWrite(out, renderConfigureTemplate(*text, values));
}

}  // namespace cmakeplus::exec
