// Two-way byte channels: to a child process, to this process's own stdin and
// stdout, and between processes of one user on this computer.
#pragma once

#include <windhover/diag/error.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace windhover::platform {

class Channel {
public:
    // Starts argv[0] (found on PATH) with the channel as its stdin and stdout.
    [[nodiscard]] static diag::Result<Channel> spawn(const std::vector<std::string>& argv);
    // This process's stdin and stdout; stdout then goes to stderr for everything else.
    [[nodiscard]] static diag::Result<Channel> stdio();
    // A LocalServer of this user, by its address.
    [[nodiscard]] static std::optional<Channel> connect(const std::string& address);

    Channel(Channel&& o) noexcept : in_(std::exchange(o.in_, -1)), out_(std::exchange(o.out_, -1)), child_(std::exchange(o.child_, -1)), job_(std::exchange(o.job_, -1)) {}
    Channel& operator=(Channel&& o) noexcept {
        std::swap(in_, o.in_);
        std::swap(out_, o.out_);
        std::swap(child_, o.child_);
        std::swap(job_, o.job_);
        return *this;
    }
    // Closes it and waits for the child, if there is one, to leave.
    ~Channel();

    // Messages: a length, then the bytes. Read by one thread at a time, and
    // written by one at a time. False and nullopt: the other side is gone.
    [[nodiscard]] bool send(std::string_view message);
    [[nodiscard]] std::optional<std::string> receive();
    // Just the bytes, for a shell at the other end.
    [[nodiscard]] bool sendRaw(std::string_view bytes);
    // Ends the receive() of another thread. (On Windows only with a child.)
    void shutdown() noexcept;

private:
    friend class LocalServer;
#ifdef _WIN32
    using Handle = std::intptr_t;
#else
    using Handle = int;
#endif
    Channel(Handle in, Handle out, Handle child) : in_(in), out_(out), child_(child) {}
    Handle in_ = -1, out_ = -1, child_ = -1;
    Handle job_ = -1;  // Windows: the child and what it started
};

// Listens for other processes of this user.
class LocalServer {
public:
    [[nodiscard]] static diag::Result<LocalServer> open();
    LocalServer(LocalServer&& o) noexcept
        : fd_(std::exchange(o.fd_, -1)), wake_(std::exchange(o.wake_, -1)), waker_(std::exchange(o.waker_, -1)),
          address_(std::exchange(o.address_, {})) {}
    LocalServer& operator=(LocalServer&&) = delete;
    ~LocalServer();
    [[nodiscard]] const std::string& address() const { return address_; }
    // Waits for the next one; nullopt after stop().
    [[nodiscard]] std::optional<Channel> accept();
    void stop() noexcept;

private:
    using Handle = Channel::Handle;
    LocalServer(Handle fd, Handle wake, Handle waker, std::string address) : fd_(fd), wake_(wake), waker_(waker), address_(std::move(address)) {}
    Handle fd_ = -1;
    Handle wake_ = -1, waker_ = -1;  // a pipe: a byte in it ends accept(). Windows: an event
    std::string address_;
};

}  // namespace windhover::platform
