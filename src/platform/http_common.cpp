#include <cmakeplus/platform/http.hpp>

#include <charconv>

namespace cmakeplus::platform {

std::optional<Url> parseUrl(std::string_view url) {
    Url u;
    const auto sep = url.find("://");
    if (sep == std::string_view::npos) return std::nullopt;
    u.scheme = std::string(url.substr(0, sep));
    if (u.scheme != "http" && u.scheme != "https") return std::nullopt;
    std::string_view rest = url.substr(sep + 3);
    const auto slash = rest.find('/');
    std::string_view authority = rest.substr(0, slash);
    u.path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    if (authority.find('@') != std::string_view::npos) return std::nullopt;  // no credentials in URLs
    u.port = u.scheme == "https" ? 443 : 80;
    if (!authority.empty() && authority.front() == '[') {  // [IPv6]:port
        const auto close = authority.find(']');
        if (close == std::string_view::npos) return std::nullopt;
        u.host = std::string(authority.substr(1, close - 1));
        authority.remove_prefix(close + 1);
        if (!authority.empty() && authority.front() != ':') return std::nullopt;
    } else {
        const auto colon = authority.find(':');
        u.host = std::string(authority.substr(0, colon));
        authority.remove_prefix(colon == std::string_view::npos ? authority.size() : colon);
    }
    if (!authority.empty()) {
        const std::string_view port = authority.substr(1);
        int p = 0;
        auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), p);
        if (ec != std::errc() || end != port.data() + port.size() || p <= 0 || p > 65535) return std::nullopt;
        u.port = p;
    }
    if (u.host.empty()) return std::nullopt;
    return u;
}

}  // namespace cmakeplus::platform
