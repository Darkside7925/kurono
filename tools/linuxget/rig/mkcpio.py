#!/usr/bin/env python3
# mkcpio.py: assemble the guest builder initramfs (an uncompressed newc cpio) the
# way the kurono kernel does, for the plain-qemu test rig.
#
#   python3 -I mkcpio.py --work DIR --job key=val [--job key=val ...]
#
# downloads apk-tools-static, busybox-static and linux-virt from the alpine
# mirror (curl), checks them with the same rules the kernel uses (APKINDEX
# signature against the pinned keys, Q1 control hash, datahash of the data
# segment), then writes DIR/builder.cpio and DIR/vmlinuz-virt (the kernel the
# builder boots). layout: init, bin/busybox, sbin/apk.static, mods/*.ko + order.txt,
# kurono/{kit,keys,linux-virt.apk,job.conf,plan.txt}, dev/console.
import argparse, base64, gzip, hashlib, io, os, re, shutil, stat, subprocess, sys, tarfile, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
KIT = os.path.join(REPO, "tools", "linuxget", "kit")


def die(msg):
    print("mkcpio: " + msg, file=sys.stderr)
    sys.exit(1)


def members(b):
    # split concatenated gzip members: [(compressed bytes, raw bytes)]
    out, off = [], 0
    while off < len(b):
        d = zlib.decompressobj(16 + 15)
        raw = d.decompress(b[off:])
        used = len(b) - off - len(d.unused_data)
        out.append((b[off:off + used], raw))
        off += used
    return out


def load_index(path, keydir):
    b = open(path, "rb").read()
    m = members(b)
    if len(m) != 2:
        die("APKINDEX: expected 2 gzip members, got %d" % len(m))
    st = tarfile.open(fileobj=io.BytesIO(m[0][1]))
    sm = st.getmembers()[0]
    if not sm.name.startswith(".SIGN.RSA."):
        die("APKINDEX: no RSA signature (%s)" % sm.name)
    key = os.path.join(keydir, sm.name[len(".SIGN.RSA."):])
    if not os.path.exists(key):
        die("APKINDEX signed by an unpinned key: " + sm.name)
    sig = st.extractfile(sm).read()
    tmp = path + ".sig"
    open(tmp, "wb").write(sig)
    open(path + ".dat", "wb").write(m[1][0])
    r = subprocess.run(["openssl", "dgst", "-sha1", "-verify", key, "-signature", tmp, path + ".dat"],
                       capture_output=True, text=True)
    os.unlink(tmp)
    os.unlink(path + ".dat")
    if "Verified OK" not in r.stdout:
        die("APKINDEX signature check FAILED: " + r.stdout + r.stderr)
    print("mkcpio: APKINDEX signature ok (%s)" % sm.name[len(".SIGN.RSA."):])
    idx = tarfile.open(fileobj=io.BytesIO(m[1][1]))
    text = idx.extractfile("APKINDEX").read().decode()
    recs = {}
    for rec in text.split("\n\n"):
        f = dict(l.split(":", 1) for l in rec.split("\n") if ":" in l)
        if "P" in f:
            recs[f["P"]] = f
    return recs


def check_apk(path, rec):
    b = open(path, "rb").read()
    pm = members(b)
    if len(pm) != 3:
        die("%s: expected 3 gzip members, got %d" % (path, len(pm)))
    q1 = "Q1" + base64.b64encode(hashlib.sha1(pm[1][0]).digest()).decode()
    if q1 != rec["C"]:
        die("%s: control hash %s != index %s" % (path, q1, rec["C"]))
    ctl = tarfile.open(fileobj=io.BytesIO(pm[1][1]))
    info = ctl.extractfile(".PKGINFO").read().decode()
    dh = re.search(r"^datahash = (\w+)$", info, re.M)
    if not dh or dh.group(1) != hashlib.sha256(pm[2][0]).hexdigest():
        die("%s: datahash mismatch" % path)
    return pm


def fetch(url, dest):
    if not os.path.exists(dest):
        r = subprocess.run(["curl", "-fsSL", "--retry", "3", "-o", dest + ".part", url])
        if r.returncode:
            die("download failed: " + url)
        os.rename(dest + ".part", dest)


