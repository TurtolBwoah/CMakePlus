#!/usr/bin/env python3
"""Builds a project for another system with `cmakeplus --platform`, checks what
kind of files come out, and runs its test there where something can run it.

Usage: platform_test.py --cmakeplus <exe> --work <dir> [--require-run] [platform...]
Without platforms: every one whose compiler is installed. Exit code 77: none is.
"native" is this machine."""
import argparse
import os
import pathlib
import shutil
import subprocess
import sys

MANIFEST = """format = 1

[project]
name = "platforms"
cxx_std = "c++20"

[defaults]
std_pch = true
warnings = "high"
warnings_as_errors = true

[target.gen]
type = "executable"
host_tool = true
sources = ["tools/gen.cpp"]

[target.text]
type = "static"
sources = ["text/*.cpp", "text/*.c"]
public.includes = ["text"]

[[target.text.generate]]
name = "table"
tool = "gen"
args = ["${out:table.hpp}"]
outputs = ["table.hpp"]
public_headers = true

[[target.text.configure]]
template = "text/config.h.in"
output = "config.h"
check_headers = ["stdint.h", "no_such_header.h"]
check_functions = ["memcpy", "no_such_function"]
public_headers = true

[target.shapes]
type = "shared"
sources = ["shapes/*.cpp"]
public.includes = ["shapes"]
private.defines = ["shapes_EXPORTS"]
deps = ["text"]

[target.app]
type = "executable"
sources = ["app/*.cpp"]
deps = ["shapes"]

[[target.app.when]]
cfg = "apple"
sources = ["apple/*.mm", "apple/*.m"]
defines = ["WITH_OBJC"]
link_libraries = ["Foundation.framework", "CoreFoundation.framework"]

[target.check]
type = "test"
sources = ["check/*.cpp"]
deps = ["shapes", "text"]
test.args = ["seven", "7"]

[[target.check.when]]
cfg = 'all(any(arch = "aarch64", arch = "x86_64"), any(toolchain = "gcc", toolchain = "clang"))'
sources = ["check/*.S"]
defines = ["WITH_ASM"]
"""

