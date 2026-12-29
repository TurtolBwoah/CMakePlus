#!/usr/bin/env python3
"""Generates the synthetic benchmark project (Doc 13 §13.6).

N static libraries x M translation units x K headers, plus one executable that
links them all. Every TU includes:
  - common/common.h (the "widely included" header, scenario 4a),
  - F headers of its own library (fan-out),
  - the first header of the previous library (a dependency chain).
Each library's last header is included by exactly one TU (scenario 4b).

The same project is written for Windhover (windhover.toml), CMake
(CMakeLists.txt) and Meson (meson.build) with matched flags, so the tools
build identical work. Meson has no globs, so its file lists sources by name.
`--empty` makes TUs nearly empty to isolate tool overhead from compile time.
"""
import argparse
import os


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def generate(root, libs, tus, headers, fanout, empty):
    fanout = max(1, min(fanout, headers))
    write(os.path.join(root, "common", "common.h"),
          "#pragma once\n// Included by every translation unit (scenario 4a).\n"
          "namespace common { constexpr int kScale = 3; }\n")
    toml = ['format = 1', '', '[project]', 'name = "synthetic"', 'cxx_std = "c++20"', '']
    cmake = ["cmake_minimum_required(VERSION 3.25)", "project(synthetic CXX)",
             "set(CMAKE_CXX_STANDARD 20)", "set(CMAKE_CXX_STANDARD_REQUIRED ON)",
             "set(CMAKE_CXX_EXTENSIONS OFF)", ""]
    meson = ["project('synthetic', 'cpp', default_options: ['cpp_std=c++20', 'warning_level=0'])",
             "common_inc = include_directories('common')", ""]
    for li in range(libs):
        lib = f"lib{li:03d}"
        for h in range(headers):
            body = "" if empty else (
                f"template <class T> T {lib}_h{h}(T v) {{ return v * common::kScale + {h}; }}\n")
            write(os.path.join(root, lib, "include", lib, f"h{h}.h"),
                  f"#pragma once\n#include <common.h>\nnamespace {lib} {{\n{body}}}\n")
        for t in range(tus):
            incs = ["#include <common.h>"]
            for k in range(fanout):
                h = (t + k) % max(1, headers - 1) if headers > 1 else 0
                incs.append(f"#include <{lib}/h{h}.h>")
            if t == 0 and headers > 1:
                incs.append(f"#include <{lib}/h{headers - 1}.h>")  # the narrow header (4b)
            if li > 0:
                incs.append(f"#include <lib{li - 1:03d}/h0.h>")
            if empty:
                body = f"int {lib}_f{t}() {{ return {t}; }}\n"
            else:
                body = (f"#include <vector>\n#include <string>\n"
                        f"int {lib}_f{t}() {{\n"
                        f"    std::vector<std::string> v;\n"
                        f"    for (int i = 0; i < {t % 7 + 3}; ++i) v.push_back(std::to_string(i));\n"
                        f"    return static_cast<int>(v.size()) * common::kScale;\n}}\n")
            write(os.path.join(root, lib, "src", f"s{t}.cpp"), "\n".join(incs) + "\n" + body)
        deps = f'deps = ["lib{li - 1:03d}"]' if li > 0 else ""
        toml += [f"[target.{lib}]", 'type = "static"', 'sources = ["' + lib + '/src/*.cpp"]',
                 'public.includes = ["common", "' + lib + '/include"]']
        if deps:
            toml.append(deps)
        toml.append("")
        cmake += [f"file(GLOB {lib}_SRC CONFIGURE_DEPENDS ${{CMAKE_CURRENT_SOURCE_DIR}}/{lib}/src/*.cpp)",
                  f"add_library({lib} STATIC ${{{lib}_SRC}})",
                  f"target_include_directories({lib} PUBLIC common {lib}/include)"]
        if li > 0:
            cmake.append(f"target_link_libraries({lib} PUBLIC lib{li - 1:03d})")
        cmake.append("")
        srcs = ", ".join(f"'{lib}/src/s{t}.cpp'" for t in range(tus))
        dep = f", dependencies: {f'lib{li - 1:03d}_dep'}" if li > 0 else ""
        meson += [f"{lib} = static_library('{lib}', [{srcs}],",
                  f"    include_directories: [common_inc, include_directories('{lib}/include')]{dep})",
                  f"{lib}_dep = declare_dependency(link_with: {lib},",
                  f"    include_directories: [common_inc, include_directories('{lib}/include')]{dep})", ""]
    decls = "".join(f"int lib{li:03d}_f0();\n" for li in range(libs))
    calls = " + ".join(f"lib{li:03d}_f0()" for li in range(libs)) or "0"
    write(os.path.join(root, "app", "main.cpp"), f"{decls}int main() {{ return ({calls}) == -1; }}\n")
    toml += ["[target.app]", 'type = "executable"', 'sources = ["app/*.cpp"]',
             "deps = [" + ", ".join(f'"lib{li:03d}"' for li in range(libs)) + "]", ""]
    cmake += ["add_executable(app app/main.cpp)",
              "target_link_libraries(app PRIVATE " + " ".join(f"lib{li:03d}" for li in range(libs)) + ")", ""]
    meson += ["executable('app', 'app/main.cpp', dependencies: ["
              + ", ".join(f"lib{li:03d}_dep" for li in range(libs)) + "])", ""]
    write(os.path.join(root, "meson.build"), "\n".join(meson))
    write(os.path.join(root, "windhover.toml"), "\n".join(toml))
    write(os.path.join(root, "CMakeLists.txt"), "\n".join(cmake))
    return {
        "wide_header": "common/common.h",
        "narrow_header": f"lib{libs - 1:03d}/include/lib{libs - 1:03d}/h{max(0, headers - 1)}.h",
        "leaf_source": f"lib{libs - 1:03d}/src/s{tus - 1}.cpp",
        "core_source": "lib000/src/s0.cpp",
        "tus": libs * tus + 1,
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out")
    ap.add_argument("--libs", type=int, default=10)
    ap.add_argument("--tus", type=int, default=20)
    ap.add_argument("--headers", type=int, default=10)
    ap.add_argument("--fanout", type=int, default=3)
    ap.add_argument("--empty", action="store_true")
    a = ap.parse_args()
    info = generate(a.out, a.libs, a.tus, a.headers, a.fanout, a.empty)
    print(f"generated {info['tus']} translation units in {a.out}")


if __name__ == "__main__":
    main()
