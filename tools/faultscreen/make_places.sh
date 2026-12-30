#!/bin/bash
# make_places.sh ANIM_DIR : packs every finished place (ANIM_DIR/<place>/pack) into
# tools/faultscreen/places/F<PLACE>.PIC, where `make pack` picks them up.
set -e
H=$(cd "$(dirname "$0")" && pwd); mkdir -p "$H/places"
for p in bend door shelter pool; do
    [ -f "$1/$p/pack/scene.json" ] || { echo "$p: not there yet"; continue; }
    python3 "$H/pack.py" "$1/$p/pack" "$H/places/F$(echo $p | tr a-z A-Z).PIC"
done
