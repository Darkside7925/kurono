#!/usr/bin/env python3
import argparse, hashlib, os, struct, subprocess, sys, tarfile, tempfile

TAG = "2026b"
SHA256 = "114543d9f19a6bfeb5bca43686aea173d38755a3db1f2eec112647ae92c6f544"
URL = "https://data.iana.org/time-zones/releases/tzdata%s.tar.gz" % TAG
SRC_DIR = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT_DEFAULT = os.path.join(SRC_DIR, "src", "assets", "tz", "tzdb.bin")
HERE = os.path.dirname(os.path.abspath(__file__))
WINDOW_LO = 0            # 1970-01-01
WINDOW_HI = 4133980800   # 2101-01-01
NO_RULE = 0xFFFFFFFF

# TZif reading
def read_tzif(path):
    d = open(path, "rb").read()
    if d[:4] != b"TZif":
        return None

    def hdr(o):
        return struct.unpack(">6I", d[o + 20:o + 44])
    isut, isstd, leap, timecnt, typecnt, charcnt = hdr(0)
    off = 44
    if d[4:5] >= b"2":
        off = 44 + timecnt * 5 + typecnt * 6 + charcnt + leap * 8 + isstd + isut
        isut, isstd, leap, timecnt, typecnt, charcnt = hdr(off)
        off += 44
        tr = list(struct.unpack(">%dq" % timecnt, d[off:off + 8 * timecnt])); off += 8 * timecnt
    else:
        tr = list(struct.unpack(">%di" % timecnt, d[off:off + 4 * timecnt])); off += 4 * timecnt
    idx = list(d[off:off + timecnt]); off += timecnt
    ty = []
    for _ in range(typecnt):
        u, s, a = struct.unpack(">iBB", d[off:off + 6]); off += 6
        ty.append((u, s, a))
    ab = d[off:off + charcnt]; off += charcnt
    off += leap * 8 + isstd + isut
    foot = d[off:].decode("latin1").strip()
    return {"trans": tr, "idx": idx, "types": ty, "abbrs": ab, "footer": foot}

def abbr_at(ab, i):
    j = ab.find(b"\0", i)
    return ab[i:j].decode("latin1")

def default_type(types):
    for i, t in enumerate(types):
        if t[1] == 0:
            return i
    return 0

def type_before(trans, idx, types, t):
    k = -1
    for i, x in enumerate(trans):
        if x <= t:
            k = i
        else:
            break
    return default_type(types) if k < 0 else idx[k]

# POSIX TZ rule parsing, done here so the kernel stores fields and not text.
class _P:
    def __init__(self, s):
        self.s = s.strip(); self.i = 0

    def peek(self):
        return self.s[self.i:self.i + 1]

    def eof(self):
        return self.i >= len(self.s)

    def abbr(self):
        if self.peek() == "<":
            j = self.s.index(">", self.i); a = self.s[self.i + 1:j]; self.i = j + 1; return a
        j = self.i
        while j < len(self.s) and self.s[j].isalpha():
            j += 1
        if j == self.i:
            raise ValueError("abbr: %r" % self.s)
        a = self.s[self.i:j]; self.i = j; return a

    def off(self):
        sign = 1
        if self.peek() == "-":
            sign = -1; self.i += 1
        elif self.peek() == "+":
            self.i += 1
        j = self.i
        while self.peek().isdigit():
            self.i += 1
        if j == self.i:
            raise ValueError("offset: %r" % self.s)
        h = int(self.s[j:self.i]); m = sec = 0
        if self.peek() == ":":
            self.i += 1; j = self.i
            while self.peek().isdigit():
                self.i += 1
            m = int(self.s[j:self.i])
            if self.peek() == ":":
                self.i += 1; j = self.i
                while self.peek().isdigit():
                    self.i += 1
                sec = int(self.s[j:self.i])
        return sign * (h * 3600 + m * 60 + sec)

    def tod(self):
        t = 7200                     # a rule without /time names 02:00 local
        if self.peek() == "/":
            self.i += 1; t = self.off()
        return t

    def rule(self):
        c = self.peek()
        if c == "M":
            self.i += 1
            v = []; cur = ""
            while len(v) < 3:
                c = self.peek()
                if c in "./" and len(v) < 2:
                    v.append(int(cur)); cur = ""; self.i += 1
                elif c.isdigit():
                    cur += c; self.i += 1
                else:
                    break
            if cur:
                v.append(int(cur))
            return (2, v[0], v[1], v[2], self.tod())
        if c == "J":
            self.i += 1; j = self.i
            while self.peek().isdigit():
                self.i += 1
            return (0, int(self.s[j:self.i]), 0, 0, self.tod())
        j = self.i
        while self.peek().isdigit():
            self.i += 1
        return (1, int(self.s[j:self.i]), 0, 0, self.tod())

