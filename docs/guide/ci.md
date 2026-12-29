# Use it in CI

This workflow for GitHub Actions builds and tests a project on Linux and Windows. Save it as `.github/workflows/build.yml`:

```yaml
name: build
on: [push, pull_request]

jobs:
  build:
    strategy:
      matrix:
        os: [ubuntu-24.04, windows-2025]
    runs-on: ${{ matrix.os }}
    steps:
      - uses: actions/checkout@v4
      - name: Install Windhover
        shell: bash
        env:
          VERSION: 0.1.0
        run: |
          name=windhover-$VERSION-${{ runner.os == 'Windows' && 'windows' || 'linux' }}-x64
          curl -fsSLO "https://github.com/TurtolBwoah/Windhover/releases/download/v$VERSION/$name.zip"
          7z x "$name.zip" -o"$RUNNER_TEMP"
          chmod +x "$RUNNER_TEMP/$name/bin/"*
          echo "$RUNNER_TEMP/$name/bin" >> "$GITHUB_PATH"
      - run: wind build -c release
      - run: wind test -c release
```

It names the version, so a new release of Windhover can't change your builds by surprise. The
[releases page](https://github.com/TurtolBwoah/Windhover/releases) has the newest number.

GitHub's machines already have compilers: GCC on Linux and Visual Studio on Windows. CI never asks whether to install
[Windhover Clang](commands-setup.md#toolchain-install). It uses the system's compiler, unless you set `WINDHOVER_CLANG_AUTO_INSTALL: 1`.

## Keep results between runs

Turn on the [build cache](caching.md) in `windhover.toml`:

```toml
[cache]
backend = "windhover"
```

Then keep its folder from one run to the next. Add this to the job:

```yaml
    env:
      WINDHOVER_CACHE_DIR: ${{ github.workspace }}/.windhover-cache
```

and this step before the build:

```yaml
      - uses: actions/cache@v4
        with:
          path: .windhover-cache
          key: windhover-${{ matrix.os }}-${{ github.sha }}
          restore-keys: windhover-${{ matrix.os }}-
```

The end of `wind build` says how much came from the cache.

## More for CI

- `wind test --junit results.xml` writes a report that most CI systems can show.
- [`wind report --against main --max-slower 1`](measuring.md#a-budget-for-compile-time) fails a pull request that makes compiling
  more than a second slower.
- For a big project, [share one cache](shared-cache.md) with your team, or split the build over several machines.
