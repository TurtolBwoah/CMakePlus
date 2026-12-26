import sys, os, struct, hashlib, glob
root = sys.argv[1]
def entries(p):
    d = open(p, "rb").read(); big = d[:4] == b"\0\0\xff\xff"
    n = struct.unpack_from("<I", d, 44)[0] if big else struct.unpack_from("<H", d, 2)[0]; t = 56 if big else 20; out = []; strs = b""; lists = []
    for i in range(n):
        a = t + 40 * i
        if d[a:a+8] != b".debug$S": continue
        size, frm = struct.unpack_from("<II", d, a + 16); s = d[frm:frm+size]; q = 4
        while q + 8 <= len(s):
            k, l = struct.unpack_from("<II", s, q); b = s[q+8:q+8+l]
            if k == 0xF3: strs = b
            if k == 0xF4: lists.append(b)
            q += 8 + ((l + 3) & ~3)
    for b in lists:
        q = 0
        while q + 6 <= len(b):
            nm, sz, kind = struct.unpack_from("<IBB", b, q); out.append((strs[nm:strs.find(b"\0", nm)].decode(errors="replace"), kind, b[q+6:q+6+sz].hex()[:12])); q += (6 + sz + 3) & ~3
    return out
h = hashlib.sha256(open(root + "/src/big.h", "rb").read()); print("big.h", h.hexdigest()[:12])
for p in (glob.glob(root + "/out/debug/**/*.obj", recursive=True))[:6]:
    e = entries(p); print(p[len(root):], len(e), [(os.path.basename(x[0]), x[2]) for x in e][:7])
for p in glob.glob(root + "/out/debug/**/*.pch", recursive=True): d = open(p, "rb").read(); print(p[len(root):], len(d), d.count(h.digest()))
for l in open(root + "/out/debug/build.ninja"):
    if "s5.cpp" in l and "cmd" in l or "PCH" in l: print(l.strip()[:900])
