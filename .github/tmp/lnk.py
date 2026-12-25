# Temporary: find the cause of LNK1236 in test_std_pch.
import collections, glob, os, shutil, struct, subprocess, sys, time

exe = os.path.abspath(sys.argv[1])
rounds = int(sys.argv[2])
env = dict(os.environ, CMAKEPLUS_TOOLCHAIN="msvc")
W = os.path.abspath("lnkwork")

def write(root, files):
    for k, v in files.items():
        p = os.path.join(root, k)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w", newline="\n") as f: f.write(v)

def build(root):
    p = subprocess.run([exe, "build"], cwd=root, env=env, capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr

def members(lib):
    d = open(lib, "rb").read(); at = 8; out = []
    while at + 60 <= len(d):
        h = d[at:at+60]; size = int(h[48:58]); b = d[at+60:at+60+size]
        if b[:4] == b"\0\0\xff\xff": coff = struct.unpack_from("<I", b, 8)[0]
        else: coff = struct.unpack_from("<I", b, 4)[0] if len(b) > 8 else 0
        out.append((h[:16].decode().strip(), h[16:28].decode().strip(), size, coff)); at += 60 + size + (size & 1)
    return out

BASE = 'format = 1\n[project]\nname = "stdpch"\n[target.core]\ntype = "static"\nsources = ["src/*.cpp"]\nstd_pch = true\n[target.app]\ntype = "executable"\nsources = ["app/*.cpp"]\ndeps = ["core"]\n'
LIB2 = '\n[target.lib2]\ntype = "static"\nsources = ["lib2/*.cpp"]\nincludes = ["lib2/inc"]\ndefines = ["LIB2_BUILD=1"]\nstd_pch = true\n[target.lib3]\ntype = "static"\nsources = ["lib3/*.cpp"]\nincludes = ["lib3/inc"]\nstd_pch = true\n'

def scenario(i, second_lib, wait):
    root = os.path.join(W, f"{os.path.basename(os.path.dirname(exe))}{second_lib}{wait}{i}"); shutil.rmtree(root, ignore_errors=True)
    write(root, {"cmakeplus.toml": BASE,
        "src/a.cpp": "#include <vector>\nint a() { std::vector<int> v{1, 2}; return v[1]; }\n",
        "src/b.cpp": "#include <string>\n#include <vector>\nint b() { return int(std::string(\"abc\").size()); }\n",
        "app/main.cpp": "int a(); int b();\nint main() { return a() + b() == 5 ? 0 : 1; }\n"})
    log = []
    for step in range(3):
        if step == 1: write(root, {"src/c.cpp": "#include <map>\nint c() { return int(std::map<int, int>{}.size()); }\n"})
        if step == 2:
            if second_lib:
                write(root, {"lib2/l.cpp": "#include <deque>\n#include <vector>\nint l() { return int(std::deque<int>{1}.size()); }\n",
                             "lib2/inc/l2.h": "#pragma once\n", "lib3/inc/vector": "#include <../include/vector>\n",
                             "lib3/s.cpp": "#include <vector>\nint s() { return int(std::vector<int>{}.size()); }\n",
                             "cmakeplus.toml": BASE + LIB2})
            else:
                write(root, {"src/d.cpp": "#include <deque>\nint d() { return int(std::deque<int>{1}.size()); }\n"})
        if wait: time.sleep(1.1)
        rc, out = build(root)
        log.append(members(os.path.join(root, "out/debug/lib/core.lib")))
        if rc: return root, step, out, log
    return root, None, "", log

stats = collections.Counter()
for second_lib in (True, False):
    for wait in (False,):
        for i in range(rounds):
            root, bad, out, log = scenario(i, second_lib, wait)
            if bad is None: shutil.rmtree(root, ignore_errors=True)
            pch = [[(m[1], m[2], m[3]) for m in l if "pch" in m[0] or m[0].startswith("/")and m[2] > 100000] for l in log]
            same = any(a and b and a[-1][2] == b[-1][2] for a, b in zip(pch, pch[1:]))
            stats[(second_lib, wait, "same stamp" if same else "other stamp", bad is not None)] += 1
            if i == 0: print("sample", log, flush=True)
            if bad is not None:
                print("FAIL", second_lib, wait, "step", bad, "same", same, pch, flush=True)
                print(out[-700:])
                if stats["shown"] < 4:
                    stats["shown"] += 1
                    rsp = [r for r in glob.glob(root + "/out/debug/rsp/*.rsp") if "/SUBSYSTEM" in open(r).read()][0]
                    vc = glob.glob(r"C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Tools\MSVC\*\bin\Hostx64\x64\link.exe")[-1]
                    print("rsp", open(rsp).read()[:800])
                    print("again:", build(root)[1][-300:])
                    for f in glob.glob(root + "/out/debug/bin/*.ilk"):
                        print("remove", f); os.remove(f)
                    print("no ilk:", build(root)[1][-300:])
                print(flush=True)
    print(second_lib, dict(stats), flush=True)
for k, v in stats.items(): print(k, v)
