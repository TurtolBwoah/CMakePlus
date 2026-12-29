import glob, os, re, struct, sys, time
sys.path.insert(0, "tests/integration")
import features_test as t

wind, work = os.path.abspath(sys.argv[1]), sys.argv[2]
real, stamps = t.run, {}

def objects(root):
    out = {}
    for f in glob.glob(os.path.join(root, "**", "*.obj"), recursive=True):
        with open(f, "rb") as h:
            d = h.read(12)
        big = d[:4] == b"\0\0\xff\xff"
        out[os.path.basename(f)] = struct.unpack_from("<I", d, 8 if big else 4)[0]
    return out

def run(w, root, *args, **kw):
    out = real(w, root, *args, **kw)
    base = os.path.dirname(os.path.dirname(root))
    if len(stamps) < 2:
        stamps[args[0]] = objects(os.path.join(base, "home" if args[0] == "warm" else "mine"))
        if args[0] == "warm" and wait == 0: pass
    if args[0] == "build" and wait: time.sleep(wait)
    return out

t.run = run
for wait in (0, 1.1):
    for i in range(30):
        stamps.clear()
        time.sleep(i * 0.037 % 1)
        try:
            t.test_warm(wind, os.path.join(work, f"{wait}-{i}"))
            r = "ok"
        except t.Failure as e:
            r = "FAIL " + " ".join(re.findall(r"cache: .*", str(e)))
        a, b = stamps.get("build", {}), stamps.get("warm", {})
        print(wait, i, r, {k: b[k] - a[k] for k in a if k in b}, flush=True)
