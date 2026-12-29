#include <windhover/exec/helpers.hpp>

#include "cache_step.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/platform/channel.hpp>
#include <windhover/platform/fs.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <random>
#include <set>
#include <thread>
#include <unordered_map>

namespace windhover::exec {

namespace fs = std::filesystem;
using namespace detail;

namespace {

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

// ---- messages: fields, each a length and its bytes. Both ends are the same binary.

struct Writer {
    std::string bytes;
    Writer& put(std::string_view v) {
        const std::uint64_t n = v.size();
        bytes.append(reinterpret_cast<const char*>(&n), sizeof n);
        bytes += v;
        return *this;
    }
    Writer& put(std::uint64_t v) { return put(std::string_view(std::to_string(v))); }
};

struct Reader {
    std::string_view rest;
    bool ok = true;
    std::string_view get() {
        std::uint64_t n = 0;
        if (rest.size() >= sizeof n) std::memcpy(&n, rest.data(), sizeof n);
        if (rest.size() < sizeof n || n > rest.size() - sizeof n) {
            ok = false;
            return {};
        }
        const auto v = rest.substr(sizeof n, static_cast<std::size_t>(n));
        rest.remove_prefix(sizeof n + v.size());
        return v;
    }
    std::uint64_t number() {
        std::uint64_t v = 0;
        const auto f = get();
        if (std::from_chars(f.data(), f.data() + f.size(), v).ec != std::errc()) ok = false;
        return v;
    }
    // A count of fields that follow.
    std::uint64_t count() {
        const auto n = number();
        if (n > rest.size() / sizeof n) ok = false;
        return ok ? n : 0;
    }
};

// What decides the compiler's output besides its command line and what it reads:
// its binary, and what it says of itself and of the assembler.
std::string compilerFingerprint(const std::string& exe) {
    const auto binary = platform::readFile(platform::fromUtf8(exe));
    if (!binary) return "none";
    if constexpr (kWindows) {  // cl.exe only starts the DLLs next to it
        std::vector<fs::path> parts;
        std::error_code ec;
        for (fs::directory_iterator it(platform::fromUtf8(exe).parent_path(), ec), end; !ec && it != end; it.increment(ec))
            if (it->path().extension() == ".dll") parts.push_back(it->path());
        std::ranges::sort(parts);
        fp::Hasher h;
        h.field("exe", fp::hashBytes(*binary));
        for (const auto& p : parts) h.field(platform::toUtf8(p.filename()), fp::hashBytes(platform::readFile(p).value_or("")));
        return h.finish().hex();
    } else {
        std::string said;
        for (const auto& [tool, arg] : {std::pair<std::string, const char*>{exe, "-v"}, {"as", "--version"}}) {
            platform::ProcessSpec spec;
            spec.exe = platform::fromUtf8(tool);
            spec.args = {arg};
            spec.captureOutput = true;
            if (const auto r = platform::runProcess(spec)) said += r->output;
        }
        return fp::hashBytes(*binary).hex() + fp::hashBytes(said).hex();
    }
}

// Variables that change what the compilers do.
constexpr std::string_view kVariables[] = {"CPATH",  "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "GCC_EXEC_PREFIX",
                                           "COMPILER_PATH", "SOURCE_DATE_EPOCH", "CCC_OVERRIDE_OPTIONS", "LANG", "LC_ALL", "LC_MESSAGES", "LC_CTYPE",
                                           "INCLUDE", "EXTERNAL_INCLUDE", "CL", "_CL_", "VSLANG"};

struct StoredStep {
    fp::Hash256 k1, key;
    cache::DepSet deps;
    cache::ActionResult result;
    std::vector<std::string> contents;
    std::string output;
};

void put(Writer& w, const StoredStep& s) {
    w.put(s.k1.hex()).put(s.key.hex()).put(cache::encode(std::vector<cache::DepSet>{s.deps})).put(s.output).put(s.contents.size());
    for (std::size_t i = 0; i < s.contents.size(); ++i)
        w.put(s.result.outputs[i].path).put(s.result.outputs[i].executable ? 1 : 0).put(cache::encodeBlob(s.contents[i]));
}

// Into this computer's cache, as if compiled here.
bool store(cache::Store& to, Reader& r, const fp::Hash256& expected) {
    const auto k1 = fp::Hash256::fromHex(r.get()), key = fp::Hash256::fromHex(r.get());
    const auto deps = cache::decodeManifest(r.get());
    const auto output = r.get();
    if (!r.ok || !k1 || *k1 != expected || !key || !deps || deps->size() != 1) return false;
    cache::ActionResult result;
    for (auto n = r.count(); n > 0; --n) {
        const std::string path(r.get());
        const bool executable = r.number() != 0;
        const auto content = cache::decodeBlob(r.get());
        if (!r.ok || !content) return false;
        auto o = to.putOutput(path, *content, executable);
        if (!o) return false;
        result.outputs.push_back(std::move(*o));
    }
    if (!output.empty()) {
        const auto d = to.putBlob(output);
        if (!d) return false;
        result.stdoutDigest = *d;
    }
    return r.ok && to.putAction(*key, result) && to.addToManifest(*k1, deps->front());
}

// A place for each running compile and each result on its way.
std::string sizeText(std::uint64_t bytes) { return std::format("{:.1f} MB", static_cast<double>(bytes) / 1e6); }

// PowerShell's -EncodedCommand: base64 of UTF-16. (The script is ASCII.)
[[maybe_unused]] std::string encodedCommand(std::string_view script) {
    constexpr std::string_view kDigits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string bytes, out;
    for (const char c : script) bytes += {c, '\0'};
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        std::uint32_t v = 0;
        for (std::size_t k = 0; k < 3; ++k) v = (v << 8) | (i + k < bytes.size() ? static_cast<unsigned char>(bytes[i + k]) : 0u);
        for (std::size_t k = 0; k < 4; ++k) out += i + k <= bytes.size() ? kDigits[(v >> (18 - 6 * k)) & 63] : '=';
    }
    return out;
}

// What starts this binary on the other computer, whose copy is made once: both
// ends are always the same version. (The frames are Channel's: a length of 8
// bytes, then the text.) `system`: gets the kind that both must be.
// PowerShell gets stuck when it reads megabytes from Windows' SSH server, so
// there the copy comes with scp, to `copy` below the home folder.
Result<std::string> bootstrap(const std::string& self, std::string& system, std::string& copy) {
    const std::string id = fp::hashBytes(self).hexPrefix(24);
    if constexpr (kWindows) {
        system = "Windows " + platform::getEnv("PROCESSOR_ARCHITECTURE").value_or("AMD64");
        copy = std::format("AppData/Local/windhover/helper/bin-{}/new.{:08x}", id, std::random_device()());
        // The new process gets this one's stdin and stdout; PowerShell's own way to run one would read and change them.
        const std::string script = std::format(
            "$ErrorActionPreference='Stop';$ProgressPreference='SilentlyContinue';$o=[Console]::OpenStandardOutput();"
            "function say($s){{$b=[BitConverter]::GetBytes([uint64]$s.Length)+[Text.Encoding]::ASCII.GetBytes($s);$o.Write($b,0,$b.Length);$o.Flush()}}"
            "if(\"Windows $env:PROCESSOR_ARCHITECTURE\" -ne '{0}'){{say 'other';exit 1}}"
            "$n=\"$env:USERPROFILE\\{1}\";$d=Split-Path $n;"
            "if(!(Test-Path \"$d\\wind.exe\")){{[void](New-Item -ItemType Directory -Force $d);say 'send';"
            "for($t=0;!(Test-Path \"$d\\wind.exe\");$t++){{if($t -gt 6000){{exit 1}};Start-Sleep -Milliseconds 50;"
            "if((Get-Item $n -ErrorAction SilentlyContinue).Length -eq {2}){{try{{Move-Item -Force $n \"$d\\wind.exe\"}}catch{{}}}}}}}};"
            "$s=New-Object Diagnostics.ProcessStartInfo \"$d\\wind.exe\",'__helper';$s.UseShellExecute=$false;"
            "$p=[Diagnostics.Process]::Start($s);$p.WaitForExit();exit $p.ExitCode",
            system, copy, self.size());
        return "powershell -NoProfile -NonInteractive -InputFormat None -OutputFormat Text -EncodedCommand " + encodedCommand(script);
    } else {
        platform::ProcessSpec uname;
        uname.exe = "uname";
        uname.args = {"-sm"};
        uname.captureOutput = true;
        const auto said = platform::runProcess(uname);
        if (!said) return std::unexpected(said.error());
        system = said->output.substr(0, said->output.find('\n'));
        return "exec sh -c " + platform::quoteArgPosix(std::format(
            "[ \"$(uname -sm)\" = '{0}' ] || {{ printf '\\005\\000\\000\\000\\000\\000\\000\\000other'; exit 1; }}; "
            "d=\"${{XDG_CACHE_HOME:-$HOME/.cache}}/windhover/helper/bin-{1}\"; "
            "if [ ! -x \"$d/wind\" ]; then mkdir -p \"$d\" && printf '\\004\\000\\000\\000\\000\\000\\000\\000send' && "
            "head -c {2} > \"$d/new.$$\" && chmod 700 \"$d/new.$$\" && mv \"$d/new.$$\" \"$d/wind\" || exit 1; fi; "
            "exec nice -n 5 \"$d/wind\" __helper",
            system, id, self.size()));
    }
}

// ------------------------------------------------------------------ this computer

// Larger files are taken for data that no compile reads. One that does fails there
// and is done here.
constexpr std::uint64_t kLargestFile = 8 << 20;

class Building final : public Helpers {
public:
    Building(const graph::Graph& g, const Tools& tools, unsigned jobs, platform::LocalServer server, fs::path cacheRoot)
        : g_(g), tools_(tools), local_(jobs ? jobs : std::max(1u, platform::hardwareConcurrency())), free_(local_),
          server_(std::move(server)), cacheRoot_(std::move(cacheRoot)), map_{g.meta().root} {
        for (std::uint32_t i = 0; i < g.actions().size(); ++i)
            for (auto out : g.actions()[i].outputs) byOutput_.emplace(rel(out), graph::ActionId{i});
    }

