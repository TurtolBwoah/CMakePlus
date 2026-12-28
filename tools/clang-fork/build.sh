#!/usr/bin/env bash
# Builds Kestrel Clang: upstream Clang, unmodified source, built with
# instrumented PGO plus context-sensitive PGO (both trained on real C++ builds),
# ThinLTO, hot/cold code splitting, and the mimalloc allocator linked in, then
# packaged as cmakeplus-clang-<version>-<build>-linux-x64.tar.xz for
# `kestrel toolchain install`.
# See README.md for the numbers.
#
#   tools/clang-fork/build.sh <work-dir>      # ~4 h on 4 cores, ~40 GB disk
#
# Stages (each is skipped when its output exists, so a failed run resumes):
#   s1    plain Release clang + lld + compiler-rt, built by the host clang;
#         also the "stock Clang" baseline in bench.sh
#   s2    s1-built clang with IR instrumentation
#   train s2 compiles Kestrel (Debug and Release) -> clang.profdata
#   s2cs  PGO + ThinLTO clang with context-sensitive (post-inlining) instrumentation
#   trcs  s2cs compiles Kestrel again -> clang-cs.profdata (both profiles merged)
#   mi    mimalloc (static, overrides malloc: clang allocates a lot)
#   s3    CS-PGO + ThinLTO clang, cold code split out, with mimalloc
#   lld   LLVM's linker with mimalloc, plain Release, built by s3: LTO needs the
#         lld of the same LLVM version, and few systems have it
#   pkg   the release archive and its .sha256
#
# REUSE=<published cmakeplus-clang-*.tar.xz> takes clang from that archive and
# runs only mi, lld and pkg (under an hour): for a build that changes just what
# is packaged next to clang.
# BOLT is left out: instrumenting clang needs more than 15 GB of RAM, and
# sampled BOLT without LBR (as in VMs) made clang slower. Worth retrying on
# hardware with LBR (perf record -b).
set -euo pipefail

VERSION=23.1.7
BUILD=3   # our build number of this LLVM version; bump when the recipe changes
MIMALLOC_TAG=v2.2.4
MIMALLOC_COMMIT=fbd8b99c2b828428947d70fdc046bb55609be93e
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

S1="$W/s1" S3="$W/s3"
if [ -n "${REUSE:-}" ]; then
  S3="$W/reuse-$(basename "$REUSE" .tar.xz)"  # not s3: a full build must not take it for its own
  [ -x "$S3/bin/clang" ] || { mkdir -p "$S3" && tar -xJf "$REUSE" -C "$S3" --strip-components=1; }
  S1=$S3
else

