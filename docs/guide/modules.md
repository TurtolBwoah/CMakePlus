# Modules

Windhover builds C++20 modules and `import std` without extra setup.

## `import std`

With C++23, sources can replace standard includes with `import std;`:

```toml
[project]
cxx_std = "c++23"

[target.game]
import_std = true
```

Windhover builds the standard library module once per set of compile settings and shares it
between targets. It works with:

- MSVC (Visual Studio 2022 17.5 or later), and clang-cl 20 or later (Visual Studio 2022 ships 19);
- GCC 15 or later, and Clang with the standard library of GCC 15 or later;
- Clang with libc++ 17 or later (`"-stdlib=libc++"` in `compile_options` and `link_options`).

`std.compat` is not provided.

## C++20 modules

Module files are sources like any other. List them, and Windhover works out the order:

```toml
[target.math]
type = "static"
sources = ["math/*.cppm", "math/*.cpp"]

[target.app]
type = "executable"
sources = ["src/*.cpp"]
deps = ["math"]  # its sources can `import` the modules of math
```

- Interfaces and partitions go in files ending in `.cppm`, `.ixx`, `.ccm`, `.cxxm`, `.c++m`,
  `.mpp` or `.mxx`. A target takes part in modules when it has such a file, or depends on a
  target that has.
- A source can import the modules of its own target and of every target it depends on,
  directly or not. Module names must be unique within a target (E0427).
- Windhover reads the `import` and `module` lines itself while it plans, so there are no scanning
  steps. It does not evaluate `#if`: an import in any branch counts.
- After a comment edit in an interface nothing is compiled with GCC, Windhover Clang and other
  Clangs from version 21 on. With MSVC and older clang-cl the files that import it are compiled
  again.
- Xcode's Clang has no C++20 modules (E0428). On a Mac, `brew install llvm` and set `CXX` to its `clang++`.
- It works with GCC 14 or later (a newer one when modules include large standard headers such as
  `<format>`, which GCC 14 can fail on), Clang 16 or later (17 for the comment edits), clang-cl 19 or
  later, and MSVC.

Sources that declare or import a module don't use precompiled headers and stay out of unity
chunks. Header units (`import <vector>;`) and modules in sources that a `generate` step writes
are not supported.
