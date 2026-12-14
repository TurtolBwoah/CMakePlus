#!/usr/bin/env bash
# Compares compilers on a clean build of CMake+ (Debug and Release), N runs
# each, and checks that the Release object files are byte-identical between
# the first compiler and every other (same version: same output).
#   bench.sh <work-dir> <runs> <label>=<bin-dir> [<label>=<bin-dir>...]
set -euo pipefail
W=$1 RUNS=$2; shift 2
REPO=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$W"
printf "%-14s %-8s %s\n" compiler config "wall seconds per run"
for spec in "$@"; do
  label=${spec%%=*} bin=${spec#*=}
  for cfg in Debug Release; do
    d="$W/$label-$cfg"
    times=()
    for _ in $(seq "$RUNS"); do
      rm -rf "$d"
      cmake -S "$REPO" -B "$d" -G Ninja -DCMAKE_BUILD_TYPE="$cfg" \
        -DCMAKE_C_COMPILER="$bin/clang" -DCMAKE_CXX_COMPILER="$bin/clang++" >/dev/null
      s=$(date +%s.%N)
      ninja -C "$d" >/dev/null
      times+=("$(echo "$(date +%s.%N) - $s" | bc)")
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
    cmp -s "$W/$first-Release/$o" "$W/$label-Release/$o" || { diffs=$((diffs + 1)); echo "differs: $o"; }
  done < <(cd "$W/$first-Release" && find . -name '*.o' | sort)
  echo "$label vs $first: $n Release objects, $diffs differ"
done
