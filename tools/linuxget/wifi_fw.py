#!/usr/bin/env python3
# wifi_fw - the Wi-Fi firmware the setup ISO carries.
#
# The setup can join Wi-Fi before anything is installed only if the card's
# firmware is reachable during the ISO session. The kernel has no CD reader
# (the ISO is a FAT ESP read by the EFI loaders only), so "on the ISO" means
# linked into the installer kernel through the existing KURONO_KLD_FW ustar
# path (src/Makefile, src/kernel/kurono_kernel.cpp kld_firmware_init_once),
# which unpacks to /system/lib/firmware at boot.
#
# The set is NOT hand written: it is the pinned rows of src/system/lg_fw_table.h
# (linux-firmware tag LG_FW_TAG, size + sha256 per file, tools/linuxget/
# gen_fw_table.py) for the Wi-Fi cards of the last ~6 years, exactly the files
# each of those drivers can request:
#
#   Intel iwlwifi : BE200, AX211/AX210/AX201/AX200, 9560/9260, AC 8265,
#                   and the 8000/9000 series the family also binds
#   MediaTek mt7921e: MT7921/MT7922/MT7925/MT7961 (the table's rows)
#   Realtek rtw89 : RTL8852AE/BE/CE (rtw8852b/rtw8852c firmware)
#   btusb         : Intel BE200 bluetooth (ibt-0291-0291.sfi/.ddc)
#   cfg80211      : regulatory.db + regulatory.db.p7s (wireless-regdb)
#
# Everything else in the table (i915 graphics firmware, the pre-2014 Intel
# cards, e1000e/bochs) stays a download after the install (src/system/
# linux_get.cpp keeps the online path for anything not carried).
#
# steps:
#   python3 -I tools/linuxget/wifi_fw.py plan
#   python3 -I tools/linuxget/wifi_fw.py fetch <dir>     # download + verify
#   python3 -I tools/linuxget/wifi_fw.py tar   <dir> <out.tar> [--limit MB]
#   python3 -I tools/linuxget/wifi_fw.py verify <dir>
#
# fetch writes exactly the pinned files (size + sha256 from the header) from
# git.kernel.org only, the real tree paths (intel/iwlwifi/..., mediatek/...,
# rtw89/...), plus WHENCE and the licence files the tree carries. a file that
# does not match the pin is not written. tar makes the ustar the Makefile
# embeds; the blobs are stored under their /lib/firmware name (the driver's
# request name), which is what kurono_kernel.cpp unpacks.
import argparse
import hashlib
import os
import re
import subprocess
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TABLE = os.path.join(ROOT, "src", "system", "lg_fw_table.h")

# The modern Wi-Fi cards (last ~6 years), by pci device id. These are the
# rows that matter for the ISO; the table indexes the flat per-device blob
# array, so several ids share one file set.
IWL_MODERN = [
    0x272B,                                            # BE200
    0x2725,                                            # AX210
    0x7AF0, 0x51F0, 0x51F1, 0x54F0, 0x7A70, 0x7E40, 0x7F70, 0xA0F0,  # AX211
    0x2723,                                            # AX200
    0xA0F0, 0x4DF0, 0x02F0, 0x06F0, 0x34F0, 0x3DF0, 0x43F0,          # AX201
    0x9DF0, 0xA370, 0x30DC, 0x31DC,                    # 9560
    0x2526, 0x271B, 0x271C,                            # 9260
    0x24FD,                                            # AC 8265
    0x24F3, 0x24F4, 0x24F5, 0x24F6,                    # AC 8260
]
MT_ROWS = [0x7922, 0x7961, 0x7920, 0x0608, 0x0616]     # MT7922/MT7921/MT7925/MT7961
RTW_ROWS = [0xB852, 0xB85B, 0xC852]                    # RTL8852BE/AE, RTL8852CE
BT_ROWS = [0x0036]                                     # Intel BE200 bluetooth

