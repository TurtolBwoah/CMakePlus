// The interpreter of windhover.build scripts (docs/guide/scripting.md).
//
// A script builds the same tree of tables that windhover.toml describes, and the
// manifest parser then validates it, so both have the same keys, checks and
// messages. The one thing a script cannot know is the configuration and the
// compiler, because one manifest serves all of them: conditions on those stay
// symbolic (CfgExpr), and assignments under such an `if` become [[when]] blocks.
#include "script.hpp"

#include "script_ast.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/fp/glob.hpp>
#include <windhover/fp/path.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <variant>

namespace windhover::manifest {

namespace script {
namespace {

namespace fs = std::filesystem;

// Nested evaluations; with a few hundred bytes to a few KiB of stack each.
constexpr int kMaxDepth = 600;
constexpr int kMaxNest = 64;  // lists and dicts within each other

struct List;
struct Table;
struct Scope;
using ListPtr = std::shared_ptr<List>;
using TablePtr = std::shared_ptr<Table>;

struct Function {
    const Node* node;
    std::shared_ptr<Scope> scope;  // where it was defined
};

// `config` and `compiler`: comparing one gives a CfgExpr on this cfg key.
struct ConfigValue {
    std::string_view name, cfgKey;
};

struct Value {
    std::variant<std::monostate, bool, std::int64_t, std::string, ListPtr, TablePtr, std::shared_ptr<Function>,
                 std::shared_ptr<CfgExpr>, ConfigValue>
        v;
    Pos pos;  // where it was written, for the manifest parser's diagnostics

    template <class T>
    const T* as() const { return std::get_if<T>(&v); }
    template <class T>
    T* as() { return std::get_if<T>(&v); }
    bool isNull() const { return v.index() == 0; }
};

struct List {
    std::vector<Value> items;  // never changed while shared, so lists behave like values
    int nest = 1;
};

struct Table {
    // Which part of the manifest it is: assignments under a symbolic
    // condition are possible in a target and in its public/private/interface.
    enum class Role : std::uint8_t { Plain, Root, Targets, Target, Usage };
    bool inManifest = false;  // reachable from the root: one string is enough for its lists (kListKeys)
    std::string name;         // Target
    struct Entry {
        std::string key;
        Pos pos;
        Value value;
    };
    std::vector<Entry> entries;  // in the order they were set
    std::unordered_map<std::string, std::size_t> index;
    Pos pos;
    Role role = Role::Plain;
    std::weak_ptr<Table> target;      // Usage: the target it belongs to
    std::string prefix;               // Usage: "public."
    std::set<std::string> conditional;  // Target: keys that a [[when]] block sets, e.g. "public.defines"
    int conditionDepth = 0;           // symbolic ifs around its creation
    int nest = 1;

    Value* find(const std::string& key) {
        const auto it = index.find(key);
        return it == index.end() ? nullptr : &entries[it->second].value;
    }
    void set(const std::string& key, Pos p, Value v) {
        if (const auto it = index.find(key); it != index.end()) {
            entries[it->second].value = std::move(v);
            entries[it->second].pos = p;
            return;
        }
        index.emplace(key, entries.size());
        entries.push_back({key, p, std::move(v)});
    }
    void erase(const std::string& key) {
        const auto it = index.find(key);
        if (it == index.end()) return;
        entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(it->second));
        index.clear();
        for (std::size_t i = 0; i < entries.size(); ++i) index.emplace(entries[i].key, i);
    }
};

struct Scope {
    std::map<std::string, Value, std::less<>> vars;
    std::shared_ptr<Scope> parent;
    TablePtr table;  // a `{ ... }` that configures something: plain names are its keys
    bool function = false;  // of a call: variables that the function creates live here
    int conditionDepth = 0;
};
using ScopePtr = std::shared_ptr<Scope>;

struct Arguments {
    std::vector<Value> positional;
    struct Named {
        std::string name;
        Pos pos;
        Value value;
    };
    std::vector<Named> named;
};

enum class Flow : std::uint8_t { Normal, Break, Continue, Return };

std::string_view typeName(const Value& v) {
    static constexpr std::array<std::string_view, 9> kNames{"null",     "a boolean", "a number",       "a string",      "a list",
                                                            "a table", "a function", "a condition on the configuration",
                                                            "the configuration"};
    return kNames[v.v.index()];
}

// The keys whose value is a list of strings (kept in step with the schema by schema_test.py).
constexpr auto kListKeys = std::to_array<std::string_view>({
    "args", "binary_sources", "check_functions", "check_headers", "check_libraries", "compile_options", "default_members",
    "defines", "deps", "exclude", "extra_inputs", "features", "find", "flags", "for_each", "includes", "inputs", "labels",
    "languages", "libs", "link_libraries", "link_options", "members", "options", "outputs", "packages", "pkg_config", "prefer",
    "public_deps", "public_packages", "runner", "sources", "targets", "unity_exclude"});

bool isUsageName(std::string_view key) { return key == "public" || key == "private" || key == "interface"; }

CfgExpr allOf(const CfgExpr& a, const CfgExpr& b) {
    CfgExpr e;
    e.kind = CfgExpr::Kind::All;
    for (const auto* x : {&a, &b}) {
        if (x->kind == CfgExpr::Kind::All) e.children.insert(e.children.end(), x->children.begin(), x->children.end());
        else e.children.push_back(*x);
    }
    if (e.children.size() == 1) return CfgExpr(e.children.front());
    return e;
}
CfgExpr anyOf(CfgExpr a, CfgExpr b) {
    CfgExpr e;
    e.kind = CfgExpr::Kind::Any;
    e.children.push_back(std::move(a));
    e.children.push_back(std::move(b));
    return e;
}
CfgExpr negate(const CfgExpr& a) {
    if (a.kind == CfgExpr::Kind::Not) return CfgExpr(a.children.front());
    CfgExpr e;
    e.kind = CfgExpr::Kind::Not;
    e.children.push_back(a);
    return e;
}

// ---- TOML text of a value

std::string tomlString(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') (out += '\\') += c;
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) out += std::format("\\u{:04X}", static_cast<unsigned>(c));
        else out += c;
    }
    return out + '"';
}

