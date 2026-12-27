import os, shutil, sys, runpy
sys.path.insert(0, os.path.dirname(__file__))
import features_test as f
n = 0
real = f.run
def run(cmakeplus, root, *args, **kw):
    global n
    n += 1
    if "msvc" in os.path.basename(root):
        shutil.copytree(root, os.path.join(sys.argv[2], f"before{n}"), dirs_exist_ok=True)
    out = real(cmakeplus, root, *args, **kw)
    print("=====", n, args, "\n", out, flush=True)
    return out
f.run = run
try:
    f.test_modules(os.path.abspath(sys.argv[1]), os.path.abspath("w"))
finally:
    for d in os.listdir("w"):
        if "msvc" in d: shutil.copytree(os.path.join("w", d), os.path.join(sys.argv[2], "after"), dirs_exist_ok=True)
