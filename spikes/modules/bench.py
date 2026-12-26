"""bench.py <proj> <compiler gcc|clang> <tool cmake|cmp> [cxx] : times full/noop/edits."""
import os,sys,subprocess,time,shutil,re
src,comp,tool=sys.argv[1:4]
RUN=os.environ.get("BENCH_RUN","/tmp/m/run"); BIN=os.environ.get("BENCH_BIN","/tmp/pt/bin"+os.pathsep+"/tmp/b/bin")
cxx=sys.argv[4] if len(sys.argv)>4 else {"gcc":"g++-14","clang":"clang++","msvc":"cl","clang-cl":"clang-cl"}[comp]
name=f"{os.path.basename(src)}-{comp}-{tool}"; d=f"{RUN}/{name}"
shutil.rmtree(d,ignore_errors=True); shutil.copytree(src,d,ignore=shutil.ignore_patterns("out","build",".cmakeplus","compile_commands.json"))
env=dict(os.environ,PATH=BIN+os.pathsep+os.environ["PATH"],PYTHONPATH=os.environ.get("PYTHONPATH","/tmp/pt"),CMAKEPLUS_TOOLCHAIN=comp)
if comp in("gcc","clang"): env["CXX"]=cxx
lib="-stdlib=libc++" if comp=="clang" else ""
cfg=["cmake","-S",".","-B","build","-GNinja","-DCMAKE_BUILD_TYPE=Debug","-DCMAKE_CXX_COMPILER="+cxx,"-DCMAKE_CXX_FLAGS="+lib]
if os.environ.get("SCAN"): cfg.append("-DCMAKE_CXX_COMPILER_CLANG_SCAN_DEPS="+os.environ["SCAN"])
bld=["cmake","--build","build"] if tool=="cmake" else ["cmakeplus","build"]
def run(*cs):
    t=time.time(); o=""
    for c in cs:
        r=subprocess.run(c,cwd=d,env=env,capture_output=True,text=True); o+=r.stdout+r.stderr
        if r.returncode: print(name,"FAILED",c,"\n",o[-2500:]); sys.exit(1)
    return time.time()-t,o
def steps(o): 
    m=re.findall(r"\[(\d+)/\d+\]",o); return m[-1] if m else "0"
def edit(f,fn):
    p=os.path.join(d,f); s=open(p).read(); n=fn(s); assert n!=s; open(p,"w").write(n)
t,o=run(*([cfg,bld] if tool=="cmake" else [bld])); res=[("full",t,steps(o))]
def med(label,f,fn,k=5):
    ts=[]
    for i in range(k):
        time.sleep(.25)
        if f: edit(f,lambda s:fn(s,i))
        t,o=run(bld); ts.append((t,steps(o)))
    ts.sort(); res.append((label,)+ts[k//2])
run(bld)
named=os.path.exists(d+"/lib/m0.cppm")
med("noop",None,None)
b="lib/m3.cpp" if named else "lib/u3.cpp"
med("body edit",b,lambda s,i:s.replace("% 17","% 17 + 0") )
med("comment",b,lambda s,i:s+f"// c{i}\n")
if named:
    med("iface comment","lib/m1.cppm",lambda s,i:s+f"// c{i}\n")
    med("iface body","lib/m1.cppm",lambda s,i:s.replace("{ return ","{ return 1 + "),3)
print(f"{name:26}"+"  ".join(f"{l} {t:.3f}s/{s}" for l,t,s in res),flush=True)
