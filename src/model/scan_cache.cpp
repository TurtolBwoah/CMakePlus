#include "scan_cache.hpp"

#include <cmakeplus/fp/hash.hpp>

#include <cstring>

namespace cmakeplus::model {

namespace {
constexpr std::string_view kHeader = "cmakeplus system scans 1\n";
constexpr std::size_t kHashSize = 64;  // hex, of all that follows

// The file never leaves the machine, so numbers keep its byte order.
template <class T>
void add(std::string& out, T v) {
    out.append(reinterpret_cast<const char*>(&v), sizeof v);
}
void add(std::string& out, std::string_view s) {
    add(out, static_cast<std::uint32_t>(s.size()));
    out += s;
}
void add(std::string& out, const std::vector<std::uint64_t>& v) {
    add(out, std::string_view(reinterpret_cast<const char*>(v.data()), v.size() * sizeof(std::uint64_t)));
}

struct Reader {
    std::string_view d;
    bool ok = true;
    template <class T>
    T num() {
        T v{};
        if (d.size() < sizeof v) {
            ok = false;
            d = {};
            return v;
        }
        std::memcpy(&v, d.data(), sizeof v);
        d.remove_prefix(sizeof v);
        return v;
    }
    std::string_view str() {
        const auto n = num<std::uint32_t>();
        if (n > d.size()) {
            ok = false;
            d = {};
            return {};
        }
        const auto s = d.substr(0, n);
        d.remove_prefix(n);
        return s;
    }
    std::vector<std::uint64_t> nums() {
        const auto s = str();
        std::vector<std::uint64_t> v(s.size() / sizeof(std::uint64_t));
        if (!v.empty()) std::memcpy(v.data(), s.data(), v.size() * sizeof(std::uint64_t));
        return v;
    }
};
}  // namespace

ScanCache::ScanCache(std::filesystem::path file) : file_(std::move(file)) {
    auto text = platform::readFile(file_);
    if (!text) return;
    text_ = std::move(*text);
    const std::string_view all(text_);
    if (!all.starts_with(kHeader) || all.size() < kHeader.size() + kHashSize) return;
    const auto body = all.substr(kHeader.size() + kHashSize);
    if (fp::hashBytes(body).hex() != all.substr(kHeader.size(), kHashSize)) return;
    for (Reader r{body}; !r.d.empty();) {
        const auto key = r.str();
        old_.emplace(key, r.str());
    }
}

std::optional<HeaderScan> ScanCache::find(const std::string& path, const platform::FileStat& st, std::uint8_t mode, const Answer& answer) const {
    const auto it = old_.find(keyOf(path, mode));
    if (it == old_.end()) return std::nullopt;
    Reader r{it->second};
    if (!st.exists || r.num<std::uint64_t>() != st.size || r.num<std::int64_t>() != st.mtimeNs) return std::nullopt;
    const auto macros = r.nums();
    const auto answers = r.str();
    if (answers.size() != macros.size()) return std::nullopt;
    for (std::size_t i = 0; i < macros.size(); ++i)
        if (answer(macros[i]) != static_cast<std::uint8_t>(answers[i])) return std::nullopt;
    HeaderScan scan;
    scan.guarded = r.num<std::uint8_t>() != 0;
    scan.codeBytes = r.num<std::uint64_t>();
    scan.identifiers = r.nums();
    scan.items.reserve(std::min<std::size_t>(r.num<std::uint32_t>(), r.d.size()));
    while (r.ok && !r.d.empty()) {
        const auto bits = r.num<std::uint8_t>();
        scan.items.push_back({.kind = static_cast<HeaderScan::Kind>(bits & 3), .quoted = (bits & 4) != 0, .sure = (bits & 8) != 0,
                              .nested = (bits & 16) != 0, .name = std::string(r.str())});
    }
    return r.ok ? std::optional(std::move(scan)) : std::nullopt;
}

std::string ScanCache::encode(const platform::FileStat& st, const Asked& asked, const Answer& answer, const HeaderScan& scan) {
    std::string out;
    add(out, st.size);
    add(out, st.mtimeNs);
    add(out, asked.macros);
    std::string answers;
    for (const auto m : asked.macros) answers += static_cast<char>(answer(m));
    add(out, std::string_view(answers));
    add(out, static_cast<std::uint8_t>(scan.guarded));
    add(out, static_cast<std::uint64_t>(scan.codeBytes));
    add(out, scan.identifiers);
    add(out, static_cast<std::uint32_t>(scan.items.size()));
    for (const auto& i : scan.items) {
        add(out, static_cast<std::uint8_t>(static_cast<int>(i.kind) | (i.quoted ? 4 : 0) | (i.sure ? 8 : 0) | (i.nested ? 16 : 0)));
        add(out, std::string_view(i.name));
    }
    return out;
}

void ScanCache::put(const std::string& path, std::uint8_t mode, std::string encoded) { new_[keyOf(path, mode)] = std::move(encoded); }

void ScanCache::store() {
    if (new_.empty()) return;
    std::string body;
    for (const auto& [key, entry] : new_) {
        add(body, std::string_view(key));
        add(body, std::string_view(entry));
    }
    for (const auto& [key, entry] : old_)
        if (!new_.contains(key)) {
            add(body, std::string_view(key));
            add(body, entry);
        }
    std::error_code ec;
    std::filesystem::create_directories(file_.parent_path(), ec);
    // Only saves time: when it cannot be written, the headers are read again.
    (void)platform::atomicWriteUnflushed(file_, std::string(kHeader) + fp::hashBytes(body).hex() + body);
}

}  // namespace cmakeplus::model
