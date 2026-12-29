# Conan and NuGet

Plain `wind add fmt` uses [vcpkg](dependencies.md). To take a library from somewhere else, put the place in front of
its name:

```console
> wind add conan:spdlog
> wind add nuget:Microsoft.Web.WebView2
```

Both write the newest version into `windhover.toml`. For another one, add it: `wind add conan:spdlog/1.15.3`. A project can
mix all of them, but take each library from one place only.

## Conan

[Conan](https://conan.io/center) has to be installed, version 2: `pipx install conan`.

```toml
[dependencies]
spdlog = { conan = "spdlog/1.15.3" }
zlib = { conan = "zlib/1.3.1", options = ["shared=True"] }

[target.app]
type = "executable"
sources = ["src/*.cpp"]
packages = ["spdlog", "zlib"]
```

- `conan` is a package and its version, written as in a `conanfile.txt`. Ranges such as `"zlib/[>=1.3 <2]"` work.
- `options` are the package's own options, listed on its page.
- `"boost::filesystem"` in `packages` uses one part of a package, by the name that Conan or CMake gives it.

Windhover installs a debug and a release build of each library. Conan's server mostly has release builds, so the first
debug build can take a while: Conan compiles what is missing.

On Windows, the libraries match your Visual Studio version and C runtime. On Linux and macOS, Conan's default profile
decides which compiler builds them; `conan profile show` prints it. Building for
[another system](platforms.md#packages) with `--platform` does not work with Conan yet.

## NuGet

NuGet is mostly for .NET, but Microsoft publishes some Windows libraries for C++ there, such as WebView2 and WIL. You
don't need to install anything: Windhover downloads the packages itself.

```toml
[dependencies]
webview2 = { nuget = "Microsoft.Web.WebView2/1.0.4443.33", platform = "windows" }
```

`platform = "windows"` is for projects that also build elsewhere, since these packages work only on Windows, with
Visual Studio 2022 (17.8 or later) or clang-cl. Windhover reads the include folders, libraries and DLLs from the package's
settings for Visual Studio. Packages that run their own build steps, such as C++/WinRT, are not supported.
