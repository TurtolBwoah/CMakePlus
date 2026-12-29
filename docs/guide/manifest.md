# Manifest reference

A project is described by `windhover.toml` at its root. This page and the one about [targets](manifest-targets.md)
list every key of format 1.
A [build script](scripting.md) sets the same keys, with functions, loops and conditions around them.
The same information, in machine-readable form, is the JSON Schema
`schemas/windhover-1.schema.json`.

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
a new one. The first declared configuration is the default of `wind build`; without
any, it is `debug`.

| Key | Type | Meaning |
|---|---|---|
| `inherits` | string | Start from `debug`, `release` or another declared configuration |
| `optimize` | string | `"none"`, `"size"`, `"speed"` or `"max"` |
| `debug_info` | string | `"none"`, `"lines"`, `"split"` or `"embedded"`, see [below](#debug-information) |
| `runtime` | string | C runtime: `"dynamic"`, `"dynamic-debug"`, `"static"` or `"static-debug"` |
| `determinism` | string | `"off"` or `"strict"`: reproducible outputs (`/Brepro`, no timestamps in archives) |
| `defines` | list | Preprocessor definitions for every compile in this configuration |
| `unity` | table | Unity builds, see [unity builds](less-code.md#unity-builds) |
| `link_mode` | string | `"static"` (default), `"component"` (build static libraries as shared ones, so that an edit relinks less) or `"auto"`, see [component builds](linking.md#component-builds) |
| `lto` | string | `"off"` (default), `"thin"` or `"full"`: link-time optimization, see [release builds](release-builds.md#link-time-optimization) |
| `codegen` | string | `"standard"` (default) or `"fast"`: generate unoptimized code with less work, see [fast code generation](less-code.md#fast-code-generation) |
| `function_edits` | bool | After an edit inside functions, compile only those functions (Windhover Clang on Linux; default `false`), see [function edits](small-edits.md#function-edits) |
| `lto_tests` | bool | With `lto`: optimize test programs at link time too (default `false`), see [release builds](release-builds.md#link-time-optimization) |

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

### Debug information

| `debug_info` | What you get |
|---|---|
| `"none"` | Nothing |
| `"lines"` | Line numbers and function names. Enough for stack traces and profilers, but debuggers show no variables. Compiles clearly faster than the two below. |
| `"split"` | Everything, in a `.dwo` file next to each object, so links read far less (`-gsplit-dwarf`) |
| `"embedded"` | Everything, inside the object files (`-g`, or `/Z7` with MSVC) |

With MSVC, `"lines"` and `"split"` mean `"embedded"`. With clang-cl, `"split"` does.

## `[defaults]`

Applies to every target of this manifest.

| Key | Type | Default | Meaning |
|---|---|---|---|
| `warnings` | string | `"default"` | `"off"`, `"default"`, `"high"` (`/W4`, `-Wall -Wextra`) or `"max"` (`/Wall`, adds `-Wpedantic -Wconversion`) |
| `warnings_as_errors` | bool | `false` | `/WX`, `-Werror` |
| `exceptions` | bool | `true` | C++ exceptions |
| `rtti` | bool | `true` | Run-time type information |
| `conformance` | bool or `"clang-cl"` | `true` | Standard conformance mode (`/permissive-` and friends on Windows). MSVC itself compiles about 25% faster without it, 10% with precompiled headers; clang-cl is faster with it. `"clang-cl"` turns it on for that compiler alone, as `import` does |
| `utf8` | bool | `true` | Source and execution character set UTF-8 (`/utf-8`) |
| `std_pch` | bool | `false` | [Precompile the standard headers](precompiled-headers.md#only-the-standard-library) for every target without a precompiled header of its own |
| `project_pch` | bool | `false` | [Precompile the project's own headers](precompiled-headers.md#your-own-headers) that many sources include, on top of `std_pch` |

## `[toolchain]`

| Key | Type | Meaning |
|---|---|---|
| `prefer` | list | Compiler families to try, in order: `"msvc"`, `"clang-cl"`, `"gcc"`, `"clang"`, `"intel"`, `"windhover-clang"`; see [compilers](platforms.md#compilers) |
| `platform` | string | The [system to build for](platforms.md) without `--platform`, e.g. `"android-arm64"` |
| `linker` | string | GCC/Clang on Linux: `"auto"` (default), `"mold"`, `"lld"`, `"gold"`, `"bfd"` or `"wild"` |

Without `prefer`, Windhover takes the first of these that it finds:

| System | Order |
|---|---|
| Linux | Windhover Clang, GCC, Clang |
| Windows | Windhover Clang, MSVC, GCC, Clang |
| macOS | Xcode's Clang, GCC |

[Windhover Clang](commands-setup.md#toolchain-install) is a build of Clang that compiles faster and makes the same code. In
`[[when]]` conditions it counts as `clang` on Linux and as `clang-cl` on Windows, where it uses Microsoft's headers,
libraries and linker. To do without it, set `prefer` and leave `"windhover-clang"` out. `WINDHOVER_TOOLCHAIN=gcc`
overrides `prefer` on one machine.

With `linker = "auto"`, GCC and Clang use the first linker that works: the lld that comes with Windhover Clang, then mold, lld,
gold and GNU ld. mold and lld are 5 to 7 times faster than GNU ld.
[Wild](https://github.com/wild-linker/wild) links debug builds another 12 to 35% faster, but it is young, so you have to ask for
it with `"wild"`. It needs Clang, and `ld.wild` on `PATH`. `WINDHOVER_LINKER=bfd` overrides the choice on one machine, and `wind doctor`
shows which linker is used.

On Linux, static libraries are thin archives: they list their objects instead of copying them.

## `[target.<name>]`

The programs, libraries, tests and generated files to build. They have a page of their own:
[targets](manifest-targets.md).

## `[workspace]`

A workspace is a root manifest that lists member folders, each with its own
`windhover.toml`.

| Key | Type | Meaning |
|---|---|---|
| `members` | list | Member folders; `*` and `?` work within one folder name |
| `default_members` | list | Members built when `wind build` runs at the root without targets (default: all) |

```toml
# windhover.toml at the root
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
- Running `wind` inside a member folder builds and tests only that member's targets,
  with their dependencies.

## `[tools.<name>]`

Programs used by generate steps.

| Key | Type | Meaning |
|---|---|---|
| `find` | list | Program names to look for on `PATH` |
| `extra_inputs` | list | Files whose change re-runs every step that uses this tool (for example the tool's own templates) |

## `[dependencies]`

Packages from vcpkg, libraries installed on the system, or prebuilt libraries described by hand. See
[Add a library](dependencies.md).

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
| `conan` | string | Use this [Conan package](dependencies-conan-nuget.md) and version instead of a vcpkg port: `"zlib/1.3.1"` |
| `options` | list | With `conan`: options of the package, such as `"shared=True"` |
| `nuget` | string | Use this [NuGet package](dependencies-conan-nuget.md#nuget) and version instead of a vcpkg port, on Windows |
| `prebuilt` | table | Use a library that is already there instead of a vcpkg port: `includes`, `defines` and `libs` (a list, or `{ debug = [...], release = [...] }`), with paths relative to the manifest |
| `manual` | table | How to use a vcpkg port whose own description does not work: the same keys, with paths relative to the port's installed triplet folder |

## `[vcpkg]`

| Key | Type | Default | Meaning |
|---|---|---|---|
| `manifest` | string | `"generated"` | `"generated"`: Windhover writes `vcpkg.json` from `[dependencies]`. `"user"`: you maintain `vcpkg.json` yourself. |
| `baseline` | string | none | Registry baseline commit (`builtin-baseline` in the generated `vcpkg.json`) |
| `root` | string | `VCPKG_ROOT` | vcpkg folder |
| `binary_sources` | list | vcpkg's default | vcpkg binary cache sources, each passed as `--binarysource=...` |
| `linkage` | string | `"static"` | `"static"` or `"dynamic"` library linkage of the ports |
| `release_in_debug` | bool | `false` | Use release builds of every port in debug configurations |

## `[cache]`

See [Build caching](caching.md).

| Key | Type | Default | Meaning |
|---|---|---|---|
| `backend` | string | `"none"` | `"none"`, `"sccache"`, `"ccache"` or `"windhover"` |
| `program` | string | found on `PATH` | Path of sccache or ccache |
| `remote` | string | none | Shared cache URL |
| `mode` | string | `"auto"` | Who writes to the remote: `"auto"` (CI only), `"read-only"` or `"read-write"` |
| `portable` | bool | on with `remote` | Windhover's own cache: results also fit other checkout folders (GCC, Clang and MSVC) |
