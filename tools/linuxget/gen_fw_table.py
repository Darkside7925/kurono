#!/usr/bin/env python3
# gen_fw_table writes src/system/lg_fw_table.h, the pinned firmware table of the Kurono setup
# downloader. For every pci device that a KLD family driver binds, the table lists the exact firmware
# files that driver can request, under the name the driver passes to request_firmware. Each entry has
# the real path of the file in the linux-firmware tree at a pinned tag, its size and its sha256.

#   nouveau  linux 6.18.71's r570 gsp firmware of the chips the container is
#            granted (kld/families/nouveau.manifest): gsp, bootloader, fmc.
#   e1000e, bochs, drmcirrus, i2chid: the drivers request no firmware.
# wireless families all get regulatory.db and regulatory.db.p7s (cfg80211),
# from wireless-regdb (linux-firmware does not carry them), named by index in
# lg_fw_regdb / lg_fw_regdb_p7s.
import argparse
import hashlib
import os
import posixpath
import re
import subprocess
import sys

ANY = 0xFFFF
FW_URL = "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/"
REGDB_URL = "https://git.kernel.org/pub/scm/linux/kernel/git/wens/wireless-regdb.git/plain/"

warnings = []

def warn(msg):
    warnings.append(msg)
    sys.stderr.write("gen_fw_table: warning: %s\n" % msg)

def die(msg):
    sys.stderr.write("gen_fw_table: %s\n" % msg)
    sys.exit(1)

def rd(path):
    with open(path, "r", errors="replace") as f:
        return f.read()

# c source helpers

def strip_c(text):
    text = text.replace("\\\n", " ")
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"(?m)^([^\"\n]*?)//[^\n]*", r"\1", text)
    return text

def match_close(text, i, open_ch="{", close_ch="}"):
    """index just past the bracket that closes text[i] (an opening bracket)."""
    depth = 0
    j = i
    n = len(text)
    while j < n:
        c = text[j]
        if c == '"':
            j += 1
            while j < n and text[j] != '"':
                j += 2 if text[j] == "\\" else 1
        elif c == open_ch:
            depth += 1
        elif c == close_ch:
            depth -= 1
            if depth == 0:
                return j + 1
        j += 1
    raise ValueError("unbalanced bracket")

def split_args(s):
    out, depth, cur = [], 0, []
    for c in s:
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        if c == "," and depth == 0:
            out.append("".join(cur).strip())
            cur = []
        else:
            cur.append(c)
    out.append("".join(cur).strip())
    return out

def object_defines(text):
    """object-like #defines (name -> body), line continuations already joined."""
    defs = {}
    for m in re.finditer(r"(?m)^[ \t]*#[ \t]*define[ \t]+(\w+)(?![\w(])[ \t]*(.*)$", text):
        defs[m.group(1)] = m.group(2).strip()
    return defs

def expand(text, defs, depth=0):
    """textual expansion of object-like macros (enough for the cfg structs)."""
    if depth > 12:
        return text
    def sub(m):
        w = m.group(0)
        if w in defs:
            return expand(defs[w], defs, depth + 1)
        return w
    return re.sub(r"[A-Za-z_]\w*", sub, text)

def c_string(expr):
    """value of a c string literal expression (adjacent literals joined)."""
    parts = re.findall(r'"((?:[^"\\]|\\.)*)"', expr)
    if not parts or re.sub(r'"(?:[^"\\]|\\.)*"|\s', "", expr):
        return None
    return "".join(parts)

def c_int(expr):
    e = expr.strip()
    if re.fullmatch(r"[0-9xXa-fA-F+\-*() \t]+", e):
        try:
            return int(eval(e, {"__builtins__": {}}, {}))
        except Exception:
            return None
    return None

# the linux-firmware tree

class FwTree:
    def __init__(self, root):
        self.root = root
        self.files = set()
        for dp, dn, fn in os.walk(root):
            if "/.git" in dp or dp.endswith(".git"):
                continue
            for f in fn:
                rel = os.path.relpath(os.path.join(dp, f), root).replace(os.sep, "/")
                self.files.add(rel)
        self.links = {}
        whence = os.path.join(root, "WHENCE")
        if not os.path.isfile(whence):
            die("no WHENCE in %s" % root)
        for line in rd(whence).splitlines():
            m = re.match(r"^Link:\s+(\S+)\s+->\s+(\S+)\s*$", line)
            if m:
                name, tgt = m.group(1), m.group(2)
                self.links[name] = posixpath.normpath(posixpath.join(posixpath.dirname(name), tgt))
        self._h = {}

    def real(self, name):
        """the real file path a request name resolves to, or None."""
        if name in self.files:
            return name
        t = self.links.get(name)
        if t and t in self.files:
            return t
        return None

    def names(self):
        return self.files | set(self.links)

    def info(self, path):
        if path not in self._h:
            data = open(os.path.join(self.root, path), "rb").read()
            self._h[path] = (len(data), hashlib.sha256(data).hexdigest())
        return self._h[path]

class Blobs:
    """deduplicated blob list; a blob is (request name, path, size, sha256)."""
    def __init__(self, fw):
        self.fw = fw
        self.list = []
        self.idx = {}

    def add(self, name, path=None):
        real = path or self.fw.real(name)
        if not real:
            return None
        key = (name, real)
        if key not in self.idx:
            size, sha = self.fw.info(real)
            self.idx[key] = len(self.list)
            self.list.append((name, real, size, sha))
        return self.idx[key]

    def add_url(self, name, url, data):
        key = (name, url)
        if key not in self.idx:
            self.idx[key] = len(self.list)
            self.list.append((name, url, len(data), hashlib.sha256(data).hexdigest()))
        return self.idx[key]

# device records

class Dev:
    def __init__(self, family, vendor, device, sv, sd, blobs):
        self.family, self.vendor, self.device = family, vendor, device
        self.sv, self.sd = sv, sd
        self.blobs = sorted(set(blobs))

devs = []

# iwlwifi

def parse_iwl_ids(text):
    """container --kld-fw lines -> entries."""
    ents = []
    for line in text.splitlines():
        parts = line.split()
        if len(parts) < 8 or parts[0] != "iwlwifi":
            continue
        toks = {}
        for t in parts[7:]:
            if "=" in t:
                k, v = t.split("=", 1)
                toks[k] = v
        def h(s):
            v = int(s, 16)
            return ANY if v >= 0xFFFF else v
        e = {"v": int(parts[1], 16), "d": int(parts[2], 16), "sv": h(parts[3]), "sd": h(parts[4]), "toks": toks}
        e["trans"] = toks.get("trans") == "1"
        ents.append(e)
    return ents