FILES = {
    "tools/gen.cpp": """#include <fstream>
int main(int, char** v) { std::ofstream(v[1]) << "constexpr int kTable[] = {1, 2, " << sizeof(void*) * 0 + 4 << "};\\n"; }
""",
    "text/config.h.in": "#cmakedefine HAVE_STDINT_H 1\n#cmakedefine HAVE_NO_SUCH_HEADER_H 1\n#cmakedefine HAVE_MEMCPY 1\n#cmakedefine HAVE_NO_SUCH_FUNCTION 1\n",
    "text/text.hpp": '#pragma once\n#include <string>\n#include <string_view>\nextern "C" int c_add(int a, int b);\nstd::string twice(std::string_view s);\nint tableSum();\n',
    "text/text.cpp": """#include "text.hpp"
#include "config.h"
#include "table.hpp"
#if !defined(HAVE_STDINT_H) || !defined(HAVE_MEMCPY)
#error "a check found nothing"
#endif
#if defined(HAVE_NO_SUCH_HEADER_H) || defined(HAVE_NO_SUCH_FUNCTION)
#error "a check found what does not exist"
#endif
std::string twice(std::string_view s) { return std::string(s) + std::string(s); }
int tableSum() { return kTable[0] + kTable[1] + kTable[2]; }
""",
    "text/add.c": "int c_add(int a, int b);\nint c_add(int a, int b) { return a + b; }\n",
    "shapes/shapes.hpp": """#pragma once
#include <memory>
#include <string>
#if defined(_WIN32) && defined(shapes_EXPORTS)
#define SHAPES __declspec(dllexport)
#else
#define SHAPES
#endif
struct SHAPES Shape {
    virtual ~Shape();
    virtual double area() const = 0;
};
SHAPES std::unique_ptr<Shape> makeSquare(double side);
SHAPES std::string describe(const Shape& s);
""",
    "shapes/shapes.cpp": """#include "shapes.hpp"
#include "text.hpp"
#include <cmath>
#include <sstream>
#include <stdexcept>
Shape::~Shape() = default;
namespace {
struct Square : Shape {
    explicit Square(double s) : side(s) {}
    double area() const override { return side * side; }
    double side;
};
}
std::unique_ptr<Shape> makeSquare(double side) {
#ifndef __wasi__
    if (side < 0) throw std::invalid_argument("negative side");
#endif
    return std::make_unique<Square>(side);
}
std::string describe(const Shape& s) {
    std::ostringstream out;
    out << twice("<>") << std::lround(s.area());
    return out.str();
}
""",
    "app/main.cpp": """#include "shapes.hpp"
#include <cstdio>
#ifdef WITH_OBJC
int objcLength(const char* s);
extern "C" int plainObjc(void);
#endif
int main() {
    std::puts(describe(*makeSquare(3)).c_str());
#ifdef WITH_OBJC
    if (objcLength("four") != 4 || plainObjc() != 5) return 1;
#endif
}
""",
    "apple/length.mm": """#import <Foundation/Foundation.h>
#include <string>
int objcLength(const char* s) {
    @autoreleasepool { return static_cast<int>([[NSString stringWithUTF8String:std::string(s).c_str()] length]); }
}
""",
    "apple/plain.m": "#import <Foundation/Foundation.h>\nint plainObjc(void);\nint plainObjc(void) { return (int)[@\"abcde\" length]; }\n",
    "check/check.cpp": """#include "shapes.hpp"
#include "text.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>
#ifdef WITH_ASM
extern "C" int asm_seven();
#else
static int asm_seven() { return 7; }
#endif
static int check(bool ok, const char* what) {
    if (!ok) std::printf("failed: %s\\n", what);
    return ok ? 0 : 1;
}
int main(int argc, char** argv) {
    int bad = 0;
    bad += check(argc == 3 && !std::strcmp(argv[1], "seven") && std::atoi(argv[2]) == 7, "arguments");
    bad += check(describe(*makeSquare(3)) == "<><>9", "shared library");
    bad += check(c_add(2, 3) == 5 && tableSum() == 7, "static library and generated header");
    bad += check(asm_seven() == 7, "assembly");
#ifndef __wasi__
    bool caught = false;
    try { makeSquare(-1); } catch (const std::invalid_argument&) { caught = true; }
    bad += check(caught, "exception out of the shared library");
#endif
    std::printf("checked\\n");
    return bad;
}
""",
    "check/seven.S": """#ifdef __APPLE__
#define NAME _asm_seven
#else
#define NAME asm_seven
#endif
    .text
    .globl NAME
    .p2align 2
NAME:
#if defined(__aarch64__)
    mov w0, #7
    ret
#else
    movl $7, %eax
    ret
#endif
#if defined(__ELF__)
    .section .note.GNU-stack,"",%progbits
#endif
""",
}

# A script sees the system built for, but the generator is built from what it says for this machine.
SCRIPT = {
    "cmakeplus.build": """project("script", cxx_std = "c++20")
let system = "${os}-${arch}"
executable("gen", host_tool = true, sources = ["gen.cpp"]) { defines = ["SYSTEM=\\"${system}\\""] }
executable("app") {
    sources = ["app.cpp"]
    defines = ["SYSTEM=\\"${system}\\""]
    generate { name = "made"; tool = "gen"; args = ['${out:made.hpp}']; outputs = ["made.hpp"] }
}
""",
    "gen.cpp": '#include <fstream>\nint main(int, char** v) { std::ofstream(v[1]) << "#define TOOL \\"" SYSTEM "\\"\\n"; }\n',
    "app.cpp": '#include <string_view>\n#include "made.hpp"\nstatic_assert(std::string_view(TOOL) != SYSTEM);\nint main() {}\n',
}

ELF = {"arm64": 183, "x86_64": 62, "arm": 40, "x86": 3, "riscv64": 243, "ppc64le": 21, "s390x": 22}
# Simulators only when named: one of each kind must be booted.
ALL = ["android-arm64", "android-arm", "android-x86_64", "android-x86", "linux-arm64", "linux-arm", "linux-riscv64", "windows-x86_64",
       "emscripten", "wasi", "ios-arm64", "tvos-arm64", "watchos-arm64", "visionos-arm64", "macos-x86_64", "macos-arm64"]


