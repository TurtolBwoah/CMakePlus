// Doc 19 P10: what a no-change check costs on Windows, per method.
//   cl /O2 /EHsc /std:c++20 stat_bench.cpp && stat_bench <dir> <files> <files per dir>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#include <winternl.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>
#include <vector>

struct Sig {
    long long size = 0, mtime = 0, change = 0, id = 0;
    bool exists = false;
    bool operator==(const Sig&) const = default;
};

struct StatInfo {  // FILE_STAT_INFORMATION (ntifs.h)
    LARGE_INTEGER fileId, creation, access, write, change, alloc, eof;
    ULONG attributes, reparseTag, links;
    ACCESS_MASK access_;
};
using QueryByName = NTSTATUS(NTAPI*)(POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PVOID, ULONG, int);
QueryByName queryByName = reinterpret_cast<QueryByName>(
    reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationByName")));

Sig byHandle(const std::wstring& p) {
    Sig s;
    HANDLE h = ::CreateFileW(p.c_str(), 0, 7, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return s;
    FILE_BASIC_INFO b{};
    BY_HANDLE_FILE_INFORMATION i{};
    ::GetFileInformationByHandleEx(h, FileBasicInfo, &b, sizeof b);
    ::GetFileInformationByHandle(h, &i);
    ::CloseHandle(h);
    return {(long long)i.nFileSizeHigh << 32 | i.nFileSizeLow, b.LastWriteTime.QuadPart, b.ChangeTime.QuadPart,
            (long long)i.nFileIndexHigh << 32 | i.nFileIndexLow, true};
}

Sig byName(const std::wstring& p) {
    Sig s;
    std::wstring nt = L"\\??\\" + p;
    UNICODE_STRING u{(USHORT)(nt.size() * 2), (USHORT)(nt.size() * 2), nt.data()};
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE, nullptr, nullptr);
    IO_STATUS_BLOCK io{};
    StatInfo i{};
    if (queryByName(&oa, &io, &i, sizeof i, 68) < 0) return s;
    return {i.eof.QuadPart, i.write.QuadPart, i.change.QuadPart, i.fileId.QuadPart, true};
}

std::size_t listDir(const std::wstring& d) {
    HANDLE h = ::CreateFileW(d.c_str(), FILE_LIST_DIRECTORY, 7, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    std::vector<char> buf(64 * 1024);
    std::size_t n = 0;
    while (::GetFileInformationByHandleEx(h, FileIdBothDirectoryInfo, buf.data(), (DWORD)buf.size())) {
        for (auto* p = buf.data();;) {
            auto* e = reinterpret_cast<FILE_ID_BOTH_DIR_INFO*>(p);
            ++n;
            if (!e->NextEntryOffset) break;
            p += e->NextEntryOffset;
        }
    }
    ::CloseHandle(h);
    return n;
}

double timed(unsigned threads, std::size_t n, const std::function<void(std::size_t)>& f) {
    double best = 1e9;
    for (int rep = 0; rep < 5; ++rep) {
        const auto t = std::chrono::steady_clock::now();
        std::vector<std::thread> pool;
        for (unsigned k = 0; k < threads; ++k)
            pool.emplace_back([&, k] { for (std::size_t i = n * k / threads; i < n * (k + 1) / threads; ++i) f(i); });
        for (auto& th : pool) th.join();
        best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count());
    }
    return best;
}

void journal(wchar_t drive, USN* from) {
    const std::wstring vol = std::wstring(L"\\\\.\\") + drive + L":";
    for (DWORD access : {(DWORD)FILE_TRAVERSE, (DWORD)GENERIC_READ}) {
        HANDLE h = ::CreateFileW((access == FILE_TRAVERSE ? vol + L"\\" : vol).c_str(), access, 7, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) { std::printf("  journal: open(access %lx) failed: %lu\n", access, ::GetLastError()); continue; }
        USN_JOURNAL_DATA_V0 j{};
        DWORD got = 0;
        if (!::DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &j, sizeof j, &got, nullptr)) {
            std::printf("  journal: query(access %lx) failed: %lu\n", access, ::GetLastError());
            ::CloseHandle(h);
            continue;
        }
        if (*from == 0) *from = j.NextUsn;
        for (USN start : {*from, j.FirstUsn}) {
            READ_USN_JOURNAL_DATA_V0 r{start, 0xFFFFFFFF, FALSE, 0, 0, j.UsnJournalID};
            std::vector<char> buf(1 << 20);
            std::size_t records = 0;
            const auto t = std::chrono::steady_clock::now();
            DWORD err = 0;
            while (true) {
                if (!::DeviceIoControl(h, FSCTL_READ_UNPRIVILEGED_USN_JOURNAL, &r, sizeof r, buf.data(), (DWORD)buf.size(), &got, nullptr)) { err = ::GetLastError(); break; }
                if (got <= sizeof(USN)) break;
                for (DWORD at = sizeof(USN); at < got; at += reinterpret_cast<USN_RECORD_V2*>(buf.data() + at)->RecordLength) ++records;
                r.StartUsn = *reinterpret_cast<USN*>(buf.data());
            }
            std::printf("  journal (access %lx) %s: %zu records, %lld bytes, %.2f ms, error %lu\n", access,
                        start == j.FirstUsn ? "whole" : "since start", records, (long long)(j.NextUsn - start),
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(), err);
        }
        ::CloseHandle(h);
    }
}

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    const std::string dir = argv[1];
    const std::size_t n = std::strtoul(argv[2], nullptr, 10), per = std::strtoul(argv[3], nullptr, 10);
    USN from = 0;
    journal((wchar_t)dir[0], &from);
    std::wstring root(dir.begin(), dir.end());
    ::CreateDirectoryW(root.c_str(), nullptr);
    std::vector<std::wstring> dirs, files;
    for (std::size_t i = 0; i < n; ++i) {
        if (i % per == 0) {
            dirs.push_back(root + L"\\d" + std::to_wstring(i / per));
            ::CreateDirectoryW(dirs.back().c_str(), nullptr);
        }
        files.push_back(dirs.back() + L"\\some_header_name_" + std::to_wstring(i) + L".hpp");
        HANDLE h = ::CreateFileW(files.back().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD w = 0;
        ::WriteFile(h, "int x;\n", 7, &w, nullptr);
        ::CloseHandle(h);
    }
    std::size_t differ = 0;
    if (queryByName)
        for (const auto& f : files) differ += !(byHandle(f) == byName(f));
    std::printf("%zu files, %zu dirs; NtQueryInformationByName %s, %zu differ from the handle's answer\n", n, dirs.size(),
                queryByName ? "present" : "MISSING", differ);
    for (unsigned t : {1u, std::thread::hardware_concurrency()}) {
        std::printf("  %u thread(s): by handle %.1f ms", t, timed(t, n, [&](std::size_t i) { byHandle(files[i]); }));
        if (queryByName) std::printf(", by name %.1f ms", timed(t, n, [&](std::size_t i) { byName(files[i]); }));
        std::printf(", list dirs %.1f ms\n", timed(t, dirs.size(), [&](std::size_t i) { listDir(dirs[i]); }));
    }
    journal((wchar_t)dir[0], &from);
}
