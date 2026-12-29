#include <algorithm>
#include <windhover/pkg/fileapi.hpp>

#include <windhover/pkg/json.hpp>
#include <windhover/platform/fs.hpp>

#include <system_error>

namespace windhover::pkg::fileapi {

namespace fs = std::filesystem;

namespace {

const std::vector<json::Value>& items(const json::Value& v, std::string_view key) {
    static const std::vector<json::Value> kNone;
    const json::Value* m = v.get(key);
    return m ? m->items() : kNone;
}

int number(const json::Value& v, std::string_view key, int otherwise) {
    const json::Value* m = v.get(key);
    return m && m->kind == json::Value::Kind::Number ? static_cast<int>(m->number) : otherwise;
}

fs::path newestIndex(const fs::path& reply) {
    std::error_code ec;
    fs::path index;
    for (fs::directory_iterator it(reply, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = platform::toUtf8(it->path().filename());
        if (name.starts_with("index-") && name.ends_with(".json") && (index.empty() || it->path() > index))
            index = it->path();
    }
    return index;
}

diag::Result<json::Value> readJson(const fs::path& p) {
    auto text = platform::readFile(p);
    if (!text) return std::unexpected(text.error());
    return json::parse(*text);
}

// Resolves backtrace indexes of one target reply.
struct Backtraces {
    std::vector<std::string> commands, files;
    std::vector<json::Value> nodes;

    explicit Backtraces(const json::Value& target) {
        if (const json::Value* g = target.get("backtraceGraph")) {
            for (const auto& c : items(*g, "commands")) commands.push_back(c.string);
            for (const auto& f : items(*g, "files")) files.push_back(f.string);
            nodes = items(*g, "nodes");
        }
    }
    [[nodiscard]] Origin origin(const json::Value& v) const {
        Origin o;
        const int b = number(v, "backtrace", -1);
        if (b < 0 || static_cast<std::size_t>(b) >= nodes.size()) return o;
        const json::Value& n = nodes[static_cast<std::size_t>(b)];
        const int c = number(n, "command", -1), f = number(n, "file", -1);
        if (c >= 0 && static_cast<std::size_t>(c) < commands.size()) o.command = commands[static_cast<std::size_t>(c)];
        if (f >= 0 && static_cast<std::size_t>(f) < files.size()) o.file = files[static_cast<std::size_t>(f)];
        o.line = number(n, "line", 0);
        return o;
    }
};

Target readTarget(const json::Value& t) {
    Target out;
    const Backtraces bt(t);
    out.commands = bt.commands;
    out.id = std::string(t.str("id"));
    out.name = std::string(t.str("name"));
    out.type = std::string(t.str("type"));
    if (const json::Value* p = t.get("paths")) out.sourceDir = std::string(p->str("source"));
    for (const auto& a : items(t, "artifacts")) out.artifacts.emplace_back(a.str("path"));
    for (const auto& d : items(t, "dependencies")) out.dependencies.emplace_back(d.str("id"));
    for (const auto& s : items(t, "sources")) {
        Source src;
        src.path = std::string(s.str("path"));
        const json::Value* g = s.get("isGenerated");
        src.generated = g && g->kind == json::Value::Kind::Bool && g->boolean;
        src.compileGroup = number(s, "compileGroupIndex", -1);
        out.sources.push_back(std::move(src));
    }
    for (const auto& g : items(t, "compileGroups")) {
        CompileGroup cg;
        cg.language = std::string(g.str("language"));
        if (const json::Value* ls = g.get("languageStandard")) cg.standard = std::string(ls->str("standard"));
        for (const auto& f : items(g, "compileCommandFragments"))
            cg.fragments.push_back({std::string(f.str("fragment")), bt.origin(f), false});
        for (const auto& i : items(g, "includes")) {
            const json::Value* sys = i.get("isSystem");
            cg.includes.push_back({std::string(i.str("path")), bt.origin(i),
                                   sys && sys->kind == json::Value::Kind::Bool && sys->boolean});
        }
        for (const auto& d : items(g, "defines")) cg.defines.push_back({std::string(d.str("define")), bt.origin(d), false});
        for (const auto& h : items(g, "precompileHeaders")) {
            out.hasPrecompileHeaders = true;
            const std::string header(h.str("header"));
            if (cg.language == "CXX" && !std::ranges::contains(out.cxxPrecompileHeaders, header)) out.cxxPrecompileHeaders.push_back(header);
        }
        for (const auto& i : items(g, "sourceIndexes"))
            if (i.kind == json::Value::Kind::Number) cg.sources.push_back(static_cast<std::size_t>(i.number));
        out.compileGroups.push_back(std::move(cg));
    }
    auto fragments = [&](std::string_view key, std::vector<LinkFragment>& dst) {
        if (const json::Value* l = t.get(key))
            for (const auto& f : items(*l, "commandFragments"))
                dst.push_back({std::string(f.str("fragment")), std::string(f.str("role")), bt.origin(f)});
    };
    fragments("link", out.link);
    fragments("archive", out.archive);
    return out;
}

}  // namespace

diag::Result<void> writeQuery(const fs::path& build) {
    const fs::path query = build / ".cmake" / "api" / "v1" / "query";
    std::error_code ec;
    fs::create_directories(query, ec);
    if (ec) return diag::fail("E3112", "cannot create " + platform::toUtf8(query) + ": " + ec.message());
    for (const char* kind : {"codemodel-v2", "cache-v2", "cmakeFiles-v1"})
        if (auto w = platform::atomicWrite(query / kind, ""); !w) return std::unexpected(w.error());
    return {};
}

bool hasReply(const fs::path& build) {
    return !newestIndex(build / ".cmake" / "api" / "v1" / "reply").empty();
}

diag::Result<Codemodel> read(const fs::path& build) {
    const fs::path reply = build / ".cmake" / "api" / "v1" / "reply";
    const fs::path index = newestIndex(reply);
    if (index.empty()) return diag::fail("E3112", "the CMake build tree has no File API reply");
    auto idx = readJson(index);
    if (!idx) return std::unexpected(idx.error());
    const json::Value* replies = idx->get("reply");
    const json::Value* cm = replies ? replies->get("codemodel-v2") : nullptr;
    if (!cm || cm->str("jsonFile").empty()) return diag::fail("E3112", "the File API reply has no codemodel-v2");
    auto model = readJson(reply / platform::fromUtf8(cm->str("jsonFile")));
    if (!model) return std::unexpected(model.error());

    Codemodel out;
    if (const json::Value* p = model->get("paths")) {
        out.sourceDir = platform::fromUtf8(p->str("source"));
        out.buildDir = platform::fromUtf8(p->str("build"));
    }
    for (const auto& cfg : items(*model, "configurations")) {
        Configuration c;
        c.name = std::string(cfg.str("name"));
        if (out.projectName.empty() && !items(cfg, "projects").empty())
            out.projectName = std::string(items(cfg, "projects").front().str("name"));
        for (const auto& t : items(cfg, "targets")) {
            auto tj = readJson(reply / platform::fromUtf8(t.str("jsonFile")));
            if (!tj) return std::unexpected(tj.error());
            c.targets.push_back(readTarget(*tj));
        }
        out.configurations.push_back(std::move(c));
    }
    if (const json::Value* cache = replies->get("cache-v2"); cache && !cache->str("jsonFile").empty()) {
        if (auto cj = readJson(reply / platform::fromUtf8(cache->str("jsonFile"))))
            for (const auto& e : items(*cj, "entries")) out.cache[std::string(e.str("name"))] = std::string(e.str("value"));
    }
    if (const json::Value* files = replies->get("cmakeFiles-v1"); files && !files->str("jsonFile").empty()) {
        if (auto fj = readJson(reply / platform::fromUtf8(files->str("jsonFile"))))
            for (const auto& i : items(*fj, "inputs")) {
                auto flag = [&](std::string_view k) {
                    const json::Value* v = i.get(k);
                    return v && v->kind == json::Value::Kind::Bool && v->boolean;
                };
                out.cmakeFiles.push_back({std::string(i.str("path")), flag("isCMake"), flag("isExternal"),
                                          flag("isGenerated")});
            }
    }
    return out;
}

}  // namespace windhover::pkg::fileapi
