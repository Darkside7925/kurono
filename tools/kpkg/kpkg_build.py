#!/usr/bin/env python3
"""kpkg_build.py - turn recipes into kpkg v3 payloads (reproducible ustar archives).

    kpkg_build.py [--recipes DIR] [--out DIR] [--only a,b] [--test]

For every recipes/<name>.json it writes
    OUT/pool/<name>/<name>-<version>.tar     the payload (skipped for "existing" wraps)
    OUT/meta/<name>.json                     the index entry (size, sha256, per-chunk sha256, ...)
The archive is deterministic: members sorted by name, mtime = KPKG_EPOCH, uid/gid 0, no user names,
plain ustar, hard links stored as regular files. Building twice gives the same bytes and the same hashes.

A recipe is a JSON object:
    name version description category license source deps min_kurono   index fields
    root, strip                                where the archive unpacks, leading components dropped
    files: [{src, dest, mode}]                 files to pack (dest is relative to root-after-strip: "system/bin/git")
    symlinks: [{dest, target}]
    tar: "<path>", tar_prefix: "devkit/"       re-pack the members of an existing tar (hard links become files)
    existing: {url, local, sha256}             wrap a payload that is already on the server (not copied)
    installs: [...]                            absolute paths the package owns (remove deletes them)
    notice: true                               add usr/share/doc/<name>/NOTICE (license + source) to the payload
${REPO} ${KW} ${LKL_OUT} ${DEVKIT_TAR} ${FF_TAR} in paths expand from the environment or the defaults below.
"""
import argparse, hashlib, io, json, os, re, sys, tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
CHUNK = 4 * 1024 * 1024
MAX_CHUNKS = 128
EPOCH = int(os.environ.get("KPKG_EPOCH", "1767225600"))   # 2026-01-01T00:00:00Z

DEFAULTS = {
    "REPO": REPO,
    "KW": "$HOME/kw",
    "LKL_OUT": "/mnt/sda4/kw/lkl/out",
    "DEVKIT_TAR": "$HOME/kw/devkit/DEVKIT.TAR",
    "FF_TAR": "$HOME/kw/imggen/tmp/kpkg/firefox-140.11.0esr-full2.tar",
}
ENVV = {k: os.environ.get(k, v) for k, v in DEFAULTS.items()}
ENVV["REPO"] = os.environ.get("KPKG_REPO", REPO)


def expand(s):
    return re.sub(r"\$\{(\w+)\}", lambda m: ENVV[m.group(1)], s)


def die(msg):
    sys.stderr.write("kpkg_build: " + msg + "\n")
    sys.exit(1)


def ascii_ok(name, val):
    if not isinstance(val, str):
        die("%s must be a string" % name)
    if any(ord(c) > 126 or ord(c) < 32 or c in '"\\' for c in val):
        die("%s has a character the index cannot carry: %r" % (name, val))


def tinfo(name, size=0, mode=0o644, typ=tarfile.REGTYPE, link=""):
    ti = tarfile.TarInfo(name)
    ti.size = size
    ti.mode = mode
    ti.type = typ
    ti.mtime = EPOCH
    ti.uid = ti.gid = 0
    ti.uname = ti.gname = ""
    ti.linkname = link
    return ti


def notice_text(r):
    lines = [
        "%s %s" % (r["name"], r["version"]),
        "",
        r["description"],
        "",
        "License: %s" % r["license"],
        "Source:  %s" % r.get("source", "-"),
        "",
        "This package is part of the Kurono package repository (kurono.satorut.com).",
    ]
    if re.search(r"GPL|LGPL", r["license"]):
        lines += ["The corresponding source code of this GPL-licensed software is available at the address above;",
                  "the recipe and the Kurono-specific patches are in the Kurono source tree (tools/kpkg, tools/devkit).", ""]
    return ("\n".join(lines) + "\n").encode()


