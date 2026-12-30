#!/usr/bin/env python3
import argparse
import re
import sys

RE_REG = re.compile(r"\[d44\] reg ([0-9a-fA-F]+)\s+(\S+)\s+([0-9a-fA-F]+)\s+\((.*)\)\s*$")
RE_R0 = re.compile(r"\[i915m\] r0 (?:0x)?([0-9a-fA-F]+)")


def parse(path):
    out = {}
    with open(path, "r", errors="replace") as f:
        for line in f:
            m = RE_REG.search(line)
            if not m:
                continue
            out[int(m.group(1), 16)] = (m.group(2), int(m.group(3), 16), m.group(4))
    return out


def current_table(path):
    # "    { 0x000d8c, 0x03118000 },   /* GMD_ID_GRAPHICS ... */"
    reg = re.compile(r"\{\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*\}")
    out = {}
    with open(path, "r", errors="replace") as f:
        for line in f:
            m = reg.search(line)
            if m:
                out[int(m.group(1), 16)] = int(m.group(2), 16)
    return out


def r0_gaps(path):
    out = set()
    with open(path, "r", errors="replace") as f:
        for line in f:
            m = RE_R0.search(line)
            if m:
                out.add(int(m.group(1), 16))
    return out


def list_offsets(path):
    # "    { 0x000d8c, "GMD_ID_GRAPHICS",       "graphics ip version" },"
    reg = re.compile(r"\{\s*0x([0-9a-fA-F]+)\s*,\s*\"")
    out = set()
    with open(path, "r", errors="replace") as f:
        for line in f:
            m = reg.search(line)
            if m:
                out.add(int(m.group(1), 16))
    return out


def main():
    ap = argparse.ArgumentParser(description="D4.4 dump -> i915 model table entries")
    ap.add_argument("dump", help="the rig's dump.txt ([d44] lines)")
    ap.add_argument("--table", default="kld/drm/i915_model_tables.c",
                    help="the model table, both to compare and to pick the register set (default: %(default)s)")
    ap.add_argument("--diff", action="store_true",
                    help="print only registers whose value differs from the table")
    ap.add_argument("--only", action="append", default=[],
                    help="extra offset to include (hex, repeatable)")
    ap.add_argument("--r0", metavar="LOG",
                    help="also propose the offsets a model run logged as '[i915m] r0' gaps")
    ap.add_argument("--list", action="append", default=[], metavar="HEADER",
                    help="also propose every offset a D4.4 register list reads "
                         "(kld/tests/i915_d44_regs.h); repeatable")
    args = ap.parse_args()

    regs = parse(args.dump)
    if not regs:
        sys.stderr.write("d44_to_model: no '[d44] reg' lines in %s\n" % args.dump)
        return 1
    cur = current_table(args.table)
    want = set(cur)
    for s in args.only:
        want.add(int(s, 16))
    if args.r0:
        want |= r0_gaps(args.r0)
    for h in args.list:
        want |= list_offsets(h)

    shown = 0
    for off in sorted(want):
        if off not in regs:
            continue
        name, val, _ = regs[off]
        if args.diff and cur.get(off) == val:
            continue
        note = "" if off not in cur else (
            "  /* was 0x%08x */" % cur[off] if cur[off] != val else "")
        print("    { 0x%06x, 0x%08x },   /* %s (d44)%s */" % (off, val, name, note))
        shown += 1
    # a wanted offset the dump did not read is worth a line (it means the dump
    # list and the table disagree); anything else is noise.
    for off in sorted(want - set(regs)):
        sys.stderr.write("d44_to_model: dump has no register %06x (%s)\n" % (
            off, "in table" if off in cur else "asked for"))
    print("/* %d entries%s */" % (
        shown, ", %d unchanged (--diff)" % (len(want) - shown) if args.diff else ""),
        file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())

# end
