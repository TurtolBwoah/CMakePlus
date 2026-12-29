#!/usr/bin/env python3
"""End-to-end test of `kestrel import` (Doc 10 §10.12).

Configures a small CMake project (multi-config), imports it, checks the draft
manifest, then builds and tests the result with kestrel. With VCPKG_ROOT
set, also imports a project that uses a vcpkg overlay port through the vcpkg
toolchain file. Exits with 77 (skipped) when cmake is not installed.
"""
import argparse
import os
import shutil
import subprocess
import sys

WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
HERE = os.path.dirname(os.path.abspath(__file__))


class Failure(Exception):
    pass


def check(cond, msg):
    if not cond:
        raise Failure(msg)


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def run(cmd, cwd, expect=0, env=None):
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace", env=env)
    out = p.stdout + p.stderr
    if p.returncode != expect:
        raise Failure(f"{' '.join(cmd)} exited {p.returncode}, expected {expect}:\n{out}")
    return out


CMAKELISTS = """cmake_minimum_required(VERSION 3.21)
project(Demo CXX)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DFROM_FLAGS=1")
set(CMAKE_CXX_STANDARD 20)
enable_testing()
configure_file(version.h.in ${CMAKE_BINARY_DIR}/gen/version.h)
add_library(iface INTERFACE)
target_compile_definitions(iface INTERFACE USE_IFACE=1)
add_library(core STATIC src/core/a.cpp src/core/b.cpp src/core/include/core/core.h)
target_include_directories(core PUBLIC src/core/include)
target_compile_definitions(core PRIVATE CORE_BUILDING $<$<CONFIG:Debug>:CORE_DEBUG>)
add_library(ver SHARED src/ver/ver.cpp)
target_include_directories(ver PRIVATE ${CMAKE_BINARY_DIR}/gen)
set_target_properties(ver PROPERTIES VERSION 1.2.3 SOVERSION 1 DEFINE_SYMBOL VER_BUILDING)
add_library(mid STATIC src/mid/mid.cpp)
target_link_libraries(mid PUBLIC core)
add_library(parts OBJECT src/parts/parts.cpp)
add_library(whole SHARED $<TARGET_OBJECTS:parts>)
add_executable(app app/main.cpp)
target_link_libraries(app PRIVATE mid ver whole iface)
add_executable(unit tests/unit.cpp)
target_link_libraries(unit PRIVATE core)
add_test(NAME unit COMMAND unit data)
set_tests_properties(unit PROPERTIES LABELS "fast" TIMEOUT 30)
include(GoogleTest)
add_executable(cases tests/cases.cpp)
gtest_discover_tests(cases DISCOVERY_MODE PRE_TEST)
add_custom_target(docs COMMAND ${CMAKE_COMMAND} -E echo docs)
"""

SOURCES = {
    "version.h.in": "#define DEMO_VERSION 1\n",
    "src/core/include/core/core.h": "int core_value();\nint core_debug();\n",
    "src/core/a.cpp": "#include <core/core.h>\n#ifndef CORE_BUILDING\n#error CORE_BUILDING\n#endif\n"
                      "int core_value() { return 40; }\n",
    "src/core/b.cpp": "#include <core/core.h>\n#ifdef CORE_DEBUG\nint core_debug() { return 1; }\n"
                      "#else\nint core_debug() { return 0; }\n#endif\n",
    # Uses a generated header, DEFINE_SYMBOL and a define from CMAKE_CXX_FLAGS; built with a VERSION.
    "src/ver/ver.cpp": "#include <version.h>\n#if !defined(VER_BUILDING) || !FROM_FLAGS\n#error flags\n#endif\n"
                       "#ifdef _WIN32\n__declspec(dllexport)\n#endif\nint ver_value() { return DEMO_VERSION; }\n",
    "src/mid/mid.cpp": "#include <core/core.h>\nint mid_value() { return core_value() + 2; }\n",
    # The only code of a shared library, which nothing in it calls.
    "src/parts/parts.cpp": "#ifdef _WIN32\n__declspec(dllexport)\n#endif\nint parts_value() { return 1; }\n",
    "app/main.cpp": "#include <cstdio>\n#include <core/core.h>\n#ifndef USE_IFACE\n#error USE_IFACE\n#endif\n"
                    "int mid_value();\nint ver_value();\nint parts_value();\n"
                    "int main() { std::printf(\"answer %d debug %d\\n\", mid_value() + ver_value() - parts_value(), core_debug()); "
                    "return 0; }\n",
    "tests/cases.cpp": "int main() { return 0; }\n",
    "tests/unit.cpp": "#include <core/core.h>\n#include <cstring>\n"
                      "int main(int argc, char** argv) { return argc == 2 && std::strcmp(argv[1], \"data\") == 0 "
                      "&& core_value() == 40 ? 0 : 1; }\n",
}


