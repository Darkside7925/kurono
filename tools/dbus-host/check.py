#!/usr/bin/env python3
"""checks for the in-kernel session bus: check.py path/to/dbus-host

every message from the bus goes through a strict parser: lengths, alignment,
zero padding and signature against body, the things libdbus drops a connection
for."""
import os, socket, struct, subprocess, sys, tempfile, time

class Bad(Exception): pass

def pad(b, a): return b + b"\0" * (-len(b) % a)

class R:
    def __init__(s, b, p=0): s.b, s.p = b, p
    def al(s, a):
        n = -s.p % a
        if any(s.b[s.p:s.p + n]): raise Bad("non-zero padding at %d" % s.p)
        s.p += n
    def take(s, n):
        if s.p + n > len(s.b): raise Bad("read past the end")
        v = s.b[s.p:s.p + n]; s.p += n; return v
    def u32(s): s.al(4); return struct.unpack("<I", s.take(4))[0]
    def one(s, sig, i):
        c = sig[i]
        if c in "ui": return s.u32(), i + 1
        if c == "b":
            v = s.u32()
            if v > 1: raise Bad("bool %d" % v)
            return bool(v), i + 1
        if c in "so":
            v = s.take(s.u32())
            if s.take(1) != b"\0" or b"\0" in v: raise Bad("string nul")
            v = v.decode()
            if c == "o" and not v.startswith("/"): raise Bad("object path " + v)
            return v, i + 1
        if c == "g":
            v = s.take(s.take(1)[0])
            if s.take(1) != b"\0": raise Bad("sig nul")
            return v.decode(), i + 1
        if c == "v":
            g, _ = s.one("g", 0); v, e = s.one(g, 0)
            if e != len(g): raise Bad("variant sig")
            return v, i + 1
        if c == "a":
            n = s.u32(); el = sig[i + 1]
            s.al(8 if el in "({xtd" else 4 if el in "uisoba" else 1)
            end = s.p + n; out = []; j = end_of(sig, i + 1)
            while s.p < end: out.append(s.one(sig, i + 1)[0])
            if s.p != end: raise Bad("array length: ends at %d, says %d" % (s.p, end))
            return out, j
        if c in "({":
            s.al(8); j = i + 1; out = []
            while sig[j] not in ")}": v, j = s.one(sig, j); out.append(v)
            return tuple(out), j + 1
        raise Bad("type " + c)

def end_of(sig, i):
    if sig[i] == "a": return end_of(sig, i + 1)
    if sig[i] in "({":
        d = 0
        while True:
            d += (sig[i] in "({") - (sig[i] in ")}"); i += 1
            if not d: return i
    return i + 1

def enc(sig, args):
    b = b""
    for c, a in zip(sig, args):
        if c == "u": b = pad(b, 4) + struct.pack("<I", a)
        elif c == "s": a = a.encode(); b = pad(b, 4) + struct.pack("<I", len(a)) + a + b"\0"
        else: raise Exception(c)
    return b

