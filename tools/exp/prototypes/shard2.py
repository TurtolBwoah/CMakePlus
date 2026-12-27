import json,os,shlex,subprocess,re,time
H='/home/user/'; CC=H+'w/s1/bin/clang++'
P=['-Xclang','-load','-Xclang',H+'x/shard.so','-Xclang','-skip-function-bodies']
def run(as_,d,envs):
    t=time.time(); ps=[subprocess.Popen(a,cwd=d,stderr=open(f'/tmp/sh{i}.err','w'),env={**os.environ,**e}) for i,(a,e) in enumerate(zip(as_,envs))]
    r=[p.wait() for p in ps]; return time.time()-t if not any(r) else float('nan')
tot={}
for p,f in [('cmp','/manifest.cpp'),('cmp','/builder.cpp'),('cmp','/cmake_import.cpp'),('cmp','/discover.cpp'),('pb','cpp/message.cc'),('pb','protobuf/descriptor.cc'),('pb','parser.cc')]:
    c=[c for c in json.load(open(f'{H}b/{p}/compile_commands.json')) if c['file'].endswith(f)][0]
    a=shlex.split(c['command']); i=a.index('-o'); a=[CC]+a[1:i]+a[i+2:]; d=c['directory']; src=c['file']
    b=[x for x in a if x not in('-g','-O0','-O2','-c',src)]+['-O0','-g','-I'+os.path.dirname(src)]
    inc=[l for l in open(src) if re.match(r'\s*#\s*include',l) and 'port_def' not in l and 'port_undef' not in l]
    open('/tmp/pch.h','w').write('#pragma once\n'+''.join(inc))
    x=run([b+['-x','c++-header','/tmp/pch.h','-fpch-instantiate-templates','-o','/tmp/pch.pch']],d,[{}])
    if x!=x: print(f,'pch fails',open('/tmp/sh0.err').read()[:300]); continue
    q=b+['-include-pch','/tmp/pch.pch','-c',src]
    r={}
    r['full']=min(run([q+['-o','/tmp/s0.o']],d,[{}]) for _ in range(4))
    r['nobody']=min(run([q+P+['-o','/tmp/s0.o']],d,[{'SHARD':'0/0'}]) for _ in range(4))
    ones=[min(run([q+P+['-o','/tmp/s0.o']],d,[{'SHARD':f'{k}/40'}]) for _ in range(2)) for k in range(6)]
    r['one40th']=sum(ones)/6
    for n in (2,4): r[f'par{n}']=min(run([q+P+['-o',f'/tmp/s{k}.o'] for k in range(n)],d,[{'SHARD':f'{k}/{n}'} for k in range(n)]) for _ in range(3))
    print(f'{f:24}',{k:round(v,2) for k,v in r.items()},flush=True)
    for k,v in r.items(): tot[k]=tot.get(k,0)+v
print('sum',{k:round(v,2) for k,v in tot.items()})
