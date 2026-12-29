# Environment variables

Variables that change what Kestrel does for one shell or one computer.

## Environment variables

| Variable | Meaning |
|---|---|
| `KESTREL_TOOLCHAIN` | Compiler families to try, e.g. `clang-cl` (overrides `[toolchain] prefer`; default `kestrel-clang,gcc,clang` on Linux, `kestrel-clang,msvc,gcc,clang` on Windows, `clang,gcc` on macOS) |
| `KESTREL_PLATFORM` | The [system to build for](platforms.md) without `--platform` |
| `ANDROID_NDK_HOME`, `EMSDK`, `WASI_SDK_PATH` | Where the compilers for Android and WebAssembly are |
| `KESTREL_CLANG_DIR` | Where Kestrel Clang is installed (default `~/.local/share/kestrel/clang/<version>`, on Windows `%LOCALAPPDATA%\kestrel\clang\<version>`) |
| `KESTREL_CLANG_AUTO_INSTALL` | `1`: install Kestrel Clang without asking when a build would use it |
| `KESTREL_LINKER` | GCC/Clang on Linux: `auto`, `mold`, `lld`, `gold`, `bfd` or `wild` (overrides `[toolchain] linker`) |
| `KESTREL_TOKEN_CUTOFF` | `0` turns off skipping compiles after comment-only edits |
| `KESTREL_NINJA` | The Ninja to use when none sits next to kestrel |
| `KESTREL_CACHE_MODE` | `read-only` or `read-write` for a `[cache] remote` (default: write on CI only) |
| `KESTREL_CACHE_DIR` | Folder of Kestrel's own cache (default: the user cache folder) |
| `KESTREL_CACHE_MAX_SIZE` | Its quota, e.g. `20G` (default `10G`) |
| `KESTREL_CACHE_VERIFY` | Share of cache hits to rebuild and compare (default `0.01`, remote hits `0.05`; `0` turns it off) |
| `KESTREL_CACHE_TOKEN` | Bearer token for an http(s) remote of the `kestrel` backend |
| `VCPKG_ROOT` | vcpkg folder, unless `[vcpkg] root` is set |
| `CI`, `TF_BUILD`, `JENKINS_URL` | Mark a CI machine, which writes to a shared cache in `mode = "auto"` |
