// A minimal HTTP/1.1 client for the remote cache (Doc 7 §7.10): one request
// per call, no redirects, whole bodies in memory.
//   POSIX:   http:// over sockets; https:// through the curl program.
//   Windows: WinHTTP (http and https, system proxy and certificates).
#pragma once

#include <cmakeplus/diag/error.hpp>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cmakeplus::platform {

struct HttpRequest {
    std::string method = "GET";  // GET, PUT, HEAD
    std::string url;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    std::chrono::milliseconds timeout{10000};
};

struct HttpResponse {
    int status = 0;
    std::string body;
    std::string contentEncoding;  // lower case; empty when the body is as is
};

// Transport errors (no connection, timeout, bad URL) are errors; any HTTP
// status, 404 included, is a response.
//
// One client keeps its connection open between requests to the same server,
// so only the first one pays for connecting. Not thread-safe: one per thread.
class HttpClient {
public:
    HttpClient();
    ~HttpClient();
    HttpClient(HttpClient&&) noexcept;
    HttpClient& operator=(HttpClient&&) noexcept;
    [[nodiscard]] diag::Result<HttpResponse> request(const HttpRequest& request);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct Url {
    std::string scheme;  // "http" or "https"
    std::string host;
    int port = 0;
    std::string path;  // starts with '/'
};
[[nodiscard]] std::optional<Url> parseUrl(std::string_view url);

}  // namespace cmakeplus::platform
