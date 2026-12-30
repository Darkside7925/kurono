#!/usr/bin/env python3
"""migcut.py - the host side of migcut.sh (moving KURONO.KFS to KURONO-DATA with power cuts).
  tree DIR                      make t1.tar, t2.tar, gone.txt and want.json: what the user's files are
  cuts DISK LOG N SEED WORK WANT   build N whole disk states a power cut can leave, check each:
                                before DATAFS.CFG says ready KURONO.KFS is untouched, after it the
                                volume holds everything. SAVE=K keeps K of them as WORK/m.<n>.img
  check DISK WANT               the finished disk: every file on KURONO-DATA, e2fsck -fn clean
"""
import sys, os, re, io, json, struct, random, subprocess, tarfile, hashlib, shutil, mmap
from concurrent.futures import ProcessPoolExecutor
FLUSH, FUA, DISCARD = 1, 2, 4

def body(name, v, size):
    line = f"{name} v{v} abcdefghijklmnopqrstuvwxyz0123456789\n".encode()
    return (line * (size // len(line) + 1))[:size]

def tree(d):
    r = random.Random(7); want = {}; t = [tarfile.open(f"{d}/t{k}.tar", "w", format=tarfile.GNU_FORMAT) for k in (1, 2)]
    def add(k, name, data=None, mode=0o644, link=None, dirn=False):
        i = tarfile.TarInfo(name); i.mode = mode; i.mtime = 1700000000 + len(want)
        if link is not None: i.type = tarfile.SYMTYPE; i.linkname = link; t[k].addfile(i); want["/" + name] = ["l", link]
        elif dirn: i.type = tarfile.DIRTYPE; t[k].addfile(i); want["/" + name] = ["d", mode]
        else: i.size = len(data); t[k].addfile(i, io.BytesIO(data)); want["/" + name] = ["f", hashlib.sha256(data).hexdigest(), len(data), mode]
    M = "home/user/mig"
    for x in (M, M + "/small", M + "/empty dir", M + "/deep", "apps/migapp", "opt/migopt", "root/migroot", "etc/mig.d"): add(0, x, dirn=True, mode=0o755)
    p = M + "/deep"
    for k in range(14): p += f"/level{k}"; add(0, p, dirn=True, mode=0o755)
    add(0, p + "/bottom", body("bottom", 1, 5000))
    for k in range(700): add(0, f"{M}/small/n{k}", body(f"n{k}", 1, r.choice([0, 1, 60, 184, 185, 700, 4095, 4096, 4097, 9000, 30000])), r.choice([0o644, 0o600, 0o755]))
    for k in range(40): add(0, f"{M}/{'long_name_' * 6}{k}", body(f"L{k}", 1, 2000))
    for k, nm in enumerate(["with space", "-dash", "ünï→cödé", "tab\tname", "quote'\"x", ".hidden", "a" * 63]): add(0, f"{M}/{nm}", body(f"q{k}", 1, 333))
    add(0, f"{M}/big", body("big", 1, 45_000_000)); add(0, "apps/migapp/bin", body("app", 1, 3_000_000), 0o755)
    add(0, "opt/migopt/x", body("opt", 1, 900)); add(0, "root/migroot/x", body("root", 1, 900), 0o600)
    add(0, "etc/mig.d/a.conf", body("etc", 1, 500)); add(0, "etc/mig.conf", body("etc2", 1, 5000))
    add(0, f"{M}/rel", link="small/n3"); add(0, f"{M}/abs", link="/home/user/mig/small"); add(0, f"{M}/dangling", link="nowhere")
    add(0, f"{M}/longlink", link="x/" * 60 + "end"); add(0, "apps/migapp/lnk", link="bin")
    # the second session: rewrites, new files, deletions, a file that becomes a directory
    for k in range(0, 700, 9): add(1, f"{M}/small/n{k}", body(f"n{k}", 2, r.choice([10, 4000, 20000])))
    for k in range(60): add(1, f"{M}/new{k}", body(f"new{k}", 2, 3000))
    add(1, "etc/mig.conf", body("etc2", 2, 700)); gone = []
    for k in range(5, 700, 9): gone.append(f"/{M}/small/n{k}")
    gone += [f"/{M}/dangling", "/opt/migopt/x"]
    for x in gone: want.pop(x)
    for x in t: x.close()
    open(f"{d}/gone.txt", "w").write("\n".join(gone) + "\n"); json.dump({"want": want, "gone": gone}, open(f"{d}/want.json", "w"))
    print(f"migcut: {len(want)} names, {len(gone)} deleted again")

def parts(img):
    o = subprocess.run(["sgdisk", "-p", img], capture_output=True, text=True).stdout; P = {}
    for l in o.splitlines():
        w = l.split()
        if w and w[0].isdigit(): P[w[-1]] = (int(w[1]), int(w[2]))
    return P

class Fat:   # the root of KURONO, read straight from the image: names, first cluster, size
    def __init__(s, f, lo):
        f.seek(lo * 512); b = f.read(512); s.f = f
        s.spc = b[13] * 512; res = struct.unpack_from("<H", b, 14)[0]; nf = b[16]; fz = struct.unpack_from("<I", b, 36)[0]
        s.fat = lo * 512 + res * 512; s.data = s.fat + nf * fz * 512; root = struct.unpack_from("<I", b, 44)[0]; s.d = {}; s.dup = []
        while 2 <= root < 0x0FFFFFF8:
            f.seek(s.data + (root - 2) * s.spc); c = f.read(s.spc)
            for o in range(0, len(c), 32):
                e = c[o:o + 32]
                if e[0] == 0: return
                if e[0] == 0xE5 or e[11] & 8: continue
                nm = e[:11].decode("latin1"); v = (struct.unpack_from("<H", e, 26)[0] | struct.unpack_from("<H", e, 20)[0] << 16, struct.unpack_from("<I", e, 28)[0])
                if nm in s.d: s.dup.append(nm)
                s.d[nm] = v
            root = s.next(root)
    def next(s, c): s.f.seek(s.fat + c * 4); return struct.unpack("<I", s.f.read(4))[0] & 0x0FFFFFFF
    def read(s, nm):
        if nm not in s.d: return None
        c, n = s.d[nm]; out = b""
        while len(out) < n and 2 <= c < 0x0FFFFFF8: s.f.seek(s.data + (c - 2) * s.spc); out += s.f.read(s.spc); c = s.next(c)
        return out[:n] if len(out) >= n else None

def kfs_hash(f, F, nm):
    c, n = F.d[nm]; f.seek(F.data + (c - 2) * F.spc); h = hashlib.sha256()   # contiguous, the kernel refuses anything else
    while n > 0: b = f.read(min(n, 1 << 22)); h.update(b); n -= len(b)
    return h.hexdigest()

def volume(img, lo, hi, want, repair):
    v = img + ".vol"; bad = []
    subprocess.run(["dd", f"if={img}", f"of={v}", "bs=1M", "iflag=skip_bytes,count_bytes", "conv=sparse", f"skip={lo * 512}", f"count={(hi - lo + 1) * 512}", "status=none"], check=True)
    if repair:
        r = subprocess.run(["e2fsck", "-fy", v], capture_output=True, text=True)
        x = [l for l in r.stdout.splitlines() if l and not re.match(r"Pass|e2fsck|.*(recovering journal|Clearing orphaned inode|: \d+/\d+ files|FILE SYSTEM WAS MODIFIED|Free (blocks|inodes) count wrong \()", l)]
        if x: bad.append("fsck: " + " | ".join(x[:3]))
    r = subprocess.run(["e2fsck", "-fn", v], capture_output=True, text=True)
    if r.returncode: bad.append("fsck -fn rc=%d %s" % (r.returncode, " | ".join(r.stdout.splitlines()[2:5])))
    out = img + ".d"; shutil.rmtree(out, ignore_errors=True); os.mkdir(out)
    subprocess.run(["debugfs", "-f", "-", v], input="".join(f"rdump /{x} {out}\n" for x in ("home", "apps", "opt", "root", "etc")), capture_output=True, text=True)
    for p, w in want["want"].items():
        q = os.fsencode(out + p)
        if w[0] == "l":
            if not os.path.islink(q) or os.readlink(q) != os.fsencode(w[1]): bad.append("link " + p)
        elif w[0] == "d":
            if not os.path.isdir(q) or os.path.islink(q): bad.append("dir " + p)
        elif not os.path.isfile(q): bad.append("LOST " + p)
        else:
            d = open(q, "rb").read()
            if hashlib.sha256(d).hexdigest() != w[1]: bad.append(f"WRONG {p} {len(d)}/{w[2]}")
            elif os.stat(q).st_mode & 0o777 != w[3]: bad.append(f"mode {p} {os.stat(q).st_mode & 0o777:o}/{w[3]:o}")
    for p in want["gone"]:
        if os.path.lexists(out + p): bad.append("BACK " + p)
    shutil.rmtree(out, ignore_errors=True); os.unlink(v)
    return bad

def state(img, orig, want):
    P = parts(img); bad = []
    with open(img, "rb") as f:
        F = Fat(f, P["KURONO"][0]); cfg = F.read("DATAFS  CFG"); st = "none"
        if "DATAFS  CFG" in F.d and not cfg: bad.append("DATAFS.CFG empty or cut")
        k = re.search(rb"state=(\w+)", cfg or b"")
        if k: st = k.group(1).decode()
        have = [n for n in ("KURONO  KFS", "KURONO  OLD") if n in F.d]
        if F.dup: bad.append("twice in the root: " + ",".join(F.dup))
        if st != "ready" and "KURONO  KFS" not in have: bad.append(f"state={st} without KURONO.KFS")
        if not have: bad.append("no KURONO.KFS and no KURONO.OLD")
        for n in have:
            if kfs_hash(f, F, n) != orig: bad.append(n + " changed")
    if st == "ready": bad += volume(img, *P["KURONO-DATA"], want, True)
    return st, have, bad

def one(a):
    img, P, orig, want, note = a
    st, have, bad = state(img, orig, want)
    if bad: os.replace(img, img.replace(".st.", ".bad."))
    else: os.unlink(img)
    return P, st, have, bad, note

def cuts(disk, logf, n, seed, work, wantf):
    want = json.load(open(wantf)); lf = open(logf, "rb"); size = os.path.getsize(logf); m = mmap.mmap(lf.fileno(), size, access=mmap.ACCESS_READ)
    ss = struct.unpack_from("<QQQI", m, 0)[3]; ents = []; p = ss
    while p + ss <= size:
        sec, cnt, fl, dl = struct.unpack_from("<QQQQ", m, p)
        if not (sec or cnt or fl or dl): break
        p += ss
        if fl & DISCARD: ents.append((sec, cnt, fl, None)); continue
        ents.append((sec, cnt, fl, p)); p += (cnt * 512 + ss - 1) // ss * ss
    with open(disk, "rb") as f:
        F = Fat(f, parts(disk)["KURONO"][0]); orig = os.environ.get("ORIG") or kfs_hash(f, F, "KURONO  KFS" if "KURONO  KFS" in F.d else "KURONO  OLD")
    fl = [i for i, e in enumerate(ents) if e[2] & FLUSH]
    idx = lambda s: [i for i, e in enumerate(ents) if e[3] is not None and e[1] and s in m[e[3]:e[3] + e[1] * 512][:4096]]
    mig, rdy = idx(b"state=migrating"), idx(b"state=ready")
    lo = mig[0] - 30 if mig else 0; hi = min(len(ents) - 1, (rdy[-1] if rdy else len(ents) - 1) + 200)
    r = random.Random(seed); lo = max(0, lo)
    near = [x for x in mig + rdy] or [hi]
    cand = [min(hi, max(lo, r.choice(near) + r.randint(-12, 30))) for _ in range(n // 2)]
    inr = [f for f in fl if lo < f < hi]
    cand += [min(hi, max(lo, r.choice(inr) + r.randint(-4, 4))) for _ in range(n // 4)] if inr else []
    while len(cand) < n: cand.append(r.randint(lo, hi))
    cand.sort(); print(f"migcut: {len(ents)} log entries, {len(fl)} flushes, migrating at {mig[:3]}, ready at {rdy[:3]}, cuts in {lo}..{hi}")
    save = int(os.environ.get("SAVE", 0)); cur = f"{work}/dur.img"; subprocess.run(["cp", "--sparse=always", disk, cur], check=True)
    fi = durable = 0; res = []
    def put(f, e, keep=None):
        s, c, _, q = e
        if q is None or not c: return
        if keep is None: f.seek(s * 512); f.write(m[q:q + c * 512]); return
        a = 0
        while a < c:
            b = min(c, a + 8 - (s + a) % 8)
            if keep(): f.seek((s + a) * 512); f.write(m[q + a * 512:q + b * 512])
            a = b
    with ProcessPoolExecutor(5) as ex, open(cur, "r+b", buffering=0) as f:
        fu = []
        for j, P in enumerate(cand):
            while fi < len(fl) and fl[fi] <= P: fi += 1
            Z = fl[fi - 1] if fi else 0
            while durable < Z: put(f, ents[durable]); durable += 1
            img = f"{work}/m.st.{j}.img"; subprocess.run(["cp", "--sparse=always", cur, img], check=True)
            pk = r.choice([0, .3, .6, 1])
            with open(img, "r+b", buffering=0) as g:
                for q in range(Z, P + 1): put(g, ents[q], None if ents[q][2] & FUA else (lambda: r.random() < pk))
            if save and j % max(1, n // save) == 0: subprocess.run(["cp", "--sparse=always", img, f"{work}/m.{j}.img"], check=True)
            fu.append(ex.submit(one, (img, P, orig, want, pk)))
            while sum(not x.done() for x in fu) > 8: next(x for x in fu if not x.done()).result()
        res = [x.result() for x in fu]
    os.unlink(cur); bad = [x for x in res if x[3]]; c = {}
    for x in res: c[x[1] + "/" + "+".join(h[-3:] for h in x[2])] = c.get(x[1] + "/" + "+".join(h[-3:] for h in x[2]), 0) + 1
    for x in bad[:10]: print(f"  cut at {x[0]} (kept {x[4]}) state={x[1]} {x[2]}: " + "; ".join(x[3][:4]))
    print(f"MIGCUT: {'FAIL' if bad else 'PASS'} {len(res)} cuts, {len(bad)} bad, states {c}, kfs {orig[:12]}")
    sys.exit(1 if bad else 0)

a = sys.argv
if a[1] == "tree": tree(a[2])
elif a[1] == "cuts": cuts(a[2], a[3], int(a[4]), int(a[5]), a[6], a[7])
else:
    P = parts(a[2]); b = volume(a[2], *P["KURONO-DATA"], json.load(open(a[3])), False)
    f = open(a[2], "rb"); F = Fat(f, P["KURONO"][0]); cfg = F.read("DATAFS  CFG") or b""
    if b"state=ready" not in cfg: b.append("DATAFS.CFG is not ready")
    print(f"migcut check: {'; '.join(b[:8]) if b else 'ok'} ({len(b)} wrong), root has {sorted(x for x in F.d if x.startswith('KURONO '))}"); sys.exit(1 if b else 0)
