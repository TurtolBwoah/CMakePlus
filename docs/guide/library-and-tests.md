# Your own library and tests

When a project grows, put the code that you want to test into a library. The program and the tests then both use it.

```text
calc/
  windhover.toml
  include/calc.h
  lib/calc.cpp
  app/main.cpp
  tests/calc_test.cpp
```

```toml
format = 1

[project]
name = "calc"
cxx_std = "c++20"

[target.calc]
type = "static"
sources = ["lib/*.cpp"]
public.includes = ["include"]

[target.calc-cli]
type = "executable"
output_name = "calc"
sources = ["app/*.cpp"]
deps = ["calc"]

[target.calc-tests]
type = "test"
sources = ["tests/*.cpp"]
deps = ["calc"]
```

- `deps = ["calc"]` means "this uses the target `calc`".
- `public` settings are passed on. Both programs can `#include "calc.h"`, because the library's include folder is public.
- `output_name` is the name of the file, when it should differ from the target's.

## Run the tests

A test is a program that ends with 0 when all is well.

```console
> wind test
running 1 test
[1/1] PASS    calc-tests (0.00s)

test result: ok. 1 passed, 0 failed (1 total) in 0.00s
```

GoogleTest and Catch2 programs work the same way, because they also end with 0 when every case passes.
For time limits, arguments and running cases side by side, see [test settings](manifest-targets.md#tests-targetnametest).

Next: [add a library from vcpkg](dependencies.md).
