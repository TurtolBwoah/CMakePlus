#!/usr/bin/env bash
# Builds CMake+ Clang: upstream Clang, unmodified source, built with
# instrumented PGO (trained on real C++ builds), ThinLTO and BOLT, then
# packaged as cmakeplus-clang-<version>-linux-x64.tar.xz for
# `cmakeplus toolchain install`. See README.md for the numbers.
#
#   tools/clang-fork/build.sh <work-dir>      # ~6 h on 4 cores, ~40 GB disk
#
# Stages (each is skipped when its output exists, so a failed run resumes):
#   s1    plain Release clang + lld + bolt + compiler-rt, built by the host clang;
#         also the "stock Clang" baseline in bench.sh
#   s2    s1-built clang with IR instrumentation
#   train s2 compiles CMake+ (Debug and Release) -> clang.profdata
#   s3    PGO + ThinLTO clang, linked with --emit-relocs
#   bolt  BOLT instrumentation, a second training run, then layout optimization
#   pkg   the release archive and its .sha256
set -euo pipefail

VERSION=23.1.7
SRC_SHA256=dad1251bcc0b96000c6dc68097b571b7de9794cb77c30c0adbd35d297de6923c
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
W=$(mkdir -p "${1:?usage: build.sh <work-dir>}" && cd "$1" && pwd)
JOBS=${JOBS:-$(nproc)}
COMMON=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DLLVM_TARGETS_TO_BUILD="X86"
  -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF
  -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_DOCS=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF
  -DCLANG_ENABLE_STATIC_ANALYZER=OFF -DCLANG_ENABLE_ARCMT=OFF -DLLVM_PARALLEL_LINK_JOBS=2)

step() { echo; echo "==== $* ($(date +%H:%M:%S))"; }

# ---- source
if [ ! -f "$W/src/llvm/CMakeLists.txt" ]; then
  step "source llvm-project $VERSION"
  tarball="$W/llvm-project-$VERSION.src.tar.xz"
  [ -f "$tarball" ] || curl -fL -o "$tarball" \
    "https://github.com/llvm/llvm-project/releases/download/llvmorg-$VERSION/llvm-project-$VERSION.src.tar.xz"
  echo "$SRC_SHA256  $tarball" | sha256sum -c -
  mkdir -p "$W/src" && tar -xJf "$tarball" -C "$W/src" --strip-components=1
fi

# ---- s1
S1="$W/s1"
if [ ! -x "$S1/bin/clang" ] || [ ! -x "$S1/bin/llvm-bolt" ]; then
  step "s1: plain Release clang"
  cmake -S "$W/src/llvm" -B "$S1" "${COMMON[@]}" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    -DLLVM_USE_LINKER=lld -DLLVM_ENABLE_PROJECTS="clang;lld;bolt" -DLLVM_ENABLE_RUNTIMES=compiler-rt \
    -DCOMPILER_RT_BUILD_SANITIZERS=OFF -DCOMPILER_RT_BUILD_XRAY=OFF -DCOMPILER_RT_BUILD_LIBFUZZER=OFF \
    -DCOMPILER_RT_BUILD_MEMPROF=OFF -DCOMPILER_RT_BUILD_ORC=OFF -DCOMPILER_RT_BUILD_CTX_PROFILE=OFF
  ninja -C "$S1" -j"$JOBS" clang lld llvm-ar llvm-profdata llvm-bolt merge-fdata runtimes
fi
# s1's clang finds its compiler-rt profile runtime in its own resource dir.

# ---- s2: instrumented
S2="$W/s2"
if [ ! -x "$S2/bin/clang" ]; then
  step "s2: instrumented clang"
  cmake -S "$W/src/llvm" -B "$S2" "${COMMON[@]}" -DCMAKE_C_COMPILER="$S1/bin/clang" \
    -DCMAKE_CXX_COMPILER="$S1/bin/clang++" -DLLVM_USE_LINKER=lld -DCMAKE_AR="$S1/bin/llvm-ar" \
    -DCMAKE_RANLIB="$S1/bin/llvm-ranlib" -DLLVM_ENABLE_PROJECTS=clang -DLLVM_BUILD_INSTRUMENTED=IR
  ninja -C "$S2" -j"$JOBS" clang
fi

# ---- train
PROF="$W/clang.profdata"
if [ ! -f "$PROF" ]; then
  step "train: instrumented clang builds CMake+"
  rm -rf "$W/profraw"
  LLVM_PROFILE_FILE="$W/profraw/%m-%p.profraw" "$HERE/train.sh" "$S2/bin" "$W/train-pgo" "$REPO"
  "$S1/bin/llvm-profdata" merge -o "$PROF" "$W"/profraw/*.profraw
fi

# ---- s3: PGO + ThinLTO
S3="$W/s3"
if [ ! -x "$S3/bin/clang" ]; then
  step "s3: PGO + ThinLTO clang"
  cmake -S "$W/src/llvm" -B "$S3" "${COMMON[@]}" -DCMAKE_C_COMPILER="$S1/bin/clang" \
    -DCMAKE_CXX_COMPILER="$S1/bin/clang++" -DLLVM_USE_LINKER=lld -DCMAKE_AR="$S1/bin/llvm-ar" \
    -DCMAKE_RANLIB="$S1/bin/llvm-ranlib" -DLLVM_ENABLE_PROJECTS=clang -DLLVM_ENABLE_LTO=Thin \
    -DLLVM_PROFDATA_FILE="$PROF" -DCMAKE_EXE_LINKER_FLAGS="-Wl,--emit-relocs"
  ninja -C "$S3" -j"$JOBS" clang llvm-ar
fi

# ---- bolt
B="$W/bolt"
CLANG_BIN=$(readlink -f "$S3/bin/clang")
if [ ! -x "$B/clang" ]; then
  step "bolt: instrument, train, optimize"
  rm -rf "$B" && mkdir -p "$B/fdata" "$B/inst/bin"
  "$S1/bin/llvm-bolt" "$CLANG_BIN" -o "$B/inst/bin/clang" -instrument \
    --instrumentation-file="$B/fdata/prof" --instrumentation-file-append-pid --conservative-instrumentation
  for n in clang++ llvm-ar; do ln -sf "$S3/bin/$n" "$B/inst/bin/$n"; done
  ln -sf clang "$B/inst/bin/clang++"
  ln -sfn "$S3/lib" "$B/inst/lib"  # the resource dir (headers) sits next to bin/
  "$HERE/train.sh" "$B/inst/bin" "$W/train-bolt" "$REPO" quick
  "$S1/bin/merge-fdata" "$B"/fdata/prof.* > "$B/clang.fdata"
  "$S1/bin/llvm-bolt" "$CLANG_BIN" -o "$B/clang" -data="$B/clang.fdata" \
    -reorder-blocks=ext-tsp -reorder-functions=cdsort -split-functions -split-all-cold -split-eh \
    -dyno-stats -icf=1 -use-gnu-stack
fi

# ---- pkg
step "pkg"
"$HERE/package.sh" "$W" "$VERSION" "$B/clang" "$S3"
