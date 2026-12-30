#!/bin/bash
# gen_scsi_devinfo: generates the scsi_devinfo_tbl.c that the SCSI sysfs core needs.
#
# drivers/scsi/scsi_sysfs.c includes "scsi_devinfo_tbl.c" by its bare name. Kbuild generates
# that file from include/scsi/scsi_devinfo.h with
#
#   sed -n 's/.*define *BLIST_\([A-Z0-9_]*\) *.*/BLIST_FLAG_NAME(\1),/p'
#
# (drivers/scsi/Makefile, quiet_cmd_bflags). The tree is built out of tree, so this script
# writes the same file into the build dir, and the family adds that dir to its include
# path. It reproduces the upstream rule and does not edit any source.
#
# Usage: gen_scsi_devinfo.sh OUTDIR LINUX
#   OUTDIR  where scsi_devinfo_tbl.c is written (e.g. kld/build/scsi_gen)
#   LINUX   the configured tree (its include/scsi/scsi_devinfo.h is the input)
set -eu
OUT=${1:?usage: gen_scsi_devinfo.sh OUTDIR LINUX}
LINUX=${2:?usage: gen_scsi_devinfo.sh OUTDIR LINUX}
SRC=$LINUX/include/scsi/scsi_devinfo.h
[ -f "$SRC" ] || { echo "gen_scsi_devinfo: missing $SRC" >&2; exit 1; }
mkdir -p "$OUT"
TMP=$OUT/.scsi_devinfo_tbl.c.tmp
sed -n 's/.*define *BLIST_\([A-Z0-9_]*\) *.*/BLIST_FLAG_NAME(\1),/p' "$SRC" > "$TMP"
# only replace on change, so a rebuild does not touch the mtime needlessly.
if [ -f "$OUT/scsi_devinfo_tbl.c" ] && cmp -s "$TMP" "$OUT/scsi_devinfo_tbl.c"; then
    rm -f "$TMP"
else
    mv "$TMP" "$OUT/scsi_devinfo_tbl.c"
fi
# end
