#include <windows.h>
#include <winioctl.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
static std::string slurp(const char* p) { HANDLE h = CreateFileA(p, GENERIC_READ, 7, 0, OPEN_EXISTING, 0, 0); LARGE_INTEGER s; GetFileSizeEx(h, &s); std::string d((size_t)s.QuadPart, 0); DWORD n; ReadFile(h, d.data(), (DWORD)d.size(), &n, 0); CloseHandle(h); return d; }
static bool zero(const char* p, size_t n) { return p[0] == 0 && !memcmp(p, p + 1, n - 1); }
static double wr(const std::string& d, const std::string& to, int mode) {
    auto t = std::chrono::steady_clock::now();
    HANDLE h = CreateFileA(to.c_str(), GENERIC_READ | GENERIC_WRITE, 0, 0, CREATE_ALWAYS, mode == 1 ? FILE_ATTRIBUTE_TEMPORARY : FILE_ATTRIBUTE_NORMAL, 0);
    DWORD n;
    if (mode == 0 || mode == 1) WriteFile(h, d.data(), (DWORD)d.size(), &n, 0);
    if (mode == 2) for (size_t i = 0; i < d.size(); i += 1 << 20) WriteFile(h, d.data() + i, (DWORD)min(d.size() - i, (size_t)1 << 20), &n, 0);
    if (mode == 3) { DeviceIoControl(h, FSCTL_SET_SPARSE, 0, 0, 0, 0, &n, 0); LARGE_INTEGER e; e.QuadPart = d.size(); SetFilePointerEx(h, e, 0, FILE_BEGIN); SetEndOfFile(h);
        for (size_t i = 0; i < d.size(); i += 65536) { size_t k = min(d.size() - i, (size_t)65536); if (zero(d.data() + i, k)) continue; e.QuadPart = i; SetFilePointerEx(h, e, 0, FILE_BEGIN); WriteFile(h, d.data() + i, (DWORD)k, &n, 0); } }
    if (mode == 4) { HANDLE m = CreateFileMappingA(h, 0, PAGE_READWRITE, 0, (DWORD)d.size(), 0); void* v = MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, d.size()); memcpy(v, d.data(), d.size()); UnmapViewOfFile(v); CloseHandle(m); }
    CloseHandle(h);
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}
int main(int, char** v) {
    auto d = slurp(v[1]);
    size_t z4 = 0, z64 = 0;
    for (size_t i = 0; i + 4096 <= d.size(); i += 4096) z4 += zero(d.data() + i, 4096);
    for (size_t i = 0; i + 65536 <= d.size(); i += 65536) z64 += zero(d.data() + i, 65536);
    printf("WB size %zu KB, zero 4K pages %.1f%%, zero 64K %.1f%%\n", d.size() / 1000, 409600.0 * z4 / d.size(), 6553600.0 * z64 / d.size());
    MEMORYSTATUSEX ms{sizeof ms}; GlobalMemoryStatusEx(&ms); printf("WB memory %llu MB free of %llu\n", ms.ullAvailPhys >> 20, ms.ullTotalPhys >> 20);
    const char* names[] = {"one write", "temporary", "1 MB writes", "sparse", "mapped"};
    for (const char* dir : {"C:\\wb", "D:\\wb"}) { CreateDirectoryA(dir, 0);
        for (int r = 0; r < 3; r++) for (int m = 0; m < 5; m++) for (int par : {1, 4}) {
            std::vector<std::thread> ts; auto t = std::chrono::steady_clock::now();
            for (int i = 0; i < par; i++) ts.emplace_back([&, i] { for (int k = 0; k < 4 / par; k++) wr(d, std::string(dir) + "\\f" + std::to_string(i * 4 + k), m); });
            for (auto& x : ts) x.join();
            printf("WB %s round %d %-12s %d threads: 4 files in %.0f ms\n", dir, r, names[m], par, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count()); fflush(stdout);
            for (int i = 0; i < 16; i++) DeleteFileA((std::string(dir) + "\\f" + std::to_string(i)).c_str());
            Sleep(700);
        } }
}
