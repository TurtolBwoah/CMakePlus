# Targets in `kestrel.toml`

Each `[target.<name>]` table describes one program, library or step. The rest of the file is on the
[`kestrel.toml`](manifest.md) page.

Target names may contain letters, digits, `_` and `-`.

## Kind and sources

| Key | Type | Meaning |
|---|---|---|
| `type` | string | `"executable"`, `"static"`, `"shared"`, `"object"` or `"test"`. Required. |
| `sources` | list | Source globs. Headers may be listed (IDEs show them); only `.c`, `.cpp`, `.cc`, `.cxx` and `.c++` files, Objective-C (`.m`, `.mm`), assembly (`.s`, and `.S` with the preprocessor; not with MSVC) and [C++20 module files](modules.md#c20-modules) such as `.cppm` and `.ixx` are compiled. |
| `exclude` | list | Globs removed from `sources` |
| `output_name` | string | File name of the output without prefix and suffix (default: the target name) |
| `subsystem` | string | Windows programs: `"console"` (default) or `"windows"` |

The objects of an `"object"` target go straight into every target that lists it in `deps` or
`public_deps`, as with an OBJECT library in CMake. From a static library, a linker takes only
the objects that something refers to, so a shared library made of static ones alone comes out empty.

A target without sources is allowed. It carries settings to its dependents, like an
interface library in CMake.

## Dependencies

| Key | Type | Meaning |
|---|---|---|
| `deps` | list | Targets (or packages) this target uses privately |
| `public_deps` | list | Like `deps`, and their public settings also reach this target's dependents |
| `packages` | list | Packages this target uses: `"fmt"`, `"fmt::fmt"` or `"pkg:fmt"` |
| `public_packages` | list | Packages whose settings also reach this target's dependents |

Executables and tests cannot be dependencies (E0203). Link order is deterministic.

## Compile and link settings

These keys can appear directly on the target, which means private, or in one of three
subtables:

| Subtable | Who gets the setting |
|---|---|
| `private` (or no subtable) | This target only |
| `public` | This target and every target that depends on it |
| `interface` | Only the targets that depend on it |

| Key | Type | Meaning |
|---|---|---|
| `includes` | list | Include folders |
| `defines` | list | `NAME` or `NAME=value` |
| `compile_options` | list | Raw compiler options, passed as written |
| `link_options` | list | Raw linker options |
| `link_libraries` | list | Raw link items, e.g. `"user32.lib"`, `"m"` or, for Apple systems, `"Foundation.framework"` |

```toml
[target.core]
type = "static"
sources = ["src/core/**/*.cpp"]
defines = ["CORE_BUILDING"]           # private
public.includes = ["include"]         # this target and its dependents
interface.defines = ["CORE_STATIC"]   # dependents only
```

## Speed settings

See [faster builds](faster-builds.md) for when to use them.

| Key | Type | Meaning |
|---|---|---|
| `pch` | string | Header to precompile and force-include into every C++ file of the target |
| `pch_reuse_from` | string | Use another target's precompiled header (the compile settings must match, E0424) |
| `std_pch` | bool | Precompile the standard library headers the sources include |
| `project_pch` | bool | Also precompile the project's own headers that many sources include (needs `std_pch`) |
| `import_std` | bool | Sources may `import std;` (needs `cxx_std = "c++23"` and a [recent compiler](modules.md#import-std)) |
| `unity_exclude` | list | Globs of sources that compile on their own in unity builds |

## Tests: `[target.<name>.test]`

For `type = "test"` targets.

| Key | Type | Default | Meaning |
|---|---|---|---|
| `args` | list | none | Arguments passed to the test program |
| `timeout` | integer | 1500 | Seconds before the test (and every process it started) is stopped |
| `working_dir` | string | the manifest folder | Folder the test runs in |
| `labels` | list | none | Labels for `kestrel test -l <label>` |
| `parallel_cases` | bool | `false` | GoogleTest or Catch2 3: the test cases may run in several processes at the same time |
| `inputs` | list | none | Every file and folder the test reads or starts. With it, a pass stands until something changes; `[]` means it needs none |

**`parallel_cases`** makes a test program that takes long use all cores: `kestrel test` starts it
several times, each time with another part of its cases. Leave it off when cases depend on each
other or share a file, a port or a database. A test shorter than 0.2 s still runs as one process,
and so does one with an argument that writes a report file.

**`inputs`** lets `kestrel test` leave out a test that would only repeat its last pass. Without the
key a test always runs. With it, the test runs again when any of these changed since it passed:
its program, the shared libraries the program loads, its arguments, working folder or
environment variables, or a listed file or folder (with everything in it). Files are compared by
content. A test that failed always runs again. Kestrel cannot see what a test does, so list
everything: data files, programs it starts, plugins it loads with `dlopen` or `LoadLibrary`. Do not
use the key for a test that depends on the clock, the network, random numbers or timing.

Two things make such tests run even less:

- **Only tests that an edit can change** (x86-64 Linux with GCC or Clang). A run notes which functions the
  test entered. When its program is linked again, the test still runs only if one of those
  functions changed, or data they can reach, or code that runs before `main`. Without LTO,
  sanitizers and shared libraries of the project; other tests run when their program changes. A
  test that reads its own program file needs `--rerun` or no `inputs` key.
- **Passes in the cache.** With [Kestrel's own cache](caching.md#kestrels-own-cache), a pass
  also counts in another folder, after a `clean`, and through a shared cache on another
  computer, if the program and everything above are the same there (not for debug builds with MSVC and clang-cl, whose incremental links
  differ each time). Environment variables count
  when the program contains their name.

`kestrel test --rerun` runs all of them anyway.

## Generated sources: `[[target.<name>.generate]]`

A step that runs a program to write sources or headers before the target compiles.

| Key | Type | Meaning |
|---|---|---|
| `name` | string | Step name |
| `tool` | string | A `[tools]` entry, or an executable target of this project with `host_tool = true` |
| `args` | list | Arguments. `${in:path}` is an input file (relative to the manifest), `${out:path}` an output, `${gen_dir}` the target's generated folder. |
| `outputs` | list | Files the step writes, relative to the generated folder |
| `public_headers` | bool | Dependents may include the outputs too |
| `restat` | bool | Default `true`: outputs whose content did not change keep their time stamp, so nothing after them rebuilds |
| `cacheable` | bool | The step is deterministic and may be stored in Kestrel's own cache |
| `for_each` | list | Globs: the step runs once per matching file. `args` can use `${item}` (the file, an input), and `args` and `outputs` can use `${name}` (its file name) and `${stem}` (the name without extension). |
| `runtime_dir` | string | For files the program reads when it runs: the outputs are also copied to this folder next to the program |

Outputs with a C or C++ source extension are compiled with the target; the rest are headers.
The generated folder `out/<config>/gen/<target>/` is an include folder of the target. Every
file a compile reads from `out/` must be declared as some step's output; otherwise the
build stops with E2101, because a clean or parallel build could read it too early.

```toml
[tools.flatc]
find = ["flatc"]

[target.proto]
type = "static"
sources = ["src/*.cpp"]

[[target.proto.generate]]
name = "schema"
tool = "flatc"
args = ["--cpp", "-o", "${gen_dir}", "${in:schema/monster.fbs}"]
outputs = ["monster_generated.h"]
public_headers = true
```

One step per file, with the results in `out/<config>/bin/shaders/`; a shader added later is picked
up by the next build:

```toml
[tools.glslc]
find = ["glslc"]

[[target.game.generate]]
name = "shaders"
for_each = ["shaders/*.vert", "shaders/*.frag"]
tool = "glslc"
args = ["${item}", "-o", "${out:${name}.spv}"]
outputs = ["${name}.spv"]
runtime_dir = "shaders"
```

A step that only some platforms need goes in a when block: `[[target.<name>.when.generate]]`
after the `[[target.<name>.when]]` it belongs to.

## Config headers: `[[target.<name>.configure]]`

Writes a header from a CMake `configure_file()` template, so a library that has a
`config.h.in` builds without its configure step.

| Key | Type | Meaning |
|---|---|---|
| `template` | string | The template, relative to the manifest. `#cmakedefine`, `#cmakedefine01`, `@NAME@` and `${NAME}` work as in CMake. |
| `output` | string | The file written, relative to the generated folder |
| `defines` | list | Values: `NAME` (the same as `NAME=1`) or `NAME=value`. `0`, `OFF`, `NO`, `FALSE` and an empty value count as false. |
| `check_headers` | list | Headers to look for. `"sys/types.h"` sets `HAVE_SYS_TYPES_H` when the compiler finds it. |
| `check_functions` | list | C functions to look for. `"setenv"` sets `HAVE_SETENV` when a program that uses it links. |
| `check_libraries` | list | Libraries `check_functions` links with, e.g. `"m"` |
| `public_headers` | bool | Dependents may include the header too |

`defines` win over checks. The checks run with the C compiler of the build, as a build step: they
run again when the step or the compiler changes, not when a system library is installed
(`kestrel clean` forces that).

```toml
[[target.zlib.configure]]
template = "zlib/config.h.in"
output = "config.h"
defines = ["ZLIB_CONST", 'PACKAGE_NAME="zlib"']
check_headers = ["unistd.h", "sys/types.h"]
check_functions = ["fseeko", "strerror"]
```

A program built by the project can be the tool:

```toml
[target.embed]
type = "executable"
sources = ["tools/embed.cpp"]
host_tool = true

[[target.game.generate]]
name = "shaders"
tool = "embed"
args = ["${in:shaders/main.hlsl}", "${out:shaders.inc}"]
outputs = ["shaders.inc"]
```

| Target key | Type | Meaning |
|---|---|---|
| `host_tool` | bool | This executable may be used as a generate tool |

## When blocks

`[[target.<name>.when]]` adds settings when a condition holds. Each block has a `cfg`
condition and any of the target keys `sources`, `exclude`, `deps`, `public_deps`,
`packages`, `public_packages`, `output_name`, `subsystem`, `includes`, `defines`,
`compile_options`, `link_options`, `link_libraries`, `std_pch` and the `public`, `private`
and `interface` subtables.

```toml
[[target.app.when]]
cfg = "windows"
sources = ["src/win32/*.cpp"]
link_libraries = ["user32.lib"]

[[target.app.when]]
cfg = 'all(linux, config = "release")'
compile_options = ["-march=x86-64-v3"]
```

Lists are appended in file order. To replace a list instead, quote the key with a leading
`=`: `"=defines" = ["ONLY_THIS"]`. A scalar such as `output_name` is overridden; two matching
blocks that set it to different values are an error (E0420).

The condition language:

| Form | True when |
|---|---|
| `windows`, `linux`, `macos`, `ios`, `android` | The target platform is that system |
| `apple` | macOS, iOS, tvOS, watchOS or visionOS |
| `wasm` | WebAssembly (Emscripten or WASI) |
| `unix` | Any system but Windows, WASI and those without an operating system |
| `debug_assertions` | The configuration uses a debug runtime |
| `os = "windows"` | The same as `windows`; also `"tvos"`, `"watchos"`, `"visionos"`, `"freebsd"`, `"openbsd"`, `"netbsd"`, `"emscripten"`, `"wasi"` and `"none"` |
| `arch = "x86_64"` | The architecture is this one: `x86_64`, `aarch64`, `x86`, `arm`, `riscv64`, `wasm32`, ... |
| `config = "release"` | The configuration has this name |
| `toolchain = "msvc"` | The compiler family is `msvc`, `clang-cl`, `gcc` or `clang` |
| `all(a, b, ...)`, `any(a, b, ...)`, `not(a)` | Combinations |

`pch`, `pch_reuse_from`, `import_std`, `unity_exclude`, `host_tool` and `test`
are not allowed in when blocks yet (E0004).
