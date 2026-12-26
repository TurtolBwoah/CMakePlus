"""What changes in an .ifc and in importers' objects after a comment edit (run in a VS prompt)."""
import hashlib,os,subprocess,sys,tempfile
os.chdir(tempfile.mkdtemp())
def w(f,s): open(f,"w",newline="\n").write(s)
def cl(*a):
    r=subprocess.run(["cl","/nologo","/c","/std:c++20","/EHsc","/Z7","/Brepro",*a],capture_output=True,text=True)
    if r.returncode: print(r.stdout); sys.exit(1)
def rd(f): return open(f,"rb").read()
def diff(l,a,b):
    a,b=rd(a),rd(b); d=[i for i in range(min(len(a),len(b))) if a[i]!=b[i]]
    runs=[]
    for i in d:
        if runs and i-runs[-1][1]<=8: runs[-1][1]=i
        else: runs.append([i,i])
    print(l,"sizes",len(a),len(b),"differing",len(d),"runs",[(hex(x),y-x+1) for x,y in runs[:12]],flush=True)
def dump(n,at,k=112):
    b=rd(n)
    for o in range(at,min(at+k,len(b)),16): print(" ",n,hex(o),b[o:o+16].hex(" ",4),"".join(chr(c) if 32<=c<127 else "." for c in b[o:o+16]))
    print("  content hash ok:",hashlib.sha256(b[36:]).digest()==b[4:36],flush=True)
base="module;\n#include \"h.h\"\nexport module m;\nexport inline int f(int x) { int y = x + H + hh(); return y * 2; }\nexport template<class T> T g(T x) { return x + hh(); }\n"
h="#pragma once\n#define H 3\ninline int hh() { return 1; }\n"
second="export module n;\nimport m;\nexport inline int nf(int x) { return f(x) + g(x); }\n"
w("h.h",h); w("i.cpp","import n;\nint k() { return nf(1); }\n"); w("n.ixx",second)
def build(n):
    cl("/interface","/ifcOutput",n+"m.ifc","/Fo"+n+"m.obj","m.ixx")
    cl("/interface","/ifcOutput",n+"n.ifc","/reference","m="+n+"m.ifc","/Fo"+n+"n.obj","n.ixx")
    cl("/reference","m="+n+"m.ifc","/reference","n="+n+"n.ifc","/Fo"+n+"i.obj","i.cpp")
w("m.ixx",base); build("a")
hashes={}
def sha(f): return hashlib.sha256(rd(f)).digest()
hashes["m.ixx"]=sha("m.ixx"); hashes["h.h"]=sha("h.h")
for n in ("am.ifc","an.ifc","am.obj","an.obj","ai.obj"):
    b=rd(n); print(n,{k:[hex(i) for i in range(len(b)) if b.startswith(v,i)] for k,v in hashes.items()})
at=rd("am.ifc").find(hashes["m.ixx"]); dump("am.ifc",at-96,224)
for i,extra in enumerate(["// a","//ab","// a\n","// a\n// b\n","//"+"x"*300+"\n"]):
    w("m.ixx",base+extra); n="v%d"%i; build(n); print("extra",repr(extra[:12]),"source size",len(base+extra))
    diff(" m.ifc","am.ifc",n+"m.ifc"); diff(" n.ifc","an.ifc",n+"n.ifc"); diff(" i.obj","ai.obj",n+"i.obj"); dump(n+"m.ifc",at-32,64)
w("m.ixx",base); w("h.h",h+"// c\n"); build("h"); print("header comment"); diff(" m.ifc","am.ifc","hm.ifc"); diff(" n.ifc","an.ifc","hn.ifc"); diff(" i.obj","ai.obj","hi.obj")
import re
print([m.group().decode() for m in re.finditer(rb"[ -~]{5,}",rd("am.ifc"))])
