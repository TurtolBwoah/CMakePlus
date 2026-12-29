# Dependencies with vcpkg

Windhover gets third-party libraries from [vcpkg](https://vcpkg.io). You name the packages in
the manifest; Windhover writes `vcpkg.json` and a triplet that matches your compiler and C
runtime, runs `vcpkg install` when something changed, and reads each package's include
folders, defines and libraries for you. You never write `find_package`.

## Setup

1. Install vcpkg (`git clone https://github.com/microsoft/vcpkg` and run its bootstrap
   script) and set `VCPKG_ROOT` to its folder, or set `[vcpkg] root`. Without either,
   Windhover also looks for the copy that comes with Visual Studio and for `vcpkg` on `PATH`.
2. CMake must be on `PATH`: vcpkg's ports describe their libraries in CMake files, and
   Windhover reads them through one CMake run per set of packages (cached until the packages
   change).

## Using a package

```toml
[dependencies]
fmt = "*"
spdlog = "*"

[target.app]
type = "executable"
sources = ["src/*.cpp"]
packages = ["fmt", "spdlog"]
```

`wind build` installs the packages into `out/vcpkg_installed/` the first time, then
builds. Later builds skip vcpkg entirely until `[dependencies]`, the triplet or the compiler
changes.

`wind deps` shows what each package contributes:

```console
> wind deps
fmt (port fmt, via usage block 1)
  targets:  fmt::fmt
  debug:
    include  out/vcpkg_installed/x64-windows-static-md-.../include
    link     out/vcpkg_installed/x64-windows-static-md-.../debug/lib/fmtd.lib
  release:
    include  out/vcpkg_installed/x64-windows-static-md-.../include
    link     out/vcpkg_installed/x64-windows-static-md-.../lib/fmt.lib
```

### Referring to a package

| Reference | Meaning |
|---|---|
| `"fmt"` | Every CMake target the port defines |
| `"fmt::fmt"` or `"boost::filesystem"` | One target: the part after `::` selects the CMake target of that name |
| `"pkg:fmt"` | The package `fmt`, when a local target has the same name |

Use `packages` for packages used inside the target, and `public_packages` when the target's
own headers include the package's headers, so that dependents get its include folders too.

## Versions and features

```toml
[dependencies]
fmt = ">=11.0.2"
curl = { version = "*", features = ["ssl", "http2"], default_features = false }
```

vcpkg needs a version that exists in its version database: write `">=11.0.2"`, not `">=11"`.
To pin the whole registry, set the baseline commit:

```toml
[vcpkg]
baseline = "f7423ee180c4b7f40d43402c2feb3859161ef625"
```

Other dependency keys:

| Key | Meaning |
|---|---|
| `targets = ["CURL::libcurl"]` | Use only these CMake targets of the package |
| `platform = "windows"` | Only install and use the package where this cfg condition holds |
| `release_in_debug = true` | Use the package's release build in debug configurations (faster debug builds of heavy libraries) |

## Static or DLL packages

Packages are static libraries by default. For DLLs:

```toml
[vcpkg]
linkage = "dynamic"
```

On Windows, Windhover copies the DLLs each program needs next to it after linking (it reads
the program's import table, so only the DLLs actually used are copied). Packages built for
a different C runtime than the configuration (`/MD` against `/MDd`, say) are reported
before linking instead of failing with LNK2038.

## Writing `vcpkg.json` yourself

If the project already has a `vcpkg.json` that other tools use, keep it:

```toml
[vcpkg]
manifest = "user"
```

Windhover then reads `vcpkg.json` instead of writing it. Every package that a target uses
must still be in `[dependencies]` (E0204), and every entry of `[dependencies]` must be listed
in `vcpkg.json` (E3102). Versions and features come from `vcpkg.json`; `[dependencies]` can
then just say `fmt = "*"`.

## Prebuilt libraries without vcpkg

A library that comes as headers and `.lib` files can be described by hand. vcpkg is not used for it and need not be installed:

```toml
[dependencies.sdk]
prebuilt = { includes = ["third_party/sdk/include"], defines = ["SDK_STATIC"], libs = { debug = ["third_party/sdk/lib/sdkd.lib"], release = ["third_party/sdk/lib/sdk.lib"] } }

[target.app]
type = "executable"
sources = ["src/*.cpp"]
packages = ["sdk"]
```

The paths are relative to the manifest. When a library file changes, the programs that use it are linked again.

## Libraries installed on the system

On Linux and macOS, a library from the system's package manager is described by its pkg-config
module, so no vcpkg is needed:

```toml
[dependencies]
freetype = { pkg_config = ["freetype2"] }
# Headers only: SDL opens these libraries itself when it runs.
x11 = { pkg_config = ["x11", "xext", "xcursor"], link = false }

[target.app]
type = "executable"
sources = ["src/*.cpp"]
packages = ["freetype", "x11"]
```

Windhover asks the `pkg-config` program for the flags (`PKG_CONFIG` names another one, and
`PKG_CONFIG_PATH` adds folders with `.pc` files), so it must be installed.
For builds for [another system](platforms.md#packages), only that system's modules are used.

## Binary caching

vcpkg caches built packages on its own (in the user's vcpkg cache folder by default). To share
them across machines, set `binary_sources` with vcpkg's syntax:

```toml
[vcpkg]
binary_sources = ["clear", "files,//server/vcpkg-cache,readwrite"]
```

## Configuration in workspaces

`[dependencies]` and `[vcpkg]` belong in the workspace root. Members use the packages with
`packages = [...]` on their targets.
