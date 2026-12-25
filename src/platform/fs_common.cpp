#include <cmakeplus/platform/fs.hpp>

#include "detail/sys.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <system_error>
#include <thread>
#include <vector>

namespace cmakeplus::platform {

// Nanoseconds since the Unix epoch as a file time. MSVC's file clock counts
// 100 ns ticks from 1601 (int64 ns from 1601 overflows) and has no from_sys.
static fs::file_time_type fromUnixNs(std::int64_t ns) {
#ifdef _MSC_VER
    return fs::file_time_type(fs::file_time_type::duration(ns / 100 + 116444736000000000LL));
#else
    const std::chrono::sys_time<std::chrono::nanoseconds> sys{std::chrono::nanoseconds(ns)};
    return std::chrono::time_point_cast<fs::file_time_type::duration>(fs::file_time_type::clock::from_sys(sys));
#endif
}

std::string toUtf8(const fs::path& p) {
    auto u8 = p.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

fs::path fromUtf8(std::string_view s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

Result<std::string> readFile(const fs::path& p) {
    std::ifstream in(longPathSafe(p), std::ios::binary);
    if (!in) return diag::fail("", std::format("cannot open '{}' for reading", toUtf8(p)));
    std::string data;
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size > 0) {
        data.resize(static_cast<std::size_t>(size));
        in.seekg(0, std::ios::beg);
        in.read(data.data(), static_cast<std::streamsize>(data.size()));
    }
    if (in.bad()) return diag::fail("", std::format("error while reading '{}'", toUtf8(p)));
    return data;
}

// A unique temp name in the same directory (same volume, so the rename is atomic).
static fs::path tempNameFor(const fs::path& p) {
    static std::atomic<unsigned> counter{0};
    fs::path tmp = p;
    tmp += std::format(".tmp{}.{}", detail::currentProcessId(), counter.fetch_add(1));
    return tmp;
}

Result<void> atomicWriteUnflushed(const fs::path& p, std::string_view bytes, bool executable) {
    const fs::path tmp = tempNameFor(p);
    auto r = detail::writeAndRename(tmp, p, bytes, executable);
    if (r || !p.has_parent_path()) return r;
    // The folder is almost always there: create it only after a failure.
    std::error_code ec;
    fs::create_directories(longPathSafe(p.parent_path()), ec);
    if (ec) return r;
    return detail::writeAndRename(tmp, p, bytes, executable);
}

Result<void> atomicWrite(const fs::path& p, std::string_view bytes) {
    std::error_code ec;
    if (p.has_parent_path()) {
        fs::create_directories(longPathSafe(p.parent_path()), ec);
        if (ec)
            return diag::fail("", std::format("cannot create directory '{}': {}",
                                              toUtf8(p.parent_path()), ec.message()));
    }
    const fs::path tmp = tempNameFor(p);
    {
        std::ofstream out(longPathSafe(tmp), std::ios::binary | std::ios::trunc);
        if (!out) return diag::fail("", std::format("cannot open '{}' for writing", toUtf8(tmp)));
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out) {
            out.close();
            fs::remove(tmp, ec);
            return diag::fail("", std::format("error while writing '{}'", toUtf8(tmp)));
        }
    }
    if (auto r = detail::replaceFile(tmp, p); !r) {
        fs::remove(longPathSafe(tmp), ec);
        return r;
    }
    return {};
}

Result<bool> writeIfChanged(const fs::path& p, std::string_view bytes) {
    const FileStat st = statFile(p);
    if (st.exists && !st.isDirectory && st.size == bytes.size()) {
        if (auto old = readFile(p); old && *old == bytes) return false;
    }
    if (auto r = atomicWrite(p, bytes); !r) return std::unexpected(r.error());
    return true;
}

void forEachRange(std::size_t n, const std::function<void(std::size_t, std::size_t)>& work, std::size_t perThread) {
    constexpr std::size_t kMaxThreads = 16;
    const std::size_t threads =
        std::clamp<std::size_t>(n / perThread, 1, std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, kMaxThreads));
    std::vector<std::thread> pool;
    for (std::size_t t = 1; t < threads; ++t) pool.emplace_back(work, n * t / threads, n * (t + 1) / threads);
    work(0, n / threads);
    for (auto& t : pool) t.join();
}

Result<void> setMtime(const fs::path& p, std::int64_t mtimeNs) {
    std::error_code ec;
    fs::last_write_time(longPathSafe(p), fromUnixNs(mtimeNs), ec);
    if (ec)
        return diag::fail("", std::format("cannot set mtime of '{}': {}", toUtf8(p), ec.message()));
    return {};
}

}  // namespace cmakeplus::platform