# ---- s1
if [ ! -x "$S1/bin/clang" ] || [ ! -x "$S1/bin/llvm-profdata" ]; then
  step "s1: plain Release clang"
  cmake -S "$W/src/llvm" -B "$S1" "${COMMON[@]}" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    -DLLVM_USE_LINKER=lld -DLLVM_ENABLE_PROJECTS="clang;lld" -DLLVM_ENABLE_RUNTIMES=compiler-rt \
    -DCOMPILER_RT_BUILD_SANITIZERS=OFF -DCOMPILER_RT_BUILD_XRAY=OFF -DCOMPILER_RT_BUILD_LIBFUZZER=OFF \
    -DCOMPILER_RT_BUILD_MEMPROF=OFF -DCOMPILER_RT_BUILD_ORC=OFF -DCOMPILER_RT_BUILD_CTX_PROFILE=OFF
  ninja -C "$S1" -j"$JOBS" clang lld llvm-ar llvm-ranlib llvm-profdata runtimes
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
  step "train: instrumented clang builds Kestrel"
  rm -rf "$W/profraw"
  LLVM_PROFILE_FILE="$W/profraw/%m-%p.profraw" "$HERE/train.sh" "$S2/bin" "$W/train-pgo" "$REPO"
  "$S1/bin/llvm-profdata" merge -o "$PROF" "$W"/profraw/*.profraw
fi

# ---- s2cs: PGO build instrumented after inlining (context-sensitive PGO)
S2CS="$W/s2cs"
if [ ! -x "$S2CS/bin/clang" ]; then
  step "s2cs: PGO clang with context-sensitive instrumentation"
  cmake -S "$W/src/llvm" -B "$S2CS" "${COMMON[@]}" -DCMAKE_C_COMPILER="$S1/bin/clang" \
    -DCMAKE_CXX_COMPILER="$S1/bin/clang++" -DLLVM_USE_LINKER=lld -DCMAKE_AR="$S1/bin/llvm-ar" \
    -DCMAKE_RANLIB="$S1/bin/llvm-ranlib" -DLLVM_ENABLE_PROJECTS=clang -DLLVM_ENABLE_LTO=Thin \
    -DLLVM_PROFDATA_FILE="$PROF" -DLLVM_BUILD_INSTRUMENTED=CSIR
  ninja -C "$S2CS" -j"$JOBS" clang
fi

# ---- trcs
CSPROF="$W/clang-cs.profdata"
if [ ! -f "$CSPROF" ]; then
  step "trcs: context-sensitive training"
  rm -rf "$W/csraw"
  LLVM_PROFILE_FILE="$W/csraw/%m-%p.profraw" "$HERE/train.sh" "$S2CS/bin" "$W/train-cs" "$REPO"
  "$S1/bin/llvm-profdata" merge -o "$CSPROF" "$W"/csraw/*.profraw "$PROF"
fi

fi  # REUSE

# ---- mi: mimalloc
MI="$W/mimalloc"
if [ ! -f "$MI/build/mimalloc.o" ]; then
  step "mi: mimalloc $MIMALLOC_TAG"
  rm -rf "$MI"
  git clone -q --depth 1 -b "$MIMALLOC_TAG" https://github.com/microsoft/mimalloc "$MI"
  [ "$(git -C "$MI" rev-parse HEAD)" = "$MIMALLOC_COMMIT" ] || { echo "mimalloc $MIMALLOC_TAG is not $MIMALLOC_COMMIT"; exit 1; }
  cmake -S "$MI" -B "$MI/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$S1/bin/clang" \
    -DMI_BUILD_TESTS=OFF -DMI_BUILD_SHARED=OFF -DMI_BUILD_OBJECT=ON
  ninja -C "$MI/build"
fi

# ---- s3: CS-PGO + ThinLTO + code splitting + mimalloc
if [ ! -x "$S3/bin/clang" ]; then
  step "s3: CS-PGO + ThinLTO clang with mimalloc"
  # mimalloc.o first on the link line, so its malloc/free win (mimalloc's static override).
  # -fsplit-machine-functions + keep-text-section-prefix: cold blocks out of hot functions,
  # hot functions grouped. CHR is off: with the CS profile it went quadratic on one module.
  cmake -S "$W/src/llvm" -B "$S3" "${COMMON[@]}" -DCMAKE_C_COMPILER="$S1/bin/clang" \
    -DCMAKE_CXX_COMPILER="$S1/bin/clang++" -DLLVM_USE_LINKER=lld -DCMAKE_AR="$S1/bin/llvm-ar" \
    -DCMAKE_RANLIB="$S1/bin/llvm-ranlib" -DLLVM_ENABLE_PROJECTS=clang -DLLVM_ENABLE_LTO=Thin \
    -DLLVM_PROFDATA_FILE="$CSPROF" -DCMAKE_C_FLAGS=-fsplit-machine-functions \
    -DCMAKE_CXX_FLAGS=-fsplit-machine-functions -DCMAKE_EXE_LINKER_FLAGS="$MI/build/mimalloc.o \
    -fuse-ld=lld -Wl,-z,keep-text-section-prefix -Wl,-mllvm,-enable-chr=false"
  ninja -C "$S3" -j"$JOBS" clang llvm-ar
fi

# ---- lld
LLD="$W/lld"
if [ ! -x "$LLD/bin/lld" ]; then
  step "lld: the linker, with mimalloc"
  cmake -S "$W/src/llvm" -B "$LLD" "${COMMON[@]}" -DCMAKE_C_COMPILER="$S3/bin/clang" \
    -DCMAKE_CXX_COMPILER="$S3/bin/clang++" -DLLVM_USE_LINKER=lld -DCMAKE_AR="$S3/bin/llvm-ar" \
    -DCMAKE_RANLIB="$S3/bin/llvm-ranlib" -DLLVM_ENABLE_PROJECTS=lld \
    -DCMAKE_EXE_LINKER_FLAGS="$MI/build/mimalloc.o"
  ninja -C "$LLD" -j"$JOBS" lld
fi

# ---- pkg
step "pkg"
"$HERE/package.sh" "$W" "$VERSION-$BUILD" "$(readlink -f "$S3/bin/clang")" "$S3" "$LLD/bin/lld"
