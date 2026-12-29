#!/usr/bin/env bash
# Packs Windhover Clang from build.sh's <work-dir> as a reproducible tar.xz:
#   bin/  clang (+ clang++, clang-cpp), lld (+ ld.lld), llvm-ar (+ llvm-ranlib), llvm-profdata
#   lib/  Clang's resource headers and profile runtime, the TPDE and function-edits plugins
# and the licenses.
#   package.sh <work-dir> <version>-<build>
set -euo pipefail
W=$1 VERSION=$2
NAME=kestrel-clang-$VERSION-linux-x64
ROOT="$W/pkg/$NAME"
MAJOR=${VERSION%%.*}
RT=lib/clang/$MAJOR/lib/x86_64-unknown-linux-gnu
rm -rf "$W/pkg" && mkdir -p "$ROOT/bin" "$ROOT/$RT" "$ROOT/lib/kestrel"
install -m755 "$W/bolt/clang" "$W/lld/bin/lld" "$W/s3/bin/llvm-ar" "$W/s3/bin/llvm-profdata" "$ROOT/bin/"
install -m755 "$W/tpde/tpde-plugin.so" "$W/edit-plugin.so" "$ROOT/lib/kestrel/"
strip --strip-unneeded "$ROOT"/bin/* "$ROOT"/lib/kestrel/*.so
ln -s lld "$ROOT/bin/ld.lld"
ln -s clang "$ROOT/bin/clang++"
ln -s clang "$ROOT/bin/clang-cpp"
ln -s llvm-ar "$ROOT/bin/llvm-ranlib"
cp -r "$W/s3/lib/clang/$MAJOR/include" "$ROOT/lib/clang/$MAJOR/"
cp "$W/s1/$RT/libclang_rt.profile.a" "$ROOT/$RT/"
cp "$W/src/llvm/LICENSE.TXT" "$ROOT/LICENSE.TXT"
cp "$W/mimalloc/LICENSE" "$ROOT/LICENSE.mimalloc.txt"
cat "$W"/tpde/src/LICENSES/{Apache-2.0,LLVM-exception}.txt > "$ROOT/LICENSE.tpde.txt"
cat > "$ROOT/README.txt" <<TXT
Windhover Clang $VERSION: upstream LLVM/Clang ${VERSION%-*} with small patches that do nothing unless
Windhover asks for them, built with profile-guided optimization (plain and context-sensitive),
ThinLTO and BOLT, with the mimalloc allocator linked in, so it compiles faster.
The lld linker of the same LLVM version is included, so link-time optimization works, and so are
the profile runtime with llvm-profdata, the TPDE code generator and Windhover's function edits as plugins.
Recipe and measurements: tools/clang-fork in https://github.com/TurtolBwoah/Windhover
TXT
"$ROOT/bin/clang++" --version | head -1
tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -C "$W/pkg" -cf - "$NAME" | xz -T0 -9 > "$W/$NAME.tar.xz"
(cd "$W" && sha256sum "$NAME.tar.xz" > "$NAME.tar.xz.sha256" && cat "$NAME.tar.xz.sha256")
ls -la "$W/$NAME.tar.xz"
