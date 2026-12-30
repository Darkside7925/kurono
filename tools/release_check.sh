#!/bin/bash
# release_check.sh: stop a release when the setup iso or the pack is missing something.
# Most payloads are optional in the makefile (a clone without them still builds), so a
# missing one is silent. Run it after `make iso gpu-efi pack`.
#   tools/release_check.sh [--allow NAME ...]
cd "$(dirname "$0")/.." || exit 2
allow=" "; while [ $# -gt 0 ]; do [ "$1" = --allow ] && { allow="$allow$2 "; shift; }; shift; done
bad=0; n=0
need() { n=$((n + 1)); [ -s "$1" ] && return; case "$allow" in *" $2 "*) echo "allowed: $2 is missing";; *) echo "MISSING $2: $3"; bad=$((bad + 1));; esac; }

# prebuilt inputs that git does not carry
need src/userprogs/kld_acpi.elf         KLDACPI  "battery, lid, power button, dgpu power on"
need src/userprogs/recovery_tools.tar   RTOOLS   "the rescue tools in recovery"
need src/assets/setup/setup_g2560x1600.kvd SETUPG "the setup's background clip"
need src/assets/setup/setup_b2560x1600.kvd SETUPB "the clip behind the account page"

# every container in the makefile's list, built and packed
for p in $(make -s --no-print-directory -C src print-kld-list 2>/dev/null); do
    fam=${p%%:*}; f=${p#*:}
    case $fam in hwsim) continue;; acpi) need "build/pack/$f" "$f" "packed from kld_acpi.elf"; continue;; esac
    need "kld/build/$fam/kld-$fam.elf" "$fam" "driver container not built (make -C kld)"
    need "build/pack/$f" "$f" "driver container not packed"
done
# a kernel linked before the containers were built has no match table: it starts the drivers
# with no rights and they give up.
t=kld/build/kld_match_table.cpp; n=$((n + 1))
[ -s "$t" ] && [ build/kurono_base.elf -nt "$t" ] || { echo "MISSING match table: build the kernel after the containers"; bad=$((bad + 1)); }
for p in $(make -s --no-print-directory -C src print-drvset-list 2>/dev/null); do
    n=$((n + 1)); grep -q "{\"${p%%:*}\"," "$t" || { echo "MISSING in the match table: ${p%%:*}"; bad=$((bad + 1)); }
done
need build/pack/KLDBT.ELF  KLDBT.ELF  "bluetooth"
need build/pack/KLDUVC.ELF KLDUVC.ELF "webcam"
need build/DRVSET.TAR      DRVSET     "the driver set the setup installs"
for f in KLKL.ELF GIT.ELF GITHTTP.ELF CURL.ELF BASH.ELF MUSLLIBC.SO XKB.TAR FONTS.TAR NSSLIB.TAR ICUDT.DAT PIXBUF.SO; do
    need "build/pack/$f" "$f" "pack file"
done
for f in FBEND FDOOR FSHELTER FPOOL; do
    need "build/pack/$f.PIC" "$f.PIC" "a place of the fault screen (tools/faultscreen/make_places.sh)"
done
# everything the setup writes for bluetooth has to be in the driver set too
[ -s build/DRVSET.TAR ] && for p in $(make -s --no-print-directory -C src print-drvset-list 2>/dev/null) btusb:KLDBT.ELF; do
    f=${p#*:}; n=$((n + 1)); tar tf build/DRVSET.TAR | grep -qx "\(\./\)\?$f" && continue
    # what a release leaves out on purpose is named with its reason, so "0 missing" stays true
    why=$(sed -n "s/^$f[[:space:]]\+//p" tools/release_left_out.txt 2>/dev/null)
    [ -n "$why" ] && { echo "left out on purpose: $f ($why)"; continue; }
    echo "MISSING in DRVSET.TAR: $f"; bad=$((bad + 1))
done
echo "release_check: $n checked, $bad missing"; [ $bad = 0 ]
