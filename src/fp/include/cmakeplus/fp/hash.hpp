// Content hashing with canonical field encoding (BLAKE3).
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace cmakeplus::fp {

struct Hash256 {
    std::array<std::uint8_t, 32> bytes{};

    [[nodiscard]] std::string hex() const;
    // The first `n` hex digits (n <= 64), for short names such as object prefixes.
    [[nodiscard]] std::string hexPrefix(std::size_t n) const;
    [[nodiscard]] static std::optional<Hash256> fromHex(std::string_view s);

    friend bool operator==(const Hash256&, const Hash256&) = default;
    friend auto operator<=>(const Hash256&, const Hash256&) = default;
};

// Streaming hasher. Every field is encoded as
//   u32le(len(tag)) tag u64le(len(value)) value
// so that concatenation ambiguities ("ab"+"c" vs "a"+"bc") cannot collide
// (Doc 4 §4.A.5).
class Hasher {
public:
    Hasher();
    ~Hasher();
    Hasher(const Hasher&);
    Hasher& operator=(const Hasher&);
    Hasher(Hasher&&) noexcept;
    Hasher& operator=(Hasher&&) noexcept;

    Hasher& field(std::string_view tag, std::span<const std::byte> value);
    Hasher& field(std::string_view tag, std::string_view value);
    Hasher& field(std::string_view tag, std::uint64_t value);
    Hasher& field(std::string_view tag, const Hash256& value);

    // Raw, unframed bytes (for hashing file contents).
    Hasher& update(std::span<const std::byte> data);

    [[nodiscard]] Hash256 finish() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

// Plain BLAKE3 of a byte string (no framing).
[[nodiscard]] Hash256 hashBytes(std::string_view data);

// SHA-256 (for remote caches that verify CAS digests; local hashing is BLAKE3).
[[nodiscard]] Hash256 sha256(std::string_view data);

// BLAKE3 of a file's contents.
[[nodiscard]] diag::Result<Hash256> hashFile(const std::filesystem::path& p);

}  // namespace cmakeplus::fp
