#!/usr/bin/env bash
# Builds Windhover Clang: upstream Clang plus the patches in patches/ (each does
# nothing unless its option is given), built with instrumented PGO and
# context-sensitive PGO (both trained on real C++ builds), ThinLTO, at a fixed
# address, with the mimalloc allocator linked in, then reordered by BOLT and
# packaged as kestrel-clang-<version>-<build>-linux-x64.tar.xz for
# `wind toolchain install`. See README.md for the numbers.
#
#   tools/clang-fork/build.sh <work-dir>      # ~3 h on 4 cores, ~50 GB disk
#
# Stages (each is skipped when its output exists, so a failed run resumes):
#   s1    the official LLVM release of the same version: the compiler, linker,
#         profile tools and BOLT that build everything else
#   s2    clang with IR instrumentation
#   train s2 compiles Windhover and protobuf (train.sh) -> clang.profdata
#   s2cs  PGO + ThinLTO clang with context-sensitive (post-inlining) instrumentation
#   trcs  s2cs compiles them again -> clang-cs.profdata (both profiles merged)
#   mi    mimalloc (static, overrides malloc: clang allocates a lot)
#   s3    CS-PGO + ThinLTO clang at a fixed address, with mimalloc
#   bolt  s3 instrumented by BOLT compiles them once more -> bolt/clang, with
#         hot code laid out in the order it runs. Needs 14 GB of memory.
#   lld   LLVM's linker with mimalloc, plain Release, built by s3: LTO needs the
#         lld of the same LLVM version, and few systems have it
#   tpde  the TPDE plugin (a fast code generator for debug builds)
#   edit  the plugin that compiles single functions (function_edits)
#   pkg   the release archive and its .sha256
set -euo pipefail

VERSION=23.1.7
BUILD=5   # our build number of this LLVM version; bump when the recipe changes (Windows is at 3)
SRC_SHA256=dad1251bcc0b96000c6dc68097b571b7de9794cb77c30c0adbd35d297de6923c
S1_SHA256=18d3b71c62d87d2593e10fb8043b2c7484f3467fd2628c0055ff4629bfe48d78
MIMALLOC_TAG=v2.2.4
MIMALLOC_COMMIT=fbd8b99c2b828428947d70fdc046bb55609be93e
TPDE_COMMIT=0f48fc63dad71364ad91c10c6de69cd56e7fc6da
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
W=$(mkdir -p "${1:?usage: build.sh <work-dir>}" && cd "$1" && pwd)
JOBS=${JOBS:-$(nproc)}
S1="$W/s1"
COMMON=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DLLVM_TARGETS_TO_BUILD="X86"
  -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF
  -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_DOCS=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF
  -DCLANG_ENABLE_STATIC_ANALYZER=OFF -DCLANG_ENABLE_OBJC_REWRITER=OFF -DLLVM_PARALLEL_LINK_JOBS=2
  -DLLVM_USE_LINKER=lld -DCMAKE_C_COMPILER="$S1/bin/clang" -DCMAKE_CXX_COMPILER="$S1/bin/clang++"
  -DCMAKE_AR="$S1/bin/llvm-ar" -DCMAKE_RANLIB="$S1/bin/llvm-ranlib"
  -DLLVM_TABLEGEN="$S1/bin/llvm-tblgen" -DCLANG_TABLEGEN="$S1/bin/clang-tblgen")

step() { echo; echo "==== $* ($(date +%H:%M:%S))"; }

fetch() {  # url sha256 file
  [ -f "$3" ] || curl -fL -o "$3" "$1"
  echo "$2  $3" | sha256sum -c -
}
RELEASE="https://github.com/llvm/llvm-project/releases/download/llvmorg-$VERSION"