def parse_iwl_cfgs(src):
    """cfg name -> dict(pre, mac, fam, lo, hi) from cfg/*.c."""
    cfgdir = os.path.join(src, "cfg")
    hdr = strip_c(rd(os.path.join(src, "iwl-config.h")))
    fam_enum = re.search(r"enum\s+iwl_device_family\s*\{(.*?)\}", hdr, re.S)
    fams = [x.strip() for x in fam_enum.group(1).split(",") if x.strip()]
    famnum = {n.replace("IWL_DEVICE_FAMILY_", ""): i for i, n in enumerate(fams)}
    cfgs = {}
    for fn in sorted(os.listdir(cfgdir)):
        if not fn.endswith(".c"):
            continue
        text = strip_c(rd(os.path.join(cfgdir, fn)))
        defs = object_defines(text)
        defs.update({k: v for k, v in object_defines(hdr).items() if k not in defs})
        for m in re.finditer(r"\bconst\s+struct\s+iwl_cfg\s+(\w+)\s*=\s*\{", text):
            end = match_close(text, m.end() - 1)
            body = expand(text[m.end():end - 1], defs)
            c = {"pre": None, "mac": None, "fam": None, "lo": None, "hi": None}
            mm = re.search(r"\.fw_name_pre\s*=\s*([^,]+),", body)
            if mm:
                c["pre"] = c_string(mm.group(1))
            mm = re.search(r"\.fw_name_mac\s*=\s*([^,]+),", body)
            if mm:
                c["mac"] = c_string(mm.group(1))
            mm = re.search(r"device_family\s*=\s*IWL_DEVICE_FAMILY_(\w+)", body)
            if mm:
                c["fam"] = famnum.get(mm.group(1))
            else:
                # the 9000 cfgs carry no trans block: the family is the cfg file's (cfg/9000.c).
                c["fam"] = famnum.get(os.path.splitext(fn)[0].upper())
            for k, f in (("lo", "ucode_api_min"), ("hi", "ucode_api_max")):
                mm = re.search(r"\.%s\s*=\s*([^,]+)," % f, body)
                if mm:
                    c[k] = c_int(mm.group(1))
            cfgs[m.group(1)] = c
    return cfgs

SIL = {"A": "a", "B": "b", "C": "c", "D": "d", "E": "e", "TC": "a", "Z": "z"}

def parse_iwl_rows(src):
    """iwl_dev_info_table rows (pcie/drv.c)."""
    text = strip_c(rd(os.path.join(src, "pcie", "drv.c")))
    m = re.search(r"iwl_dev_info_table\[\]\s*=\s*\{", text)
    end = match_close(text, m.end() - 1)
    body = "\n".join(l for l in text[m.end():end].splitlines() if not l.lstrip().startswith("#"))
    rows = []
    for mm in re.finditer(r"\b(_?IWL_DEV_INFO)\s*\(", body):
        e = match_close(body, mm.end() - 1, "(", ")")
        a = split_args(body[mm.end():e - 1])
        if mm.group(1) == "IWL_DEV_INFO":
            dev, sub, cfg = a[0], a[1], a[2]
            r = dict(dev=dev, sub=sub, mac=None, ms=None, rf=None, cdb=None, rs=None, cfg=cfg)
        else:
            if len(a) != 12:
                warn("odd _IWL_DEV_INFO arity %d" % len(a))
                continue
            r = dict(dev=a[0], sub=a[1], mac=a[2], ms=a[3], rf=a[4], rs=a[6], cdb=a[9], cfg=a[10])
        def num(s):
            return None if s in ("IWL_CFG_ANY", None) else int(s, 16)
        r["dev"], r["sub"] = num(r["dev"]), num(r["sub"])
        r["mac"] = None if r["mac"] in (None, "IWL_CFG_ANY") else r["mac"].replace("IWL_CFG_MAC_TYPE_", "")
        r["rf"] = None if r["rf"] in (None, "IWL_CFG_ANY") else r["rf"].replace("IWL_CFG_RF_TYPE_", "")
        def step(s):
            if s in (None, "IWL_CFG_ANY"):
                return None
            return SIL.get(s.replace("SILICON_", "").replace("_STEP", ""))
        r["ms"], r["rs"] = step(r["ms"]), step(r["rs"])
        r["cdb"] = {"IWL_CFG_CDB": "4", "IWL_CFG_NO_CDB": ""}.get(r["cdb"])
        rows.append(r)
    return rows

RF_NAMES = {"HR1": ("hr",), "HR2": ("hr",), "GF": ("gf",), "FM": ("fm",), "WH": ("wh", "whtc")}

def iwl_prefixes_for_mac(fw, mac, row):
    """existing request-name prefixes iwlwifi-<mac>-<s>0-<rf>[4]-<s>0 a row allows."""
    out = set()
    rx = re.compile(r"^(iwlwifi-%s-([a-z])0-(hr|gf|fm|whtc|wh)(4?)-([a-z])0)-\d+\.ucode$" % re.escape(mac))
    for n in fw.names():
        mm = rx.match(n)
        if not mm:
            continue
        pre, ms, rf, cdb, rs = mm.groups()
        if row["ms"] and row["ms"] != ms:
            continue
        if row["rf"]:
            if row["rf"] not in RF_NAMES or rf not in RF_NAMES[row["rf"]]:
                continue
        if row["cdb"] is not None and row["cdb"] != cdb:
            continue
        if rf == "hr" and rs != "b":
            continue
        if rf == "whtc" and rs != "a":
            continue
        if rf in ("gf", "fm", "wh") and row["rs"] and row["rs"] != rs:
            continue
        out.add(pre)
    return out

def iwl_pick(fw, prefix, lo, hi, blobs):
    """the file iwl_request_firmware loads: the newest api in [lo, hi]."""
    got = []
    for api in range(hi, lo - 1, -1):
        name = "%s-%d.ucode" % (prefix, api)
        if fw.real(name):
            got.append(blobs.add(name))
            break
    pn = prefix + ".pnvm"
    if fw.real(pn):
        got.append(blobs.add(pn))
    return got