    void begin(const std::vector<std::string>& hosts) {
        for (const auto& h : hosts) peers_.push_back(std::make_unique<Peer>(h));
        for (auto& p : peers_) p->thread = std::thread([this, &p] { talkTo(*p); });
        accepting_ = std::thread([this] {
            while (auto c = server_.accept()) {
                std::lock_guard lock(mutex_);
                serving_.emplace_back([this, c = std::move(*c)]() mutable { serve(c); });
            }
        });
    }

    ~Building() override {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            for (auto& p : peers_)
                if (p->channel) p->channel->shutdown();
        }
        changed_.notify_all();
        server_.stop();
        accepting_.join();
        for (auto& t : serving_) t.join();
        for (auto& p : peers_) p->thread.join();
    }

    const std::string& address() const override { return server_.address(); }
    unsigned jobs() const override { return local_ + 64 * static_cast<unsigned>(peers_.size()); }

    std::string summary() override {
        std::lock_guard lock(mutex_);
        std::string s;
        for (const auto& p : peers_) {
            if (!s.empty()) s += "\n";
            if (!p->problem.empty()) s += std::format("{}: not used: {}", p->host, p->problem);
            else if (p->compiled + p->cached + p->failed == 0) s += std::format("{}: not needed", p->host);
            else s += std::format("{}: {} compiled there, {} from its cache", p->host, p->compiled, p->cached);
            if (p->failed) s += std::format(", {} done here after all", p->failed);
            diag::debug("{}: {} sent, {} received", p->host, sizeText(p->sentBytes), sizeText(p->receivedBytes));
        }
        return s;
    }

private:
    struct Peer {
        explicit Peer(std::string h) : host(std::move(h)) {}
        std::string host;
        std::thread thread;
        std::optional<platform::Channel> channel;
        std::mutex sending, headersMutex;
        std::set<std::uint32_t> headers;  // precompiled ones it was asked about (steps, under headersMutex)
        // The rest under Building::mutex_.
        bool ready = false;
        unsigned cores = 0, busy = 0;
        unsigned askedInVain = 0;
        std::size_t compiled = 0, cached = 0, failed = 0;
        std::uint64_t sentBytes = 0, receivedBytes = 0;
        std::string problem;
        std::map<std::string, fp::Hash256> files;  // what it has
        std::map<std::uint64_t, std::optional<std::string>*> waiting;
    };

