# Benchmarks (Doc 13)

`bench/harness/bench.py` times CMake+ against CMake + Ninja on the same
project, using the scenarios in `harness/scenarios.toml` (Doc 13 §13.3).

```sh
# Use a Release build of cmakeplus: a Debug build is several times slower on
# the no-op path. Both tools use the ninja that sits next to cmakeplus.
python3 bench/harness/bench.py --cmakeplus build/bin/cmakeplus --work /tmp/bench
python3 bench/harness/bench.py --cmakeplus build/bin/cmakeplus --work /tmp/bench \
    --size 20,50,10 --empty           # 1,001 near-empty TUs: tool overhead only
python3 bench/harness/bench.py ... --sccache    # adds F-S and B-CNS (sccache on PATH)
python3 bench/harness/bench.py ... --project path/to/project   # needs cmakeplus.toml + CMakeLists.txt
```

- **Tools:** F-N (`cmakeplus build`) and B-CN (`cmake -G Ninja` with matched
  flags, then `ninja -C`). With `--sccache`, also F-S and B-CNS.
- **Project:** `harness/gen_synthetic.py` writes N static libraries × M TUs × K
  headers plus an executable, as both `cmakeplus.toml` and `CMakeLists.txt`.
  Every TU includes `common/common.h` (scenario 4a). One TU per library
  includes its last header (4b).
- **Protocol:** each scenario runs `reps` times with the tools interleaved.
  Incremental scenarios start from an untimed warm build. The JSON output has
  every sample plus median, min, max and IQR, and the machine and tool versions.
- **Times:** wall clock of the whole command. CMake clean builds include
  configure, which is also reported on its own as `configure_s`. The CMake
  build step runs `ninja -C` directly, the fastest way to drive a CMake tree.

## First results (0.0.1, Linux container)

These were measured on a shared 4-core Linux VM with GCC 13, CMake 3.28,
ninja 1.12.1 for both tools, and the Debug config. They are not the Doc 13
reference machine, and the Windows/MSVC numbers that the goals are about are
still missing. Medians are in seconds. The raw data is in `results/0.0.1/`.

| Scenario | 201 TUs, light code: F-N | B-CN | ratio | 1,001 empty TUs: F-N | B-CN | ratio |
|---|---|---|---|---|---|---|
| 1 clean | 18.40 | 18.86 | 0.98 | 5.39 | 5.41 | 1.00 |
| 2 no-op | 0.008 | 0.016 | 0.54 | 0.022 | 0.031 | 0.73 |
| 3a comment in a leaf source | 0.394 | 0.503 | 0.78 | 0.087 | 0.154 | 0.56 |
| 3b code in a leaf source | 0.503 | 0.504 | 1.00 | 0.145 | 0.150 | 0.97 |
| 3c code in the first library | 0.520 | 0.498 | 1.04 | 0.154 | 0.143 | 1.07 |
| 4a comment in a header every TU includes | 18.00 | 18.31 | 0.98 | 5.05 | 4.88 | 1.03 |
| 4b code in a header one TU includes | 0.405 | 0.508 | 0.80 | 0.022 | 0.034 | 0.66 |
| 6 clean, -j1 / -j2 / -j4 | | | | 20.95 / 9.85 / 5.12 | 19.65 / 9.61 / 4.67 | 1.07 / 1.03 / 1.10 |

What this shows so far:

- **No-op (G-noop):** CMake+ is faster than `ninja -C` on the CMake tree, which
  re-checks its `CONFIGURE_DEPENDS` globs on every build. Getting there meant
  two fixes found by this harness: the pre-pass now loads `.ninja_deps` only
  when a recorded input changed, and signatures are not rewritten when nothing
  ran (97 ms → 11 ms on the small project).
- **Early cutoff (L4)** shows in 3a and 4b. A comment, or an unused inline
  function, leaves the objects unchanged, so CMake+ skips the archive and the
  link while CMake relinks.
- **Wrapper cost (gate G1 input):** with empty TUs, the `__preserve-mtime`
  wrapper adds about 1.3 ms per compile at -j1 (+7%, up to +10% at -j4). With
  real code it disappears in the noise (scenarios 1 and 4a, light code). Doc 12
  G1 asks for more than 10% of an all-hit clean build *after* our own cache;
  this run is not that measurement, but it bounds the spawn cost.
- **Not measured yet:** Windows/MSVC (the platform the goals are about), sccache
  scenarios (9), configure with vcpkg (10), the large projects of Doc 13 §13.6,
  peak memory and I/O.
