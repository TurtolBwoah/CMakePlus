// HTTP client, POSIX: plain sockets for http://, libcurl (or else the curl
// program) for https://.
#include <cmakeplus/platform/fs.hpp>
#include <cmakeplus/platform/http.hpp>
#include <cmakeplus/platform/process.hpp>

#include "../detail/sys.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <format>
#include <memory>
#include <type_traits>

#include <dlfcn.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>

#ifndef MSG_NOSIGNAL  // older macOS SDKs
#define MSG_NOSIGNAL 0
#endif

namespace cmakeplus::platform {

namespace {

using Clock = std::chrono::steady_clock;

class Socket {
public:
    explicit Socket(int fd) : fd_(fd) {}
    ~Socket() {
        if (fd_ >= 0) ::close(fd_);
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    [[nodiscard]] int fd() const { return fd_; }

private:
    int fd_;
};

int remainingMs(Clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return left > 0 ? static_cast<int>(left) : 0;
}

bool waitFor(int fd, short events, Clock::time_point deadline) {
    pollfd p{fd, events, 0};
    while (true) {
        const int r = ::poll(&p, 1, remainingMs(deadline));
        if (r > 0) return true;
        if (r == 0) return false;
        if (errno != EINTR) return false;
    }
}

// A connection to one server, kept open between requests.
class PlainConnection {
public:
    diag::Result<HttpResponse> request(const Url& u, const HttpRequest& req) {
        const auto deadline = Clock::now() + req.timeout;
        const std::string server = std::format("{}:{}", u.host, u.port);
        if (sock_ && server == server_) {
            // The server may have closed an idle connection: then nothing of
            // the answer has come, and a new connection tries again.
            bool stale = false;
            auto r = exchange(u, req, deadline, stale);
            if (r || !stale) return r;
        }
        sock_.reset();
        buffer_.clear();
        if (auto c = connect(u, deadline); !c) return std::unexpected(c.error());
        server_ = server;
        bool stale = false;
        return exchange(u, req, deadline, stale);
    }

private:
    diag::Result<void> connect(const Url& u, Clock::time_point deadline) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        const std::string port = std::to_string(u.port);
        if (int rc = ::getaddrinfo(u.host.c_str(), port.c_str(), &hints, &res); rc != 0)
            return diag::fail("", std::format("cannot resolve {}: {}", u.host, ::gai_strerror(rc)));
        int fd = -1;
        std::string lastError = "no address";
        for (addrinfo* ai = res; ai; ai = ai->ai_next) {
            fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (fd < 0) continue;
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
            if (errno == EINPROGRESS && waitFor(fd, POLLOUT, deadline)) {
                int err = 0;
                socklen_t len = sizeof err;
                ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
                if (err == 0) break;
                lastError = std::strerror(err);
            } else {
                lastError = errno == EINPROGRESS ? "timed out" : std::strerror(errno);
            }
            ::close(fd);
            fd = -1;
        }
        ::freeaddrinfo(res);
        if (fd < 0) return diag::fail("", std::format("cannot connect to {}:{}: {}", u.host, u.port, lastError));
        const int one = 1;
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        sock_ = std::make_unique<Socket>(fd);
        return {};
    }

    // Appends what arrives to buffer_; false at the end of the stream.
    diag::Result<bool> receive(Clock::time_point deadline) {
        char buf[65536];
        while (true) {
            if (!waitFor(sock_->fd(), POLLIN, deadline)) return diag::fail("", "HTTP request timed out while receiving");
            const auto n = ::recv(sock_->fd(), buf, sizeof buf, 0);
            if (n > 0) {
                buffer_.append(buf, static_cast<std::size_t>(n));
                return true;
            }
            if (n == 0) return false;
            if (errno != EAGAIN && errno != EINTR) return diag::fail("", std::format("recv: {}", std::strerror(errno)));
        }
    }

    // Any failure closes the connection. `stale`: it failed before a byte of
    // the answer came.
    diag::Result<HttpResponse> exchange(const Url& u, const HttpRequest& req, Clock::time_point deadline, bool& stale) {
        buffer_.clear();
        bool keep = false;
        auto r = exchangeOnce(u, req, deadline, keep);
        if (!r) stale = buffer_.empty() && Clock::now() < deadline;
        if (!r || !keep) sock_.reset();
        return r;
    }

