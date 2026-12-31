# Contributing to Windhover

## Building Windhover

You need CMake and a C++23 compiler: Visual Studio 2022 17.10, GCC 14 or Clang 18 with libc++, or newer. Everything else is in
the repository.

On Windows:

```console
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release
```

On Linux and macOS:

```console
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -LE slow
```

`wind` and `ninja` end up in `build/bin/` (`build\bin\Release\` on Windows). Try them on an example:

```console
build/bin/wind -C examples/skeleton build
```

Windhover also builds itself, from the `windhover.toml` in the repository root:

```console
build/bin/wind build -c release   # out/release/bin/wind
build/bin/wind test -c release    # the unit tests
```

`ctest -L slow` checks that: the `wind` that CMake built builds Windhover, the result builds it once more, and the
two binaries must be identical.

## Code

- Format the C++ you changed with `clang-format`; the style is in `.clang-format`.
- Comments say why, not what. Leave out what a C++ developer can see from the code.
- "Doc 7 §7.5" in a comment means section 7.5 of document 7 in `docs/assessment/`, the original plan.
- CI builds with `-DWINDHOVER_WERROR=ON`, so a warning fails it.

## Commits

Make one commit per logical change. Don't combine unrelated work in one large commit.

Write the title as `[PREFIX] Summary`, for example `[FIX] Rebuild after a header is renamed`. Add a description only when
the title is not enough: say what changed and why, and get to the point.

| Prefix | Use for |
|---|---|
| `[FIX]` | A bug fix |
| `[CHORE]` | Work that does not change behaviour: refactoring, build, tooling, formatting |
| `[DOCS]` | Documentation and website only |
| `[MINOR]` | A small feature or addition |
| `[MAJOR]` | A new system or a breaking change |

If a commit fits more than one, use the one for its biggest change.

## Pull requests

- Keep them small and about one thing. Split large work into several pull requests.
- Say what the pull request changes and how you tested it.
- Make sure it builds and the tests pass before you ask for review.
- A new manifest key, command, option or error code also needs a line in the docs, and a test fails without it.

## Docs and website

The guide is the plain Markdown in `docs/guide/`, and reads well on GitHub. The rest of the website is in `website/`, made with [Astro](https://astro.build).
To build both into `site/`:

```console
pip install -r requirements-docs.txt
npm ci --prefix website
python website/build.py
```

It needs Node.js 22.23 or newer. It also checks the links. To see changes to the pages (not the docs) as you save, run `npm run dev` in `website/`. A new guide page needs a line under `nav` in `mkdocs.yml`. A push to `main` publishes the site.

## Making a release

1. Set the new version in `project(windhover VERSION ...)` in `CMakeLists.txt` and in `windhover.toml`, and write what
   changed in `tools/release-notes.md`. Commit that to `main`.
2. In GitHub, open Actions, choose the `release` workflow, press "Run workflow" and tick "publish". It builds and packages
   Windhover for Windows, Linux and macOS, tries the install scripts, and publishes the release with those notes.
   If one system holds a run up, cancel it and run the workflow again with that run's number (from its address) in "run":
   it publishes the packages that were finished. Publishing also updates `bucket/windhover.json`, which Scoop installs from.

Pushing a `v*` tag instead makes a draft release to check first. To package on your own computer,
`python3 tools/package.py --build build [--config Release] --out dist` writes the zip, its `.sha256` and, on Windows,
the scoop and winget manifests; `python3 tools/test_install.py dist` tries the install scripts on it.

## Repository layout

| Path | Content |
|---|---|
| `src/<module>/` | One static library per module, see below |
| `third_party/` | Copies of toml++, BLAKE3, Catch2, Ninja, zstd and Flamegrapher's header |
| `tests/unit/` | Catch2 tests, one executable per module |
| `tests/manifest/format-1/` | Manifest conformance corpus with golden diagnostics |
| `tests/integration/` | End-to-end tests driving the `wind` binary |
| `tests/oracle/` | Random edits, each compared with a clean build |
| `tests/fuzz/` | Fuzz tests of everything that parses a file |
| `examples/` | Example projects |
| `bench/` | [Benchmarks](bench/README.md) |
| `docs/guide/`, `website/` | The docs and the website |
| `docs/design/` | Why things are the way they are: decision records (ADRs) and notes |
| `docs/assessment/` | The original plan |
| `tools/` | Checks for CI, packaging, and the recipe of [Windhover Clang](tools/clang-fork/README.md) |

A build goes through the modules in this order:

| Module | What it does |
|---|---|
| `cli` | The commands |
| `manifest` | Reads `windhover.toml` and `windhover.build` |
| `toolchain` | Finds the compiler and knows its options |
| `pkg` | vcpkg, pkg-config and CMake packages |
| `model` | Works out the settings of every target |
| `graph` | Plans the steps |
| `exec` | Runs them with Ninja, and decides which ones can be skipped |
| `cache` | The build cache |
| `testrun`, `profile`, `export` | Runs tests, reports times, writes files for editors and imports CMake projects |
| `diag`, `platform`, `fp` | Error messages, the operating system, and hashes and paths. All others use them. |

A module may only use modules in a lower layer. The layers are in `tools/layers.toml`, and `tools/check_layering.py`
checks them.