def parse_posix(s):
    """("f", abbr, off) | ("r", std abbr/off, dst abbr/off, rule, rule)."""
    p = _P(s)
    if p.eof():
        return None
    sa = p.abbr(); so = -p.off()
    if p.eof():
        return ("f", sa, so)
    if p.peek() == ",":
        raise ValueError("rules without a dst name: %r" % s)
    da = p.abbr(); do = so + 3600
    if not p.eof() and p.peek() != ",":
        do = -p.off()
    if p.eof():
        # bare name pair: POSIX default is the US rule
        return ("r", sa, so, da, do, (2, 3, 2, 0, 7200), (2, 11, 1, 0, 7200))
    if p.peek() != ",":
        raise ValueError("unterminated: %r" % s)
    p.i += 1
    r1 = p.rule()
    if p.peek() != ",":
        raise ValueError("one rule only: %r" % s)
    p.i += 1
    r2 = p.rule()
    if not p.eof():
        raise ValueError("trailing: %r" % s)
    return ("r", sa, so, da, do, r1, r2)

# varint helpers
def uvarint(v):
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)

def svarint(v):
    return uvarint((v << 1) if v >= 0 else ((-v << 1) - 1))

# the table
def zone_names(zicdir):
    names = []
    for dp, dn, fn in os.walk(zicdir):
        for f in fn:
            p = os.path.join(dp, f)
            rel = os.path.relpath(p, zicdir)
            if rel.split(os.sep)[0] in ("posix", "right"):
                continue
            if open(p, "rb").read(4) == b"TZif":
                names.append(rel.replace(os.sep, "/"))
    return sorted(names)

def build(zicdir, out_path):
    names = zone_names(zicdir)
    if not names:
        sys.exit("gen_tzdb: no TZif files under %s" % zicdir)
    pool = bytearray()
    pool_idx = {}

    def intern(s):
        if s in pool_idx:
            return pool_idx[s]
        off = len(pool)
        pool.extend(s.encode("latin1"))
        pool.append(0)
        pool_idx[s] = off
        return off

    recs = []
    n_trans = n_types = n_rule = 0
    max_t = 0
    for z in names:
        tz = read_tzif(os.path.join(zicdir, z))
        if tz is None:
            sys.exit("gen_tzdb: %s is not TZif" % z)
        types = tz["types"]
        if not tz["trans"]:
            init = default_type(types)
            trans, idx = [], []
        else:
            init = type_before(tz["trans"], tz["idx"], types, WINDOW_LO)
            keep = [i for i, t in enumerate(tz["trans"])
                    if WINDOW_LO < t < WINDOW_HI]
            trans = [tz["trans"][i] for i in keep]
            idx = [tz["idx"][i] for i in keep]
        used = sorted(set([init] + idx))
        slot = {ti: i for i, ti in enumerate(used)}
        rec = bytearray()
        rec += uvarint(intern(z))
        rec += uvarint(len(trans))
        rec += uvarint(len(used))
        for ti in used:
            rec += uvarint(intern(abbr_at(tz["abbrs"], types[ti][2])))
        rec += uvarint(slot[init])
        # the footer rule parsed into fields, so the kernel never parses text.
        # 0xff byte = none; else std off, std abbr, dst off, dst abbr, k1..t2
        pr = parse_posix(tz["footer"]) if tz["footer"] else None
        if pr is not None and pr[0] == "r":
            rec += bytes([1])
            rec += uvarint(intern(tz["footer"]))     # the text, for a TZif footer
            rec += svarint(pr[2])
            rec += uvarint(intern(pr[1]))
            rec += svarint(pr[4])
            rec += uvarint(intern(pr[3]))
            for v in pr[5]:
                rec += svarint(v)
            for v in pr[6]:
                rec += svarint(v)
            n_rule += 1
        elif pr is not None:
            # a fixed offset footer is exactly the last type; no rule needed
            rec += bytes([0xff])
        else:
            rec += bytes([0xff])
        prev = WINDOW_LO
        for t, ti in zip(trans, idx):
            rec += svarint(t - prev)
            prev = t
            rec += bytes([slot[ti]])
        for ti in used:
            rec += svarint(types[ti][0])
            rec += bytes([1 if types[ti][1] else 0])
        recs.append(bytes(rec))
        n_trans += len(trans)
        n_types += len(used)
        max_t = max(max_t, len(used))

    body = bytearray()
    body += b"KTZ1"
    offs_pos = 20                       # header is 20 bytes
    recs_pos = offs_pos + 4 * len(names) + len(pool)
    body += struct.pack("<HHIII", 1, len(names), len(pool), offs_pos, recs_pos)
    cur = recs_pos
    for r in recs:
        body += struct.pack("<I", cur)
        cur += len(r)
    body += bytes(pool)
    for r in recs:
        body += r
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(body)
    print("gen_tzdb: %d zones, %d transitions, %d types (max %d per zone), "
          "%d with a rule, pool %d, total %d bytes"
          % (len(names), n_trans, n_types, max_t, n_rule, len(pool), len(body)))
    return len(body)

