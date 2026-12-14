#!/usr/bin/env bash
# The PGO training workload: a compiler in <bin-dir> builds CMake+ itself
# (C++23 with the standard library, C in zstd/BLAKE3, the Catch2 amalgamation)
# in Debug (-O0 -g, the edit-compile loop) and Release (-O2). Profiles land
# where LLVM_PROFILE_FILE points.
#   train.sh <bin-dir> <work-dir> <cmakeplus-repo>
set -euo pipefail
BIN=$1 W=$2 REPO=$3
for cfg in Debug Release; do
  rm -rf "$W/$cfg"
  cmake -S "$REPO" -B "$W/$cfg" -G Ninja -DCMAKE_BUILD_TYPE="$cfg" \
    -DCMAKE_C_COMPILER="$BIN/clang" -DCMAKE_CXX_COMPILER="$BIN/clang++" >/dev/null
  ninja -C "$W/$cfg" -j"${JOBS:-$(nproc)}" >/dev/null
done
