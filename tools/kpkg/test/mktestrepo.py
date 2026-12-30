#!/usr/bin/env python3
"""mktestrepo.py OUT - build the repository the boot self test (kurono.kpkgtest=all) runs against.

Signs with the TEST key ($HOME/kpkg-signing/kpkg-TEST-ed25519.pem), never the real one.
Packages: git (the real build), upd-test 1.0/2.0, tamper-test (payload altered after signing), bigtest (~45 MiB, two
files that straddle chunk borders), deplib, deptest (needs deplib).
States: idx1 (serial 10), idx2 (serial 11, upd-test 2.0), badsig (idx2 with a changed description, old signature),
old (serial 5, valid signature: a rollback).
"""
import hashlib, json, os, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import kpkg_build as B

KEY = os.environ.get("KPKG_TEST_KEY", "$HOME/kpkg-signing/kpkg-TEST-ed25519.pem")
OUT = os.path.abspath(sys.argv[1])
shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT)
work = tempfile.mkdtemp(prefix="kpkgtest-")


def stream(seed, n):
    out = bytearray()
    h = hashlib.sha256(seed).digest()
    while len(out) < n:
        h = hashlib.sha256(h).digest()
        out += h
    return bytes(out[:n])


def write(p, data):
    os.makedirs(os.path.dirname(p), exist_ok=True)
    open(p, "wb").write(data)


def recipe(name, version, files, installs, deps=(), desc=None, **kw):
    r = {"name": name, "version": version, "description": desc or ("test package " + name), "category": "test",
         "license": "MIT", "source": "https://example.invalid/" + name, "deps": list(deps), "installs": installs,
         "files": files, "notice": True}
    r.update(kw)
    p = os.path.join(work, "recipes", name + "-" + version + ".json")
    write(p, json.dumps(r).encode())
    return p


src = os.path.join(work, "src")
metas = {}


def build(rp, tag=None):
    item = B.build(rp, OUT)
    return item


git = B.build(os.path.join(HERE, "..", "recipes", "git.json"), OUT)

# upd-test 1.0 and 2.0
write(src + "/upd1/a.txt", b"version one\n")
write(src + "/upd2/b.txt", b"version two\n")
u1 = B.build(recipe("upd-test", "1.0", [{"src": src + "/upd1/a.txt", "dest": "opt/upd-test/a.txt"}], ["/opt/upd-test"], desc="update test package"), OUT)
os.replace(os.path.join(OUT, "meta", "upd-test.json"), os.path.join(OUT, "meta", "upd-test.1.0.json"))
u2 = B.build(recipe("upd-test", "2.0", [{"src": src + "/upd2/b.txt", "dest": "opt/upd-test/b.txt"}], ["/opt/upd-test"], desc="update test package"), OUT)
os.replace(os.path.join(OUT, "meta", "upd-test.json"), os.path.join(OUT, "meta", "upd-test.2.0.json"))

# tamper test: the package is built as usual, then one byte of its payload changes on the server.
write(src + "/tamper/x.txt", b"this file must never be installed\n" * 40)
t = B.build(recipe("tamper-test", "1.0", [{"src": src + "/tamper/x.txt", "dest": "opt/tamper-test/x.txt"}], ["/opt/tamper-test"]), OUT)
pf = os.path.join(OUT, "pool", "tamper-test", "tamper-test-1.0.tar")
b = bytearray(open(pf, "rb").read())
b[1024 + 20] ^= 0x01
open(pf, "wb").write(bytes(b))

# bigtest
big0 = stream(b"big0", 24 * 1024 * 1024)
big1 = stream(b"big1", 20 * 1024 * 1024 + 777)
write(src + "/big/big0.bin", big0)
write(src + "/big/big1.bin", big1)
write(src + "/big/big0.bin.sha256", hashlib.sha256(big0).hexdigest().encode())
write(src + "/big/big1.bin.sha256", hashlib.sha256(big1).hexdigest().encode())
files = [{"src": src + "/big/" + n, "dest": "opt/bigtest/" + n} for n in ("big0.bin", "big1.bin", "big0.bin.sha256", "big1.bin.sha256")]
for i in range(300):
    fn = "f%03d.txt" % i
    write(src + "/big/" + fn, stream(b"s%d" % i, 1000 + i * 13))
    files.append({"src": src + "/big/" + fn, "dest": "opt/bigtest/small/" + fn})
