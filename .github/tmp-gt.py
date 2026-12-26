import os, shutil, subprocess, sys, time
exe = os.path.abspath(r"build\bin\Release\cmakeplus.exe"); d = r"D:\p\googletest"
def sh(c, cwd=None): return subprocess.run(c, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace")
def free(): return shutil.disk_usage("D:\\").free >> 20
sh(["git", "clone", "-q", "--depth", "1", "-b", "v1.15.2", "https://github.com/google/googletest", d])
sh(["cmake", "-S", ".", "-B", "cb", "-G", "Visual Studio 17 2022", "-A", "x64", "-Dgtest_build_tests=ON", "-Dgmock_build_tests=ON"], d)
print(sh([exe, "import", "cmake", "cb", "--force"], d).stdout[-300:])
os.environ["CMAKEPLUS_TOOLCHAIN"] = "msvc"
def build(what):
    t = time.time(); p = sh([exe, "build", "-c", "debug"], d)
    print("GT", what, p.returncode, round(time.time() - t, 1), "s, free", free(), "MB", sum(os.path.getsize(os.path.join(r, f)) for r, _, fs in os.walk(d + r"\out") for f in fs) >> 20, "MB in out", flush=True)
    if p.returncode: print("GT", [l for l in (p.stdout + p.stderr).splitlines() if "error" in l][:6], flush=True)
def add(f, t): open(os.path.join(d, f), "a", encoding="utf-8", newline="\n").write(t)
print("GT free", free()); build("full")
S = "googletest/src/gtest.cc"; H = "googletest/include/gtest/internal/gtest-death-test-internal.h"; P = "googletest/include/gtest/gtest_prod.h"
for i in range(4): add(S, f"\nint zz_edit_{i}(void);\nint zz_edit_{i}(void) {{ return {i}; }}\n"); build("source")
for i in range(3): add(S, f"\n/* note {i} */\n"); build("comment")
for i in range(3): add(P, f"\n/* note {i} */\n"); build("header comment")
for i in range(3): add(S, f"\nint zz_again_{i}(void);\nint zz_again_{i}(void) {{ return {i}; }}\n"); build("source")
for i in range(3): add(H, f"\nint zz_decl_{i}(void);\n"); build("header")
