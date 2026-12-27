#include <cmakeplus/exec/header_edits.hpp>

#include <cmakeplus/exec/object_lines.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>

namespace cmakeplus::exec {

namespace {

// Module interfaces are headers to their importers.
bool isHeaderName(std::string_view path) {
    const auto dot = path.find_last_of("./");
    if (dot == std::string_view::npos) return false;
    const auto ext = path.substr(dot);
    return ext == ".h" || ext == ".hh" || ext == ".hpp" || ext == ".hxx" || ext == ".h++" || ext == ".inl" || ext == ".ipp" || ext == ".tpp" ||
           ext == ".ixx" || ext == ".cppm" || ext == ".ccm" || ext == ".cxxm" || ext == ".c++m" || ext == ".mpp" || ext == ".mxx";
}

}  // namespace

HeaderEditPlan planHeaderEdits(const std::vector<HeaderChange>& changes, const HeaderReaders& in) {
    HeaderEditPlan plan;
    const std::size_t n = in.files.size();
    plan.affected.assign(in.readers.size(), 0);
    plan.edits.resize(changes.size());
    std::vector<char> hit(n);  // files whose readers are all affected
    const auto spreadHits = [&] {
        for (std::size_t r = 0; r < in.readers.size(); ++r)
            for (auto f : in.readers[r].files) plan.affected[r] |= hit[f];
    };
    // Everything the readers read, and the macros in it.
    std::vector<std::string> text(n);
    std::vector<fp::Macros> parts;
    std::mutex mutex;
    fp::Macros::Uses given;
    std::atomic<bool> unreadable = false;
    // For whom assert() is empty, a moved one changes nothing.
    const bool assertsOff = std::ranges::all_of(in.readers, [](const auto& r) { return fp::saysAny(r.defines, {"NDEBUG"}); });
    platform::forEachRange(n, [&](std::size_t from, std::size_t to) {
        fp::Macros m;
        m.assertsOff = assertsOff;
        for (std::size_t i = from; i < to; ++i) {
            auto t = platform::readFile(platform::fromUtf8(in.files[i].path));
            if (!t) unreadable = true;
            else text[i] = std::move(*t);
            m.read(text[i]);
        }
        const std::scoped_lock lock(mutex);
        parts.push_back(std::move(m));
    }, 64);
    if (unreadable) {
        plan.why = "a file is gone";
        plan.affected.assign(in.readers.size(), 1);
        return plan;
    }
    fp::Macros macros;
    macros.assertsOff = assertsOff;
    for (const auto& c : changes) macros.read(c.before);
    for (auto& p : parts) macros.merge(std::move(p));
    macros.close();
    platform::forEachRange(n, [&](std::size_t from, std::size_t to) {
        fp::Macros::Uses uses;
        for (std::size_t i = from; i < to; ++i)
            if (in.files[i].project) macros.readUses(text[i], uses);
        const std::scoped_lock lock(mutex);
        for (auto& [name, words] : uses) given[name].merge(words);
    }, 64);
    macros.addUses(given);

    std::map<std::uint32_t, std::vector<fp::Header>> headers;  // parsed; the changed ones before and after
    fp::Words names, added;
    std::vector<fp::Body> bodies;
    const bool symbols = std::ranges::none_of(in.readers, [](const auto& r) { return r.object.empty(); });
    for (std::size_t c = 0; c < changes.size(); ++c) {
        auto &e = plan.edits[c];
        auto before = fp::parseHeader(changes[c].before), after = fp::parseHeader(changes[c].after);
        if (!isHeaderName(in.files[changes[c].file].path)) e.everything = "not a header";
        else if (!before || !after) e.everything = "not understood";
        else e = fp::compareHeaders(*before, *after, macros);
        if (!e.everything.empty()) {
            hit[changes[c].file] = 1;
            plan.why = in.files[changes[c].file].path + ": " + e.everything;
            // Other changes still have to know what depends on names in here.
        }
        if (before && after) {
            headers[changes[c].file].push_back(std::move(*before));
            headers[changes[c].file].push_back(std::move(*after));
        }
        names.insert(e.names.begin(), e.names.end());
        added.insert(e.added.begin(), e.added.end());
        for (auto& b : e.bodies) {
            if (symbols && !b.hidden && !b.constant) {
                bodies.push_back(b);
                continue;
            }
            if (b.emitted) hit[changes[c].file] = 1;
            if (!b.name.empty()) names.insert(b.name);
            if (!b.scope.empty()) names.insert(b.scope);
        }
    }

    // A new include is nothing to who read that file before.
    for (std::size_t c = 0; c < changes.size(); ++c)
        for (const auto& include : plan.edits[c].includes) {
            const std::string name = "/" + include.substr(1, include.size() - 2);
            const std::string& header = in.files[changes[c].file].path;
            const std::string beside = header.substr(0, header.rfind('/')) + name;
            const bool nearest = include.front() == '"' && platform::statFile(platform::fromUtf8(beside)).exists;
            std::vector<char> same(n);
            for (std::uint32_t i = 0; i < n; ++i) {
                same[i] = nearest ? in.files[i].path == beside : in.files[i].path.ends_with(name);
                if (!same[i] || !in.files[i].project) continue;
                const auto h = fp::parseHeader(text[i]);
                same[i] = h && fp::guarded(*h);
            }
            for (std::size_t r = 0; r < in.readers.size(); ++r) {
                const auto& files = in.readers[r].files;
                const auto at = std::ranges::find(files, changes[c].file);
                if (at != files.end() && std::none_of(files.begin(), at, [&](auto f) { return same[f]; })) plan.affected[r] = 1;
            }
        }

    // Who uses a changed name matters as much, and so on.
    fp::Words looked;
    for (std::size_t before = names.size() + 1; before != names.size() && !names.empty();) {
        // Once everybody is affected, or the names are so many that they soon will be, the rest does not matter.
        spreadHits();
        if (names.size() > 400) plan.affected.assign(in.readers.size(), 1);
        if (std::ranges::find(plan.affected, 0) == plan.affected.end()) return plan;
        before = names.size();
        fp::Words makers;
        for (const auto& name : names)
            if (looked.insert(name).second) macros.makersOf(name, makers);
        names.merge(makers);
        for (std::uint32_t i = 0; i < n; ++i) {
            if (!in.files[i].project || hit[i] || !isHeaderName(in.files[i].path)) continue;
            auto it = headers.find(i);
            if (it == headers.end()) {
                if (!fp::saysAny(text[i], names)) continue;
                it = headers.emplace(i, std::vector<fp::Header>{}).first;
                if (auto h = fp::parseHeader(text[i])) it->second.push_back(std::move(*h));
            }
            if (it->second.empty()) hit[i] = 1;  // it says one, and what it does with it is unknown
            bool root = false;
            for (const auto& h : it->second) fp::spread(h, names, root);
            if (root) hit[i] = 1;
        }
    }
    std::vector<fp::Words> has(added.empty() ? 0 : n);
    platform::forEachRange(n, [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i) {
            if (!(in.files[i].project && isHeaderName(in.files[i].path)) && fp::usesAny(text[i], names)) hit[i] = 1;
            if (!added.empty()) fp::wordsIn(text[i], added, has[i]);
        }
    }, 64);
    for (std::size_t r = 0; r < in.readers.size(); ++r)
        if (fp::saysAny(in.readers[r].defines, names)) plan.affected[r] = 1;

