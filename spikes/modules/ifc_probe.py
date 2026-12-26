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
src="module;\n#include \"h.h\"\nexport module m;\nexport inline int f(int x) { int y = x + H; return y * 2; }\nexport template<class T> T g(T x) { return x + 1; }\n"
w("h.h","#define H 3\ninline int hh() { return 1; }\n"); w("m.ixx",src); w("i.cpp","import m;\nint k() { return f(1) + g(2); }\n")
def iface(n): cl("/interface","/ifcOutput",n+".ifc","/Fo"+n+".obj","m.ixx")
def imp(n,ifc): cl("/reference","m="+ifc+".ifc","/Fo"+n+".obj","i.cpp")
iface("a"); iface("b"); diff("same source: ifc","a.ifc","b.ifc"); diff("same source: obj","a.obj","b.obj")
imp("ia","a"); imp("ib","b"); diff("same source: importer","ia.obj","ib.obj")
old=hashlib.sha256(rd("m.ixx")).digest()
w("m.ixx",src+"// a comment\n"); new=hashlib.sha256(rd("m.ixx")).digest()
iface("c"); diff("comment: ifc","a.ifc","c.ifc"); diff("comment: obj","a.obj","c.obj")
imp("ic","c"); diff("comment: importer, new ifc","ia.obj","ic.obj")
imp("id","a"); diff("comment: importer, old ifc against new ifc","id.obj","ic.obj")
for n in ("a.ifc","c.ifc","a.obj","ia.obj","ic.obj","id.obj"):
    b=rd(n); print(n,"old hash at",b.find(old),"new hash at",b.find(new),"old hex",b.lower().find(old.hex().encode()),"name",b.find(b"m.ixx"))
w("h.h","#define H 3\ninline int hh() { return 1; }\n// c\n"); iface("e"); diff("comment in header: ifc","c.ifc","e.ifc")
