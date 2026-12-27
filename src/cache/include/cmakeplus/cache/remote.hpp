// Remote cache over the HTTP cache protocol of bazel-remote and REAPI HTTP
// front ends (Doc 7 §7.10, decision D4):
//   GET/PUT/HEAD <base>/cas/<sha256>   blobs, named by their SHA-256
//   GET/PUT      <base>/ac/<key>       REAPI ActionResult protobuf messages
// Our action keys are BLAKE3 (64 hex digits, like a SHA-256 action digest).
// A compile's manifest (K1 -> candidate header sets) is a CAS blob named by
// an AC entry under manifestKey(K1), as Doc 7 §7.10 describes.
#pragma once

#include <cmakeplus/fp/hash.hpp>
#include <cmakeplus/platform/http.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cmakeplus::cache {

struct RemoteDigest {
    fp::Hash256 sha256;
    std::uint64_t size = 0;
    friend bool operator==(const RemoteDigest&, const RemoteDigest&) = default;
};

struct RemoteFile {
    std::string path;
    RemoteDigest digest;
    bool executable = false;
    // Small files travel inside the message (OutputFile.contents): no request
    // of their own.
    std::optional<std::string> contents{};
    friend bool operator==(const RemoteFile&, const RemoteFile&) = default;
};

// The subset of build.bazel.remote.execution.v2.ActionResult we use.
struct RemoteResult {
    std::vector<RemoteFile> outputs;   // field 2, OutputFile {path 1, digest 2, is_executable 4, contents 5}
    int exitCode = 0;                  // field 4
    std::optional<RemoteDigest> stdoutDigest;  // field 6
    friend bool operator==(const RemoteResult&, const RemoteResult&) = default;
};

[[nodiscard]] std::string encodeProto(const RemoteResult& r);
// Unknown fields are skipped; malformed messages give nullopt.
[[nodiscard]] std::optional<RemoteResult> decodeProto(std::string_view bytes);

// The AC key under which K1's manifest is published.
[[nodiscard]] fp::Hash256 manifestKey(const fp::Hash256& k1);

class Remote {
public:
    // base: "http(s)://host[:port][/prefix]"; token: sent as a bearer token if set.
    Remote(std::string base, std::string token, bool writable);

    [[nodiscard]] bool writable() const noexcept { return writable_; }
    // A transport error marks the remote as failed for the rest of this process.
    [[nodiscard]] bool failed() const noexcept { return failed_; }
    [[nodiscard]] const std::string& lastError() const noexcept { return error_; }

    [[nodiscard]] std::optional<RemoteResult> getAction(const fp::Hash256& key);
    // Verifies the SHA-256 and size; a mismatch is a miss.
    [[nodiscard]] std::optional<std::string> getBlob(const RemoteDigest& d);
    // Uploads unless the remote already has it. Returns its digest, or nullopt on failure.
    [[nodiscard]] std::optional<RemoteDigest> putBlob(std::string_view content);
    // A file of an action result: small ones go into the result itself, others
    // are uploaded as blobs. contentOf verifies the digest of both.
    [[nodiscard]] std::optional<RemoteFile> putFile(std::string path, std::string_view content, bool executable);
    [[nodiscard]] std::optional<std::string> contentOf(const RemoteFile& f);
    [[nodiscard]] bool putAction(const fp::Hash256& key, const RemoteResult& r);

private:
    struct Response;
    [[nodiscard]] std::optional<Response> call(std::string_view method, const std::string& path, std::string body, std::uint64_t size = 0);

    platform::HttpClient http_;
    std::string base_, token_;
    bool writable_ = false;
    bool failed_ = false;
    std::string error_;
};

}  // namespace cmakeplus::cache
