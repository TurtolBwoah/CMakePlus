
import subprocess
names="data name version base library stacksize heapsize sections segments exports private noname constant description stub DATA NAME VERSION BASE LIBRARY STACKSIZE HEAPSIZE SECTIONS SEGMENTS EXPORTS PRIVATE NONAME CONSTANT DESCRIPTION STUB IMPORTS CODE".split()
open("k.c","w").write("".join(f"int {n}(int a){{return a+1;}}\n" for n in names))
subprocess.run("cl /nologo /c k.c")
for form in ("{0}","\"{0}\"","{0}={0}"):
  for lk in ("link", r"C:\Program Files\LLVM\bin\lld-link.exe"):
    for pos in ("first","mid"):
      bad=[]
      for n in names:
        l=[form.format(n)] if pos=="first" else [names[5-len(n)%2] and "k_ok",form.format(n)]
        open("k.def","w").write("EXPORTS\n"+"".join("\t"+x+"\n" for x in l))
        open("ok.c","w").write("int k_ok(){return 1;}")
        if n==names[0]: subprocess.run("cl /nologo /c ok.c",capture_output=True)
        r=subprocess.run([lk,"/nologo","/DLL","/OUT:k.dll","/DEF:k.def","k.obj","ok.obj"],capture_output=True,text=True)
        e=subprocess.run("dumpbin /nologo /exports k.dll",capture_output=True,text=True).stdout.split()
        if r.returncode or n not in e: bad.append(n)
      print(form,lk[-12:],pos,"BAD:",bad,flush=True)