def kind(path):
    """What a program or library is, from its first bytes: "elf-183", "macho", "pe", "wasm" or "js"."""
    d = path.read_bytes()[:0x400]
    if d[:4] == b"\x7fELF":
        return f"elf-{int.from_bytes(d[18:20], 'big' if d[5] == 2 else 'little')}"
    if d[:4] in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe"):
        return "macho"
    if d[:2] == b"MZ":
        return "pe"
    return "wasm" if d[:4] == b"\0asm" else "js"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmakeplus", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--require-run", action="store_true", help="fail when nothing can run the test")
    ap.add_argument("platforms", nargs="*")
    a = ap.parse_args()
    exe = os.path.abspath(a.cmakeplus)
    work = pathlib.Path(a.work).resolve()
    failures, built, ran = [], [], []

    def run(cwd, *args):
        r = subprocess.run([exe, "-C", str(cwd), *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")
        return r.returncode, r.stdout

    for platform in a.platforms or ALL:
        root = work / platform
        shutil.rmtree(root, ignore_errors=True)
        for name, text in {"cmakeplus.toml": MANIFEST, **FILES}.items():
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text(text, encoding="utf-8", newline="\n")
        def check(ok, what, out=""):
            if not ok:
                failures.append(f"{platform}: {what}\n{out}")
            return ok
        for config in ("debug", "release"):
            code, out = run(root, "--platform", platform, "build", "-c", config)
            if code == 2 and "E3011" in out and not a.platforms:
                print(f"{platform}: skipped (no compiler)")
                break
            if not check(code == 0, f"{config} build failed", out):
                break
            here = [d for d in (root / "out").glob(f"*/{config}") if d.parent.name != "logs"]
            if not here:  # the platform is this machine
                here = [root / "out" / config]
            check(len(here) == 1, f"expected one build folder, found {here}")
            files = {p.name: p for p in (here[0] / "bin").iterdir()}
            app = next((files[n] for n in ("app", "app.exe", "app.js", "app.wasm") if n in files), None)
            if check(app is not None, f"no program in {sorted(files)}"):
                arch = here[0].parent.name.split("-")[-1]
                system = platform.split("-")[0]
                want = {"emscripten": "js", "wasi": "wasm" , "windows": "pe"}.get(system) or (
                    f"elf-{ELF[arch]}" if system in ("linux", "android") and arch in ELF else "macho" if system not in ("linux", "android") else None)
                check(want is None or platform == "native" or kind(app) == want, f"{app.name} is {kind(app)}, not {want}")
            code, out = run(root, "--platform", platform, "build", "-c", config)
            check(code == 0 and "no work to do" in out, f"{config}: the second build was not a no-op", out)
            if config == "debug":
                built.append(platform)
            code, out = run(root, "--platform", platform, "test", "-c", config)
            if "E3012" in out:
                check(not a.require_run, "nothing here can run the test", out)
                continue
            if check(code == 0 and "1 passed" in out, f"{config} test failed", out) and config == "debug":
                ran.append(platform)
        else:
            # An edit reaches the program, and only what depends on it is made again.
            f = root / "check" / "check.cpp"
            f.write_text(f.read_text(encoding="utf-8").replace("return bad;", "return bad + 3;"), encoding="utf-8", newline="\n")
            code, out = run(root, "--platform", platform, "test")
            check(code == (4 if platform in ran else 0) or "E3012" in out, "an edit did not reach the test", out)
            code, out = run(root, "--platform", platform, "clean")
            check(code == 0 and "removed" in out, "clean failed", out)
            if here[0].parent.name != "out":
                for name, text in SCRIPT.items():
                    (root / "script").mkdir(exist_ok=True)
                    (root / "script" / name).write_text(text, encoding="utf-8", newline="\n")
                for want in ("", "no work to do"):
                    code, out = run(root / "script", "--platform", platform, "build")
                    check(code == 0 and want in out, "a script's build failed or was no no-op", out)
            print(f"{platform}: ok ({'built and run' if platform in ran else 'built'})", flush=True)

    code, out = run(root, "--platform", "androd", "build")
    if code != 2 or "E3010" not in out or "did you mean 'android'" not in out:
        failures.append(f"an unknown platform is not explained:\n{out}")
    for f in failures:
        print("FAILED", f)
    if failures:
        return 1
    return 0 if built else 77


if __name__ == "__main__":
    sys.exit(main())
