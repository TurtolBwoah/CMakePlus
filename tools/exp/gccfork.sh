#!/usr/bin/env bash
# Tuned cc1/cc1plus of Ubuntu 24.04's GCC 13: same source and patches, built by Clang with PGO, ThinLTO, mimalloc, BOLT.
#   gccfork.sh <work> <llvm-bin> <cmakeplus-repo> <gcc-src>
set -euo pipefail
W=$(mkdir -p "$1" && cd "$1" && pwd) L=$2 REPO=$3 SRC=$4 JOBS=${JOBS:-$(nproc)}
step() { echo "==== $* ($(date +%H:%M:%S))"; }
CONF=$(gcc-13 -v 2>&1 | sed -n 's/^Configured with: [^ ]* //p')
conf() { # dir cflags ldflags
  [ -f "$1/gcc/cc1plus" ] && return
  mkdir -p "$1"; cd "$1"
  eval "set -- \"$2\" \"$3\" $CONF"
  local cf=$1 lf=$2; shift 2
  local a=() x
  for x in "$@"; do case "$x" in
    -v|--enable-languages=*|--enable-bootstrap|--with-build-config=*|--enable-multilib|--enable-link-serialization*|--enable-libphobos*|--enable-objc-gc*) ;;
    *) a+=("$x") ;; esac; done
  sed -i '/^gcc_cv_lto_plugin=0$/s/0/2/' "$SRC/gcc/configure"  # what it finds when lto-plugin is built first, as Ubuntu does
  CC="$L/clang" CXX="$L/clang++" AR="$L/llvm-ar" RANLIB="$L/llvm-ranlib" NM="$L/llvm-nm" \
  CFLAGS="$cf" CXXFLAGS="$cf" LDFLAGS="-fuse-ld=lld $lf" \
    "$SRC/configure" "${a[@]}" --enable-languages=c,c++ --disable-bootstrap --disable-multilib >conf.log 2>&1 || { tail -30 conf.log; exit 1; }
  # not all-gcc: only cc1 and cc1plus are ours, and libtool cannot link lto-plugin this way
  { make -j"$JOBS" maybe-all-{intl,build-libiberty,build-fixincludes,build-libcpp,zlib,libbacktrace,libcpp,libcody,libdecnumber,libiberty,fixincludes} configure-gcc &&
    make -C gcc -j"$JOBS" CFLAGS="$cf" CXXFLAGS="$cf" cc1 cc1plus; } >make.log 2>&1 || { grep -m5 -B2 -A5 -E 'error:|\*\*\*' make.log; tail -20 make.log; exit 1; }
  ls -la gcc/cc1plus
}
train() { # dir-with-cc1plus work
  local t=$2; rm -rf "$t"; mkdir -p "$t"
  [ -d "$W/fmt" ] || git clone -q --depth 1 -b 12.1.0 https://github.com/fmtlib/fmt "$W/fmt"
  local s cfg
  for cfg in Debug Release; do for s in "$REPO" "$W/fmt"; do
    rm -rf "$t/b"
    cmake -S "$s" -B "$t/b" -G Ninja -DCMAKE_BUILD_TYPE=$cfg -DCMAKE_C_COMPILER=gcc-13 -DCMAKE_CXX_COMPILER=g++-13 -DFMT_TEST=ON \
      -DCMAKE_C_FLAGS="-B$1/" -DCMAKE_CXX_FLAGS="-B$1/" >/dev/null
    ninja -C "$t/b" -j"$JOBS" >"$t/log" || { tail "$t/log"; exit 1; }
  done; done
}
B="-O2 -g0 -Wno-everything -fbracket-depth=1024"
step plain;   (conf "$W/plain" "$B" "")
[ -n "${ONLY_PLAIN:-}" ] && exit 0
step inst;    (conf "$W/inst" "$B -fprofile-generate" "-fprofile-generate")
if [ ! -f "$W/gcc.profdata" ]; then
  step train; mkdir -p "$W/raw" "$W/i"; cp "$W/inst/gcc/"{cc1,cc1plus} "$W/i/"
  LLVM_PROFILE_FILE="$W/raw/%8m.profraw" train "$W/i" "$W/tr"
  "$L/llvm-profdata" merge -o "$W/gcc.profdata" "$W"/raw/*.profraw
fi
if [ ! -f "$W/mi/b/mimalloc.o" ]; then
  git clone -q --depth 1 -b v2.2.4 https://github.com/microsoft/mimalloc "$W/mi"
  cmake -S "$W/mi" -B "$W/mi/b" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$L/clang" -DMI_BUILD_TESTS=OFF -DMI_BUILD_SHARED=OFF -DMI_BUILD_OBJECT=ON >/dev/null
  ninja -C "$W/mi/b" >/dev/null
fi
P="-fprofile-use=$W/gcc.profdata -flto=thin"
step pgo;     (conf "$W/pgo" "$B $P" "$P -no-pie -Wl,--emit-relocs")
step pgomi;   (conf "$W/pgomi" "$B $P" "$P -no-pie -Wl,--emit-relocs $W/mi/b/mimalloc.o")
step bolt
mkdir -p "$W/bi" "$W/bo" "$W/fd"
for x in cc1plus cc1; do
  "$L/llvm-bolt" "$W/pgomi/gcc/$x" -o "$W/bi/$x" --instrument --instrumentation-file-append-pid --instrumentation-file="$W/fd/$x" >"$W/bolt-i-$x.log" 2>&1 || { tail -20 "$W/bolt-i-$x.log"; exit 1; }
done
rm -f "$W"/fd/*; JOBS=$JOBS train "$W/bi" "$W/tr"
for x in cc1plus cc1; do
  "$L/merge-fdata" "$W/fd/$x".* > "$W/$x.fdata" 2>/dev/null
  "$L/llvm-bolt" "$W/pgomi/gcc/$x" -o "$W/bo/$x" --data "$W/$x.fdata" --reorder-blocks=ext-tsp --reorder-functions=cdsort \
    --split-functions --split-all-cold --split-eh --dyno-stats --icf=1 --use-gnu-stack >"$W/bolt-$x.log" 2>&1 || { tail -20 "$W/bolt-$x.log"; exit 1; }
done
step done
