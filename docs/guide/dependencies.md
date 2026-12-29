# Add a library

Windhover gets libraries from [vcpkg](https://vcpkg.io), which has ready recipes for a few thousand of them. One
command adds one:

```console
> wind add fmt
```

It adds `fmt` to `[dependencies]` and to your target's `packages`, and installs it. Then include its headers and run
`wind build`. Name several libraries to add them together. If the project has several programs or libraries, say which
one uses it: `wind add fmt --to app`. If something fails, `windhover.toml` is left as it was.

The same command takes libraries from [Conan and NuGet](dependencies-conan-nuget.md): `wind add conan:fmt`.

A library that is already on your computer or in your repository works too: see
[libraries from elsewhere](dependencies-other.md).

## What it needs

- CMake on `PATH`: vcpkg's ports describe their libraries in CMake files, and Windhover reads them through one CMake
  run per set of packages (cached until the packages change).
- vcpkg. If there is none, `wind add` downloads it once, which needs git. To use your own, set `VCPKG_ROOT` or
  `[vcpkg] root`.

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
