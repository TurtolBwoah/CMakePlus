# 10. Configuration Format Specification

## 10.1 Evaluation of the proposed `.cpm` design

| Proposed | Problem | Change |
|---|---|---|
| `.cpm` extension | Collides with CPM.cmake (Doc 2, assumption 8) | A fixed file name, `cmakeplus.toml` |
| No format version | No migration path | Required `format = 1` |
| `language = "CXX"` | CMake vocabulary; redundant | `languages = ["c++"]`, default inferred from sources |
| `[build] default = "release"` | Mixes the CLI default with project data | `[configs]` table; default config = first declared, overridable by `cmakeplus.user.toml` |
| `[compiler] preferred = "auto"` | Not enough to express constraints or cross builds | `[toolchain]` with family preference, version constraints and toolchain files |
| `dependencies = ["glfw", "glm"]` mixing targets and packages | Ambiguous: a local target or a vcpkg port? | `deps` (local targets) vs `[dependencies]` (packages), with `pkg:` qualification on collision |
| No usage requirements | Every consumer re-specifies includes | `public` / `private` / `interface` sub-tables |
| No conditionals | Cannot express platform and config settings | `[[target.X.when]]` blocks with a non-Turing `cfg` expression |
| `sources = ["src/**/*.cpp"]` | Fine, but needs exclusion and generated-dir rules | `sources` + `exclude`; globs forbidden into the build dir |

## 10.2 Comparison with existing formats

| Aspect | Cargo.toml | Meson | build2 manifest/buildfile | xmake.lua | Bazel BUILD | **CMake+.toml** |
|---|---|---|---|---|---|---|
| Base syntax | TOML | Custom DSL | Custom | Lua | Starlark | TOML |
| Turing-complete | No (`build.rs` is the escape hatch) | No (no user functions, no recursion) | Partly | **Yes** | Restricted (no recursion, but functions and macros) | **No** |
| Conditionals | `[target.'cfg(...)'.dependencies]` | `if host_machine.system() == ...` | `if` in buildfile | Lua `if is_plat()` | `select()` | `[[when]]` + `cfg` expressions (Cargo-like) |
| Usage requirements | Implicit (crate model) | `declare_dependency(include_directories:...)` | `cxx.export.poptions` | `add_includedirs(..., {public = true})` | `includes`, `defines` on `cc_library` (propagate); `local_defines` | `public` / `private` / `interface` |
| Generated code | `build.rs` | `custom_target`, `configure_file` | rules | `on_build` scripts | `genrule` | `[[generate]]`: constrained, declared inputs and outputs |
| Workspaces | `[workspace] members` | `subdir()` | `packages.manifest` | `includes()` | Packages by directory | `[workspace] members` |
| Package manager | crates.io built in | wraps, pkg-config, CMake | cppget | xrepo, vcpkg, conan | Bzlmod | vcpkg (Conan later) |

**Lessons taken:** Cargo's `cfg()` grammar and workspace model; Meson's "no user-defined functions" rule; Bazel's `local_defines` vs `defines` split (= private vs public); Bazel's declared-outputs discipline for generators; xmake's one-file-to-working-build experience.

## 10.3 Schema

Notation: `?` = optional; `[]` = array; `{}` = table; `|` = alternatives. Unknown keys are errors (E0101). The full machine-readable schema ships as JSON Schema (`schemas/cmakeplus-1.schema.json`) for editor completion with Taplo / Even Better TOML.

