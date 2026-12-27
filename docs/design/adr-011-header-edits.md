# ADR-011: After a header edit, compile only what uses the change

- **Status:** accepted
- **Date:** 2026-12-27
- **Decision tag:** none (extends Doc 19 P3, the comment cutoff)

## Context

Ninja, like Make and MSBuild, compiles every file that includes a changed header. A new unused
function in a widely included header cost 73 to 92% of a full build (abseil, protobuf, Arrow).
Almost all of those compiles give the same object as before, apart from line numbers.

## Decision

- **The pre-pass decides, before Ninja runs.** It has the text of every project header as the last
  build saw it (`headers.txt`), and compares the declarations of the old and the new text. A
  changed declaration marks its names. A declaration of any file that says a marked name is marked
  too, until nothing new is found. A source that says no marked name keeps its object.
- **No compiler is asked.** The comparison works on tokens (`src/fp/decls`), so it is the same for
  every compiler. Everything it does not understand counts as "changes everything": preprocessor
  conditions, operators, `using namespace`, deduction guides, unnamed things, macros that paste names.
- **A changed function body matters to who has the function.** Without optimization a function that
  a file uses has a symbol in its object, so the symbol table answers that exactly. `constexpr`,
  `auto` and `always_inline` functions, and optimized builds, use the names instead.
- **Line numbers move inside the object.** Debug information names lines, so an inserted line would
  otherwise change every object. `src/exec/object_lines` rewrites the line table and the
  `decl_line` attributes of DWARF 4 and 5 in ELF objects and `.dwo` files. If it meets anything it
  does not know, the file is compiled.
- **The header is compiled once first.** A header with an error would otherwise be noticed by a few
  sources or, if nobody uses the change, by nobody. The precompiled header or the smallest
  reader is checked with `-fsyntax-only`. On an error the build stops there and no
  object is touched, so undoing the mistake costs nothing.
- **Precompiled headers that nothing needs now are made after the build.** They keep their old
  time stamp until then, as after a comment edit. If a source is compiled first, they are made first.
  `CMAKEPLUS_BACKGROUND=0` turns the background step off. It is off when `CI` is set.

## What it does not cover

- Windows and macOS: COFF, PDB and Mach-O have other line tables. There every reader compiles, as before.
- LTO, sanitizers, coverage, profiles, `-g3`, plugins of the user, and module interfaces: as before.
- An object can differ from a clean build's in form: with an entry whose line passes 255, the
  debug information gets an abbreviation of its own, and Clang's "is statement" flag may differ where two
  files' lines meet. The meaning is the same, and code and symbols are identical.

## How it was checked

Random edits of the headers of abseil and protobuf, with GCC 13 and Clang 23: after each, every object
of the build was compared with one from a clean build. The oracle (`op_header_parts`) does the same in CI.

## Alternatives considered

- **Keep every function body in one object** (compile bodies of inline functions once): changes what
  the compiler sees, and the symbol table already gives the same saving in debug builds.
- **Ask Clang for the declarations a source uses.** Exact, but it works for one compiler and every
  compile would pay for it.
- **Ignore wrong line numbers until the next compile.** A debugger would then stop at the wrong lines.
