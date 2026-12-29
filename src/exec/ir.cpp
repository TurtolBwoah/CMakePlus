// Idea "cache by meaning": an optimized compile with Clang in two halves. The
// first (reading and checking the code) writes LLVM's intermediate code; when
// that is the same as in an earlier compile, so is the object, and the second,
// longer half is skipped.
#include "cache_step.hpp"

#include <windhover/platform/fs.hpp>

#include <algorithm>
#include <array>
#include <system_error>

namespace windhover::exec::detail {

namespace fs = std::filesystem;

std::optional<IrCompile> splitCompile(const CachedRun& run, const std::vector<std::string>& argv) {
    if (run.pch || run.deps != CachedRun::Deps::Gcc || run.outputs.size() != 2 || argv.empty() || run.inputs.empty()) return std::nullopt;
    const std::string tool = platform::toUtf8(platform::fromUtf8(argv.front()).filename());
    if (!tool.starts_with("clang")) return std::nullopt;
    // Options that write more files, print about the second half, or belong to neither half alone.
    static constexpr std::array<std::string_view, 22> kRefuse{
        "-flto", "-fprofile", "-fcs-profile", "--coverage", "-coverage", "-ftest-coverage", "-ftime", "-save-temps", "--save-temps",
        "-S", "-E", "-emit", "-fmodule", "-fplugin", "-fpass-plugin", "-R", "-Wframe-larger", "-Wa,", "-mllvm", "-gsplit", "-fembed", "@"};
    static constexpr std::array<std::string_view, 12> kFrontPair{"-I", "-D", "-U", "-isystem", "-iquote", "-idirafter",
                                                                 "-include", "-include-pch", "-MF", "-MT", "-MQ", "-x"};
    static constexpr std::array<std::string_view, 13> kFront{"-I", "-D", "-U", "-isystem", "-iquote", "-idirafter", "-std=",
                                                             "-M", "-W", "-w", "-pedantic", "-stdlib=", "-ffile-prefix-map="};
    IrCompile c;
    c.object = run.outputs[0] == run.depfile ? run.outputs[1] : run.outputs[0];
    c.ir = c.object + ".bc";
    c.back.push_back(argv.front());
    bool optimized = false, compiles = false;
    for (std::size_t i = 1; i < argv.size(); ++i) {
        const std::string& x = argv[i];
        const auto startsWith = [&](std::string_view p) { return x.starts_with(p); };
        if (std::ranges::any_of(kRefuse, startsWith)) return std::nullopt;
        if (x.starts_with("-O")) optimized = x != "-O0" && x != "-Og";
        if (x == "-Xclang") {
            if (i + 1 >= argv.size() || (argv[i + 1] != "-gsrc-hash=none" && argv[i + 1] != "-fno-pch-timestamp")) return std::nullopt;
            ++i;
        } else if (std::ranges::contains(kFrontPair, x)) {
            ++i;
        } else if (x == "-c") {
            compiles = true;
        } else if (x == "-o") {
            ++i;
        } else if (x != run.inputs.front() && !std::ranges::any_of(kFront, startsWith)) {
            c.back.push_back(x);
        }
    }
    if (!optimized || !compiles) return std::nullopt;
    c.front = argv;
    const auto out = std::ranges::find(c.front, "-o");
    if (out == c.front.end() || out + 1 == c.front.end() || out[1] != c.object) return std::nullopt;
    out[1] = c.ir;
    c.front.insert(c.front.end(), {"-MT", c.object, "-emit-llvm", "-Xclang", "-disable-llvm-passes"});
    c.back.insert(c.back.end(), {"-x", "ir", "-c", c.ir, "-o", c.object});
    return c;
}

Result<platform::ProcessResult> runSplit(cache::Store& store, cache::Remote* remote, const CachedRun& run, const IrCompile& c,
                                         const CommandContext& ctx, bool& skipped) {
    skipped = false;
    const fs::path ir = platform::fromUtf8(c.ir), object = platform::fromUtf8(c.object);
    struct Cleanup {
        const fs::path& p;
        ~Cleanup() {
            std::error_code ec;
            fs::remove(p, ec);
        }
    } const cleanup{ir};
    CachedRun front = run;
    front.preserve.clear();
    auto first = runCommand(front, c.front, ctx);
    if (!first || first->exitCode != 0) return first;
    const auto hash = fp::hashFile(ir);
    if (!hash) return std::unexpected(hash.error());
    fp::Hasher h;
    h.field("ir", run.identity);  // the compiler and all its options
    h.field("code", *hash);
    const auto key = h.finish();

    CachedRun back;
    back.outputs = {c.object};
    back.preserve = run.preserve;
    const RootMap none;
    FileFacts files;
    auto hit = lookupLocal(store, key, back, {}, none, files);
    if (!hit && remote && !remote->failed()) hit = lookupRemote(*remote, store, key, back, {}, none, files);
    if (hit && restore(store, *hit, back, none, false)) {
        skipped = true;
        first->output += hit->stdoutText;
        return first;
    }
    auto second = runCommand(back, c.back, ctx);
    if (!second) return second;
    if (second->exitCode == 0) {
        cache::ActionResult result;
        const auto bytes = platform::readFile(object);
        auto o = bytes ? store.putOutput(c.object, *bytes, false) : std::unexpected(bytes.error());
        if (o) {
            result.outputs.push_back(std::move(*o));
            bool ok = true;
            if (!second->output.empty()) {
                const auto d = store.putBlob(second->output);
                ok = d.has_value();
                if (ok) result.stdoutDigest = *d;
            }
            if (ok && store.putAction(key, result)) upload(remote, key, result, {*bytes}, second->output);
        }
    }
    second->output = first->output + second->output;
    return second;
}

}  // namespace windhover::exec::detail
