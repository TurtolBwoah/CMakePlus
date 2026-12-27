#!/usr/bin/env bash
# Windows x64 build of CMake+ Clang (clang-cl), the same recipe as build.sh:
# upstream Clang plus the patches in patches/, instrumented PGO plus context-sensitive
# PGO trained on CMake+ builds, ThinLTO, and a faster allocator. Differences:
# rpmalloc (LLVM's in-tree LLVM_ENABLE_RPMALLOC) replaces the Windows CRT heap
# instead of mimalloc, and there is no hot/cold function splitting (ELF only).
#
# Runs in Git Bash inside a Visual Studio x64 developer environment, one stage
# per call so each fits a CI job (.github/workflows/clang-fork-windows.yml):
#   build-windows.sh <work-dir> s1     plain clang-cl + lld + profile runtime, built by VS's clang-cl
#   build-windows.sh <work-dir> pgo    instrumented clang-cl builds CMake+ -> clang.profdata
#   build-windows.sh <work-dir> cs     PGO + ThinLTO, context-sensitive training -> clang-cs.profdata
#   build-windows.sh <work-dir> final  CS-PGO + ThinLTO + rpmalloc clang-cl, lld, then the .zip
#   build-windows.sh <work-dir> lld    only lld and the .zip, around the clang-cl of a published
#                                      zip unpacked in <work-dir>/base
# Each stage needs the previous stages' outputs in <work-dir>: s1/ (the tools),
# clang.profdata, clang-cs.profdata.
set -euo pipefail

VERSION=23.1.7
BUILD=4   # matches build.sh's build number: the same release
SRC_SHA256=dad1251bcc0b96000c6dc68097b571b7de9794cb77c30c0adbd35d297de6923c
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cygpath -m "$(cd "$HERE/../.." && pwd)")
mkdir -p "${1:?usage: build-windows.sh <work-dir> <stage>}"
W=$(cygpath -m "$(cd "$1" && pwd)")
STAGE=${2:?stage: s1, pgo, cs, final or lld}
JOBS=${JOBS:-$(nproc)}
MAJOR=${VERSION%%.*}
S1="$W/s1"
COMMON=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DLLVM_TARGETS_TO_BUILD=X86
  -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF
  -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_DOCS=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_ZLIB=OFF
  -DLLVM_ENABLE_LIBXML2=OFF -DCLANG_ENABLE_STATIC_ANALYZER=OFF -DCLANG_ENABLE_ARCMT=OFF
  -DLLVM_PARALLEL_LINK_JOBS=2)
# Stages after s1 are built by s1's clang-cl and linked by its lld-link.
WITH_S1=(-DCMAKE_C_COMPILER="$S1/bin/clang-cl.exe" -DCMAKE_CXX_COMPILER="$S1/bin/clang-cl.exe"
  -DCMAKE_LINKER="$S1/bin/lld-link.exe" -DCMAKE_AR="$S1/bin/llvm-lib.exe")

step() { echo; echo "==== $* ($(date +%H:%M:%S))"; }

