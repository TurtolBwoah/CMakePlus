# ADR-010: An optional build script, `windhover.build`

- **Status:** accepted
- **Date:** 2026-12-27
- **Decision tag:** none (replaces "no scripting" of Doc 10 and Doc 12, risk R14)

## Context

The manifest was declarative on purpose: no variables, functions or loops. The owner asked for a
flexible language "just like cmake but better". Real manifests show the need: the one of Windhover
itself repeats one library and one test description 25 times.

## Decision

- **Optional.** `windhover.toml` stays, and stays the first choice. A `windhover.build` script
  replaces it or extends it.
- **A script only makes a manifest.** It builds the tree of tables that TOML would describe,
  and the manifest parser validates that tree, with the positions of the script. Keys, checks
  and messages exist once, and nothing after the manifest module knows about scripts.
- **It runs at the start of every command, and its result is part of the no-op key.** There is no
  record of what a script read (files, globs, variables, programs) that could be incomplete:
  if the result is the same, the build is the same. Evaluation takes about as long as parsing TOML.
- **The configuration and the compiler stay symbolic.** One manifest serves all configurations, so
  `config == "release"` gives a condition instead of a boolean, and assignments under such an `if`
  become `[[when]]` blocks, in script order. Where a condition cannot be kept (a variable,
  the list of targets, `fail()`), that is an error. CMake needs generator expressions for this,
  a second language inside strings.
- **Less to type (2026-12-29).** Outside of blocks, `x = 1` creates a variable without `let`; the scopes are
  those of Python, so it is still there after the `if` or loop. In a block a plain name stays a key, and
  there `let` is needed. Where the manifest wants a list of strings, a script may give one string, and `deps` take
  the target itself. TOML stays strict: it has a schema, and editors read it.
- **Strict values.** Otherwise no conversions, no truthiness, unknown names are errors, dicts are copied when stored.
- **Limits.** Steps, call depth and nesting are bounded, so a script cannot hang or overflow the stack.
- **An exception inside the interpreter.** ADR-002 keeps errors in return values. A tree-walking
  interpreter would have to check one after every step, so it throws a private type instead,
  which `runScript` turns into a `diag::Error`.

## Alternatives considered

- **Lua, Python or Starlark.** A large dependency, or one that users have to install. None knows
  the symbolic conditions, and their errors would not point into the manifest.
- **Loops and variables inside TOML.** A language in strings, which is what makes CMake hard to read.
- **Running the script once per configuration.** Then conditions would be ordinary, but the script
  chooses the toolchain and declares the configurations itself, and every command that looks at
  all configurations (`ide vs`, `clean`) would run it several times.

## Consequences

- `run()` starts its program with every command. The guide says so; slow work belongs in a generate step.
- `pch --apply` and `templates --apply` edit only TOML. For a target of a script they say what to add.
- Editors have no completion for scripts; `wind show` prints the resulting TOML.