def configure(cmake, src, build, generator_args, extra=(), env=None):
    shutil.rmtree(build, ignore_errors=True)
    run([cmake, "-S", src, "-B", build, *generator_args, *extra], cwd=src, env=env)


def generator(ninja):
    # Visual Studio on Windows (multi-config, finds MSVC itself); Ninja Multi-Config elsewhere.
    if WINDOWS:
        return []
    return ["-G", "Ninja Multi-Config", "-DCMAKE_MAKE_PROGRAM=" + ninja, "-DCMAKE_CONFIGURATION_TYPES=Debug;Release"]


def test_project(kestrel, cmake, ninja, work):
    root = os.path.join(work, "demo")
    shutil.rmtree(root, ignore_errors=True)
    write(os.path.join(root, "CMakeLists.txt"), CMAKELISTS)
    for rel, text in SOURCES.items():
        write(os.path.join(root, rel), text)
    build = os.path.join(root, "build")
    configure(cmake, root, build, generator(ninja))

    # Neither a project nor a build folder.
    out = run([kestrel, "import", os.path.join(root, "app")], cwd=root, expect=2)
    check("E3130" in out, f"expected E3130:\n{out}")

    out = run([kestrel, "import", "cmake", "build"], cwd=root)
    check("wrote" in out and "8 targets" in out, out)
    toml = read(os.path.join(root, "kestrel.toml"))
    print(toml)
    expect = [
        'name = "demo"',
        'cxx_std = "c++20"',
        '[target.core]\ntype = "static"\nsources = ["src/core/*.cpp"]\ndefines = ["FROM_FLAGS=1", "CORE_BUILDING"]\n'
        'public.includes = ["src/core/include"]',
        "[[target.core.when]]\ncfg = 'config = \"debug\"'\ndefines = [\"CORE_DEBUG\"]",
        '[target.mid]\ntype = "static"\nsources = ["src/mid/mid.cpp"]\npublic_deps = ["core"]',
        'defines = ["FROM_FLAGS=1", "USE_IFACE=1"]',
        'defines = ["FROM_FLAGS=1", "VER_BUILDING"]',
        '[target.parts]\ntype = "object"\nsources = ["src/parts/parts.cpp"]',
        '[target.whole]\ntype = "shared"\ndeps = ["parts"]',
        'type = "test"',
        'test.args = ["data"]\ntest.labels = ["fast"]\ntest.timeout = 30',
        'sources = ["tests/cases.cpp"]\ndefines = ["FROM_FLAGS=1"]\ntest.parallel_cases = true',
        "a script can replace the ones you need: docs",
        "most likely for configure_file(); a [[target.<name>.configure]] step can write their output instead: version.h.in",
    ]
    for e in expect:
        check(e in toml, f"expected in the imported manifest:\n{e}")
    check("[target.docs]" not in toml and "[target.iface]" not in toml, "utility/interface targets leaked")

    # It exists now: refuse without --force, then accept with it.
    out = run([kestrel, "import", "cmake", "build"], cwd=root, expect=2)
    check("E3131" in out, out)
    run([kestrel, "import", "cmake", "build", "--force"], cwd=root)
    check(read(os.path.join(root, "kestrel.toml")) == toml, "re-import must be deterministic")

    # From a folder above the project: paths start there.
    run([kestrel, "import", "cmake", "build", "-o", os.path.join(work, "above.toml"), "--force"], cwd=root)
    check('sources = ["demo/src/core/*.cpp"]' in read(os.path.join(work, "above.toml")), read(os.path.join(work, "above.toml")))

    # The draft builds and its test passes, in both configurations.
    run([kestrel, "build"], cwd=root)
    p = subprocess.run([os.path.join(root, "out", "debug", "bin", "app" + EXE)], capture_output=True, text=True)
    check(p.returncode == 0 and p.stdout.strip() == "answer 42 debug 1", f"debug app: {p.stdout!r}")
    run([kestrel, "build", "-c", "release"], cwd=root)
    p = subprocess.run([os.path.join(root, "out", "release", "bin", "app" + EXE)], capture_output=True, text=True)
    check(p.returncode == 0 and p.stdout.strip() == "answer 42 debug 0", f"release app: {p.stdout!r}")
    out = run([kestrel, "test"], cwd=root)
    check("2 passed" in out, out)
    print("ok: import cmake (multi-config project)")