```
# ---------- root ----------
format            : integer = 1                      # REQUIRED, first key by convention
[project]
  name            : string  [a-z0-9_-]+              # REQUIRED
  version         : semver string ?
  languages       : ["c" | "c++"] ?                  # default inferred
  cxx_std         : "c++17" | "c++20" | "c++23" | "c++26" ?   # default "c++20"
  c_std           : "c11" | "c17" | "c23" ?

[workspace] ?                                        # root manifest only
  members         : [path-glob]                      # directories containing cmakeplus.toml
  default_members : [path] ?

[configs.<name>] *                                   # default: debug, release
  inherits        : <config name> ?
  optimize        : "none" | "size" | "speed" | "max" ?
  debug_info      : "none" | "embedded" | "separate" | "edit-and-continue" ?
  runtime         : "dynamic" | "dynamic-debug" | "static" | "static-debug" ?
  iterator_debug_level : 0 | 1 | 2 ?
  defines         : [string] ?
  lto             : "off" | "thin" | "full" ?
  determinism     : "off" | "strict" ?
  link            : { incremental: bool?, fast_pdb: bool?, linker: "default"|"lld"? } ?
  unity           : { enabled: bool, batch: int? } ?
  imported_config : "debug" | "release" ?            # how packages map this config

[toolchain] ?
  prefer          : ["msvc" | "clang-cl" | "clang" | "gcc"] ?
  msvc            : version-req ?                    # e.g. ">=19.40"
  windows_sdk     : version-req ?
  clang           : version-req ?
  gcc             : version-req ?
  file            : path ?                           # toolchain file (cross, §10.7)
  env_passthrough : [string] ?                       # e.g. ["CL"]: enters the cache key

[defaults] ?                                         # inherited by every target in this manifest
  warnings        : "off" | "default" | "high" | "max" ?
  warnings_as_errors : bool ?
  exceptions      : bool ?        rtti : bool ?
  conformance     : bool ?        utf8 : bool ?

[dependencies] ?                                     # packages (vcpkg)
  <port>          : version-string | {
                      version?: string, features?: [string], default_features?: bool,
                      targets?: [string], release_in_debug?: bool,
                      platform?: cfg-expr, manual?: {...} }

[vcpkg] ?
  manifest        : "generated" | "user" ?           # default generated
  baseline        : git-sha ?
  root            : path | "auto" ?
  binary_sources  : [string] ?
  linkage         : "static" | "dynamic" ?           # default static
  release_in_debug: bool ?

[target.<name>] *
  type            : "executable" | "static" | "shared" | "interface" | "test" | "object"   # REQUIRED
  sources         : [path-glob] ?
  exclude         : [path-glob] ?
  deps            : [target-ref] ?                   # local targets; private by default
  public_deps     : [target-ref] ?
  packages        : [port | "port::Target"] ?        # private by default
  public_packages : [port | "port::Target"] ?
  pch             : path ?
  pch_reuse_from  : target-ref ?
  unity_exclude   : [path] ?
  output_name     : string ?
  subsystem       : "console" | "windows" ?          # MSVC /SUBSYSTEM
  host_tool       : bool ?                           # built once in a host config
  # flags (any of these may also appear in public/private/interface subtables)
  includes, defines, compile_options, link_options, link_libraries : [string] ?
  [target.<name>.public]    { includes?, defines?, compile_options?, link_options?, link_libraries? }
  [target.<name>.private]   { same }
  [target.<name>.interface] { same }
  [[target.<name>.when]]    { cfg: cfg-expr, <any target key except type/name> }
  [[target.<name>.generate]] { see §10.6 }
  [target.<name>.test] ?    { args?: [string], timeout?: seconds, working_dir?: path, labels?: [string] }
  modules         : [path-glob] ?                    # RESERVED; requires format >= 2 (E0002)

[pools.<name>] ? { depth: int }
```

**Top-level keys in target tables** (`includes = [...]` directly under `[target.x]`) are **private**, which matches CMake's most common usage. `public`, `interface` and `private` subtables make the visibility explicit.

**`cfg-expr` grammar** (non-Turing-complete, no variables, no loops):

```
expr   := pred | "all(" list ")" | "any(" list ")" | "not(" expr ")"
list   := expr ("," expr)*
pred   := key | key "=" string
key    := "os" | "arch" | "config" | "toolchain" | "compiler_version"? | "env" | "feature"
          | "windows" | "linux" | "macos" | "unix" | "debug_assertions"
          # bare `windows` == os = "windows";  compiler_version supports ">=19.40"-style strings
```

## 10.4 Precedence and merge rules

**Precedence** (highest first):
1. CLI overrides: `cmakeplus build --set target.game.defines+=FOO`, `--config`
2. `cmakeplus.user.toml` (gitignored; local toolchain paths, `env_passthrough`, cache settings)
3. Matching `[[target.X.when]]` blocks, in file order
4. `[target.X]` keys
5. `[configs.<active>]` (with `inherits` chains resolved, child over parent)
6. `[defaults]` of the target's own manifest
7. `[defaults]` of the workspace root manifest
8. Built-in defaults (Doc 8 §8.3)

**Merge rules:**

