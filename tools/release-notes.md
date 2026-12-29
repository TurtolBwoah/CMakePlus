The first release of Windhover, a build tool for C and C++. Describe a project in one `windhover.toml` and run
`wind build`; there is no separate configure step.

- Builds with MSVC, GCC or Clang on Windows, Linux and macOS
- `wind add fmt` adds a library
- Libraries come from vcpkg, Conan or NuGet
- `wind import` writes a `windhover.toml` for a CMake project
- `wind run` and `wind test` build first, then run your program or tests

Install on Linux or an Intel Mac (there is no download for Apple Silicon Macs yet):

```console
curl -fsSL https://raw.githubusercontent.com/TurtolBwoah/Windhover/main/install.sh | sh
```

Install on Windows, in PowerShell:

```console
irm https://raw.githubusercontent.com/TurtolBwoah/Windhover/main/install.ps1 | iex
```

You also need a C++ compiler. Windhover is young, and settings may still change between versions.
