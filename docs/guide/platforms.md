# Other systems and compilers

Windhover runs on Windows, Linux and macOS, and builds for many more systems. Name one with
`--platform`:

```console
> wind --platform android-arm64 build
> wind --platform ios-simulator test
> wind -p emscripten build -c release
```

The project needs no changes: Windhover finds the compiler and the SDK by itself. The outputs go to
`out/<platform>/<config>/`, so builds for several systems stay next to each other. Without
`--platform`, Windhover builds for the machine it runs on.

## Systems

| Platform | Needs | Tests run in |
|---|---|---|
| `android-arm64`, `android-arm`, `android-x86_64`, `android-x86`, `android-riscv64` | The Android NDK: `ANDROID_NDK_HOME`, or the newest one that Android Studio installed | The connected device or emulator (`adb`) |
| `ios`, `ios-simulator` | A Mac with Xcode | The booted simulator |
| `tvos`, `watchos`, `visionos`, each also with `-simulator` | A Mac with Xcode | The booted simulator |
| `macos-arm64`, `macos-x86_64` | A Mac with the command line tools | This Mac (`x86_64` on Apple silicon through Rosetta) |
| `linux-arm64`, `linux-arm`, `linux-x86_64`, `linux-x86`, `linux-riscv64`, `linux-ppc64le`, `linux-s390x`, ... | A GCC for that processor, such as Debian's `g++-aarch64-linux-gnu`, or Clang with its libraries | `qemu-user` |
| `windows-x86_64`, `windows-x86`, `windows-arm64` | MinGW-w64 (`x86_64-w64-mingw32-g++`) | Wine |
| `emscripten` | The Emscripten SDK: `EMSDK`, or `em++` on `PATH` | Node.js |
| `wasi` | The WASI SDK: `WASI_SDK_PATH` | `wasmtime` |
| `freebsd-x86_64`, `openbsd-x86_64`, `netbsd-x86_64` | Clang and a sysroot | |

A name without a processor means the usual one: `android` is `android-arm64`, `ios` is
`ios-arm64`. A target triple works too, for example `riscv64-linux-gnu` or `arm-none-eabi`.

On Windows, Windhover builds with MSVC or Windhover Clang unless you name a platform.
`--platform windows-x86_64` builds with MinGW on Linux and macOS.

`wind test` starts tests in the program named in the last column. If it is not installed,
the tests are built and `wind test` stops with E3012. An Android test runs in a temporary folder on the
device. The program and the shared libraries next to it are copied there, but its data files
and environment variables are not.

## Settings: `[platform.<name>]`

A table in the root manifest changes how a system is built, or adds one that Windhover does not know:

```toml
[platform.android-arm64]
min_version = "26"

[platform.board]
target = "aarch64-linux-gnu"
cxx = "aarch64-linux-gnu-g++"
sysroot = "sysroots/board"
flags = ["-mcpu=cortex-a72"]
runner = ["ssh-run.sh", "board.local"]
```

| Key | Type | Meaning |
|---|---|---|
| `target` | string | Target triple |
| `cc`, `cxx` | string | The C and C++ compilers: names on `PATH`, or paths |
| `sysroot` | string | Folder with the system's headers and libraries |
| `min_version` | string | The oldest system the programs run on: an API level on Android, a version on Apple systems |
| `flags` | list | Options for every compile and link |
| `link_options` | list | Options for every link |
| `runner` | list | The command that starts tests; the program and its arguments are appended |

Without `min_version`, programs run on Android 7.0 (API 24; 35 for riscv64), macOS 13.3, iOS and tvOS 16.3,
watchOS 9.3 and visionOS 1.0 or newer. The Apple versions are the first ones whose C++ library has
`std::format`.

To make a system the default for a project, set `[toolchain] platform = "android-arm64"`. The
environment variable `WINDHOVER_PLATFORM` does the same for one shell or CI job, and
`--platform` overrides both. `--platform native` means this machine.

## Settings per system in a target

`[[when]]` conditions see the system that is built for:

```toml
[[target.app.when]]
cfg = "android"
link_libraries = ["log", "android"]

[[target.app.when]]
cfg = "apple"
sources = ["src/apple/*.mm"]
link_libraries = ["Foundation.framework"]
```

An item that ends in `.framework` links an Apple framework. The [manifest reference](manifest-targets.md#when-blocks) lists all conditions.

## What differs between systems

- **Generators** (`host_tool = true`) are built for this machine first, in `out/<config>/`, and
  then run as in any other build. The whole project must therefore load for this machine too:
  put files, packages and libraries that exist only for the other system in a `[[when]]` block.
- **Shared libraries** become static ones for WebAssembly and for systems without an operating
  system, as in CMake.
- **Android** programs contain the C++ library (`-static-libstdc++`).
- **MinGW** programs contain GCC's own libraries when the configuration's `runtime` is `"static"`.
  Otherwise the DLLs of the compiler that a program needs are copied next to it.
- **WebAssembly**: `emscripten` supports C++ exceptions; `wasi` has none, so its code is compiled
  with `-fno-exceptions`.
- **iOS and its relatives**: Windhover makes programs and libraries, not signed `.app` bundles. Android
  builds make programs and `.so` files, not APKs.

## Packages

vcpkg packages are built for the same system with the same compiler and settings, into
`out/<platform>/vcpkg_installed/`. Not every port supports every system; vcpkg says so when it
installs. `pkg_config` dependencies use `<triple>-pkg-config` if it is installed. Otherwise Windhover
points `pkg-config` at the `sysroot`, or at `/usr/lib/<triple>/pkgconfig`, and never at this
machine's libraries.

## Compilers

| `prefer` | Compiler |
|---|---|
| `"windhover-clang"` | Windhover Clang, a tuned build of Clang (Linux and Windows on x86-64) |
| `"gcc"` | GCC |
| `"clang"` | Clang; on a Mac, Xcode's |
| `"msvc"`, `"clang-cl"` | Visual Studio's compiler, and Clang in its place (Windows) |
| `"intel"` | Intel's `icpx` and `icx` (Linux); run oneAPI's `setvars.sh` first. Counts as `clang` in conditions |

Set it with [`[toolchain] prefer`](manifest.md#toolchain), or with `WINDHOVER_TOOLCHAIN` for one build. When building for
another system, `prefer = ["clang"]` picks Clang over GCC where both can do it.
