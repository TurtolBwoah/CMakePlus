# Benchmarks

There are two. For the measurements made so far, see [measurements.md](measurements.md).

## Real projects: `three-tools/`

Builds abseil, protobuf and Apache Arrow with CMake, Meson and Windhover, and records full builds and rebuilds after an edit. The
[benchmarks workflow](../.github/workflows/benchmarks.yml) runs it on GitHub's machines and makes the charts of the readme and
the website from the results.

```sh
python3 bench/three-tools/compare.py --help
```

## A generated project: `harness/`

Compares `wind build` with CMake and Ninja on a project of any size that it writes itself. Use a Release build of Windhover:
a Debug build is several times slower when there is nothing to do.

```sh
python3 bench/harness/bench.py --wind build/bin/wind --work /tmp/bench
```

| Option | What it does |
|---|---|
| `--size 20,50,10 --empty` | 1,001 nearly empty source files, to time the tools and not the compiler |
| `--project <folder>` | Your own project, which needs a `windhover.toml` and a `CMakeLists.txt` |
| `--sccache` | Also time both tools with sccache |
| `--meson` | Also time Meson |

The results use these short names:

| Name | Build |
|---|---|
| F-N, F-S | Windhover, without and with sccache |
| B-CN, B-CNS | CMake and Ninja, without and with sccache |
| B-MN | Meson and Ninja |

How it measures:

- `harness/scenarios.toml` lists the scenarios, such as a full build, a build with nothing to do and an edit in one header.
- The tools take turns, and every scenario runs several times. The JSON output has each sample, the median and the
  versions of the machine and tools.
- Times are for the whole command. A full CMake build includes the configure step.
- `harness/gen_synthetic.py` writes the project: a number of static libraries and one program. Every source includes
  `common/common.h`, and one source per library includes that library's last header.
