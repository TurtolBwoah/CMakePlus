#include <windhover/platform/channel.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// after windows.h
#include <sddl.h>

#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <random>
#include <system_error>

namespace windhover::platform {

namespace {

constexpr DWORD kBuffer = 1 << 16;

std::unexpected<diag::Error> failed(std::string_view what) {
    return diag::fail("", std::format("{}: {}", what, std::system_category().message(static_cast<int>(::GetLastError()))));
}

HANDLE handle(std::intptr_t h) { return reinterpret_cast<HANDLE>(h); }
std::intptr_t number(HANDLE h) { return reinterpret_cast<std::intptr_t>(h); }

std::wstring wide(std::string_view s) {
    std::wstring w(static_cast<std::size_t>(::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0)), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), static_cast<int>(w.size()));
    return w;
}

bool writeAll(HANDLE h, const char* p, std::size_t n) {
    while (n > 0) {
        DWORD w = 0;
        if (!::WriteFile(h, p, static_cast<DWORD>(std::min<std::size_t>(n, 1 << 20)), &w, nullptr)) return false;
        p += w;
        n -= w;
    }
    return true;
}

bool readAll(HANDLE h, char* p, std::size_t n) {
    while (n > 0) {
        DWORD r = 0;
        if (!::ReadFile(h, p, static_cast<DWORD>(std::min<std::size_t>(n, 1 << 20)), &r, nullptr) || r == 0) return false;
        p += r;
        n -= r;
    }
    return true;
}

// One more place for a client at `address`; for this user only, and not over the network.
HANDLE listenAt(const std::string& address, bool first) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, FALSE};
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;OW)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr))
        return INVALID_HANDLE_VALUE;
    const HANDLE h = ::CreateNamedPipeW(wide(address).c_str(), PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                        PIPE_UNLIMITED_INSTANCES, kBuffer, kBuffer, 0, &sa);
    const DWORD error = ::GetLastError();
    ::LocalFree(sa.lpSecurityDescriptor);
    ::SetLastError(error);
    return h;
}

}  // namespace

diag::Result<Channel> Channel::spawn(const std::vector<std::string>& argv) {
    const auto exe = findOnPath(argv.front());
    if (!exe) return diag::fail("", std::format("program '{}' not found on PATH", argv.front()));
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE theirIn = nullptr, out = nullptr, in = nullptr, theirOut = nullptr, err = nullptr;
    // ssh takes a few KB at a time. Among compilers at the same priority it would
    // wait a time slice for each: 9 MB took half a minute.
    constexpr DWORD kPipe = 1 << 20;
    if (!::CreatePipe(&theirIn, &out, &sa, kPipe)) return failed("CreatePipe");
    if (!::CreatePipe(&in, &theirOut, &sa, kPipe)) {
        auto e = failed("CreatePipe");
        ::CloseHandle(theirIn);
        ::CloseHandle(out);
        return e;
    }
    ::SetHandleInformation(in, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(out, HANDLE_FLAG_INHERIT, 0);
    if (!::DuplicateHandle(::GetCurrentProcess(), ::GetStdHandle(STD_ERROR_HANDLE), ::GetCurrentProcess(), &err, 0, TRUE, DUPLICATE_SAME_ACCESS))
        err = nullptr;

    // Only these handles: the ends of other channels would keep those open.
    HANDLE inherited[] = {theirIn, theirOut, err};
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = theirIn;
    si.StartupInfo.hStdOutput = theirOut;
    si.StartupInfo.hStdError = err;
    SIZE_T size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<std::byte> buffer(size);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
    std::string line;
    for (const auto& a : argv) line += (line.empty() ? "" : " ") + quoteArgWindows(a);
    std::wstring command = wide(line);
    PROCESS_INFORMATION pi{};
    // A group of its own: Ctrl+C reaches Ninja, and this ends with the channel.
    const bool ok = ::InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size) &&
                    ::UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                                (err ? 3 : 2) * sizeof(HANDLE), nullptr, nullptr) &&
                    ::CreateProcessW(exe->c_str(), command.data(), nullptr, nullptr, TRUE,
                                     EXTENDED_STARTUPINFO_PRESENT | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED | ABOVE_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si.StartupInfo, &pi);
    auto e = failed("cannot start " + argv.front());
    for (const HANDLE h : inherited)
        if (h) ::CloseHandle(h);
    if (!ok) {
        ::CloseHandle(in);
        ::CloseHandle(out);
        return e;
    }
    ::DeleteProcThreadAttributeList(si.lpAttributeList);
    Channel c(number(in), number(out), number(pi.hProcess));
    if (const HANDLE job = ::CreateJobObjectW(nullptr, nullptr)) {
        c.job_ = number(job);
        (void)::AssignProcessToJobObject(job, pi.hProcess);
    }
    ::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);
    return c;
}

