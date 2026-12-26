"""gen.py <dir> <kind: textual|importstd|named> <n>: one lib of n units + app, for CMake and CMake+."""
import os,sys
d,kind,n=sys.argv[1],sys.argv[2],int(sys.argv[3])
H=["vector","string","map","format","algorithm","ranges","iostream","functional","memory","optional"]
def w(p,s):
    p=os.path.join(d,p); os.makedirs(os.path.dirname(p),exist_ok=True); open(p,"w").write(s)
inc="".join(f"#include <{h}>\n" for h in H) if kind=="textual" else ("import std;\n" if kind=="importstd" else "")
gi="module;\n"+"".join(f"#include <{h}>\n" for h in H)
for i in range(n):
    body=f"""std::string unit{i}(int n) {{
    std::vector<int> v; for (int k = 0; k < n; ++k) v.push_back(k * {i+1} % 17);
    std::map<int, std::string> m; for (int x : v | std::views::filter([](int x) {{ return x % 2; }})) m[x] = std::format("{{}}-{{}}", x, {i});
    std::string out; for (auto& [k, s] : m) out += s; std::ranges::sort(out); return out;
}}
"""
    deps=[j for j in ((i-1)//2,) if i>0]
    if kind=="named":
        w(f"lib/m{i}.cppm", gi+f"export module m{i};\n"+"".join(f"import m{j};\n" for j in deps)+f"export std::string unit{i}(int n);\n"+f"export struct S{i} {{ int a = {i}; int get() const {{ return a{''.join(f' + S{j}().get()' for j in deps)}; }} }};\n")
        w(f"lib/m{i}.cpp", gi+f"module m{i};\n"+body)
    else: w(f"lib/u{i}.cpp", inc+body)
if kind=="named": w("src/main.cpp","#include <iostream>\n"+"".join(f"import m{i};\n" for i in range(n))+"int main() { unsigned t = 0;\n"+"".join(f"t += unit{i}(20).size() + S{i}().get();\n" for i in range(n))+"std::cout << t << '\\n'; }\n")
else: w("src/main.cpp",inc+"".join(f"std::string unit{i}(int);\n" for i in range(n))+"int main() { unsigned t = 0;\n"+"".join(f"t += unit{i}(20).size();\n" for i in range(n))+"std::cout << t << '\\n'; }\n")
std=20 if kind=="named" else 23
o='["-stdlib=libc++"]' if os.name!="nt" and not os.environ.get("GCC") else "[]"
w("cmakeplus.toml",f"""format = 1
[project]
name = "bench"
cxx_std = "c++{std}"
[target.lib]
type = "static"
sources = ["lib/*.cpp"{', "lib/*.cppm"' if kind=="named" else ''}]
compile_options = {o}
{'import_std = true' if kind=='importstd' else ''}
[target.app]
type = "executable"
sources = ["src/*.cpp"]
deps = ["lib"]
compile_options = {o}
link_options = {o}
{'import_std = true' if kind=='importstd' else ''}
""")
w("CMakeLists.txt",f"""cmake_minimum_required(VERSION 3.30)

project(bench CXX)
set(CMAKE_CXX_STANDARD {std})
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
{'set(CMAKE_CXX_MODULE_STD ON)' if kind=='importstd' else ''}
add_library(lib STATIC {' '.join((f'lib/m{i}.cpp' if kind=='named' else f'lib/u{i}.cpp') for i in range(n))})
{'target_sources(lib PUBLIC FILE_SET CXX_MODULES FILES '+' '.join(f'lib/m{i}.cppm' for i in range(n))+')' if kind=='named' else ''}
add_executable(app src/main.cpp)
target_link_libraries(app lib)
""")
