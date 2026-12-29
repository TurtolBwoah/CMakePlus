#!/usr/bin/env bash
# The training workload: a compiler in <bin-dir> builds Windhover itself (C++23
# with the standard library, C in zstd/BLAKE3, the Catch2 amalgamation) in
# Debug (-O0 -g, the edit-compile loop) and Release. CMake builds it first,
# without precompiled headers; then the Windhover from that build builds a copy of
# Windhover and protobuf, with the precompiled headers that users' builds have.
# Profiles land where LLVM_PROFILE_FILE (or BOLT's instrumentation) points.
#   train.sh <bin-dir> <work-dir> <windhover-repo>
set -euo pipefail
BIN=$1 W=$2 REPO=$3
PROTOBUF=v33.2
rm -rf "$W" && mkdir -p "$W"
for cfg in Debug Release; do
  cmake -S "$REPO" -B "$W/$cfg" -G Ninja -DCMAKE_BUILD_TYPE="$cfg" \
    -DCMAKE_C_COMPILER="$BIN/clang" -DCMAKE_CXX_COMPILER="$BIN/clang++" >/dev/null
  ninja -C "$W/$cfg" -j"${JOBS:-$(nproc)}" >/dev/null
done

CP="$W/Release/bin/wind"
export WINDHOVER_CLANG_DIR="${BIN%/bin}" WINDHOVER_TOOLCHAIN=windhover-clang
# Tracked files only: a build folder in the checkout would be copied along.
mkdir "$W/windhover" && git -C "$REPO" ls-files -z | tar -C "$REPO" --null -T - -cf - | tar -C "$W/windhover" -xf -
git -c advice.detachedHead=false clone -q --depth 1 -b "$PROTOBUF" https://github.com/protocolbuffers/protobuf "$W/protobuf"
# abseil outside the build folder: `import cmake` takes sources in there for generated ones.
cmake -S "$W/protobuf" -B "$W/protobuf-cmake" -G Ninja -DCMAKE_BUILD_TYPE=Debug -Dprotobuf_BUILD_TESTS=OFF \
  -Dprotobuf_FORCE_FETCH_DEPENDENCIES=ON -DFETCHCONTENT_BASE_DIR="$W/protobuf/_deps" \
  -DCMAKE_C_COMPILER="$BIN/clang" -DCMAKE_CXX_COMPILER="$BIN/clang++" >/dev/null
"$CP" import cmake "$W/protobuf-cmake" >/dev/null
for p in windhover protobuf; do for cfg in debug release; do
  # An own cache folder each: a cached object would not run the compiler.
  WINDHOVER_CACHE_DIR="$W/cache-$p-$cfg" "$CP" -C "$W/$p" build -c "$cfg" >"$W/$p-$cfg.log" 2>&1 ||
    { tail -40 "$W/$p-$cfg.log"; exit 1; }
done; done
