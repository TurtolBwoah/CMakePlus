# Faster builds

Start with one command. It builds your project with different speed settings, tells you which ones win, and writes them into
`windhover.toml`:

```console
> wind tune --apply
```

It makes up to 17 full builds, so let it run while you do something else. If builds are still too slow after that, find your
case in the table.

## What is slow?

| Your situation | Try |
|---|---|
| Full builds are slow | [`std_pch` and `project_pch`](precompiled-headers.md): two lines, usually the largest gain |
| Release builds are slow | [Unity builds](less-code.md#unity-builds) and [less debug information](release-builds.md#debug-information-in-release-builds) |
| Debug builds of template-heavy code are slow | [One copy per function](less-code.md#one-copy-per-function) and [fast code generation](less-code.md#fast-code-generation) |
| Linking is slow | [A faster linker](linking.md#a-faster-linker), or [component builds](linking.md#component-builds) with DLLs |
| CI or teammates compile the same code again | [A shared cache](shared-cache.md#a-shared-team-cache) |
| One header edit rebuilds everything | [Header edits](small-edits.md#header-edits) |
| One edit in a large file is slow | [Function edits](small-edits.md#function-edits) |
| You don't know what is slow | [Finding slow code](measuring.md) |

## All pages about speed

| Page | What is in it |
|---|---|
| [Finding slow code](measuring.md) | Reports, flame graphs, and a limit for compile times in CI |
| [Precompiled headers](precompiled-headers.md) | The standard library's and your own headers, picked for you |
| [Compiling less code](less-code.md) | Unity builds, shared templates, one copy per function, fast code generation |
| [Modules](modules.md) | C++20 modules and `import std` |
| [Rebuilding after an edit](small-edits.md) | Comment, header and function edits, building while you type, changing a running program |
| [Linking](linking.md) | Faster linkers and component builds |
| [Release builds](release-builds.md) | Link-time optimization, profiles, less debug information |
| [Build caching](caching.md) | Reusing results between branches, folders, computers and CI |

## Windows: Defender and Dev Drive

Real-time virus scanning can slow builds a lot. `wind doctor` says whether Defender
scans the project folder and whether it is on a Dev Drive, which Windows scans in a faster
mode.
