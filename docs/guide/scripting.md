# Build scripts

This is a whole `windhover.build`:

```text
executable("hello", "src/*.cpp")
```

You can use it in place of a `windhover.toml`, which is a plain list of settings. When a project needs more than that (the same
library described ten times, a target per file, options, values from git), a script
is shorter. A script has variables, functions, loops and
conditions, and it sets the same keys as the [manifest](manifest.md).

```text
project("game", version = "1.4.0", cxx_std = "c++20")

vulkan = option("vulkan", true, "Render with Vulkan")

fn module(name, uses = []) {
    return static_library(name, "src/${name}/*.cpp") {
        public.includes = "include"
        public_deps = uses
    }
}

core = module("core")
audio = module("audio", uses = core)
render = module("render", uses = core) {
    if vulkan { defines += "USE_VULKAN" }
    if windows { link_libraries += "gdi32.lib" }
}

executable("game", "app/*.cpp") {
    deps = [audio, render]
    if config == "release" { defines += "SHIPPING" }
}

for file in glob("tests/*.cpp") {
    test(stem(file), file, deps = core)
}
```

`wind build` finds the script the same way as a `windhover.toml`. There is no separate
configure step: the script runs at the start of every command, which takes a few milliseconds
at most for an ordinary project. If it describes the same project as last time, nothing is
planned or built again. `wind show` prints the result as TOML, which helps to see what a
loop made. `examples/script` in the Windhover repository is a complete project.

A folder can have both files. The script then starts from what the TOML says and can change it.
Keep `windhover.toml` alone while it is enough: it is easier to read, and editors know its keys.

## Targets and settings

`project`, `executable`, `static_library`, `shared_library`, `object_library` and `test` take a name.
For a target, the sources can follow the name. Settings go into the call, into the block after it, or both. Inside
the block, a plain name is a key of the target:

```text
app = executable("app", "app/*.cpp", subsystem = "windows") {
    public.includes = "include"                   # one key of a subtable
    public { defines = "API"; includes += "gen" }       # or several
    generate {                                    # one more generate step each time
        name = "schema"
        tool = "flatc"
        args = ['--cpp', '-o', '${gen_dir}', '${in:schema/monster.fbs}']
        outputs = ["monster_generated.h"]
    }
}
app.defines += "LATER"                            # also after the block
target("app").deps += "core"                      # by name
```

A list with one string in it needs no brackets, so `sources = "a.cpp"` means `sources = ["a.cpp"]`. `deps` and `public_deps` take
the name of a target or the target itself. Without a `project(...)`, the project is named after its folder.

A function that ends with `return static_library(...)` can be followed by a block too. In a
block, `this` is the target, to pass it to a function.

All other tables of the manifest are written with their names:

```text
defaults.warnings = "high"
configs.release.lto = "thin"
configs.asan { inherits = "debug" }
tools.flatc.find = "flatc"
dependencies { fmt = "*"; "nlohmann-json" = "*" }
workspace.members = ["libs/*", "app"]
```

The placeholders of generate steps, such as `${in:...}`, belong in `'...'` strings, because
`"..."` would look for a variable of that name.

## Configurations and compilers

One run of the script describes every configuration. So `config` (`"debug"`, `"release"`, ...),
`compiler` (`"msvc"`, `"clang-cl"`, `"clang"`, `"gcc"`) and `debug_assertions` are not values that the script
can read, but an `if` on them works inside a target:

```text
executable("app") {
    if config == "release" and compiler != "msvc" { compile_options += "-fno-plt" }
    else if config in ["debug", "asan"] { defines += "CHECKS" }
}
```

Windhover turns this into [`[[when]]` blocks](manifest-targets.md#when-blocks). Only the settings that `[[when]]` allows can
differ in this way. A variable, a new target or a `fail()` inside such an `if` is an error (E0904)
rather than a guess. Settings of a configuration itself go into `configs.<name>`.

`os`, `arch`, `windows`, `linux`, `macos`, `ios`, `android`, `apple`, `wasm` and `unix` are
ordinary values and work everywhere. They describe the system you build for: with
[`--platform android-arm64`](platforms.md), `android` is true and `linux` is not. If the script itself chooses
the platform (`toolchain.platform`, or the `target` of its own `platform.<name>`), Windhover runs it for
this machine first and then again for that system.

## Options

```text
gui = option("gui", true, "Build the user interface")
backend = option("backend", "gl", "Renderer", choices = ["gl", "vulkan"])
```

```console
> wind build -D gui=off -D backend=vulkan
> wind options
gui=false  (default: true)
    Build the user interface
backend=vulkan  (default: gl)  [gl, vulkan]
    Renderer
> wind build -D gui=
```

An option has the type of its default. It stays set for later commands until `-D gui=` goes
back to the default, and an unknown name is an error. The values are kept in
`.windhover/options`; `wind clean --all` forgets them.

## Several files

`include("tools/rules.build")` runs another script as if it stood there, so its functions and
variables can be used afterwards. The path is relative to the file with the `include`; all other
paths are relative to the project folder. A file runs once, however often it is included.

In a [workspace](manifest.md#workspace), each member folder can have its own `windhover.build` or
`windhover.toml`. A member does not see the variables of the root; share functions with `include`.

The [script reference](scripting-reference.md) lists the whole language and every built-in function.
