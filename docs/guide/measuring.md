# Finding slow code

Find out what takes the time before you change anything. These commands show which files, headers and
templates a build spends its time on.

## Finding where the time goes

Every build that runs steps records them. Afterwards:

```console
> kestrel report
```

shows the build's wall time and parallelism, the slowest compiles and links, time per target,
and the critical path (the chain of steps that a full build cannot run faster than).

For a picture, write a flame graph: targets stacked on the whole build, then folders and
files, each as wide as its time. Hover a frame for its time, click to zoom.

```console
> kestrel build --flamegraph
flame graph: out/debug/build.flamegraph (open it with: flamegrapher out/debug/build.flamegraph)
```

With Clang or clang-cl, `--time-trace` goes one level deeper: every compile records how long
each header and each template instantiation took, `report` lists the most expensive ones, and
the flame graph shows each file's includes above it.

```console
> kestrel build --time-trace
> kestrel report
...
Most expensive headers (112 traced compiles, 3m37s compiling; Clang -ftime-trace):
      total  compiles    average  header
    8.97 s        31     289 ms  kestrel/model/model.hpp  (88% via kestrel/graph/graph.hpp)

Most expensive templates (1m31s instantiating, 42% of compiling):
      total  compiles  template
   39.16 s        78  std::vector
  By instantiation:
    4.16 s        73  std::vector<kestrel::diag::Error>::insert<...>
> kestrel build --time-trace=off
```

"via" names the include that brings in most of a header's cost: often one `#include` in one
header is the one worth removing. An instantiation repeated in many compiles can be shared: see
[below](less-code.md#shared-template-instantiations).

It stays on for the configuration until `--time-trace=off`, and traced compiles bypass the
cache so the times are real.

`--explain` on a build, and `kestrel explain <file>`, say why a step runs when you expected
it not to.

## A budget for compile time

One `#include` in a popular header can slow down every build from then on.
`kestrel report --against main` compares compile times with the commit your branch started
from, and names the file:

```console
> kestrel report --against main --max-slower 1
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
Make full builds of this project faster. Read `kestrel report` after a build with --time-trace,
and pick the biggest cost. Change one thing at a time, build, run the tests, and check each
change with `kestrel report --against HEAD`. Undo what does not help. Stop after three
changes in a row that do not help, and list every change with its time before and after.
```

On yaml-cpp (one try) this took a full build from 4.9 to 4.3 s: its tests spell out 4,600 mock calls,
which now go through ten small functions. Splitting the two largest test files, the
obvious idea, gained nothing. So insist on measurements.