    std::string rel(graph::ArtifactId a) const { return fp::relativeTo(g_.artifact(a).path, g_.meta().root, kWindows); }

    bool send(Peer& p, const std::string& message) {
        std::lock_guard lock(p.sending);
        p.sentBytes += message.size();
        return p.channel->send(message);
    }

    // The whole life of a connection.
    void talkTo(Peer& p) {
        std::string problem = connect(p);
        if (problem.empty()) {
            {
                std::lock_guard lock(mutex_);
                p.ready = true;
            }
            changed_.notify_all();
            while (auto m = p.channel->receive()) {
                Reader r{*m};
                const auto id = r.number();
                std::lock_guard lock(mutex_);
                p.receivedBytes += m->size();
                if (const auto it = p.waiting.find(id); it != p.waiting.end()) {
                    *it->second = std::move(*m);
                    p.waiting.erase(it);
                    changed_.notify_all();
                }
            }
            problem = "the connection ended";
        }
        std::lock_guard lock(mutex_);
        p.ready = false;
        if (!stopping_) p.problem = problem;
        for (auto& [id, answer] : p.waiting) *answer = std::string();
        p.waiting.clear();
        changed_.notify_all();
    }

    // Returns what went wrong.
    std::string connect(Peer& p) {
        const auto start = std::chrono::steady_clock::now();
        const auto passed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
        const auto self = platform::readFile(platform::fromUtf8(tools_.self));
        if (!self) return "cannot read " + tools_.self;
        std::string name, copy;
        const auto command = bootstrap(*self, name, copy);
        if (!command) return command.error().message;
        auto c = platform::Channel::spawn({"ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "-o", "ServerAliveInterval=5",
                                           "-o", "ServerAliveCountMax=3", "--", p.host, *command});
        if (!c) return c.error().message;
        {
            std::lock_guard lock(mutex_);
            p.channel.emplace(std::move(*c));
            if (stopping_) return "the build ended";
        }
        auto hello = p.channel->receive();
        if (hello && *hello == "other") return std::format("it is not a {} system", name);
        if (hello && *hello == "send") {
            diag::verbose("{}: copying windhover there", p.host);
            if (copy.empty()) {
                if (!p.channel->sendRaw(*self)) return "the connection ended";
            } else {
                platform::ProcessSpec scp;
                scp.exe = "scp";
                const fs::path file = platform::fromUtf8(tools_.self);
                scp.cwd = file.parent_path();  // some versions take C: for a host
                scp.args = {"-q", "-B", "-o", "ConnectTimeout=5", "--", platform::toUtf8(file.filename()), p.host + ":" + copy};
                scp.captureOutput = true;
                scp.cancel = &stopping_;
                const auto r = platform::runProcess(scp);
                if (!r || r->exitCode != 0) return std::format("`scp` could not copy windhover there{}", r ? ": " + r->output.substr(0, r->output.find_first_of("\r\n")) : "");
            }
            hello = p.channel->receive();
        }
        if (!hello) return std::format("`ssh {}` did not start windhover there", p.host);
        Reader greeting{*hello};
        const auto cores = static_cast<unsigned>(greeting.number());
        if (!greeting.ok || cores == 0) return "it gave an answer that windhover does not understand";
        const double greeted = passed();

        const Project& project = theProject();
        Writer w;
        w.put(project.id).put(g_.meta().family == toolchain::Family::Gcc ? 1 : 0);
        const auto env = stepEnvironment(g_).env;
        for (const auto v : kVariables) {
            std::string value = platform::getEnv(v).value_or("");
            if (env)
                for (const auto& [variable, text] : *env)
                    if (variable == v) value = text;
            w.put(value);
        }
        w.put(project.compilers.size());
        for (const auto& [exe, print] : project.compilers) w.put(exe).put(print);
        w.put(project.files.size());
        for (const auto& f : project.files) w.put(f.path).put(f.hash.hex());
        const double listed = passed();
        if (!send(p, w.bytes)) return "the connection ended";
        const auto answer = p.channel->receive();
        if (!answer) return "the connection ended";
        Reader needs{*answer};
        if (const auto refused = needs.get(); !refused.empty()) return std::string(refused);
        const double compared = passed();
        std::vector<const File*> missing(static_cast<std::size_t>(needs.count()));
        for (auto& f : missing) {
            const auto at = needs.number();
            if (!needs.ok || at >= project.files.size()) return "it gave an answer that windhover does not understand";
            f = &project.files[static_cast<std::size_t>(at)];
        }
        const std::size_t n = missing.size();
        std::vector<std::string> packed(n);
        platform::forEachRange(n, [&](std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i) {
                auto content = platform::readFile(platform::fromUtf8(map_.root + "/" + missing[i]->path)).value_or("");
                if (isOwnWrapper(missing[i]->path, content)) content = map_.toPortable(content);
                packed[i] = cache::encodeBlob(content);
            }
        }, 32);
        Writer files;
        files.put(n);
        for (std::size_t i = 0; i < n; ++i) files.put(missing[i]->path).put(packed[i]);
        if (!send(p, files.bytes)) return "the connection ended";
        diag::debug("{}: {} cores, {} files sent, {}; answered after {:.1f} s, files listed {:.1f}, compared {:.1f}, sent {:.1f}", p.host, cores, n,
                    sizeText(files.bytes.size()), greeted, listed, compared, passed());
        std::lock_guard lock(mutex_);
        p.cores = cores;
        for (const auto& f : project.files) p.files.emplace(f.path, f.hash);
        return {};
    }

    struct File {
        std::string path;  // from the root
        fp::Hash256 hash;
    };
    struct Project {
        std::string id;
        std::vector<File> files;
        std::map<std::string, std::string> compilers;
    };

    // The files that compiles may read: all of the project but its hidden and
    // output folders, and what planning wrote there.
    const Project& theProject() {
        std::call_once(projectOnce_, [&] {
            const std::string& root = map_.root;
            const fs::path idFile = platform::fromUtf8(root) / ".windhover" / "helper-id";
            auto id = platform::readFile(idFile);
            if (!id) {
                std::random_device random;
                id = std::format("{:08x}{:08x}{:08x}{:08x}", random(), random(), random(), random());
                (void)platform::atomicWrite(idFile, *id);
            }
            project_.id = fp::hashBytes(*id + "\n" + g_.meta().buildDir).hexPrefix(24);
            std::set<std::string> paths;
            std::error_code ec;
            const std::string out = platform::toUtf8(platform::fromUtf8(g_.meta().buildDir).parent_path());
            for (auto it = fs::recursive_directory_iterator(platform::fromUtf8(root), fs::directory_options::skip_permission_denied, ec);
                 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                const std::string path = platform::toUtf8(it->path());
                std::error_code e;
                if (it->is_directory(e)) {
                    if (path == out || path.starts_with(out + "/") || platform::toUtf8(it->path().filename()).starts_with('.'))
                        it.disable_recursion_pending();
                } else if (it->is_regular_file(e) && it->file_size(e) <= kLargestFile) {
                    paths.insert(path.substr(root.size() + 1));
                }
            }
            for (const auto& a : g_.actions()) {
                if (a.kind != graph::ActionKind::Compile && a.kind != graph::ActionKind::Pch) continue;
                if (!a.argv.empty()) project_.compilers.try_emplace(a.argv.front());
                for (const auto* list : {&a.inputs, &a.implicitInputs})
                    for (auto in : *list)
                        if (!g_.producerOf(in).valid() && g_.artifact(in).path.starts_with(root + "/")) paths.insert(rel(in));
                for (const std::string_view x : a.argv)
                    if (x.starts_with("-fplugin=")) paths.insert(fp::relativeTo(std::string(x.substr(9)), root, kWindows));
            }
            for (const auto& p : paths) project_.files.push_back({p, {}});
            FileFacts facts(root);
            platform::forEachRange(project_.files.size(), [&](std::size_t from, std::size_t to) {
                for (std::size_t i = from; i < to; ++i)
                    if (const auto h = facts.hash(fp::joinPath(root, project_.files[i].path))) project_.files[i].hash = *h;
            }, 32);
            for (auto& [exe, print] : project_.compilers) print = compilerFingerprint(exe);
        });
        return project_;
    }

    // What the helper runs for a compile: the headers it is compiled with first.
    struct Job {
        std::vector<graph::ActionId> steps;
        std::vector<std::string> made;  // files that earlier steps wrote and that it may read
    };

    std::optional<Job> jobOf(graph::ActionId id) const {
        if (g_.action(id).kind != graph::ActionKind::Compile || graph::exportsModule(g_.action(id))) return std::nullopt;
        Job job;
        std::set<std::string> made;
        bool possible = true;
        const auto visit = [&](auto& self, graph::ActionId at) -> void {
            const auto& a = g_.action(at);
            if (a.cache != graph::ActionCache::Direct) possible = false;
            const auto look = [&](auto& again, graph::ArtifactId in, bool needed) -> void {
                const auto p = g_.producerOf(in);
                if (!p.valid()) return;
                const auto& by = g_.action(p);
                if (by.kind == graph::ActionKind::Pch) self(self, p);
                else if (by.kind == graph::ActionKind::Generate)
                    for (const auto* list : {&by.outputs, &by.implicitOutputs})
                        for (auto o : *list) made.insert(rel(o));
                else if (by.kind == graph::ActionKind::Stamp)
                    for (const auto* list : {&by.inputs, &by.implicitInputs})
                        for (auto i : *list) again(again, i, false);
                else if (needed) possible = false;  // a module, for example
            };
            for (const auto* list : {&a.inputs, &a.implicitInputs})
                for (auto in : *list) look(look, in, true);
            for (auto in : a.orderOnly) look(look, in, false);
            if (!std::ranges::contains(job.steps, at)) job.steps.push_back(at);
        };
        visit(visit, id);
        if (!possible) return std::nullopt;
        job.made.assign(made.begin(), made.end());
        return job;
    }

    // The precompiled header's own file among the outputs of its step.
    const std::string& headerPath(graph::ActionId step) const {
        const auto& a = g_.action(step);
        for (auto o : a.implicitOutputs)
            if (isPch(g_.artifact(o).path)) return g_.artifact(o).path;
        return g_.artifact(a.outputs.front()).path;
    }

    // Its file as the cache packs it, or "" if it names this folder.
    std::string packedHeader(graph::ActionId step) {
        const std::string path = fp::relativeTo(headerPath(step), g_.meta().root, kWindows);
        const auto key = FileFacts().hash(headerPath(step));
        cache::Store cache(cacheRoot_);
        if (const auto r = key ? cache.getAction(*key) : std::nullopt)
            for (const auto& o : r->outputs)
                if (o.path == path)
                    if (const auto c = cache.contentOf(o)) return cache::encodeBlob(*c);
        return {};
    }

    // Starts a message about a job with the files that the helper lacks.
    // (Under Peer::sending until it is sent: the next one counts on them.)
    void putFiles(Writer& w, Peer& p, const Job& job) {
        std::vector<std::pair<std::string, std::string>> files;
        for (const auto& path : job.made) {
            auto c = platform::readFile(platform::fromUtf8(fp::joinPath(map_.root, path)));
            if (!c) continue;
            const auto h = fp::hashBytes(*c);
            if (const auto it = p.files.find(path); it != p.files.end() && it->second == h) continue;
            p.files.insert_or_assign(path, h);
            files.emplace_back(path, cache::encodeBlob(*c));
        }
        w.put(files.size());
        for (const auto& [path, c] : files) w.put(path).put(c);
    }

    enum What : std::uint64_t { Compile, Lookup, HaveHeaders };

    // Sends a job to `p` and waits. True: its result is in the cache here.
    bool ask(Peer& p, const Job& job, const fp::Hash256& k1, What what) {
        const bool onlyCached = what == Lookup;
        // GCC's precompiled headers fit every folder: sent once, where they are missing.
        std::vector<std::string> headers(job.steps.size());
        std::unique_lock<std::mutex> first;
        if (what == Compile && job.steps.size() > 1) {
            first = std::unique_lock(p.headersMutex);
            for (std::size_t i = 0; i + 1 < job.steps.size(); ++i) {
                if (!p.headers.insert(job.steps[i].v).second) continue;
                if (!ask(p, {{job.steps[i]}, {}}, k1, HaveHeaders)) headers[i] = packedHeader(job.steps[i]);
            }
        }
        std::optional<std::string> answer;
        std::uint64_t id = 0;
        {
            std::lock_guard lock(mutex_);
            if (!p.ready) return false;
            id = ++lastId_;
            p.waiting.emplace(id, &answer);
        }
        Writer w;
        {
            std::lock_guard lock(p.sending);
            w.put(id).put(what).put(k1.hex());
            putFiles(w, p, job);
            w.put(job.steps.size());
            for (const auto& step : job.steps) {
                const auto argv = commandArgv(g_, g_.action(step), tools_);
                const auto at = std::ranges::find(argv, std::string("__cache"));
                // The key of a precompiled header: enough to look up what uses it.
                const bool pch = g_.action(step).kind == graph::ActionKind::Pch;
                const auto key = pch ? FileFacts().hash(headerPath(step)) : std::nullopt;
                w.put(key ? key->hex() : "").put(headers[&step - job.steps.data()]);
                w.put(static_cast<std::uint64_t>(argv.end() - at) - 1);
                for (auto it = at + 1; it != argv.end(); ++it) w.put(map_.toPortable(*it));
            }
            p.sentBytes += w.bytes.size();
            if (!p.channel->send(w.bytes)) p.channel->shutdown();  // its thread then ends the wait
        }
        if (first) first.unlock();
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [&] { return answer.has_value(); });
        }
        Reader r{*answer};
        (void)r.number();
        const auto how = r.get();
        if (what == HaveHeaders) return how == "yes";
        cache::Store cache(cacheRoot_);
        const bool good = r.ok && (how == "cached" || how == "compiled") && store(cache, r, k1);
        if (!good && !onlyCached) diag::debug("{}: {}", p.host, r.ok && how == "failed" ? r.get() : std::string_view("no usable answer"));
        std::lock_guard lock(mutex_);
        if (onlyCached) p.askedInVain = good ? 0 : p.askedInVain + 1;
        if (good) (how == "cached" ? p.cached : p.compiled) += 1;
        else if (!onlyCached) p.failed += 1;
        return good;
    }

    // A wrapper that has a step to run: "stored" (look it up again) or "here"
    // (run it; the place is free again when it hangs up).
    void serve(platform::Channel& c) {
        const auto m = c.receive();
        if (!m) return;
        Reader r{*m};
        const auto action = byOutput_.find(std::string(r.get()));
        const auto k1 = fp::Hash256::fromHex(r.get());
        if (!r.ok || !k1) return;
        const auto job = action != byOutput_.end() ? jobOf(action->second) : std::nullopt;
        if (job)
            for (auto& p : peers_) {
                {
                    std::lock_guard lock(mutex_);
                    // Whoever had none of the last ones never built this.
                    if (!p->ready || p->askedInVain >= 20) continue;
                }
                if (ask(*p, *job, *k1, Lookup)) {
                    (void)c.send("stored");
                    return;
                }
            }
        Peer* there = nullptr;
        for (bool tried = false;; tried = true) {
            {
                std::unique_lock lock(mutex_);
                there = nullptr;
                changed_.wait(lock, [&] {
                    if (stopping_ || free_ > 0) return true;
                    if (job && !tried)
                        for (auto& p : peers_)
                            if (p->ready && p->busy < p->cores && (!there || p->cores - p->busy > there->cores - there->busy)) there = p.get();
                    return there != nullptr;
                });
                if (there) there->busy += 1;
                else if (free_ > 0) free_ -= 1;
            }
            if (!there) break;
            const bool good = ask(*there, *job, *k1, Compile);
            {
                std::lock_guard lock(mutex_);
                there->busy -= 1;
            }
            changed_.notify_all();
            if (good) {
                (void)c.send("stored");
                return;
            }
        }
        if (c.send("here")) (void)c.receive();
        {
            std::lock_guard lock(mutex_);
            free_ += 1;
        }
        changed_.notify_all();
    }

    const graph::Graph& g_;
    Tools tools_;
    unsigned local_, free_;
    platform::LocalServer server_;
    fs::path cacheRoot_;
    RootMap map_;
    std::unordered_map<std::string, graph::ActionId> byOutput_;
    std::once_flag projectOnce_;
    Project project_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::atomic<bool> stopping_ = false;
    std::uint64_t lastId_ = 0;
    std::vector<std::unique_ptr<Peer>> peers_;
    std::deque<std::thread> serving_;
    std::thread accepting_;
};