# newc writer
class Cpio:
    def __init__(self):
        self.buf = io.BytesIO()
        self.ino = 1
        self.dirs = set()
        self.names = set()

    def _hdr(self, name, mode, data, nlink=1, rmaj=0, rmin=0):
        nb = name.encode() + b"\0"
        h = "070701" + "".join("%08X" % v for v in (
            self.ino, mode, 0, 0, nlink, 0, len(data), 0, 0, rmaj, rmin, len(nb), 0))
        self.ino += 1
        self.buf.write(h.encode() + nb)
        self.buf.write(b"\0" * ((4 - self.buf.tell() % 4) % 4))
        self.buf.write(data)
        self.buf.write(b"\0" * ((4 - self.buf.tell() % 4) % 4))

    def mkdirs(self, path):
        parts = path.strip("/").split("/")
        for i in range(1, len(parts) + 1):
            d = "/".join(parts[:i])
            if d and d not in self.dirs:
                self.dirs.add(d)
                self._hdr(d, stat.S_IFDIR | 0o755, b"")

    def file(self, name, data, mode=0o644):
        name = name.strip("/")
        if name in self.names:
            die("duplicate cpio entry " + name)
        self.names.add(name)
        self.mkdirs(os.path.dirname(name))
        self._hdr(name, stat.S_IFREG | mode, data)

    def chr(self, name, maj, mn):
        self.mkdirs(os.path.dirname(name))
        self._hdr(name, stat.S_IFCHR | 0o600, b"", rmaj=maj, rmin=mn)

    def finish(self):
        self._hdr("TRAILER!!!", 0, b"")
        pad = (-self.buf.tell()) % 512
        self.buf.write(b"\0" * pad)
        return self.buf.getvalue()


def module_order(moddir, kv, want):
    dep = {}
    for l in open(os.path.join(moddir, "modules.dep")):
        k, _, v = l.strip().partition(":")
        dep[k] = v.split()
    nm = lambda p: os.path.basename(p).split(".ko")[0].replace("-", "_")
    by = {nm(k): k for k in dep}
    order = []

    def add(p):
        for d in dep[p]:
            add(d)
        if p not in order:
            order.append(p)
    for w in want:
        if w not in by:
            die("builder kernel %s has no module %s" % (kv, w))
        add(by[w])
    return order


