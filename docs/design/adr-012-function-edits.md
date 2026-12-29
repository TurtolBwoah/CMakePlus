# ADR-012: After an edit inside functions, compile only those functions

- **Status:** accepted, opt-in (`function_edits = true`)
- **Date:** 2026-12-29
- **Decision tag:** none

## Context

After an edit of one function, the compiler still does the whole source again. With a precompiled header, most
of that time goes into the bodies and templates of all the other functions. A compile that skips the other bodies
took a third to a seventh of the time on large sources.

## Decision

- **A small Clang plugin** (`tools/clang-fork/edit`), shipped with Windhover Clang, declares every function of the source
  but the edited ones. It uses Clang's own way to skip function bodies. The rest of the source (types, variables,
  templates) is parsed as usual, so the edited functions compile as they do in the whole source.
- **`wind __edit` stands before the compile command.** After the first edit of a source it compiles everything and
  keeps a base next to the object: the object, the text, and what the plugin wrote down about the functions. Later
  edits are compared with that base, never with each other, so the object cannot grow without limit. A clean
  build does none of this.
- **Only bodies may differ.** Both texts are compared token by token. A change anywhere else, in a template, a
  `constexpr` or `auto` function, a preprocessor line or a dependency means a normal compile.
- **The object gets the new code as well** (`src/exec/function_edits.cpp`). The old code of an edited function begins with a
  jump to the new one, and its symbol stays where it is, so addresses compare equal and calls that the
  assembler already resolved still work. Everything else that both objects have (static variables, tables, other
  functions) is the base's; what is declared inside an edited function is the new one's.
- **Debug information**: that of the new code is put behind the base's, and the lines of the base move as after a header
  edit (ADR-011). The old code's lines are those of the function's first line, which debuggers skip.
- **When in doubt, compile the source.** Everything that is not understood ends the attempt.

## Where a function is not on its own

These have cost most of the work, and each has a check:

- **Exceptions.** Clang notes that a function cannot throw and leaves out the handlers in its callers. If such a function
  has callers in the source and may throw after the edit, the source is compiled.
- **`__LINE__`** (also in `assert`, logging macros and `source_location`) changes code that only moved. Functions that use it
  are compiled again with the edited one. In a template it means a normal compile, because only the whole
  source tells what the template is used for.
- **Numbers.** Clang numbers lambdas outside functions in the order of their use, so an edited function that uses one
  means a normal compile.
- **Two names for one constructor.** The object may only have the one for base classes where the new code calls the other.
- **Warnings** of the other functions are kept and printed again with their new lines. An edit that removes a use of a static
  function, variable or private member could cause a new warning, so the source is compiled.

## What it does not cover

- Other compilers, Windows and macOS, optimized builds, LTO, sanitizers, coverage, module interfaces, unity builds,
  the own cache and compiler launchers: as before.
- The object is not the one that a clean build makes, though the program does the same. Builds that
  are released or compared should not use it; `release` does not, since it optimizes.

## How it was checked

56 kinds of edits in one source, linked with lld, mold and GNU ld, with split and embedded debug information; random
edits in Windhover (48 rounds, all unit tests) and protobuf (25 rounds, `protoc`'s output). The behaviour was compared with a whole
compile each time. gdb and lldb stop and step in edited functions and show their variables.

## Results

From the edit to the linked program, median of four edits, 4 cores, precompiled headers on:

| | Whole source | Edited function |
|---|---|---|
| Windhover, `prepass.cpp` | 3.53 s | 1.12 s |
| Windhover, five sources together | 12.4 s | 5.0 s |
| protobuf, `descriptor.cc` | 4.16 s | 1.36 s |
| protobuf, five sources together | 13.2 s | 5.5 s |

The edits in protobuf did not move any lines. Those that do often mean a normal compile there, because many of its
templates log with `__LINE__`.

## Alternatives considered

- **On for every debug build.** Windhover's promise is that an incremental build equals a clean one, file by file. This breaks it, so it has to be asked for.
- **Patching the running program** (as Live++ does): another tool, with other limits.
- **Several sources per function.** Slower clean builds, and static variables would need another meaning.