// ------------------------------------------------------------------- the helper

class Helping {
public:
    Helping(platform::Channel channel, fs::path cacheRoot) : channel_(std::move(channel)), cacheRoot_(std::move(cacheRoot)) {}

    int run() {
        const auto memory = platform::memoryMiB();
        unsigned cores = std::max(1u, platform::hardwareConcurrency());
        if (memory) cores = std::clamp(static_cast<unsigned>(memory / 1024), 1u, cores);  // a compile takes up to about 1 GB
        if (!channel_.send(Writer{}.put(cores).bytes)) return 1;
        const auto project = channel_.receive();
        if (!project) return 1;
        Reader r{*project};
        const std::string refused = enter(r);
        Writer answer;
        answer.put(refused);
        if (refused.empty()) {
            answer.put(missing_.size());
            for (const auto i : missing_) answer.put(i);
        }
        if (!channel_.send(answer.bytes) || !refused.empty()) return 1;
        const auto files = channel_.receive();
        if (!files) return 1;
        Reader f{*files};
        if (!takeFiles(f)) return 1;
        std::vector<std::thread> pool;
        // One more than compiles at a time: questions are answered meanwhile.
        for (unsigned i = 0; i <= cores; ++i) pool.emplace_back([this] { work(); });
        while (auto m = channel_.receive()) {
            Reader job{*m};
            Job j;
            j.id = job.number();
            const auto what = job.number();
            if (what > Job::HaveHeaders) break;
            j.what = static_cast<decltype(j.what)>(what);
            const auto k1 = fp::Hash256::fromHex(job.get());
            if (!k1 || !takeFiles(job)) break;
            j.k1 = *k1;
            for (auto steps = job.count(); steps > 0; --steps) {
                auto& argv = j.steps.emplace_back();
                j.keys.push_back(fp::Hash256::fromHex(job.get()));
                j.headers.emplace_back(job.get());
                for (auto n = job.count(); n > 0; --n) argv.push_back(map_.toLocal(job.get()));
            }
            if (!job.ok || j.steps.empty()) break;
            std::lock_guard lock(mutex_);
            if (j.what != Job::Compile) jobs_.push_front(std::move(j));
            else jobs_.push_back(std::move(j));
            wake_.notify_one();
        }
        {
            std::lock_guard lock(mutex_);
            done_ = true;
        }
        wake_.notify_all();
        for (auto& t : pool) t.join();
        return 0;
    }

private:
    struct Job {
        std::uint64_t id = 0;
        enum : std::uint64_t { Compile, Lookup, HaveHeaders } what = Compile;
        fp::Hash256 k1;
        std::vector<std::vector<std::string>> steps;
        std::vector<std::optional<fp::Hash256>> keys;  // of the headers among them, as that computer has them
        std::vector<std::string> headers;              // their files, packed, where that one sent them
    };

