# Your first project

You need Windhover and a C++ compiler. If `wind doctor` prints the name of a compiler, you are ready. If not, start with
[installing](../../install/).

## 1. Make two files

```text
hello/
  windhover.toml
  src/main.cpp
```

`windhover.toml` describes the project:

```toml
format = 1

[project]
name = "hello"
cxx_std = "c++20"

[target.hello]
type = "executable"
sources = ["src/*.cpp"]
```

A *target* is something to build. This one is a program called `hello`, made from every `.cpp` file in `src`.

```cpp
// src/main.cpp
#include <cstdio>

int main() { std::puts("hello from Windhover"); }
```

## 2. Build it

Run this in the `hello` folder:

```console
> wind build
building hello (debug) with MSVC 19.44.35207 (toolset 14.44.35207, Windows SDK 10.0.26100.0)
[1/2] CXX src/main.cpp
[2/2] LINK out/debug/bin/hello.exe
```

## 3. Run it

=== "Windows"

    ```console
    > out\debug\bin\hello.exe
    hello from Windhover
    ```

=== "Linux and macOS"

    ```console
    $ out/debug/bin/hello
    hello from Windhover
    ```

Add more `.cpp` files to `src` whenever you like. The next `wind build` finds them by itself and compiles only what is new or
changed.

## Debug and release

`wind build` makes a debug build, which compiles quickly and works well in a debugger. For the version you give to other people:

```console
> wind build -c release
```

It goes to `out/release/bin/`, next to the debug build, so you can switch between them without building everything again.

## If something goes wrong

Every error has a code, for example `E0101`. `wind explain E0101` says what it means and how to fix it.

Next: [add your own library and tests](library-and-tests.md), or [use a library from vcpkg](dependencies.md).
