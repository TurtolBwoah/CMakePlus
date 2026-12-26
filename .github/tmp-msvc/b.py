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
exes = []
for v, t in V.items():
    d = "D:/b/" + v; os.makedirs(d)
    open(d + "/ext.h", "w").write("".join("extern " + l + "\n" for l in t.splitlines()))
    for n in range(4): open(f"{d}/s{n}.cpp", "w").write(src(n) + (MAIN if n == 0 else ""))
    open(d + "/defs.cpp", "w").write(INC + '#include "ext.h"\n' + t)
    fs = ["s0", "s1", "s2", "s3", "defs"]
    for f in fs: run(f'"{cc}" /nologo /std:c++20 /EHsc /O2 /Ob2 /Gy /Gw /MD /DNDEBUG /Z7 /c {d}/{f}.cpp /Fo{d}/{f}.obj' if cc != "cl" else f"cl /nologo /std:c++20 /EHsc /O2 /Ob2 /Gy /Gw /MD /DNDEBUG /Z7 /c {d}/{f}.cpp /Fo{d}/{f}.obj")
    for o, l in (("", fs), (" reversed", fs[::-1])):
        x = f"D:/b/{v}{len(o)}.exe"; run(f"link /nologo /OUT:{x} /DEBUG /OPT:REF /OPT:ICF /INCREMENTAL:NO " + " ".join(f"{d}/{f}.obj" for f in l)); exes.append((v + o, x))
for r in range(3):
    for n, x in exes: print("RESULT", n, run(x).stdout.strip(), flush=True)
