// Relocatable ELF files, 64 bit and little endian. Internal to this library.
#pragma once

#include <cstdint>
#include <cstring>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace windhover::exec::elf {

// Thrown inside this library for everything that is not understood, and for lines that are gone.
struct Unknown {
    std::source_location at = std::source_location::current();
};

template <class T>
T load(std::string_view d, std::size_t at) {
    if (at > d.size() || d.size() - at < sizeof(T)) throw Unknown{};
    T v;
    std::memcpy(&v, d.data() + at, sizeof v);
    return v;
}
template <class T>
void store(std::string& d, std::size_t at, T v) {
    if (at > d.size() || d.size() - at < sizeof(T)) throw Unknown{};
    std::memcpy(d.data() + at, &v, sizeof v);
}

struct Cursor {
    std::string_view d;
    std::size_t at = 0;

    template <class T>
    T get() {
        const T v = load<T>(d, at);
        at += sizeof(T);
        return v;
    }
    void skip(std::uint64_t n) {
        if (n > d.size() - at) throw Unknown{};
        at += static_cast<std::size_t>(n);
    }
    std::uint64_t uleb() {
        std::uint64_t v = 0;
        for (unsigned shift = 0;; shift += 7) {
            const auto b = get<std::uint8_t>();
            if (shift < 64) v |= std::uint64_t{b & 0x7fU} << shift;
            if (!(b & 0x80)) return v;
        }
    }
    std::int64_t sleb() {
        std::int64_t v = 0;
        for (unsigned shift = 0;;) {
            const auto b = get<std::uint8_t>();
            if (shift < 64) v |= static_cast<std::int64_t>(std::uint64_t{b & 0x7fU} << shift);
            shift += 7;
            if (b & 0x80) continue;
            if (shift < 64 && (b & 0x40)) v |= static_cast<std::int64_t>(~std::uint64_t{0} << shift);
            return v;
        }
    }
    std::string_view string() {
        const auto end = d.find('\0', at);
        if (end == std::string_view::npos) throw Unknown{};
        const auto s = d.substr(at, end - at);
        at = end + 1;
        return s;
    }
};

struct Section {
    std::string_view name;
    std::uint32_t type = 0, link = 0, info = 0;
    std::uint64_t flags = 0, offset = 0, size = 0, align = 0, entry = 0;
};

struct Elf {
    std::string bytes;
    std::vector<Section> sections;
    std::size_t table = 0;  // of section headers

    explicit Elf(std::string b) : bytes(std::move(b)) {
        const std::string_view d = bytes;
        // 64 bit, little endian, relocatable.
        if (!d.starts_with("\x7f" "ELF\x02\x01") || load<std::uint16_t>(d, 16) != 1) throw Unknown{};
        table = load<std::uint64_t>(d, 40);
        std::uint64_t count = load<std::uint16_t>(d, 60);
        std::uint32_t names = load<std::uint16_t>(d, 62);
        if (load<std::uint16_t>(d, 58) != 64) throw Unknown{};
        if (count == 0) count = load<std::uint64_t>(d, table + 32);
        if (names == 0xffff) names = load<std::uint32_t>(d, table + 40);
        if (count > d.size() / 64) throw Unknown{};
        sections.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            auto& s = sections[i];
            const std::size_t h = table + i * 64;
            s.type = load<std::uint32_t>(d, h + 4);
            s.flags = load<std::uint64_t>(d, h + 8);
            s.offset = load<std::uint64_t>(d, h + 24);
            s.size = load<std::uint64_t>(d, h + 32);
            s.link = load<std::uint32_t>(d, h + 40);
            s.info = load<std::uint32_t>(d, h + 44);
            s.align = load<std::uint64_t>(d, h + 48);
            s.entry = load<std::uint64_t>(d, h + 56);
            if (s.type != 8 && (s.offset > d.size() || s.size > d.size() - s.offset)) throw Unknown{};
        }
        const auto strings = data(names);
        for (std::size_t i = 0; i < count; ++i) {
            Cursor c{strings, load<std::uint32_t>(d, table + i * 64)};
            sections[i].name = c.string();
        }
    }
    [[nodiscard]] std::string_view data(std::size_t i) const {
        if (i >= sections.size() || sections[i].type == 8) throw Unknown{};
        return std::string_view(bytes).substr(sections[i].offset, sections[i].size);
    }
    // 0: there is none. Two of them (one per function, or in groups) are not understood.
    [[nodiscard]] std::size_t find(std::string_view name) const {
        std::size_t found = 0;
        for (std::size_t i = 1; i < sections.size(); ++i)
            if (sections[i].name == name) {
                if (found || (sections[i].flags & 0x800)) throw Unknown{};  // SHF_COMPRESSED
                found = i;
            }
        return found;
    }
    [[nodiscard]] std::size_t relocations(std::size_t of) const {
        for (std::size_t i = 1; i < sections.size(); ++i)
            if (sections[i].type == 4 && sections[i].info == of) return i;
        return 0;
    }
};

}  // namespace windhover::exec::elf
