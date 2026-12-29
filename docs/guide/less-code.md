# Compiling less code

Ways to give the compiler less work in a full build: fewer repeated headers, templates and
functions, and simpler machine code for debug builds.

## Unity builds

A unity build compiles several source files as one, so shared headers are parsed once per
chunk. Turn it on per configuration, typically for release or CI builds:

```toml
[configs.release]
unity = { enabled = true }
```

It pays off in projects with large headers of their own. RocksDB's release build went from 100 s to
42 s on 4 cores; for abseil, leveldb and yaml-cpp, where `std_pch` already saves most of the parsing, it changed little.

- Chunks have about 16 files, or 4 to 8 in projects with fewer than 128 source files, so that every core
  has work. `batch = 16` sets the number yourself.
- Targets that compile the same sources with the same settings share the chunks.
- Chunks are stable: adding a file changes about one chunk, not all of them.
- A file you edit leaves its chunk and compiles on its own until it is committed, so editing
  stays fast.
- Files that clash with others (static functions with the same name in two files, or a chunk that
  needs a symbol the program lacks) are found during the build: Windhover takes them out of their chunk,
  finishes the build and names them. It remembers them in `out/<config>/unity-unsafe.txt` until
  `wind clean`. List them in `unity_exclude = ["src/legacy/*.cpp"]`, and a new checkout
  does not have to find them again.
- What still compiles but means something else is not noticed, such as a macro or a
  `using namespace` that reaches the next file. Run your tests on the unity build.
  `wind check --unity` also finds missing includes that another file hides.
- `compile_commands.json` still lists every file, so editors are unaffected.

## Shared template instantiations

Every source file that uses `Matrix<float>` compiles its member functions again, and the linker
throws all copies but one away. After a `--time-trace` build, `wind templates` lists the
instantiations that several files repeat, and `wind templates <target> --apply` moves a
target's into one source file:

```cpp
// matrix.hpp, before the include guard ends
extern template class geo::Matrix<float>;

// geo_templates.cpp
#include "../include/geo/matrix.hpp"

template class geo::Matrix<float>;
```

It helps most with your own templates whose functions are long and defined outside the class,
and with function templates. It does little for small standard library types such as
`std::vector<Point>`: functions defined inside a class are inline, so every file still
instantiates them and only their code generation is saved. That is why `--apply` measures
first and changes nothing when the saving is under 1%.

Things to know:

- With clang-cl, the default on Windows, only class templates are found, not function templates.
- Changing one of the edited headers still rebuilds everything that includes it, as before.
- In optimized builds the compiler can no longer inline the shared functions that are not
  inline into other files. If a small function is on a hot path, mark it `inline`.
- Build your other configurations and platforms afterwards. Explicit instantiation compiles
  every member of a class, and another compiler or standard library can reject one.
- To undo it, delete `<target>_templates.cpp`, the `extern template` lines and, if it was
  added, the file's entry in the manifest.

## One copy per function

Without optimization, a compiler writes a copy of every inline function and template instantiation
into each object file that uses it. Windhover Clang on Linux can
leave the extra copies out. Run this once for your debug configuration, and commit the file it
writes:

```console
> wind templates --share
wrote shared-functions.debug.txt: 4954 functions are now compiled once for all files that use them; the object files went from 55.6 to 34.9 MB
```

Clean debug builds then take less time (4 cores, Windhover Clang): protobuf 6.9 instead of 7.9
seconds, Apache Arrow 39 instead of 45, Windhover itself 24 instead of 29. It helps when a library or
program has many files that use the same templates; abseil, which is many libraries of a few files,
gained nothing.

Things to know:

- It works on Linux with Windhover Clang and without optimization, unity builds or C++20 modules. Other compilers
  ignore the file.
- The functions of a static library are shared among its own files, those of a program or a shared
  library among everything that is always linked into it.
- When an edit removes the use that made a file compile a function for the others, the build
  notices and compiles the files that need it again. Each time, a bit less is shared, so run
  `wind templates --share` again now and then.
- To undo it, delete `shared-functions.<config>.txt`.

## Sources used by several targets

Nothing to configure. When targets compile the same source with the same settings, such as a `test_main.cpp` in every test
program, Windhover compiles it once and links the object into each. Different `defines`, `includes` or options make it
a compile of its own.

## Fast code generation

Windhover Clang on Linux ships [TPDE](https://github.com/tpde2/tpde), which turns unoptimized code into machine code
much faster than LLVM does. It writes no debug information, so it suits a configuration for
building and running tests:

```toml
[configs.fast]
inherits = "debug"
debug_info = "none"
codegen = "fast"
```

| Clean build, 4 cores | `standard` | `fast` |
|---|---|---|
| Arrow | 38.9 s | 27.3 s |
| Windhover | 20.2 s | 17.5 s |
| protobuf | 5.7 s | 4.9 s |

Files that TPDE cannot handle, such as those with inline assembly or vector instructions, are compiled the usual way.
Other compilers ignore the setting; `wind doctor` tells whether yours has the "fast code generator".
