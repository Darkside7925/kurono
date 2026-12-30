#!/bin/bash
# linux-hwreport.sh: the Kurono hardware report, printed from a Linux system.
#
# Run it from any Linux live USB (or an installed Linux) on the machine you want
# to test. It prints the same lines as `kos hwreport` on Kurono, so the two
# reports can be diffed:
#
#     diff <(grep -v '^#' linux.txt) <(grep -v '^#' kurono.txt)
#
# What it reads: `lspci -nnk`, `lsusb`, /sys/bus/usb, /sys/firmware/acpi/tables,
# /proc/cpuinfo, /proc/meminfo. Nothing else.
# What it does not do: no network, no uploads, no package installs, nothing is
# written to hardware. The only thing it creates is one local text file.
# The report holds ids and driver names. No serial numbers, MAC addresses,
# hostnames or user names.
#
# usage: linux-hwreport.sh [output-file]
#   default output file: ./hwreport-linux-DATE.txt (falls back to $HOME, then /tmp
#   when the current directory is read-only, as on most live USB sticks)
#
# Format: see docs/developers/hwreport.md. keep this script and
# HwInfo::Report (src/drivers/hwinfo.cpp) in step; bump the format number in
# both when a line changes.

export LC_ALL=C

# where the file goes
stamp=$(date +%Y%m%d-%H%M%S 2>/dev/null || echo now)
out=${1:-}
if [ -z "$out" ]; then
    for d in . "$HOME" /tmp; do
        [ -n "$d" ] && [ -d "$d" ] && [ -w "$d" ] || continue
        out="$d/hwreport-linux-$stamp.txt"
        break
    done
fi
tmp=$(mktemp 2>/dev/null || echo /tmp/hwreport.$$)
trap 'rm -f "$tmp"' EXIT

have() { command -v "$1" >/dev/null 2>&1; }

# summary
cpu=$(sed -n 's/^model name[ \t]*: *//p' /proc/cpuinfo 2>/dev/null | head -n1 | tr -d '"' | tr -s ' \t' '  ' | sed 's/^ //; s/ $//')
[ -n "$cpu" ] || cpu=unknown
cpus=$(grep -c '^processor' /proc/cpuinfo 2>/dev/null)
[ -n "$cpus" ] || cpus=0
ram_kb=$(sed -n 's/^MemTotal: *\([0-9]*\) kB.*/\1/p' /proc/meminfo 2>/dev/null)
ram_gb=$(( (${ram_kb:-0} + 1048575) / 1048576 ))

# pci
# one line per function: pci BDF VEN:DEV sub=SVEN:SDEV class=BBSS claim=...
pci_from_lspci() {
    lspci -D -nnk 2>/dev/null | awk '
    function lastid(s,   m, r, i) {   # last [xxxx:xxxx] in s
        r = ""
        while (match(s, /\[[0-9a-f][0-9a-f][0-9a-f][0-9a-f]:[0-9a-f][0-9a-f][0-9a-f][0-9a-f]\]/)) {
            r = substr(s, RSTART + 1, 9); s = substr(s, RSTART + RLENGTH)
        }
        return r
    }
    function flush() {
        if (bdf == "") return
        if (ssub == "") ssub = "----:----"
        printf "pci %s %s sub=%s class=%s claim=%s\n", bdf, ids, ssub, cls, (drv == "" ? "none" : "linux:" drv)
    }
    /^[0-9a-f]/ {
        flush()
        bdf = $1; sub(/^0000:/, "", bdf)
        ssub = ""; drv = ""; cls = "????"
        if (match($0, /\[[0-9a-f][0-9a-f][0-9a-f][0-9a-f]\]: /)) cls = substr($0, RSTART + 1, 4)
        rest = $0; sub(/ \(rev [0-9a-f]+\)$/, "", rest); sub(/ \(prog-if .*\)$/, "", rest)
        ids = lastid(rest)
        next
    }
    /^\tSubsystem:/ {
        s = lastid($0)
        split(s, p, ":")
        if (s != "" && p[1] != "0000" && p[1] != "ffff") ssub = s
        next
    }
    /^\tKernel driver in use:/ { drv = $5; next }
    END { flush() }'
}

# no pciutils on the stick: read sysfs (same fields, same format)
pci_from_sysfs() {
    for d in /sys/bus/pci/devices/*; do
        [ -e "$d/vendor" ] || continue
        bdf=${d##*/}; bdf=${bdf#0000:}
        v=$(sed 's/^0x//' "$d/vendor"); i=$(sed 's/^0x//' "$d/device")
        c=$(sed 's/^0x//' "$d/class"); c=${c%??}
        sv=$(sed 's/^0x//' "$d/subsystem_vendor" 2>/dev/null); si=$(sed 's/^0x//' "$d/subsystem_device" 2>/dev/null)
        sub="----:----"
        case "$sv" in ""|0000|ffff) ;; *) sub="$sv:$si" ;; esac
        drv=none
        [ -L "$d/driver" ] && drv="linux:$(basename "$(readlink "$d/driver")")"
        echo "pci $bdf $v:$i sub=$sub class=$c claim=$drv"
    done
}

