#!/usr/bin/env python3
"""cutlog.py BASE LOG FIRST_SECTOR LAST_SECTOR N TEAR SEED WORKDIR

Rebuild N disk states a power cut could leave behind and check each one.
BASE  the KURONO-DATA partition as it was before the boot
LOG   qemu blklogwrites log of the whole disk (every write and flush, in order)
A state is: every write before the last flush, plus a random part of the ones after it.
TEAR=0 keeps or loses whole 4 KiB blocks, TEAR=1 single 512 byte sectors.
env SAVE=K   keep the first K states as they were cut, c.raw.<n>.img + .promise (cutboot.sh boots them)
env PROMISE=FILE  the promises were made before this log began (a second cut): cut anywhere in it
cutlog.py --check IMG PROMISE  only check one partition image
"""
import sys, os, re, struct, random, subprocess, shutil, mmap
from concurrent.futures import ProcessPoolExecutor
import json
only = sys.argv[1] == "--check"
if not only:
    base, logf, first, last, n, tear, seed, work = sys.argv[1:9]
    first, last, n, tear, seed = int(first), int(last), int(n), int(tear), int(seed)
FLUSH, FUA, DISCARD = 1, 2, 4

def parse():
    f = open(logf, "rb"); size = os.path.getsize(logf)
    m = mmap.mmap(f.fileno(), size, access=mmap.ACCESS_READ)
    magic, ver, nr, ss = struct.unpack_from("<QQQI", m, 0)
    assert magic == 0x6a736677736872, hex(magic)
    out, p = [], ss
    while p + ss <= size:
        sec, cnt, fl, dl = struct.unpack_from("<QQQQ", m, p)
        if not (sec or cnt or fl or dl): break
        p += ss
        if fl & DISCARD: out.append((sec, cnt, fl, None)); continue
        out.append((sec, cnt, fl, p))
        p += (cnt * 512 + ss - 1) // ss * ss
    return m, out

if not only:
    m, ents = parse()
    flushes = [i for i, e in enumerate(ents) if e[2] & FLUSH]
    # promises: a marker written to the volume right after a sync or fsync returned. the round that
    # runs at a cut is at most the last marker's round + 1.
    prom = []; cs = 0; good = []; fgood = []
    if os.environ.get("PROMISE"): prom = [(0, *json.load(open(os.environ["PROMISE"])))]
    else:
        for i, (sec, cnt, fl, p) in enumerate(ents):
            if p is None or cnt == 0 or not first <= sec <= last: continue
            k = re.match(rb"\[cutmark\] (SYNCED|SYNCBAD|FSYNCED) (\d+)\n", m[p:p + 40])
            if not k: continue
            w, r = k.group(1), int(k.group(2))
            if w == b"FSYNCED": fgood = fgood + [r]
            else:
                cs = r
                if w == b"SYNCED": good = good + [r]
            prom.append((i, cs, good, fgood))
    if not prom: print("cutlog: FAIL no markers in the disk log"); sys.exit(2)
    indata = sum(1 for e in ents if e[3] is not None and e[1] and first <= e[0] <= last)
    print(f"cutlog: {len(ents)} log entries, {indata} writes to the data volume, {len(flushes)} flushes, promised at the end: "
          f"round {prom[-1][1]}, {len(prom[-1][2])} synced, {len(prom[-1][3])} fsynced")