# MediaTek Bluetooth (btmtk.c builds the requested name from the chip id);
# not in lg_fw_table.h because btusb there pins only the Intel TLV set.
# 13d3:3563 (the Vivobook's MT7921 BT) asks BT_RAM_CODE_MT7961_1_2_hdr.bin.
# a path that starts with https:// is a complete url.
EXTRA_BLOBS = [
    ("mediatek/BT_RAM_CODE_MT7961_1_2_hdr.bin", "mediatek/BT_RAM_CODE_MT7961_1_2_hdr.bin", 533870,
     "7a440a0f7404c73a2f03d8cc0475ac9f7fdc931b494dce37705e7d578153dbae"),
    ("mediatek/BT_RAM_CODE_MT7961_1a_2_hdr.bin", "mediatek/BT_RAM_CODE_MT7961_1a_2_hdr.bin", 494705,
     "671d18fd594a73bc4747c1922b17271878c8bb26fa8fd122238e797d52e337e9"),
    ("mediatek/BT_RAM_CODE_MT7922_1_1_hdr.bin", "mediatek/BT_RAM_CODE_MT7922_1_1_hdr.bin", 517398,
     "299942dbec7d34af030670ea59f9f7b4fd5c64e738b9e0157d76f4dd3beb190f"),
    ("mediatek/mt7925/BT_RAM_CODE_MT7925_1_1_hdr.bin", "mediatek/mt7925/BT_RAM_CODE_MT7925_1_1_hdr.bin", 448367,
     "be7c18e37221e277baaef853be3a0ba930138ee879f336ff7b185e79ab09a5c9"),
]
BT_VIVO = ["mediatek/BT_RAM_CODE_MT7961_1_2_hdr.bin", "mediatek/BT_RAM_CODE_MT7961_1a_2_hdr.bin"]
BT_MTK_ALL = [b[0] for b in EXTRA_BLOBS]
COMMON_FAMS = ["iwlwifi", "mt7921e", "mt7925", "rtw89", "btusb", "i915", "r8169", "tg3"]
PROFILES = ["setup", "vivobook", "common", "all"]

LICENCES = ["LICENSES/LICENCE.iwlwifi_firmware", "LICENSES/LICENCE.mediatek",
            "LICENSES/LICENCE.rtlwifi_firmware.txt", "LICENSES/LICENCE.ibt_firmware", "LICENSE"]
# the wireless-regdb texts come from its own repository (linux-firmware does
# not carry regulatory.db), and the regdb's LICENSE is there too.
REGDB_LICENCES = ["LICENSE"]
REGDB_BASE = "https://git.kernel.org/pub/scm/linux/kernel/git/wens/wireless-regdb.git/plain/"
EXTRA_TREE = ["WHENCE"]


def die(msg):
    sys.stderr.write("wifi_fw: %s\n" % msg)
    sys.exit(1)


def table():
    """parse lg_fw_table.h: blobs, the flat device->blob array, dev rows, tags."""
    with open(TABLE, "r", errors="replace") as f:
        t = f.read()
    blobs = re.findall(r'\{ "([^"]+)", "([^"]+)", (\d+), "([0-9a-f]{64})" \}', t)
    if not blobs:
        die("no blobs in %s" % TABLE)
    blobs = [(n, p, int(s), h) for (n, p, s, h) in blobs]
    blobs.extend(EXTRA_BLOBS)
    flat = [int(x) for x in re.findall(
        r"\d+", re.search(r"lg_fw_dev_blob\[\] = \{(.*?)\n\};", t, re.S).group(1))]
    devs = []
    for m in re.finditer(
            r'\{ "([^"]+)", (0x[0-9A-Fa-f]+), (0x[0-9A-Fa-f]+), '
            r'(0x[0-9A-Fa-f]+), (0x[0-9A-Fa-f]+), (\d+), (\d+) \}',
            re.search(r"lg_fw_devs\[\] = \{(.*?)\n\};", t, re.S).group(1)):
        fam, ven, dev, sv, sd, first, count = m.groups()
        devs.append((fam, int(ven, 16), int(dev, 16),
                     flat[int(first):int(first) + int(count)]))
    defs = dict(re.findall(r'#define (LG_\w+) "([^"]*)"', t))
    regdb = re.findall(r"lg_fw_regdb(?:_p7s)? = (\d+)", t)
    return blobs, devs, defs, [int(x) for x in regdb]


def wanted_indexes(profile="setup"):
    blobs, devs, defs, regdb = table()
    if profile not in PROFILES:
        die("unknown profile %s (use %s)" % (profile, ", ".join(PROFILES)))
    want = set()
    want.update(regdb)                                  # regulatory.db / .p7s
    if profile == "setup":
        for fam, ids in (("iwlwifi", IWL_MODERN), ("mt7921e", MT_ROWS), ("rtw89", RTW_ROWS),
                         ("btusb", BT_ROWS)):
            for f, _ven, dev, idxs in devs:
                if f == fam and dev in ids:
                    want.update(idxs)
    elif profile == "vivobook":
        # ASUS Vivobook X1502ZA: 14c3:7961 wifi, 8086:4626 graphics, 13d3:3563 BT
        for fam, ids in (("mt7921e", [0x7961]), ("i915", [0x4626])):
            for f, _ven, dev, idxs in devs:
                if f == fam and dev in ids:
                    want.update(idxs)
        for nm in BT_VIVO:
            want.add(next(i for i, b in enumerate(blobs) if b[0] == nm))
    elif profile == "common":
        for f, _ven, _dev, idxs in devs:
            if f in COMMON_FAMS:
                want.update(idxs)
        for nm in BT_MTK_ALL:
            want.add(next(i for i, b in enumerate(blobs) if b[0] == nm))
    elif profile == "all":
        for f, _ven, _dev, idxs in devs:
            want.update(idxs)
        for nm in BT_MTK_ALL:
            want.add(next(i for i, b in enumerate(blobs) if b[0] == nm))
    return blobs, devs, defs, sorted(want)