def add_tree(c, src, prefix, skip=()):
    for root, ds, fs in os.walk(src):
        ds.sort()
        for f in sorted(fs):
            full = os.path.join(root, f)
            rel = os.path.relpath(full, src).replace(os.sep, "/")
            if rel in skip:
                continue
            # the work tree may sit on ntfs where every file looks executable:
            # scripts and bins are marked by name instead
            ex = rel.endswith((".sh", ".script", ".py")) or rel.startswith(("bin/", "usr/bin/", "usr/sbin/", "etc/init.d/")) or rel == "init"
            c.file(prefix + rel, open(full, "rb").read(), 0o755 if ex else 0o644)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", required=True)
    ap.add_argument("--keys", default=None)
    ap.add_argument("--bins", default=None, help="dir with kwl-proxy kwl-audio kxfer (static)")
    ap.add_argument("--job", action="append", default=[])
    ap.add_argument("--extra", action="append", default=[], help="HOSTFILE=cpio/path (debug probes)")
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    dl = os.path.join(work, "dl")
    os.makedirs(dl, exist_ok=True)
    keys = a.keys or os.path.join(work, "keys")
    bins = a.bins or os.path.join(work, "bin")
    job = {"distro": "alpine", "alpine_mirror": "https://dl-cdn.alpinelinux.org/alpine",
           "alpine_branch": "v3.23", "kv": "6.18.64-0-virt",
           "debian_mirror": "http://deb.debian.org/debian", "debian_release": "trixie",
           "debian_security": "http://security.debian.org/debian-security", "out": "kxfer"}
    for kvp in a.job:
        k, _, v = kvp.partition("=")
        job[k] = v
    base = "%s/%s/main/x86_64/" % (job["alpine_mirror"], job["alpine_branch"])
    idxf = os.path.join(dl, "APKINDEX-%s.tar.gz" % job["alpine_branch"])
    fetch(base + "APKINDEX.tar.gz", idxf)
    recs = load_index(idxf, keys)
    pk = {}
    for name in ("apk-tools-static", "busybox-static", "linux-virt"):
        r = recs.get(name) or die("package %s not in the index" % name)
        fn = "%s-%s.apk" % (name, r["V"])
        fetch(base + fn, os.path.join(dl, fn))
        pk[name] = (os.path.join(dl, fn), check_apk(os.path.join(dl, fn), r), r)
        print("mkcpio: %s %s verified (%s bytes)" % (name, r["V"], r["S"]))

    def seg(name):
        return tarfile.open(fileobj=io.BytesIO(pk[name][1][2][1]))

    # kv from the kernel package itself; job.conf kv must agree
    lv = seg("linux-virt")
    kvs = sorted({m.name.split("/")[2] for m in lv.getmembers() if m.name.startswith("lib/modules/") and m.name.count("/") >= 3})
    if job["kv"] not in kvs:
        die("linux-virt carries %s, job says %s" % (kvs, job["kv"]))
    kv = job["kv"]
    # vmlinuz-virt for the rig's -kernel
    open(os.path.join(work, "vmlinuz-virt"), "wb").write(lv.extractfile("boot/vmlinuz-virt").read())
    mdir = os.path.join(work, "modtmp")
    shutil.rmtree(mdir, ignore_errors=True)
    os.makedirs(mdir)
    for m in lv.getmembers():
        if m.isfile() and m.name.startswith("lib/modules/%s/" % kv) and (m.name.endswith(".ko.gz") or m.name.endswith("modules.dep")):
            p = os.path.join(mdir, m.name[len("lib/modules/%s/" % kv):])
            os.makedirs(os.path.dirname(p), exist_ok=True)
            open(p, "wb").write(lv.extractfile(m).read())

    c = Cpio()
    for d in ("dev", "proc", "sys", "tmp", "run", "mnt", "newroot", "bin", "sbin", "mods", "kurono"):
        c.mkdirs(d)
    c.chr("dev/console", 5, 1)
    c.file("init", open(os.path.join(KIT, "init"), "rb").read(), 0o755)
    c.file("bin/busybox", seg("busybox-static").extractfile("bin/busybox.static").read(), 0o755)
    c.file("sbin/apk.static", seg("apk-tools-static").extractfile("sbin/apk.static").read(), 0o755)
    order = module_order(mdir, kv, ["virtio_blk", "ext4", "virtio_net", "af_packet"])
    names = []
    for p in order:
        n = os.path.basename(p)[:-3]
        c.file("mods/" + n, gzip.decompress(open(os.path.join(mdir, p), "rb").read()), 0o644)
        names.append(n)
    c.file("mods/order.txt", ("\n".join(names) + "\n").encode())
    # the kit: everything but init
    add_tree(c, KIT, "kurono/kit/", skip=("init",))
    ova = os.path.join(REPO, "scratchpad", "agent_alp_guest", "overlay")
    add_tree(c, ova, "kurono/kit/overlay-alpine/", skip=("usr/bin/kwl-audio",))
    add_tree(c, os.path.join(REPO, "tools", "debian_guest", "overlay"), "kurono/kit/overlay-debian/")
    c.file("kurono/kit/alpine-init.sh", open(os.path.join(REPO, "tools/alpine_guest/scripts/init.sh"), "rb").read(), 0o755)
    c.file("kurono/kit/debian-init.sh", open(os.path.join(REPO, "tools/debian_guest/initramfs_init.sh"), "rb").read(), 0o755)
    for b in ("kwl-proxy", "kwl-audio", "kxfer"):
        c.file("kurono/kit/bin/" + b, open(os.path.join(bins, b), "rb").read(), 0o755)
    for ex in a.extra:
        src, _, dst = ex.partition("=")
        c.file(dst, open(src, "rb").read(), 0o755)
    for k in sorted(os.listdir(keys)):
        if k.endswith(".rsa.pub"):
            c.file("kurono/keys/" + k, open(os.path.join(keys, k), "rb").read())
    c.file("kurono/linux-virt.apk", open(pk["linux-virt"][0], "rb").read())
    c.file("kurono/job.conf", "".join("%s=%s\n" % kv_ for kv_ in job.items()).encode())
    c.file("kurono/plan.txt", b"rig build\n")
    out = os.path.join(work, "builder.cpio")
    open(out, "wb").write(c.finish())
    shutil.rmtree(mdir, ignore_errors=True)
    print("mkcpio: %s %d bytes, %d modules, kernel %s" % (out, os.path.getsize(out), len(names), kv))


main()
# end