def verify(tzdb, zicdir):
    exe = os.path.join(tempfile.mkdtemp(prefix="tzverify."), "tz_hosttest")
    subprocess.check_call(["g++", "-std=c++17", "-O2", "-Wall", "-Wextra",
                           "-o", exe, os.path.join(HERE, "tz_hosttest.cpp"),
                           os.path.join(SRC_DIR, "src", "kernel", "tz.cpp")])
    subprocess.check_call([exe, tzdb, zicdir])

def fetch(tarball):
    if not os.path.exists(tarball):
        subprocess.check_call(["curl", "-sSfL", "-o", tarball, URL])
    got = hashlib.sha256(open(tarball, "rb").read()).hexdigest()
    if got != SHA256:
        sys.exit("gen_tzdb: sha256 %s != pinned %s" % (got, SHA256))
    print("gen_tzdb: %s sha256 ok" % os.path.basename(tarball))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", default=TAG)
    ap.add_argument("--tarball", default=None, help="a local tzdata%s.tar.gz" % TAG)
    ap.add_argument("--fetch", action="store_true", help="download the pinned tarball")
    ap.add_argument("--zicdir", default=None, help="a directory of already built TZif files")
    ap.add_argument("--out", default=OUT_DEFAULT)
    ap.add_argument("--tzif-out", default=None)
    ap.add_argument("--verify", action="store_true", help="check against glibc zoneinfo")
    a = ap.parse_args()
    if a.tag != TAG:
        sys.exit("gen_tzdb: only the pinned tag %s is supported" % TAG)
    tmp = tempfile.mkdtemp(prefix="tzgen.")
    if a.zicdir is None:
        tarball = a.tarball or os.path.join(tmp, "tzdata%s.tar.gz" % TAG)
        fetch(tarball)
        srcdir = os.path.join(tmp, "src")
        os.makedirs(srcdir)
        with tarfile.open(tarball, "r:gz") as t:
            t.extractall(srcdir)
        zicdir = os.path.join(tmp, "zoneinfo")
        os.makedirs(zicdir)
        files = ["africa", "antarctica", "asia", "australasia", "europe",
                 "northamerica", "southamerica", "etcetera", "backward", "factory"]
        subprocess.check_call(["zic", "-b", "fat", "-d", zicdir] +
                              [os.path.join(srcdir, f) for f in files])
    else:
        zicdir = a.zicdir
    n = build(zicdir, a.out)
    print("gen_tzdb: wrote %s (%d bytes)" % (a.out, n))
    if a.tzif_out:
        os.makedirs(a.tzif_out, exist_ok=True)
        subprocess.check_call(["cp", "-a", os.path.join(zicdir, "."), a.tzif_out])
    if a.verify:
        verify(a.out, zicdir)

if __name__ == "__main__":
    main()
