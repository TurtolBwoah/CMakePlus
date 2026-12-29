# Compiling less code

Ways to give the compiler less work in a full build: larger units, shared templates and simpler
unoptimized code.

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
  needs a symbol the program lacks) are found during the build: Kestrel takes them out of their chunk,
  finishes the build and names them. It remembers them in `out/<config>/unity-unsafe.txt` until
  `kestrel clean`. List them in `unity_exclude = ["src/legacy/*.cpp"]`, and a new checkout
  does not have to find them again.
- What still compiles but means something else is not noticed, such as a macro or a
  `using namespace` that reaches the next file. Run your tests on the unity build.
  `kestrel check --unity` also finds missing includes that another file hides.
- `compile_commands.json` still lists every file, so editors are unaffected.

## Shared template instantiations

Every source file that uses `Matrix<float>` compiles its member functions again, and the linker
throws all copies but one away. After a `--time-trace` build, `kestrel templates` lists the
instantiations that several files repeat, and `kestrel templates <target> --apply` moves a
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

## Fast code generation

Kestrel Clang on Linux ships [TPDE](https://github.com/tpde2/tpde), which turns unoptimized code into machine code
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
| Kestrel | 20.2 s | 17.5 s |
| protobuf | 5.7 s | 4.9 s |

Files that TPDE cannot handle, such as those with inline assembly or vector instructions, are compiled the usual way.
Other compilers ignore the setting; `kestrel doctor` tells whether yours has the "fast code generator".
