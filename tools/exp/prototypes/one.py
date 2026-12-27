# idea 73: same files as separate compilers, as one compiler process, and as unity files (headers+templates once)
import json,os,shlex,subprocess,re,glob,sys,time
H='/home/user/'; CC=sys.argv[1]; D='/tmp/one'; os.makedirs(D,exist_ok=True)
cs=[c for c in json.load(open(H+'b/pb/compile_commands.json')) if '/libprotoc.dir/' in c['command'] and '/compiler/cpp/' in c['file']]
a=shlex.split(cs[0]['command']); i=a.index('-o'); base=[x for x in a[1:i]+a[i+2:] if x not in('-g','-O0','-O2','-c',cs[0]['file'])]+['-O0','-g']
F=[c['file'] for c in cs]; d=cs[0]['directory']; print(len(F),'files')
incs={}
for f in F:
    for l in open(f):
        if re.match(r'#include',l) and 'port_' not in l: incs[l]=incs.get(l,0)+1
open(D+'/p.h','w').write('#pragma once\n'+''.join(l for l,n in incs.items() if n>=3))
def run(a,cwd=d):
    t=time.time(); p=subprocess.Popen(a,cwd=cwd,stderr=open(D+'/err','w')); _,s,u=os.wait4(p.pid,0); p.returncode=0
    if s: print(open(D+'/err').read()[:1500]); sys.exit('fail')
    return u.ru_utime+u.ru_stime
print('pch',round(run([CC]+base+['-x','c++-header',D+'/p.h','-fpch-instantiate-templates','-o',D+'/p.pch']),2))
q=base+['-include-pch',D+'/p.pch']
sep=[sum(run([CC]+q+['-c',f,'-o',D+'/x.o']) for f in F) for _ in range(2)]
cc1=subprocess.run([CC]+q+['-c',F[0],'-o','OUT','-###'],cwd=d,capture_output=True,text=True).stderr.splitlines()[-1]
c=shlex.split(cc1); j=c.index('-o'); c=c[:j]+c[j+2:]; c=[x for x in c if x!=F[0] and x!='-disable-free' and x!='-clear-ast-before-backend']
k=c.index('-main-file-name'); c=c[:k]+c[k+2:]
one=[run(c+F,D) for _ in range(2)]
print('separate %.2f  one process %.2f'%(min(sep),min(one)))
emp=D+'/e.cpp'; open(emp,'w').write('\n'); e=min(run([CC]+q+['-c',emp,'-o',D+'/x.o']) for _ in range(5)); print('empty file with this pch %.3f s x %d = %.2f'%(e,len(F),e*len(F)))
for n in (4,1):
    t=0
    for k in range(n):
        open(D+f'/u{k}.cpp','w').write(''.join(f'#include "{f}"\n' for f in F[k::n]))
        try: t+=run([CC]+q+['-c',D+f'/u{k}.cpp','-o',D+f'/u{k}.o'])
        except SystemExit: print('unity',n,'does not compile'); t=None; break
    if t: print('unity in %d files %.2f'%(n,t))
