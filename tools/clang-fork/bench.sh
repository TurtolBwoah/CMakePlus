#!/usr/bin/env bash
# Compares compilers on a clean build of Windhover (Debug and Release), N runs
# each, and checks that the Release object files are byte-identical between
# the first compiler and every other (same version: same output). The
# .comment section (the compiler's version string) is left out of the check.
#   bench.sh <work-dir> <runs> <label>=<bin-dir> [<label>=<bin-dir>...]
# BENCH_SRC=<cmake-project> builds that project instead (e.g. fmt, which the
# PGO training never saw).
set -euo pipefail
W=$1 RUNS=$2; shift 2
REPO=${BENCH_SRC:-$(cd "$(dirname "$0")/../.." && pwd)}
mkdir -p "$W"
printf "%-14s %-8s %s\n" compiler config "wall seconds per run"
for spec in "$@"; do
  label=${spec%%=*} bin=${spec#*=}
  for cfg in Debug Release; do
    d="$W/$label-$cfg"
    times=()
    for _ in $(seq "$RUNS"); do
      # Every compiler builds in the same folder, so paths baked into objects match.
      rm -rf "$d" "$W/build"
      cmake -S "$REPO" -B "$W/build" -G Ninja -DCMAKE_BUILD_TYPE="$cfg" \
        -DCMAKE_C_COMPILER="$bin/clang" -DCMAKE_CXX_COMPILER="$bin/clang++" >/dev/null 2>&1
      s=$(date +%s.%N)
      ninja -C "$W/build" >/dev/null
      times+=("$(echo "$(date +%s.%N) - $s" | bc)")
      mv "$W/build" "$d"
    done
    printf "%-14s %-8s %s\n" "$label" "$cfg" "${times[*]}"
  done
done
first=${1%%=*}
for spec in "${@:2}"; do
  label=${spec%%=*}
  diffs=0 n=0
  while IFS= read -r o; do
    n=$((n + 1))
    objcopy --remove-section=.comment "$W/$first-Release/$o" "$W/a.o"
    objcopy --remove-section=.comment "$W/$label-Release/$o" "$W/b.o"
    cmp -s "$W/a.o" "$W/b.o" || { diffs=$((diffs + 1)); echo "differs: $o"; }
  done < <(cd "$W/$first-Release" && find . -name '*.o' -not -path '*/CMakeFiles/_CMake*' | sort)
  echo "$label vs $first: $n Release objects, $diffs differ"
done
