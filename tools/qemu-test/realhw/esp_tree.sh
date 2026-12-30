#!/bin/bash
# esp_tree.sh IMG LBA OUT - list every file of the FAT volume at LBA (a
# partition on IMG) with its size and sha256, recursively, through mtools.
# The shared-ESP rig uses it to prove that an install or an uninstall changed
# only Kurono's own files: compare the tree of an ESP before and after.
set -u
IMG=${1:?usage: esp_tree.sh IMG LBA OUT}
LBA=${2:?usage: esp_tree.sh IMG LBA OUT}
OUT=${3:?usage: esp_tree.sh IMG LBA OUT}
off=$((LBA * 512))
rm -rf "$OUT"
mkdir -p "$OUT"
mcopy -s -n -i "$IMG@@$off" ::/ "$OUT/" 2>/dev/null || true
( cd "$OUT" && find . -type f -print0 | sort -z | while IFS= read -r -d '' f; do
      printf '%s %s %s\n' "${f#./}" "$(stat -c %s "$f")" "$(sha256sum "$f" | cut -d' ' -f1)"
  done )