std::string tomlKey(const std::string& k) {
    const bool bare = !k.empty() && std::ranges::all_of(k, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
    return bare ? k : tomlString(k);
}

std::string inlineToml(const Value& v) {
    if (const auto* b = v.as<bool>()) return *b ? "true" : "false";
    if (const auto* i = v.as<std::int64_t>()) return std::to_string(*i);
    if (const auto* s = v.as<std::string>()) return tomlString(*s);
    std::string out;
    if (const auto* l = v.as<ListPtr>()) {
        for (const auto& x : (*l)->items) out += (out.empty() ? "" : ", ") + inlineToml(x);
        return "[" + out + "]";
    }
    for (const auto& e : (*v.as<TablePtr>())->entries) out += (out.empty() ? " " : ", ") + tomlKey(e.key) + " = " + inlineToml(e.value);
    return "{" + out + (out.empty() ? "}" : " }");
}

bool isTableList(const Value& v) {
    const auto* l = v.as<ListPtr>();
    return l && !(*l)->items.empty() && std::ranges::all_of((*l)->items, [](const Value& x) { return x.as<TablePtr>() != nullptr; });
}

void writeToml(const Table& t, const std::string& path, std::string& out) {
    for (const auto& e : t.entries)
        if (!e.value.as<TablePtr>() && !isTableList(e.value)) out += tomlKey(e.key) + " = " + inlineToml(e.value) + "\n";
    for (const auto& e : t.entries) {
        const std::string sub = (path.empty() ? "" : path + ".") + tomlKey(e.key);
        if (const auto* table = e.value.as<TablePtr>()) {
            // [target] alone, above its [target.x] tables, says nothing.
            const bool onlyTables = !(*table)->entries.empty() &&
                                    std::ranges::all_of((*table)->entries, [](const auto& x) { return x.value.template as<TablePtr>() != nullptr; });
            if (!onlyTables) out += "\n[" + sub + "]\n";
            writeToml(**table, sub, out);
        } else if (isTableList(e.value)) {
            for (const auto& x : (*e.value.as<ListPtr>())->items) {
                out += "\n[[" + sub + "]]\n";
                writeToml(**x.as<TablePtr>(), sub, out);
            }
        }
    }
}

// ---- the interpreter

class Interpreter {
public:
    Interpreter(fs::path dir, const ScriptInputs& in, std::vector<LoadedFile>& files) : dir_(std::move(dir)), in_(in), loaded_(files) {
#if defined(_WIN32)
        os_ = "windows";
#elif defined(__APPLE__)
        os_ = "macos";
#else
        os_ = "linux";
#endif
#if defined(_M_ARM64) || defined(__aarch64__)
        arch_ = "aarch64";
#else
        arch_ = "x86_64";
#endif
        if (!in.os.empty()) os_ = in.os;
        if (!in.arch.empty()) arch_ = in.arch;
    }
    ~Interpreter() {
        // A function and the scope it lives in refer to each other.
        for (const auto& s : functionScopes_) s->vars.clear();
    }
    Interpreter(const Interpreter&) = delete;
    Interpreter& operator=(const Interpreter&) = delete;

    ScriptResult run(const std::string& display, const toml::table* base) {
        root_ = std::make_shared<Table>();
        root_->role = Table::Role::Root;
        root_->inManifest = true;
        if (base) {
            const auto file = addFile(std::string(manifestName(dir_)), {});
            files_[file].display = base->source().path ? *base->source().path : files_[file].display;
            const Value v = fromToml(*base, file, 0);
            for (auto& e : (*v.as<TablePtr>())->entries) {
                adopt(*root_, e.key, e.value);
                root_->set(e.key, e.pos, e.value);
            }
        }
        global_ = std::make_shared<Scope>();
        global_->table = root_;
        scope_ = global_;
        included_.insert(display);
        runFile(dir_ / scriptName(dir_), display, {});
        if (const TablePtr p = childTable(root_, "project", {}); !p->find("name")) p->set("name", {}, make(nameOfFolder(dir_), {}));
        if (!root_->find("format")) root_->set("format", {}, make(std::int64_t{1}, {}));
        ScriptResult r;
        r.root = toTable(*root_);
        writeToml(*root_, "", r.toml);
        r.options = std::move(options_);
        return r;
    }

private:
    struct File {
        std::string display;
        fs::path path;
        std::shared_ptr<const std::string> tomlPath;  // `display`, for toml::source_region
    };

    // ---- errors

    diag::SourceLoc loc(Pos p) const {
        if (p.line == 0) return {};
        return {files_[p.file].display, p.line, p.col, p.len};
    }
    [[noreturn]] void fail(Pos p, std::string message, std::string help = {}, std::string code = "E0902") const {
        diag::Error e = diag::makeError(std::move(code), std::move(message));
        if (const auto l = loc(p); l.valid()) e.loc = l;
        if (!help.empty()) e.help.push_back(std::move(help));
        throw ScriptError{std::move(e)};
    }
    [[noreturn]] void failConditional(Pos p, std::string message, std::string help = {}) const {
        fail(p, std::move(message),
             help.empty() ? "one script describes every configuration and compiler; use an `if` inside a target to change its settings" : std::move(help),
             "E0904");
    }
    void spend(std::size_t n, Pos p) {
        steps_ += n;
        if (steps_ > in_.maxSteps) fail(p, "the script runs for too long", "is there a loop that never ends?", "E0905");
    }
    struct Depth {
        Depth(Interpreter& i, Pos p) : i_(i) {
            if (++i_.depth_ > kMaxDepth) {
                --i_.depth_;  // no destructor runs for this one
                i_.fail(p, "too many calls within each other", "does a function call itself without an end?", "E0905");
            }
        }
        ~Depth() { --i_.depth_; }
        Depth(const Depth&) = delete;
        Depth& operator=(const Depth&) = delete;
        Interpreter& i_;
    };

    // ---- files

    std::uint32_t addFile(std::string display, fs::path path) {
        files_.push_back({display, std::move(path), nullptr});
        return static_cast<std::uint32_t>(files_.size() - 1);
    }

    // Runs a script file in the global scope.
    void runFile(const fs::path& path, const std::string& display, Pos from) {
        auto text = platform::readFile(path);
        if (!text) fail(from, text.error().message, {}, "E0906");
        loaded_.push_back({display, *text});
        const auto file = addFile(display, path);
        scripts_.push_back(parseScript(*text, file, display));
        const ScopePtr outer = std::exchange(scope_, global_);
        const Flow flow = statements(*scripts_.back());
        scope_ = outer;
        if (flow == Flow::Break || flow == Flow::Continue) fail(stopped_, "'break' and 'continue' only work in a loop");
    }

    // ---- values

    Value make(auto v, Pos p) const { return Value{std::move(v), p}; }
    Value list(std::vector<Value> items, Pos p) {
        auto l = std::make_shared<List>();
        spend(items.size(), p);
        for (const auto& x : items) l->nest = std::max(l->nest, nestOf(x) + 1);
        if (l->nest > kMaxNest) fail(p, "lists and dicts are nested too deeply", {}, "E0905");
        l->items = std::move(items);
        return Value{std::move(l), p};
    }
    static int nestOf(const Value& v) {
        if (const auto* l = v.as<ListPtr>()) return (*l)->nest;
        if (const auto* t = v.as<TablePtr>()) return (*t)->nest;
        return 0;
    }
    TablePtr newTable(Pos p) const {
        auto t = std::make_shared<Table>();
        t->pos = p;
        t->conditionDepth = conditionDepth_;
        return t;
    }

    // A dict stored in a table is copied, so that two targets never share one.
    Value copied(const Value& v, int depth = 1) {
        if (depth > kMaxNest) fail(v.pos, "lists and dicts are nested too deeply", {}, "E0905");
        if (const auto* t = v.as<TablePtr>()) {
            spend((*t)->entries.size() + 1, v.pos);
            auto c = newTable((*t)->pos);
            for (const auto& e : (*t)->entries) {
                Value x = copied(e.value, depth + 1);
                c->nest = std::max(c->nest, nestOf(x) + 1);
                c->set(e.key, e.pos, std::move(x));
            }
            return Value{std::move(c), v.pos};
        }
        if (const auto* l = v.as<ListPtr>(); l && std::ranges::any_of((*l)->items, [](const Value& x) { return x.as<TablePtr>() || x.as<ListPtr>(); })) {
            std::vector<Value> items;
            for (const auto& x : (*l)->items) items.push_back(copied(x, depth + 1));
            return list(std::move(items), v.pos);
        }
        return v;
    }

    // "x" for a list of strings means ["x"], and a target among dependencies its name.
    Value listed(const Table& t, const std::string& key, Value v) {
        if (!t.inManifest || t.role == Table::Role::Root || &t == dependencies() || std::ranges::find(kListKeys, key) == kListKeys.end()) return v;
        const auto named = [&](const Value& x) {
            const auto* target = x.as<TablePtr>();
            return target && (*target)->role == Table::Role::Target && (key == "deps" || key == "public_deps") ? make((*target)->name, x.pos) : x;
        };
        if (const auto* l = v.as<ListPtr>()) {
            if (std::ranges::none_of((*l)->items, [](const Value& x) { return x.as<TablePtr>() != nullptr; })) return v;
            std::vector<Value> items;
            for (const auto& x : (*l)->items) items.push_back(named(x));
            return list(std::move(items), v.pos);
        }
        v = named(v);
        return v.as<std::string>() ? list({v}, v.pos) : v;
    }
    // A package can have the name of a list key: dependencies.args = "*".
    const Table* dependencies() const {
        const Value* v = root_->find("dependencies");
        const auto* t = v ? v->as<TablePtr>() : nullptr;
        return t ? t->get() : nullptr;
    }

    // Gives a table the role that its place in the manifest has.
    void adopt(const Table& parent, const std::string& key, const Value& v) {
        if (const auto* l = v.as<ListPtr>(); l && parent.inManifest)
            for (const auto& x : (*l)->items) adopt(parent, key, x);
        const auto* t = v.as<TablePtr>();
        if (!t) return;
        Table& child = **t;
        if (parent.inManifest && !child.inManifest && !key.starts_with("x-")) {
            child.inManifest = true;
            const bool packages = parent.role == Table::Role::Root && key == "dependencies";
            for (auto& e : child.entries) {
                adopt(child, e.key, e.value);
                if (!packages) e.value = listed(child, e.key, std::move(e.value));
            }
        }
        if (parent.role == Table::Role::Root && key == "target") {
            child.role = Table::Role::Targets;
            for (const auto& e : child.entries) adopt(child, e.key, e.value);
        } else if (parent.role == Table::Role::Targets) {
            child.role = Table::Role::Target;
            child.name = key;
            for (const auto& e : child.entries) {
                if (isUsageName(e.key)) adoptUsage(*t, e.key, e.value);
                if (e.key == "when") noteConditional(child, e.value);
            }
        }
    }
    static void adoptUsage(const TablePtr& target, const std::string& key, const Value& v) {
        const auto* t = v.as<TablePtr>();
        if (!t) return;
        (*t)->role = Table::Role::Usage;
        (*t)->target = target;
        (*t)->prefix = key + ".";
    }
    // The keys that the [[when]] blocks of a windhover.toml set.
    static void noteConditional(Table& target, const Value& whens) {
        const auto* l = whens.as<ListPtr>();
        if (!l) return;
        const auto plain = [](std::string k) { return k.starts_with('=') ? k.substr(1) : k; };
        for (const auto& w : (*l)->items) {
            const auto* t = w.as<TablePtr>();
            if (!t) continue;
            for (const auto& e : (*t)->entries) {
                if (const auto* sub = e.value.as<TablePtr>())
                    for (const auto& x : (*sub)->entries) target.conditional.insert(e.key + "." + plain(x.key));
                else target.conditional.insert(plain(e.key));
            }
        }
    }

    // ---- TOML in and out

    Value fromToml(const toml::node& n, std::uint32_t file, int depth) {
        const auto& r = n.source();
        const Pos p{file, static_cast<std::uint32_t>(r.begin.line), static_cast<std::uint32_t>(r.begin.column),
                    r.begin.line == r.end.line && r.end.column > r.begin.column ? static_cast<std::uint32_t>(r.end.column - r.begin.column) : 0};
        if (depth > kMaxNest) fail(p, "lists and tables are nested too deeply", {}, "E0905");
        if (const auto* s = n.as_string()) return make(s->get(), p);
        if (const auto* i = n.as_integer()) return make(i->get(), p);
        if (const auto* b = n.as_boolean()) return make(b->get(), p);
        if (const auto* a = n.as_array()) {
            std::vector<Value> items;
            for (const auto& x : *a) items.push_back(fromToml(x, file, depth + 1));
            return list(std::move(items), p);
        }
        if (const auto* t = n.as_table()) {
            auto out = newTable(p);
            std::vector<std::pair<const toml::key*, const toml::node*>> sorted;
            for (auto&& [k, x] : *t) sorted.emplace_back(&k, &x);
            std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.first->source().begin < b.first->source().begin; });
            for (const auto& [k, x] : sorted) {
                const auto& at = k->source().begin;
                Value v = fromToml(*x, file, depth + 1);
                out->nest = std::max(out->nest, nestOf(v) + 1);
                out->set(std::string(k->str()), {file, static_cast<std::uint32_t>(at.line), static_cast<std::uint32_t>(at.column), static_cast<std::uint32_t>(k->str().size())}, std::move(v));
            }
            return Value{std::move(out), p};
        }
        fail(p, "a script cannot use TOML dates and numbers with a fraction", "write the value as a string");
    }

    toml::source_region region(Pos p) {
        toml::source_region r;
        if (p.line == 0) return r;
        auto& file = files_[p.file];
        if (!file.tomlPath) file.tomlPath = std::make_shared<const std::string>(file.display);
        r.begin = {p.line, p.col};
        r.end = {p.line, p.col + p.len};
        r.path = file.tomlPath;
        return r;
    }
    // toml++ has no setter for the source of a node it did not parse.
    void place(toml::node& n, Pos p) { const_cast<toml::source_region&>(n.source()) = region(p); }

    template <class Insert>
    void convert(const Value& v, std::string_view key, const Insert& insert) {
        if (const auto* b = v.as<bool>()) return place(insert(*b), v.pos);
        if (const auto* i = v.as<std::int64_t>()) return place(insert(*i), v.pos);
        if (const auto* s = v.as<std::string>()) return place(insert(*s), v.pos);
        if (const auto* t = v.as<TablePtr>()) return place(insert(toTable(**t)), (*t)->pos);
        if (const auto* l = v.as<ListPtr>()) return place(insert(toArray(**l, key)), v.pos);
        if (v.as<std::shared_ptr<CfgExpr>>() || v.as<ConfigValue>())
            failConditional(v.pos, std::format("'{}' cannot be {}", key, typeName(v)));
        fail(v.pos, std::format("'{}' cannot be {}", key, v.isNull() ? "a list with null in it" : typeName(v)));
    }

    toml::array toArray(const List& l, std::string_view key) {
        toml::array out;
        for (const auto& x : l.items)
            convert(x, key, [&](auto&& item) -> toml::node& {
                out.push_back(std::forward<decltype(item)>(item));
                return out.back();
            });
        return out;
    }

    toml::table toTable(const Table& t) {
        toml::table out;
        for (const auto& e : t.entries) {
            auto r = region(e.pos);
            r.end = {0, ++keyCount_};
            convert(e.value, e.key, [&](auto&& item) -> toml::node& {
                return out.insert_or_assign(toml::key(e.key, r), std::forward<decltype(item)>(item)).first->second;
            });
        }
        return out;
    }

    // ---- names

    static constexpr std::array<std::string_view, 14> kConstants{"os",   "arch",  "windows", "linux",    "macos",            "ios",  "android",
                                                                 "apple", "wasm", "unix",    "config", "compiler", "debug_assertions", "this"};

    static bool isConstant(std::string_view n) {
        return std::ranges::find(kConstants, n) != kConstants.end();
    }

    std::optional<Value> constant(std::string_view n, Pos p) const {
        if (n == "os") return make(os_, p);
        if (n == "arch") return make(arch_, p);
        if (n == "config") return make(ConfigValue{"config", "config"}, p);
        if (n == "compiler") return make(ConfigValue{"compiler", "toolchain"}, p);
        if (n == "this") return Value{innermostTable(), p};
        if (!isConstant(n)) return std::nullopt;
        CfgExpr e;
        e.kind = CfgExpr::Kind::Flag;
        e.key = n;
        CfgContext system;
        system.os = os_;
        system.arch = arch_;
        if (n != "debug_assertions") return make(evalCfg(e, system), p);
        return make(std::make_shared<CfgExpr>(std::move(e)), p);
    }

    TablePtr innermostTable() const {
        for (const Scope* s = scope_.get(); s; s = s->parent.get())
            if (s->table) return s->table;
        return root_;
    }

    Value* findVariable(std::string_view name, const Scope** where = nullptr) const {
        for (Scope* s = scope_.get(); s; s = s->parent.get())
            if (const auto it = s->vars.find(name); it != s->vars.end()) {
                if (where) *where = s;
                return &it->second;
            }
        return nullptr;
    }

    void declare(Scope& s, const std::string& name, Pos p, Value v) const {
        if (isConstant(name)) fail(p, std::format("'{}' is built in; choose another name", name));
        s.vars.insert_or_assign(name, std::move(v));
    }

    Value readName(const std::string& name, Pos p) const {
        if (auto c = constant(name, p)) return *c;
        for (const Scope* s = scope_.get(); s; s = s->parent.get()) {
            if (const auto it = s->vars.find(name); it != s->vars.end()) return it->second;
            if (s->table && (s->table->find(name) || dependsOnConfig(*s->table, name))) return readKey(*s->table, name, p);
        }
        std::vector<std::string> known(kConstants.begin(), kConstants.end());
        for (const Scope* s = scope_.get(); s; s = s->parent.get())
            for (const auto& [k, v] : s->vars) known.push_back(k);
        std::string help;
        if (builtins().contains(name)) help = std::format("'{}' is a function: {}(...)", name, name);
        else if (auto s = diag::didYouMean(name, known)) help = std::format("did you mean '{}'?", *s);
        else help = std::format("create it first: {} = ...", name);
        fail(p, std::format("'{}' has no value", name), help);
    }

    // ---- keys of tables

    // The target whose [[when]] blocks hold the table's conditional settings, or null.
    static TablePtr targetOf(const TablePtr& t) {
        return t->role == Table::Role::Target ? t : t->role == Table::Role::Usage ? t->target.lock() : nullptr;
    }
    static bool dependsOnConfig(const Table& t, const std::string& key) {
        if (t.role == Table::Role::Target) return t.conditional.contains(key);
        const auto target = t.role == Table::Role::Usage ? t.target.lock() : nullptr;
        return target && target->conditional.contains(t.prefix + key);
    }

    Value readKey(Table& t, const std::string& key, Pos p) const {
        if (dependsOnConfig(t, key))
            failConditional(p, std::format("'{}' depends on the configuration here, so the script cannot read it", key),
                            "read it before the `if`, or build the value in a variable first");
        const Value* v = t.find(key);
        if (!v) {
            std::vector<std::string> known;
            for (const auto& e : t.entries) known.push_back(e.key);
            const auto s = diag::didYouMean(key, known);
            fail(p, std::format("there is no key '{}'", key), s ? std::format("did you mean '{}'?", *s) : "get(dict, key, default) gives a default instead");
        }
        return *v;
    }

    void checkKey(const Table& t, const std::string& key, Pos p) const {
        if (t.role == Table::Role::Root && !key.starts_with("x-") && std::ranges::find(rootKeys(), key) == rootKeys().end()) {
            const auto s = diag::didYouMean(key, rootKeys());
            const std::string create = std::format("to create a variable, write: let {} = ...", key);
            fail(p, std::format("'{}' is neither a variable nor a key of the manifest", key), s ? std::format("did you mean '{}'? {}", *s, create) : create);
        }
        if (t.role == Table::Role::Target && findVariable(key) && std::ranges::find(targetKeys(), key) == targetKeys().end())
            fail(p, std::format("inside the block of a target, '{}' is a setting of the target, and there is none of that name", key),
                 std::format("the variable '{}' outside cannot be changed from here", key));
        if (t.role == Table::Role::Target && key == "when")
            fail(p, "a script has no 'when' blocks", "write an `if`, for example: if config == \"release\" { ... }");
    }

    void store(const TablePtr& t, const std::string& key, Pos p, Value v) {
        if (v.isNull()) return t->erase(key);
        adopt(*t, key, v);
        if (t->role == Table::Role::Target && isUsageName(key)) adoptUsage(t, key, v);
        t->nest = std::max(t->nest, nestOf(v) + 1);
        t->set(key, p, std::move(v));
    }

    // The [[when]] block for the current condition: the last one if it has the
    // same condition, else a new one, so the blocks keep the script's order.
    TablePtr whenBlock(const TablePtr& target, Pos p) {
        CfgExpr always;
        always.kind = CfgExpr::Kind::All;
        const std::string cfg = toString(condition_ ? *condition_ : always);
        Value* whens = target->find("when");
        if (!whens) {
            target->set("when", p, list({}, p));
            whens = target->find("when");
        }
        auto* l = whens->as<ListPtr>();
        if (!l) fail(p, "'when' is not a list of tables");
        if (!(*l)->items.empty())
            if (const auto* last = (*l)->items.back().as<TablePtr>())
                if (const Value* c = (*last)->find("cfg"); c && c->as<std::string>() && *c->as<std::string>() == cfg) return *last;
        auto block = newTable(p);
        block->set("cfg", p, make(cfg, p));
        auto items = (*l)->items;
        spend(items.size(), p);
        items.push_back(Value{block, p});
        *whens = list(std::move(items), whens->pos);
        return block;
    }

    void assignKey(const TablePtr& t, const std::string& key, Pos keyPos, Op op, Value value, Pos opPos) {
        checkKey(*t, key, keyPos);
        value = listed(*t, key, std::move(value));
        const TablePtr target = targetOf(t);
        const bool usageTable = t->role == Table::Role::Target && isUsageName(key);
        if (target && usageTable && condition_ && value.as<TablePtr>()) {
            const TablePtr usage = childTable(t, key, keyPos);
            const auto entries = (*value.as<TablePtr>())->entries;
            for (const auto& e : entries) assignKey(usage, e.key, e.pos, op, e.value, opPos);
            return;
        }
        const bool conditional = condition_ || dependsOnConfig(*t, key);
        if (!target || !conditional) {
            if (condition_ && t->conditionDepth < conditionDepth_)
                failConditional(keyPos, std::format("'{}' cannot depend on the configuration or the compiler", key),
                                t->role == Table::Role::Root || t->role == Table::Role::Targets
                                    ? "" : "only settings of a target can; [configs.<name>] settings differ per configuration by themselves");
            if (op != Op::None) value = changed(t->find(key), key, op, std::move(value), opPos, keyPos);
            return store(t, key, keyPos, copied(value));
        }

        // Under a symbolic condition, or after one that set this key.
        const std::string full = t->prefix + key;
        if (value.isNull()) failConditional(value.pos, std::format("'{}' cannot be removed for some configurations only", key), "set it inside the `if` instead");
        if (op == Op::Sub) value = changed(readIfThere(*t, key, keyPos), key, op, std::move(value), opPos, keyPos);
        TablePtr block = whenBlock(target, keyPos);
        target->conditional.insert(full);
        if (t->role == Table::Role::Usage) {
            const std::string usage = t->prefix.substr(0, t->prefix.size() - 1);
            if (!block->find(usage)) block->set(usage, keyPos, Value{newTable(keyPos), keyPos});
            block = *block->find(usage)->as<TablePtr>();
        }
        value = copied(value);
        if (op == Op::Add) {
            const std::string replaced = "=" + key;
            const std::string& where = block->find(replaced) ? replaced : key;
            const Value* old = block->find(where);
            block->set(where, keyPos, append(old && old->as<ListPtr>() ? *old : list({}, value.pos), value));
        } else if (value.as<ListPtr>()) {
            block->erase(key);
            block->set("=" + key, keyPos, std::move(value));
        } else {
            block->set(key, keyPos, std::move(value));
        }
    }
    Value* readIfThere(Table& t, const std::string& key, Pos p) const {
        if (t.find(key) || dependsOnConfig(t, key)) (void)readKey(t, key, p);
        return t.find(key);
    }

    // `old += value` and `old -= value`.
    Value changed(const Value* old, const std::string& name, Op op, Value value, Pos opPos, Pos namePos) {
        if (!old) {
            const bool variable = findVariable(name) != nullptr;
            if (op == Op::Sub || value.as<std::int64_t>())
                fail(namePos, std::format("'{}' has no value yet", name),
                     variable ? std::format("inside this block '{}' is a setting, not the variable; use another name for one of them", name) : "");
            return value.as<ListPtr>() || value.as<TablePtr>() ? std::move(value) : list({value}, value.pos);
        }
        if (op == Op::Add && old->as<ListPtr>()) return append(*old, value);
        if (op == Op::Sub && old->as<ListPtr>() && !value.as<ListPtr>()) value = list({value}, value.pos);
        Value r = arithmetic(op, *old, value, opPos);
        r.pos = old->pos;
        return r;
    }
    Value append(const Value& old, const Value& more) {
        std::vector<Value> items = (*old.as<ListPtr>())->items;
        if (const auto* l = more.as<ListPtr>()) items.insert(items.end(), (*l)->items.begin(), (*l)->items.end());
        else items.push_back(more);
        return list(std::move(items), old.pos);
    }

    // The table at `key` of `t`, created if there is none.
    TablePtr childTable(const TablePtr& t, const std::string& key, Pos p) {
        if (Value* v = t->find(key)) {
            if (const auto* c = v->as<TablePtr>()) return *c;
            fail(p, std::format("'{}' is {}, not a table", key, typeName(*v)));
        }
        checkKey(*t, key, p);
        const bool usage = t->role == Table::Role::Target && isUsageName(key);
        if (condition_ && !usage && t->conditionDepth < conditionDepth_)
            failConditional(p, std::format("'{}' cannot depend on the configuration or the compiler", key));
        store(t, key, p, Value{newTable(p), p});
        return *t->find(key)->as<TablePtr>();
    }

    // The table that a path such as `configs.release` names, for changing it.
    TablePtr tableAt(const Node& n) {
        const Depth depth(*this, n.pos);
        if (n.kind == NodeKind::Name) {
            if (const Value* v = isConstant(n.text) ? nullptr : findVariable(n.text)) {
                if (const auto* t = v->as<TablePtr>()) return *t;
                fail(n.pos, std::format("'{}' is {}, not a table", n.text, typeName(*v)));
            }
            if (n.text != "this") return childTable(innermostTable(), n.text, n.pos);
        }
        if (n.kind == NodeKind::Member) return childTable(tableAt(*n.kids[0]), n.text, n.pos);
        if (n.kind == NodeKind::Index) {
            const TablePtr t = tableAt(*n.kids[0]);
            return childTable(t, text(eval(*n.kids[1]), "a key"), n.kids[1]->pos);
        }
        const Value v = eval(n);
        if (const auto* t = v.as<TablePtr>()) return *t;
        fail(n.pos, std::format("this is {}, not a table", typeName(v)));
    }

    // ---- statements

    Flow statements(const Node& body) {
        for (const auto& s : body.kids)
            if (const Flow f = statement(*s); f != Flow::Normal) return f;
        return Flow::Normal;
    }

    // Runs `body` in a scope of its own; with `table`, plain names are its keys.
    Flow inScope(const Node& body, TablePtr table = nullptr, const std::function<void(Scope&)>& prepare = {}) {
        const ScopePtr outer = scope_;
        scope_ = std::make_shared<Scope>();
        scope_->parent = outer;
        scope_->table = std::move(table);
        scope_->conditionDepth = conditionDepth_;
        if (prepare) prepare(*scope_);
        const Flow f = statements(body);
        scope_ = outer;
        return f;
    }

    Flow statement(const Node& n) {
        const Depth depth(*this, n.pos);
        spend(1, n.pos);
        switch (n.kind) {
            case NodeKind::Let: return let(n);
            case NodeKind::Fn: return define(n);
            case NodeKind::If: return ifStatement(n);
            case NodeKind::For: return forStatement(n);
            case NodeKind::While: return whileStatement(n);
            case NodeKind::Return:
                result_ = n.kids.empty() ? Value{{}, n.pos} : eval(*n.kids[0]);
                stopped_ = n.pos;
                return Flow::Return;
            case NodeKind::Break: stopped_ = n.pos; return Flow::Break;
            case NodeKind::Continue: stopped_ = n.pos; return Flow::Continue;
            case NodeKind::Assign: return assign(n);
            case NodeKind::Configure: return configure(n);
            default: (void)eval(n); return Flow::Normal;
        }
    }

    Flow let(const Node& n) {
        Value v = eval(*n.kids[0]);
        if (scope_->vars.contains(n.text)) fail(n.pos, std::format("'{}' already exists here", n.text), std::format("to change it, write: {} = ...", n.text));
        declare(*scope_, n.text, n.pos, std::move(v));
        return Flow::Normal;
    }

    Flow define(const Node& n) {
        if (builtins().contains(n.text)) fail(n.pos, std::format("'{}' is a built-in function; choose another name", n.text));
        if (scope_->vars.contains(n.text)) fail(n.pos, std::format("'{}' already exists here", n.text));
        functionScopes_.push_back(scope_);
        declare(*scope_, n.text, n.pos, make(std::make_shared<Function>(Function{&n, scope_}), n.pos));
        return Flow::Normal;
    }

    // `name = value` outside of every block: a key of the manifest, or a new variable of
    // the function or the script. A table with almost the name of a key is a typing mistake.
    static bool createsVariable(const Table& t, const std::string& name, const Value& v) {
        return t.role == Table::Role::Root && !name.starts_with("x-") && std::ranges::find(rootKeys(), name) == rootKeys().end() &&
               !(v.as<TablePtr>() && (*v.as<TablePtr>())->role == Table::Role::Plain && diag::didYouMean(name, rootKeys()));
    }

    Flow assign(const Node& n) {
        const Node& to = *n.kids[0];
        if (to.kind == NodeKind::Name) {
            if (isConstant(to.text)) fail(to.pos, std::format("'{}' is built in and cannot be changed", to.text));
            // The nearest scope that has the variable or is a table decides.
            for (Scope* s = scope_.get(); s; s = s->parent.get()) {
                if (s->vars.contains(to.text)) {
                    Value v = eval(*n.kids[1]);
                    if (s->conditionDepth < conditionDepth_)
                        failConditional(to.pos, std::format("the variable '{}' cannot depend on the configuration or the compiler", to.text));
                    Value& slot = s->vars.find(to.text)->second;
                    if (n.op == Op::None) {
                        slot = std::move(v);
                    } else if (auto* l = slot.as<ListPtr>(); l && n.op == Op::Add && l->use_count() == 1 && nestOf(v) < 2) {
                        // The same as below, without copying the list each time around a loop.
                        const auto* more = v.as<ListPtr>();
                        spend(more ? (*more)->items.size() : 1, n.pos);
                        if (more) (*l)->items.insert((*l)->items.end(), (*more)->items.begin(), (*more)->items.end());
                        else (*l)->items.push_back(std::move(v));
                        if (!more) (*l)->nest = std::max((*l)->nest, nestOf((*l)->items.back()) + 1);
                    } else {
                        slot = changed(&slot, to.text, n.op, std::move(v), n.pos, to.pos);
                    }
                    return Flow::Normal;
                }
                if (s->table) {
                    const TablePtr t = s->table;
                    Value v = eval(*n.kids[1]);
                    if (n.op == Op::None && createsVariable(*t, to.text, v)) {
                        Scope* home = scope_.get();
                        while (home->parent && !home->function) home = home->parent.get();
                        if (home->conditionDepth < conditionDepth_)
                            failConditional(to.pos, std::format("the variable '{}' cannot depend on the configuration or the compiler", to.text));
                        declare(*home, to.text, to.pos, std::move(v));
                        return Flow::Normal;
                    }
                    assignKey(t, to.text, to.pos, n.op, std::move(v), n.pos);
                    return Flow::Normal;
                }
            }
        }
        if (to.kind == NodeKind::Index) {
            const TablePtr t = tableAt(*to.kids[0]);
            const std::string key = text(eval(*to.kids[1]), "a key");
            assignKey(t, key, to.kids[1]->pos, n.op, eval(*n.kids[1]), n.pos);
        } else {
            const TablePtr t = tableAt(*to.kids[0]);
            assignKey(t, to.text, to.pos, n.op, eval(*n.kids[1]), n.pos);
        }
        return Flow::Normal;
    }

    // `place { ... }`
    Flow configure(const Node& n) {
        const Node& to = *n.kids[0];
        // Each `generate { ... }` of a target adds a step.
        if (to.kind != NodeKind::Index && (to.text == "generate" || to.text == "configure")) {
            const TablePtr owner = to.kind == NodeKind::Name ? innermostTable() : tableAt(*to.kids[0]);
            if (owner->role == Table::Role::Target) {
                const TablePtr step = newTable(to.pos);
                step->inManifest = true;
                const Flow f = inScope(*n.kids[1], step);
                assignKey(owner, to.text, to.pos, Op::Add, list({Value{step, to.pos}}, to.pos), to.pos);
                return f;
            }
        }
        return inScope(*n.kids[1], tableAt(to));
    }

    // A condition is known now, or depends on the configuration.
    std::variant<bool, CfgExpr> condition(const Node& n) { return condition(eval(n), n.pos); }
    std::variant<bool, CfgExpr> condition(const Value& v, Pos p) const {
        if (const auto* b = v.as<bool>()) return *b;
        if (const auto* c = v.as<std::shared_ptr<CfgExpr>>()) return **c;
        std::string help;
        if (v.as<ListPtr>()) help = "to test for an empty list, write: len(list) > 0";
        if (v.as<std::string>()) help = "to test for an empty string, write: text != \"\"";
        if (v.isNull()) help = "to test for null, write: value != null";
        if (v.as<ConfigValue>()) help = std::format("compare it: {} == \"...\"", v.as<ConfigValue>()->name);
        fail(p, std::format("a condition must be true or false, not {}", typeName(v)), help);
    }
    bool knownCondition(const Node& n, std::string_view what) {
        const auto c = condition(n);
        if (const bool* b = std::get_if<bool>(&c)) return *b;
        failConditional(n.pos, std::format("{} cannot depend on the configuration or the compiler", what));
    }

    Flow underCondition(const CfgExpr& c, const Node& body) {
        const auto outer = condition_;
        condition_ = outer ? allOf(*outer, c) : c;
        ++conditionDepth_;
        const Flow f = inScope(body);
        --conditionDepth_;
        condition_ = outer;
        if (f != Flow::Normal) failConditional(stopped_, "whether the script leaves here cannot depend on the configuration or the compiler");
        return f;
    }

    Flow ifStatement(const Node& n) {
        std::optional<CfgExpr> none;  // no branch so far was taken
        for (std::size_t i = 0; i < n.kids.size(); i += 2) {
            const bool isElse = i + 1 == n.kids.size();
            const Node& body = *n.kids[isElse ? i : i + 1];
            std::variant<bool, CfgExpr> c = true;
            if (!isElse) c = condition(*n.kids[i]);
            if (const bool* known = std::get_if<bool>(&c)) {
                if (!*known) continue;
                return none ? underCondition(*none, body) : inScope(body);
            }
            const auto& cfg = std::get<CfgExpr>(c);
            (void)underCondition(none ? allOf(*none, cfg) : cfg, body);
            none = none ? allOf(*none, negate(cfg)) : negate(cfg);
        }
        return Flow::Normal;
    }

    // Calls `each` with the loop variables for every element until it returns false.
    void iterate(const Node& loop, const Value& over, const std::function<bool(const std::function<void(Scope&)>&)>& each) {
        const bool two = loop.names.size() == 2;
        const auto turn = [&](const Value& a, const Value& b) {
            return each([&](Scope& s) {
                declare(s, loop.names[0], loop.namePos[0], a);
                if (two) declare(s, loop.names[1], loop.namePos[1], b);
            });
        };
        if (const auto* l = over.as<ListPtr>()) {
            const ListPtr items = *l;  // the loop may change the variable
            for (std::size_t i = 0; i < items->items.size(); ++i) {
                const Value index = make(static_cast<std::int64_t>(i), over.pos);
                if (!(two ? turn(index, items->items[i]) : turn(items->items[i], {}))) return;
            }
        } else if (const auto* t = over.as<TablePtr>()) {
            const auto entries = (*t)->entries;
            for (const auto& e : entries)
                if (!turn(make(e.key, e.pos), e.value)) return;
        } else {
            fail(over.pos, std::format("a loop needs a list or a dict, not {}", typeName(over)), over.as<std::int64_t>() ? "use range(n)" : "");
        }
    }

    Flow forStatement(const Node& n) {
        Flow out = Flow::Normal;
        Value over = eval(*n.kids[0]);
        if (!over.as<ListPtr>() && !over.as<TablePtr>()) over.pos = n.kids[0]->pos;
        iterate(n, over, [&](const auto& prepare) {
            spend(1, n.pos);
            const Flow f = inScope(*n.kids[1], nullptr, prepare);
            if (f == Flow::Return) out = f;
            return f != Flow::Return && f != Flow::Break;
        });
        return out;
    }

    Flow whileStatement(const Node& n) {
        while (knownCondition(*n.kids[0], "a loop")) {
            spend(1, n.pos);
            const Flow f = inScope(*n.kids[1]);
            if (f == Flow::Return) return f;
            if (f == Flow::Break) break;
        }
        return Flow::Normal;
    }

    // ---- expressions

    Value eval(const Node& n) {
        const Depth depth(*this, n.pos);
        spend(1, n.pos);
        switch (n.kind) {
            case NodeKind::Null: return Value{{}, n.pos};
            case NodeKind::Bool: return make(n.number != 0, n.pos);
            case NodeKind::Int: return make(n.number, n.pos);
            case NodeKind::Str: return make(n.text, n.pos);
            case NodeKind::Name: return readName(n.text, n.pos);
            case NodeKind::Interpolate: return interpolate(n);
            case NodeKind::List: return listLiteral(n);
            case NodeKind::Comprehension: return comprehension(n);
            case NodeKind::Dict: return dictLiteral(n);
            case NodeKind::Unary: return unary(n);
            case NodeKind::Binary: return binary(n);
            case NodeKind::Ternary: return eval(*n.kids[knownCondition(*n.kids[0], "a `? :` value") ? 1 : 2]);
            case NodeKind::Call: return call(n);
            case NodeKind::CallBlock: return callBlock(n);
            case NodeKind::Member: return member(n);
            default: return index(n);
        }
    }

    Value interpolate(const Node& n) {
        std::string s;
        for (const auto& k : n.kids) {
            const Value v = eval(*k);
            if (const auto* x = v.as<std::string>()) s += *x;
            else s += scalarText(v, k->pos);
        }
        spend(s.size() / 16, n.pos);
        return make(std::move(s), n.pos);
    }
    std::string scalarText(const Value& v, Pos p) const {
        if (const auto* s = v.as<std::string>()) return *s;
        if (const auto* i = v.as<std::int64_t>()) return std::to_string(*i);
        if (const auto* b = v.as<bool>()) return *b ? "true" : "false";
        if (v.as<ConfigValue>())
            failConditional(p, std::format("the script does not know '{}': it describes every configuration", v.as<ConfigValue>()->name),
                            "use an `if` inside a target, or '${config}' (in single quotes) in the args of a generate step");
        if (v.as<std::shared_ptr<CfgExpr>>()) failConditional(p, "a condition on the configuration cannot become text");
        fail(p, std::format("{} cannot become text", typeName(v)), v.as<ListPtr>() ? "use join(list, separator)" : "");
    }

    Value listLiteral(const Node& n) {
        std::vector<Value> items;
        items.reserve(n.kids.size());
        for (const auto& k : n.kids) items.push_back(eval(*k));
        return list(std::move(items), n.pos);
    }

    Value comprehension(const Node& n) {
        std::vector<Value> items;
        const Value over = eval(*n.kids[1]);
        const ScopePtr outer = scope_;
        iterate(n, over, [&](const auto& prepare) {
            scope_ = std::make_shared<Scope>();
            scope_->parent = outer;
            scope_->conditionDepth = conditionDepth_;
            prepare(*scope_);
            if (n.kids.size() < 3 || knownCondition(*n.kids[2], "the elements of a list")) items.push_back(eval(*n.kids[0]));
            scope_ = outer;
            return true;
        });
        return list(std::move(items), n.pos);
    }

    Value dictLiteral(const Node& n) {
        auto t = newTable(n.pos);
        for (std::size_t i = 0; i < n.kids.size(); ++i) {
            Value v = eval(*n.kids[i]);
            t->nest = std::max(t->nest, nestOf(v) + 1);
            t->set(n.names[i], n.namePos[i], std::move(v));
        }
        if (t->nest > kMaxNest) fail(n.pos, "lists and dicts are nested too deeply", {}, "E0905");
        return Value{std::move(t), n.pos};
    }

    Value unary(const Node& n) {
        const Value v = eval(*n.kids[0]);
        if (n.op == Op::Not) {
            const auto c = condition(v, n.kids[0]->pos);
            if (const bool* b = std::get_if<bool>(&c)) return make(!*b, n.pos);
            return make(std::make_shared<CfgExpr>(negate(std::get<CfgExpr>(c))), n.pos);
        }
        return arithmetic(Op::Sub, make(std::int64_t{0}, n.pos), v, n.pos);
    }

    Value binary(const Node& n) {
        if (n.op == Op::And || n.op == Op::Or) {
            const bool stopsAt = n.op == Op::Or;
            const auto a = condition(*n.kids[0]);
            if (const bool* b = std::get_if<bool>(&a); b && *b == stopsAt) return make(stopsAt, n.pos);
            const auto c = condition(*n.kids[1]);
            const bool* known = std::get_if<bool>(&c);
            if (known && *known == stopsAt) return make(stopsAt, n.pos);
            if (known) return std::holds_alternative<bool>(a) ? make(!stopsAt, n.pos) : make(std::make_shared<CfgExpr>(std::get<CfgExpr>(a)), n.pos);
            const auto& right = std::get<CfgExpr>(c);
            if (std::holds_alternative<bool>(a)) return make(std::make_shared<CfgExpr>(right), n.pos);
            const auto& left = std::get<CfgExpr>(a);
            return make(std::make_shared<CfgExpr>(stopsAt ? anyOf(left, right) : allOf(left, right)), n.pos);
        }
        const Value a = eval(*n.kids[0]);
        const Value b = eval(*n.kids[1]);
        switch (n.op) {
            case Op::Eq: case Op::Ne: return equality(n, a, b);
            case Op::In: case Op::NotIn: return membership(n, a, b);
            case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: {
                const auto *x = a.as<std::int64_t>(), *y = b.as<std::int64_t>();
                if (!x || !y)
                    fail(n.pos, std::format("cannot order {} and {}", typeName(a), typeName(b)),
                         a.as<std::string>() && b.as<std::string>() ? "for versions, write: compare_versions(a, b) < 0" : "");
                return make(n.op == Op::Lt ? *x < *y : n.op == Op::Le ? *x <= *y : n.op == Op::Gt ? *x > *y : *x >= *y, n.pos);
            }
            default: return arithmetic(n.op, a, b, n.pos);
        }
    }

    CfgExpr configIs(const ConfigValue& c, const Value& v, Pos p) const {
        const auto* s = v.as<std::string>();
        if (!s) fail(p, std::format("'{}' can only be compared with a string, not {}", c.name, typeName(v)));
        if (s->find_first_of("\"\n") != std::string::npos) fail(v.pos, std::format("this cannot be the name of a {}", c.name));
        CfgExpr e;
        e.kind = CfgExpr::Kind::Equals;
        e.key = c.cfgKey;
        e.value = *s;
        return e;
    }
    Value conditional(CfgExpr e, bool negated, Pos p) const { return make(std::make_shared<CfgExpr>(negated ? negate(e) : std::move(e)), p); }

    Value equality(const Node& n, const Value& a, const Value& b) {
        const bool negated = n.op == Op::Ne;
        if (const auto* c = a.as<ConfigValue>()) return conditional(configIs(*c, b, n.pos), negated, n.pos);
        if (const auto* c = b.as<ConfigValue>()) return conditional(configIs(*c, a, n.pos), negated, n.pos);
        return make(equal(a, b, n.pos) != negated, n.pos);
    }
    bool equal(const Value& a, const Value& b, Pos p) {
        spend(1, p);
        if (a.isNull() || b.isNull()) return a.isNull() && b.isNull();
        if (a.as<std::shared_ptr<CfgExpr>>() || b.as<std::shared_ptr<CfgExpr>>())
            failConditional(p, "a condition on the configuration cannot be compared", "combine conditions with 'and', 'or' and 'not'");
        if (a.v.index() != b.v.index()) fail(p, std::format("cannot compare {} with {}", typeName(a), typeName(b)), "str(x) and int(x) convert between them");
        if (const auto* l = a.as<ListPtr>())
            return std::ranges::equal((*l)->items, (*b.as<ListPtr>())->items, [&](const Value& x, const Value& y) { return equal(x, y, p); });
        if (const auto* t = a.as<TablePtr>()) {
            Table& other = **b.as<TablePtr>();
            return (*t)->entries.size() == other.entries.size() && std::ranges::all_of((*t)->entries, [&](const auto& e) {
                const Value* v = other.find(e.key);
                return v && equal(e.value, *v, p);
            });
        }
        if (a.as<std::shared_ptr<Function>>()) return *a.as<std::shared_ptr<Function>>() == *b.as<std::shared_ptr<Function>>();
        if (const auto* s = a.as<std::string>()) return *s == *b.as<std::string>();
        if (const auto* i = a.as<std::int64_t>()) return *i == *b.as<std::int64_t>();
        return *a.as<bool>() == *b.as<bool>();
    }

    Value membership(const Node& n, const Value& a, const Value& b) {
        const bool negated = n.op == Op::NotIn;
        const auto* l = b.as<ListPtr>();
        if (const auto* c = a.as<ConfigValue>()) {
            if (!l) fail(n.pos, std::format("write: {} in [\"...\", \"...\"]", c->name));
            CfgExpr any;
            any.kind = CfgExpr::Kind::Any;
            for (const auto& x : (*l)->items) any.children.push_back(configIs(*c, x, n.pos));
            return conditional(std::move(any), negated, n.pos);
        }
        bool found = false;
        if (l) {
            // Elements of another type are not equal; that is no mistake here.
            found = std::ranges::any_of((*l)->items, [&](const Value& x) { return x.v.index() == a.v.index() && equal(a, x, n.pos); });
        } else if (const auto* t = b.as<TablePtr>()) {
            const std::string key = text(a, "a key");
            found = (*t)->find(key) || dependsOnConfig(**t, key);
        } else if (const auto* s = b.as<std::string>()) {
            found = s->find(text(a, "a string")) != std::string::npos;
        } else {
            fail(n.pos, std::format("'in' needs a list, a dict or a string on its right, not {}", typeName(b)));
        }
        return make(found != negated, n.pos);
    }

    Value arithmetic(Op op, const Value& a, const Value& b, Pos p) {
        const std::string_view sign = op == Op::Add ? "+" : op == Op::Sub ? "-" : op == Op::Mul ? "*" : op == Op::Div ? "/" : "%";
        if (const auto *x = a.as<std::int64_t>(), *y = b.as<std::int64_t>(); x && y) return make(calculate(op, *x, *y, p), p);
        if (op == Op::Add) {
            if (const auto *x = a.as<std::string>(), *y = b.as<std::string>(); x && y) {
                spend((x->size() + y->size()) / 16, p);
                return make(*x + *y, a.pos);
            }
            if (a.as<ListPtr>() && b.as<ListPtr>()) return append(a, b);
            if (const auto *x = a.as<TablePtr>(), *y = b.as<TablePtr>(); x && y) {
                Value merged = copied(a);
                Table& t = **merged.as<TablePtr>();
                for (const auto& e : (*y)->entries) {
                    Value v = copied(e.value);
                    t.nest = std::max(t.nest, nestOf(v) + 1);
                    t.set(e.key, e.pos, std::move(v));
                }
                return merged;
            }
        }
        if (op == Op::Sub && a.as<ListPtr>() && b.as<ListPtr>()) {
            std::vector<Value> items;
            for (const auto& x : (*a.as<ListPtr>())->items)
                if (std::ranges::none_of((*b.as<ListPtr>())->items, [&](const Value& y) { return x.v.index() == y.v.index() && equal(x, y, p); })) items.push_back(x);
            return list(std::move(items), a.pos);
        }
        std::string help;
        if (op == Op::Add && (a.as<std::string>() || b.as<std::string>())) help = "to put a value into text, write \"...${value}...\"";
        if (op == Op::Add && (a.as<ListPtr>() || b.as<ListPtr>())) help = "to add one element, write: list + [element]";
        if (a.as<ConfigValue>() || b.as<ConfigValue>()) failConditional(p, "the script does not know the configuration: it describes all of them");
        fail(p, std::format("cannot calculate {} {} {}", typeName(a), sign, typeName(b)), help);
    }

    std::int64_t calculate(Op op, std::int64_t a, std::int64_t b, Pos p) const {
        constexpr auto lo = std::numeric_limits<std::int64_t>::min(), hi = std::numeric_limits<std::int64_t>::max();
        bool overflow = false;
        switch (op) {
            case Op::Add: overflow = b > 0 ? a > hi - b : a < lo - b; break;
            case Op::Sub: overflow = b > 0 ? a < lo + b : a > hi + b; break;
            case Op::Mul:
                if (a != 0 && b != 0)
                    overflow = (a == -1 && b == lo) || (b == -1 && a == lo) ||
                               (a != -1 && b != -1 && (a > 0 ? (b > 0 ? a > hi / b : b < lo / a) : (b > 0 ? a < lo / b : a < hi / b)));
                break;
            default:
                if (b == 0) fail(p, "division by zero");
                overflow = a == lo && b == -1;
        }
        if (overflow) fail(p, "the number is too large");
        return op == Op::Add ? a + b : op == Op::Sub ? a - b : op == Op::Mul ? a * b : op == Op::Div ? a / b : a % b;
    }

    Value member(const Node& n) {
        const Value v = eval(*n.kids[0]);
        if (const auto* t = v.as<TablePtr>()) return readKey(**t, n.text, n.pos);
        fail(n.pos, std::format("{} has no key '{}'", typeName(v), n.text));
    }

    Value index(const Node& n) {
        const Value v = eval(*n.kids[0]);
        const Value k = eval(*n.kids[1]);
        if (const auto* t = v.as<TablePtr>()) return readKey(**t, text(k, "a key"), n.kids[1]->pos);
        const auto* l = v.as<ListPtr>();
        if (!l) fail(n.pos, std::format("{} has no elements", typeName(v)));
        const auto size = static_cast<std::int64_t>((*l)->items.size());
        const std::int64_t i = number(k, "a list index");
        if (i >= size || i < -size) fail(n.kids[1]->pos, std::format("there is no element {} in a list of {}", i, size));
        return (*l)->items[static_cast<std::size_t>(i < 0 ? i + size : i)];
    }

    // ---- calls

    Value call(const Node& n) {
        Arguments args;
        for (std::size_t i = 0; i < n.kids.size(); ++i) {
            Value v = eval(*n.kids[i]);
            if (n.names[i].empty()) args.positional.push_back(std::move(v));
            else args.named.push_back({n.names[i], n.namePos[i], std::move(v)});
        }
        if (const Value* v = findVariable(n.text))
            if (const auto* f = v->as<std::shared_ptr<Function>>()) return callFunction(n, *f, args);
        const auto it = builtins().find(n.text);
        if (it == builtins().end()) {
            if (const Value* v = findVariable(n.text)) fail(n.pos, std::format("'{}' is {}, not a function", n.text, typeName(*v)));
            std::vector<std::string> known;
            for (const auto& [k, b] : builtins()) known.emplace_back(k);
            for (const Scope* s = scope_.get(); s; s = s->parent.get())
                for (const auto& [k, v] : s->vars)
                    if (v.as<std::shared_ptr<Function>>()) known.push_back(k);
            const auto s = diag::didYouMean(n.text, known);
            fail(n.pos, std::format("there is no function '{}'", n.text), s ? std::format("did you mean '{}'?", *s) : "");
        }
        const Builtin& b = it->second;
        const std::size_t count = args.positional.size();
        if (count < b.least || count > b.most || (!args.named.empty() && !b.named)) fail(n.pos, std::format("wrong arguments for {}", n.text), std::format("usage: {}", b.usage));
        if (condition_ && b.acts)
            failConditional(n.pos, std::format("{}() cannot depend on the configuration or the compiler", n.text));
        return (this->*b.run)(args, n.pos);
    }

    Value callFunction(const Node& n, std::shared_ptr<Function> f, Arguments& args) {
        const Node& def = *f->node;
        if (args.positional.size() > def.names.size())
            fail(n.pos, std::format("{}() takes {} argument{}, not {}", n.text, def.names.size(), def.names.size() == 1 ? "" : "s", args.positional.size()));
        const ScopePtr outer = scope_;
        scope_ = std::make_shared<Scope>();
        scope_->parent = f->scope;
        scope_->function = true;
        scope_->conditionDepth = conditionDepth_;
        for (auto& a : args.named) {
            const auto at = std::ranges::find(def.names, a.name);
            const auto i = static_cast<std::size_t>(at - def.names.begin());
            if (at == def.names.end()) {
                const auto s = diag::didYouMean(a.name, def.names);
                fail(a.pos, std::format("{}() has no parameter '{}'", n.text, a.name), s ? std::format("did you mean '{}'?", *s) : "");
            }
            if (i < args.positional.size()) fail(a.pos, std::format("'{}' is given twice", a.name));
            declare(*scope_, a.name, def.namePos[i], std::move(a.value));
        }
        for (std::size_t i = 0; i < def.names.size(); ++i) {
            if (i < args.positional.size()) declare(*scope_, def.names[i], def.namePos[i], std::move(args.positional[i]));
            else if (scope_->vars.contains(def.names[i])) continue;
            else if (def.kids[i]) declare(*scope_, def.names[i], def.namePos[i], eval(*def.kids[i]));
            else fail(n.pos, std::format("{}() needs a value for '{}'", n.text, def.names[i]));
        }
        result_ = Value{{}, n.pos};
        Flow flow = Flow::Normal;
        try {
            flow = statements(*def.kids.back());
        } catch (ScriptError& e) {
            // Where the call came from; a deep recursion needs no list of all calls.
            if (e.error.notes.size() < 5) e.error.notes.push_back(std::format("in {}(), called at {}:{}", n.text, files_[n.pos.file].display, n.pos.line));
            throw;
        }
        scope_ = outer;
        if (flow == Flow::Break || flow == Flow::Continue) fail(stopped_, "'break' and 'continue' only work in a loop");
        return flow == Flow::Return ? std::exchange(result_, {}) : Value{{}, n.pos};
    }

    // `f(...) { ... }`: the block configures the table that the call returns.
    Value callBlock(const Node& n) {
        const Value v = eval(*n.kids[0]);
        const auto* t = v.as<TablePtr>();
        if (!t) fail(n.pos, std::format("{}() returns {}, so a {{ ... }} block cannot follow it", n.kids[0]->text, typeName(v)), "end the function with: return <the target>");
        if (const Flow f = inScope(*n.kids[1], *t); f != Flow::Normal) fail(stopped_, "this cannot leave the block of a target");
        return v;
    }

    std::string text(const Value& v, std::string_view what) const {
        if (const auto* s = v.as<std::string>()) return *s;
        if (v.as<ConfigValue>()) (void)scalarText(v, v.pos);
        fail(v.pos, std::format("{} must be a string, not {}", what, typeName(v)));
    }
    std::int64_t number(const Value& v, std::string_view what) const {
        if (const auto* i = v.as<std::int64_t>()) return *i;
        fail(v.pos, std::format("{} must be a number, not {}", what, typeName(v)));
    }
    const std::vector<Value>& items(const Value& v, std::string_view what) const {
        if (const auto* l = v.as<ListPtr>()) return (*l)->items;
        fail(v.pos, std::format("{} must be a list, not {}", what, typeName(v)));
    }

    // ---- built-in functions

    struct Builtin {
        std::string_view usage;
        std::size_t least, most;  // arguments by position
        bool named;               // takes named arguments
        bool acts;                // does something besides returning a value
        Value (Interpreter::*run)(Arguments&, Pos);
    };

    static const std::map<std::string_view, Builtin>& builtins() {
        constexpr std::size_t kMany = 1000000;
        using I = Interpreter;
        static const std::map<std::string_view, Builtin> table{
            {"project", {"project(name, key = value, ...)", 1, 1, true, true, &I::project}},
            {"executable", {"executable(name, sources, key = value, ...) { ... }", 1, kMany, true, true, &I::target<'e'>}},
            {"static_library", {"static_library(name, sources, key = value, ...) { ... }", 1, kMany, true, true, &I::target<'a'>}},
            {"shared_library", {"shared_library(name, sources, key = value, ...) { ... }", 1, kMany, true, true, &I::target<'s'>}},
            {"object_library", {"object_library(name, sources, key = value, ...) { ... }", 1, kMany, true, true, &I::target<'o'>}},
            {"test", {"test(name, sources, key = value, ...) { ... }", 1, kMany, true, true, &I::target<'t'>}},
            {"target", {"target(name)", 1, 1, false, false, &I::existingTarget}},
            {"option", {"option(name, default, help, choices = [...])", 2, 3, true, true, &I::option}},
            {"include", {"include(file)", 1, 1, false, true, &I::include}},
            {"print", {"print(value, ...)", 0, kMany, false, true, &I::print}},
            {"warn", {"warn(value, ...)", 1, kMany, false, true, &I::warn}},
            {"fail", {"fail(message)", 1, 1, false, true, &I::failCall}},
            {"env", {"env(name, default)", 1, 2, false, false, &I::env}},
            {"exists", {"exists(path)", 1, 1, false, false, &I::exists}},
            {"glob", {"glob(pattern, ...)", 1, kMany, false, false, &I::glob}},
            {"read", {"read(file)", 1, 1, false, false, &I::read}},
            {"read_toml", {"read_toml(file)", 1, 1, false, false, &I::readToml}},
            {"run", {"run([program, argument, ...], default = value)", 1, 1, true, true, &I::runProgram}},
            {"len", {"len(list, dict or string)", 1, 1, false, false, &I::len}},
            {"str", {"str(value)", 1, 1, false, false, &I::str}},
            {"int", {"int(string)", 1, 1, false, false, &I::toInt}},
            {"upper", {"upper(string)", 1, 1, false, false, &I::changeCase<true>}},
            {"lower", {"lower(string)", 1, 1, false, false, &I::changeCase<false>}},
            {"trim", {"trim(string)", 1, 1, false, false, &I::trim}},
            {"replace", {"replace(string, old, new)", 3, 3, false, false, &I::replace}},
            {"split", {"split(string, separator)", 2, 2, false, false, &I::split}},
            {"join", {"join(list, separator)", 2, 2, false, false, &I::join}},
            {"starts_with", {"starts_with(string, prefix)", 2, 2, false, false, &I::startsWith}},
            {"ends_with", {"ends_with(string, suffix)", 2, 2, false, false, &I::endsWith}},
            {"range", {"range(count) or range(first, end)", 1, 2, false, false, &I::range}},
            {"keys", {"keys(dict)", 1, 1, false, false, &I::keys}},
            {"get", {"get(dict, key, default)", 3, 3, false, false, &I::get}},
            {"sort", {"sort(list)", 1, 1, false, false, &I::sort}},
            {"unique", {"unique(list)", 1, 1, false, false, &I::unique}},
            {"file_name", {"file_name(path)", 1, 1, false, false, &I::fileName}},
            {"stem", {"stem(path)", 1, 1, false, false, &I::stem}},
            {"dir_name", {"dir_name(path)", 1, 1, false, false, &I::dirName}},
            {"compare_versions", {"compare_versions(a, b)", 2, 2, false, false, &I::compareVersions}},
        };
        return table;
    }

    Value project(Arguments& a, Pos p) {
        const TablePtr t = childTable(root_, "project", p);
        const std::string name = text(a.positional[0], "the project name");
        assignKey(t, "name", a.positional[0].pos, Op::None, make(name, a.positional[0].pos), p);
        for (auto& n : a.named) assignKey(t, n.name, n.pos, Op::None, std::move(n.value), n.pos);
        return Value{t, p};
    }

    template <char Type>
    Value target(Arguments& a, Pos p) {
        const std::string name = text(a.positional[0], "the target name");
        const Pos at = a.positional[0].pos;
        const TablePtr targets = childTable(root_, "target", p);
        if (targets->find(name)) {
            const auto l = loc(targets->entries[targets->index.at(name)].pos);
            fail(at, std::format("there is already a target '{}' ({}:{})", name, l.file, l.line), std::format("to change it, write: target(\"{}\") {{ ... }}", name));
        }
        store(targets, name, at, Value{newTable(p), p});
        const TablePtr t = *targets->find(name)->as<TablePtr>();
        constexpr std::string_view type = Type == 'e' ? "executable" : Type == 'a' ? "static" : Type == 's' ? "shared" : Type == 'o' ? "object" : "test";
        t->set("type", p, make(std::string(type), p));
        for (std::size_t i = 1; i < a.positional.size(); ++i) {
            Value& v = a.positional[i];
            if (!v.as<ListPtr>()) (void)text(v, "a source file");
            const Pos from = v.pos;
            assignKey(t, "sources", from, Op::Add, std::move(v), from);
        }
        for (auto& n : a.named) {
            if (n.name == "sources" && a.positional.size() > 1) fail(n.pos, "'sources' is given twice", "the arguments after the name are the sources");
            assignKey(t, n.name, n.pos, Op::None, std::move(n.value), n.pos);
        }
        return Value{t, p};
    }

    Value existingTarget(Arguments& a, Pos p) {
        const std::string name = text(a.positional[0], "the target name");
        std::vector<std::string> known;
        if (const Value* targets = root_->find("target"); targets && targets->as<TablePtr>()) {
            Table& t = **targets->as<TablePtr>();
            if (const Value* v = t.find(name)) return *v;
            for (const auto& e : t.entries) known.push_back(e.key);
        }
        const auto s = diag::didYouMean(name, known);
        fail(p, std::format("there is no target '{}' yet", name), s ? std::format("did you mean '{}'?", *s) : "");
    }

    Value option(Arguments& a, Pos p) {
        ScriptOption o;
        o.name = text(a.positional[0], "the option name");
        const Value& fallback = a.positional[1];
        o.defaultValue = scalarText(fallback, fallback.pos);
        if (a.positional.size() > 2) o.help = text(a.positional[2], "the help text");
        for (const auto& n : a.named) {
            if (n.name != "choices") fail(n.pos, std::format("option() has no parameter '{}'", n.name), "usage: option(name, default, help, choices = [...])");
            for (const auto& c : items(n.value, "choices")) o.choices.push_back(scalarText(c, c.pos));
        }
        if (o.name.empty() || o.name.find_first_of("= \t\r\n") != std::string::npos) fail(p, std::format("'{}' cannot be the name of an option", o.name), {}, "E0907");
        const auto given = in_.options.find(o.name);
        o.value = given == in_.options.end() ? o.defaultValue : given->second;
        const auto wrong = [&](std::string_view wanted) {
            fail(p, std::format("the option '{}' is \"{}\"; it must be {}", o.name, o.value, wanted), std::format("set it with -D {}=<value>, or go back to the default with -D {}=", o.name, o.name), "E0907");
        };
        Value v;
        if (fallback.as<bool>()) {
            const std::string s = fp::asciiLower(o.value);
            const bool on = s == "true" || s == "on" || s == "yes" || s == "1";
            if (!on && s != "false" && s != "off" && s != "no" && s != "0") wrong("true or false");
            o.value = on ? "true" : "false";
            v = make(on, p);
        } else if (fallback.as<std::int64_t>()) {
            std::int64_t i = 0;
            if (!parseInt(o.value, i)) wrong("a number");
            v = make(i, p);
        } else {
            v = make(o.value, p);
        }
        if (!o.choices.empty() && std::ranges::find(o.choices, o.value) == o.choices.end()) {
            std::string all;
            for (const auto& c : o.choices) all += (all.empty() ? "" : ", ") + c;
            wrong("one of: " + all);
        }
        if (std::ranges::none_of(options_, [&](const auto& x) { return x.name == o.name; })) options_.push_back(std::move(o));
        return v;
    }

    Value include(Arguments& a, Pos p) {
        const std::string rel = text(a.positional[0], "the file name");
        const File from = files_[p.file];
        const std::string display = fp::joinPath(from.display, "../" + rel);  // next to the including file
        if (!included_.insert(display).second) return {{}, p};
        runFile(from.path.parent_path() / platform::fromUtf8(rel), display, p);
        return {{}, p};
    }

    std::string message(const Arguments& a) const {
        std::string s;
        for (const auto& v : a.positional) {
            if (&v != &a.positional.front()) s += ' ';
            const bool nested = v.as<ListPtr>() || v.as<TablePtr>();
            if (nested) checkPrintable(v);
            s += nested ? inlineToml(v) : v.isNull() ? "null" : scalarText(v, v.pos);
        }
        return s;
    }
    void checkPrintable(const Value& v) const {
        if (const auto* l = v.as<ListPtr>()) for (const auto& x : (*l)->items) checkPrintable(x);
        else if (const auto* t = v.as<TablePtr>()) for (const auto& e : (*t)->entries) checkPrintable(e.value);
        else (void)scalarText(v, v.pos);
    }
    Value print(Arguments& a, Pos p) {
        if (const auto s = message(a); !in_.quiet) diag::info("{}", s);
        return {{}, p};
    }
    Value warn(Arguments& a, Pos p) {
        if (const auto s = message(a); !in_.quiet) diag::warn("{}:{}: {}", files_[p.file].display, p.line, s);
        return {{}, p};
    }
    Value failCall(Arguments& a, Pos p) { fail(p, message(a), {}, "E0903"); }

    Value env(Arguments& a, Pos p) {
        if (auto v = platform::getEnv(text(a.positional[0], "the variable name"))) return make(std::move(*v), p);
        return a.positional.size() > 1 ? a.positional[1] : Value{{}, p};
    }

    fs::path file(const Value& v) const { return dir_ / platform::fromUtf8(text(v, "the path")); }
    Value exists(Arguments& a, Pos p) { return make(platform::statFile(file(a.positional[0])).exists, p); }
    Value glob(Arguments& a, Pos p) {
        fp::GlobOptions opts;
#ifdef _WIN32
        opts.caseInsensitive = true;
#endif
        std::vector<std::string> found;
        for (const auto& v : a.positional) {
            const std::string pattern = fp::normalizePath(text(v, "the pattern"));
            auto r = fp::expandGlob(dir_, pattern, opts);
            found.insert(found.end(), r.files.begin(), r.files.end());
        }
        std::ranges::sort(found);
        found.erase(std::ranges::unique(found).begin(), found.end());
        return strings(std::move(found), p);
    }
    Value strings(std::vector<std::string> v, Pos p) {
        std::vector<Value> out;
        out.reserve(v.size());
        for (auto& s : v) out.push_back(make(std::move(s), p));
        return list(std::move(out), p);
    }
    std::string contents(const Value& v, Pos p) const {
        auto t = platform::readFile(file(v));
        if (!t) fail(p, t.error().message, {}, "E0906");
        return std::move(*t);
    }
    Value read(Arguments& a, Pos p) { return make(contents(a.positional[0], p), p); }
    Value readToml(Arguments& a, Pos p) {
        const std::string name = text(a.positional[0], "the path");
        const auto r = toml::parse(contents(a.positional[0], p), name);
        if (!r) fail(p, std::format("'{}' is not valid TOML: line {}: {}", name, r.error().source().begin.line, r.error().description()), {}, "E0906");
        return fromToml(r.table(), addFile(name, {}), 0);
    }

    Value runProgram(Arguments& a, Pos p) {
        const auto& command = items(a.positional[0], "the command");
        if (command.empty()) fail(p, "run() needs a program", "for example: run([\"git\", \"rev-parse\", \"HEAD\"])");
        const Value* fallback = nullptr;
        for (const auto& n : a.named) {
            if (n.name != "default") fail(n.pos, std::format("run() has no parameter '{}'", n.name), "usage: run([program, argument, ...], default = value)");
            fallback = &n.value;
        }
        platform::ProcessSpec spec;
        spec.exe = platform::fromUtf8(text(command[0], "the program"));
        // "tools/version" is a file of the project, "git" a program on PATH.
        if (spec.exe.has_parent_path() && spec.exe.is_relative()) spec.exe = dir_ / spec.exe;
        for (std::size_t i = 1; i < command.size(); ++i) spec.args.push_back(scalarText(command[i], command[i].pos));
        spec.cwd = dir_;
        spec.captureOutput = true;
        if (in_.quiet) return fallback ? *fallback : make(std::string(), p);  // only looking: nothing is started
        const auto r = platform::runProcess(spec);
        if (r && r->exitCode == 0) {
            const auto end = r->output.find_last_not_of("\r\n");
            return make(r->output.substr(0, end == std::string::npos ? 0 : end + 1), p);
        }
        if (fallback) return *fallback;
        const std::string name = text(command[0], "the program");
        fail(p, r ? std::format("{} failed with exit code {}: {}", name, r->exitCode, r->output) : std::format("cannot run {}: {}", name, r.error().message),
             "run([...], default = \"...\") gives a value to use instead", "E0906");
    }

    Value len(Arguments& a, Pos p) {
        const Value& v = a.positional[0];
        if (const auto* s = v.as<std::string>()) return make(static_cast<std::int64_t>(s->size()), p);
        if (const auto* t = v.as<TablePtr>()) return make(static_cast<std::int64_t>((*t)->entries.size()), p);
        return make(static_cast<std::int64_t>(items(v, "the argument of len()").size()), p);
    }
    Value str(Arguments& a, Pos p) { return make(scalarText(a.positional[0], a.positional[0].pos), p); }
    static bool parseInt(std::string_view s, std::int64_t& out) {
        const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
        return ec == std::errc() && end == s.data() + s.size() && !s.empty();
    }
    Value toInt(Arguments& a, Pos p) {
        const std::string s = scalarText(a.positional[0], a.positional[0].pos);
        std::int64_t i = 0;
        if (!parseInt(s, i)) fail(p, std::format("\"{}\" is not a whole number", s));
        return make(i, p);
    }
    template <bool Upper>
    Value changeCase(Arguments& a, Pos p) {
        std::string s = text(a.positional[0], "the argument");
        for (char& c : s)
            if (Upper ? c >= 'a' && c <= 'z' : c >= 'A' && c <= 'Z') c = static_cast<char>(c ^ 0x20);
        return make(std::move(s), p);
    }
    Value trim(Arguments& a, Pos p) {
        const std::string s = text(a.positional[0], "the argument");
        const auto first = s.find_first_not_of(" \t\r\n");
        return make(first == std::string::npos ? std::string() : s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1), p);
    }
    Value replace(Arguments& a, Pos p) {
        const std::string s = text(a.positional[0], "the first argument"), from = text(a.positional[1], "the second argument"),
                          to = text(a.positional[2], "the third argument");
        if (from.empty()) fail(a.positional[1].pos, "the text to replace is empty");
        std::string out;
        std::size_t i = 0;
        for (std::size_t at; (at = s.find(from, i)) != std::string::npos; i = at + from.size()) {
            (out += s.substr(i, at - i)) += to;
            spend(to.size() / 16 + 1, p);
        }
        return make(out + s.substr(i), p);
    }
    Value split(Arguments& a, Pos p) {
        const std::string s = text(a.positional[0], "the first argument"), by = text(a.positional[1], "the separator");
        if (by.empty()) fail(a.positional[1].pos, "the separator is empty");
        std::vector<std::string> out;
        std::size_t i = 0;
        for (std::size_t at; (at = s.find(by, i)) != std::string::npos; i = at + by.size()) out.push_back(s.substr(i, at - i));
        if (i < s.size() || !out.empty()) out.push_back(s.substr(i));
        return strings(std::move(out), p);
    }
    Value join(Arguments& a, Pos p) {
        const std::string by = text(a.positional[1], "the separator");
        std::string out;
        bool first = true;
        for (const auto& v : items(a.positional[0], "the first argument")) {
            if (!std::exchange(first, false)) out += by;
            const std::string s = scalarText(v, v.pos);
            spend((s.size() + by.size()) / 16, p);
            out += s;
        }
        return make(std::move(out), p);
    }
    Value startsWith(Arguments& a, Pos p) { return make(text(a.positional[0], "the first argument").starts_with(text(a.positional[1], "the prefix")), p); }
    Value endsWith(Arguments& a, Pos p) { return make(text(a.positional[0], "the first argument").ends_with(text(a.positional[1], "the suffix")), p); }
    Value range(Arguments& a, Pos p) {
        const bool two = a.positional.size() == 2;
        const std::int64_t from = two ? number(a.positional[0], "the first number") : 0;
        const std::int64_t to = number(a.positional.back(), "the end");
        std::vector<Value> out;
        for (std::int64_t i = from; i < to; ++i) {
            spend(1, p);
            out.push_back(make(i, p));
        }
        return list(std::move(out), p);
    }
    Value keys(Arguments& a, Pos p) {
        const auto* t = a.positional[0].as<TablePtr>();
        if (!t) fail(a.positional[0].pos, std::format("keys() needs a dict, not {}", typeName(a.positional[0])));
        std::vector<std::string> out;
        for (const auto& e : (*t)->entries) out.push_back(e.key);
        return strings(std::move(out), p);
    }
    Value get(Arguments& a, Pos p) {
        const auto* t = a.positional[0].as<TablePtr>();
        if (!t) fail(a.positional[0].pos, std::format("get() needs a dict, not {}", typeName(a.positional[0])));
        const std::string key = text(a.positional[1], "a key");
        const bool there = (*t)->find(key) || dependsOnConfig(**t, key);
        return there ? readKey(**t, key, p) : a.positional[2];
    }
    Value sort(Arguments& a, Pos p) {
        std::vector<Value> v = items(a.positional[0], "the argument");
        const bool numbers = std::ranges::all_of(v, [](const Value& x) { return x.as<std::int64_t>() != nullptr; });
        if (!numbers)
            for (const auto& x : v) (void)text(x, "each element");
        std::ranges::stable_sort(v, [&](const Value& x, const Value& y) {
            return numbers ? *x.as<std::int64_t>() < *y.as<std::int64_t>() : *x.as<std::string>() < *y.as<std::string>();
        });
        return list(std::move(v), p);
    }
    Value unique(Arguments& a, Pos p) {
        std::set<std::string> seen;
        std::vector<Value> out;
        for (const auto& v : items(a.positional[0], "the argument"))
            if (seen.insert(scalarText(v, v.pos)).second) out.push_back(v);
        return list(std::move(out), p);
    }
    std::string path(const Value& v) const { return fp::normalizePath(text(v, "the path")); }
    static std::string fileNameOf(const std::string& s) { return s.substr(s.rfind('/') + 1); }
    Value fileName(Arguments& a, Pos p) { return make(fileNameOf(path(a.positional[0])), p); }
    Value stem(Arguments& a, Pos p) {
        const std::string name = fileNameOf(path(a.positional[0]));
        const auto dot = name.rfind('.');
        return make(dot == 0 ? name : name.substr(0, dot), p);
    }
    Value dirName(Arguments& a, Pos p) {
        const std::string s = path(a.positional[0]);
        const auto slash = s.rfind('/');
        return make(slash == std::string::npos ? std::string(".") : s.substr(0, slash), p);
    }
    Value compareVersions(Arguments& a, Pos p) {
        const auto parts = [&](const Value& v) {
            std::vector<std::int64_t> out;
            std::string_view s = *v.as<std::string>();
            if (s.starts_with('v')) s.remove_prefix(1);
            for (;;) {
                const auto dot = s.find('.');
                if (!parseInt(s.substr(0, dot), out.emplace_back())) fail(v.pos, std::format("\"{}\" is not a version such as \"1.12.0\"", *v.as<std::string>()));
                if (dot == std::string_view::npos) return out;
                s.remove_prefix(dot + 1);
            }
        };
        for (const auto& v : a.positional) (void)text(v, "a version");
        auto x = parts(a.positional[0]), y = parts(a.positional[1]);
        x.resize(std::max(x.size(), y.size()));
        y.resize(x.size());
        return make(std::int64_t{x < y ? -1 : x > y ? 1 : 0}, p);
    }

    fs::path dir_;
    const ScriptInputs& in_;
    std::vector<LoadedFile>& loaded_;
    std::string os_, arch_;
    std::vector<File> files_;
    std::vector<NodePtr> scripts_;
    std::set<std::string> included_;
    std::vector<ScriptOption> options_;
    std::vector<ScopePtr> functionScopes_;

    TablePtr root_;
    ScopePtr global_, scope_;
    std::optional<CfgExpr> condition_;  // of the symbolic ifs around the current statement
    int conditionDepth_ = 0;
    Value result_;  // of the last `return`
    Pos stopped_;   // the last return, break or continue
    std::size_t steps_ = 0;
    int depth_ = 0;
    std::uint32_t keyCount_ = 0;
};

}  // namespace
}  // namespace script

diag::Result<ScriptResult> runScript(const std::filesystem::path& dir, const std::string& display, const toml::table* base,
                                     const ScriptInputs& inputs, std::vector<LoadedFile>& files) {
    try {
        script::Interpreter i(dir, inputs, files);
        return i.run(display, base);
    } catch (script::ScriptError& e) {
        return std::unexpected(std::move(e.error));
    }
}

}  // namespace windhover::manifest