| Value kind | Rule |
|---|---|
| Lists (`sources`, `defines`, `includes`, options, deps) | **Append** in precedence order (lower first, so higher-precedence items come later on the command line). Deduplicate keeping the *first* occurrence for includes (search order matters) and the *last* for defines and options. A list key prefixed with `=`, e.g. `"=defines" = [...]` in a `when` block, **replaces** instead of appending. |
| Scalars (`optimize`, `runtime`, ...) | Higher precedence wins. **If two matching `when` blocks of the same target set the same scalar to different values → E0420.** Ambiguity is an error, not "last wins". |
| Tables (`link = {...}`) | Merged key by key with the scalar and list rules |
| `defines` with values | `NAME=value` and `NAME` with the same NAME at the same precedence level → E0421 |

**Usage-requirement propagation** (computed in `model`):
- `effective(T).X = T.private.X ∪ T.public.X ∪ ⋃_{d ∈ deps(T)} exported(d).X`
- `exported(T).X = T.public.X ∪ T.interface.X ∪ ⋃_{d ∈ public_deps(T)} exported(d).X`
- Packages contribute `exported(pkg) = ResolvedUsage` (Doc 9).
- Link items propagate through **all** deps of static libraries (private deps of a static lib still need linking into the final binary) but only through public deps for compile-side properties. This mirrors CMake's `$<LINK_ONLY:...>` semantics, which users expect.
- The order is deterministic: depth-first in declaration order, deduplicated by the rules above.

## 10.5 Validation errors (with example messages)

All diagnostics carry a code, a source location with a snippet, and help text where possible.

| Code | Condition | Example |
|---|---|---|
| E0001 | Missing or unsupported `format` | `error[E0001]: cmakeplus.toml: unsupported format = 3 (this cmakeplus supports 1..=2)` `help: upgrade cmakeplus, or set format = 1` |
| E0002 | Key requires a newer format | `error[E0002]: 'modules' requires format >= 2 --> cmakeplus.toml:22:1` |
| E0101 | Unknown key | `error[E0101]: unknown key 'include' in [target.game] --> cmakeplus.toml:12:1` `help: did you mean 'includes'?` |
| E0102 | Wrong type | `error[E0102]: [target.game].sources must be an array of strings, found string` `help: sources = ["src/**/*.cpp"]` |
| E0103 | Invalid enum value | `error[E0103]: [configs.debug].runtime = "debug"; expected one of: dynamic, dynamic-debug, static, static-debug` |
| E0201 | Unknown local target in `deps` | `error[E0201]: target 'game' depends on unknown target 'renderr'` `help: did you mean 'render' (render/cmakeplus.toml)?` |
| E0202 | Name is both a local target and a package | `error[E0202]: 'glm' is both a target (cmakeplus.toml:30) and a package` `help: write 'pkg:glm' or rename the target` |
| E0203 | Executable used as a link dependency | `error[E0203]: 'game' depends on executable 'tool'; only libraries can be linked` `help: use it in a [[generate]] step as tool = "tool"` |
| W0301 | A glob matched nothing | `warning[W0301]: sources glob 'src/**/*.cc' in [target.core] matched no files` |
| E0310 | Glob reaches into the build dir or a generated dir | `error[E0310]: glob 'out/**/*.cpp' matches build outputs; declare generated files in [[generate]] instead` |
| E0401 | `cfg` parse error | `error[E0401]: invalid cfg expression: 'al(os = "windows")' --> cmakeplus.toml:40:7` `help: expected all(...), any(...), not(...), or a key` |
| E0402 | Unknown `cfg` key | `error[E0402]: unknown cfg key 'platform'; known keys: os, arch, config, toolchain, ...` |
| E0420 | Conflicting scalar from two `when` blocks | `error[E0420]: [target.game] 'subsystem' set to "windows" (cmakeplus.toml:51) and "console" (cmakeplus.toml:57) for config=release, os=windows` `help: make the cfg expressions mutually exclusive` |
| E0501 | Duplicate target name in a workspace | `error[E0501]: target 'core' defined in core/cmakeplus.toml:3 and libs/core/cmakeplus.toml:3` |
| E0601 | A `[[generate]]` output outside the target's gen dir, or an undeclared placeholder | `error[E0601]: generate step 'version' writes '../include/version.h'; outputs must be relative to the generated directory` |
| E0602 | `[[generate]]` tool not declared | `error[E0602]: tool 'python' is not a host_tool target and not in [tools]` |
| E0701 | Contradictory ABI settings | `error[E0701]: config 'debug' sets runtime = "dynamic-debug" but vcpkg.release_in_debug = true requires "dynamic"` |
| E2001 | Target dependency cycle | Doc 5 §5.5 |

