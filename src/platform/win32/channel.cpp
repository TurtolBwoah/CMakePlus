#include <windhover/platform/channel.hpp>

namespace windhover::platform {

namespace {
std::unexpected<diag::Error> missing() { return diag::fail("", "not available on Windows yet"); }
}  // namespace

diag::Result<Channel> Channel::spawn(const std::vector<std::string>&) { return missing(); }
diag::Result<Channel> Channel::stdio() { return missing(); }
std::optional<Channel> Channel::connect(const std::string&) { return std::nullopt; }
Channel::~Channel() = default;
bool Channel::send(std::string_view) { return false; }
bool Channel::sendRaw(std::string_view) { return false; }
std::optional<std::string> Channel::receive() { return std::nullopt; }
void Channel::shutdown() noexcept {}

diag::Result<LocalServer> LocalServer::open() { return missing(); }
std::optional<Channel> LocalServer::accept() { return std::nullopt; }
void LocalServer::stop() noexcept {}
LocalServer::~LocalServer() = default;

}  // namespace windhover::platform
