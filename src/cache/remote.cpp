#include <windhover/cache/remote.hpp>

#include <windhover/platform/http.hpp>

#include <algorithm>
#include <format>

#define ZSTD_STATIC_LINKING_ONLY  // ZSTD_decompressBound (vendored, statically linked)
#include <zstd.h>

namespace windhover::cache {

namespace {

// ---- protobuf wire format (varints, length-delimited fields)

void varint(std::string& out, std::uint64_t v) {
    while (v >= 0x80) {
        out += static_cast<char>((v & 0x7f) | 0x80);
        v >>= 7;
    }
    out += static_cast<char>(v);
}

void tag(std::string& out, int field, int wire) { varint(out, (static_cast<std::uint64_t>(field) << 3) | static_cast<std::uint64_t>(wire)); }

void bytesField(std::string& out, int field, std::string_view v) {
    tag(out, field, 2);
    varint(out, v.size());
    out += v;
}

std::string digestMessage(const RemoteDigest& d) {
    std::string m;
    bytesField(m, 1, d.sha256.hex());
    if (d.size) {
        tag(m, 2, 0);
        varint(m, d.size);
    }
    return m;
}

struct Parser {
    std::string_view s;
    std::size_t pos = 0;
    bool ok = true;

    std::uint64_t varint() {
        std::uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            if (pos >= s.size()) {
                ok = false;
                return 0;
            }
            const auto b = static_cast<unsigned char>(s[pos++]);
            v |= static_cast<std::uint64_t>(b & 0x7f) << shift;
            if (!(b & 0x80)) return v;
        }
        ok = false;
        return 0;
    }
    std::string_view bytes() {
        const auto n = varint();
        if (!ok || n > s.size() - pos) {
            ok = false;
            return {};
        }
        auto v = s.substr(pos, n);
        pos += n;
        return v;
    }
    void skip(int wire) {
        switch (wire) {
            case 0: (void)varint(); break;
            case 1: pos + 8 <= s.size() ? (void)(pos += 8) : (void)(ok = false); break;
            case 2: (void)bytes(); break;
            case 5: pos + 4 <= s.size() ? (void)(pos += 4) : (void)(ok = false); break;
            default: ok = false;
        }
    }
    [[nodiscard]] bool done() const { return pos >= s.size(); }
};

std::optional<RemoteDigest> parseDigest(std::string_view m) {
    Parser p{m};
    RemoteDigest d;
    bool haveHash = false;
    while (p.ok && !p.done()) {
        const auto t = p.varint();
        const int field = static_cast<int>(t >> 3), wire = static_cast<int>(t & 7);
        if (field == 1 && wire == 2) {
            auto h = fp::Hash256::fromHex(p.bytes());
            if (!h) return std::nullopt;
            d.sha256 = *h;
            haveHash = true;
        } else if (field == 2 && wire == 0) {
            d.size = p.varint();
        } else {
            p.skip(wire);
        }
    }
    if (!p.ok || !haveHash) return std::nullopt;
    return d;
}

std::optional<RemoteFile> parseOutputFile(std::string_view m) {
    Parser p{m};
    RemoteFile f;
    bool haveDigest = false;
    while (p.ok && !p.done()) {
        const auto t = p.varint();
        const int field = static_cast<int>(t >> 3), wire = static_cast<int>(t & 7);
        if (field == 1 && wire == 2) {
            f.path = std::string(p.bytes());
        } else if (field == 2 && wire == 2) {
            auto d = parseDigest(p.bytes());
            if (!d) return std::nullopt;
            f.digest = *d;
            haveDigest = true;
        } else if (field == 4 && wire == 0) {
            f.executable = p.varint() != 0;
        } else if (field == 5 && wire == 2) {
            f.contents = std::string(p.bytes());
        } else {
            p.skip(wire);
        }
    }
    if (!p.ok || !haveDigest || f.path.empty()) return std::nullopt;
    return f;
}

// `size` is what the digest promises: a server cannot make us allocate more
// than the frames can hold.
std::optional<std::string> decompress(std::string_view frames, std::uint64_t size) {
    const unsigned long long bound = ZSTD_decompressBound(frames.data(), frames.size());
    if (bound == ZSTD_CONTENTSIZE_ERROR || size > bound) return std::nullopt;
    std::string out(static_cast<std::size_t>(size), '\0');
    const std::size_t n = ZSTD_decompress(out.data(), out.size(), frames.data(), frames.size());
    if (ZSTD_isError(n) || n != out.size()) return std::nullopt;
    return out;
}

}  // namespace

std::string encodeProto(const RemoteResult& r) {
    std::string out;
    for (const auto& f : r.outputs) {
        std::string m;
        bytesField(m, 1, f.path);
        bytesField(m, 2, digestMessage(f.digest));
        if (f.executable) {
            tag(m, 4, 0);
            varint(m, 1);
        }
        if (f.contents) bytesField(m, 5, *f.contents);
        bytesField(out, 2, m);
    }
    if (r.exitCode != 0) {
        tag(out, 4, 0);
        varint(out, static_cast<std::uint64_t>(static_cast<std::int64_t>(r.exitCode)));
    }
    if (r.stdoutDigest) bytesField(out, 6, digestMessage(*r.stdoutDigest));
    return out;
}