## 10.6 Generated sources: the constrained escape hatch

```toml
[tools.python]                       # external tools must be declared, and are fingerprinted
find = ["python3", "python"]         # searched on PATH at configure time
version = ">=3.10"

[[target.core.generate]]
name      = "version_header"
tool      = "python"                 # a [tools] entry or a host_tool target
args      = ["${in:scripts/gen_version.py}", "--version-file", "${in:VERSION}",
             "--out", "${out:version.h}"]
outputs   = ["version.h"]            # relative to out/<cfg>/<target>/gen/
public_headers = true                # the gen dir joins core's public includes
cacheable = false                    # default; set true only for hermetic tools
restat    = true                     # default true: unchanged output = no downstream rebuild
pool      = "shader"                 # optional: a [pools] entry (Doc 5 §5.7)
```

- **Placeholders** `${in:path}` (input, relative to the manifest dir), `${out:path}` (output, relative to the gen dir), `${gen_dir}`, `${config}`. Every `${in:}` becomes a declared input and every `${out:}` a declared output. **There is no shell:** the argv is passed directly to the process, so pipes and redirects are unavailable (by design).
- The tool's binary, plus `[tools.X].extra_inputs`, are part of the action identity.
- **No dynamic outputs.** A generator with an unknown output set must write a list file and use a declared fixed set. This is the main limitation; it is accepted for v1.

## 10.7 Toolchains and cross-compilation

```toml
# toolchains/arm64-windows.toml  (referenced via [toolchain].file or --toolchain)
format = 1
family = "msvc"
target_arch = "arm64"
host_arch = "x64"
msvc = ">=19.40"
vcpkg_triplet_base = "arm64-windows"   # cmakeplus derives the overlay triplet from it
run_tests = false                      # cannot execute targets on host
```

Linux cross with clang: `family = "clang"`, `target = "aarch64-linux-gnu"`, `sysroot = "/opt/sysroots/aarch64"`, `linker = "lld"`. Host tools (`host_tool = true`) are built with the host toolchain automatically.

## 10.8 Example 1: minimal executable

```toml
format = 1

[project]
name = "hello"

[target.hello]
type = "executable"
sources = ["src/*.cpp"]
```

Implied: configs `debug` and `release`, C++20, the newest MSVC, `/Z7`, `/MDd`/`/MD`, warnings at default.

## 10.9 Example 2: library, executable and tests with vcpkg dependencies

```toml
format = 1

[project]
name = "orbit"
version = "0.3.0"
cxx_std = "c++23"

[toolchain]
prefer = ["msvc", "clang-cl"]
msvc = ">=19.40"

[defaults]
warnings = "high"
warnings_as_errors = true
conformance = true

[configs.debug]
optimize = "none"
debug_info = "embedded"
runtime = "dynamic-debug"

[configs.release]
optimize = "speed"
debug_info = "embedded"
runtime = "dynamic"
determinism = "strict"

[configs.profile]
inherits = "release"
defines = ["ORBIT_PROFILING=1"]
imported_config = "release"

[vcpkg]
baseline = "3a3e5a5c2b9f1f2e8d7c6b5a4f3e2d1c0b9a8f7e"
linkage = "static"

[dependencies]
fmt = "11"
spdlog = { version = "1.14", features = [] }
glm = "*"
catch2 = "3"

[target.orbit_core]
type = "static"
sources = ["core/src/**/*.cpp"]
pch = "core/src/pch.h"
public_packages = ["fmt", "glm"]
packages = ["spdlog"]

[target.orbit_core.public]
includes = ["core/include"]
defines = ["ORBIT_CORE_STATIC"]

[[target.orbit_core.when]]
cfg = 'config = "debug"'
public.defines = ["ORBIT_ASSERTS=1"]

[target.orbit]
type = "executable"
sources = ["app/src/**/*.cpp"]
deps = ["orbit_core"]

[[target.orbit.when]]
cfg = 'all(windows, any(config = "release", config = "profile"))'
subsystem = "windows"

[target.orbit_tests]
type = "test"
sources = ["tests/**/*.cpp"]
deps = ["orbit_core"]
packages = ["catch2::Catch2WithMain"]

[target.orbit_tests.test]
timeout = 120
labels = ["unit"]
```

