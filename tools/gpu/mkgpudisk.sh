#!/bin/bash
# mkgpudisk.sh OUT GLROOT - test disk for tools/gpu/run.sh: the usual KURONO partition (build/pack,
# KLDVGPU.ELF included) and a KURONO-DATA volume holding GLROOT, an alpine tree with Mesa and the gl
# test programs, at /apps/alpine/root. GLROOT is made with apk from alpine's signed repository.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:?usage: mkgpudisk.sh OUT GLROOT}; ROOT=${2:?glroot}
SEED=$(mktemp -d $HOME/kw/runs/gpuseed.XXXXXX); trap 'rm -rf "$SEED"' EXIT
mkdir -p "$SEED/apps/alpine"
cp -a "$ROOT" "$SEED/apps/alpine/root"
for d in dev proc sys run tmp; do rm -rf "$SEED/apps/alpine/root/$d"; done
DATA_SEED="$SEED" DEVKIT=0 PARTSZ_MB=${PARTSZ_MB:-256} DATA_MB=${DATA_MB:-1400} bash "$HERE/../datafs/mkdisk.sh" "$OUT" nvme datafs
