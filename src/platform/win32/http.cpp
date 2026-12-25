// HTTP client, Windows: WinHTTP (http and https; system proxy settings and
// certificate store).
#include <cmakeplus/platform/http.hpp>

#include <format>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>

#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#endif

namespace cmakeplus::platform {

namespace {

std::wstring wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

struct Handle {
    HINTERNET h = nullptr;
    explicit Handle(HINTERNET x) : h(x) {}
    ~Handle() {
        if (h) ::WinHttpCloseHandle(h);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

diag::Unexpected lastError(std::string_view what) {
    return diag::fail("", std::format("{} failed (WinHTTP error {})", what, ::GetLastError()));
}

}  // namespace

// WinHTTP keeps the connection open while the session and connection handles live.
struct HttpClient::Impl {
    std::unique_ptr<Handle> session, connection;
    std::string server;
};

HttpClient::HttpClient() : impl_(std::make_unique<Impl>()) {}
HttpClient::~HttpClient() {
    if (impl_) impl_->connection.reset();
}
HttpClient::HttpClient(HttpClient&&) noexcept = default;
HttpClient& HttpClient::operator=(HttpClient&&) noexcept = default;

diag::Result<HttpResponse> HttpClient::request(const HttpRequest& req) {
    const auto u = parseUrl(req.url);
    if (!u) return diag::fail("", std::format("not an http(s) URL: {}", req.url));
    if (!impl_->session) {
        auto session = std::make_unique<Handle>(::WinHttpOpen(L"cmakeplus", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
        if (!session->h) return lastError("WinHttpOpen");
        impl_->session = std::move(session);
    }
    const int ms = static_cast<int>(req.timeout.count());
    ::WinHttpSetTimeouts(impl_->session->h, ms, ms, ms, ms);
    const std::string server = std::format("{}:{}", u->host, u->port);
    if (!impl_->connection || impl_->server != server) {
        auto connection = std::make_unique<Handle>(
            ::WinHttpConnect(impl_->session->h, wide(u->host).c_str(), static_cast<INTERNET_PORT>(u->port), 0));
        if (!connection->h) return lastError("WinHttpConnect");
        impl_->connection = std::move(connection);
        impl_->server = server;
    }
    Handle request(::WinHttpOpenRequest(impl_->connection->h, wide(req.method).c_str(), wide(u->path).c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        u->scheme == "https" ? WINHTTP_FLAG_SECURE : 0));
    if (!request.h) return lastError("WinHttpOpenRequest");
    std::wstring headers;
    for (const auto& [k, v] : req.headers) headers += wide(k + ": " + v + "\r\n");
    if (!::WinHttpSendRequest(request.h, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                              headers.empty() ? 0 : static_cast<DWORD>(-1L),
                              req.body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(req.body.data()),
                              static_cast<DWORD>(req.body.size()), static_cast<DWORD>(req.body.size()), 0))
        return lastError("WinHttpSendRequest");
    if (!::WinHttpReceiveResponse(request.h, nullptr)) return lastError("WinHttpReceiveResponse");
    HttpResponse r;
    DWORD status = 0, size = sizeof status;
    if (!::WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                               WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
        return lastError("WinHttpQueryHeaders");
    r.status = static_cast<int>(status);
    wchar_t encoding[64] = {};
    DWORD encodingSize = sizeof encoding;
    if (::WinHttpQueryHeaders(request.h, WINHTTP_QUERY_CONTENT_ENCODING, WINHTTP_HEADER_NAME_BY_INDEX, encoding,
                              &encodingSize, WINHTTP_NO_HEADER_INDEX))
        for (const wchar_t* c = encoding; *c; ++c) r.contentEncoding += static_cast<char>(*c < 128 ? ::towlower(*c) : '?');
    if (req.method == "HEAD") return r;
    while (true) {
        DWORD avail = 0;
        if (!::WinHttpQueryDataAvailable(request.h, &avail)) return lastError("WinHttpQueryDataAvailable");
        if (avail == 0) break;
        const std::size_t old = r.body.size();
        r.body.resize(old + avail);
        DWORD read = 0;
        if (!::WinHttpReadData(request.h, r.body.data() + old, avail, &read)) return lastError("WinHttpReadData");
        r.body.resize(old + read);
        if (read == 0) break;
    }
    return r;
}

}  // namespace cmakeplus::platform