def build_payload(r, outpath):
    """returns the number of bytes unpacked"""
    members = []   # (TarInfo, fileobj-or-bytes-or-path)
    unpacked = 0
    seen = set()

    def add(ti, data):
        if ti.name in seen:
            die("%s: duplicate member %s" % (r["name"], ti.name))
        seen.add(ti.name)
        members.append((ti, data))

    for f in r.get("files", []):
        src = expand(f["src"])
        if not os.path.isfile(src):
            die("%s: source file missing: %s" % (r["name"], src))
        dest = f["dest"].lstrip("/")
        size = os.path.getsize(src)
        add(tinfo(dest, size, int(f.get("mode", "0644"), 8)), ("path", src))
    for l in r.get("symlinks", []):
        add(tinfo(l["dest"].lstrip("/"), 0, 0o777, tarfile.SYMTYPE, l["target"]), None)
    if r.get("tar"):
        src = expand(r["tar"])
        pfx = r.get("tar_prefix", "")
        if not os.path.isfile(src):
            die("%s: source tar missing: %s" % (r["name"], src))
        with tarfile.open(src, "r:*") as t:
            by_name = {}
            for m in t.getmembers():
                by_name[m.name] = m
            for m in t.getmembers():
                nm = m.name.lstrip("./")
                if not nm or not nm.startswith(pfx):
                    continue
                if m.isdir():
                    add(tinfo(nm.rstrip("/") + "/", 0, m.mode & 0o7777 or 0o755, tarfile.DIRTYPE), None)
                elif m.issym():
                    add(tinfo(nm, 0, 0o777, tarfile.SYMTYPE, m.linkname), None)
                elif m.isreg() or m.islnk():
                    ef = t.extractfile(m)         # a hard link resolves to its target's data
                    data = ef.read() if ef else b""
                    add(tinfo(nm, len(data), (m.mode & 0o7777) or 0o644), ("bytes", data))
                # devices, fifos: dropped
    if r.get("notice"):
        add(tinfo("usr/share/doc/%s/NOTICE" % r["name"], 0, 0o644), ("bytes", notice_text(r)))

    # every member must sit under an install path once root/strip are applied; the client enforces the same rule
    root = r.get("root", "/")
    strip = int(r.get("strip", 0))
    for ti, _ in members:
        parts = [p for p in ti.name.split("/") if p]
        if len(parts) <= strip:
            continue
        full = os.path.normpath(os.path.join(root, *parts[strip:]))
        if ".." in parts or not any(full == i or full.startswith(i + "/") for i in r["installs"]):
            die("%s: member %s (-> %s) is outside the declared installs %s" % (r["name"], ti.name, full, r["installs"]))

    members.sort(key=lambda m: m[0].name)
    os.makedirs(os.path.dirname(outpath), exist_ok=True)
    tmp = outpath + ".part"
    with open(tmp, "wb") as out:
        tf = tarfile.open(fileobj=out, mode="w", format=tarfile.USTAR_FORMAT)
        for ti, data in members:
            if data is None:
                tf.addfile(ti)
            elif data[0] == "bytes":
                tf.addfile(ti, io.BytesIO(data[1]))
                unpacked += len(data[1])
            else:
                with open(data[1], "rb") as fh:
                    tf.addfile(ti, fh)
                unpacked += ti.size
        tf.close()
    os.replace(tmp, outpath)
    return unpacked


def check_firefox(r, path):
    """a firefox without softoken and freebl opens no https page at all: they are dlopened, so a
    DT_NEEDED walk misses them. refuse to publish such a package."""
    with tarfile.open(path, "r:*") as t:
        have = {os.path.basename(n) for n in t.getnames()}
    lack = [n for n in ("libsoftokn3.so", "libfreebl3.so", "libfreeblpriv3.so") if n not in have]
    if lack:
        die("%s: the payload lacks %s: https would not work" % (r["name"], ", ".join(lack)))