bt = B.build(recipe("bigtest", "1.0", files, ["/opt/bigtest"], desc="streaming and resume test, 45 MiB", notice=False), OUT)

# evil-link: a symlink out of the install path followed by an entry that would write through it
write(src + "/evil/pwned.txt", b"must never be written outside /opt/evil-link\n")
rp = recipe("evil-link", "1.0", [{"src": src + "/evil/pwned.txt", "dest": "opt/evil-link/link/pwned.txt"}], ["/opt/evil-link"],
            symlinks=[{"dest": "opt/evil-link/link", "target": "/system/bin"}], notice=False)
B.build(rp, OUT)

# rootkit: claims /system/bin as its own (the client must refuse the whole index)
write(src + "/root/x.txt", b"x\n")
B.build(recipe("rootkit", "1.0", [{"src": src + "/root/x.txt", "dest": "system/bin/x"}], ["/system/bin"], notice=False), OUT)
os.replace(os.path.join(OUT, "meta", "rootkit.json"), os.path.join(OUT, "rootkit.meta.json"))

# deplib / deptest
write(src + "/dep/lib.txt", b"library\n")
write(src + "/dep/app.txt", b"app\n")
B.build(recipe("deplib", "1.0", [{"src": src + "/dep/lib.txt", "dest": "opt/deplib/lib.txt"}], ["/opt/deplib"]), OUT)
B.build(recipe("deptest", "1.0", [{"src": src + "/dep/app.txt", "dest": "opt/deptest/app.txt"}], ["/opt/deptest"], deps=["deplib"]), OUT)

# index states
meta = os.path.join(OUT, "meta")
keep = {n: json.load(open(os.path.join(meta, n))) for n in os.listdir(meta)}
shutil.rmtree(meta)


def state(name, serial, upd, mutate=False):
    d = os.path.join(OUT, "states", name)
    m = os.path.join(d, "meta")
    os.makedirs(m)
    for fn, v in keep.items():
        if fn.startswith("upd-test."):
            if fn != "upd-test.%s.json" % upd:
                continue
            fn = "upd-test.json"
        json.dump(v, open(os.path.join(m, fn), "w"))
    subprocess.check_call([sys.executable, os.path.join(HERE, "..", "kpkg_index.py"), "--out", d, "--key", KEY,
                           "--serial", str(serial)], stdout=subprocess.DEVNULL)
    shutil.rmtree(m)
    if mutate:
        s = open(os.path.join(d, "index.json")).read()
        s = s.replace("test package git", "test package git").replace('"description":"update test package"', '"description":"update test package (evil)"', 1)
        open(os.path.join(d, "index.json"), "w").write(s)


def badpath_state():
    d = os.path.join(OUT, "states", "badpath")
    m = os.path.join(d, "meta")
    os.makedirs(m)
    for fn, v in keep.items():
        if fn.startswith("upd-test."):
            if fn != "upd-test.2.0.json":
                continue
            fn = "upd-test.json"
        json.dump(v, open(os.path.join(m, fn), "w"))
    json.dump(json.load(open(os.path.join(OUT, "rootkit.meta.json"))), open(os.path.join(m, "rootkit.json"), "w"))
    subprocess.check_call([sys.executable, os.path.join(HERE, "..", "kpkg_index.py"), "--out", d, "--key", KEY, "--serial", "13"], stdout=subprocess.DEVNULL)
    shutil.rmtree(m)


state("idx1", 10, "1.0")
state("idx2", 11, "2.0")
state("badsig", 12, "2.0", mutate=True)
state("old", 5, "1.0")
badpath_state()
os.makedirs(os.path.join(OUT, "packages"), exist_ok=True)
shutil.move(os.path.join(OUT, "pool"), os.path.join(OUT, "packages", "pool"))
shutil.rmtree(work)
print("test repo in", OUT)
