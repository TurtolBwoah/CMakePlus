# Release builds

Settings that make release builds faster, or the programs that come out of them.

## Link-time optimization

`lto` lets the compiler inline and optimize across source files and your own static libraries,
at the cost of slower links:

```toml
[configs.release]
lto = "thin"
```

`"thin"` is Clang's ThinLTO: it uses every core and, when linking with lld, keeps results in
`out/<config>/lto-cache`, so after an edit only the affected files are optimized again. `"full"`
optimizes the program as one unit, which is slower. GCC and MSVC (`/GL` and `/LTCG`) have one
mode and use it for both values. Two programs link at once when the machine has at least
3.5 GiB of memory per core. With Clang's `"full"`, which uses little more than one core per program,
one links per core as long as each has 3.5 GiB.

Every program optimizes the libraries it links again, and most projects have more test programs than others.
So with GCC, and Clang 18 or later with lld, on Linux and other ELF systems, test programs are linked without
LTO. A source that both they and other programs use is still compiled once, into an object that holds code
for both. Windhover's own release build with `lto = "thin"` takes 70 s instead of 102 s this way (4 cores), and re2's 6.6 s instead of 10.5 s. The tests then
run the same sources, but not the exact machine code of the programs you ship: `lto_tests = true` links them with
LTO too, for example in a configuration for a last check before a release.

The linker must understand the compiler's LTO format. Windhover tests that on Linux and picks one
that does. Clang needs the lld (or LLVM linker plugin) of its own LLVM version, and clang-cl needs
lld-link; Windhover Clang includes both. If there is none, Windhover warns and builds without LTO. Split debug
information becomes `"embedded"` with LTO, because the link writes the code.

## Debug information in release builds

Release builds contain line numbers and function names only (`debug_info = "lines"`), which is
enough for stack traces and profilers. Debuggers then show no variables. With Windhover Clang on
Windows this compiles Windhover's own code about 20% faster than full debug information does. To get
the variables back, or to leave debug information out completely:

```toml
[configs.release]
debug_info = "embedded"  # or "none"
```

MSVC has no such mode: there `lines` means full debug information, which costs it only about 5%.

## Optimizing what runs

Most code of a program never runs in normal use, but an optimized build spends as much time on it as on the
rest. With a profile, Clang optimizes what runs often better than before, and compiles functions
that never ran without optimization. Make the profile with a typical run of your program:

```text
wind pgo -- out/release/bin/protoc --cpp_out=gen all.proto
```

A clean release build of protobuf then takes 12.0 instead of 14.0 seconds (4 cores, Clang 23), and
`protoc` itself runs 8 to 11% faster.

Things to know:

- **Code that the command did not run is slow**, about as slow as in a debug build. Make the command use every
  part of the program whose speed matters; it can be a script that runs several programs.
- It needs Clang (not clang-cl) with its profile runtime and `llvm-profdata`: on Debian and Ubuntu the packages
  `libclang-rt-<version>-dev` and `llvm-<version>`.
  Other compilers ignore the file.
- After an edit, changed and new functions are optimized as without a profile. Run `wind pgo`
  again now and then.
- Before Clang 19, functions that never ran are optimized all the same.
- An older Clang than the one that made the profile may not read it.
- Commit `profile.<config>.profdata` to use it everywhere, or delete it to stop.
