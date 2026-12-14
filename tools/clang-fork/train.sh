#!/usr/bin/env bash
# The PGO/BOLT training workload: a compiler in <bin-dir> builds CMake+ itself
# (C++23 with the standard library, C in zstd/BLAKE3, the Catch2 amalgamation)
# in Debug (-O0 -g, the edit-compile loop) and Release (-O2). Profiles land
# where LLVM_PROFILE_FILE (PGO) or the BOLT instrumentation points.
#   train.sh <bin-dir> <work-dir> <cmakeplus-repo> [quick]
set -euo pipefail
BIN=$1 W=$2 REPO=$3 MODE=${4:-full}
configs=(Debug Release)
[ "$MODE" = quick ] && configs=(Release)  # BOLT-instrumented clang is slow; one config is enough
for cfg in "${configs[@]}"; do
  rm -rf "$W/$cfg"
  cmake -S "$REPO" -B "$W/$cfg" -G Ninja -DCMAKE_BUILD_TYPE="$cfg" \
    -DCMAKE_C_COMPILER="$BIN/clang" -DCMAKE_CXX_COMPILER="$BIN/clang++" >/dev/null
  ninja -C "$W/$cfg" -j"${JOBS:-$(nproc)}" >/dev/null
done