class C:
    n = 0
    def __init__(s, path, hello=True):
        s.s = socket.socket(socket.AF_UNIX); s.s.settimeout(3); s.s.connect(path); s.buf = b""; s.sig = []; s.serial = 0
        if hello:
            s.auth_gdbus(); s.name = s.call("Hello")[0]
    def line(s):
        while b"\r\n" not in s.buf: s.fill()
        l, s.buf = s.buf.split(b"\r\n", 1); return l.decode()
    def fill(s):
        d = s.s.recv(65536)
        if not d: raise EOFError
        s.buf += d
    def auth_gdbus(s):
        # the exact start of glib's gdbusauth.c client
        s.s.sendall(b"\0"); s.s.sendall(b"AUTH\r\n")
        l = s.line(); assert l.startswith("REJECTED") and "EXTERNAL" in l.split(), l
        s.s.sendall(b"AUTH EXTERNAL " + b"1000".hex().encode() + b"\r\n")
        l = s.line(); assert l.startswith("OK ") and len(l) == 35, l
        s.s.sendall(b"NEGOTIATE_UNIX_FD\r\n"); l = s.line(); assert l.split()[0] in ("ERROR", "AGREE_UNIX_FD"), l
        s.s.sendall(b"BEGIN\r\n")
    def send(s, member, sig="", args=(), dest="org.freedesktop.DBus", iface="org.freedesktop.DBus",
             path="/org/freedesktop/DBus", type=1, flags=0, reply=None, sender=None, body=None, err=None):
        s.serial += 1; body = enc(sig, args) if body is None else body; f = b""
        def fld(c, t, v):
            nonlocal f
            f = pad(f, 8) + bytes([c, 1]) + t.encode() + b"\0"
            f += struct.pack("<I", v) if t == "u" else bytes([len(v)]) + v.encode() + b"\0" if t == "g" else enc("s", [v])
        if path: fld(1, "o", path)
        if iface: fld(2, "s", iface)
        if member: fld(3, "s", member)
        if err: fld(4, "s", err)
        if reply: fld(5, "u", reply)
        if dest: fld(6, "s", dest)
        if sender: fld(7, "s", sender)
        if sig: fld(8, "g", sig)
        h = struct.pack("<BBBBIII", ord("l"), type, flags, 1, len(body), s.serial, len(f)) + f
        s.s.sendall(pad(h, 8) + body); return s.serial
    def msg(s):
        while len(s.buf) < 16: s.fill()
        e, t, fl, ver, bl, ser, fln = struct.unpack("<BBBBIII", s.buf[:16])
        if e != ord("l") or ver != 1 or not ser: raise Bad("header")
        total = (16 + fln + 7) // 8 * 8 + bl
        while len(s.buf) < total: s.fill()
        m, s.buf = s.buf[:total], s.buf[total:]
        r = R(m[:16 + fln], 16); h = {}
        while r.p < 16 + fln:
            r.al(8); c = r.take(1)[0]; h[c] = r.one("v", 0)[0]
        hr = R(m, 16 + fln); hr.al(8); b = R(m[hr.p:]); sig = h.get(8, ""); out = []; i = 0
        while i < len(sig): v, i = b.one(sig, i); out.append(v)
        if b.p != bl: raise Bad("body is %d, signature %s covers %d" % (bl, sig, b.p))
        return t, h, out, fl
    def wait(s, serial):
        while True:
            t, h, b, fl = s.msg()
            if t in (2, 3) and h.get(5) == serial: return t, h, b
            s.sig.append((t, h, b))
    def call(s, *a, **k):
        t, h, b = s.wait(s.send(*a, **k))
        if t == 3: raise RuntimeError(h[4])
        return b
    def err(s, *a, **k):
        t, h, b = s.wait(s.send(*a, **k)); return h[4].rsplit(".", 1)[1] if t == 3 else "no error: %r" % (b,)
    def signals(s, member):
        s.call("GetId"); r = [b for t, h, b in s.sig if t == 4 and h.get(3) == member]; s.sig = []; return r

ok = bad = 0
def t(name, fn):
    global ok, bad
    try:
        r = fn()
        if r is False: raise AssertionError("false")
        ok += 1; print("  ok   " + name)
    except Exception as e:
        bad += 1; print("  FAIL %s: %s: %s" % (name, type(e).__name__, e))
def eq(a, b):
    if a != b: raise AssertionError("%r != %r" % (a, b))