    // Whether `path` stays inside the project's folder.
    static bool inside(const std::string& path) {
        const std::string p = fp::normalizePath(path);
        return !p.empty() && !fp::isAbsolutePath(p) && !p.contains(':') && p != ".." && !p.starts_with("../");
    }

    std::string enter(Reader& r) {
        const std::string id(r.get());
        stableAddresses_ = r.number() != 0;
        auto env = platform::currentEnvironment();
        for (const auto v : kVariables) {
            std::erase_if(env, [&](const auto& e) { return e.first == v; });
            if (const auto value = r.get(); !value.empty()) env.emplace_back(v, value);
        }
        std::ranges::sort(env);
        env_ = std::move(env);
        for (auto n = r.count(); n > 0; --n) {
            const std::string exe(r.get()), print(r.get());
            if (r.ok && compilerFingerprint(exe) != print) return std::format("it has another {} (both computers need the same compiler)", exe);
        }
        const auto cacheDir = platform::userCacheDir();
        if (!cacheDir || !r.ok || id.empty() || !std::ranges::all_of(id, [](char c) { return std::isalnum(static_cast<unsigned char>(c)); }))
            return "no cache folder";
        const fs::path all = *cacheDir / "helper" / "projects", root = all / id;
        std::error_code ec;
        // Copies of projects that nobody built with for a month.
        for (fs::directory_iterator it(all, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e;
            const auto used = fs::last_write_time(it->path() / "used", e);
            if (!e && fs::file_time_type::clock::now() - used > std::chrono::hours(24 * 30)) fs::remove_all(it->path(), e);
        }
        const fs::path here = root / "p";
        fs::remove_all(here / "out", ec);
        fs::create_directories(here, ec);
        (void)platform::atomicWrite(root / "used", "");
        fs::current_path(here, ec);
        if (ec) return std::format("cannot use {}: {}", platform::toUtf8(here), ec.message());
        map_ = rootMapFor(true);
        facts_.emplace(map_.root);

        std::map<std::string, fp::Hash256> wanted;
        std::vector<std::pair<std::string, fp::Hash256>> files;
        for (auto n = r.count(); n > 0; --n) {
            std::string path(r.get());
            const auto h = fp::Hash256::fromHex(r.get());
            if (!r.ok || !h || !inside(path)) return "a file list that it does not understand";
            wanted.emplace(path, *h);
            files.emplace_back(std::move(path), *h);
        }
        // Gone from the project: a header left here would be found.
        std::vector<fs::path> gone;
        for (auto it = fs::recursive_directory_iterator(".", ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            std::error_code e;
            if (!it->is_directory(e) && !wanted.contains(platform::toUtf8(it->path()).substr(2))) gone.push_back(it->path());
        }
        for (const auto& p : gone) fs::remove(p, ec);
        std::vector<char> same(files.size());
        platform::forEachRange(files.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i)
                same[i] = facts_->hash(files[i].first) == files[i].second;
        }, 32);
        for (std::size_t i = 0; i < files.size(); ++i)
            if (!same[i]) missing_.push_back(i);
        return {};
    }

