// Windows implementation of the platform layer.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>
#include <fcntl.h>
#include <io.h>

#include <windhover/diag/log.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include "../detail/sys.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwctype>
#include <format>
#include <thread>

namespace windhover::platform {

namespace {

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                        nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                          nullptr);
    return s;
}

std::string lastErrorMessage(DWORD err = ::GetLastError()) {
    wchar_t* buf = nullptr;
    const DWORD n = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, 0, reinterpret_cast<wchar_t*>(&buf), 0, nullptr);
    std::string msg = n ? narrow(std::wstring_view(buf, n)) : std::format("error {}", err);
    if (buf) ::LocalFree(buf);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == '.'))
        msg.pop_back();
    return msg;
}

// RAII owner of a Win32 HANDLE.
class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) : h_(h) {}
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& o) noexcept : h_(std::exchange(o.h_, nullptr)) {}
    UniqueHandle& operator=(UniqueHandle&& o) noexcept {
        if (this != &o) {
            reset();
            h_ = std::exchange(o.h_, nullptr);
        }
        return *this;
    }
    ~UniqueHandle() { reset(); }
    void reset() noexcept {
        if (h_ && h_ != INVALID_HANDLE_VALUE) ::CloseHandle(h_);
        h_ = nullptr;
    }
    [[nodiscard]] HANDLE get() const noexcept { return h_; }
    [[nodiscard]] HANDLE release() noexcept { return std::exchange(h_, nullptr); }
    [[nodiscard]] explicit operator bool() const noexcept { return h_ && h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_ = nullptr;
};

// A Job Object that kills every process in it when the last handle closes.
class JobObject {
public:
    static Result<JobObject> create() {
        JobObject j;
        j.h_ = UniqueHandle(::CreateJobObjectW(nullptr, nullptr));
        if (!j.h_) return diag::fail("", "CreateJobObject failed: " + lastErrorMessage());
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!::SetInformationJobObject(j.h_.get(), JobObjectExtendedLimitInformation, &info,
                                       sizeof info))
            return diag::fail("", "SetInformationJobObject failed: " + lastErrorMessage());
        return j;
    }
    [[nodiscard]] HANDLE get() const noexcept { return h_.get(); }
    void terminate(UINT code) noexcept { ::TerminateJobObject(h_.get(), code); }
    [[nodiscard]] HANDLE release() noexcept { return h_.release(); }

private:
    UniqueHandle h_;
};

std::wstring buildCommandLine(const std::wstring& exe, const std::vector<std::string>& args) {
    std::string cmd = quoteArgWindows(narrow(exe));
    for (const auto& a : args) {
        cmd += ' ';
        cmd += quoteArgWindows(a);
    }
    return widen(cmd);
}

