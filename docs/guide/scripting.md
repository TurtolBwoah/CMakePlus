# Build scripts

`cmakeplus.toml` is a plain list of settings. When a project needs more than that (the same
library described ten times, a target per file, options, values from git), describe it with a
script named `cmakeplus.build` instead. A script has variables, functions, loops and
conditions, and it sets the same keys as the [manifest](manifest.md).

```text
project("game", version = "1.4.0", cxx_std = "c++20")

let vulkan = option("vulkan", true, "Render with Vulkan")

fn module(name, uses = []) {
    return static_library(name) {
        sources = ["src/${name}/*.cpp"]
        public.includes = ["include"]
        public_deps = uses
    }
}

module("core")
module("audio", uses = ["core"])
module("render", uses = ["core"]) {
    if vulkan { defines += ["USE_VULKAN"] }
    if windows { link_libraries += ["gdi32.lib"] }
}

executable("game") {
    sources = ["app/*.cpp"]
    deps = ["audio", "render"]
    if config == "release" { defines += ["SHIPPING"] }
}

for file in glob("tests/*.cpp") {
    test(stem(file), sources = [file], deps = ["core"])
}
```

`cmakeplus build` finds the script the same way as a `cmakeplus.toml`. There is no separate
configure step: the script runs at the start of every command, which takes a few milliseconds
at most for an ordinary project. If it describes the same project as last time, nothing is
planned or built again. `cmakeplus show` prints the result as TOML, which helps to see what a
loop made. `examples/script` in the CMake+ repository is a complete project.

A folder can have both files. The script then starts from what the TOML says and can change it.
Keep `cmakeplus.toml` alone while it is enough: it is easier to read, and editors know its keys.

## The language

A statement ends with its line, or with `;`. Inside `( )` and `[ ]` lines can break anywhere.
`#` starts a comment.

### Values

| Value | Examples |
|---|---|
| String | `"src/${name}.cpp"`, `'C:\taken literally ${too}'` |
| Whole number | `42` |
| Boolean | `true`, `false` |
| List | `["a", "b"]`, `[1, 2, 3]` |
| Dict | `{ enabled = true, "a-b" = 1 }` |
| Nothing | `null`; setting a key to `null` removes it |

In a `"..."` string, `${...}` puts in the value of any expression, and `\n`, `\t`, `\r`, `\"`, `\\`
and `\$` are escapes. A `'...'` string is taken literally, as in TOML.

Values are never converted silently: `"1" == 1` and `"1.10" < "1.9"` are errors, not
surprises. `str(x)`, `int(x)` and `compare_versions(a, b)` say what you mean.

### Variables and expressions

```text
let files = glob("src/*.cpp")          # a new variable
files += ["extra.cpp"]                 # change it; -= removes elements
let names = [stem(f) for f in files if f != "src/main.cpp"]
let flags = windows ? ["/W4"] : ["-Wall"]
let first = files[0]                   # files[-1] is the last
let limits = { fast = 1, slow = 60 }
let t = limits.slow                    # or limits["slow"]
```

Operators, from the weakest: `? :`, `or`, `and`, `not`, then `==` `!=` `<` `<=` `>` `>=` `in` `not in`,
then `+` `-`, then `*` `/` `%`. `+` also joins strings, lists and dicts. A condition must be a
boolean, so test a list with `len(list) > 0`.

### Conditions, loops and functions

```text
if windows { ... } else if macos { ... } else { ... }

for name in ["core", "net"] { ... }
for index, name in ["core", "net"] { ... }
for key, value in { a = 1, b = 2 } { ... }
while n < 10 { n += 1 }                # break and continue work in both loops

fn library(name, uses = []) {          # a parameter can have a default
    return static_library(name) { deps = uses }
}
library("net", uses = ["core"])
```

A function sees the variables around it. Whatever a `let` creates in a block, loop or function
exists only there.

### Targets and settings

`project`, `executable`, `static_library`, `shared_library`, `object_library` and `test` take a name.
Settings go into the call, into the block after it, or both. Inside the block, a plain name is a key of
the target:

```text
let app = executable("app", subsystem = "windows") {
    sources = ["app/*.cpp"]
    public.includes = ["include"]                 # one key of a subtable
    public { defines = ["API"]; includes += ["gen"] }   # or several
    generate {                                    # one more generate step each time
        name = "schema"
        tool = "flatc"
        args = ['--cpp', '-o', '${gen_dir}', '${in:schema/monster.fbs}']
        outputs = ["monster_generated.h"]
    }
}
app.defines += ["LATER"]                          # also after the block
target("app").deps += ["core"]                    # by name
```

A function that ends with `return static_library(...)` can be followed by a block too. In a
block, `this` is the target, to pass it to a function.

All other tables of the manifest are written with their names:

```text
defaults.warnings = "high"
configs.release.lto = "thin"
configs.asan { inherits = "debug" }
tools.flatc.find = ["flatc"]
dependencies { fmt = "*"; "nlohmann-json" = "*" }
workspace.members = ["libs/*", "app"]
```

The placeholders of generate steps, such as `${in:...}`, belong in `'...'` strings, because
`"..."` would look for a variable of that name.

### Configurations and compilers

One run of the script describes every configuration. So `config` (`"debug"`, `"release"`, ...),
`compiler` (`"msvc"`, `"clang-cl"`, `"clang"`, `"gcc"`) and `debug_assertions` are not values that the script
can read, but an `if` on them works inside a target:

```text
executable("app") {
    if config == "release" and compiler != "msvc" { compile_options += ["-fno-plt"] }
    else if config in ["debug", "asan"] { defines += ["CHECKS"] }
}
```

CMake+ turns this into [`[[when]]` blocks](manifest.md#when-blocks). Only the settings that `[[when]]` allows can
differ in this way. A variable, a new target or a `fail()` inside such an `if` is an error (E0904)
rather than a guess. Settings of a configuration itself go into `configs.<name>`.

`os`, `arch`, `windows`, `linux`, `macos`, `ios`, `android`, `apple`, `wasm` and `unix` are
ordinary values and work everywhere. They describe the system you build for: with
[`--platform android-arm64`](platforms.md), `android` is true and `linux` is not. If the script itself chooses
the platform (`toolchain.platform`, or the `target` of its own `platform.<name>`), CMake+ runs it for
this machine first and then again for that system.

### Options

```text
let gui = option("gui", true, "Build the user interface")
let backend = option("backend", "gl", "Renderer", choices = ["gl", "vulkan"])
```

```console
> cmakeplus build -D gui=off -D backend=vulkan
> cmakeplus options
gui=false  (default: true)
    Build the user interface
backend=vulkan  (default: gl)  [gl, vulkan]
    Renderer
> cmakeplus build -D gui=
```

An option has the type of its default. It stays set for later commands until `-D gui=` goes
back to the default, and an unknown name is an error. The values are kept in
`.cmakeplus/options`; `cmakeplus clean --all` forgets them.

### Several files

`include("tools/rules.build")` runs another script as if it stood there, so its functions and
variables can be used afterwards. The path is relative to the file with the `include`; all other
paths are relative to the project folder. A file runs once, however often it is included.

In a [workspace](manifest.md#workspace), each member folder can have its own `cmakeplus.build` or
`cmakeplus.toml`. A member does not see the variables of the root; share functions with `include`.

## Built-in functions

| Function | Result |
|---|---|
| `project(name, ...)` | Sets `[project]` |
| `executable(name, ...)`, `static_library`, `shared_library`, `object_library`, `test` | A new target |
| `target(name)` | A target that already exists |
| `option(name, default, help, choices = [...])` | The value of an option |
| `include(file)` | Runs another script |
| `print(value, ...)`, `warn(value, ...)` | Shows a message |
| `fail(message)` | Stops with an error |
| `glob(pattern, ...)` | The matching files, sorted; the patterns are those of `sources` |
| `exists(path)` | Whether a file or folder exists |
| `read(file)`, `read_toml(file)` | The text of a file; the tables of a TOML file as dicts |
| `env(name, default)` | An environment variable (`null` if there is neither) |
| `run([program, argument, ...], default = value)` | The output of a program. If the program fails, the default, or an error if there is none. |
| `len(x)`, `keys(dict)`, `get(dict, key, default)` | Size, keys, and a key that may be missing |
| `range(count)`, `range(first, end)` | A list of numbers, without `end` |
| `sort(list)`, `unique(list)`, `join(list, separator)`, `split(string, separator)` | |
| `str(x)`, `int(string)`, `upper`, `lower`, `trim`, `replace(string, old, new)` | |
| `starts_with(string, prefix)`, `ends_with(string, suffix)` | `in` finds text anywhere: `"x" in name` |
| `file_name(path)`, `stem(path)`, `dir_name(path)` | `a.cpp`, `a` and `src` for `src/a.cpp` |
| `compare_versions(a, b)` | -1, 0 or 1 |

CMake+ compares what the script made, so a changed file, variable or program output takes effect
with the next build without being declared anywhere. The other side of that is that `run` starts its program with
every command. It suits something quick, such as `run(["git", "rev-parse", "--short", "HEAD"], default = "unknown")`.
A program that takes long, or that writes files, belongs in a
[generate step](manifest.md#generated-sources-targetnamegenerate), which runs only when its inputs change.

## Coming from CMake

| CMake | Script |
|---|---|
| `set(FILES a.cpp b.cpp)`, `list(APPEND FILES c.cpp)` | `let files = ["a.cpp", "b.cpp"]`, `files += ["c.cpp"]` |
| `foreach(m IN LISTS MODULES) ... endforeach()` | `for m in modules { ... }` |
| `function(add_module name) ... endfunction()` | `fn add_module(name) { ... }` |
| `cmake_parse_arguments` | Named arguments: `add_module("a", deps = ["b"])` |
| `option(GUI "help" ON)`, `cmake -DGUI=OFF` | `let gui = option("gui", true, "help")`, `cmakeplus build -D gui=off` |
| `if(WIN32)`, `if(MSVC)` | `if windows`, `if compiler == "msvc"` inside a target |
| `$<$<CONFIG:Release>:FAST>` | `if config == "release" { defines += ["FAST"] }` |
| `execute_process(COMMAND git ... OUTPUT_VARIABLE v)` | `let v = run(["git", ...])` |
| `include(rules.cmake)` | `include("rules.build")` |
| `file(GLOB ... CONFIGURE_DEPENDS ...)` | `glob("...")`; new files are always noticed |
| `message(STATUS ...)`, `message(FATAL_ERROR ...)` | `print(...)`, `fail(...)` |
| `set_target_properties`, `target_*(... PUBLIC ...)` | Keys in the target's block, `public.<key>` |

A misspelled name is an error with its line and a "did you mean", where CMake would go on with an empty
string.