# Needs an option, generates a source and a header with a program of its own, and has a precompiled header.
EXPRESS_CMAKELISTS = """cmake_minimum_required(VERSION 3.21)
project(Express CXX)
option(FANCY "has to be on" OFF)
option(BUILD_DEMOS "demos" ON)
if(NOT FANCY)
  message(FATAL_ERROR "FANCY is off")
endif()
set(CMAKE_CXX_STANDARD 20)
add_executable(gen src/gen.cpp)
set(made ${CMAKE_BINARY_DIR}/made)
file(MAKE_DIRECTORY ${made})
add_custom_command(OUTPUT ${made}/made.h ${made}/made.cpp COMMAND gen ${made} DEPENDS gen)
add_executable(app src/main.cpp ${made}/made.cpp ${made}/made.h)
target_include_directories(app PRIVATE ${made})
target_compile_definitions(app PRIVATE $<$<CONFIG:Debug>:IS_DEBUG>)
target_precompile_headers(app PRIVATE src/pch.h)
"""

EXPRESS_SOURCES = {
    "src/pch.h": "#include <cstdio>\n",
    "src/gen.cpp": "#include <fstream>\n#include <string>\nint main(int, char** argv) {\n  const std::string dir = argv[1];\n"
                   "  std::ofstream(dir + \"/made.h\") << \"int made();\\n\";\n"
                   "  std::ofstream(dir + \"/made.cpp\") << \"#include <made.h>\\nint made() { return 42; }\\n\";\n}\n",
    # <cstdio> comes from the precompiled header.
    "src/main.cpp": "#include <made.h>\nint main() {\n#ifdef IS_DEBUG\n  std::printf(\"debug %d\\n\", made());\n#else\n"
                    "  std::printf(\"release %d\\n\", made());\n#endif\n}\n",
}


def test_express(kestrel, cmake, ninja, work):
    """`kestrel import` in a project that CMake never configured."""
    root = os.path.join(work, "express")
    shutil.rmtree(root, ignore_errors=True)
    write(os.path.join(root, "CMakeLists.txt"), EXPRESS_CMAKELISTS)
    for rel, text in EXPRESS_SOURCES.items():
        write(os.path.join(root, rel), text)
    manifest = os.path.join(root, "kestrel.toml")

    # CMake fails: its message, and what to do.
    write(os.path.join(root, ".gitmodules"), '[submodule "lib"]\n\tpath = third_party/lib\n\turl = https://example.com/lib\n')
    out = run([kestrel, "import"], cwd=root, expect=1)
    for e in ("E3132", "FANCY is off", "--custom -DBUILD_DEMOS=OFF", "git submodule update --init"):
        check(e in out, f"expected {e}:\n{out}")
    check(not os.path.exists(manifest), "wrote a manifest after CMake failed")
    out = run([kestrel, "-C", root, "build"], cwd=root, expect=2)  # -C: not the manifest of a folder above
    check("`kestrel import` writes" in out, out)
    out = run([kestrel, "import", "-DFANCY=ON"], cwd=root, expect=2)
    check("--custom -DFANCY=ON" in out, out)

    def build_and_run(how):
        toml = read(manifest)
        check("TODO:" not in toml and 'pch = "src/pch.h"' in toml, f"{how}:\n{toml}")
        for config in ("debug", "release"):
            shutil.rmtree(os.path.join(root, "out"), ignore_errors=True)
            run([kestrel, "build", "-c", config], cwd=root)
            p = subprocess.run([os.path.join(root, "out", config, "bin", "app" + EXE)], capture_output=True, text=True)
            check(p.stdout.strip() == config + " 42", f"{how}, {config}: {p.stdout!r}")
        return toml

    run([kestrel, "import", "--custom", "-DFANCY=ON"], cwd=root)
    toml = build_and_run("--custom")
    check("`kestrel import -o - --custom -DFANCY=ON` makes it again" in toml, toml)
    # The manifest is kept, before CMake runs.
    out = run([kestrel, "import", "--custom", "-DFANCY=ON"], cwd=root, expect=2)
    check("E3131" in out and "running CMake" not in out, out)

    # The options of a build folder that the project already has, here one with a single configuration.
    os.remove(manifest)
    if not WINDOWS:  # this Ninja would find cl only in a developer prompt
        configure(cmake, root, os.path.join(root, "build"), ["-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=" + ninja, "-DFANCY=ON", "-DCMAKE_BUILD_TYPE=Debug"])
        out = run([kestrel, "import"], cwd=root)
        check("with the settings of build" in out, out)
        build_and_run("existing build folder")
        shutil.rmtree(os.path.join(root, "build"))
        os.remove(manifest)

    # The project's preset, from another folder.
    write(os.path.join(root, "CMakePresets.json"), '{"version": 3, "configurePresets": [{"name": "dev", '
          '"binaryDir": "${sourceDir}/build", "cacheVariables": {"FANCY": "ON"}}]}')
    out = run([kestrel, "import", "express"], cwd=work)
    check("with the preset 'dev'" in out, out)
    build_and_run("preset")
    check(not os.path.exists(os.path.join(root, "build")), "configured in the preset's folder")
    print("ok: import (express and --custom)")