def pat(i, name, size):
    line = f"round {i} file {name} abcdefghijklmnopqrstuvwxyz0123456789\n".encode()
    return (line * (size // len(line) + 1))[:size]

def apply(f, e, keep=None):
    sec, cnt, fl, p = e
    if p is None or cnt == 0 or sec < first or sec > last: return
    if keep is None:
        f.seek((sec - first) * 512); f.write(m[p:p + cnt * 512]); return
    unit = 1 if tear else 8
    a = 0
    while a < cnt:
        b = min(cnt, a + unit - ((sec - first + a) % unit))
        if keep(): f.seek((sec - first + a) * 512); f.write(m[p + a * 512:p + b * 512])
        a = b

def check(img, ps, good, fgood):
    r = subprocess.run(["e2fsck", "-fy", img], capture_output=True, text=True)
    bad = [l for l in r.stdout.splitlines() if l and not re.match(
        r"Pass|e2fsck|.*(recovering journal|Clearing orphaned inode|: \d+/\d+ files|FILE SYSTEM WAS MODIFIED)", l)]
    hard = []
    # half of an in-place superblock write (TEAR=1). linux refuses such a volume until e2fsck takes
    # a backup superblock; counted apart, the contents are still checked.
    torn = "Superblock checksum does not match" in r.stdout + r.stderr
    if torn: bad = []   # e2fsck worked from an old backup copy: what it repairs is not our doing
    # what the journal left behind has to be right already; free counters in the superblock are
    # a summary that ext4 itself recomputes, everything else is damage
    struct_bad = [l for l in bad if not re.search(r"(Free (blocks|inodes) count wrong \(|^Fix\? yes|^$)", l)]
    if struct_bad: hard.append("fsck: " + " | ".join(struct_bad[:4]))
    r2 = subprocess.run(["e2fsck", "-fn", img], capture_output=True, text=True)
    if r2.returncode: hard.append("fsck -fn after repair rc=%d" % r2.returncode)
    out = img + ".d"; shutil.rmtree(out, ignore_errors=True); os.mkdir(out)
    subprocess.run(["debugfs", "-R", f"rdump /home/user/cut {out}", img], capture_output=True)
    R = out + "/cut"
    def rd(p):
        try: return open(f"{R}/{p}", "rb").read()
        except OSError: return None
    def want(p, data, what):
        d = rd(p)
        if d is None: hard.append(f"LOST {p} ({what})")
        elif d != data: hard.append(f"WRONG {p} {len(d)}/{len(data)} bytes ({what})")
    for k in range(max(1, ps - 4), ps + 1):       # ps-5 may be on its way out in round ps+1
        if k not in good: continue
        want(f"s/{k}/a", pat(k, "a", 700), "synced")
        want(f"s/{k}/b2", pat(k, "b", 9000), "synced")
        want(f"s/{k}/c", pat(k, "c", 70000), "synced")
        if os.path.exists(f"{R}/s/{k}/b"): hard.append(f"BACK s/{k}/b (renamed before the sync)")
    for k in range(1, ps - 5):
        if os.path.exists(f"{R}/s/{k}"): hard.append(f"BACK s/{k} (deleted before the sync)")
    if ps:
        lg = rd("log.txt") or b""
        if not lg.startswith(b"".join(b"line %d\n" % k for k in range(1, ps + 1))): hard.append("WRONG log.txt (synced)")
    for k in fgood: want(f"f/{k}", pat(k, "f", 5000), "fsynced")
    st = rd("state")
    if ps > 1 and ps - 1 in good:
        mm = re.match(rb"round (\d+) ", st or b"")
        if not mm: hard.append("state file %s" % ("missing" if st is None else "empty or garbage, %d bytes" % len(st)))
        elif st != pat(int(mm.group(1)), "state", 6000): hard.append("state file is a mix")
        elif int(mm.group(1)) < ps - 1: hard.append(f"state file went back to {mm.group(1).decode()}, synced {ps}")
    shutil.rmtree(out, ignore_errors=True)
    return hard, "recovering journal" in r.stdout, torn

if only:
    h, rep, torn = check(sys.argv[2], *json.load(open(sys.argv[3])))
    print("cutlog check: " + ("; ".join(h[:6]) if h else "ok") + (" (replayed a journal)" if rep else ""))
    sys.exit(1 if h else 0)

def one(a):
    img, P, pr, kept = a
    hard, rep, torn = check(img, *pr)
    if hard: os.replace(img, img.replace(".st.", ".bad."))
    else: os.unlink(img)
    return P, pr[0], len(pr[2]), kept, hard, rep, torn

save = int(os.environ.get("SAVE", 0))
rng = random.Random(seed)
lo = prom[0][0]
# half of the cuts right around flushes, where ordering matters, half anywhere
cand = [min(len(ents) - 1, max(lo, f + rng.randint(-6, 6))) for f in rng.sample([f for f in flushes if f > lo], min(n // 2, sum(f > lo for f in flushes)))]
while len(cand) < n: cand.append(rng.randint(lo, len(ents) - 1))
cand.sort()
cur = f"{work}/dur.img"; subprocess.run(["cp", "--sparse=always", base, cur], check=True)
durable = 0; res = []; fi = 0; pi = 0; pr = prom[0][1:]
with ProcessPoolExecutor(8) as ex:
    futs = []
    with open(cur, "r+b", buffering=0) as f:
        for j, P in enumerate(cand):
            while fi < len(flushes) and flushes[fi] <= P: fi += 1
            F = flushes[fi - 1] if fi else 0
            while durable < F: apply(f, ents[durable]); durable += 1
            while pi < len(prom) and prom[pi][0] < P: pr = prom[pi][1:]; pi += 1
            img = f"{work}/c.st.{j}.img"
            subprocess.run(["cp", "--sparse=always", cur, img], check=True)
            pk = rng.choice([0.0, 0.2, 0.5, 0.8, 1.0]); tot = 0
            with open(img, "r+b", buffering=0) as g:
                for q in range(F, P + 1):
                    e = ents[q]
                    if e[3] is None or not e[1] or not (first <= e[0] <= last): continue
                    tot += 1
                    apply(g, e, None if e[2] & FUA else (lambda: rng.random() < pk))
            if save and j % max(1, len(cand) // save) == 0:
                subprocess.run(["cp", "--sparse=always", img, f"{work}/c.raw.{j}.img"], check=True)
                json.dump(pr, open(f"{work}/c.raw.{j}.promise", "w"))
            futs.append(ex.submit(one, (img, P, pr, f"{pk:.1f} of {tot}")))
            while sum(not x.done() for x in futs) > 16: next(x for x in futs if not x.done()).result()
    res = [x.result() for x in futs]
os.unlink(cur)
badn = [r for r in res if r[4]]
for r in badn[:12]: print(f"  cut at {r[0]} (kept {r[3]} unflushed, synced {r[1]}, fsynced {r[2]}): " + "; ".join(r[4][:4]))
print(f"cutlog: {len(res)} cuts, {sum(r[5] for r in res)} replayed a journal, {sum(r[6] for r in res)} torn superblock, {len(badn)} bad, tear={tear} seed={seed}")
print("CUTLOG: " + ("FAIL" if badn else "PASS"))
sys.exit(1 if badn else 0)
