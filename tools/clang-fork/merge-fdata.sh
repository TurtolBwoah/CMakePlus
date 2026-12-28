#!/usr/bin/env bash
# Adds up BOLT's profiles while the training runs: every compile leaves a file
# of 60 MB, over 100 GB in all. Runs until <dir>.stop exists and <dir> is empty.
#   merge-fdata.sh <merge-fdata> <dir> <out>
set -euo pipefail
while :; do
  last= age=(-not -newermt '10 seconds ago')  # younger ones may still be written
  [ -e "$2.stop" ] && last=1 age=()
  mapfile -t f < <(find "$2" -type f "${age[@]}" | head -24)
  if [ ${#f[@]} -ge 12 ] || { [ -n "$last" ] && [ ${#f[@]} -gt 0 ]; }; then
    sum=(); [ -f "$3" ] && sum=("$3")
    "$1" "${f[@]}" "${sum[@]}" > "$3.new" 2>/dev/null
    mv "$3.new" "$3"
    rm "${f[@]}"
  elif [ -n "$last" ]; then break; else sleep 3; fi
done