    // New text may use what only some readers include: the others have to compile it to find out.
    if (!added.empty()) {
        fp::Words anywhere;
        std::vector<fp::Words> seen(in.readers.size());
        const auto isChanged = [&](std::uint32_t f) { return std::ranges::any_of(changes, [&](const auto& c) { return c.file == f; }); };
        for (std::uint32_t i = 0; i < n; ++i)
            if (!isChanged(i)) anywhere.insert(has[i].begin(), has[i].end());
        fp::Words known;
        for (const auto& c : changes) fp::wordsIn(c.before, anywhere, known);
        for (const auto& w : known) anywhere.erase(w);
        for (std::size_t r = 0; r < in.readers.size(); ++r) {
            for (auto f : in.readers[r].files)
                if (!isChanged(f)) seen[r].insert(has[f].begin(), has[f].end());
            for (const auto& w : anywhere)
                if (!seen[r].contains(w)) plan.affected[r] = 1;
        }
    }
    spreadHits();

    if (!bodies.empty())
        platform::forEachRange(in.readers.size(), [&](std::size_t from, std::size_t to) {
            for (std::size_t r = from; r < to; ++r)
                if (!plan.affected[r]) plan.affected[r] = definesAny(in.readers[r].object, bodies);
        }, 4);
    return plan;
}

}  // namespace cmakeplus::exec
