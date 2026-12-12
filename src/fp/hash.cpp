#include <cmakeplus/fp/hash.hpp>

#include <cstdio>
#include <format>
#include <fstream>

#include "blake3.h"

namespace cmakeplus::fp {

namespace {
constexpr char kHex[] = "0123456789abcdef";

void putLe(blake3_hasher& h, std::uint64_t v, int bytes) {
    std::uint8_t buf[8];
    for (int i = 0; i < bytes; ++i) buf[i] = static_cast<std::uint8_t>(v >> (8 * i));
    blake3_hasher_update(&h, buf, static_cast<std::size_t>(bytes));
}
}  // namespace

std::string Hash256::hex() const { return hexPrefix(64); }

std::string Hash256::hexPrefix(std::size_t n) const {
    std::string s;
    s.reserve(n);
    for (std::size_t i = 0; i < n && i < 64; ++i) {
        const std::uint8_t b = bytes[i / 2];
        s += kHex[(i % 2 == 0) ? (b >> 4) : (b & 0xF)];
    }
    return s;
}

std::optional<Hash256> Hash256::fromHex(std::string_view s) {
    if (s.size() != 64) return std::nullopt;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    Hash256 h;
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = nib(s[2 * i]), lo = nib(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        h.bytes[i] = static_cast<std::uint8_t>(hi << 4 | lo);
    }
    return h;
}

struct Hasher::State {
    blake3_hasher h;
};

Hasher::Hasher() : state_(std::make_unique<State>()) { blake3_hasher_init(&state_->h); }
Hasher::~Hasher() = default;
Hasher::Hasher(const Hasher& o) : state_(std::make_unique<State>(*o.state_)) {}
Hasher& Hasher::operator=(const Hasher& o) {
    if (this != &o) state_ = std::make_unique<State>(*o.state_);
    return *this;
}
Hasher::Hasher(Hasher&&) noexcept = default;
Hasher& Hasher::operator=(Hasher&&) noexcept = default;

Hasher& Hasher::field(std::string_view tag, std::span<const std::byte> value) {
    putLe(state_->h, tag.size(), 4);
    blake3_hasher_update(&state_->h, tag.data(), tag.size());
    putLe(state_->h, value.size(), 8);
    blake3_hasher_update(&state_->h, value.data(), value.size());
    return *this;
}

Hasher& Hasher::field(std::string_view tag, std::string_view value) {
    return field(tag, std::as_bytes(std::span(value.data(), value.size())));
}

Hasher& Hasher::field(std::string_view tag, std::uint64_t value) {
    std::byte buf[8];
    for (int i = 0; i < 8; ++i) buf[i] = static_cast<std::byte>(value >> (8 * i));
    return field(tag, std::span<const std::byte>(buf, 8));
}

Hasher& Hasher::field(std::string_view tag, const Hash256& value) {
    return field(tag, std::as_bytes(std::span(value.bytes)));
}

Hasher& Hasher::update(std::span<const std::byte> data) {
    blake3_hasher_update(&state_->h, data.data(), data.size());
    return *this;
}

Hash256 Hasher::finish() const {
    Hash256 out;
    blake3_hasher_finalize(&state_->h, out.bytes.data(), out.bytes.size());
    return out;
}

Hash256 hashBytes(std::string_view data) {
    Hasher h;
    h.update(std::as_bytes(std::span(data.data(), data.size())));
    return h.finish();
}

diag::Result<Hash256> hashFile(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        auto u8 = p.generic_u8string();
        return diag::fail("", std::format("cannot open '{}' for hashing",
                                          std::string(u8.begin(), u8.end())));
    }
    Hasher h;
    std::vector<char> buf(1 << 16);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = in.gcount();
        if (n > 0) h.update(std::as_bytes(std::span(buf.data(), static_cast<std::size_t>(n))));
    }
    return h.finish();
}

}  // namespace cmakeplus::fp
