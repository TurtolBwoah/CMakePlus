---
hide:
  - navigation
---

# Benchmarks

How long three real C++ projects take to build with CMake, Meson and Kestrel, in seconds. Lower is better.

<div class="charts" markdown>
![Build times on Windows with Kestrel, CMake and Meson](https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-windows-light.svg#only-light)
![Build times on Windows with Kestrel, CMake and Meson](https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-windows-dark.svg#only-dark)
![Build times on Linux with Kestrel, CMake and Meson](https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-linux-light.svg#only-light)
![Build times on Linux with Kestrel, CMake and Meson](https://raw.githubusercontent.com/TurtolBwoah/Kestrel/benchmark-results/chart-linux-dark.svg#only-dark)
</div>

<div id="benchmark-results"><p>Loading the latest results…</p></div>
<noscript><p>This table needs JavaScript. The same numbers are in <a href="results.json">results.json</a>.</p></noscript>
<script src="benchmarks.js"></script>

## How it is measured

- abseil 20250814.1, protobuf 3.21.12 and Apache Arrow 21, on GitHub's own machines. CMake and Meson use each project's
  own build files, Kestrel the `kestrel.toml` that `kestrel import cmake` writes.
- A full build starts from an empty folder and includes the configure step. The times are medians of 2 or 3 builds.
- CMake, Meson and Kestrel use the same compiler. The Kestrel Clang column is Kestrel with its own tuned Clang.
- GitHub's machines differ a little from run to run, so compare the tools with each other, not one run with the next.

To measure again, open the [benchmarks workflow](https://github.com/TurtolBwoah/Kestrel/actions/workflows/benchmarks.yml)
and press **Run workflow**. It takes a bit over an hour, and this page then shows the new results by itself.