def crosscheck(args, family, got):
    """compare the pci ids this script derived with the built container's own table."""
    elf = os.path.join(args.kld_build, family, "kld-%s.elf" % family)
    if not os.path.isfile(elf):
        sys.stderr.write("gen_fw_table: %s: no container built, pci ids not cross-checked\n" % family)
        return
    r = subprocess.run([elf, "--kld-ids"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=120)
    have = set()
    for line in r.stdout.decode("utf-8", "replace").splitlines():
        p = line.split()
        if len(p) >= 3:
            have.add((int(p[1], 16), int(p[2], 16)))
    if have != got:
        warn("%s: container ids differ: only in container %s, only derived %s" % (
            family, sorted(have - got), sorted(got - have)))
    else:
        sys.stderr.write("gen_fw_table: %s: %d pci ids match the container's table\n" % (family, len(have)))

def do_iwlwifi(args, fw, blobs):
    kb = args.kld_build
    elf = os.path.join(kb, "iwlwifi", "kld-iwlwifi.elf")
    ids_file = os.path.join(kb, "ids", "iwlwifi.fw")
    if os.path.isfile(elf):
        r = subprocess.run([elf, "--kld-fw"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=120)
        if r.returncode != 0 or not r.stdout:
            die("%s --kld-fw failed (%d)" % (elf, r.returncode))
        text = r.stdout.decode("utf-8", "replace")
    elif os.path.isfile(ids_file):
        text = rd(ids_file)
    else:
        die("no iwlwifi container: make -C kld driver=iwlwifi LINUX=%s (looked for %s)" % (args.linux, elf))
    ents = parse_iwl_ids(text)
    src = os.path.join(args.linux, "drivers/net/wireless/intel/iwlwifi")
    cfgs = parse_iwl_cfgs(src)
    rows = parse_iwl_rows(src)
    for r in rows:
        c = cfgs.get(r["cfg"])
        if not c:
            warn("table row names unknown cfg %s" % r["cfg"])
        r["c"] = c
    n_trans = n_direct = 0
    cross_extra = cross_missing = 0
    for e in ents:
        got = set()
        if not e["trans"]:
            n_direct += 1
            t = e["toks"]
            pre, mac = t.get("pre", "-"), t.get("mac", "-")
            lo, hi = int(t.get("min", "0")), int(t.get("max", "0"))
            if pre != "-":
                got.update(iwl_pick(fw, pre, lo, hi, blobs))
            elif mac != "-":
                row = dict(ms=None, rf=None, cdb=None, rs=None)
                for p in sorted(iwl_prefixes_for_mac(fw, mac, row)):
                    got.update(iwl_pick(fw, p, lo, hi, blobs))
            else:
                warn("entry %04x:%04x names no firmware" % (e["v"], e["d"]))
        else:
            n_trans += 1
            fam = int(e["toks"]["fam"])
            want = {}      # (pre, mac) -> (lo, hi, rows)
            for r in rows:
                c = r["c"]
                if not c or c["fam"] != fam:
                    continue
                if r["dev"] is not None and r["dev"] != e["d"]:
                    continue
                if r["sub"] is not None and e["sd"] != ANY and r["sub"] != e["sd"]:
                    continue
                if c["lo"] is None or c["hi"] is None:
                    warn("cfg %s has no api range" % r["cfg"])
                    continue
                key = (c["pre"], c["mac"])
                ent = want.setdefault(key, [c["lo"], c["hi"], []])
                ent[0], ent[1] = min(ent[0], c["lo"]), max(ent[1], c["hi"])
                ent[2].append(r)
            # cross check against the container's own candidate list
            seen = set()
            nc = int(e["toks"].get("cands", "0"))
            for i in range(nc):
                p = e["toks"].get("c%d.pre" % i, "-")
                m = e["toks"].get("c%d.mac" % i, "-")
                seen.add((None if p == "-" else p, None if m == "-" else m))
            cross_missing += len(seen - set(want))
            cross_extra += len(set(want) - seen)
            for (pre, mac), (lo, hi, rl) in sorted(want.items(), key=lambda kv: str(kv[0])):
                if pre:
                    got.update(iwl_pick(fw, pre, lo, hi, blobs))
                elif mac:
                    pres = set()
                    for r in rl:
                        pres |= iwl_prefixes_for_mac(fw, mac, r)
                    for p in sorted(pres):
                        got.update(iwl_pick(fw, p, lo, hi, blobs))
        got.discard(None)
        if got:
            devs.append(Dev("iwlwifi", e["v"], e["d"], e["sv"], e["sd"], got))
        else:
            sys.stderr.write("gen_fw_table: iwlwifi %04x:%04x sub %04x: no firmware at the tag\n" % (e["v"], e["d"], e["sd"]))
    sys.stderr.write("gen_fw_table: iwlwifi %d id entries (%d direct, %d via dev_info_table); container cands not found by the "
                     "table walk: %d, table rows beyond the container's list: %d\n" % (len(ents), n_direct, n_trans, cross_missing, cross_extra))
    if cross_missing:
        warn("iwlwifi: %d container candidates were not reproduced by the table walk" % cross_missing)

# mt7921e

def pci_vendor(linux, name):
    m = re.search(r"#define\s+%s\s+(0x[0-9a-fA-F]+)" % name, rd(os.path.join(linux, "include/linux/pci_ids.h")))
    if not m:
        die("no %s in pci_ids.h" % name)
    return int(m.group(1), 16)

def do_mt7921e(args, fw, blobs):
    mt = os.path.join(args.linux, "drivers/net/wireless/mediatek/mt76")
    hdr = strip_c(rd(os.path.join(mt, "mt792x.h")))
    defs = object_defines(hdr)
    pci = strip_c(rd(os.path.join(mt, "mt7921/pci.c")))
    tbl = re.search(r"mt7921_pci_device_table\[\]\s*=\s*\{(.*?)\n\};", pci, re.S)
    if not tbl:
        die("mt7921 pci table not found")
    n = 0
    for m in re.finditer(r"PCI_DEVICE\(\s*(\w+)\s*,\s*(0x[0-9a-fA-F]+)\s*\)\s*,\s*\.driver_data\s*=\s*\(kernel_ulong_t\)\s*(\w+)", tbl.group(1)):
        vend = pci_vendor(args.linux, m.group(1))
        wm = c_string(defs[m.group(3)])
        patch_macro = m.group(3).replace("_FIRMWARE_WM", "_ROM_PATCH")
        patch = c_string(defs[patch_macro])
        got = [blobs.add(wm), blobs.add(patch)]
        if None in got:
            warn("mt7921e %04x:%s: %s or %s missing at the tag" % (vend, m.group(2), wm, patch))
            got = [g for g in got if g is not None]
        if got:
            devs.append(Dev("mt7921e", vend, int(m.group(2), 16), ANY, ANY, got))
            n += 1
    ids = set(re.findall(r"PCI_DEVICE\(\s*(\w+)\s*,\s*(0x[0-9a-fA-F]+)", tbl.group(1)))
    crosscheck(args, "mt7921e", {(pci_vendor(args.linux, v), int(d, 16)) for v, d in ids})
    sys.stderr.write("gen_fw_table: mt7921e %d pci ids\n" % n)

def do_mt7925(args, fw, blobs):
    mt = os.path.join(args.linux, "drivers/net/wireless/mediatek/mt76")
    hdr = strip_c(rd(os.path.join(mt, "mt792x.h")))
    defs = object_defines(hdr)
    pci = strip_c(rd(os.path.join(mt, "mt7925/pci.c")))
    tbl = re.search(r"mt7925_pci_device_table\[\]\s*=\s*\{(.*?)\n\};", pci, re.S)
    if not tbl:
        die("mt7925 pci table not found")
    n = 0
    ids = set()
    for m in re.finditer(r"PCI_DEVICE\(\s*(\w+)\s*,\s*(0x[0-9a-fA-F]+)\s*\)\s*,\s*\.driver_data\s*=\s*\(kernel_ulong_t\)\s*(\w+)", tbl.group(1)):
        vend = pci_vendor(args.linux, m.group(1))
        devid = int(m.group(2), 16)
        ids.add((vend, devid))
        wm = c_string(defs[m.group(3)])
        patch_macro = m.group(3).replace("_FIRMWARE_WM", "_ROM_PATCH")
        patch = c_string(defs[patch_macro])
        got = [blobs.add(wm), blobs.add(patch)]
        if None in got:
            warn("mt7925 %04x:%04x: %s or %s missing at the tag" % (vend, devid, wm, patch))
            got = [g for g in got if g is not None]
        if got:
            devs.append(Dev("mt7925", vend, devid, ANY, ANY, got))
            n += 1
    crosscheck(args, "mt7925", ids)
    sys.stderr.write("gen_fw_table: mt7925 %d pci ids\n" % n)

# rtw89

def do_rtw89(args, fw, blobs):
    rt = os.path.join(args.linux, "drivers/net/wireless/realtek/rtw89")
    mk = rd(os.path.join(args.kld_src, "Makefile"))
    m = re.search(r"DRVSRCS_rtw89\s*:=(.*?)\n\n", mk, re.S)
    built = set(re.findall(r"rtw89/(rtw\d+[a-z]*e)\.c", m.group(1)))
    n = 0
    derived = set()
    for chip in sorted(built):
        text = strip_c(rd(os.path.join(rt, chip + ".c")))
        info = {}
        for mm in re.finditer(r"static const struct rtw89_driver_info (\w+)\s*=\s*\{(.*?)\n\};", text, re.S):
            cm = re.search(r"\.chip\s*=\s*&(\w+)", mm.group(2))
            info[mm.group(1)] = cm.group(1)
        idt = re.search(r"static const struct pci_device_id \w+\[\]\s*=\s*\{(.*?)\n\};", text, re.S)
        # the chip source file that holds the chip info: rtw8852be -> rtw8852b.c
        csrc = os.path.join(rt, chip[:-1] + ".c")
        ctext = strip_c(rd(csrc))
        cdefs = object_defines(ctext)
        for mm in re.finditer(r"PCI_DEVICE\(\s*(\w+)\s*,\s*(0x[0-9a-fA-F]+)\s*\)\s*,\s*\.driver_data\s*=\s*\(kernel_ulong_t\)\s*&(\w+)", idt.group(1)):
            vend = pci_vendor(args.linux, mm.group(1))
            chipinfo = info[mm.group(3)]
            cm = re.search(r"\b%s\s*=\s*\{(.*?)\n\};" % chipinfo, ctext, re.S)
            body = expand(cm.group(1), cdefs)
            base = c_string(re.search(r"\.fw_basename\s*=\s*([^,]+),", body).group(1))
            fmax = c_int(re.search(r"\.fw_format_max\s*=\s*([^,]+),", body).group(1))
            got = None
            for f in range(fmax, -1, -1):
                name = "%s.bin" % base if f <= 0 else "%s-%d.bin" % (base, f)
                if fw.real(name):
                    got = blobs.add(name)
                    break
            if got is None:
                warn("rtw89 %s: no %s*.bin at the tag" % (chip, base))
                continue
            devs.append(Dev("rtw89", vend, int(mm.group(2), 16), ANY, ANY, [got]))
            derived.add((vend, int(mm.group(2), 16)))
            n += 1
    crosscheck(args, "rtw89", derived)
    sys.stderr.write("gen_fw_table: rtw89 %d pci ids (chips built by the container: %s)\n" % (n, " ".join(sorted(built))))

# ath11k / ath12k

def ath_hw_dirs(text, table):
    """hw_rev -> fw.dir from the ath1xk hw_params table."""
    text = strip_c(text)
    m = re.search(r"%s\[\]\s*=\s*\{" % table, text)
    if not m:
        die("no %s table" % table)
    out = {}
    i = m.end()
    n = len(text)
    while i < n:
        c = text[i]
        if c == "}":
            break
        if c != "{":
            i += 1
            continue
        end = match_close(text, i)
        body = text[i:end]
        rev = re.search(r"\.hw_rev\s*=\s*ATH(?:11|12)K_HW_(\w+)", body)
        fw = re.search(r"\.fw\s*=\s*\{.*?\.dir\s*=\s*\"([^\"]+)\"", body, re.S)
        if rev and fw:
            out[rev.group(1)] = fw.group(1)
        i = end
    if not out:
        die("no fw dirs in %s" % table)
    return out

def ath_fw_candidates(args, fw, blobs, root, dirs):
    names = ("firmware-2.bin", "board-2.bin", "board.bin", "amss.bin", "m3.bin",
             "caldata.bin", "regdb.bin")
    got = []
    for d in sorted(set(dirs)):
        one = []
        for base in names:
            nm = "%s/%s/%s" % (root, d, base)
            if fw.real(nm):
                b = blobs.add(nm)
                if b is not None:
                    one.append(b)
        if not one:
            warn("%s/%s: no firmware files at the tag" % (root, d))
        got.extend(one)
    return got

def do_ath(args, fw, blobs, family):
    root = os.path.join(args.linux, "drivers/net/wireless/ath", family)
    pci = strip_c(rd(os.path.join(root, "pci.c")))
    pdefs = object_defines(pci)
    tbl = re.search(r"pci_id_table\[\]\s*=\s*\{(.*?)\n\};", pci, re.S)
    if not tbl:
        die("%s pci table not found" % family)
    ids = {}
    for m in re.finditer(r"PCI_VDEVICE\(\s*(\w+)\s*,\s*(\w+)\s*\)", tbl.group(1)):
        vend = pci_vendor(args.linux, "PCI_VENDOR_ID_" + m.group(1))
        dv = pdefs.get(m.group(2), m.group(2))
        mm = re.search(r"0x[0-9a-fA-F]+", dv)
        if not mm:
            die("%s device macro %s not found" % (family, m.group(2)))
        ids[m.group(2)] = (vend, int(mm.group(0), 16))
    hwfile = "core.c" if family == "ath11k" else "hw.c"
    hwdirs = ath_hw_dirs(rd(os.path.join(root, hwfile)), family + "_hw_params")
    # every ATHxxK_HW_* a probe case names belongs to that pci device.
    cases = []
    for macro in ids:
        m = re.search(r"case\s+%s\s*:" % re.escape(macro), pci)
        if m:
            cases.append((m.start(), macro))
    cases.sort()
    n = 0
    for ci, (pos, macro) in enumerate(cases):
        end = cases[ci + 1][0] if ci + 1 < len(cases) else len(pci)
        block = pci[pos:end]
        revs = re.findall(r"ATH(?:11|12)K_HW_(\w+)", block)
        dirs = [hwdirs[r] for r in revs if r in hwdirs]
        if not dirs:
            warn("%s %s: no hw_params fw dir for its probe cases" % (family, macro))
            continue
        vend, devid = ids[macro]
        got = ath_fw_candidates(args, fw, blobs, family, dirs)
        if got:
            devs.append(Dev(family, vend, devid, ANY, ANY, got))
            n += 1
    crosscheck(args, family, {(ids[m][0], ids[m][1]) for _, m in cases})
    sys.stderr.write("gen_fw_table: %s %d pci ids\n" % (family, n))


# realtek r8169 (all chip versions share one pci id table; the chip version
# and firmware name come from TxConfig XID at probe, so every r8169 id lists
# every firmware the driver can ask for).

def do_r8169(args, fw, blobs):
    src = strip_c(rd(os.path.join(args.linux, "drivers/net/ethernet/realtek/r8169_main.c")))
    defs = object_defines(src)
    # chip info entries name the firmware macro per mac version.
    m = re.search(r"rtl_chip_infos\[\]\s*=\s*\{(.*?)\n\};", src, re.S)
    if not m:
        die("r8169 chip info table not found")
    seen = []
    for tok in re.findall(r"\bFIRMWARE_[A-Z0-9_]+\b", m.group(1)):
        name = c_string(defs.get(tok, ""))
        if name and name not in seen:
            seen.append(name)
    if not seen:
        die("r8169: no firmware names in rtl_chip_infos")
    got = []
    for name in seen:
        b = blobs.add(name)
        if b is None:
            warn("r8169: %s missing at the tag" % name)
            continue
        got.append(b)
    if not got:
        return
    tbl = re.search(r"rtl8169_pci_tbl\[\]\s*=\s*\{(.*?)\n\};", src, re.S)
    if not tbl:
        die("r8169 pci table not found")
    ids = []
    body = tbl.group(1)
    for mm in re.finditer(r"\{\s*PCI_VDEVICE\(\s*(\w+)\s*,\s*(0x[0-9a-fA-F]+)\s*\)", body):
        ids.append((pci_vendor(args.linux, "PCI_VENDOR_ID_" + mm.group(1)), int(mm.group(2), 16)))
    for mm in re.finditer(r"\{\s*PCI_VENDOR_ID_(\w+)\s*,\s*(0x[0-9a-fA-F]+)", body):
        ids.append((pci_vendor(args.linux, "PCI_VENDOR_ID_" + mm.group(1)), int(mm.group(2), 16)))
    for mm in re.finditer(r"\{\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*,", body):
        ids.append((int(mm.group(1), 16), int(mm.group(2), 16)))
    uniq = []
    for v, d in ids:
        if (v, d) not in uniq:
            uniq.append((v, d))
    for v, d in uniq:
        devs.append(Dev("r8169", v, d, ANY, ANY, list(got)))
    crosscheck(args, "r8169", set(uniq))
    sys.stderr.write("gen_fw_table: r8169 %d pci ids, %d firmware files\n" % (len(uniq), len(got)))

# realtek r8152 (USB net): the driver asks for its patch files by MODULE_FIRMWARE
# name. the setup carries them; the model runs a version that needs none.
def do_r8152(args, fw, blobs):
    src = strip_c(rd(os.path.join(args.linux, "drivers/net/usb/r8152.c")))
    defs = object_defines(src)
    names = []
    for tok in re.findall(r'MODULE_FIRMWARE\(\s*([A-Za-z0-9_]+)\s*\)', src):
        name = c_string(defs.get(tok, ""))
        if name and name not in names:
            names.append(name)
    if not names:
        die("r8152: no MODULE_FIRMWARE names")
    got = []
    for name in names:
        idx = blobs.add(name)
        if idx is None:
            warn("r8152: %s missing at the tag" % name)
            continue
        got.append(idx)
    if not got:
        die("r8152: none of the firmware files exist at the tag")
    sys.stderr.write("gen_fw_table: r8152 %d firmware files\n" % len(got))
    return got


# broadcom tg3: the driver asks for up to four tigon firmware files depending
# on the chip. every id in the container's own table lists all four that exist
# at the pinned tag; the bcm5755 model run needs none.
def do_tg3(args, fw, blobs):
    src = strip_c(rd(os.path.join(args.linux, "drivers/net/ethernet/broadcom/tg3.c")))
    defs = object_defines(src)
    names = []
    for tok in re.findall(r'MODULE_FIRMWARE\(\s*([A-Za-z0-9_]+)\s*\)', src):
        name = c_string(defs.get(tok, ""))
        if name and name not in names:
            names.append(name)
    if not names:
        die("tg3: no MODULE_FIRMWARE names")
    got = []
    for name in names:
        b = blobs.add(name)
        if b is None:
            warn("tg3: %s missing at the tag" % name)
            continue
        got.append(b)
    if not got:
        die("tg3: none of the firmware files exist at the tag")
    elf = os.path.join(args.kld_build, "tg3", "kld-tg3.elf")
    if not os.path.isfile(elf):
        die("no tg3 container: make -C kld driver=tg3 LINUX=%s" % args.linux)
    r = subprocess.run([elf, "--kld-ids"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=120)
    if r.returncode != 0 or not r.stdout:
        die("%s --kld-ids failed (%d)" % (elf, r.returncode))
    ids = []
    for line in r.stdout.decode("utf-8", "replace").splitlines():
        p = line.split()
        if len(p) >= 3 and p[0] == "tg3":
            vd = (int(p[1], 16), int(p[2], 16))
            if vd not in ids:
                ids.append(vd)
    if not ids:
        die("tg3: no pci ids")
    for v, d in ids:
        devs.append(Dev("tg3", v, d, ANY, ANY, list(got)))
    crosscheck(args, "tg3", set(ids))
    sys.stderr.write("gen_fw_table: tg3 %d pci ids, %d firmware files\n" % (len(ids), len(got)))

# i915

def pciid_macro_ids(pciids, name, seen=None):
    """device ids of an INTEL_*_IDS macro, nested macros followed."""
    m = re.search(r"#define\s+%s\s*\(MACRO__,\s*\.\.\.\)(.*?)(?=\n#|\Z)" % name, pciids, re.S)
    if not m:
        die("no %s in i915_pciids.h" % name)
    body = m.group(1)
    ids = [int(x, 16) for x in re.findall(r"MACRO__\(\s*(0x[0-9a-fA-F]+)", body)]
    for sub in re.findall(r"(INTEL_\w+_IDS)\(MACRO__", body):
        ids += pciid_macro_ids(pciids, sub)
    return ids

def do_i915(args, fw, blobs):
    d = os.path.join(args.linux, "drivers/gpu/drm/i915")
    pciids = strip_c(rd(os.path.join(args.linux, "include/drm/intel/i915_pciids.h")))
    pci = strip_c(rd(os.path.join(d, "i915_pci.c")))
    # info variable -> platform
    plat = {}
    pdefs = object_defines(pci)
    for m in re.finditer(r"static const struct intel_device_info (\w+)\s*=\s*\{", pci):
        end = match_close(pci, m.end() - 1)
        pm = re.search(r"PLATFORM\(INTEL_(\w+)\)", expand(pci[m.end():end], pdefs))
        if pm:
            plat[m.group(1)] = pm.group(1)
    tbl = re.search(r"pciidlist\[\]\s*=\s*\{(.*?)\n\};", pci, re.S)
    entries = []        # (device id, platform, macro)
    for m in re.finditer(r"(INTEL_\w+_IDS)\(INTEL_VGA_DEVICE,\s*&(\w+)\)", tbl.group(1)):
        if m.group(2) not in plat:
            warn("i915 info %s has no platform" % m.group(2))
            continue
        for i in pciid_macro_ids(pciids, m.group(1)):
            entries.append((i, plat[m.group(2)], m.group(1)))
    # dmc: the path macros and the if chain of intel_dmc.c
    dmc = strip_c(rd(os.path.join(d, "display/intel_dmc.c")))
    paths = {}
    for m in re.finditer(r"#define\s+(\w+_DMC_PATH)\s+DMC_PATH\((\w+)\)", dmc):
        paths[m.group(1)] = "i915/%s_dmc.bin" % m.group(2)
    for m in re.finditer(r"#define\s+(\w+_DMC_PATH)\s+DMC_LEGACY_PATH\((\w+),\s*(\d+),\s*(\d+)\)", dmc):
        paths[m.group(1)] = "i915/%s_dmc_ver%s_%s.bin" % (m.group(2), m.group(3), m.group(4))
    chain = []
    fm = re.search(r"dmc_firmware_default\([^)]*\)\s*\{", dmc)
    fbody = dmc[fm.end():match_close(dmc, fm.end() - 1)]
    for m in re.finditer(r"(?:if|else if) \((.*?)\) \{\s*fw_path = (\w+);", fbody, re.S):
        chain.append((m.group(1), m.group(2)))
    if len(chain) < 10:
        die("dmc path chain not parsed (%d)" % len(chain))
    gen11 = {"ICELAKE", "ELKHARTLAKE", "JASPERLAKE"}
    def cond(c, p):
        c = " ".join(c.split())
        v = re.fullmatch(r"DISPLAY_VER_FULL\(i915\) == IP_VER\((\d+), (\d+)\)", c)
        if v:
            return (int(v.group(1)), int(v.group(2))) == (14, 0) and p == "METEORLAKE"
        if re.fullmatch(r"DISPLAY_VER\(i915\) == 11", c):
            return p in gen11
        parts = [x.strip() for x in c.split("||")]
        ok = False
        for x in parts:
            im = re.fullmatch(r"IS_(\w+)\(i915\)", x)
            if not im:
                die("dmc condition not understood: %s" % x)
            ok = ok or (im.group(1) == p)
        return ok
    def dmc_path(p):
        for c, macro in chain:
            if cond(c, p):
                return paths[macro]
        return None
    # guc/huc tables of intel_uc_fw.c
    uc = strip_c(rd(os.path.join(d, "gt/uc/intel_uc_fw.c")))
    def uc_table(name):
        m = re.search(r"#define\s+%s\(.*?\)\s*(.*?)\n\n" % name, uc, re.S)
        out = {}
        for r in re.finditer(r"fw_def\((\w+),\s*(\d+),\s*(\w+)\(([^)]*)\)\)", m.group(1)):
            plat_, rev, kind, a = r.group(1), int(r.group(2)), r.group(3), [x.strip() for x in r.group(4).split(",")]
            if kind == "guc_maj":
                p = "i915/%s_guc_%s.bin" % (a[0], a[1])
            elif kind == "guc_mmp":
                p = "i915/%s_guc_%s.%s.%s.bin" % (a[0], a[1], a[2], a[3])
            elif kind == "huc_raw":
                p = "i915/%s_huc.bin" % a[0]
            elif kind == "huc_mmp":
                p = "i915/%s_huc_%s.%s.%s.bin" % (a[0], a[1], a[2], a[3])
            elif kind == "huc_gsc":
                p = "i915/%s_huc_gsc.bin" % a[0]
            else:
                die("uc kind %s" % kind)
            out.setdefault(plat_, []).append((rev, p))
        return out
    guc, huc = uc_table("INTEL_GUC_FIRMWARE_DEFS"), uc_table("INTEL_HUC_FIRMWARE_DEFS")
    def first_existing(lst):
        for rev, p in lst:
            if rev == 0 and fw.real(p):
                return blobs.add(p)
        return None
    # intel_uc.c uc_expand_default_options: gen12+, not tgl/rkl, adl-s huc only
    gen12 = {"TIGERLAKE", "ROCKETLAKE", "ALDERLAKE_S", "ALDERLAKE_P", "DG1", "DG2", "METEORLAKE"}
    n = 0
    skipped = {}
    for devid, p, macro in sorted(set(entries)):
        got = []
        dp = dmc_path(p)
        if dp:
            if fw.real(dp):
                got.append(blobs.add(dp))
            elif p == "ALDERLAKE_P" and fw.real("i915/adlp_dmc_ver2_16.bin"):
                got.append(blobs.add("i915/adlp_dmc_ver2_16.bin"))
            else:
                warn("i915 %04x (%s): %s not at the tag" % (devid, p, dp))
        up = "ALDERLAKE_S" if macro == "INTEL_ADLN_IDS" else p        # __uc_fw_auto_select: ADL-N uses the ADL-S blobs
        if p in gen12 and p not in ("TIGERLAKE", "ROCKETLAKE"):
            huc_only = (p == "ALDERLAKE_S" and macro != "INTEL_RPLS_IDS")
            if not huc_only and up in guc:
                got.append(first_existing(guc[up]))
            if up in huc:
                got.append(first_existing(huc[up]))
            if p == "METEORLAKE":        # INTEL_GSC_FIRMWARE_DEFS: one entry, gsc_def(mtl, 1, 0)
                got.append(first_existing([(0, "i915/mtl_gsc_1.bin")]))
        got = [g for g in got if g is not None]
        if got:
            devs.append(Dev("i915", 0x8086, devid, ANY, ANY, got))
            n += 1
        else:
            skipped[p] = skipped.get(p, 0) + 1
    sys.stderr.write("gen_fw_table: i915 %d pci ids with firmware (no firmware: %s)\n" % (n, ", ".join("%s %d" % kv for kv in sorted(skipped.items()))))

# btusb / intel bluetooth (tlv setup)

# the cards whose TLV identity is pinned. cnvi_top/cnvr_top are the words the
# version TLV reports (type in bits 0..11, step in bits 24..27), cnvi_bt holds
# hw_platform 0x37 in bits 8..15 and hw_variant in bits 16..21.
BT_TLV = [
    # usb vendor, product, product name, cnvi_top, cnvr_top, cnvi_bt
    (0x8087, 0x0036, "Gale Peak2 (BE200)", 0x02000910, 0x02000910, 0x00183700),
]

def bt_tlv_pack(v):
    """INTEL_CNVX_TOP_PACK_SWAB(INTEL_CNVX_TOP_TYPE(v), INTEL_CNVX_TOP_STEP(v))."""
    t = v & 0x00000fff
    s = (v & 0x0f000000) >> 24
    x = ((t << 4) | s) & 0xffff
    return ((x & 0xff) << 8) | ((x >> 8) & 0xff)

def bt_tlv_names(cnvi_top, cnvr_top, cnvi_bt, fw_id=""):
    """every request name btintel_get_fw_name_tlv/btintel_get_iml_tlv build."""
    cnvi = bt_tlv_pack(cnvi_top)
    cnvr = bt_tlv_pack(cnvr_top)
    var = (cnvi_bt & 0x003f0000) >> 16
    names = set()
    for img in ("bootloader", "iml", "op"):
        if var >= 0x1e:
            if img == "bootloader":
                base = "intel/ibt-%04x-%04x-iml" % (cnvi, cnvr)
            elif fw_id:
                base = "intel/ibt-%04x-%04x-%s" % (cnvi, cnvr, fw_id)
            else:
                base = "intel/ibt-%04x-%04x" % (cnvi, cnvr)
        else:
            base = "intel/ibt-%04x-%04x" % (cnvi, cnvr)
        names.add(base + ".sfi")
        names.add(base + ".ddc")
    return sorted(names)

def do_btintel(args, fw, blobs):
    bt = os.path.join(args.linux, "drivers/bluetooth")
    btusb = strip_c(rd(os.path.join(bt, "btusb.c")))
    btintel = strip_c(rd(os.path.join(bt, "btintel.c")))
    for fmt in ('"intel/ibt-%04x-%04x.%s"', '"intel/ibt-%04x-%04x-iml.%s"',
                '"intel/ibt-%04x-%04x-%s.%s"'):
        if fmt not in btintel:
            warn("btintel naming format %s not in btintel.c" % fmt)
    ids = set()
    for m in re.finditer(r"USB_DEVICE\(\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*\)\s*,"
                         r"\s*\.driver_info\s*=\s*([^}]*)\}", btusb):
        if "BTUSB_INTEL_COMBINED" in m.group(3):
            ids.add((int(m.group(1), 16), int(m.group(2), 16)))
    n = 0
    for v, d, name, cnvi_top, cnvr_top, cnvi_bt in BT_TLV:
        if (v, d) not in ids:
            warn("btintel %04x:%04x (%s) is not BTUSB_INTEL_COMBINED in btusb.c" % (v, d, name))
            continue
        var = (cnvi_bt & 0x003f0000) >> 16
        if var >= 0x1e:
            warn("btintel %04x:%04x: blazar variant needs its fw_id string" % (v, d))
        got = []
        for nm in bt_tlv_names(cnvi_top, cnvr_top, cnvi_bt):
            idx = blobs.add(nm)
            if idx is None:
                warn("btintel %04x:%04x (%s): %s not at the tag" % (v, d, name, nm))
                continue
            got.append(idx)
        if got:
            devs.append(Dev("btusb", v, d, ANY, ANY, got))
            n += 1
            sys.stderr.write("gen_fw_table: btintel %04x:%04x (%s): %d files\n" % (v, d, name, len(got)))
    sys.stderr.write("gen_fw_table: btintel %d usb ids (%d combined in btusb.c)\n" % (n, len(ids)))

# nouveau (its tree is linux 6.18.71, see kld/NVIDIA.md). the family is new and
# opt in, so only the chip the container is granted is listed.
NOUVEAU = [(0x2F58, "gb205", "570.144")]

def do_nouveau(args, fw, blobs):
    for devid, chip, ver in NOUVEAU:
        got = []
        for f in ("gsp", "bootloader", "fmc"):
            name = "nvidia/%s/gsp/%s-%s.bin" % (chip, f, ver)
            p = fw.real(name)
            if not p:
                # gb205 shares the ga102/gb202 images the release carries.
                real = "nvidia/%s/gsp/%s-%s.bin" % ("ga102" if f == "gsp" else "gb202", f, ver)
                if not fw.real(real):
                    die("nouveau: %s not at the tag" % real)
                p = real
                idx = len(blobs.list)
                size, sha = fw.info(p)
                blobs.list.append((name, p, size, sha))
                blobs.idx[(name, p)] = idx
                got.append(idx)
            else:
                got.append(blobs.add(name))
        devs.append(Dev("nouveau", 0x10DE, devid, ANY, ANY, got))

# output

def c_str(s):
    return '"%s"' % s.replace("\\", "\\\\").replace('"', '\\"')

def emit(args, blobs, regdb, r8152):
    # dedupe the per-device blob lists into one shared index array
    lists = {}
    flat = []
    rows = []
    def spec(dv):
        return 0 if (dv.sv == ANY and dv.sd == ANY) else -1
    for dv in sorted(devs, key=lambda d: (spec(d), d.family, d.vendor, d.device, d.sv, d.sd)):
        key = tuple(dv.blobs)
        if key not in lists:
            lists[key] = (len(flat), len(key))
            flat.extend(key)
        first, count = lists[key]
        rows.append((dv, first, count))
    out = []
    w = out.append
    w("// generated by tools/linuxget/gen_fw_table.py, do not edit.")
    w("//")
    w("// the pinned firmware set of the Kurono setup: per pci device, the files the")
    w("// KLD family driver (linux %s) can request, with the real path in the" % args.linux_version)
    w("// linux-firmware tree at LG_FW_TAG, the size and the sha256 of every file. the")
    w("// download url of a blob is LG_FW_BASE + path + \"?h=\" LG_FW_TAG. a path that")
    w("// starts with \"https://\" is a complete url as is (the two wireless-regdb")
    w("// files: linux-firmware does not carry them, they come from the wireless-regdb")
    w("// repository at LG_FW_REGDB_TAG). name is what the driver passes to")
    w("// request_firmware and the name the file is stored under.")
    w("#pragma once")
    w("#include <stdint.h>")
    w("")
    w('#define LG_FW_TAG "%s"' % args.tag)
    w('#define LG_FW_BASE2 "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/"')
    w('#define LG_FW_BASE "%s"' % FW_URL)
    w('#define LG_FW_REGDB_TAG "%s"' % args.regdb_tag)
    w('#define LG_FW_LINUX "%s"' % args.linux_version)
    w("")
    w("struct LgFwBlob { const char* name; const char* path; uint32_t size; const char* sha256; };")
    w("struct LgFwDev { const char* family; uint16_t vendor, device, subvendor, subdevice; uint16_t first, count; };")
    w("")
    w("static const LgFwBlob lg_fw_blobs[] = {")
    for i, (name, path, size, sha) in enumerate(blobs.list):
        w("    { %s, %s, %d, %s }, // %d" % (c_str(name), c_str(path), size, c_str(sha), i))
    w("};")
    w("")
    w("static const uint16_t lg_fw_dev_blob[] = {")
    line = []
    for x in flat:
        line.append(str(x))
        if len(line) == 24:
            w("    " + ", ".join(line) + ",")
            line = []
    if line:
        w("    " + ", ".join(line) + ",")
    w("};")
    w("")
    w("// most specific entries (a subvendor or subdevice) first.")
    w("static const LgFwDev lg_fw_devs[] = {")
    for dv, first, count in rows:
        w("    { %s, 0x%04X, 0x%04X, 0x%04X, 0x%04X, %d, %d }," % (c_str(dv.family), dv.vendor, dv.device, dv.sv, dv.sd, first, count))
    w("};")
    w("")
    w("static const int lg_fw_blob_n = %d;" % len(blobs.list))
    w("static const int lg_fw_dev_n = %d;" % len(rows))
    w("// shared by every wifi family (cfg80211 asks for both).")
    w("static const int lg_fw_regdb = %d;" % regdb[0])
    w("static const int lg_fw_regdb_p7s = %d;" % regdb[1])
    w("")
    w("// r8152 usb net patch files: fetched for the USB ethernet driver.")
    w("static const uint16_t lg_fw_r8152[] = {")
    line = []
    for x in r8152:
        line.append(str(x))
        if len(line) == 24:
            w("    " + ", ".join(line) + ",")
            line = []
    if line:
        w("    " + ", ".join(line) + ",")
    w("};")
    w("static const int lg_fw_r8152_n = %d;" % len(r8152))
    w("")
    w("// end")
    return "\n".join(out) + "\n", rows, flat

def main():
    ap = argparse.ArgumentParser(description="generate src/system/lg_fw_table.h")
    ap.add_argument("--tag", required=True, help="linux-firmware tag, e.g. 20261019")
    ap.add_argument("--linux", required=True, help="linux 6.12.99 tree")
    ap.add_argument("--kld-build", required=True, help="kld/build (holds iwlwifi/kld-iwlwifi.elf)")
    ap.add_argument("--fw-tree", required=True, help="unpacked linux-firmware-<tag> tree")
    ap.add_argument("--regdb-tag", required=True, help="wireless-regdb tag, e.g. master-2026-09-03")
    ap.add_argument("--regdb-dir", required=True, help="unpacked wireless-regdb release (regulatory.db, .p7s)")
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    args.linux = os.path.abspath(args.linux)
    args.kld_src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "kld")
    args.linux_version = os.path.basename(args.linux.rstrip("/")).replace("linux-", "")
    if not os.path.isdir(os.path.join(args.linux, "drivers")):
        die("no linux tree at %s" % args.linux)
    fw = FwTree(args.fw_tree)
    if not os.path.isfile(os.path.join(args.fw_tree, "intel/iwlwifi/iwlwifi-gl-c0-fm-c0-92.ucode")):
        warn("the BE200 file is not in this tree, is --fw-tree the right release?")
    blobs = Blobs(fw)
    do_iwlwifi(args, fw, blobs)
    do_mt7921e(args, fw, blobs)
    do_mt7925(args, fw, blobs)
    do_rtw89(args, fw, blobs)
    do_ath(args, fw, blobs, "ath11k")
    do_ath(args, fw, blobs, "ath12k")
    do_i915(args, fw, blobs)
    do_btintel(args, fw, blobs)
    do_r8169(args, fw, blobs)
    do_tg3(args, fw, blobs)
    r8152 = do_r8152(args, fw, blobs)

    regdb = []
    for n in ("regulatory.db", "regulatory.db.p7s"):
        data = open(os.path.join(args.regdb_dir, n), "rb").read()
        regdb.append(blobs.add_url(n, "%s%s?h=%s" % (REGDB_URL, n, args.regdb_tag), data))
    do_nouveau(args, fw, blobs)     # last, so the other indices stay put
    text, rows, flat = emit(args, blobs, regdb, r8152)
    with open(args.out, "w") as f:
        f.write(text)
    sys.stderr.write("gen_fw_table: %d blobs, %d device rows, %d bytes -> %s (%d warnings)\n" %
                     (len(blobs.list), len(rows), len(text), args.out, len(warnings)))

if __name__ == "__main__":
    main()

# end
