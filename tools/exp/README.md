Temporary: remove before this branch becomes a pull request.

- `gccfork.sh`, `gccbench.py`, `.github/workflows/exp-gcc.yml`: idea 46, Ubuntu's GCC 13 with our recipe. No valid result yet:
  the first timing was of an unoptimized build (GCC's configure drops -O2), the corrected run was stopped before it finished.
- `prototypes/shard.cpp`, `shard2.py`: ideas 49 and 74 (compile only some function bodies). `one.py`: idea 73.
  `cb2.py`: compares compilers on single files. `lldtest.py`: compares linkers (not used yet). Paths are those of the test container.
