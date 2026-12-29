# Common problems

If Windhover printed a code such as `E0101`, start with `wind explain E0101`. If a compiler or linker printed the error, the
file and the message are the same as in any other build tool.

## The terminal doesn't know `wind`

Open a new terminal: the old one still has the old `PATH`. If that doesn't help, add this folder to your `PATH`:

- Windows: `%LOCALAPPDATA%\Programs\Windhover\bin`
- Linux and macOS: `~/.windhover/bin`

## No compiler found (E3001)

- **Windows:** install [Visual Studio](https://visualstudio.microsoft.com/downloads/) with "Desktop development with C++". You don't
  need a special command prompt; Windhover finds it.
- **Debian and Ubuntu:** `sudo apt install g++-14`. Windhover looks for `g++` and `clang++`, so tell it about a name with a number:
  `export CC=gcc-14 CXX=g++-14`.
- **macOS:** `xcode-select --install`.

`wind doctor` shows what it found.

## It uses the wrong compiler

Choose one for a single build:

```console
> WINDHOVER_TOOLCHAIN=clang wind build
```

In PowerShell, run `$env:WINDHOVER_TOOLCHAIN = "msvc"` first. To choose for the whole project, set
[`[toolchain] prefer`](manifest.md#toolchain).

## A header is not found

- One of your own: add its folder to `includes`, or to `public.includes` if other targets need it too.
- One from another target: add that target to `deps`.
- One from a library: the target needs it in `packages`. `wind add fmt --to app` does that. `wind deps` lists the include folders of
  each library.

## Undefined reference, or LNK2019

The linker can't find a function that your code calls.

- It is in one of your files: check that `sources` matches the file. `wind explain src/that_file.cpp` says whether it is part of the build.
- It is in another target: add that target to `deps`.
- It belongs to the system: add the library to `link_libraries`, such as `"user32.lib"` on Windows.

## Code compiles elsewhere but not here

- **A name clashes with the standard library.** If `std_pch` is on, [turn it off for that target](precompiled-headers.md#if-a-target-stops-compiling).
- **MSVC complains about old code.** Windhover asks it to follow the C++ standard strictly. Set `conformance = false` in
  [`[defaults]`](manifest.md#defaults).

## Builds are slow on Windows

`wind doctor` says whether Defender's real-time scanning is on and whether the project is on a
[Dev Drive](https://learn.microsoft.com/windows/dev-drive/), where scanning costs much less. For everything else, see [faster builds](faster-builds.md).

## Something else

Try `wind clean` and build again. If that helps, a build went wrong that shouldn't have, and we want to know.
[Open an issue](https://github.com/TurtolBwoah/Windhover/issues) with the error and the output of `wind doctor`.
