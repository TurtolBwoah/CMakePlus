# Local changes to the vendored Ninja

CMake+ ships its own Ninja (Doc 19 P4), so it carries a few patches on top of
the upstream release named in `VERSION`. `tools/vendor_ninja.py` fetches a
clean copy: re-apply these after updating.

1. `src/build.cc` (`Builder::FinishCommand`): record header deps only for an
   edge's first output. Ninja reads them back only from there; split-DWARF
   compiles (Doc 19 P2) have a `.dwo` second output.
2. `src/graph.cc`, `src/graph.h`, `src/ninja.cc`: mtime overrides for
   pre-compile cutoff (Doc 19 P3). `$builddir/.ninja_mtimes` lists files
   whose edit changed only comments; while a file's real mtime is the one
   listed, Ninja sees the mtime its dependents were built against.
