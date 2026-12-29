# Your first project

You need Windhover and a C++ compiler. If `wind doctor` prints the name of a compiler, you are ready. If not, start with
[installing](../../install/).

## 1. Start a project

```console
> wind new hello
> cd hello
```

That makes a folder with two files: `windhover.toml`, which describes the project, and a small program in `src/main.cpp`.
(If you already have source files, run `wind new` in their folder. It only adds the `windhover.toml`.)

```toml
format = 1

[project]
name = "hello"
cxx_std = "c++20"

[target.hello]
type = "executable"
sources = ["src/**/*.cpp"]
```

A *target* is something to build. This one is a program called `hello`, made from every `.cpp` file in `src` and the folders in it.

## 2. Run it

```console
> wind run
building hello (debug) with MSVC 19.44.35207 (toolset 14.44.35207, Windows SDK 10.0.26100.0)
[1/2] CXX src/main.cpp
[2/2] LINK out/debug/bin/hello.exe
Hello from hello!
```

`wind run` builds what changed and starts the program. `wind build` only builds. The program is in `out/debug/bin`.

Add more `.cpp` files to `src` whenever you like. The next build finds them by itself and compiles only what is new or
changed.

## Debug and release

`wind build` makes a debug build, which compiles quickly and works well in a debugger. For the version you give to other people:

```console
> wind build -c release
```

It goes to `out/release/bin/`, next to the debug build, so you can switch between them without building everything again.

## If something goes wrong

Every error has a code, for example `E0101`. `wind explain E0101` says what it means and how to fix it.
See also [common problems](problems.md).

Next: [add your own library and tests](library-and-tests.md), or [use a library from vcpkg](dependencies.md).
