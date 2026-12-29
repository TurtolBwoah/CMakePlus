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
change it). After each build Windhover prints `cache: N hits, M stored`.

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
