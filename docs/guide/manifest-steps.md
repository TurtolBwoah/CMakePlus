# Generated files

For sources, headers and data files that a program writes during the build, and for `config.h` files made from a template.
Both are part of a [target](manifest-targets.md) in `windhover.toml`.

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
| `cacheable` | bool | The step is deterministic and may be stored in Windhover's own cache |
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
(`wind clean` forces that).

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
