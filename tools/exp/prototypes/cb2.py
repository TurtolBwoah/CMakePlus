#!/usr/bin/env python3
"""cb2.py ROUNDS label=bin[,ENV=V] ... : single compiles as CMake+ runs them (with a PCH) and without; interleaved; CPU s."""
import json,os,sys,shlex,subprocess,time,math,re,statistics as st
H='/home/user/'
W=[('fmt','format-test.cc',0),('pb','protobuf/descriptor.cc',0),('cmp','/manifest.cpp',1),('cmp','/builder.cpp',1),('cmp','/cmake_import.cpp',1),('pb','cpp/message.cc',1),('pb','parser.cc',1)]
R=int(sys.argv[1]); C=[]
for s in sys.argv[2:]:
    l,r=s.split('=',1); b,*env=r.split(','); C.append((l,b,{**os.environ,**dict(x.split('=',1) for x in env)}))
J=[]; T={}; WT={}
def run(a,d,env):
    t=time.time(); p=subprocess.Popen(a,cwd=d,env=env,stderr=subprocess.DEVNULL); _,s,u=os.wait4(p.pid,0); p.returncode=0
    if s: sys.exit('failed '+' '.join(a)[-300:])
    return u.ru_utime+u.ru_stime, time.time()-t
def rec(l,n,r): T.setdefault((l,n),[]).append(r[0]); WT.setdefault((l,n),[]).append(r[1])
open('/tmp/empty.cpp','w').write('int main(){}\n')
for r in range(R):
  for l,b,env in (C if r%2==0 else C[::-1]):
    t=[run([b,'-c','/tmp/empty.cpp','-o','/tmp/e.o'],'/tmp',env) for _ in range(20)]
    rec(l,'start',(min(x[0] for x in t),min(x[1] for x in t)))
  for p,f,pch in W:
    e=[c for c in json.load(open(f'{H}b/{p}/compile_commands.json')) if c['file'].endswith(f)][0]
    a=shlex.split(e['command']); i=a.index('-o'); src=e['file']; a=a[1:i]+a[i+2:]
    a=[x for x in a if x not in('-g','-O0','-O2','-c',src)]+(['-I'+os.path.dirname(src)] if pch else []); d=e['directory']
    for o in (['-O0','-g'],['-O2']):
      n=f.split('/')[-1]+o[0]+('+pch' if pch else '')
      if pch:
        inc=[x for x in open(src) if re.match(r'\s*#\s*include',x) and 'port_def' not in x and 'port_undef' not in x]
        open('/tmp/pch.h','w').write('#pragma once\n'+''.join(inc))
      for l,b,env in (C if r%2==0 else C[::-1]):
        q=[b]+a+o; g=f'/tmp/{l}.pch'
        if pch:
            rec(l,n+'(make)',run(q+['-x','c++-header','/tmp/pch.h','-fpch-instantiate-templates','-o',g],d,env)); q+=['-include-pch',g]
        rec(l,n,run(q+['-c',src,'-o',f'/tmp/{l}.o'],d,env))
N=[k[1] for k in T if k[0]==C[0][0]]; f0=C[0][0]
G={'all':[n for n in N if n!='start'],'debug+pch':[n for n in N if '-O0+pch' in n and 'make' not in n],'release+pch':[n for n in N if '-O2+pch' in n and 'make' not in n],'no pch':[n for n in N if 'pch' not in n and n!='start']}
for l,_,_ in C:
    g=lambda X,fn,ns: math.exp(sum(math.log(fn(X[l,n])/fn(X[f0,n])) for n in ns)/len(ns))-1
    print(f'{l:10} start {min(WT[l,"start"])*1000:.1f}ms ',' '.join(f'{k} {g(T,min,ns):+.1%}' for k,ns in G.items()),f' all-median {g(T,st.median,G["all"]):+.1%}')