diag::Result<Channel> Channel::stdio() {
    const auto copy = [](DWORD which) {
        HANDLE h = INVALID_HANDLE_VALUE;
        const HANDLE self = ::GetCurrentProcess();
        return ::DuplicateHandle(self, ::GetStdHandle(which), self, &h, 0, FALSE, DUPLICATE_SAME_ACCESS) ? h : INVALID_HANDLE_VALUE;
    };
    const HANDLE in = copy(STD_INPUT_HANDLE), out = copy(STD_OUTPUT_HANDLE);
    if (in == INVALID_HANDLE_VALUE || out == INVALID_HANDLE_VALUE) return failed("DuplicateHandle");
    // Children must not read from it either. (_dup2 also sets the standard handles.)
    int null = -1;
    if (::_sopen_s(&null, "NUL", _O_RDONLY, _SH_DENYNO, 0) != 0 || ::_dup2(null, 0) != 0 || ::_dup2(2, 1) != 0)
        return diag::fail("", "cannot redirect stdin and stdout");
    ::_close(null);
    return Channel(number(in), number(out), -1);
}

std::optional<Channel> Channel::connect(const std::string& address) {
    const std::wstring name = wide(address);
    while (true) {
        const HANDLE h = ::CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) return Channel(number(h), number(h), -1);
        // Others were faster; the server makes a new place at once.
        if (::GetLastError() != ERROR_PIPE_BUSY || !::WaitNamedPipeW(name.c_str(), 10'000)) return std::nullopt;
    }
}

Channel::~Channel() {
    if (out_ != -1 && out_ != in_) ::CloseHandle(handle(out_));
    if (child_ != -1) {
        // It sees the end of its input. One that hangs all the same is ended.
        if (::WaitForSingleObject(handle(child_), 1000) != WAIT_OBJECT_0) shutdown();
        ::CloseHandle(handle(child_));
    }
    if (job_ != -1) ::CloseHandle(handle(job_));
    if (in_ != -1) ::CloseHandle(handle(in_));
}

bool Channel::send(std::string_view message) {
    const std::uint64_t n = message.size();
    char head[8];
    std::memcpy(head, &n, 8);
    return writeAll(handle(out_), head, 8) && writeAll(handle(out_), message.data(), message.size());
}

bool Channel::sendRaw(std::string_view bytes) { return writeAll(handle(out_), bytes.data(), bytes.size()); }

std::optional<std::string> Channel::receive() {
    char head[8];
    std::uint64_t n = 0;
    if (!readAll(handle(in_), head, 8)) return std::nullopt;
    std::memcpy(&n, head, 8);
    if (n > (std::uint64_t{1} << 32)) return std::nullopt;  // not ours: a login script that prints
    std::string s;
    // Grown as it arrives, not to what the other side promises.
    while (s.size() < n) {
        const std::size_t at = s.size(), part = static_cast<std::size_t>(std::min<std::uint64_t>(n - at, 1 << 24));
        s.resize(at + part);
        if (!readAll(handle(in_), s.data() + at, part)) return std::nullopt;
    }
    return s;
}

// The end of all that hold the other side of the pipe ends the wait.
void Channel::shutdown() noexcept {
    if (job_ != -1) ::TerminateJobObject(handle(job_), 1);
    else if (child_ != -1) ::TerminateProcess(handle(child_), 1);
}

diag::Result<LocalServer> LocalServer::open() {
    std::random_device random;
    const std::string address = std::format("\\\\.\\pipe\\windhover-{}-{:08x}{:08x}", ::GetCurrentProcessId(), random(), random());
    const HANDLE h = listenAt(address, true);
    if (h == INVALID_HANDLE_VALUE) return failed("cannot listen on " + address);
    const HANDLE stopped = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopped) {
        auto e = failed("CreateEvent");
        ::CloseHandle(h);
        return e;
    }
    return LocalServer(number(h), number(stopped), -1, address);
}

std::optional<Channel> LocalServer::accept() {
    while (fd_ != -1) {
        const bool connected = ::ConnectNamedPipe(handle(fd_), nullptr) || ::GetLastError() == ERROR_PIPE_CONNECTED;
        if (::WaitForSingleObject(handle(wake_), 0) == WAIT_OBJECT_0) return std::nullopt;
        // The next place first: without any, a client finds nothing there.
        const HANDLE next = listenAt(address_, false);
        const HANDLE now = handle(std::exchange(fd_, next == INVALID_HANDLE_VALUE ? -1 : number(next)));
        if (connected) return Channel(number(now), number(now), -1);
        ::CloseHandle(now);  // it left at once
    }
    return std::nullopt;
}

void LocalServer::stop() noexcept {
    ::SetEvent(handle(wake_));
    // Ends the wait in accept().
    const HANDLE h = ::CreateFileW(wide(address_).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
}

LocalServer::~LocalServer() {
    if (fd_ != -1) ::CloseHandle(handle(fd_));
    if (wake_ != -1) ::CloseHandle(handle(wake_));
}

}  // namespace windhover::platform