# ---- source
if [ ! -f "$W/src/.patched" ]; then
  step "source llvm-project $VERSION"
  fetch "$RELEASE/llvm-project-$VERSION.src.tar.xz" $SRC_SHA256 "$W/llvm-project-$VERSION.src.tar.xz"
  rm -rf "$W/src" && mkdir -p "$W/src"
  tar -xJf "$W/llvm-project-$VERSION.src.tar.xz" -C "$W/src" --strip-components=1
  for p in "$HERE"/patches/*.patch; do patch -d "$W/src" -p1 < "$p"; done
  touch "$W/src/.patched"
fi

# ---- s1
if [ ! -f "$S1/.complete" ]; then
  step "s1: official LLVM $VERSION"
  fetch "$RELEASE/LLVM-$VERSION-Linux-X64.tar.xz" $S1_SHA256 "$W/s1.tar.xz"
  mkdir -p "$S1"
  # All of LLVM and Clang: TPDE's CMake checks that every library and tool is there.
  tar -xJf "$W/s1.tar.xz" -C "$S1" --strip-components=1 --exclude='*flang*' --exclude='*lldb*' \
    --exclude='*mlir*' --exclude='*MLIR*' --exclude='*/share/*'
  rm "$W/s1.tar.xz"
  touch "$S1/.complete"
fi

# ---- s2: instrumented
S2="$W/s2"
if [ ! -x "$S2/bin/clang" ]; then
  step "s2: instrumented clang"
  cmake -S "$W/src/llvm" -B "$S2" "${COMMON[@]}" -DLLVM_ENABLE_PROJECTS=clang -DLLVM_BUILD_INSTRUMENTED=IR
  ninja -C "$S2" -j"$JOBS" clang
fi

# ---- train
PROF="$W/clang.profdata"
if [ ! -f "$PROF" ]; then
  step "train: instrumented clang builds Windhover and protobuf"
  rm -rf "$W/profraw"
  # %4m: all processes add up in four files; one file each would take over 30 GB.
  LLVM_PROFILE_FILE="$W/profraw/%4m.profraw" "$HERE/train.sh" "$S2/bin" "$W/train-pgo" "$REPO"
  "$S1/bin/llvm-profdata" merge -o "$PROF" "$W"/profraw/*.profraw
fi

# ---- s2cs: PGO build instrumented after inlining (context-sensitive PGO)
S2CS="$W/s2cs"
if [ ! -x "$S2CS/bin/clang" ]; then
  step "s2cs: PGO clang with context-sensitive instrumentation"
  cmake -S "$W/src/llvm" -B "$S2CS" "${COMMON[@]}" -DLLVM_ENABLE_PROJECTS=clang -DLLVM_ENABLE_LTO=Thin \
    -DLLVM_PROFDATA_FILE="$PROF" -DLLVM_BUILD_INSTRUMENTED=CSIR
  ninja -C "$S2CS" -j"$JOBS" clang
fi

# ---- trcs
CSPROF="$W/clang-cs.profdata"
if [ ! -f "$CSPROF" ]; then
  step "trcs: context-sensitive training"
  rm -rf "$W/csraw"
  LLVM_PROFILE_FILE="$W/csraw/%4m.profraw" "$HERE/train.sh" "$S2CS/bin" "$W/train-cs" "$REPO"
  "$S1/bin/llvm-profdata" merge -o "$CSPROF" "$W"/csraw/*.profraw "$PROF"
fi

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

# ---- s3: CS-PGO + ThinLTO + mimalloc
S3="$W/s3"
if [ ! -x "$S3/bin/clang" ]; then
  step "s3: CS-PGO + ThinLTO clang with mimalloc"
  # mimalloc.o first on the link line, so its malloc/free win (mimalloc's static override).
  # -no-pie: clang has 160,000 addresses that a position-independent program fixes up at every
  # start. --emit-relocs is for BOLT, which also splits cold code off, so no
  # -fsplit-machine-functions: BOLT skips functions that are already split.
  # CHR is off: with the CS profile it went quadratic on one module.
  cmake -S "$W/src/llvm" -B "$S3" "${COMMON[@]}" -DLLVM_ENABLE_PROJECTS=clang -DLLVM_ENABLE_LTO=Thin \
    -DLLVM_PROFDATA_FILE="$CSPROF" -DCMAKE_EXE_LINKER_FLAGS="$MI/build/mimalloc.o -fuse-ld=lld -no-pie -Wl,--emit-relocs \
    -Wl,-z,keep-text-section-prefix -Wl,-mllvm,-enable-chr=false"
  ninja -C "$S3" -j"$JOBS" clang llvm-ar llvm-profdata
fi

# ---- bolt
B="$W/bolt"
if [ ! -x "$B/clang" ]; then
  step "bolt: s3 instrumented by BOLT builds Windhover and protobuf"
  rm -rf "$B" && mkdir -p "$B/i/bin" "$B/i/lib" "$B/fdata"
  ln -s "$S3/lib/clang" "$B/i/lib/clang"
  ln -s clang "$B/i/bin/clang++"
  # Leave out what the PGO training never ran (the linker put it in .text.unlikely): with all
  # 150,000 functions BOLT swaps for half an hour. BOLT numbers local names: f/1, f/2, ...
  nm -f sysv "$S3/bin/clang" | tr -d ' ' | awk -F'|' '$4 == "FUNC" && $7 != ".text.unlikely" \
    { print $3 == "t" ? $1 "/" ++n[$1] : $1 }' > "$B/functions"
  "$S1/bin/llvm-bolt" "$S3/bin/clang" -o "$B/i/bin/clang" --instrument --funcs-file-no-regex="$B/functions" \
    --instrumentation-file="$B/fdata/p" --instrumentation-file-append-pid
  "$HERE/merge-fdata.sh" "$S1/bin/merge-fdata" "$B/fdata" "$B/clang.fdata" &
  "$HERE/train.sh" "$B/i/bin" "$W/train-bolt" "$REPO" || { touch "$B/fdata.stop"; exit 1; }
  touch "$B/fdata.stop"
  wait $!
  step "bolt: reorder"
  "$S1/bin/llvm-bolt" "$S3/bin/clang" -o "$B/clang.tmp" --data "$B/clang.fdata" --reorder-blocks=ext-tsp \
    --reorder-functions=cdsort --split-functions --split-all-cold --split-eh --icf=1 --use-gnu-stack
  mv "$B/clang.tmp" "$B/clang"
fi

# ---- lld
LLD="$W/lld"
if [ ! -x "$LLD/bin/lld" ]; then
  step "lld: the linker, with mimalloc"
  cmake -S "$W/src/llvm" -B "$LLD" "${COMMON[@]}" -DLLVM_ENABLE_PROJECTS=lld \
    -DCMAKE_EXE_LINKER_FLAGS="$MI/build/mimalloc.o -no-pie"
  ninja -C "$LLD" -j"$JOBS" lld
fi

# ---- tpde
TPDE="$W/tpde"
if [ ! -f "$TPDE/tpde-plugin.so" ]; then
  step "tpde: the TPDE plugin"
  rm -rf "$TPDE" && git clone -q https://github.com/tpde2/tpde "$TPDE/src"
  git -C "$TPDE/src" checkout -q "$TPDE_COMMIT"
  git -C "$TPDE/src" submodule update -q --init deps/args deps/disarm deps/fadec deps/spdlog
  for p in "$HERE"/tpde/*.patch; do patch -d "$TPDE/src" -p1 < "$p"; done
  cmake -S "$TPDE/src" -B "$TPDE/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DTPDE_INCLUDE_TESTS=OFF -DTPDE_LOGGING=OFF -DCMAKE_INSTALL_LIBDIR=lib \
    -DTPDE_LINK_LLVM_STATIC=ON \
    -DLLVM_DIR="$S1/lib/cmake/llvm" -DCMAKE_C_COMPILER="$S1/bin/clang" -DCMAKE_CXX_COMPILER="$S1/bin/clang++"
  ninja -C "$TPDE/build" -j"$JOBS" tpde-plugin
  cp "$(find "$TPDE/build" -name tpde-plugin.so)" "$TPDE/"
fi

# ---- edit
if [ ! -f "$W/edit-plugin.so" ] || [ "$HERE/edit/edit-plugin.cpp" -nt "$W/edit-plugin.so" ]; then
  step "edit: the plugin for function_edits"
  "$S1/bin/clang++" -std=c++20 -O2 -fPIC -shared -fno-rtti -fvisibility=hidden -isystem "$S1/include" \
    "$HERE/edit/edit-plugin.cpp" -o "$W/edit-plugin.so"
fi

# ---- pkg
step "pkg"
"$HERE/package.sh" "$W" "$VERSION-$BUILD"
