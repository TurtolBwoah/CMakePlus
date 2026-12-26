import os, subprocess, sys
cc = sys.argv[1]; os.makedirs("D:/b", exist_ok=True); os.chdir("D:/b")
vs = subprocess.run([r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe","-latest","-property","installationPath"],capture_output=True,text=True).stdout.strip()
out = subprocess.run(f'"{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && set', capture_output=True, text=True, shell=True).stdout
E = dict(l.split("=",1) for l in out.splitlines() if "=" in l)
A = "template std::string std::vformat(std::string_view, std::format_args);\n"
B = "template std::back_insert_iterator<std::string> std::vformat_to(std::back_insert_iterator<std::string>, std::string_view, std::format_args);\n"
C = "template std::format_context::iterator std::vformat_to(std::format_context::iterator, std::string_view, std::format_args);\n"
V = {"base": "", "all": A + B + C, "vformat": A, "vformat_to": B + C}
INC = "#include <format>\n#include <string>\n#include <chrono>\n#include <cstdio>\n"
def src(n): return INC + '#include "ext.h"\n' + f"""std::string f{n}(int i, double d, const char* s) {{ return std::format("{{}} {{:>8}} {{:.3f}} {{}}", i, i * {n}, d, s); }}
void g{n}(std::string& o, int i) {{ std::format_to(std::back_inserter(o), "{{}}-{{:x}};", i, i); }}
std::string h{n}(int i) {{ return std::format("{{}}", i); }}
"""
MAIN = """
template<class F> void t(const char* n, F f) { double best = 1e9; std::size_t z = 0; for (int r = 0; r < 9; ++r) { auto a = std::chrono::steady_clock::now(); for (int i = 0; i < 1500000; ++i) z += f(i); double d = std::chrono::duration<double>(std::chrono::steady_clock::now() - a).count(); if (d < best) best = d; } std::printf(" %s %.1f ns (%zu)", n, best / 1.5e6 * 1e9, z % 10); }
int main() { std::string o; t("format", [](int i) { return f0(i, i * 0.5, "abc").size(); }); t("format_to", [&](int i) { o.clear(); g0(o, i); return o.size(); }); t("format int", [](int i) { return h0(i).size(); }); std::printf("\\n"); }
"""
def run(c):
    p = subprocess.run(c, env=E, capture_output=True, text=True, shell=True)
    if p.returncode: print(c, p.stdout[-1500:], p.stderr[-500:])
    return p

import random, re, statistics
random.seed(5); exes = {}
FL = "/nologo /std:c++20 /EHsc /O2 /Ob2 /Gy /Gw /MD /DNDEBUG /Z7 /c"
for v in ("base", "vformat"):
    t = V[v]; d = "D:/b/" + v; os.makedirs(d)
    open(d + "/ext.h", "w").write("".join("extern " + l + "\n" for l in t.splitlines()))
    for n in range(4): open(f"{d}/s{n}.cpp", "w").write(src(n) + (MAIN if n == 0 else ""))
    open(d + "/defs.cpp", "w").write(INC + '#include "ext.h"\n' + t)
    for f in ("s0", "s1", "s2", "s3", "defs"): run(f"cl {FL} {d}/{f}.cpp /Fo{d}/{f}.obj")
    objs = " ".join(f"{d}/{f}.obj" for f in ("s0", "s1", "s2", "s3", "defs"))
    link = f"link /nologo /DEBUG /OPT:REF /OPT:ICF /INCREMENTAL:NO {objs}"
    run(f"{link} /OUT:{d}/m.exe /MAP:{d}/m.map")
    names = sorted(set(re.findall(r"^ 0001:\S+\s+(\S+)\s+\S+ f", open(d + "/m.map").read(), re.M)))
    print("functions", v, len(names))
    exes[v] = []
    for k in range(24):
        random.shuffle(names); open(f"{d}/o{k}.txt", "w").write("\n".join(names) + "\n")
        run(f"{link} /ignore:4037 /OUT:{d}/x{k}.exe /ORDER:@{d}/o{k}.txt"); exes[v].append(f"{d}/x{k}.exe")
    dis = run(f"dumpbin /disasm:nobytes {d}/s0.obj").stdout
    m = re.search(r"^\?f0@@.*?(?=^\S)", dis, re.M | re.S); print("CALLS f0", v, re.findall(r"call\s+(\S+)", m[0]) if m else None)
res = {v: {} for v in exes}
for r in range(3):
    for k in range(24):
        for v in exes:
            for n, x in re.findall(r"(format(?:_to| int)?) ([\d.]+) ns", run(exes[v][k].replace("/", "\\")).stdout): res[v].setdefault(n, {}).setdefault(k, []).append(float(x))
for n in ("format", "format_to", "format int"):
    for v in exes:
        b = sorted(min(x) for x in res[v][n].values())
        print(f"RESULT {n} {v}: median {statistics.median(b):.1f} mean {statistics.mean(b):.1f} min {b[0]} max {b[-1]} stdev {statistics.stdev(b):.1f}", flush=True)