def cards():
    """list every device row of the pinned table with the bytes its files cost"""
    blobs, devs, defs, _regdb = table()
    rows = []
    for fam, ven, dev, idxs in devs:
        sz = sum(blobs[i][2] for i in idxs)
        rows.append((fam, ven, dev, len(idxs), sz))
    rows.sort()
    for fam, ven, dev, n, sz in rows:
        print("%-9s %04x:%04x %2d files %9d bytes (%.1f MB)" % (fam, ven, dev, n, sz, sz / 1e6))
    print("(by family: use plan --profile vivobook|common|all)")

def plan(profile="setup"):
    blobs, devs, defs, want = wanted_indexes(profile)
    total = sum(blobs[i][2] for i in want)
    print("profile %s: linux-firmware tag %s, wireless-regdb %s" % (profile, defs.get("LG_FW_TAG"), defs.get("LG_FW_REGDB_TAG")))
    print("%d files, %d bytes (%.1f MB)" % (len(want), total, total / 1e6))
    fams = {}
    for i in want:
        name = blobs[i][0]
        fam = ("regdb" if name.startswith("regulatory") else
               "mediatek" if name.startswith("mediatek/") else
               "rtw89" if name.startswith("rtw89/") else
               "bluetooth" if name.startswith("intel/ibt-") else "intel iwlwifi")
        fams.setdefault(fam, [0, 0])
        fams[fam][0] += 1
        fams[fam][1] += blobs[i][2]
    for fam, (n, b) in sorted(fams.items()):
        print("  %-14s %2d files %8d bytes" % (fam, n, b))
    for i in want:
        print("  %3d %9d %s" % (i, blobs[i][2], blobs[i][0]))
    return 0


def url_for(blobs, defs, i):
    name, path, size, sha = blobs[i]
    if path.startswith("https://"):
        return path                                    # the wireless-regdb release
    return "%s%s?h=%s" % (defs["LG_FW_BASE"], path, defs["LG_FW_TAG"])


def fetch(dst, only=None, profile="setup"):
    blobs, devs, defs, want = wanted_indexes(profile)
    if only:
        want = [i for i in want if blobs[i][0] in only]
    os.makedirs(dst, exist_ok=True)
    rc = 0
    for i in want:
        name, path, size, sha = blobs[i]
        # store under the driver's request name (the table's `name`): iwlwifi's
        # ucode has no vendor prefix, mediatek/ and rtw89/ keep one. That is
        # exactly what request_firmware() asks and what KldFw serves, so the
        # unpacked KVFS tree works for the KLD container unchanged.
        out = os.path.join(dst, name)
        os.makedirs(os.path.dirname(out) or ".", exist_ok=True)
        if os.path.isfile(out) and os.path.getsize(out) == size and \
                hashlib.sha256(open(out, "rb").read()).hexdigest() == sha:
            print("  have %s" % name)
            continue
        url = url_for(blobs, defs, i)
        tmp = out + ".part"
        r = subprocess.run(["curl", "-fsS", "--retry", "4", "--max-time", "300",
                            "-o", tmp, url])
        if r.returncode != 0:
            print("  FAIL %s (curl %d)" % (name, r.returncode), file=sys.stderr)
            rc = 1
            continue
        data = open(tmp, "rb").read()
        got = hashlib.sha256(data).hexdigest()
        if len(data) != size or got != sha:
            print("  FAIL %s size %d/%d sha %s" % (name, len(data), size, got), file=sys.stderr)
            os.unlink(tmp)
            rc = 1
            continue
        os.replace(tmp, out)
        print("  ok   %s (%d bytes)" % (name, size))
    # the tree's WHENCE and the licence texts: the ISO should say what it carries
    for extra in EXTRA_TREE:
        out = os.path.join(dst, extra)
        if os.path.isfile(out):
            continue
        url = "%s%s?h=%s" % (defs["LG_FW_BASE"], extra, defs["LG_FW_TAG"])
        if subprocess.run(["curl", "-fsS", "--retry", "3", "--max-time", "180",
                           "-o", out, url]).returncode != 0:
            print("  note: %s not fetched" % extra, file=sys.stderr)
    for lic in LICENCES:
        out = os.path.join(dst, os.path.basename(lic))
        if os.path.isfile(out):
            continue
        url = "%s%s?h=%s" % (defs["LG_FW_BASE"], lic, defs["LG_FW_TAG"])
        if subprocess.run(["curl", "-fsS", "--retry", "3", "--max-time", "180",
                           "-o", out, url]).returncode != 0:
            print("  note: %s not fetched" % lic, file=sys.stderr)
    for lic in REGDB_LICENCES:
        out = os.path.join(dst, "wireless-regdb-" + lic)
        if os.path.isfile(out):
            continue
        url = "%s%s?h=%s" % (REGDB_BASE, lic, defs["LG_FW_REGDB_TAG"])
        if subprocess.run(["curl", "-fsS", "--retry", "3", "--max-time", "180",
                           "-o", out, url]).returncode != 0:
            print("  note: wireless-regdb %s not fetched" % lic, file=sys.stderr)
    return rc


