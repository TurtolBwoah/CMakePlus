"""import std with MSVC's std.ixx and different Clangs (run in a VS prompt): which of these compile?"""
import glob,os,subprocess,tempfile
os.chdir(tempfile.mkdtemp())
src=os.environ["VCToolsInstallDir"]+r"\modules\std.ixx"
cases={"braces":"import std;\nint main() { std::vector<int> v{1, 5, 3}; return (int)v.size(); }\n",
"il first":"import std;\nstd::initializer_list<int> il{1,2};\nint main() { std::vector<int> v{1, 5, 3}; return (int)v.size(); }\n",
"equals":"import std;\nint main() { std::vector<int> v = {1, 5, 3}; return (int)v.size(); }\n",
"using":"import std;\nusing ilx = std::initializer_list<int>;\nint main() { std::vector<int> v{1, 5, 3}; return (int)v.size(); }\n",
"after string":"import std;\nstd::string s(int);\nint main() { std::vector<int> v{1, 5, 3}; return (int)v.size(); }\n",
"fwd ns":"namespace std {}\nimport std;\nint main() { std::vector<int> v{1, 5, 3}; return (int)v.size(); }\n",
"println":"import std;\nint main() { std::println(\"{}\", 1); }\n"}
for i,c in enumerate(cases.values()): open(f"c{i}.cpp","w").write(c)
clangs=glob.glob(r"C:\Program Files\LLVM\bin\clang-cl.exe")+glob.glob(os.environ["VCINSTALLDIR"]+r"\Tools\Llvm\x64\bin\clang-cl.exe")+glob.glob(os.path.expandvars(r"%LOCALAPPDATA%\cmakeplus\**\clang-cl.exe"),recursive=True)
for c in clangs:
    f=[c,"/nologo","/std:c++latest","/EHsc","/permissive-","/Zc:__cplusplus","/MDd","/c","-Wno-reserved-module-identifier"]
    print(subprocess.run([c,"--version"],capture_output=True,text=True).stdout.splitlines()[0],c)
    r=subprocess.run(f+["-fmodule-output=std.pcm","-x","c++-module",src,"/Fostd.obj"],capture_output=True,text=True); print("  module",r.returncode,(r.stdout+r.stderr)[:600])
    for i,n in enumerate(cases):
        r=subprocess.run(f+["-fmodule-file=std=std.pcm","-x","c++",f"c{i}.cpp",f"/Foc{i}.obj"],capture_output=True,text=True)
        print("  ",n,"ok" if not r.returncode else "FAILED "+(r.stdout+r.stderr)[:160],flush=True)
