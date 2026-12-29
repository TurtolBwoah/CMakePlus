# Finding slow code

Find out what takes the time before you change anything. These commands show which files, headers and
templates a build spends its time on.

## Finding where the time goes

After any build, ask where its time went:

```console
> wind report
```

You see how long it took and how many cores it used, the slowest compiles and links, the time per target, and the critical
path: the longest chain of steps that have to wait for each other. No number of cores makes a full build faster than that.

For a picture, write a flame graph: targets stacked on the whole build, then folders and
files, each as wide as its time. Hover a frame for its time, click to zoom.

```console
> wind build --flamegraph
flame graph: out/debug/build.flamegraph (open it with: flamegrapher out/debug/build.flamegraph)
```

With Clang or clang-cl, `--time-trace` goes one level deeper: every compile records how long
each header and each template instantiation took, `report` lists the most expensive ones, and
the flame graph shows each file's includes above it.

```console
> wind build --time-trace
> wind report
...
Most expensive headers (112 traced compiles, 3m37s compiling; Clang -ftime-trace):
      total  compiles    average  header
    8.97 s        31     289 ms  windhover/model/model.hpp  (88% via windhover/graph/graph.hpp)

Most expensive templates (1m31s instantiating, 42% of compiling):
      total  compiles  template
   39.16 s        78  std::vector
  By instantiation:
    4.16 s        73  std::vector<windhover::diag::Error>::insert<...>
> wind build --time-trace=off
```

"via" names the include that brings in most of a header's cost: often one `#include` in one
header is the one worth removing. An instantiation repeated in many compiles can be shared:
[shared templates](less-code.md#shared-template-instantiations).

Tracing stays on for the configuration until `--time-trace=off`. Traced compiles don't use the cache, so the times are real.

If a step runs and you don't know why, use `wind build --explain` or `wind explain <file>`.

## A budget for compile time

One `#include` in a popular header can slow down every build from then on.
`wind report --against main` compares compile times with the commit your branch started
from, and names the file:

```console
> wind report --against main --max-slower 1
compile time of what the changes since eeb8b27337e3 reach (48 compiles): 5.72 s before, 8.07 s now (+2.35 s, +41.0%)

    change  compiles  changed file that they read
   +2.35 s        48  util/logging.h (now includes <regex>)
error: that is more than the 1.00 s that --max-slower allows
```

In CI, run it for each pull request, with a checkout that has the history (`fetch-depth: 0` with
GitHub's checkout action). The seconds are compile time summed over all cores.

## Letting an AI agent look for build time

An agent such as Claude Code can do the measuring and the trying. Commit first, then ask for
something like this:

```text
Make full builds of this project faster. Read `wind report` after a build with --time-trace,
and pick the biggest cost. Change one thing at a time, build, run the tests, and check each
change with `wind report --against HEAD`. Undo what does not help. Stop after three
changes in a row that do not help, and list every change with its time before and after.
```

On yaml-cpp (one try) this took a full build from 4.9 to 4.3 s: its tests spell out 4,600 mock calls,
which now go through ten small functions. Splitting the two largest test files, the
obvious idea, gained nothing. So insist on measurements.
