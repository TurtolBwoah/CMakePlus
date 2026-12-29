# Projects from Kestrel or CMake+

Windhover was called CMake+ until 27 December 2026, and Kestrel for two days after that. Projects from then build without changes:

- `kestrel.toml`, `kestrel.build`, `cmakeplus.toml` and `cmakeplus.build` are read in every folder that has no file with the
  new name.
- Values with an old name, such as `backend = "kestrel"` or `prefer = ["cmakeplus-clang"]`, mean the new one.
- Environment variables that begin with `KESTREL_` or `CMAKEPLUS_` count where the `WINDHOVER_` one is not set.

Two things to do yourself:

- The command is now `wind`. Change it in scripts and CI jobs, and run `wind ide vs` again for Visual Studio.
- The first build fills a new cache, so you can delete the old one: `~/.cache/kestrel` and `~/.cache/cmakeplus` on Linux and macOS,
  `%LOCALAPPDATA%\kestrel\cache` and `%LOCALAPPDATA%\cmakeplus\cache` on Windows.
