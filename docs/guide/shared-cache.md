# Sharing builds with your team and CI

When one computer has compiled a file, the others don't have to. There are three ways to do that: a cache server, another
computer that helps over SSH, and splitting a build over several CI machines.

## A shared team cache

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

## Let another computer help

```console
> wind build --with me@desk
desk: 84 compiled there, 0 from its cache
cache: 0 hits, 98 stored, 84 done by other computers
```

`--with <host>` (more than once for several, or `WINDHOVER_WITH="desk laptop"` for every build) lends the
cores and the cache of another computer to a build. All it needs is a login over SSH that asks for
no password (a key), the same kind of system, and the same compiler. Windhover copies itself there; nothing has to be
installed, no server runs, and nothing stays behind but files in `~/.cache/windhover`. The project needs

```toml
[cache]
backend = "windhover"
portable = true
```

- The other computer gets a copy of the project's files (of up to 8 MB each, without hidden folders and `out`), and
  only what changed the next time. Only use computers that may have your source code.
- What it has built before, by itself or for you, comes from its cache.
- A result is used only if this computer finds the same content in every source and header that went
  into them. Whatever does not match, fails or gets lost is compiled here.
- It is asked only when more files need compiling than this computer has cores.
- Linking, code generation and precompiled headers stay on this computer.
- The first build with a new computer copies the project's files there and may not get faster; later ones send only what changed.
- On Windows both computers need MSVC and the files stay in `%LOCALAPPDATA%\windhover`. The other one also needs
  Windows' own SSH server: Settings > System > Optional features > OpenSSH Server, then start the service "OpenSSH SSH Server".

## One build on several CI machines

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
      # Install Windhover here
      - run: wind build --shard ${{ matrix.part }}/4
      - uses: actions/upload-artifact@v4
        with: { name: "cache-${{ matrix.part }}", path: "${{ env.WINDHOVER_CACHE_DIR }}", compression-level: 0, retention-days: 1 }
  link:
    needs: compile
    runs-on: ubuntu-24.04
    env: { WINDHOVER_CACHE_DIR: "${{ github.workspace }}/../cache" }
    steps:
      - uses: actions/checkout@v4
      # Install Windhover here
      - uses: actions/download-artifact@v4
        with: { pattern: "cache-*", path: "${{ env.WINDHOVER_CACHE_DIR }}", merge-multiple: true }
      - run: wind build && wind test
```

The step that installs Windhover is on the page about [CI](ci.md).

Every machine also starts, checks out and makes the precompiled headers it needs, so this pays off
for builds of several minutes. With MSVC the last job compiles some files again (101 of 694 in rocksdb).
