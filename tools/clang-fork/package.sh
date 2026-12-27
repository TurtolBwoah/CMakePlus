#!/usr/bin/env bash
# Packs Kestrel Clang: bin/clang (+ clang++, clang-cpp), lld (+ ld.lld), llvm-ar (+ llvm-ranlib),
# Clang's resource headers and the LLVM license, as a reproducible tar.xz.
#   package.sh <work-dir> <version>-<build> <clang-binary> <llvm-build-dir> <lld-binary>
set -euo pipefail
W=$1 VERSION=$2 CLANG=$3 BUILD=$4 LLD=$5
NAME=cmakeplus-clang-$VERSION-linux-x64
ROOT="$W/pkg/$NAME"
MAJOR=${VERSION%%.*}
rm -rf "$W/pkg" && mkdir -p "$ROOT/bin" "$ROOT/lib/clang/$MAJOR"
install -m755 "$CLANG" "$ROOT/bin/clang"
install -m755 "$(readlink -f "$BUILD/bin/llvm-ar")" "$ROOT/bin/llvm-ar"
install -m755 "$(readlink -f "$LLD")" "$ROOT/bin/lld"
strip --strip-unneeded "$ROOT/bin/clang" "$ROOT/bin/llvm-ar" "$ROOT/bin/lld"
ln -s lld "$ROOT/bin/ld.lld"
ln -s clang "$ROOT/bin/clang++"
ln -s clang "$ROOT/bin/clang-cpp"
ln -s llvm-ar "$ROOT/bin/llvm-ranlib"
cp -r "$BUILD/lib/clang/$MAJOR/include" "$ROOT/lib/clang/$MAJOR/"
cp "$W/src/llvm/LICENSE.TXT" "$ROOT/LICENSE.TXT"
cp "$W/mimalloc/LICENSE" "$ROOT/LICENSE.mimalloc.txt"
cat > "$ROOT/README.txt" <<TXT
Kestrel Clang $VERSION: upstream LLVM/Clang ${VERSION%-*}, source unmodified, built
with profile-guided optimization (plain and context-sensitive), ThinLTO and
hot/cold code splitting, with the mimalloc allocator linked in, so it compiles faster.
The lld linker of the same LLVM version is included, so link-time optimization works.
Recipe and measurements: tools/clang-fork in https://github.com/TurtolBwoah/CMakePlus
TXT
"$ROOT/bin/clang++" --version | head -1
tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -C "$W/pkg" -cf - "$NAME" | xz -T0 -9 > "$W/$NAME.tar.xz"
(cd "$W" && sha256sum "$NAME.tar.xz" > "$NAME.tar.xz.sha256" && cat "$NAME.tar.xz.sha256")
ls -la "$W/$NAME.tar.xz"