VCPKG_CMAKELISTS = """cmake_minimum_required(VERSION 3.21)
project(usevcpkg CXX)
find_package(hello CONFIG REQUIRED)
add_executable(app src/main.cpp)
target_link_libraries(app PRIVATE hello::hello)
"""


def test_vcpkg(kestrel, cmake, ninja, work, vcpkg_root):
    root = os.path.join(work, "usevcpkg")
    shutil.rmtree(root, ignore_errors=True)
    shutil.copytree(os.path.join(HERE, "vcpkg", "ports"), os.path.join(root, "ports"))
    write(os.path.join(root, "vcpkg-configuration.json"), '{ "overlay-ports": ["ports"] }\n')
    write(os.path.join(root, "vcpkg.json"), '{ "dependencies": ["hello"] }\n')
    write(os.path.join(root, "CMakeLists.txt"), VCPKG_CMAKELISTS)
    write(os.path.join(root, "src", "main.cpp"),
          "#include <hello.h>\n#include <cstdio>\nint main() { std::printf(\"answer %d\\n\", hello_answer()); }\n")
    env = dict(os.environ, VCPKG_ROOT=vcpkg_root)
    toolchain = os.path.join(vcpkg_root, "scripts", "buildsystems", "vcpkg.cmake")
    configure(cmake, root, os.path.join(root, "build"),
              ([] if WINDOWS else ["-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=" + ninja, "-DCMAKE_BUILD_TYPE=Debug"]),
              ["-DCMAKE_TOOLCHAIN_FILE=" + toolchain], env=env)
    run([kestrel, "import", "cmake", "build"], cwd=root)
    toml = read(os.path.join(root, "kestrel.toml"))
    print(toml)
    for e in ['[dependencies]\nhello = "*"', '[vcpkg]\nmanifest = "user"', 'packages = ["hello"]']:
        check(e in toml, f"expected in the imported manifest:\n{e}")
    check("HELLO_LIB" not in toml.split("[target.app]")[1].split("type =")[1],
          "the package's define must come from the package, not the target")
    run([kestrel, "build"], cwd=root, env=env)
    p = subprocess.run([os.path.join(root, "out", "debug", "bin", "app" + EXE)], capture_output=True, text=True)
    check(p.returncode == 0 and p.stdout.strip() == "answer 42", f"app: {p.stdout!r}")
    print("ok: import cmake (vcpkg toolchain project)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kestrel", required=True)
    ap.add_argument("--work", required=True)
    args = ap.parse_args()
    cmake = shutil.which("cmake")
    if not cmake:
        print("SKIP: cmake not found")
        return 77
    kestrel = os.path.abspath(args.kestrel)
    ninja = os.path.join(os.path.dirname(kestrel), "ninja" + EXE)
    if not os.path.exists(ninja):
        ninja = shutil.which("ninja") or "ninja"
    work = os.path.abspath(args.work)
    os.makedirs(work, exist_ok=True)
    try:
        test_project(kestrel, cmake, ninja, work)
        test_express(kestrel, cmake, ninja, work)
        vcpkg_root = os.environ.get("VCPKG_ROOT") or os.environ.get("VCPKG_INSTALLATION_ROOT")
        if vcpkg_root and os.path.exists(os.path.join(vcpkg_root, "vcpkg" + EXE)):
            test_vcpkg(kestrel, cmake, ninja, work, vcpkg_root)
        else:
            print("skip: vcpkg part (set VCPKG_ROOT)")
    except Failure as e:
        print(f"FAIL: {e}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
