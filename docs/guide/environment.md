# Environment variables

Variables that change what Windhover does for one shell or one computer.

| Variable | Meaning |
|---|---|
| `WINDHOVER_TOOLCHAIN` | Compiler families to try, e.g. `clang-cl` (overrides `[toolchain] prefer`; default `windhover-clang,gcc,clang` on Linux, `windhover-clang,msvc,gcc,clang` on Windows, `clang,gcc` on macOS) |
| `WINDHOVER_PLATFORM` | The [system to build for](platforms.md) without `--platform` |
| `ANDROID_NDK_HOME`, `EMSDK`, `WASI_SDK_PATH` | Where the compilers for Android and WebAssembly are |
| `WINDHOVER_CLANG_DIR` | Where Windhover Clang is installed (default `~/.local/share/windhover/clang/<version>`, on Windows `%LOCALAPPDATA%\windhover\clang\<version>`) |
| `WINDHOVER_CLANG_AUTO_INSTALL` | `1`: install Windhover Clang without asking when a build would use it |
| `WINDHOVER_LINKER` | GCC/Clang on Linux: `auto`, `mold`, `lld`, `gold`, `bfd` or `wild` (overrides `[toolchain] linker`) |
| `WINDHOVER_TOKEN_CUTOFF` | `0` turns off skipping compiles after comment-only edits |
| `WINDHOVER_BACKGROUND` | `0`: do not remake [precompiled headers](small-edits.md#header-edits) in the background after a build |
| `WINDHOVER_WITH` | [Other computers](shared-cache.md#let-another-computer-help) that help with every build, e.g. `desk laptop` |
| `WINDHOVER_NINJA` | The Ninja to use when none sits next to `wind` |
| `WINDHOVER_CACHE_MODE` | `read-only` or `read-write` for a `[cache] remote` (default: write on CI only) |
| `WINDHOVER_CACHE_DIR` | Folder of Windhover's own cache (default: the user cache folder) |
| `WINDHOVER_CACHE_MAX_SIZE` | Its quota, e.g. `20G` (default `10G`) |
| `WINDHOVER_CACHE_VERIFY` | Share of cache hits to rebuild and compare (default `0.01`, remote hits `0.05`; `0` turns it off) |
| `WINDHOVER_CACHE_TOKEN` | Bearer token for an HTTP `remote` of Windhover's own cache |
| `VCPKG_ROOT` | vcpkg folder, unless `[vcpkg] root` is set |
| `CI`, `TF_BUILD`, `JENKINS_URL` | Mark a CI machine, which writes to a shared cache in `mode = "auto"` |
