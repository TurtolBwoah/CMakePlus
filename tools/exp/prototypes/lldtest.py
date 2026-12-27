"""lldtest.py ROUNDS BUILD label=lld ... : relinks every program of a CMake build folder; wall and CPU."""
import subprocess,sys,os,re,time,shlex
R=int(sys.argv[1]); B=sys.argv[2]; C=[a.split('=',1) for a in sys.argv[3:]]
cm=[l for l in subprocess.run(['ninja','-t','commands'],cwd=B,capture_output=True,text=True).stdout.splitlines() if re.search(r' -o (bin|tests)/\S+ ',l) and 'clang++' in l and ' -c ' not in l]
cm=[re.search(r'\S*clang\+\+.*?(?= && )',l).group(0) for l in cm]
cm=[re.sub(r' -o \S+',' -o /tmp/lk.out',l) for l in cm]
os.makedirs('/tmp/lds',exist_ok=True); T={}
for r in range(R):
    for l,p in (C if r%2==0 else C[::-1]):
        d=f'/tmp/lds/{l}'; os.makedirs(d,exist_ok=True)
        if not os.path.exists(d+'/ld.lld'): os.symlink(p,d+'/ld.lld')
        t=[0,0]
        for c in cm:
            a=shlex.split(c); a[0]=os.environ['CXX']; s=time.time(); q=subprocess.Popen(a+['-fuse-ld=lld','-B'+d,f'--ld-path={d}/ld.lld'],cwd=B); _,st,u=os.wait4(q.pid,0); q.returncode=0
            if st: sys.exit('link failed '+c[:300])
            t[0]+=time.time()-s; t[1]+=u.ru_utime+u.ru_stime
        T.setdefault(l,[]).append(t)
f=C[0][0]
for l,_ in C: print(f"{l:8} {len(cm)} links wall {min(x[0] for x in T[l]):.2f} s cpu {min(x[1] for x in T[l]):.2f} s")