if have lspci; then pci=$(pci_from_lspci); else pci=$(pci_from_sysfs); fi
pci=$(printf '%s\n' "$pci" | sed '/^$/d' | sort -k2,2)

gpus=$(printf '%s\n' "$pci" | awk '{ split($0, a, "class="); if (substr(a[2], 1, 2) == "03") { print $3 } }' | paste -sd, -)
[ -n "$gpus" ] || gpus=none

# usb
# one line per attached device (root hubs left out): usb VID:PID class=CC claim=...
usb_lines() {
    for d in /sys/bus/usb/devices/*; do
        [ -e "$d/idVendor" ] || continue
        v=$(cat "$d/idVendor"); p=$(cat "$d/idProduct")
        [ "$v" = 1d6b ] && continue
        c=$(cat "$d/bDeviceClass" 2>/dev/null); [ -n "$c" ] || c=00
        drv=$(for l in "$d":*/driver; do [ -L "$l" ] && basename "$(readlink "$l")"; done | sort -u | sed 's/^/linux:/' | paste -sd, -)
        echo "usb $v:$p class=$c claim=${drv:-none}"
    done
}
if [ -d /sys/bus/usb/devices ]; then
    usb=$(usb_lines | sort)
elif have lsusb; then
    usb=$(lsusb 2>/dev/null | sed -n 's/^Bus [0-9]* Device [0-9]*: ID \([0-9a-f]*:[0-9a-f]*\).*/usb \1 class=?? claim=none/p' | grep -v ' 1d6b:' | sort)
else
    usb=
fi

# acpi
# linux names repeated tables SSDT1, SSDT2 ...: the first four letters are the
# signature. data/ and dynamic/ are directories of linux's own, not tables.
tdir=/sys/firmware/acpi/tables
acpi_tables=
if [ -d "$tdir" ]; then
    acpi_tables=$(ls "$tdir" 2>/dev/null | grep -v '^data$' | grep -v '^dynamic$' | cut -c1-4 | sort | uniq -c \
        | awk '{ printf "acpi.table %s x%d\n", $2, $1 }')
fi
hex16() { printf '0x%016x' "$1" 2>/dev/null; }
rsdp=unknown; xsdt=unknown; rsdt=unknown
dm=$(dmesg 2>/dev/null | grep -m3 -E 'ACPI: (RSDP|XSDT|RSDT) ' )
if [ -n "$dm" ]; then
    a=$(printf '%s\n' "$dm" | sed -n 's/.*ACPI: RSDP \(0x[0-9A-Fa-f]*\).*/\1/p' | head -n1); [ -n "$a" ] && rsdp=$(hex16 "$a")
    a=$(printf '%s\n' "$dm" | sed -n 's/.*ACPI: XSDT \(0x[0-9A-Fa-f]*\).*/\1/p' | head -n1); [ -n "$a" ] && xsdt=$(hex16 "$a")
    a=$(printf '%s\n' "$dm" | sed -n 's/.*ACPI: RSDT \(0x[0-9A-Fa-f]*\).*/\1/p' | head -n1); [ -n "$a" ] && rsdt=$(hex16 "$a")
fi
if [ "$rsdp" = unknown ] && [ -r /sys/firmware/efi/systab ]; then
    a=$(sed -n 's/^ACPI20=\(0x[0-9A-Fa-f]*\).*/\1/p' /sys/firmware/efi/systab | head -n1)
    [ -n "$a" ] && rsdp=$(hex16 "$a")
fi
if [ -n "$acpi_tables" ]; then
    case "$acpi_tables" in *"acpi.table DMAR "*) dmar=present ;; *) dmar=absent ;; esac
    case "$acpi_tables" in *"acpi.table IVRS "*) ivrs=present ;; *) ivrs=absent ;; esac
else
    dmar=unknown; ivrs=unknown
fi

# print
boot=bios; [ -d /sys/firmware/efi ] && boot=efi
{
    echo "# kurono-hwreport format 1"
    echo "# tool: linux-hwreport.sh (linux $(uname -r 2>/dev/null)). kos hwreport prints the same lines on Kurono."
    echo "# diff two reports with: diff <(grep -v '^#' A) <(grep -v '^#' B)   (only the claim= column and acpi addresses should differ)"
    echo "# boot: $boot"
    [ -r "$tdir/DSDT" ] || [ "$(id -u 2>/dev/null)" = 0 ] || echo "# note: not run as root; acpi table names are listed, addresses may be missing (dmesg is restricted)"
    echo "summary cpu=\"$cpu\" cpus_online=$cpus ram_gb=$ram_gb gpu=$gpus"
    [ -n "$pci" ] && printf '%s\n' "$pci"
    [ -n "$usb" ] && printf '%s\n' "$usb"
    echo "acpi.rsdp $rsdp"
    echo "acpi.xsdt $xsdt"
    echo "acpi.rsdt $rsdt"
    [ -n "$acpi_tables" ] && printf '%s\n' "$acpi_tables"
    echo "acpi.dmar $dmar"
    echo "acpi.ivrs $ivrs"
    echo "# end of report"
} > "$tmp"

cat "$tmp"
if [ -n "$out" ] && cp "$tmp" "$out" 2>/dev/null; then
    echo "saved: $out" >&2
else
    echo "could not write a file; the report above is the whole output" >&2
fi