    bool takeFiles(Reader& r) {
        std::vector<std::pair<std::string, std::string_view>> files(static_cast<std::size_t>(r.count()));
        for (auto& [path, packed] : files) {
            path = r.get();
            packed = r.get();
            if (!r.ok || !inside(path)) return false;
        }
        // Several at once: Windows takes milliseconds for each.
        std::atomic<bool> ok = true;
        platform::forEachRange(files.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t i = from; i < to; ++i) {
                const std::string& path = files[i].first;
                auto content = cache::decodeBlob(files[i].second);
                if (content && isOwnWrapper(path, *content)) content = map_.toLocal(*content);
                const fs::path p = platform::fromUtf8(path);
                std::error_code ec;
                fs::create_directories(p.parent_path(), ec);
                if (!content || !platform::atomicWriteUnflushed(p, *content)) {
                    ok = false;
                    return;
                }
                // The cache does not store compiles of files that are just being edited.
                fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::seconds(10), ec);
                facts_->setContent(path, *content);
                facts_->setContent(map_.root + "/" + path, *content);
            }
        }, 16);
        return r.ok && ok;
    }

    void work() {
        while (true) {
            Job j;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [&] { return done_ || !jobs_.empty(); });
                if (done_) return;
                j = std::move(jobs_.front());
                jobs_.pop_front();
            }
            Writer w;
            w.put(j.id);
            std::string why;
            bool compiled = false;
            if (j.what == Job::HaveHeaders) {
                cache::Store store(cacheRoot_);
                w.put(std::ranges::all_of(j.keys, [&](const auto& k) { return !k || headerFile(store, *k); }) ? "yes" : "no");
            } else if (const auto s = j.what == Job::Lookup ? lookup(j) : make(j, compiled, why)) {
                w.put(compiled ? "compiled" : "cached");
                put(w, *s);
            } else {
                w.put("failed").put(why);
            }
            std::lock_guard lock(sending_);
            if (!channel_.send(w.bytes)) return;
        }
    }

    static std::optional<std::pair<CachedRun, std::vector<std::string>>> parse(const std::vector<std::string>& args) {
        CachedRun run;
        auto cmd = parseCacheArgs(args, run);
        if (!cmd || cmd->empty() || !run.portable || !run.direct) return std::nullopt;
        run.log.clear();
        run.remote.clear();
        run.preserve.clear();
        for (const auto& out : run.outputs) {
            if (!inside(out)) return std::nullopt;
            std::error_code ec;
            fs::create_directories(platform::fromUtf8(out).parent_path(), ec);
        }
        return std::pair(std::move(run), std::move(*cmd));
    }

    // The step's result out of the cache of this computer.
    std::optional<StoredStep> find(cache::Store& store, const CachedRun& run, const std::vector<std::string>& cmd, const fp::Hash256& k1) {
        const auto dirs = searchDirsFor(run, cmd);
        auto hit = lookupLocal(store, k1, run, dirs, map_, *facts_);
        // As the cache keeps it, not as it would be in this folder.
        auto result = hit ? store.getAction(hit->key) : std::nullopt;
        if (!result) return std::nullopt;
        StoredStep s{k1, hit->key, {}, std::move(*result), {}, {}};
        for (const auto& o : s.result.outputs) {
            auto c = store.contentOf(o);
            if (!c) return std::nullopt;
            s.contents.push_back(std::move(*c));
        }
        if (s.result.stdoutDigest) {
            auto c = store.getBlob(*s.result.stdoutDigest);
            if (!c) return std::nullopt;
            s.output = std::move(*c);
        }
        for (auto& set : store.getManifest(k1))
            if (secondKey(k1, set, dirs, map_, *facts_) == s.key) {
                s.deps = std::move(set);
                return s;
            }
        return std::nullopt;
    }

    std::optional<StoredStep> lookup(const Job& j) {
        for (std::size_t i = 0; i + 1 < j.steps.size(); ++i) {
            const auto header = parse(j.steps[i]);
            if (!header || !j.keys[i]) return std::nullopt;
            std::lock_guard lock(mutex_);
            if (!headers_[header->first.outputs.front()].made) known(header->first, *j.keys[i]);
        }
        const auto step = parse(j.steps.back());
        cache::Store store(cacheRoot_);
        return step ? find(store, step->first, step->second, j.k1) : std::nullopt;
    }

    std::optional<StoredStep> make(const Job& j, bool& compiled, std::string& why) {
        for (std::size_t i = 0; i + 1 < j.steps.size(); ++i)
            if (!precompile(j.steps[i], j.keys[i], j.headers[i], why)) return std::nullopt;
        const auto step = parse(j.steps.back());
        if (!step) return std::nullopt;
        const auto& [run, cmd] = *step;
        cache::Store store(cacheRoot_);
        const auto k1 = firstKey(run, *facts_);
        if (k1 != j.k1) {
            why = "it has other files or made another precompiled header for " + run.outputs.front();
            return std::nullopt;
        }
        if (auto s = find(store, run, cmd, k1)) return s;
        compiled = true;
        if (!execute(store, run, cmd, k1, why)) return std::nullopt;
        auto s = find(store, run, cmd, k1);
        std::error_code ec;
        for (const auto& out : run.outputs) fs::remove(platform::fromUtf8(out), ec);  // it is in the cache
        if (!s) why = "not stored: " + run.outputs.front();
        return s;
    }

    bool execute(cache::Store& store, const CachedRun& run, const std::vector<std::string>& cmd, const fp::Hash256& k1, std::string& why) {
        platform::ProcessResult ran;
        const auto code = runAndStore(store, nullptr, k1, run, cmd, searchDirsFor(run, cmd), map_, {env_, stableAddresses_}, ran);
        if (code && ran.exitCode == 0) return true;
        why = code ? ran.output : code.error().message;
        return false;
    }

    // A precompiled header in the cache that fits every folder (GCC's).
    static std::optional<cache::OutputEntry> headerFile(cache::Store& store, const fp::Hash256& key) {
        if (const auto r = store.getAction(key))
            for (const auto& o : r->outputs)
                if (o.path.ends_with(".gch") && store.hasBlob(o.digest)) return o;
        return std::nullopt;
    }

    // Puts the file that the other computer made in its place.
    bool takeHeader(cache::Store& store, const CachedRun& run, const fp::Hash256& key, const std::string& packed) {
        const std::string& path = run.outputs.front();
        if (const auto content = packed.empty() ? std::nullopt : cache::decodeBlob(packed))
            if (auto o = store.putOutput(path, *content, false)) {
                cache::ActionResult r;
                r.outputs.push_back(std::move(*o));
                (void)store.putAction(key, r);
            }
        const auto file = headerFile(store, key);
        if (!file || !store.writeBlob(file->digest, platform::fromUtf8(path), false)) return false;
        writePchKeys(run, key, {});
        return true;
    }

    bool precompile(const std::vector<std::string>& args, const std::optional<fp::Hash256>& theirs, const std::string& packed, std::string& why) {
        auto step = parse(args);
        if (!step) return false;
        const auto& [run, cmd] = *step;
        Header* header = nullptr;
        {
            std::lock_guard lock(mutex_);
            header = &headers_[run.outputs.front()];
        }
        std::lock_guard lock(header->mutex);
        if (header->made) return true;
        cache::Store store(cacheRoot_);
        std::optional<fp::Hash256> key;
        if (theirs && takeHeader(store, run, *theirs, packed)) {
            key = theirs;
        } else {
            const auto k1 = firstKey(run, *facts_);
            const auto dirs = searchDirsFor(run, cmd);
            auto hit = lookupLocal(store, k1, run, dirs, map_, *facts_);
            if (!hit || !restore(store, *hit, run, map_, true)) {
                if (!execute(store, run, cmd, k1, why)) return false;
                hit = lookupLocal(store, k1, run, dirs, map_, *facts_);
                if (!hit) return false;
            }
            key = hit->key;
        }
        // What is compiled with a file this new would not be stored.
        for (const auto& out : run.outputs)
            if (platform::statFile(platform::fromUtf8(out)).exists)
                (void)setPchMtime(out, platform::statFile(platform::fromUtf8(out)).mtimeNs - 10'000'000'000);
        std::lock_guard again(mutex_);
        header->made = true;
        known(run, *key);
        return true;
    }

    // What a precompiled header hashes to.
    void known(const CachedRun& run, const fp::Hash256& key) {
        for (const auto& out : run.outputs) {
            facts_->set(out, key);
            facts_->set(map_.root + "/" + out, key);
        }
    }

    struct Header {
        std::mutex mutex;
        bool made = false;
    };

    platform::Channel channel_;
    std::mutex sending_;
    fs::path cacheRoot_;
    RootMap map_;
    platform::Environment env_;
    bool stableAddresses_ = false;
    std::vector<std::size_t> missing_;
    std::optional<FileFacts> facts_;  // of the copy, from the project's folder and by full path
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Job> jobs_;
    bool done_ = false;
    std::map<std::string, Header> headers_;
};

}  // namespace

