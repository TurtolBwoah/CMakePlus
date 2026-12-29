# Gives the old objects the time stamp of the new ones, as if both were made in one second.
import glob, os, sys
sys.path.insert(0, "tests/integration")
import features_test as t

os.environ.update(WINDHOVER_CACHE_VERIFY="0", WINDHOVER_BACKGROUND="0")
wind, work = os.path.abspath(sys.argv[1]), sys.argv[2]
real, same = t.run, False

def objects(root):
    return {os.path.basename(f): f for f in glob.glob(os.path.join(root, "**", "*.obj"), recursive=True) if "last" not in f}

def run(w, root, *args, **kw):
    out = real(w, root, *args, **kw)
    if args[0] == "warm" and same:
        base = os.path.dirname(os.path.dirname(root))
        new = objects(os.path.join(base, "home"))
        for name, f in objects(os.path.join(base, "mine")).items():
            at = 8 if open(f, "rb").read(4) == b"\0\0\xff\xff" else 4
            st = os.stat(f)
            with open(new[name], "rb") as n, open(f, "r+b") as o:
                n.seek(at); o.seek(at); o.write(n.read(4))
            os.utime(f, ns=(st.st_atime_ns, st.st_mtime_ns))
    return out

t.run = run
for same in (False, True, False, True):
    try:
        t.test_warm(wind, os.path.join(work, str(same)))
    except t.Failure as e:
        print(e)
    print("same second:", same, flush=True)
