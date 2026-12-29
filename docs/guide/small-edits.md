# Rebuilding after an edit

What Windhover does so that a small edit gives a small build. Most of it needs no setup.

## Early cutoff

Nothing to configure: when an edit leaves an object file unchanged (a comment, say), the
archive and link steps after it are skipped. Likewise, editing a DLL's implementation does
not relink the programs that use it when its import library did not change.

## Comment edits do not recompile

Nothing to configure. When an edit only changes comments, or whitespace that moves no code
(text after the last character of a line, a comment appended at the end of a file), Windhover
proves the compiler would see the same tokens at the same lines and columns, and skips the
compiles that read the file: fixing a doc comment in a header everything includes costs
milliseconds instead of a full rebuild. For an edit that moves code (a new line above it, a
re-indent), see [the next section](#header-edits-compile-only-what-uses-the-change).

This applies to the project's own C and C++ files, module interfaces included, with GCC, MSVC, clang-cl 15 or later, and Clang 21 or
later (Windhover Clang is 23). Files that use `__TIMESTAMP__` turn it off. Set `WINDHOVER_TOKEN_CUTOFF=0`
to always recompile.

Clang and MSVC store a checksum of each source file in debug info, so there a comment does
change the objects:

- Windhover tells Clang 21 or later to leave the checksums out, so a debugger cannot warn that a
  source file changed after the build. `compile_options = ["-Xclang", "-gsrc-hash=md5"]` brings
  them back, and comment edits then compile again. On Linux, older Clang always compiles again
  when debug info is on.
- With MSVC and older clang-cl, Windhover writes the new checksum over the old one in the objects,
  libraries and PDBs. When it cannot (a debugger has the PDB open, `determinism = "strict"`, the Windhover cache is on,
  or the compile options include `/Zi`, `/GL` or `/ZH`), it compiles as usual.

`wind explain` describes what Ninja alone would do, so after a comment edit it can show
steps that `wind build` then skips.

After a comment edit in a precompiled header, the next build that compiles something first
precompiles that header again. The files that use it stay as they are. With MSVC even that is not needed:
Windhover writes the new checksum into the precompiled header too.

## Header edits compile only what uses the change

Nothing to configure, on Linux with GCC, or Clang 21 or later. After an edit of a header, Windhover compares its
declarations with those of the last build. It compiles the files that use a changed one, directly or
through other declarations, and keeps the objects of the rest. If lines moved, it corrects the line numbers in
their debug information, so a debugger still shows the right line.

- A new function, class or comment that nobody uses yet compiles nothing.
- A changed body of an inline function or template compiles, in a debug build, only the files whose objects contain it.
- The same goes for module interfaces and the files that import them (GCC 14 or later, or Windhover Clang).
- A changed macro, `#if` or `#include` compiles everything that reads the header, unless it clearly has no effect.
- The header itself is always checked first. If it has an error, the build stops there,
  and once you undo the mistake there is nothing to compile.

Builds with LTO, sanitizers, coverage or `-g3` compile every reader, and so do Windows and macOS.
`--log=debug` says why a header edit compiles everything, and `WINDHOVER_TOKEN_CUTOFF=0` turns this off.

A precompiled header with such an edit is made again right after the build, in the background, so the next
compile does not wait for it. The next build stops that step if it is still running. `WINDHOVER_BACKGROUND=0` turns it off;
where `CI` is set it is off.

## Function edits

After an edit inside a function, Windhover Clang on Linux can compile only that function and put it into the object
that is already there. Large files gain the most:

```toml
[configs.debug]
function_edits = true
```

| From the edit to the program, 4 cores | Off | On |
|---|---|---|
| Windhover, five large files, one edit each | 12.4 s | 5.0 s |
| protobuf, five large files, one edit each | 13.2 s | 5.5 s |

- The first edit of a file compiles all of it; the ones after that are fast.
- Edits outside functions, in templates and in `constexpr` functions compile the whole file, and so does anything else that Windhover cannot be
  sure about. Files that compile in less than 0.3 s are always compiled whole.
- The program behaves as after a clean build, and debuggers work, but the object files are not identical to a clean build's.
- It needs `optimize = "none"`. It does nothing together with the own cache, a compiler launcher or unity builds.
- Other compilers ignore the setting; `wind doctor` shows whether yours has "function edits".

## No-op builds

When nothing changed since the last successful build of the same targets, `wind build`
does not start Ninja at all: it already checked every input, and also checks that every output
is still there and unchanged.

## Building while you type

An editor can give Windhover the text of a file before it is saved:

```text
wind ahead src/table.cpp < unsaved-text
```

This compiles the text at low priority, exactly as a build would after saving it, and keeps the object
in `out/<config>/ahead`. When the next `wind build` finds that same text in the file, and the same headers
and settings, it takes the object instead of compiling. Building after an edit then takes about as long as linking:

| Edit in | `wind build` | after `ahead` |
|---|---|---|
| Arrow, `type.cc` | 3.5 s | 0.6 s |
| abseil, `cord_test.cc` | 3.0 s | 0.2 s |
| protobuf, `descriptor.cc` | 2.6 s | 0.2 s |
| protobuf, `descriptor.cc`, on Windows | 2.4 s | 0.5 s |

`editors/vscode` in the Windhover repository is a small extension for Visual Studio Code that does this after
each pause of 0.3 s in typing. To install it, copy the folder to `~/.vscode/extensions/windhover-ahead` (`%USERPROFILE%\.vscode\extensions\windhover-ahead` on Windows) and restart
the editor. The setting `windhover.ahead` turns it off, which saves battery power: most of what is
compiled this way is thrown away at the next key press.

It works with Clang, clang-cl and Windhover Clang, for sources that are not in a unity chunk and not
modules. With GCC and MSVC it does nothing: they cannot take the text of a file from somewhere else. Text of unsaved headers is not used. If you build before `ahead` is done,
the build compiles the file as usual.

## Changing a program while it runs

Windhover has no way of its own to do this. On Windows, [Live++](https://liveplusplus.tech) (a commercial tool) can
put edited functions into a running program. Its
[documentation](https://liveplusplus.tech/docs/documentation.html) asks for some compiler and linker options. Windhover's debug
builds with MSVC already use them (`/Z7`, `/DEBUG:FULL`, `/OPT:NOREF`, `/OPT:NOICF`) except one, which you add to the program:

```toml
[[target.game.when]]
cfg = 'toolchain = "msvc"'
link_options = ["/FUNCTIONPADMIN"]
```

Then start the Live++ agent in your program as its documentation shows. This page follows that documentation;
the combination has not been tried with Windhover yet.
