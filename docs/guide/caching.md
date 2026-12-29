# Build caching

A compile cache stores the results of compiles (and, with Windhover's own cache, archives and
links) by the exact inputs that produced them. A clean build, a branch switch or a second
checkout then restores results instead of compiling again.

Pick one backend in `[cache]`:

| Backend | What it caches | Shared cache | Notes |
|---|---|---|---|
| `"windhover"` | Compiles, precompiled headers, links, archives (not the thin ones of Linux, which are quicker to write than to look up), `cacheable` generate steps | HTTP (bazel-remote protocol) | Built in; no extra program |
| `"sccache"` | Compiles | S3, GCS, Azure Blob, Redis, WebDAV | Needs `sccache` |
| `"ccache"` | Compiles | HTTP, Redis, files | Needs `ccache` |
| `"none"` | Only the precompiled standard headers of [`std_pch`](precompiled-headers.md#only-the-standard-library) | | The default |

## Windhover's own cache

```toml
[cache]
backend = "windhover"
```

That is all. Results are stored in a local folder (the user cache folder, or
`WINDHOVER_CACHE_DIR`), trimmed to 10 GB by default (`WINDHOVER_CACHE_MAX_SIZE=20G` to
change it). After each build windhover prints `cache: N hits, M stored`.

```console
> wind clean && wind build
cache: 212 hits, 0 stored
```

Cached results are put in place before any compiler starts, so a build whose results are all
cached takes a fraction of a second, also from a shared cache. Precompiled headers, the largest
files of a build, stay in the cache until a compile reads them. On disks where files can share
their content (Btrfs, XFS, ReFS and Windows Dev Drives) large results are shared with the cache, not copied.

An optimized Clang compile that has to run again after a header edit runs in two halves. When the
code still means the same after the first half, the second, the optimizer and code generation, is
skipped and the object comes from the cache. The summary counts these as "only half compiled".

How it stays correct:

- Every compile's key covers the compiler, the full command line, the environment, the
  source and every header the compile read. A header that would now be found earlier on the
  include path (a new file that shadows an old one) is noticed.
- Every stored file is checked against its hash when it is restored.
- A small share of hits (1%, 5% for a shared cache) is compiled again and compared. If the
  results differ, that kind of step (for example `cl.exe -> .obj`) is quarantined: it runs
  without the cache until `wind cache clear`. Both copies are kept for a bug report.
- Failed steps are never stored, nor are compiles that use `__DATE__`, `__TIME__` or
  `__TIMESTAMP__`, or whose files changed while they ran.

Tests that declare their [`inputs`](manifest-targets.md#tests-targetnametest) are remembered too: one that
passed with the same program and inputs does not run again, also in another folder or, with a
shared cache, on another computer.

What is not cached: module interfaces with MSVC (`import_std` too), compiles with `/Zi` (Windhover uses `/Z7`, so
this only matters for your own `compile_options`), and incremental MSVC links.
`wind explain --cache` lists every step's policy.

Manage it with `wind cache` (size and quarantined step kinds), `wind cache gc` and
`wind cache clear`.

### A shared team cache

Run an HTTP cache server such as [bazel-remote](https://github.com/buchgr/bazel-remote) and
point the project at it:

```toml
[cache]
backend = "windhover"
remote = "https://cache.example.com/game"
```

- By default (`mode = "auto"`) only CI machines write to it; developers only read. A machine
  counts as CI when `CI`, `TF_BUILD` or `JENKINS_URL` is set. Set `mode = "read-write"` or
  `"read-only"` to change it for everyone, or `WINDHOVER_CACHE_MODE` for one machine.
- A bearer token goes in `WINDHOVER_CACHE_TOKEN`. Credentials in the URL are refused.
- If the server cannot be reached, the build goes on without it and says so in the summary.

With GCC, Clang and MSVC, keys do not depend on where the project is checked out (`portable`, on
by default with a `remote`), so results built by CI fit every developer's checkout. That
includes GCC's precompiled headers. Those of Clang and MSVC name their folder: a checkout makes its own when it
first compiles a file that needs one, and what is compiled with them still comes from the cache. Paths
outside the project (the compiler, system headers, vcpkg packages) must still match, which
they do when CI and developers use the same setup.

With MSVC the debug information in the cache names files relative to the project, and Windhover puts
the checkout's folder in front when it takes an object from there, so that Visual Studio finds the
sources. Every checkout links its own programs. `__FILE__` is relative to the project (`src\app.cpp`), as with
the other compilers. clang-cl has no portable keys yet: there `portable = true` is refused (E3006).

### Let another computer help

```console
> wind build --with me@desk
desk: 84 compiled there, 0 from its cache
cache: 0 hits, 98 stored, 84 done by other computers
```

`--with <host>` (more than once for several, or `WINDHOVER_WITH="desk laptop"` for every build) lends the
cores and the cache of another computer to a build. All it needs is a login over SSH that asks for
no password (a key), the same kind of system, and the same compiler. windhover copies itself there; nothing has to be
installed, no server runs, and nothing stays behind but files in `~/.cache/windhover`. The project needs

```toml
[cache]
backend = "windhover"
portable = true
```

- The other computer gets a copy of the project's files (of up to 8 MB each, without hidden folders and `out`), and
  only what changed the next time. Only use computers that may have your source code.
- What it has built before, by itself or for you, comes from its cache.
- Its results count only if this computer finds the same content in every source and header that went
  into them. Whatever does not match, fails or gets lost is compiled here.
- It is asked only when more files need compiling than this computer has cores.
- Linking, code generation and precompiled headers stay on this computer.
- The first build with a new computer copies the project's files there and may not get faster; later ones send only what changed.
- On Windows both computers need MSVC and the files stay in `%LOCALAPPDATA%\windhover`. The other one also needs
  Windows' own SSH server: Settings > System > Optional features > OpenSSH Server, then start the service "OpenSSH SSH Server".

### One build on several CI machines

`wind build --shard 2/4` compiles the second of four parts and stores the results. Four machines
do one part each, and a last job runs the plain `wind build`, which takes all of it from the cache
and links. With a `remote` that the CI machines write to, nothing else is needed. Without one, pass each
machine's cache folder on:

```yaml
jobs:
  compile:
    strategy: { matrix: { part: [1, 2, 3, 4] } }
    runs-on: ubuntu-24.04
    env: { WINDHOVER_CACHE_DIR: "${{ github.workspace }}/../cache" }
    steps:
      - uses: actions/checkout@v4
      - run: wind build --shard ${{ matrix.part }}/4
      - uses: actions/upload-artifact@v4
        with: { name: "cache-${{ matrix.part }}", path: "${{ env.WINDHOVER_CACHE_DIR }}", compression-level: 0, retention-days: 1 }
  link:
    needs: compile
    runs-on: ubuntu-24.04
    env: { WINDHOVER_CACHE_DIR: "${{ github.workspace }}/../cache" }
    steps:
      - uses: actions/checkout@v4
      - uses: actions/download-artifact@v4
        with: { pattern: "cache-*", path: "${{ env.WINDHOVER_CACHE_DIR }}", merge-multiple: true }
      - run: wind build && wind test
```

Every machine also starts, checks out and makes the precompiled headers it needs, so this pays off
for builds of several minutes. With MSVC the last job compiles some files again (101 of 694 in rocksdb).

## sccache or ccache

```toml
[cache]
backend = "sccache"                    # or "ccache"
program = "tools/sccache.exe"          # optional; otherwise found on PATH
remote = "s3://acme-build-cache/game"  # optional shared cache
```

Windhover runs every compile through the program. `compile_commands.json` still shows the plain
compiler.

`remote` accepts what the program supports:

| Backend | `remote` schemes |
|---|---|
| sccache | `s3://bucket/prefix`, `gs://bucket/prefix`, `azblob://container/prefix`, `redis://` or `rediss://`, `http(s)://` (WebDAV) |
| ccache | `http(s)://`, `redis(s)://`, `file://` |

Credentials stay out of the manifest: sccache reads `AWS_*`, `SCCACHE_REGION`,
`SCCACHE_AZURE_CONNECTION_STRING` and its other variables from your environment as usual.
`mode` works as for the own cache.

Use `sccache --show-stats` or `ccache -s` for hit rates.

## Caching generate steps

With `backend = "windhover"`, a generate step marked `cacheable = true` is cached by its
tool, arguments and declared inputs. Only mark steps whose output depends on nothing else.
