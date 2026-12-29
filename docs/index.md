# Windhover documentation

## Start

Install Windhover on Windows, in PowerShell:

```powershell
irm https://turtolbwoah.github.io/Windhover/install.ps1 | iex
```

Or on Linux and Intel Macs:

```sh
curl -fsSL https://turtolbwoah.github.io/Windhover/install.sh | sh
```

Then open a new terminal, and make and run a project:

```console
> wind new hello
> cd hello
> wind run
```

[Your first project](guide/index.md) explains what these do. You also need a C++ compiler; [Install](../install/) says which ones work,
and has the other ways to install.

If you have a CMake project, run `wind import` in its folder and read [Move from CMake](guide/migrating-from-cmake.md).

## The commands you will use

| Command | What it does |
|---|---|
| `wind new hello` | Starts a project in a new folder |
| `wind run` | Builds the program and starts it |
| `wind build` | Builds the project. Plain `wind` does the same. |
| `wind build -c release` | Builds the optimized version |
| `wind test` | Builds and runs the tests |
| `wind clean` | Deletes the build results |
| `wind doctor` | Shows which compiler Windhover found |
| `wind explain E0101` | Explains an error and how to fix it |

Except for `wind new`, they work in every folder of the project. [All commands](guide/commands.md)

## Common questions

| How do I | Read |
|---|---|
| use a library such as fmt or SDL? | [Add a library](guide/dependencies.md) |
| have different settings on Windows and Linux? | [When blocks](guide/manifest-targets.md#when-blocks) |
| use loops, functions or options? | [Build scripts](guide/scripting.md) |
| build for a phone or the web? | [Other systems](guide/platforms.md) |
| make a slow build faster? | [Faster builds](guide/faster-builds.md) |
| generate code during the build? | [Generated files](guide/manifest-steps.md) |
| build on GitHub Actions? | [Use it in CI](guide/ci.md) |
| fix an error? | [Common problems](guide/problems.md) |
| find a setting? | [`windhover.toml`](guide/manifest.md) and [targets](guide/manifest-targets.md) |
