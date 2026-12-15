#include <cmakeplus/platform/fs.hpp>

#include "detail/sys.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <system_error>

namespace cmakeplus::platform {

// MSVC's file_clock has no to_sys/from_sys members (it offers to_utc);
// libc++ and libstdc++ have no clock_cast for it in all versions we support.
static auto toSys(fs::file_time_type t) {
#ifdef _MSC_VER
    return std::chrono::clock_cast<std::chrono::system_clock>(t);
#else
    return fs::file_time_type::clock::to_sys(t);
#endif
}
static auto fromSys(std::chrono::sys_time<std::chrono::nanoseconds> t) {
#ifdef _MSC_VER
    return std::chrono::clock_cast<fs::file_time_type::clock>(t);
#else
    return fs::file_time_type::clock::from_sys(t);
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

Result<void> atomicWrite(const fs::path& p, std::string_view bytes) {
    std::error_code ec;
    if (p.has_parent_path()) {
        fs::create_directories(longPathSafe(p.parent_path()), ec);
        if (ec)
            return diag::fail("", std::format("cannot create directory '{}': {}",
                                              toUtf8(p.parent_path()), ec.message()));
    }
    // A unique temp name in the same directory (same volume, so the rename is atomic).
    static std::atomic<unsigned> counter{0};
    fs::path tmp = p;
    tmp += std::format(".tmp{}.{}", detail::currentProcessId(), counter.fetch_add(1));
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

FileStat statFile(const fs::path& p) noexcept {
    FileStat st;
    std::error_code ec;
    const fs::path lp = longPathSafe(p);
    const auto status = fs::status(lp, ec);
    if (ec || !fs::exists(status)) return st;
    st.exists = true;
    st.isDirectory = fs::is_directory(status);
    if (!st.isDirectory) {
        st.size = fs::file_size(lp, ec);
        if (ec) st.size = 0;
    }
    const auto t = fs::last_write_time(lp, ec);
    // Nanoseconds since the Unix epoch: MSVC's file clock counts from 1601,
    // which overflows int64 nanoseconds.
    if (!ec)
        st.mtimeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         toSys(t).time_since_epoch())
                         .count();
    return st;
}

Result<void> setMtime(const fs::path& p, std::int64_t mtimeNs) {
    std::error_code ec;
    const std::chrono::sys_time<std::chrono::nanoseconds> sys{std::chrono::nanoseconds(mtimeNs)};
    fs::last_write_time(longPathSafe(p),
                        std::chrono::time_point_cast<fs::file_time_type::duration>(
                            fromSys(sys)),
                        ec);
    if (ec)
        return diag::fail("", std::format("cannot set mtime of '{}': {}", toUtf8(p), ec.message()));
    return {};
}

}  // namespace cmakeplus::platform