std::wstring buildEnvBlock(const Environment& env) {
    // CreateProcessW requires the block sorted case-insensitively by name.
    std::vector<std::wstring> entries;
    for (const auto& [k, v] : env) entries.push_back(widen(k) + L"=" + widen(v));
    std::ranges::sort(entries, [](const std::wstring& a, const std::wstring& b) {
        return ::CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    std::wstring block;
    for (const auto& e : entries) {
        block += e;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

std::optional<std::wstring> resolveExe(const fs::path& exe) {
    if (exe.has_parent_path()) return exe.wstring();
    auto found = findOnPath(narrow(exe.wstring()));
    if (!found) return std::nullopt;
    return found->wstring();
}

struct Child {
    UniqueHandle process;
    UniqueHandle readPipe;
    JobObject job;
};

// Spawns suspended, assigns to a fresh Job Object, then resumes, so no
// grandchild can escape the job (Doc 16 §16.2). Only the explicitly listed
// handles are inherited (PROC_THREAD_ATTRIBUTE_HANDLE_LIST).
// `keep`: one more inheritable handle to pass on.
Result<Child> spawn(const ProcessSpec& spec, bool capture, bool inheritStdio, HANDLE keep = nullptr) {
    auto exe = resolveExe(spec.exe);
    if (!exe) return diag::fail("", std::format("program '{}' not found on PATH", toUtf8(spec.exe)));
    auto job = JobObject::create();
    if (!job) return std::unexpected(job.error());

    UniqueHandle readPipe, writePipe, nulIn;
    std::vector<HANDLE> inherit;
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    if (capture) {
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        HANDLE r = nullptr, w = nullptr;
        if (!::CreatePipe(&r, &w, &sa, 0)) return diag::fail("", "CreatePipe failed: " + lastErrorMessage());
        readPipe = UniqueHandle(r);
        writePipe = UniqueHandle(w);
        ::SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
        nulIn = UniqueHandle(::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                           &sa, OPEN_EXISTING, 0, nullptr));
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = nulIn.get();
        si.StartupInfo.hStdOutput = w;
        si.StartupInfo.hStdError = w;
        inherit = {nulIn.get(), w};
    } else if (inheritStdio) {
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
        si.StartupInfo.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
        si.StartupInfo.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
        for (HANDLE h : {si.StartupInfo.hStdInput, si.StartupInfo.hStdOutput, si.StartupInfo.hStdError}) {
            if (h && h != INVALID_HANDLE_VALUE && std::ranges::find(inherit, h) == inherit.end()) {
                DWORD flags = 0;
                // Console pseudo-handles are not inheritable kernel handles; skip them.
                if (::GetHandleInformation(h, &flags)) inherit.push_back(h);
            }
        }
    }

    if (keep) inherit.push_back(keep);

    SIZE_T attrSize = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<std::byte> attrBuf(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    bool haveAttrs = false;
    if (!inherit.empty() && ::InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize)) {
        haveAttrs = ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                inherit.data(), inherit.size() * sizeof(HANDLE),
                                                nullptr, nullptr) != FALSE;
        if (haveAttrs) si.lpAttributeList = attrs;
    }

    std::wstring cmdLine = buildCommandLine(*exe, spec.args);
    std::wstring envBlock;
    if (spec.env) envBlock = buildEnvBlock(*spec.env);
    const std::wstring cwd = spec.cwd.empty() ? std::wstring() : spec.cwd.wstring();

    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT;
    if (haveAttrs) flags |= EXTENDED_STARTUPINFO_PRESENT;
    const BOOL ok = ::CreateProcessW(exe->c_str(), cmdLine.data(), nullptr, nullptr,
                                     inherit.empty() ? FALSE : TRUE, flags,
                                     spec.env ? envBlock.data() : nullptr,
                                     cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
    const DWORD err = ::GetLastError();
    if (haveAttrs) ::DeleteProcThreadAttributeList(attrs);
    if (!ok)
        return diag::fail("", std::format("cannot start '{}': {}", narrow(*exe), lastErrorMessage(err)));
    UniqueHandle process(pi.hProcess), thread(pi.hThread);
    if (!::AssignProcessToJobObject(job->get(), pi.hProcess)) {
        ::TerminateProcess(pi.hProcess, 1);
        return diag::fail("", "AssignProcessToJobObject failed: " + lastErrorMessage());
    }
    ::ResumeThread(pi.hThread);
    writePipe.reset();  // the child owns the write end now
    return Child{std::move(process), std::move(readPipe), std::move(*job)};
}

std::atomic<int> g_interrupts{0};

BOOL WINAPI ctrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        g_interrupts.fetch_add(1);
        return TRUE;  // we handle it; the child (same console) receives its own event
    }
    return FALSE;
}

}  // namespace

