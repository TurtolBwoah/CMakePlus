import glob, os, re, struct, sys, time
sys.path.insert(0, "tests/integration")
import features_test as t

os.environ.update(WINDHOVER_CACHE_VERIFY="0", WINDHOVER_BACKGROUND="0")
wind, work = os.path.abspath(sys.argv[1]), sys.argv[2]
real, stamps = t.run, {}

def objects(root):
    out = {}
    for f in glob.glob(os.path.join(root, "**", "*.obj"), recursive=True):
        with open(f, "rb") as h:
            d = h.read(12)
        big = d[:4] == b"\0\0\xff\xff"
        out[os.path.basename(f)] = (struct.unpack_from("<I", d, 8 if big else 4)[0], os.stat(f).st_mtime)
    return out

def run(w, root, *args, **kw):
    out = real(w, root, *args, **kw)
    base = os.path.dirname(os.path.dirname(root))
    if len(stamps) < 2:
        stamps[args[0]] = objects(os.path.join(base, "home" if args[0] == "warm" else "mine"))
    if args[0] == "build" and wait: time.sleep(wait)
    return out

t.run = run
for wait in (0, 1.1):
    for i in range(70 if not wait else 15):
        stamps.clear()
        time.sleep(i * 0.037 % 1)
        try:
            t.test_warm(wind, os.path.join(work, f"{wait}-{i}"))
            r = "ok"
        except t.Failure as e:
            r = "FAIL " + " ".join(re.findall(r"cache: .*", str(e)))
            for f in glob.glob(os.path.join(work, f"{wait}-{i}", "warm", "**", "cache-status.txt"), recursive=True):
                print(f[-60:], open(f).read())
            for f in glob.glob(os.path.join(work, f"{wait}-{i}", "warm", "**", "build.ninja"), recursive=True):
                print(f[-60:], re.findall(r"--key \w+", open(f, encoding="utf-8").read()))
        a, b = stamps.get("build", {}), stamps.get("warm", {})
        print(wait, i, r, {k: (b[k][0] - a[k][0], round(b[k][1] - a[k][1], 2)) for k in a if k in b and "last" not in k}, flush=True)
