# Libraries from elsewhere

For Conan and NuGet, see [their own page](dependencies-conan-nuget.md). These are the other places besides vcpkg.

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