std::string detail::askForPlace(platform::Channel& helpers, const std::string& output, const fp::Hash256& k1) {
    if (!helpers.send(Writer{}.put(output).put(k1.hex()).bytes)) return {};
    return helpers.receive().value_or("");
}

Result<std::unique_ptr<Helpers>> Helpers::start(const graph::Graph& g, const Tools& tools, const std::vector<std::string>& hosts, unsigned jobs) {
    if (!g.meta().ownCache || !g.meta().cachePortable) {
        auto e = diag::makeError("", "--with needs Windhover's own cache with keys that fit other computers");
        e.help.push_back("put `backend = \"windhover\"` and `portable = true` under [cache] in windhover.toml (not with clang-cl)");
        return std::unexpected(std::move(e));
    }
    const auto root = cache::defaultRoot();
    if (!root) return diag::fail("", "--with: no cache folder");
    auto server = platform::LocalServer::open();
    if (!server) return std::unexpected(server.error());
    auto b = std::make_unique<Building>(g, tools, jobs, std::move(*server), *root);
    b->begin(hosts);
    return b;
}

int runHelper() {
    if (kWindows) platform::lowerPriority();  // elsewhere `nice` does it
    const auto root = cache::defaultRoot();
    auto channel = platform::Channel::stdio();
    if (!root || !channel) return 1;
    return Helping(std::move(*channel), *root).run();
}

}  // namespace windhover::exec
