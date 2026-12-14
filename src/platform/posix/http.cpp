// HTTP client, POSIX: plain sockets for http://, the curl program for https://.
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

#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>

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

diag::Result<HttpResponse> plainHttp(const Url& u, const HttpRequest& req) {
    const auto deadline = Clock::now() + req.timeout;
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
    Socket sock(fd);

    std::string msg = std::format("{} {} HTTP/1.1\r\nHost: {}\r\nConnection: close\r\nContent-Length: {}\r\n",
                                  req.method, u.path, u.port == 80 ? u.host : std::format("{}:{}", u.host, u.port),
                                  req.body.size());
    for (const auto& [k, v] : req.headers) msg += k + ": " + v + "\r\n";
    msg += "\r\n";
    msg += req.body;
    std::size_t sent = 0;
    while (sent < msg.size()) {
        if (!waitFor(fd, POLLOUT, deadline)) return diag::fail("", "HTTP request timed out while sending");
        const auto n = ::send(fd, msg.data() + sent, msg.size() - sent, MSG_NOSIGNAL);
        if (n < 0 && errno != EAGAIN && errno != EINTR) return diag::fail("", std::format("send: {}", std::strerror(errno)));
        if (n > 0) sent += static_cast<std::size_t>(n);
    }
    std::string in;
    char buf[65536];
    while (true) {
        if (!waitFor(fd, POLLIN, deadline)) return diag::fail("", "HTTP request timed out while receiving");
        const auto n = ::recv(fd, buf, sizeof buf, 0);
        if (n == 0) break;
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            return diag::fail("", std::format("recv: {}", std::strerror(errno)));
        }
        in.append(buf, static_cast<std::size_t>(n));
    }
    // Status line, headers, body (Content-Length or chunked or until close).
    const auto headEnd = in.find("\r\n\r\n");
    if (!in.starts_with("HTTP/1.") || headEnd == std::string::npos) return diag::fail("", "malformed HTTP response");
    HttpResponse r;
    const auto sp = in.find(' ');
    std::from_chars(in.data() + sp + 1, in.data() + std::min(in.size(), sp + 4), r.status);
    std::string head = in.substr(0, headEnd);
    for (char& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::string body = in.substr(headEnd + 4);
    if (head.find("transfer-encoding: chunked") != std::string::npos) {
        std::string out;
        std::size_t pos = 0;
        while (pos < body.size()) {
            const auto eol = body.find("\r\n", pos);
            if (eol == std::string::npos) break;
            std::size_t len = 0;
            std::from_chars(body.data() + pos, body.data() + eol, len, 16);
            if (len == 0) break;
            out.append(body, eol + 2, len);
            pos = eol + 2 + len + 2;
        }
        body = std::move(out);
    } else if (auto cl = head.find("content-length:"); cl != std::string::npos) {
        std::size_t len = 0;
        std::size_t p = cl + 15;
        while (p < head.size() && head[p] == ' ') ++p;
        std::from_chars(head.data() + p, head.data() + head.size(), len);
        if (req.method != "HEAD" && body.size() > len) body.resize(len);
    }
    r.body = req.method == "HEAD" ? std::string() : std::move(body);
    return r;
}

// https through curl: TLS, proxies and certificates as the system has them.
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

diag::Result<HttpResponse> httpRequest(const HttpRequest& request) {
    const auto u = parseUrl(request.url);
    if (!u) return diag::fail("", std::format("not an http(s) URL: {}", request.url));
    if (u->scheme == "https") return viaCurl(request);
    return plainHttp(*u, request);
}

}  // namespace cmakeplus::platform