source_tree() {
  [ -f "$W/src/llvm/CMakeLists.txt" ] && return
  step "source llvm-project $VERSION"
  local tarball="$W/llvm-project-$VERSION.src.tar.xz"
  [ -f "$tarball" ] || curl -fsSL -o "$tarball" \
    "https://github.com/llvm/llvm-project/releases/download/llvmorg-$VERSION/llvm-project-$VERSION.src.tar.xz"
  echo "$SRC_SHA256  $tarball" | sha256sum -c -
  # Only what the build reads. Tests and three mlgo scripts are symlinks, which
  # Git Bash's tar cannot create.
  mkdir -p "$W/src"
  local p=llvm-project-$VERSION.src
  local m=$p/llvm/utils/mlgo-utils
  tar --force-local -xJf "$tarball" -C "$W/src" --strip-components=1 --exclude='*/test/*' --exclude='*/unittests/*' \
    --exclude="$m/combine_training_corpus.py" --exclude="$m/extract_ir.py" --exclude="$m/make_corpus.py" \
    "$p/llvm" "$p/clang" "$p/lld" "$p/compiler-rt" "$p/cmake" "$p/third-party" "$p/runtimes" "$p/libunwind" "$p/libc"
  # tr: Git may have checked the patches out with CRLF line ends.
  for p in "$HERE"/patches/*.patch; do tr -d '\r' < "$p" | patch -d "$W/src" -p1; done
}

# The CMake+ builds that train the profiles (as train.sh, with clang-cl).
train() {
  local bin=$1 dir=$2
  mkdir -p "$dir"
  for cfg in Debug Release; do
    rm -rf "$dir/$cfg"
    cmake -S "$REPO" -B "$dir/$cfg" -G Ninja -DCMAKE_BUILD_TYPE="$cfg" \
      -DCMAKE_C_COMPILER="$bin/clang-cl.exe" -DCMAKE_CXX_COMPILER="$bin/clang-cl.exe" >"$dir/$cfg.log" 2>&1 ||
      { tail -40 "$dir/$cfg.log"; return 1; }
    ninja -C "$dir/$cfg" -j"$JOBS" >"$dir/$cfg.log" 2>&1 || { tail -60 "$dir/$cfg.log"; return 1; }
  done
  # The CMake+ it just built builds a copy of CMake+: that uses precompiled headers, as users' builds do.
  rm -rf "$dir/self" && git -C "$REPO" worktree add -f --detach "$dir/self" >/dev/null
  for cfg in debug release; do
    CMAKEPLUS_CLANG_DIR="${bin%/bin}" CMAKEPLUS_TOOLCHAIN=cmakeplus-clang CMAKEPLUS_CACHE_DIR="$dir/cache-$cfg" \
      "$dir/Release/bin/cmakeplus.exe" -C "$dir/self" build -c "$cfg" >"$dir/self-$cfg.log" 2>&1 ||
      { tail -60 "$dir/self-$cfg.log"; return 1; }
  done
}

# lld-link and llvm-lib (LTO needs the ones of clang's own LLVM version), built
# by CMake+ Clang ($1: folder with bin/clang-cl.exe), then the release zip.
lld_and_package() {
  local clang=$1
  local host; host="$(cygpath -m "$VSINSTALLDIR")/VC/Tools/Llvm/x64/bin"
  step "lld: lld-link and llvm-lib with rpmalloc"
  cmake -S "$W/src/llvm" -B "$W/blld" "${COMMON[@]}" -DCMAKE_C_COMPILER="$clang/bin/clang-cl.exe" \
    -DCMAKE_CXX_COMPILER="$clang/bin/clang-cl.exe" -DCMAKE_LINKER="$host/lld-link.exe" \
    -DLLVM_ENABLE_PROJECTS=lld -DLLVM_ENABLE_RPMALLOC=ON
  ninja -C "$W/blld" -j"$JOBS" lld llvm-lib
  step "pkg"
  local name=cmakeplus-clang-$VERSION-$BUILD-windows-x64
  local root="$W/pkg/$name"
  rm -rf "$W/pkg" && mkdir -p "$root/bin" "$root/lib/clang/$MAJOR"
  cp "$clang/bin/clang-cl.exe" "$W/blld/bin/lld-link.exe" "$W/blld/bin/llvm-lib.exe" "$root/bin/"
  cp -r "$clang/lib/clang/$MAJOR/include" "$root/lib/clang/$MAJOR/"
  # For profile-guided builds of users' programs.
  if [ -d "$S1" ]; then
    mkdir -p "$root/lib/clang/$MAJOR/lib/windows"
    cp "$S1/lib/clang/$MAJOR/lib/windows/clang_rt.profile-x86_64.lib" "$root/lib/clang/$MAJOR/lib/windows/"
    cp "$S1/bin/llvm-profdata.exe" "$root/bin/"
  fi
  cp "$W/src/llvm/LICENSE.TXT" "$root/LICENSE.TXT"
  cat > "$root/README.txt" <<TXT
CMake+ Clang $VERSION-$BUILD for Windows: clang-cl from upstream LLVM/Clang $VERSION,
with small patches that do nothing unless CMake+ asks for them, built with
profile-guided optimization (plain and context-sensitive), ThinLTO and the
rpmalloc allocator, so it compiles faster, with the lld-link, llvm-lib,
llvm-profdata and profile runtime of the same version.
It uses the Visual Studio (or Build Tools) headers and libraries.
Recipe and measurements: tools/clang-fork in https://github.com/TurtolBwoah/CMakePlus
TXT
  "$root/bin/clang-cl.exe" --version | head -1
  "$root/bin/lld-link.exe" --version
  (cd "$W/pkg" && rm -f "$W/$name.zip" && 7z a -tzip -mx=9 "$W/$name.zip" "$name" >/dev/null)
  (cd "$W" && sha256sum "$name.zip" > "$name.zip.sha256" && cat "$name.zip.sha256")
  ls -la "$W/$name.zip"
}

case "$STAGE" in
s1)
  source_tree
  step "s1: plain Release clang-cl, built by Visual Studio's clang-cl"
  HOST="$(cygpath -m "$VSINSTALLDIR")/VC/Tools/Llvm/x64/bin"
  cmake -S "$W/src/llvm" -B "$W/b1" "${COMMON[@]}" -DCMAKE_C_COMPILER="$HOST/clang-cl.exe" \
    -DCMAKE_CXX_COMPILER="$HOST/clang-cl.exe" -DCMAKE_LINKER="$HOST/lld-link.exe" \
    -DLLVM_ENABLE_PROJECTS="clang;lld" -DLLVM_ENABLE_RUNTIMES=compiler-rt \
    -DCOMPILER_RT_BUILD_SANITIZERS=OFF -DCOMPILER_RT_BUILD_XRAY=OFF -DCOMPILER_RT_BUILD_LIBFUZZER=OFF \
    -DCOMPILER_RT_BUILD_MEMPROF=OFF -DCOMPILER_RT_BUILD_ORC=OFF -DCOMPILER_RT_BUILD_CTX_PROFILE=OFF \
    -DCMAKE_INSTALL_PREFIX="$S1"
  ninja -C "$W/b1" -j"$JOBS" clang lld llvm-lib llvm-ar llvm-profdata runtimes
  # Just the tools later stages use, plus clang's resource dir (headers, profile runtime).
  mkdir -p "$S1/bin" "$S1/lib/clang"
  for t in clang-cl clang lld-link llvm-lib llvm-ar llvm-profdata; do cp "$W/b1/bin/$t.exe" "$S1/bin/"; done
  cp -r "$W/b1/lib/clang/$MAJOR" "$S1/lib/clang/"
  ls "$S1/lib/clang/$MAJOR/lib/windows"
  "$S1/bin/clang-cl.exe" --version
  ;;
pgo)
  source_tree
  step "s2: instrumented clang-cl"
  cmake -S "$W/src/llvm" -B "$W/b2" "${COMMON[@]}" "${WITH_S1[@]}" -DLLVM_ENABLE_PROJECTS=clang \
    -DLLVM_BUILD_INSTRUMENTED=IR
  ninja -C "$W/b2" -j"$JOBS" clang
  step "train: instrumented clang-cl builds CMake+"
  rm -rf "$W/profraw"
  LLVM_PROFILE_FILE="$W/profraw/%m-%p.profraw" train "$W/b2/bin" "$W/train-pgo"
  "$S1/bin/llvm-profdata.exe" merge -o "$W/clang.profdata" "$W"/profraw/*.profraw
  ls -la "$W/clang.profdata"
  ;;
cs)
  source_tree
  step "s2cs: PGO + ThinLTO clang-cl with context-sensitive instrumentation"
  # With lld-link, LLVM's cmake passes the CS flags to the compiles only, but
  # the CS instrumentation (and later its use) happens in the ThinLTO link.
  # (-lto-..., not /lto-...: Git Bash would turn /lto-... into a path.) The
  # runtime must be loaded before LTO runs, or LTO drops the variables it needs.
  cmake -S "$W/src/llvm" -B "$W/b2cs" "${COMMON[@]}" "${WITH_S1[@]}" -DLLVM_ENABLE_PROJECTS=clang \
    -DLLVM_ENABLE_LTO=Thin -DLLVM_PROFDATA_FILE="$W/clang.profdata" -DLLVM_BUILD_INSTRUMENTED=CSIR \
    -DCMAKE_EXE_LINKER_FLAGS="-lto-cs-profile-generate -include:__llvm_profile_runtime $S1/lib/clang/$MAJOR/lib/windows/clang_rt.profile-x86_64.lib"
  ninja -C "$W/b2cs" -j"$JOBS" clang
  step "trcs: context-sensitive training"
  rm -rf "$W/csraw"
  LLVM_PROFILE_FILE="$W/csraw/%m-%p.profraw" train "$W/b2cs/bin" "$W/train-cs"
  "$S1/bin/llvm-profdata.exe" merge -o "$W/clang-cs.profdata" "$W"/csraw/*.profraw "$W/clang.profdata"
  ls -la "$W/clang-cs.profdata"
  ;;
final)
  source_tree
  step "s3: CS-PGO + ThinLTO clang-cl with rpmalloc"
  # LLVM_ENABLE_RPMALLOC links the in-tree rpmalloc in place of the CRT heap
  # (and the static CRT, which that needs).
  cmake -S "$W/src/llvm" -B "$W/b3" "${COMMON[@]}" "${WITH_S1[@]}" -DLLVM_ENABLE_PROJECTS=clang \
    -DLLVM_ENABLE_LTO=Thin -DLLVM_PROFDATA_FILE="$W/clang-cs.profdata" -DLLVM_ENABLE_RPMALLOC=ON \
    -DCMAKE_EXE_LINKER_FLAGS="-lto-cs-profile-file:$W/clang-cs.profdata"
  ninja -C "$W/b3" -j"$JOBS" clang
  lld_and_package "$W/b3"
  ;;
lld)
  source_tree
  lld_and_package "$W/base"
  ;;
*) echo "unknown stage $STAGE"; exit 2 ;;
esac
