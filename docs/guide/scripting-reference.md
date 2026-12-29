# Script reference

Everything the language of [build scripts](scripting.md) has: values, operators, loops and built-in functions.

A statement ends with its line, or with `;`. Inside `( )` and `[ ]` lines can break anywhere. `#` starts a comment.

## Values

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

## Variables and expressions

```text
files = glob("src/*.cpp")              # a new variable
files += "extra.cpp"                   # change it; -= removes elements
names = [stem(f) for f in files if f != "src/main.cpp"]
flags = windows ? ["/W4"] : ["-Wall"]
first = files[0]                       # files[-1] is the last
limits = { fast = 1, slow = 60 }
t = limits.slow                        # or limits["slow"]
```

Operators, from the weakest: `? :`, `or`, `and`, `not`, then `==` `!=` `<` `<=` `>` `>=` `in` `not in`,
then `+` `-`, then `*` `/` `%`. `+` also joins strings, lists and dicts. A condition must be a
boolean, so test a list with `len(list) > 0`.

## Conditions, loops and functions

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

A function sees the variables around it. A variable that a function creates exists only in the function. One that an `if`
or a loop creates still exists after it.

### When you need `let`

In the block of a target, `name = value` changes a setting of the target. Write `let name = value` to create a variable there. It
works everywhere, and the variable exists only in the block, loop or function that has the `let`.

## Built-in functions

| Function | Result |
|---|---|
| `project(name, ...)` | Sets `[project]`. Without it, the project has the name of its folder. |
| `executable(name, sources, ...)`, `static_library`, `shared_library`, `object_library`, `test` | A new target |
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

Windhover compares what the script made, so a changed file, variable or program output takes effect
with the next build without being declared anywhere. The other side of that is that `run` starts its program with
every command. It suits something quick, such as `run(["git", "rev-parse", "--short", "HEAD"], default = "unknown")`.
A program that takes long, or that writes files, belongs in a
[generate step](manifest-steps.md#generated-sources-targetnamegenerate), which runs only when its inputs change.

## Coming from CMake

| CMake | Script |
|---|---|
| `set(FILES a.cpp b.cpp)`, `list(APPEND FILES c.cpp)` | `files = ["a.cpp", "b.cpp"]`, `files += "c.cpp"` |
| `foreach(m IN LISTS MODULES) ... endforeach()` | `for m in modules { ... }` |
| `function(add_module name) ... endfunction()` | `fn add_module(name) { ... }` |
| `cmake_parse_arguments` | Named arguments: `add_module("a", deps = "b")` |
| `option(GUI "help" ON)`, `cmake -DGUI=OFF` | `gui = option("gui", true, "help")`, `wind build -D gui=off` |
| `if(WIN32)`, `if(MSVC)` | `if windows`, `if compiler == "msvc"` inside a target |
| `$<$<CONFIG:Release>:FAST>` | `if config == "release" { defines += "FAST" }` |
| `execute_process(COMMAND git ... OUTPUT_VARIABLE v)` | `v = run(["git", ...])` |
| `include(rules.cmake)` | `include("rules.build")` |
| `file(GLOB ... CONFIGURE_DEPENDS ...)` | `glob("...")`; new files are always noticed |
| `message(STATUS ...)`, `message(FATAL_ERROR ...)` | `print(...)`, `fail(...)` |
| `set_target_properties`, `target_*(... PUBLIC ...)` | Keys in the target's block, `public.<key>` |

A misspelled name is an error with its line and a "did you mean", where CMake would go on with an empty
string.
