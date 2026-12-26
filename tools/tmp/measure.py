import os, shutil, statistics, subprocess, sys, tempfile, time
new, old, catch = sys.argv[1:4]
root = tempfile.mkdtemp()
os.chdir(root)
os.environ["CMAKEPLUS_TOOLCHAIN"] = "msvc" if os.name == "nt" else "gcc"
N = 200
def sh(*c, ok=True):
    p = subprocess.run(c, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    if ok and p.returncode: print(p.stdout[-3000:]); raise SystemExit(f"{c} -> {p.returncode}")
    return p.stdout
def bench(title, cmds, reps=7):
    t = {n: [] for n in cmds}
    for _ in range(reps):
        for n, c in cmds.items():
            s = time.perf_counter(); sh(*c); t[n].append(time.perf_counter() - s)
    print(title, {n: f"{statistics.median(v):.3f} (min {min(v):.3f})" for n, v in t.items()}, flush=True)
os.mkdir("syn"); os.chdir("syn"); os.mkdir("src")
open("src/t.c", "w").write("int main(void){return 0;}\n")
m = 'format = 1\n[project]\nname = "syn"\n'
c = "cmake_minimum_required(VERSION 3.20)\nproject(syn C)\nenable_testing()\n"
me = "project('syn','c')\n"
for i in range(N):
    m += f'[target.t{i}]\ntype = "test"\nsources = ["src/t.c"]\n'
    c += f"add_executable(t{i} src/t.c)\nadd_test(NAME t{i} COMMAND t{i})\n"
    me += f"test('t{i}', executable('t{i}','src/t.c'))\n"
open("cmakeplus.toml", "w").write(m); open("CMakeLists.txt", "w").write(c); open("meson.build", "w").write(me)
sh(new, "build"); sh("cmake", "-S", ".", "-B", "cm", "-G", "Ninja"); sh("cmake", "--build", "cm")
sh("meson", "setup", "mes", "."); sh("meson", "compile", "-C", "mes")
j = str(os.cpu_count())
print("cpus", j)
bench(f"{N} empty tests", {"new": [new, "test", "--no-build"], "old": [old, "test", "--no-build"],
      "ctest": ["ctest", "--test-dir", "cm", "-j", j], "meson": ["meson", "test", "-C", "mes", "--no-rebuild", "-j", j]})
os.chdir(root); os.mkdir("one"); os.chdir("one")
shutil.copytree(catch, "catch2")
cases = "".join(f'TEST_CASE("c{i}") {{ auto e = std::chrono::steady_clock::now() + std::chrono::milliseconds(100); while (std::chrono::steady_clock::now() < e) {{}} CHECK(true); }}\n' for i in range(40))
open("t.cpp", "w").write('#include "catch_amalgamated.hpp"\n#include <chrono>\n' + cases)
base = 'format = 1\n[project]\nname = "one"\ncxx_std = "c++20"\n[target.big]\ntype = "test"\nsources = ["t.cpp", "catch2/*.cpp"]\nincludes = ["catch2"]\n'
open("cmakeplus.toml", "w").write(base)
sh(old, "build")
bench("one program, 40 cases of 0.1 s, before", {"old": [old, "test", "--no-build"]}, 3)
open("cmakeplus.toml", "w").write(base + "test.parallel_cases = true\ntest.inputs = []\n")
sh(new, "test")
bench("one program, 40 cases of 0.1 s, now", {"split": [new, "test", "--no-build", "--rerun"], "unchanged": [new, "test"]}, 5)