## 10.10 Example 3: generated sources and platform-specific settings

```toml
format = 1

[project]
name = "voxel"
version = "1.2.0"
languages = ["c", "c++"]
cxx_std = "c++20"

[tools.python]
find = ["python3", "python"]
version = ">=3.10"

[dependencies]
sdl2 = "2.30"
zlib = { release_in_debug = true }      # C ABI, DLL in Debug is acceptable
vulkan-headers = "*"

[configs.debug]
runtime = "dynamic-debug"
link = { incremental = true }

[configs.release]
runtime = "dynamic"
lto = "full"
link = { linker = "default" }

[pools.shader]
depth = 4

[target.shaderc_wrap]                    # host tool built from this repo
type = "executable"
host_tool = true
sources = ["tools/shaderc_wrap/main.cpp"]

[target.engine]
type = "static"
sources = ["engine/src/**/*.cpp", "engine/src/**/*.c"]
exclude = ["engine/src/platform/**"]
packages = ["sdl2::SDL2", "zlib", "vulkan-headers"]

[target.engine.public]
includes = ["engine/include"]

[[target.engine.generate]]
name = "build_info"
tool = "python"
args = ["${in:scripts/build_info.py}", "--project-version", "1.2.0",
        "--config", "${config}", "--out", "${out:voxel/build_info.h}"]
outputs = ["voxel/build_info.h"]
public_headers = true

[[target.engine.generate]]
name = "shaders"
tool = "shaderc_wrap"                    # host_tool target
args = ["--in", "${in:engine/shaders/basic.vert}", "--in", "${in:engine/shaders/basic.frag}",
        "--out", "${out:shaders/basic_spv.inc}"]
outputs = ["shaders/basic_spv.inc"]
pool = "shader"
cacheable = true                         # hermetic: declared inputs only

[[target.engine.when]]
cfg = "windows"
sources = ["engine/src/platform/win32/**/*.cpp"]
defines = ["WIN32_LEAN_AND_MEAN", "NOMINMAX", "VK_USE_PLATFORM_WIN32_KHR"]
link_libraries = ["user32.lib", "gdi32.lib"]

[[target.engine.when]]
cfg = "linux"
sources = ["engine/src/platform/posix/**/*.cpp"]
defines = ["VK_USE_PLATFORM_XLIB_KHR"]
link_libraries = ["dl", "pthread"]

[[target.engine.when]]
cfg = 'all(toolchain = "msvc", config = "release")'
compile_options = ["/GS-"]               # private; enters the action key

[target.voxel]
type = "executable"
sources = ["app/**/*.cpp"]
deps = ["engine"]

[[target.voxel.when]]
cfg = "windows"
subsystem = "windows"
sources = ["app/win/voxel.rc"]           # resource compile, MSVC rc.exe
```

## 10.11 Format versioning

- `format = N` is required. CMake+ N.x reads formats 1..N. `cmakeplus migrate` rewrites an older format to the newest, with a diff preview.
- Unknown keys are errors in every format. Forward-compatible extension uses `x-` prefixed keys (ignored with a note). Experimental features go under `[unstable]`, which requires `--unstable` on the CLI.
- Each format version is a frozen JSON Schema file plus the conformance test corpus in `tests/manifest/format-N/`.

## 10.12 Migration from `CMakeLists.txt`

- `cmakeplus import cmake <build-dir>` reads the **CMake File API codemodel** from an *existing configured* CMake build tree (the user runs CMake once) and emits a draft `cmakeplus.toml`: targets, sources (as explicit lists, collapsed to globs where an exact glob reproduces the list), includes, defines, deps, and `find_package` packages mapped to vcpkg ports through the port-hints table.
- What cannot be migrated is listed as TODO comments in the output: custom commands with shell syntax, generator expressions that do not map to configs or platforms, `configure_file`, and `ExternalProject`.
- This reuses the File API reader from the vcpkg probe (Doc 9 §9.6). The two features share code.