    diag::Result<HttpResponse> exchangeOnce(const Url& u, const HttpRequest& req, Clock::time_point deadline, bool& keep) {
        std::string msg = std::format("{} {} HTTP/1.1\r\nHost: {}\r\nContent-Length: {}\r\n", req.method, u.path,
                                      u.port == 80 ? u.host : std::format("{}:{}", u.host, u.port), req.body.size());
        for (const auto& [k, v] : req.headers) msg += k + ": " + v + "\r\n";
        msg += "\r\n";
        msg += req.body;
        std::size_t sent = 0;
        while (sent < msg.size()) {
            if (!waitFor(sock_->fd(), POLLOUT, deadline)) return diag::fail("", "HTTP request timed out while sending");
            const auto n = ::send(sock_->fd(), msg.data() + sent, msg.size() - sent, MSG_NOSIGNAL);
            if (n < 0 && errno != EAGAIN && errno != EINTR)
                return diag::fail("", std::format("send: {}", std::strerror(errno)));
            if (n > 0) sent += static_cast<std::size_t>(n);
        }
        // More of the answer, or an error when the server hangs up inside it.
        auto need = [&]() -> diag::Result<void> {
            auto more = receive(deadline);
            if (!more) return std::unexpected(more.error());
            if (!*more) return diag::fail("", "the server closed the connection inside an HTTP response");
            return {};
        };
        std::size_t headEnd;
        while ((headEnd = buffer_.find("\r\n\r\n")) == std::string::npos) {
            if (buffer_.size() > (1u << 20)) return diag::fail("", "malformed HTTP response");
            if (auto n = need(); !n) return std::unexpected(n.error());
        }
        const auto sp = buffer_.find(' ');
        if (!buffer_.starts_with("HTTP/1.") || sp > headEnd) return diag::fail("", "malformed HTTP response");
        HttpResponse r;
        std::from_chars(buffer_.data() + sp + 1, buffer_.data() + std::min(headEnd, sp + 4), r.status);
        std::string head = buffer_.substr(0, headEnd + 2);
        for (char& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        auto header = [&](std::string_view name) -> std::string {
            const auto at = head.find("\r\n" + std::string(name) + ":");
            if (at == std::string::npos) return {};
            auto from = head.find_first_not_of(" \t", at + name.size() + 3);
            const auto to = head.find("\r\n", at + 2);
            if (from == std::string::npos || from >= to) return {};
            return head.substr(from, head.find_last_not_of(" \t", to - 1) + 1 - from);
        };
        r.contentEncoding = header("content-encoding");
        keep = head.starts_with("http/1.1") && header("connection") != "close";
        std::size_t pos = headEnd + 4;
        if (req.method == "HEAD" || r.status == 204 || r.status == 304) return r;
        if (header("transfer-encoding") == "chunked") {
            while (true) {
                std::size_t eol;
                while ((eol = buffer_.find("\r\n", pos)) == std::string::npos)
                    if (auto n = need(); !n) return std::unexpected(n.error());
                std::size_t len = 0;
                if (std::from_chars(buffer_.data() + pos, buffer_.data() + eol, len, 16).ec != std::errc() || len > (1ull << 40))
                    return diag::fail("", "malformed HTTP response");
                pos = eol + 2;
                if (len == 0) break;
                while (buffer_.size() < pos + len + 2)
                    if (auto n = need(); !n) return std::unexpected(n.error());
                r.body.append(buffer_, pos, len);
                pos += len + 2;
            }
            // Trailers (none, usually) up to the empty line.
            while (true) {
                std::size_t eol;
                while ((eol = buffer_.find("\r\n", pos)) == std::string::npos)
                    if (auto n = need(); !n) return std::unexpected(n.error());
                if (eol == pos) break;
                pos = eol + 2;
            }
        } else if (const std::string cl = header("content-length"); !cl.empty()) {
            std::size_t len = 0;
            if (std::from_chars(cl.data(), cl.data() + cl.size(), len).ec != std::errc() || len > (1ull << 40))
                return diag::fail("", "malformed HTTP response");
            while (buffer_.size() < pos + len)
                if (auto n = need(); !n) return std::unexpected(n.error());
            r.body = buffer_.substr(pos, len);
        } else {
            keep = false;
            while (true) {
                auto more = receive(deadline);
                if (!more) return std::unexpected(more.error());
                if (!*more) break;
            }
            r.body = buffer_.substr(pos);
        }
        return r;
    }

    std::unique_ptr<Socket> sock_;
    std::string server_;
    std::string buffer_;
};

// https through libcurl, loaded when first needed: connections (and their TLS
// handshakes) are reused, unlike with the curl program. The few names below
// are libcurl's stable ABI (libcurl.so.4 since 2006).
class LibCurl {
public:
    static const LibCurl* get() {
        static const LibCurl lib;
        return lib.ok_ ? &lib : nullptr;
    }
    using Write = std::size_t (*)(char*, std::size_t, std::size_t, void*);
    void* (*init)() = nullptr;
    void (*cleanup)(void*) = nullptr;
    void (*reset)(void*) = nullptr;
    int (*setopt)(void*, int, ...) = nullptr;
    int (*perform)(void*) = nullptr;
    int (*getinfo)(void*, int, ...) = nullptr;
    const char* (*strerror)(int) = nullptr;
    void* (*append)(void*, const char*) = nullptr;
    void (*freeList)(void*) = nullptr;

private:
    LibCurl() {
        void* so = nullptr;
        for (const char* name : {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.4.dylib", "libcurl.so"})
            if (!so) so = ::dlopen(name, RTLD_NOW | RTLD_LOCAL);
        if (!so) return;
        int (*globalInit)(long) = nullptr;
        auto load = [&](auto& f, const char* name) {
            f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(::dlsym(so, name));
            return f != nullptr;
        };
        ok_ = load(globalInit, "curl_global_init") && load(init, "curl_easy_init") && load(cleanup, "curl_easy_cleanup") &&
              load(reset, "curl_easy_reset") && load(setopt, "curl_easy_setopt") && load(perform, "curl_easy_perform") &&
              load(getinfo, "curl_easy_getinfo") && load(strerror, "curl_easy_strerror") &&
              load(append, "curl_slist_append") && load(freeList, "curl_slist_free_all") && globalInit(3) == 0;
    }
    bool ok_ = false;
};

class CurlConnection {
public:
    explicit CurlConnection(const LibCurl& c) : c_(c), h_(c.init()) {}
    ~CurlConnection() {
        if (h_) c_.cleanup(h_);
    }
    CurlConnection(const CurlConnection&) = delete;
    CurlConnection& operator=(const CurlConnection&) = delete;

    diag::Result<HttpResponse> request(const HttpRequest& req) {
        if (!h_) return diag::fail("", "curl_easy_init failed");
        c_.reset(h_);  // options only; the connection stays
        HttpResponse r;
        const LibCurl::Write onBody = [](char* p, std::size_t size, std::size_t n, void* to) {
            static_cast<HttpResponse*>(to)->body.append(p, size * n);
            return size * n;
        };
        const LibCurl::Write onHeader = [](char* p, std::size_t size, std::size_t n, void* to) {
            std::string line(p, size * n);
            for (char& ch : line) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            constexpr std::string_view kName = "content-encoding:";
            if (line.starts_with(kName)) {
                const auto from = line.find_first_not_of(" \t", kName.size());
                const auto to2 = line.find_last_not_of(" \t\r\n");
                if (from != std::string::npos && from <= to2)
                    static_cast<HttpResponse*>(to)->contentEncoding = line.substr(from, to2 + 1 - from);
            }
            return size * n;
        };
        const long ms = static_cast<long>(req.timeout.count());
        c_.setopt(h_, 10002 /*URL*/, req.url.c_str());
        c_.setopt(h_, 99 /*NOSIGNAL*/, 1L);
        c_.setopt(h_, 155 /*TIMEOUT_MS*/, ms);
        c_.setopt(h_, 156 /*CONNECTTIMEOUT_MS*/, ms);
        c_.setopt(h_, 20011 /*WRITEFUNCTION*/, onBody);
        c_.setopt(h_, 10001 /*WRITEDATA*/, &r);
        c_.setopt(h_, 20079 /*HEADERFUNCTION*/, onHeader);
        c_.setopt(h_, 10029 /*HEADERDATA*/, &r);
        // The certificate variables of the curl program.
        for (const char* v : {"CURL_CA_BUNDLE", "SSL_CERT_FILE"})
            if (const auto ca = getEnv(v); ca && !ca->empty()) {
                c_.setopt(h_, 10065 /*CAINFO*/, ca->c_str());
                break;
            }
        void* headers = c_.append(nullptr, "Expect:");  // no 100-continue round trip
        for (const auto& [k, v] : req.headers) headers = c_.append(headers, (k + ": " + v).c_str());
        c_.setopt(h_, 10023 /*HTTPHEADER*/, headers);
        if (req.method == "HEAD") c_.setopt(h_, 44 /*NOBODY*/, 1L);
        if (req.method == "PUT") {
            c_.setopt(h_, 10015 /*POSTFIELDS*/, req.body.data());
            c_.setopt(h_, 30120 /*POSTFIELDSIZE_LARGE*/, static_cast<std::int64_t>(req.body.size()));
            c_.setopt(h_, 10036 /*CUSTOMREQUEST*/, "PUT");
        }
        const int rc = c_.perform(h_);
        c_.freeList(headers);
        if (rc != 0) return diag::fail("", std::format("{}: {}", req.url, c_.strerror(rc)));
        long status = 0;
        c_.getinfo(h_, 0x200002 /*RESPONSE_CODE*/, &status);
        r.status = static_cast<int>(status);
        return r;
    }

private:
    const LibCurl& c_;
    void* h_;
};

// https through the curl program, without libcurl: TLS, proxies and certificates as the system has them.
diag::Result<HttpResponse> viaCurl(const HttpRequest& req) {
    const auto curl = findOnPath("curl");
    if (!curl) return diag::fail("", "https:// remote caches need the curl program on POSIX systems");
    static std::atomic<unsigned> counter{0};
    const auto tmp = std::filesystem::temp_directory_path() /
                     std::format("cmakeplus-http-{}-{}", detail::currentProcessId(), counter.fetch_add(1));
    const auto bodyIn = tmp.string() + ".in", bodyOut = tmp.string() + ".out";
    ProcessSpec spec;
    spec.exe = *curl;
    spec.args = {"-sS", "-o", bodyOut, "-w", "%{http_code}", "-X", req.method,
                 "--max-time", std::to_string(std::max<long long>(1, req.timeout.count() / 1000))};
    if (req.method == "HEAD") spec.args = {"-sS", "-I", "-o", bodyOut, "-w", "%{http_code}", "--max-time",
                                           std::to_string(std::max<long long>(1, req.timeout.count() / 1000))};
    if (!req.body.empty() || req.method == "PUT") {
        if (auto w = atomicWrite(bodyIn, req.body); !w) return std::unexpected(w.error());
        spec.args.insert(spec.args.end(), {"--data-binary", "@" + bodyIn});
    }
    for (const auto& [k, v] : req.headers) spec.args.insert(spec.args.end(), {"-H", k + ": " + v});
    spec.args.push_back(req.url);
    spec.captureOutput = true;
    auto r = runProcess(spec);
    std::error_code ec;
    std::filesystem::remove(bodyIn, ec);
    if (!r) return std::unexpected(r.error());
    HttpResponse out;
    if (r->exitCode != 0 || std::from_chars(r->output.data(), r->output.data() + r->output.size(), out.status).ec !=
                                std::errc()) {
        std::filesystem::remove(bodyOut, ec);
        return diag::fail("", "curl: " + r->output);
    }
    if (req.method != "HEAD")
        if (auto b = readFile(bodyOut)) out.body = std::move(*b);
    std::filesystem::remove(bodyOut, ec);
    return out;
}

}  // namespace

struct HttpClient::Impl {
    PlainConnection plain;
    std::unique_ptr<CurlConnection> curl;
};

HttpClient::HttpClient() : impl_(std::make_unique<Impl>()) {}
HttpClient::~HttpClient() = default;
HttpClient::HttpClient(HttpClient&&) noexcept = default;
HttpClient& HttpClient::operator=(HttpClient&&) noexcept = default;

diag::Result<HttpResponse> HttpClient::request(const HttpRequest& request) {
    const auto u = parseUrl(request.url);
    if (!u) return diag::fail("", std::format("not an http(s) URL: {}", request.url));
    if (u->scheme != "https") return impl_->plain.request(*u, request);
    const LibCurl* lib = LibCurl::get();
    if (!lib) return viaCurl(request);
    if (!impl_->curl) impl_->curl = std::make_unique<CurlConnection>(*lib);
    return impl_->curl->request(request);
}

}  // namespace cmakeplus::platform
