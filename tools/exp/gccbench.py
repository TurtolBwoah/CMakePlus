import json,os,shlex,subprocess,sys,time,math,hashlib
# gccbench.py WORK ROUNDS SRCDIRS(:) label=cc1dir ...
W,R=sys.argv[1],int(sys.argv[2]); S=sys.argv[3].split(':'); C=[a.split('=') for a in sys.argv[4:]]
pick=['chrono-test.cc','format-test.cc','/manifest.cpp','catch_amalgamated.cpp','/builder.cpp','zstd_compress.c']
J=[];A=[]
for s in S:
    b=f'{W}/m-{os.path.basename(s)}'
    subprocess.run(['cmake','-S',s,'-B',b,'-GNinja','-DCMAKE_BUILD_TYPE=Debug','-DFMT_TEST=ON','-DCMAKE_EXPORT_COMPILE_COMMANDS=ON','-DCMAKE_C_COMPILER=gcc-13','-DCMAKE_CXX_COMPILER=g++-13'],check=True,stdout=subprocess.DEVNULL)
    for c in json.load(open(b+'/compile_commands.json')):
        a=shlex.split(c['command']); i=a.index('-o'); a=[x for x in a[:i]+a[i+2:] if x!='-g']
        A.append((c['file'],c['directory'],a))
        if any(c['file'].endswith(p) for p in pick):
            for o in (['-O0','-g'],['-O2']): J.append((c['file'].split('/')[-1]+o[0],c['directory'],a+o))
T={}
for r in range(R):
    for n,d,a in J:
        for l,b in (C if r%2==0 else C[::-1]):
            p=subprocess.Popen(a+([f'-B{b}/'] if b else [])+['-o',f'{W}/o.o'],cwd=d,stderr=subprocess.DEVNULL); _,s,u=os.wait4(p.pid,0); p.returncode=0
            if s: sys.exit(f'{l} failed on {n}')
            T.setdefault((l,n),[]).append(u.ru_utime+u.ru_stime)
f=C[0][0]
for l,_ in C:
    g=math.exp(sum(math.log(min(T[l,j[0]])/min(T[f,j[0]])) for j in J)/len(J))-1
    print(f'{l:10}{g:+.1%} ',' '.join(f'{min(T[l,j[0]]):.2f}' for j in J),flush=True)
print(' '.join(j[0] for j in J))
def obj(k):
    n,d,a,b,o=k; f=f'{W}/id{hashlib.md5((n+b+str(o)).encode()).hexdigest()}.o'
    subprocess.run(a+([f'-B{b}/'] if b else [])+o+['-o',f],cwd=d,stderr=subprocess.DEVNULL)
    if not os.path.exists(f): return 'fails'  # e.g. a test that is meant not to compile
    h=open(f,'rb').read(); os.unlink(f); return hashlib.sha256(h).hexdigest()
from concurrent.futures import ThreadPoolExecutor as X
with X(os.cpu_count()) as x:
    l,b=C[-1]; ks=[(n,d,a,v,o) for n,d,a in A for o in (['-O0','-g'],['-O2']) for v in (C[0][1],b)]
    h=list(x.map(obj,ks)); bad=[ks[i][0]+ks[i][4][0] for i in range(0,len(h),2) if h[i]!=h[i+1]]
    print(f'{l} vs {f}: {len(h)//2} objects, {len(bad)} differ, {h.count("fails")} do not compile',bad[:10])