namespace detail {

unsigned long currentProcessId() noexcept { return ::GetCurrentProcessId(); }

diag::Result<void> replaceFile(const std::filesystem::path& from, const std::filesystem::path& to) {
    const auto src = longPathSafe(from).wstring();
    const auto dst = longPathSafe(to).wstring();
    // Antivirus scanners or indexers can hold the target briefly; retry a few times.
    for (int attempt = 0;; ++attempt) {
        if (::MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return {};
        const DWORD err = ::GetLastError();
        if ((err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) || attempt >= 20)
            return diag::fail("", std::format("cannot replace '{}': {}", toUtf8(to), lastErrorMessage(err)));
        ::Sleep(static_cast<DWORD>(10 * (attempt + 1)));
    }
}

diag::Result<void> writeAndRename(const std::filesystem::path& tmp, const std::filesystem::path& to,
                                  const NextBytes& next, bool /*executable*/) {
    const auto src = longPathSafe(tmp).wstring();
    const auto dst = longPathSafe(to).wstring();
    const HANDLE h = ::CreateFileW(src.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return diag::fail("", std::format("cannot write '{}': {}", toUtf8(to), lastErrorMessage()));
    bool ok = true;
    DWORD err = 0;
    while (ok) {
        auto bytes = next();
        if (!bytes) {
            ok = false;
            err = ERROR_CANCELLED;
            break;
        }
        if (bytes->empty()) break;
        while (ok && !bytes->empty()) {
            DWORD n = 0;
            // In pieces: Windows writes one of 100 MB (a precompiled header) through to the disk, 40 times slower.
            ok = ::WriteFile(h, bytes->data(), static_cast<DWORD>(std::min<std::size_t>(bytes->size(), 1u << 20)), &n, nullptr) && n > 0;
            if (!ok) err = ::GetLastError();
            bytes->remove_prefix(n);
        }
    }
    ::CloseHandle(h);
    // Antivirus scanners or indexers can hold a file briefly; retry a few times.
    for (int attempt = 0; ok; ++attempt) {
        if (::MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) return {};
        err = ::GetLastError();
        if ((err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) || attempt >= 20) break;
        ::Sleep(static_cast<DWORD>(attempt == 0 ? 1 : 10 * attempt));
    }
    ::DeleteFileW(src.c_str());
    return diag::fail("", std::format("cannot {} '{}': {}", ok ? "replace" : "write", toUtf8(to), lastErrorMessage(err)));
}

// CopyFile shares the contents by itself on such a disk since Windows 11 24H2
// and Server 2025; before, it copies them.
bool cloneAndRename(const std::filesystem::path& from, const std::filesystem::path& tmp, const std::filesystem::path& to, bool /*executable*/) {
    const auto src = longPathSafe(from).wstring(), mid = longPathSafe(tmp).wstring(), dst = longPathSafe(to).wstring();
    wchar_t volume[MAX_PATH + 1];
    DWORD flags = 0;
    if (!::GetVolumePathNameW(src.c_str(), volume, MAX_PATH + 1) ||
        !::GetVolumeInformationW(volume, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0) || !(flags & FILE_SUPPORTS_BLOCK_REFCOUNTING))
        return false;
    if (!::CopyFileW(src.c_str(), mid.c_str(), FALSE)) return false;
    // A copy has the old file's times; a build output is new.
    const HANDLE h = ::CreateFileW(mid.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    FILETIME now;
    ::GetSystemTimePreciseAsFileTime(&now);
    const bool ok = h != INVALID_HANDLE_VALUE && ::SetFileTime(h, nullptr, nullptr, &now);
    if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    if (ok && ::MoveFileExW(mid.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    ::DeleteFileW(mid.c_str());
    return false;
}

}  // namespace detail

fs::path longPathSafe(const fs::path& p) {
    const std::wstring& w = p.native();
    if (w.size() < MAX_PATH - 12 || !p.is_absolute()) return p;
    if (w.starts_with(L"\\\\?\\")) return p;
    std::wstring s = p.lexically_normal().make_preferred().native();
    if (s.starts_with(L"\\\\")) return fs::path(L"\\\\?\\UNC\\" + s.substr(2));
    return fs::path(L"\\\\?\\" + s);
}

// Not with an ifstream: Microsoft's reads 4 KB at a time, however much is asked for.
Result<std::string> readFile(const fs::path& p) {
    const UniqueHandle h(::CreateFileW(longPathSafe(p).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!h) return diag::fail("", std::format("cannot open '{}' for reading", toUtf8(p)));
    LARGE_INTEGER size{};
    std::string data;
    if (::GetFileSizeEx(h.get(), &size)) data.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t done = 0;
    while (done < data.size()) {
        DWORD n = 0;
        if (!::ReadFile(h.get(), data.data() + done, static_cast<DWORD>(std::min<std::size_t>(data.size() - done, 1u << 30)), &n, nullptr))
            return diag::fail("", std::format("error while reading '{}'", toUtf8(p)));
        if (n == 0) break;  // it got shorter
        done += n;
    }
    data.resize(done);
    return data;
}

namespace {

struct RawStat {
    LARGE_INTEGER mtime{}, change{}, size{}, fileId{};
    DWORD attributes = 0;
};

// FILE_STAT_INFORMATION and its class number (ntifs.h; not in the SDK's user-mode headers).
struct FileStatInformation {
    LARGE_INTEGER fileId, creationTime, lastAccessTime, lastWriteTime, changeTime, allocationSize, endOfFile;
    ULONG fileAttributes, reparseTag, numberOfLinks;
    ACCESS_MASK effectiveAccess;
};
constexpr int kFileStatInformation = 68;
using QueryByNameFn = NTSTATUS(NTAPI*)(POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PVOID, ULONG, int);

// One system call that answers from the file system without opening the file
// (Windows 10 1709+): about a third of the time of open + query + close
// (Doc 19 P10, spikes/noop).
enum class ByName { Found, Missing, Unknown };  // Unknown: ask through a handle
ByName statByName(const std::wstring& path, RawStat& out) noexcept {
    static const auto query = reinterpret_cast<QueryByNameFn>(
        reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationByName")));
    // Only plain X:\... paths: NT names get none of Win32's normalisation
    // ("." and "..", doubled separators, trailing dots and spaces, devices).
    if (!query || path.size() < 4 || path.size() > 32000 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return ByName::Unknown;
    std::wstring nt = L"\\??\\" + path;
    std::ranges::replace(nt, L'/', L'\\');
    for (std::size_t i = 7; i <= nt.size(); ++i) {
        if (i < nt.size() && nt[i] != L'\\') continue;
        const wchar_t last = nt[i - 1];
        if (last == L'\\' || last == L'.' || last == L' ') return ByName::Unknown;
    }
    UNICODE_STRING name{static_cast<USHORT>(nt.size() * 2), static_cast<USHORT>(nt.size() * 2), nt.data()};
    OBJECT_ATTRIBUTES attrs;
    InitializeObjectAttributes(&attrs, &name, OBJ_CASE_INSENSITIVE, nullptr, nullptr);
    IO_STATUS_BLOCK io{};
    FileStatInformation info{};
    const NTSTATUS status = query(&attrs, &io, &info, sizeof info, kFileStatInformation);
    constexpr auto kNameNotFound = static_cast<NTSTATUS>(0xC0000034), kPathNotFound = static_cast<NTSTATUS>(0xC000003A);
    if (status == kNameNotFound || status == kPathNotFound) return ByName::Missing;
    if (status < 0) return ByName::Unknown;
    // A symbolic link's own data, perhaps: the open below follows it.
    if (info.fileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return ByName::Unknown;
    out = {info.lastWriteTime, info.changeTime, info.endOfFile, info.fileId, info.fileAttributes};
    return ByName::Found;
}

bool rawStat(const fs::path& p, RawStat& out) noexcept {
    const fs::path path = longPathSafe(p);
    if (const auto r = statByName(path.native(), out); r != ByName::Unknown) return r == ByName::Found;
    // No access rights needed for attributes; BACKUP_SEMANTICS allows directories.
    UniqueHandle h(::CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!h) return false;
    FILE_BASIC_INFO basic{};
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandleEx(h.get(), FileBasicInfo, &basic, sizeof basic) ||
        !::GetFileInformationByHandle(h.get(), &info))
        return false;
    out.mtime = basic.LastWriteTime;
    out.change = basic.ChangeTime;
    out.size.HighPart = static_cast<LONG>(info.nFileSizeHigh);
    out.size.LowPart = info.nFileSizeLow;
    out.fileId.HighPart = static_cast<LONG>(info.nFileIndexHigh);
    out.fileId.LowPart = info.nFileIndexLow;
    out.attributes = basic.FileAttributes;
    return true;
}

// FILETIME counts 100 ns from 1601: shift to the Unix epoch first, or * 100 overflows.
std::int64_t unixNs(LARGE_INTEGER t) noexcept { return (t.QuadPart - 116444736000000000LL) * 100; }

}  // namespace

FileSig fileSignature(const fs::path& p) noexcept {
    RawStat r;
    if (!rawStat(p, r)) return {};
    // The id leaves out the volume, which statByName does not report: the
    // same path, id, size and 100 ns times on another volume is no real case.
    // Directories have no size of their own, and the two queries disagree on it.
    const bool dir = (r.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return {true, dir ? 0 : static_cast<std::uint64_t>(r.size.QuadPart), unixNs(r.mtime), unixNs(r.change),
            static_cast<std::uint64_t>(r.fileId.QuadPart)};
}

FileStat statFile(const fs::path& p) noexcept {
    RawStat r;
    if (!rawStat(p, r)) return {};
    const bool dir = (r.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return {true, dir, dir ? 0 : static_cast<std::uint64_t>(r.size.QuadPart), unixNs(r.mtime)};
}

Result<fs::path> executableDir() {
    auto p = executablePath();
    if (!p) return p;
    return p->parent_path();
}

Result<fs::path> executablePath() {
    std::wstring buf(MAX_PATH, L'\0');
    while (true) {
        const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return diag::fail("", "GetModuleFileName failed: " + lastErrorMessage());
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    return fs::path(buf);
}

std::optional<fs::path> userCacheDir() {
    if (auto l = getEnv("LOCALAPPDATA"); l && !l->empty()) return fromUtf8(*l) / "windhover";
    return std::nullopt;
}

std::optional<std::string> getEnv(std::string_view name) {
    const std::wstring wname = widen(name);
    const DWORD n = ::GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
    // Settings from its former names still count: KESTREL_X where WINDHOVER_X is not set, then CMAKEPLUS_X.
    if (n == 0 && name.starts_with("WINDHOVER_")) return getEnv("KESTREL_" + std::string(name.substr(10)));
    if (n == 0 && name.starts_with("KESTREL_")) return getEnv("CMAKEPLUS_" + std::string(name.substr(8)));
    if (n == 0) return std::nullopt;
    std::wstring v(n, L'\0');
    const DWORD m = ::GetEnvironmentVariableW(wname.c_str(), v.data(), n);
    v.resize(m);
    return narrow(v);
}

Environment currentEnvironment() {
    Environment env;
    wchar_t* block = ::GetEnvironmentStringsW();
    if (!block) return env;
    for (const wchar_t* p = block; *p; p += std::wcslen(p) + 1) {
        std::wstring_view kv(p);
        // Entries such as "=C:=C:\dir" (per-drive cwd) start with '='; skip them.
        if (kv.empty() || kv.front() == L'=') continue;
        auto eq = kv.find(L'=');
        if (eq == std::wstring_view::npos) continue;
        env.emplace_back(narrow(kv.substr(0, eq)), narrow(kv.substr(eq + 1)));
    }
    ::FreeEnvironmentStringsW(block);
    std::ranges::sort(env);
    return env;
}

std::optional<fs::path> findOnPath(std::string_view name) {
    std::vector<std::wstring> exts{L""};
    fs::path n = fromUtf8(name);
    if (!n.has_extension()) {
        std::string pathext = getEnv("PATHEXT").value_or(".COM;.EXE;.BAT;.CMD");
        exts.clear();
        std::string_view rest = pathext;
        while (!rest.empty()) {
            auto semi = rest.find(';');
            exts.push_back(widen(rest.substr(0, semi)));
            if (semi == std::string_view::npos) break;
            rest.remove_prefix(semi + 1);
        }
    }
    auto tryDir = [&](const fs::path& dir) -> std::optional<fs::path> {
        for (const auto& ext : exts) {
            fs::path cand = dir.empty() ? n : dir / n;
            if (!ext.empty()) cand += ext;
            std::error_code ec;
            if (fs::is_regular_file(cand, ec)) return cand;
        }
        return std::nullopt;
    };
    if (n.has_parent_path()) return tryDir(fs::path());
    auto path = getEnv("PATH");
    if (!path) return std::nullopt;
    std::string_view rest = *path;
    while (true) {
        auto semi = rest.find(';');
        std::string_view dir = rest.substr(0, semi);
        if (!dir.empty()) {
            if (auto r = tryDir(fromUtf8(dir))) return r;
        }
        if (semi == std::string_view::npos) break;
        rest.remove_prefix(semi + 1);
    }
    return std::nullopt;
}

Result<ProcessResult> runProcess(const ProcessSpec& spec) {
    auto child = spawn(spec, spec.captureOutput, /*inheritStdio=*/false);
    if (!child) return std::unexpected(child.error());
    ProcessResult result;
    // Read on a helper thread so the wait below can time out even while the
    // child (or a grandchild holding the pipe) keeps it open.
    std::thread reader;
    if (child->readPipe) {
        reader = std::thread([&result, h = child->readPipe.get()] {
            char buf[65536];
            DWORD n = 0;
            while (::ReadFile(h, buf, sizeof buf, &n, nullptr) && n > 0) result.output.append(buf, n);
        });
    }
    const auto start = std::chrono::steady_clock::now();
    DWORD waited = WAIT_TIMEOUT;
    while (waited == WAIT_TIMEOUT) {
        std::int64_t waitMs = INFINITE;
        if (spec.timeout) {
            const auto left = *spec.timeout - std::chrono::floor<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
            if (left.count() <= 0) break;
            waitMs = std::min<std::int64_t>(left.count(), INFINITE - 1);
        }
        if (spec.cancel) {
            if (*spec.cancel) break;
            waitMs = std::min<std::int64_t>(waitMs, 100);
        }
        waited = ::WaitForSingleObject(child->process.get(), static_cast<DWORD>(waitMs));
    }
    if (waited == WAIT_TIMEOUT) {
        result.timedOut = true;
        child->job.terminate(1);
        ::WaitForSingleObject(child->process.get(), INFINITE);
    } else {
        // Leftover grandchildren would keep the pipe (and the reader) alive.
        child->job.terminate(1);
    }
    if (reader.joinable()) reader.join();
    DWORD code = 1;
    ::GetExitCodeProcess(child->process.get(), &code);
    result.exitCode = static_cast<int>(code);
    // Closing the job (end of scope) kills any leftover grandchildren.
    return result;
}

unsigned hardwareConcurrency() noexcept {
    const unsigned n = std::thread::hardware_concurrency();
    return n == 0 ? 1 : n;
}

std::uint64_t memoryMiB() noexcept {
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return ::GlobalMemoryStatusEx(&m) ? m.ullTotalPhys >> 20 : 0;
}

namespace {

// Counts Ctrl+C presses while an interactive child runs.
struct InterruptScope {
    InterruptScope() {
        g_interrupts = 0;
        ::SetConsoleCtrlHandler(ctrlHandler, TRUE);
    }
    ~InterruptScope() { ::SetConsoleCtrlHandler(ctrlHandler, FALSE); }
    InterruptScope(const InterruptScope&) = delete;
    InterruptScope& operator=(const InterruptScope&) = delete;
};

int waitInteractive(HANDLE process, HANDLE job) {
    bool killed = false;
    while (::WaitForSingleObject(process, 100) == WAIT_TIMEOUT) {
        if (g_interrupts.load() >= 2 && !killed) {
            ::TerminateJobObject(job, STATUS_CONTROL_C_EXIT);
            killed = true;
        }
    }
    DWORD code = 1;
    ::GetExitCodeProcess(process, &code);
    return static_cast<int>(code);
}

HANDLE asHandle(std::intptr_t h) { return reinterpret_cast<HANDLE>(h); }

}  // namespace

Result<int> runInteractive(const ProcessSpec& spec) {
    const InterruptScope interrupts;
    auto child = spawn(spec, false, /*inheritStdio=*/true);
    if (!child) return std::unexpected(child.error());
    return waitInteractive(child->process.get(), child->job.get());
}

Result<GatedChild> GatedChild::start(ProcessSpec spec, const std::string& gateVar) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE r = nullptr, w = nullptr;
    if (!::CreatePipe(&r, &w, &sa, 0)) return diag::fail("", "CreatePipe failed: " + lastErrorMessage());
    UniqueHandle readEnd(r), writeEnd(w);
    ::SetHandleInformation(w, HANDLE_FLAG_INHERIT, 0);
    if (!spec.env) spec.env = currentEnvironment();
    spec.env->emplace_back(gateVar, std::to_string(reinterpret_cast<std::uintptr_t>(r)));
    auto child = spawn(spec, false, /*inheritStdio=*/true, r);
    if (!child) return std::unexpected(child.error());
    const auto number = [](HANDLE h) { return reinterpret_cast<std::intptr_t>(h); };
    return GatedChild(number(child->process.release()), number(writeEnd.release()), number(child->job.release()));
}

GatedChild::~GatedChild() {
    if (child_ == -1) return;
    ::TerminateProcess(asHandle(child_), 1);  // it only reads until the gate opens
    ::CloseHandle(asHandle(gate_));
    ::WaitForSingleObject(asHandle(child_), INFINITE);
    ::CloseHandle(asHandle(child_));
    ::CloseHandle(asHandle(job_));
}

int GatedChild::finish() {
    const InterruptScope interrupts;
    const UniqueHandle process(asHandle(std::exchange(child_, -1))), job(asHandle(job_));
    // A child that already gave up reports why through its exit code.
    DWORD written = 0;
    ::WriteFile(asHandle(gate_), "1", 1, &written, nullptr);
    ::CloseHandle(asHandle(gate_));
    return waitInteractive(process.get(), job.get());
}

namespace {

void consoleSink(diag::Stream s, std::string_view text) {
    HANDLE h = ::GetStdHandle(s == diag::Stream::Out ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    DWORD mode = 0;
    if (::GetConsoleMode(h, &mode)) {
        const std::wstring w = widen(text);
        DWORD written = 0;
        ::WriteConsoleW(h, w.data(), static_cast<DWORD>(w.size()), &written, nullptr);
    } else {
        // Redirected to a file or pipe: write the UTF-8 bytes as they are.
        DWORD written = 0;
        ::WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    }
}

}  // namespace

void binaryStdin() noexcept { _setmode(_fileno(stdin), _O_BINARY); }

bool stdinIsTerminal() noexcept {
    DWORD mode = 0;
    return ::GetConsoleMode(::GetStdHandle(STD_INPUT_HANDLE), &mode) != FALSE;
}

bool installConsoleSink() {
    diag::setSink(consoleSink);
    HANDLE h = ::GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode = 0;
    if (!::GetConsoleMode(h, &mode)) return false;
    if (getEnv("NO_COLOR")) return false;
    return ::SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != FALSE;
}

// shortcut: nothing here leaves work to the background; needs a program of its own when Windows is to do it.
bool startBackground(const std::filesystem::path&, const std::function<void()>&) { return false; }
void stopBackground(const std::filesystem::path&) noexcept {}

void lowerPriority() noexcept { SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS); }

bool onBattery() {
    SYSTEM_POWER_STATUS power{};
    return ::GetSystemPowerStatus(&power) && power.ACLineStatus == 0;
}

}  // namespace windhover::platform
