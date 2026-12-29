# Linking

After a small edit, linking is often the longest step left.

## A faster linker

On Linux, GCC and Clang link with the fastest linker that works: the lld of Windhover Clang, then mold,
lld, gold and GNU ld (see [`[toolchain]`](manifest.md#toolchain)). Debug builds use split DWARF
(`debug_info = "split"`): most debug information stays in a `.dwo` file next to each object, so
the linker reads far less. Linking Windhover itself (Debug, GCC) went from 0.9 s with GNU ld to
0.1 s with mold and split DWARF.

Links run side by side as long as memory allows: each counts with about three times the size
of the program it writes, and together they may use half of the machine's memory (or of the
container's limit). LTO links are
[limited further](release-builds.md#link-time-optimization). At most two incremental links
of MSVC run at once: with more, `link.exe` often links in full instead. Where a project has 8 or more
programs, mold and lld link its tests with one thread each, because starting threads costs a small
link more than it gains.

## Component builds

In a large program, an edit in a library deep down relinks every executable and test above it.
A configuration can build its static libraries as shared libraries (DLLs on Windows) instead:

```toml
[configs.debug]
link_mode = "component"
```

After each shared library is linked, Windhover records the symbols it exports, and the programs and
libraries that use it relink only when those change. An edit inside a function body relinks
that one library; adding or removing a function relinks its users too. Release builds are not
affected.

With `link_mode = "auto"`, Windhover does this on Linux by itself when at least 8 programs use one
library, and leaves the libraries static otherwise. `wind import` writes it for debug builds
of projects with that many programs. If some program does not link that way, or would not find
a symbol when it starts, Windhover says so and keeps the libraries static until `wind clean`. In
abseil (221 programs), a build after an edit in `raw_logging.cc` went from 2.3 s to 0.1 s. An edit in a
test itself takes as long as before.

Shared libraries behave a little differently from static ones: each has its own copy of a
`static` variable in a header-only function, and global constructors run when the library is
loaded. Run your tests in this mode before relying on it.

On Windows only `link_mode = "component"` does this, never `"auto"`: each DLL there also has its own copy of
inline functions, static data members of templates and `inline` variables, so a program that compares their
addresses or shares state through them can go wrong without an error. Where the tests pass in this mode it is
worth setting: an edit in a library that 13 of Windhover's own programs use went from 1.9 s to 0.4 s with Windhover
Clang, and from 1.15 s to 0.5 s with MSVC.

On Windows no `__declspec(dllexport)` is needed: Windhover reads the functions of each library from
its object files and exports them. Some code that links statically needs a change, though:

- A **variable** of one library that another uses directly (`extern int counter;`, or a static
  data member defined in a `.cpp` file) cannot be shared this way, and the link fails with error
  `E4103`, which names the variable. Put it behind a function that returns a reference to it; for a
  constant, define it in the header with `inline`.
- Every library must list the libraries it uses in `deps`, because a DLL is linked on its own.
- A library and a program need different names (`output_name`), because both write
  `bin/<name>.pdb`.

With `lto`, or with a static `runtime`, the setting does not work on Windows: static libraries stay
static, with a warning.