std::optional<RemoteResult> decodeProto(std::string_view bytes) {
    Parser p{bytes};
    RemoteResult r;
    while (p.ok && !p.done()) {
        const auto t = p.varint();
        const int field = static_cast<int>(t >> 3), wire = static_cast<int>(t & 7);
        if (field == 2 && wire == 2) {
            auto f = parseOutputFile(p.bytes());
            if (!f) return std::nullopt;
            r.outputs.push_back(std::move(*f));
        } else if (field == 4 && wire == 0) {
            r.exitCode = static_cast<int>(static_cast<std::int64_t>(p.varint()));
        } else if (field == 6 && wire == 2) {
            auto d = parseDigest(p.bytes());
            if (!d) return std::nullopt;
            r.stdoutDigest = *d;
        } else {
            p.skip(wire);
        }
    }
    if (!p.ok) return std::nullopt;
    return r;
}

fp::Hash256 manifestKey(const fp::Hash256& k1) {
    fp::Hasher h;
    h.field("windhover-manifest", k1);
    return h.finish();
}

// ---------------------------------------------------------------- Remote

struct Remote::Response {
    int status = 0;
    std::string body;
    std::string encoding;
};

Remote::Remote(std::string base, std::string token, bool writable)
    : base_(std::move(base)), token_(std::move(token)), writable_(writable) {
    while (base_.ends_with('/')) base_.pop_back();
}

std::optional<Remote::Response> Remote::call(std::string_view method, const std::string& path, std::string body, std::uint64_t size) {
    if (failed_) return std::nullopt;
    platform::HttpRequest req;
    req.method = std::string(method);
    req.url = base_ + path;
    req.timeout = std::chrono::seconds(15 + std::max<std::uint64_t>(size, body.size()) / 1'000'000);
    req.body = std::move(body);
    if (!token_.empty()) req.headers.emplace_back("Authorization", "Bearer " + token_);
    // bazel-remote stores blobs compressed and can send them that way.
    if (method == "GET" && path.starts_with("/cas/")) req.headers.emplace_back("Accept-Encoding", "zstd");
    if (method == "PUT") req.headers.emplace_back("Content-Type", "application/octet-stream");
    auto r = http_.request(req);
    if (!r) {
        failed_ = true;
        error_ = r.error().message;
        return std::nullopt;
    }
    if (r->status >= 500 || r->status == 401 || r->status == 403) {
        failed_ = true;
        error_ = std::format("{} {} answered HTTP {}", method, req.url, r->status);
        return std::nullopt;
    }
    return Response{r->status, std::move(r->body), std::move(r->contentEncoding)};
}

std::optional<RemoteResult> Remote::getAction(const fp::Hash256& key) {
    auto r = call("GET", "/ac/" + key.hex(), {});
    if (!r || r->status != 200) return std::nullopt;
    return decodeProto(r->body);
}

std::optional<std::string> Remote::getBlob(const RemoteDigest& d) {
    auto r = call("GET", "/cas/" + d.sha256.hex(), {}, std::min<std::uint64_t>(d.size, 1'000'000'000));
    if (!r || r->status != 200) return std::nullopt;
    if (r->encoding == "zstd") {
        auto plain = decompress(r->body, d.size);
        if (!plain) return std::nullopt;
        r->body = std::move(*plain);
    }
    if (r->body.size() != d.size || fp::sha256(r->body) != d.sha256) return std::nullopt;
    return std::move(r->body);
}

std::optional<RemoteDigest> Remote::putBlob(std::string_view content) {
    RemoteDigest d{fp::sha256(content), content.size()};
    const std::string path = "/cas/" + d.sha256.hex();
    if (auto head = call("HEAD", path, {}); head && head->status == 200) return d;
    auto r = call("PUT", path, std::string(content));
    if (!r || (r->status != 200 && r->status != 201 && r->status != 204)) return std::nullopt;
    return d;
}

std::optional<RemoteFile> Remote::putFile(std::string path, std::string_view content, bool executable) {
    constexpr std::size_t kMaxInMessage = 32 * 1024;
    if (!content.empty() && content.size() <= kMaxInMessage)
        return RemoteFile{std::move(path), {fp::sha256(content), content.size()}, executable, std::string(content)};
    auto d = putBlob(content);
    if (!d) return std::nullopt;
    return RemoteFile{std::move(path), *d, executable, std::nullopt};
}

std::optional<std::string> Remote::contentOf(const RemoteFile& f) {
    if (!f.contents) return getBlob(f.digest);
    if (f.contents->size() != f.digest.size || fp::sha256(*f.contents) != f.digest.sha256) return std::nullopt;
    return f.contents;
}

bool Remote::putAction(const fp::Hash256& key, const RemoteResult& r) {
    auto resp = call("PUT", "/ac/" + key.hex(), encodeProto(r));
    return resp && (resp->status == 200 || resp->status == 201 || resp->status == 204);
}

}  // namespace windhover::cache
