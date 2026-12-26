import os, shutil, subprocess, sys, time
exe = os.path.abspath(r"build\bin\Release\cmakeplus.exe"); d = r"D:\p\googletest"
def sh(c, cwd=None): return subprocess.run(c, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace")
def free(): return shutil.disk_usage("D:\\").free >> 20
sh(["git", "clone", "-q", "--depth", "1", "-b", "v1.14.0", "https://github.com/google/googletest", d])
print(sh(["cmake", "-S", ".", "-B", "cb", "-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=" + os.path.join(os.path.dirname(exe), "ninja.exe"), "-DCMAKE_BUILD_TYPE=Debug", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5", "-DCMAKE_C_COMPILER=cl", "-DCMAKE_CXX_COMPILER=cl", "-Dgtest_build_tests=ON", "-Dgmock_build_tests=ON"], d).stdout[-200:])
print(sh([exe, "import", "cmake", "cb", "--force"], d).stdout[-300:])
os.environ["CMAKEPLUS_TOOLCHAIN"] = "msvc"
def build(what):
    time.sleep(1.1); before = {f: os.path.getsize(os.path.join(d, "out/debug/bin", f)) for f in os.listdir(d + "/out/debug/bin")} if os.path.isdir(d + "/out/debug/bin") else {}
    t = time.time(); p = sh([exe, "build", "-c", "debug", "--keep-going"], d)
    print("GT", what, p.returncode, round(time.time() - t, 1), "s, free", free(), "MB", sum(os.path.getsize(os.path.join(r, f)) for r, _, fs in os.walk(d + r"\out") for f in fs) >> 20, "MB in out", flush=True)
    if p.returncode: print("GT", [l for l in (p.stdout + p.stderr).splitlines() if "error" in l][:8], flush=True)
    for l in (p.stdout + p.stderr).splitlines():
        if "LNK1136" in l:
            n = os.path.basename(l.split(" : ")[0])[:-4]; print("GT before", {k: v for k, v in before.items() if k.startswith(n + ".")}, flush=True)
def add(f, t): open(os.path.join(d, f), "a", encoding="utf-8", newline="\n").write(t)
print("GT free", free()); build("full")
S = "googletest/src/gtest.cc"; H = "googletest/include/gtest/internal/gtest-death-test-internal.h"; P = "googletest/include/gtest/gtest_prod.h"
for r in range(2):
    for i in range(7): add(S, f"\nint zz_edit_{r}{i}(void);\nint zz_edit_{r}{i}(void) {{ return {i}; }}\n"); build("source")
    for i in range(5): add(S, f"\n/* note {i} */\n"); build("comment")
    for i in range(3): add(P, f"\n/* note {i} */\n"); build("header comment")
    for i in range(4): add(S, f"\nint zz_again_{r}{i}(void);\nint zz_again_{r}{i}(void) {{ return {i}; }}\n"); build("source")
    for i in range(2): add(H, f"\nint zz_decl_{r}{i}(void);\n"); build("header")