def verify(dst, profile="setup"):
    blobs, devs, defs, want = wanted_indexes(profile)
    bad = 0
    for i in want:
        name, path, size, sha = blobs[i]
        out = os.path.join(dst, name)
        if not os.path.isfile(out):
            print("  MISSING %s" % name)
            bad += 1
            continue
        data = open(out, "rb").read()
        if len(data) != size or hashlib.sha256(data).hexdigest() != sha:
            print("  BAD %s" % name)
            bad += 1
    print("%d files, %d bad" % (len(want), bad))
    return 1 if bad else 0


def make_tar(dst, out, limit_mb=0, profile="setup"):
    """ustar of the fetched files, keeping the driver's request name
    (intel-less iwlwifi names, mediatek/..., rtw89/...) at the archive root,
    which is what kurono_kernel.cpp unpacked them as and what the Wi-Fi driver
    asks request_firmware() by."""
    blobs, devs, defs, want = wanted_indexes(profile)
    names = sorted({blobs[i][0] for i in want})
    missing = [n for n in names if not os.path.isfile(os.path.join(dst, n))]
    if missing:
        die("not fetched: %s" % ", ".join(missing))
    # deterministic order + mtime so the ISO is reproducible
    docs = [e for e in EXTRA_TREE if os.path.isfile(os.path.join(dst, e))]
    docs += [os.path.basename(l) for l in LICENCES if os.path.isfile(os.path.join(dst, os.path.basename(l)))]
    docs += ["wireless-regdb-" + l for l in REGDB_LICENCES
             if os.path.isfile(os.path.join(dst, "wireless-regdb-" + l))]
    names += docs
    total = 0
    with tarfile.open(out, "w", format=tarfile.USTAR_FORMAT) as tf:
        for n in sorted(names):
            p = os.path.join(dst, n)
            sz = os.path.getsize(p)
            total += sz
            ti = tf.gettarinfo(p, arcname=n)
            ti.uid = ti.gid = 0
            ti.uname = ti.gname = "root"
            ti.mtime = 0
            ti.mode = 0o644
            with open(p, "rb") as fh:
                tf.addfile(ti, fh)
    print("tar %s: %d files, %d bytes (%.1f MB)" % (out, len(names), total, total / 1e6))
    if limit_mb and total > limit_mb * 1000000:
        die("set is %.1f MB, over the %d MB limit" % (total / 1e6, limit_mb))
    return 0


def main():
    ap = argparse.ArgumentParser(description="the setup ISO's Wi-Fi firmware set")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("plan"); p.add_argument("--profile", default="setup", choices=PROFILES)
    sub.add_parser("cards")
    f = sub.add_parser("fetch")
    f.add_argument("dir")
    f.add_argument("--only", default="", help="comma separated store names")
    f.add_argument("--profile", default="setup", choices=PROFILES)
    v = sub.add_parser("verify")
    v.add_argument("dir")
    v.add_argument("--profile", default="setup", choices=PROFILES)
    t = sub.add_parser("tar")
    t.add_argument("dir")
    t.add_argument("out")
    t.add_argument("--limit", type=int, default=0, help="MB cap, 0 = none")
    t.add_argument("--profile", default="setup", choices=PROFILES)
    a = ap.parse_args()
    if a.cmd == "plan":
        return plan(a.profile)
    if a.cmd == "cards":
        return cards()
    if a.cmd == "fetch":
        only = [x for x in a.only.split(",") if x] or None
        return fetch(a.dir, only, a.profile)
    if a.cmd == "verify":
        return verify(a.dir, a.profile)
    if a.cmd == "tar":
        return make_tar(a.dir, a.out, a.limit, a.profile)
    return 2

if __name__ == "__main__":
    sys.exit(main())

# end