def main():
    p = os.path.join(tempfile.mkdtemp(prefix="kdb"), "bus")
    srv = subprocess.Popen([sys.argv[1], p], stdout=subprocess.PIPE, text=True)
    assert srv.stdout.readline() == "READY\n"
    N = "org.freedesktop.Notifications"
    def raw(data, n=1):
        c = C(p, False); c.s.sendall(data); return [c.line() for _ in range(n)]
    print("login")
    t("gdbus: bare AUTH is rejected with the mechanism list, then EXTERNAL works", lambda: C(p).name.startswith(":1."))
    t("libdbus: AUTH EXTERNAL <uid> straight away", lambda: raw(b"\0AUTH EXTERNAL 31303030\r\n")[0].startswith("OK "))
    t("sd-bus: AUTH EXTERNAL, DATA, all in one write", lambda: eq([x.split()[0] for x in raw(b"\0AUTH EXTERNAL\r\nDATA\r\nNEGOTIATE_UNIX_FD\r\nBEGIN\r\n", 3)], ["DATA", "OK", "ERROR"]))
    t("other mechanisms are rejected", lambda: eq(raw(b"\0AUTH DBUS_COOKIE_SHA1 31\r\n"), ["REJECTED EXTERNAL"]))
    def early():
        c = C(p, False); c.s.sendall(b"\0BEGIN\r\n")
        try: c.fill()
        except (EOFError, ConnectionResetError): return True
        return False
    t("BEGIN before OK is disconnected", early)
    def bytewise():
        c = C(p, False)
        for ch in b"\0AUTH EXTERNAL 31\r\n": c.s.sendall(bytes([ch]))
        return c.line().startswith("OK ")
    t("login one byte at a time", bytewise)

    print("bus")
    a, b = C(p), C(p)
    t("ids", lambda: eq((a.call("GetId")[0], a.call("GetMachineId", iface="org.freedesktop.DBus.Peer")[0]), ("5a4b3c2d1e0f9876543210abcdef0123",) * 2))
    t("ListNames", lambda: eq({N, "org.freedesktop.DBus", a.name, b.name} - set(a.call("ListNames")[0]), set()))
    b.call("AddMatch", "s", ["type='signal'"]); b.sig = []
    t("RequestName: owner", lambda: eq(a.call("RequestName", "su", ["org.test.App", 4]), [1]))
    t("RequestName: already mine", lambda: eq(a.call("RequestName", "su", ["org.test.App", 4]), [4]))
    t("RequestName: taken by another app", lambda: eq(b.call("RequestName", "su", ["org.test.App", 4]), [3]))
    t("NameAcquired reached the owner", lambda: ["org.test.App"] in a.signals("NameAcquired"))
    t("NameOwnerChanged reached a listener", lambda: ["org.test.App", "", a.name] in b.signals("NameOwnerChanged"))
    t("GetNameOwner / NameHasOwner", lambda: eq(b.call("GetNameOwner", "s", ["org.test.App"]) + b.call("NameHasOwner", "s", ["org.none.X"]), [a.name, False]))
    t("bad names refused", lambda: eq([a.err("RequestName", "su", [n, 0]) for n in ("nodot", ":1.9", "a.b" * 60, "a.b/c")], ["InvalidArgs"] * 4))
    t("a kernel service name is taken", lambda: eq(a.call("RequestName", "su", [N, 2]), [3]))
    t("credentials", lambda: eq(dict(a.call("GetConnectionCredentials", "s", [b.name])[0])["UnixUserID"], 1000))
    t("unknown service", lambda: eq((a.err("Ping", dest="org.freedesktop.portal.Desktop", iface="x.y"), a.err("StartServiceByName", "su", ["org.a11y.Bus", 0]), a.err("GetNameOwner", "s", ["org.a11y.Bus"])), ("ServiceUnknown", "ServiceUnknown", "NameHasNoOwner")))
    t("unknown method", lambda: eq(a.err("Nope"), "UnknownMethod"))
    def noreply():
        a.send("GetId", flags=1); a.send("Nope", flags=1); s = a.send("GetId")
        t_, h, _ = a.wait(s); return not [x for x in a.sig if x[0] in (2, 3)]
    t("NO_REPLY_EXPECTED is respected", noreply)

    print("between apps")
    def rt():
        s = b.send("Do", "su", ["hi", 7], dest="org.test.App", iface="org.test.If", path="/x", sender=":9.9")
        ty, h, args, _ = a.msg()
        eq((ty, h[7], h[3], h[1], args), (1, b.name, "Do", "/x", ["hi", 7]))
        a.send(None, "s", ["done"], dest=h[7], iface=None, path=None, type=2, reply=s)
        ty, h, args = b.wait(s); eq((ty, h[7], args), (2, a.name, ["done"]))
    a.sig = []
    t("call, forged sender replaced, reply", rt)
    def sg():
        a.send("Changed", "s", ["v"], dest=None, iface="org.test.If", path="/x", type=4)
        a.call("GetId")                      # the bus has it now
        return ["v"] in b.signals("Changed") and not a.signals("Changed")
    t("broadcast signal reaches only listeners", sg)
    def bye():
        a.s.close(); time.sleep(.1)
        eq(b.call("NameHasOwner", "s", ["org.test.App"]), [False])
        return ["org.test.App", a.name, ""] in b.signals("NameOwnerChanged")
    t("an app's names go when it exits", bye)

    print("services")
    t("notification server info", lambda: eq(b.call("GetServerInformation", dest=N, iface=N), ["Kurono", "Amanaric", "1", "1.2"]))
    def note():
        body = pad(enc("suss", ["App", 0, "", "Title"]), 4); body = pad(body, 4) + enc("s", ["Text"])
        body = pad(body, 4) + struct.pack("<I", 0); body = pad(body, 4) + struct.pack("<I", 0); body = pad(body, 8) + struct.pack("<i", -1)
        r = b.call("Notify", "susssasa{sv}i", dest=N, iface=N, path="/org/freedesktop/Notifications", body=body)
        eq(srv.stdout.readline(), "NOTE [App] Title: Text\n"); return r[0] > 0
    t("Notify shows a toast", note)
    S = dict(dest="org.freedesktop.systemd1", iface="org.freedesktop.systemd1.Manager", path="/org/freedesktop/systemd1")
    t("systemd ListUnits", lambda: eq([u[0] for u in b.call("ListUnits", **S)[0]], ["kdbus.service", "ksound.service"]))
    U = dict(dest="org.freedesktop.systemd1", iface="org.freedesktop.DBus.Properties", path="/org/freedesktop/systemd1/unit/kdbus_2eservice")
    t("systemd properties", lambda: eq((b.call("Get", "ss", ["i", "LoadState"], **U)[0], dict(b.call("GetAll", "s", ["i"], **U)[0])["Id"]), ("loaded", "kdbus")))
    t("login1 ListSessions", lambda: eq(b.call("ListSessions", dest="org.freedesktop.login1", iface="org.freedesktop.login1.Manager")[0][0][3], "seat0"))

    print("hostile input")
    t("a message too big for the bus is refused, the connection lives", lambda: eq((b.err("Notify", "s", ["x" * 60000], dest=N, iface=N), len(b.call("GetId"))), ("LimitsExceeded", 1)))
    def huge(off, val):
        c = C(p); m = bytearray(struct.pack("<BBBBIII", ord("l"), 1, 0, 1, 0, 5, 8) + b"\0" * 8); struct.pack_into("<I", m, off, val); c.s.sendall(m)
        try:
            while True: c.fill()
        except (EOFError, ConnectionResetError): return True
    t("huge lengths are disconnected", lambda: huge(4, 0xfffffff0) and huge(12, 0xfffffff0))
    t("a negative name length is refused", lambda: eq(b.err("RequestName", "su", body=struct.pack("<II", 0xfffffffb, 0) + b"abcd\0\0\0\0"), "InvalidArgs"))
    def many():
        for _ in range(100):
            c = C(p); c.call("RequestName", "su", ["org.test.Loop", 4]); c.s.close(); time.sleep(.004)
    t("100 short-lived clients do not fill the table", many)
    t("still alive at the end", lambda: len(b.call("GetId")) == 1)
    srv.kill()
    print("dbus-host: %d ok, %d failed" % (ok, bad)); sys.exit(bad != 0)
main()
