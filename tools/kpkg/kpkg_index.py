#!/usr/bin/env python3
"""kpkg_index.py - assemble and sign the v3 index.

    kpkg_index.py --out DIR --key PRIVATE.pem [--serial N] [--repo HOST]
    kpkg_index.py --out DIR --verify PUBLIC_HEX            check DIR/index.json against DIR/index.json.sig

Reads DIR/meta/*.json (written by kpkg_build.py) and writes DIR/index.json and DIR/index.json.sig.
The signature is ed25519 over the exact bytes of index.json: "kpkg-sig-1 <keyid> <128 hex>".
keyid is the first 16 hex digits of sha256(public key). The private key is read from the file named by --key
(or $KPKG_SIGNING_KEY) and never printed, copied or written anywhere.
"""
import argparse, datetime, hashlib, json, os, sys, time

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey
from cryptography.hazmat.primitives import serialization as ser
from cryptography.exceptions import InvalidSignature


def die(m):
    sys.stderr.write("kpkg_index: " + m + "\n")
    sys.exit(1)


def pub_hex(priv):
    return priv.public_key().public_bytes(ser.Encoding.Raw, ser.PublicFormat.Raw).hex()


def keyid(pub_hex_str):
    return hashlib.sha256(bytes.fromhex(pub_hex_str)).hexdigest()[:16]


def render(items, serial, repo):
    gen = datetime.datetime.fromtimestamp(serial if serial > 10**9 else 1767225600, datetime.timezone.utc)
    head = '{"repo":%s,"version":3,"format":"kpkg-3","serial":%d,"generated":"%s","packages":[\n' % (
        json.dumps(repo), serial, gen.strftime("%Y-%m-%dT%H:%M:%SZ"))
    lines = [json.dumps(i, separators=(",", ":"), ensure_ascii=True) for i in items]
    return (head + ",\n".join(lines) + "\n]}\n").encode("ascii")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--key", default=os.environ.get("KPKG_SIGNING_KEY", ""))
    ap.add_argument("--serial", type=int, default=0)
    ap.add_argument("--repo", default="kurono.satorut.com")
    ap.add_argument("--verify", default="")
    a = ap.parse_args()
    idx_path = os.path.join(a.out, "index.json")
    sig_path = idx_path + ".sig"

    if a.verify:
        data = open(idx_path, "rb").read()
        parts = open(sig_path).read().split()
        if len(parts) != 3 or parts[0] != "kpkg-sig-1" or len(parts[2]) != 128:
            die("bad signature file")
        try:
            Ed25519PublicKey.from_public_bytes(bytes.fromhex(a.verify)).verify(bytes.fromhex(parts[2]), data)
        except InvalidSignature:
            die("SIGNATURE DOES NOT MATCH")
        print("signature ok (key %s)" % keyid(a.verify))
        return

    if not a.key:
        die("no signing key: pass --key or set KPKG_SIGNING_KEY")
    priv = ser.load_pem_private_key(open(a.key, "rb").read(), password=None)
    if not isinstance(priv, Ed25519PrivateKey):
        die("the key is not an ed25519 key")

    items = []
    mdir = os.path.join(a.out, "meta")
    for f in sorted(os.listdir(mdir)):
        if f.endswith(".json"):
            items.append(json.load(open(os.path.join(mdir, f)))["item"])
    if not items:
        die("no package metadata in %s" % mdir)
    serial = a.serial or int(time.time())
    names = [i["name"] for i in items]
    if len(set(names)) != len(names):
        die("duplicate package names")
    known = set(names)
    for i in items:
        for d in i.get("deps", []):
            if d not in known:
                die("%s depends on %s, which is not in the index" % (i["name"], d))
    data = render(items, serial, a.repo)
    sig = priv.sign(data)
    open(idx_path, "wb").write(data)
    pub = pub_hex(priv)
    open(sig_path, "w").write("kpkg-sig-1 %s %s\n" % (keyid(pub), sig.hex()))
    print("index.json: %d packages, serial %d, %d bytes, key %s" % (len(items), serial, len(data), keyid(pub)))


if __name__ == "__main__":
    main()