def hash_file(path):
    whole = hashlib.sha256()
    chunks = []
    size = 0
    with open(path, "rb") as f:
        while True:
            b = f.read(CHUNK)
            if not b:
                break
            size += len(b)
            whole.update(b)
            chunks.append(hashlib.sha256(b).hexdigest())
    return size, whole.hexdigest(), chunks


def build(rpath, outdir):
    r = json.load(open(rpath))
    for k in ("name", "version", "description", "category", "license", "installs"):
        if k not in r:
            die("%s: recipe lacks %s" % (rpath, k))
    for k in ("name", "version", "description", "category", "license", "source"):
        if k in r:
            ascii_ok(k, r[k])
    if not re.match(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$", r["name"]) or len(r["name"]) > 31:
        die("bad package name %r" % r["name"])
    if len(r["description"]) > 95:
        die("%s: description longer than 95 characters" % r["name"])
    if len(r["installs"]) > 6:
        die("%s: more than 6 install paths" % r["name"])
    if r.get("notice"):
        d = "/usr/share/doc/%s" % r["name"]
        if d not in r["installs"]:
            r["installs"].append(d)
    ex = r.get("existing")
    unpacked = r.get("unpacked", 0)
    if ex:
        local = expand(ex["local"])
        if not os.path.isfile(local):
            die("%s: the wrapped payload is not here: %s (fetch it from the server once; see README)" % (r["name"], local))
        if r.get("post") == "firefox":
            check_firefox(r, local)
        size, sha, chunks = hash_file(local)
        if ex.get("sha256") and ex["sha256"] != sha:
            die("%s: %s hashes to %s, the recipe expects %s" % (r["name"], local, sha, ex["sha256"]))
        url = ex["url"]
        pool = None
    else:
        pool = os.path.join(outdir, "pool", r["name"], "%s-%s.tar" % (r["name"], r["version"]))
        unpacked = build_payload(r, pool)
        if r.get("post") == "firefox":
            check_firefox(r, pool)
        size, sha, chunks = hash_file(pool)
        url = "/packages/pool/%s/%s-%s.tar" % (r["name"], r["name"], r["version"])
    if len(chunks) > MAX_CHUNKS:
        die("%s: %d chunks is more than the %d the client accepts" % (r["name"], len(chunks), MAX_CHUNKS))
    item = {
        "name": r["name"], "version": r["version"], "description": r["description"],
        "category": r["category"], "license": r["license"],
    }
    if r.get("source"):
        item["source"] = r["source"]
    item.update({
        "size": size, "unpacked": unpacked, "sha256": sha, "url": url,
        "deps": r.get("deps", []), "min_kurono": int(r.get("min_kurono", 1)),
        "installs": r["installs"], "root": r.get("root", "/"), "strip": int(r.get("strip", 0)),
    })
    if r.get("post"):
        item["post"] = r["post"]
    if size > CHUNK:
        item["chunk"] = CHUNK
        item["chunks"] = chunks
    meta = {"item": item, "upload": pool is not None, "pool": pool}
    os.makedirs(os.path.join(outdir, "meta"), exist_ok=True)
    json.dump(meta, open(os.path.join(outdir, "meta", r["name"] + ".json"), "w"), indent=1)
    print("%-12s %-14s %12d bytes  %s  %d chunk%s%s" % (r["name"], r["version"], size, sha[:16], len(chunks),
          "" if len(chunks) == 1 else "s", "  (existing on the server)" if not meta["upload"] else ""))
    return item


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--recipes", default=os.path.join(HERE, "recipes"))
    ap.add_argument("--out", default=os.environ.get("KPKG_OUT", "$HOME/kw/imggen/tmp/kpkg/out"))
    ap.add_argument("--only", default="")
    a = ap.parse_args()
    only = set(x for x in a.only.split(",") if x)
    names = sorted(f for f in os.listdir(a.recipes) if f.endswith(".json"))
    built = 0
    for f in names:
        if only and f[:-5] not in only:
            continue
        build(os.path.join(a.recipes, f), a.out)
        built += 1
    if not built:
        die("no recipe built")


if __name__ == "__main__":
    main()
