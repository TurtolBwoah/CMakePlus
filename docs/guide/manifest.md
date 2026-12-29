# Manifest reference

A project is described by `kestrel.toml` at its root. This page lists every key of format 1.
A [build script](scripting.md) sets the same keys, with functions, loops and conditions around them.
The same information, in machine-readable form, is the JSON Schema
`schemas/kestrel-1.schema.json`.

General rules:

- Paths are relative to the manifest that contains them and use `/` on every platform.
- `sources`, `exclude` and `unity_exclude` are globs: `*` and `?` match within one folder,
  `**` matches any number of folders.
- An unknown key is an error (E0101) with a "did you mean". Keys that start with `x-` are
  ignored, so tools can keep their own data in the manifest.
- A key that is part of the format but not implemented yet gives E0004 instead of being
  ignored.

## Top level

| Key | Type | Meaning |
|---|---|---|
| `format` | integer | Format version. Must be `1`. Required. |
| `[project]` | table | Name and language settings |
| `[configs.<name>]` | table | Build configurations |
| `[defaults]` | table | Compiler settings for every target |
| `[toolchain]` | table | Which compiler to use |
| `[platform.<name>]` | table | Another system to build for: `target`, `cc`, `cxx`, `sysroot`, `min_version`, `flags`, `link_options`, `runner`; see [other systems](platforms.md#settings-platformname) |
| `[target.<name>]` | table | One per target |
| `[workspace]` | table | Member folders with their own manifests |
| `[tools.<name>]` | table | Programs used by generate steps |
| `[dependencies]` | table | vcpkg packages and prebuilt libraries |
| `[vcpkg]` | table | How vcpkg is used |
| `[cache]` | table | Compile cache |

## `[project]`

| Key | Type | Meaning |
|---|---|---|
| `name` | string | Project name. Required. |
| `version` | string | Project version, e.g. `"1.2.0"` |
| `languages` | list | Languages used: `"c"`, `"c++"` |
| `cxx_std` | string | `"c++11"`, `"c++14"`, `"c++17"`, `"c++20"` (default), `"c++23"` or `"c++26"`. Older standards compile faster, because the standard headers are smaller. MSVC has no C++11 mode: there `"c++11"` means C++14. |
| `c_std` | string | `"c11"`, `"c17"` or `"c23"` |

## `[configs.<name>]`

`debug` and `release` always exist. You only declare a configuration to change it or to add
a new one. The first declared configuration is the default of `kestrel build`; without
any, it is `debug`.

| Key | Type | Meaning |
|---|---|---|
| `inherits` | string | Start from `debug`, `release` or another declared configuration |
| `optimize` | string | `"none"`, `"size"`, `"speed"` or `"max"` |
| `debug_info` | string | `"none"`, `"lines"` (GCC/Clang: line numbers and function names only, enough for stack traces and profilers, but debuggers show no variables; compiles take clearly less time than with `embedded`; the same as `embedded` on MSVC), `"embedded"` (in the object files: `/Z7` on MSVC, `-g` elsewhere) or `"split"` (GCC/Clang: `-gsplit-dwarf`, a `.dwo` next to each object, so links read far less; the same as `embedded` on MSVC) |
| `runtime` | string | C runtime: `"dynamic"`, `"dynamic-debug"`, `"static"` or `"static-debug"` |
| `determinism` | string | `"off"` or `"strict"`: reproducible outputs (`/Brepro`, no timestamps in archives) |
| `defines` | list | Preprocessor definitions for every compile in this configuration |
| `unity` | table | Unity builds, see [faster builds](faster-builds.md#unity-builds) |
| `link_mode` | string | `"static"` (default), `"component"` or `"auto"` (`"component"` on Linux where 8 or more programs use one library): with `"component"`, static libraries are built as shared libraries (DLLs on Windows), and a change inside one relinks only that library; see [faster builds](faster-builds.md#component-builds) |
| `lto` | string | `"off"` (default), `"thin"` or `"full"`: link-time optimization, see [below](#link-time-optimization) |
| `codegen` | string | `"standard"` (default) or `"fast"`: generate unoptimized code with less work, see [faster builds](faster-builds.md#fast-code-generation) |
| `function_edits` | bool | After an edit inside functions, compile only those functions (Kestrel Clang on Linux; default `false`), see [faster builds](faster-builds.md#function-edits) |
| `lto_tests` | bool | With `lto`: optimize test programs at link time too (default `false`), see [below](#link-time-optimization) |

`unity` has two keys: `enabled` (bool, default `false`) and `batch` (integer: the average
number of files per chunk; default 16, or 4 to 8 in projects with fewer than 128 source files). Write it inline: `unity = { enabled = true }`.

The built-in values:

| | `debug` | `release` |
|---|---|---|
| `optimize` | `none` | `speed` |
| `debug_info` | `split` | `lines` |
| `runtime` | `dynamic-debug` | `dynamic` |
| `determinism` | `off` | `strict` |

A new configuration without `inherits` starts from `debug`:

```toml
[configs.profile]
inherits = "release"
defines = ["ENABLE_PROFILER"]

[configs.asan]
inherits = "debug"
unity = { enabled = false }
```

### Link-time optimization

`lto` lets the compiler inline and optimize across source files and your own static libraries,
at the cost of slower links:

```toml
[configs.release]
lto = "thin"
```

`"thin"` is Clang's ThinLTO: it uses every core and, when linking with lld, keeps results in
`out/<config>/lto-cache`, so after an edit only the affected files are optimized again. `"full"`
optimizes the program as one unit, which is slower. GCC and MSVC (`/GL` and `/LTCG`) have one
mode and use it for both values. Two programs link at once when the machine has at least
3.5 GiB of memory per core. With Clang's `"full"`, which uses little more than one core per program,
one links per core as long as each has 3.5 GiB.

Every program optimizes the libraries it links again, and most projects have more test programs than others.
So with GCC, and Clang 18 or later with lld, on Linux and other ELF systems, test programs are linked without
LTO. A source that both they and other programs use is still compiled once, into an object that holds code
for both. Kestrel's own release build with `lto = "thin"` takes 70 s instead of 102 s this way (4 cores), and re2's 6.6 s instead of 10.5 s. The tests then
run the same sources, but not the exact machine code of the programs you ship: `lto_tests = true` links them with
LTO too, for example in a configuration for a last check before a release.

The linker must understand the compiler's LTO format. Kestrel tests that on Linux and picks one
that does. Clang needs the lld (or LLVM linker plugin) of its own LLVM version, and clang-cl needs
lld-link; Kestrel Clang includes both. If there is none, Kestrel warns and builds without LTO. Split debug
information becomes `"embedded"` with LTO, because the link writes the code.

## `[defaults]`

Applies to every target of this manifest.

| Key | Type | Default | Meaning |
|---|---|---|---|
| `warnings` | string | `"default"` | `"off"`, `"default"`, `"high"` (`/W4`, `-Wall -Wextra`) or `"max"` (`/Wall`, adds `-Wpedantic -Wconversion`) |
| `warnings_as_errors` | bool | `false` | `/WX`, `-Werror` |
| `exceptions` | bool | `true` | C++ exceptions |
| `rtti` | bool | `true` | Run-time type information |
| `conformance` | bool or `"clang-cl"` | `true` | Standard conformance mode (`/permissive-` and friends on Windows). MSVC itself compiles about 25% faster without it, 10% with precompiled headers; clang-cl is faster with it. `"clang-cl"` turns it on for that compiler alone, as `import cmake` does |
| `utf8` | bool | `true` | Source and execution character set UTF-8 (`/utf-8`) |
| `std_pch` | bool | `false` | [Precompile the standard headers](faster-builds.md#only-the-standard-library) for every target without a precompiled header of its own |
| `project_pch` | bool | `false` | [Precompile the project's own headers](faster-builds.md#your-own-headers) that many sources include, on top of `std_pch` |

## `[toolchain]`

| Key | Type | Meaning |
|---|---|---|
| `prefer` | list | Compiler families to try, in order: `"msvc"`, `"clang-cl"`, `"gcc"`, `"clang"`, `"intel"`, `"kestrel-clang"`; see [compilers](platforms.md#compilers) |
| `platform` | string | The [system to build for](platforms.md) without `--platform`, e.g. `"android-arm64"` |
| `linker` | string | GCC/Clang on Linux: `"auto"` (default), `"mold"`, `"lld"`, `"gold"`, `"bfd"` or `"wild"` |

Without `prefer`, Kestrel uses Kestrel Clang, then GCC, then Clang on Linux, and Kestrel Clang, then MSVC
on Windows (then GCC and Clang), and Xcode's Clang on macOS. Kestrel Clang is a tuned build of upstream Clang (PGO, ThinLTO and a faster memory allocator) that
compiles faster and produces the same code; see `kestrel toolchain install`. It counts as `clang` in
`[[when]] toolchain = "clang"` on Linux and as `clang-cl` on Windows, where it uses the MSVC headers,
libraries and linker. Setting `prefer` (without `"kestrel-clang"`) opts out of it. The environment
variable `KESTREL_TOOLCHAIN` overrides it on one machine, e.g.
`KESTREL_TOOLCHAIN=clang-cl`.

With `linker = "auto"`, GCC and Clang link with the fastest linker that links a probe program:
the lld that comes with Kestrel Clang, then mold, lld, gold, then the compiler's default (GNU ld). mold
and lld link 5 to 7 times faster than GNU ld. [Wild](https://github.com/wild-linker/wild) (`"wild"`, with Clang and
`ld.wild` on `PATH`) links debug builds another 12 to 35% faster, but is young, so it is never chosen by itself. `KESTREL_LINKER=bfd` overrides the choice on one machine. `kestrel doctor`
shows which linker is used. Static libraries are thin archives: they list their objects instead
of copying them.

## `[target.<name>]`

Target names may contain letters, digits, `_` and `-`.

### Kind and sources

| Key | Type | Meaning |
|---|---|---|
| `type` | string | `"executable"`, `"static"`, `"shared"`, `"object"` or `"test"`. Required. |
| `sources` | list | Source globs. Headers may be listed (IDEs show them); only `.c`, `.cpp`, `.cc`, `.cxx` and `.c++` files, Objective-C (`.m`, `.mm`), assembly (`.s`, and `.S` with the preprocessor; not with MSVC) and [C++20 module files](faster-builds.md#c20-modules) such as `.cppm` and `.ixx` are compiled. |
| `exclude` | list | Globs removed from `sources` |
| `output_name` | string | File name of the output without prefix and suffix (default: the target name) |
| `subsystem` | string | Windows programs: `"console"` (default) or `"windows"` |

The objects of an `"object"` target go straight into every target that lists it in `deps` or
`public_deps`, as with an OBJECT library in CMake. From a static library, a linker takes only
the objects that something refers to, so a shared library made of static ones alone comes out empty.

A target without sources is allowed. It carries settings to its dependents, like an
interface library in CMake.

### Dependencies

| Key | Type | Meaning |
|---|---|---|
| `deps` | list | Targets (or packages) this target uses privately |
| `public_deps` | list | Like `deps`, and their public settings also reach this target's dependents |
| `packages` | list | Packages this target uses: `"fmt"`, `"fmt::fmt"` or `"pkg:fmt"` |
| `public_packages` | list | Packages whose settings also reach this target's dependents |

Executables and tests cannot be dependencies (E0203). Link order is deterministic.

### Compile and link settings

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

### Speed settings

See [faster builds](faster-builds.md) for when to use them.

| Key | Type | Meaning |
|---|---|---|
| `pch` | string | Header to precompile and force-include into every C++ file of the target |
| `pch_reuse_from` | string | Use another target's precompiled header (the compile settings must match, E0424) |
| `std_pch` | bool | Precompile the standard library headers the sources include |
| `project_pch` | bool | Also precompile the project's own headers that many sources include (needs `std_pch`) |
| `import_std` | bool | Sources may `import std;` (needs `cxx_std = "c++23"` and a [recent compiler](faster-builds.md#import-std)) |
| `unity_exclude` | list | Globs of sources that compile on their own in unity builds |

### Tests: `[target.<name>.test]`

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

### Generated sources: `[[target.<name>.generate]]`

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

### Config headers: `[[target.<name>.configure]]`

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

### When blocks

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

## `[workspace]`

A workspace is a root manifest that lists member folders, each with its own
`kestrel.toml`.

| Key | Type | Meaning |
|---|---|---|
| `members` | list | Member folders; `*` and `?` work within one folder name |
| `default_members` | list | Members built when `kestrel build` runs at the root without targets (default: all) |

```toml
# kestrel.toml at the root
format = 1

[project]
name = "engine"
cxx_std = "c++20"

[workspace]
members = ["libs/*", "apps/editor"]
```

- Target names are unique across the workspace, so `deps` name targets of any member directly.
- `[configs]`, `[toolchain]`, `[tools]`, `[cache]` and `[vcpkg]` belong in the root manifest only (E0502).
- A member's `[defaults]` override the root's key by key.
- All outputs go to the root's `out/` folder.
- Running kestrel inside a member folder builds and tests only that member's targets,
  with their dependencies.

## `[tools.<name>]`

Programs used by generate steps.

| Key | Type | Meaning |
|---|---|---|
| `find` | list | Program names to look for on `PATH` |
| `extra_inputs` | list | Files whose change re-runs every step that uses this tool (for example the tool's own templates) |

## `[dependencies]`

Packages from vcpkg, libraries installed on the system, or prebuilt libraries described by hand. See
[Dependencies with vcpkg](dependencies.md).

```toml
[dependencies]
fmt = "*"
spdlog = ">=1.12.0"
curl = { version = "*", features = ["ssl"], default_features = false }
```

A dependency is a version string, or a table:

| Key | Type | Meaning |
|---|---|---|
| `version` | string | Version requirement: `"*"` or `">=x.y.z"` |
| `features` | list | vcpkg features to enable |
| `default_features` | bool | Enable the port's default features (default `true`) |
| `targets` | list | The package's CMake targets to use (default: all that its config defines) |
| `release_in_debug` | bool | Use the release build of this package in debug configurations |
| `platform` | string | A cfg condition: where the dependency applies |
| `pkg_config` | list | Use a library installed on the system, described by these pkg-config modules, instead of a vcpkg port |
| `link` | bool | With `pkg_config`: `false` uses only the headers (default `true`), for a library the program loads itself |
| `prebuilt` | table | Use a library that is already there instead of a vcpkg port: `includes`, `defines` and `libs` (a list, or `{ debug = [...], release = [...] }`), with paths relative to the manifest |
| `manual` | table | How to use a vcpkg port whose own description does not work: the same keys, with paths relative to the port's installed triplet folder |

## `[vcpkg]`

| Key | Type | Default | Meaning |
|---|---|---|---|
| `manifest` | string | `"generated"` | `"generated"`: Kestrel writes `vcpkg.json` from `[dependencies]`. `"user"`: you maintain `vcpkg.json` yourself. |
| `baseline` | string | none | Registry baseline commit (`builtin-baseline` in the generated `vcpkg.json`) |
| `root` | string | `VCPKG_ROOT` | vcpkg folder |
| `binary_sources` | list | vcpkg's default | vcpkg binary cache sources, each passed as `--binarysource=...` |
| `linkage` | string | `"static"` | `"static"` or `"dynamic"` library linkage of the ports |
| `release_in_debug` | bool | `false` | Use release builds of every port in debug configurations |

## `[cache]`

See [Build caching](caching.md).

| Key | Type | Default | Meaning |
|---|---|---|---|
| `backend` | string | `"none"` | `"none"`, `"sccache"`, `"ccache"` or `"kestrel"` |
| `program` | string | found on `PATH` | Path of sccache or ccache |
| `remote` | string | none | Shared cache URL |
| `mode` | string | `"auto"` | Who writes to the remote: `"auto"` (CI only), `"read-only"` or `"read-write"` |
| `portable` | bool | on with `remote` | `kestrel` backend: keys do not depend on the checkout folder (GCC and Clang) |
