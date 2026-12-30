#!/usr/bin/env python3
"""mkfixtures.py ROOT [PORT]  - builds a tiny Alpine + DEP-11 mirror for the Store catalog self test (kurono.storetest=catalog).

Layout (same paths as the real servers, so the kernel only swaps the host):
  base/data/v3.23/{main,community}/Components-x86_64.xml.gz, base/data/v3.23/community/icons-64x64.tar.gz
  base/alpine/v3.23/{main,community}/x86_64/APKINDEX.tar.gz        (community: two gzip members, like the real one)
  base/debian/dists/trixie/main/dep11/{Components-amd64.yml.gz,icons-64x64.tar.gz}
  base/debian/dists/trixie/main/binary-amd64/Packages.gz
  base/media/...                                                    (screenshots and a remote icon)
  crc/...   a damaged community list      v2/...  a community list with one more app
The expectations are written in src/store/store_catalog_test.cpp: change both together.
"""
import gzip, io, os, struct, sys, tarfile, zlib

ROOT = sys.argv[1]
PORT = sys.argv[2] if len(sys.argv) > 2 else "8099"
MEDIA = "http://10.0.2.2:%s/media" % PORT


def png(r, g, b, w=2, h=2):
    raw = b"".join(b"\x00" + bytes([r, g, b]) * w for _ in range(h))
    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


def w(path, data):
    p = os.path.join(ROOT, path)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    open(p, "wb").write(data)


def tar_gz(files, end=True):
    bio = io.BytesIO()
    with tarfile.open(fileobj=bio, mode="w", format=tarfile.USTAR_FORMAT) as t:
        for name, data in files:
            ti = tarfile.TarInfo(name); ti.size = len(data)
            t.addfile(ti, io.BytesIO(data))
    return gzip.compress(bio.getvalue())


def tar_member_noend(files):                 # a tar part without the end-of-archive blocks (apk signature member)
    out = b""
    for name, data in files:
        ti = tarfile.TarInfo(name); ti.size = len(data)
        out += ti.tobuf(tarfile.USTAR_FORMAT) + data + b"\0" * ((512 - len(data) % 512) % 512)
    return gzip.compress(out)


def apk_index(recs):
    return "".join("C:Q1x\nP:%s\nV:1.0-r0\nS:%d\nI:%d\nT:t\n\n" % r for r in recs).encode()


ED_ICON = png(200, 30, 30)
FF_ICON = png(240, 120, 0)
DE_ICON = png(30, 30, 200)
SHOT = png(10, 120, 10, 8, 6)

# Alpine
HOSTILE_DESC = "<p>" + "Long text &amp; &lt;stuff&gt; &#233;&#x4e2d; " * 3000 + "</p>"
NEST = "<x>" * 40 + "deep" + "</x>" * 40
alp_main = ('<?xml version="1.0" encoding="utf-8"?>\n<components version="0.16" origin="alpinelinux-v3.23-main" media_baseurl="%s/alpine">\n'
            '<component type="desktop-application"><id>org.test.Main</id><name>Main App</name><summary>From the main repository</summary>'
            '<pkgname>main-app</pkgname><categories><category>System</category></categories></component>\n</components>\n' % MEDIA)


def alp_comp(extra=""):
    return ('<?xml version="1.0" encoding="utf-8"?>\n<!DOCTYPE components [<!ENTITY foo "bar">]>\n'
            '<components version="0.16" origin="alpinelinux-v3.23-community" media_baseurl="%s/alpine">\n<!-- a comment with > inside -->\n' % MEDIA +
            '<component type="desktop-application">\n  <id>org.test.Editor</id>\n  <name>Test Editor</name>\n  <name xml:lang="de">Test Redakteur</name>\n'
            '  <summary>A simple text editor</summary>\n  <summary xml:lang="de">Ein einfacher Editor</summary>\n  <project_license>GPL-3.0-or-later</project_license>\n'
            '  <developer_name>Test Devs</developer_name>\n'
            '  <description>\n    <p>First &amp; best paragraph.</p>\n    <p xml:lang="de">Deutscher Absatz</p>\n    <ul>\n      <li>Fast</li>\n      <li>Small</li>\n    </ul>\n    <p>Last words.</p>\n  </description>\n'
            '  <pkgname>test-editor</pkgname>\n  <launchable type="desktop-id">org.test.Editor.desktop</launchable>\n'
            '  <icon type="remote" width="48" height="48">org/test/Editor/abc/icons/48x48/e.png</icon>\n'
            '  <icon type="cached" width="64" height="64">test-editor_org.test.Editor.png</icon>\n'
            '  <icon type="remote" width="128" height="128">org/test/Editor/abc/icons/128x128/e.png</icon>\n'
            '  <url type="homepage">https://example.org/editor</url>\n  <categories><category>Utility</category><category>TextEditor</category></categories>\n'
            '  <keywords><keyword>notes</keyword><keyword xml:lang="de">notizen</keyword><keyword>code</keyword></keywords>\n'
            '  <screenshots>\n    <screenshot type="default"><caption>Main window</caption><caption xml:lang="de">Hauptfenster</caption>\n'
            '      <image type="source" width="1754" height="1095">shots/editor-1.png</image>\n      <image type="thumbnail" width="1248" height="779">shots/editor-1_1248.png</image>\n'
            '      <image type="thumbnail" width="752" height="469">shots/editor-1_752.png</image>\n      <image type="thumbnail" width="224" height="139">shots/editor-1_224.png</image>\n    </screenshot>\n'
            '    <screenshot><image type="source" width="800" height="600">shots/editor-2.png</image></screenshot>\n  </screenshots>\n'
            '  <releases>\n    <release type="stable" version="1.2.0" timestamp="1790000000"><description><p>Fixes and speed.</p></description></release>\n    <release type="stable" version="1.1.0" date="2026-03-01"/>\n  </releases>\n'
            '  <content_rating type="oars-1.1"><content_attribute id="violence-cartoon">mild</content_attribute></content_rating>\n</component>\n'
            '<component type="desktop-application"><id>org.mozilla.firefox</id><name>Firefox</name><summary>Browse the web</summary><pkgname>firefox</pkgname>'
            '<launchable type="desktop-id">org.mozilla.firefox.desktop</launchable><icon type="cached" width="64" height="64">firefox_org.mozilla.firefox.png</icon>'
            '<categories><category>Network</category><category>WebBrowser</category></categories></component>\n'
            '<component type="desktop-application"><id>org.test.Game</id><name>Test Game</name><summary>An arcade game</summary><pkgname>test-game</pkgname>'
            '<icon type="cached" width="64" height="64">missing_icon.png</icon><icon type="remote" width="64" height="64">org/test/Game/zz/icons/64x64/g.png</icon>'
            '<categories><category>Game</category><category>ArcadeGame</category></categories></component>\n'
            '<component type="console-application"><id>org.test.Cli</id><name>Test CLI</name><summary>A command line tool</summary><pkgname>test-cli</pkgname>'
            '<categories><category>Development</category></categories></component>\n'
            '<component type="addon"><id>org.test.Addon</id><name>An addon</name><pkgname>test-addon</pkgname></component>\n'
            '<component type="desktop-application"><name>No id here</name></component>\n'
            '<component type="desktop-application"><id>org.test.Viewer</id><name>Test Viewer</name><summary>Shows images</summary><pkgname>test-viewer</pkgname>'
            '<launchable type="desktop-id">org.test.Viewer.desktop</launchable><categories><category>Graphics</category><category>Viewer</category></categories></component>\n'
            '<component type="desktop-application"><id>org.test.Hostile</id><name>Hostile &lt;App&gt; &amp; co</name><summary><![CDATA[CDATA ]] summary]]></summary>'
            '<description>' + HOSTILE_DESC + '</description>' + NEST + '<pkgname>hostile-app</pkgname><categories><category>Audio</category></categories></component>\n'
            + extra + '</components>\n').encode()


w("base/data/v3.23/main/Components-x86_64.xml.gz", gzip.compress(alp_main.encode()))
good = gzip.compress(alp_comp())
w("base/data/v3.23/community/Components-x86_64.xml.gz", good)
bad = bytearray(good); bad[len(bad) // 2] ^= 0xFF; bad[len(bad) // 2 + 1] ^= 0x55
w("crc/data/v3.23/community/Components-x86_64.xml.gz", bytes(bad))
w("v2/data/v3.23/community/Components-x86_64.xml.gz", gzip.compress(alp_comp(
    '<component type="desktop-application"><id>org.test.NewApp</id><name>New App</name><summary>Appears after a refresh</summary><pkgname>new-app</pkgname></component>\n')))
w("base/data/v3.23/community/icons-64x64.tar.gz", tar_gz([("test-editor_org.test.Editor.png", ED_ICON), ("firefox_org.mozilla.firefox.png", FF_ICON),
                                                         ("unrelated.png", png(1, 1, 1)), ("../evil.png", png(2, 2, 2))]))
w("base/alpine/v3.23/community/x86_64/APKINDEX.tar.gz",
  tar_member_noend([(".SIGN.RSA.test.rsa.pub", b"sig" * 50)]) + gzip.compress(
      b"".join([(tarfile.TarInfo("APKINDEX").tobuf(tarfile.USTAR_FORMAT) if False else b"")]) or b"") if False else
  tar_member_noend([(".SIGN.RSA.test.rsa.pub", b"sig" * 50)]) +
  gzip.compress(b"".join(
      (lambda ti, d: ti.tobuf(tarfile.USTAR_FORMAT) + d + b"\0" * ((512 - len(d) % 512) % 512))(
          (lambda t, n: (setattr(t, "size", n), t)[1])(tarfile.TarInfo("APKINDEX"), len(d)), d)
      for d in [apk_index([("test-editor", 3000, 1234567), ("firefox", 60000000, 250000000), ("test-game", 100, 200)])]) + b"\0" * 1024))
w("base/alpine/v3.23/main/x86_64/APKINDEX.tar.gz", tar_gz([("APKINDEX", apk_index([("main-app", 10, 20)]))]))

# Debian
yml = """File: DEP-11
Version: '1.0'
Origin: debian-trixie-main
MediaBaseUrl: %s/debian
Time: 20261214T020304
---
Type: desktop-application
ID: org.test.Editor.desktop
Package: test-editor-deb
ProjectLicense: GPL-3.0-or-later
Name:
  de: Test Redakteur
  C: Test Editor
Summary:
  C: A simple text editor (Debian)
  de: Ein einfacher Editor
Description:
  C: >-
    <p>Debian text for the
    editor.</p>

    <ul>
      <li>Debian fast</li>
    </ul>
Icon:
  cached:
  - name: test-editor-deb_org.test.Editor.png
    width: 64
    height: 64
  remote:
  - url: org/test/Editor/dd/icons/128x128/e.png
    width: 128
    height: 128
Launchable:
  desktop-id:
  - org.test.Editor.desktop
Url:
  homepage: https://example.org/editor-debian
Categories:
- Utility
- TextEditor
Keywords:
  C:
  - notes
  - debian
---
Type: desktop-application
ID: org.mozilla.firefox
Package: firefox-esr
Name:
  C: Firefox
Summary:
  C: Browse the web (ESR)
Categories:
- Network
- WebBrowser
Releases:
- version: '140.1'
  type: stable
  unix-timestamp: 1791000000
  description:
    C: >-
      <p>Security fixes.</p>
- version: 139.0
  unix-timestamp: 1780000000
Screenshots:
- default: true
  caption:
    C: Browser window
    de: Browserfenster
  source-image:
    url: shots/ff-1.png
    width: 1920
    height: 1080
  thumbnails:
  - url: shots/ff-1_752.png
    width: 752
    height: 423
  - url: shots/ff-1_224.png
    width: 224
    height: 126
---
Type: desktop-application
ID: test-viewer.desktop
Package: test-viewer
Name:
  C: Test Viewer
Launchable:
  desktop-id:
  - org.test.Viewer.desktop
Categories: [Graphics, Viewer]
ContentRating:
  oars-1.1:
    violence-cartoon: none
    sex-nudity: moderate
---
Type: desktop-application
ID: org.test.DebOnly
Package: deb-only
Name:
  C: "Debian Only: \\"quoted\\""
Summary:
  C: 'It''s only in Debian, and the summary is long enough that the writer wrapped it onto
    a second line'
Categories:
- Game
- BoardGame
Keywords:
  C: [chess, board, "go game"]
---
Type: addon
ID: org.test.DebAddon
Package: deb-addon
Name:
  C: Not an app
---
Type: console-application
ID: org.test.DebCli
Package: deb-cli
Name:
  C: Debian CLI
""" % MEDIA
w("base/debian/dists/trixie/main/dep11/Components-amd64.yml.gz", gzip.compress(yml.encode()))
w("base/debian/dists/trixie/main/dep11/icons-64x64.tar.gz", tar_gz([("test-editor-deb_org.test.Editor.png", DE_ICON)]))
w("base/debian/dists/trixie/main/binary-amd64/Packages.gz", gzip.compress(
    b"Package: test-editor-deb\nVersion: 1\nInstalled-Size: 2048\nSize: 900000\nDescription: x\n continued\n\n"
    b"Package: deb-only\nVersion: 2\nInstalled-Size: 100\nSize: 5000\n\n"
    b"Package: unrelated\nInstalled-Size: 1\nSize: 1\n"))

# media
w("base/media/alpine/shots/editor-1_752.png", SHOT)
w("base/media/alpine/shots/editor-1_1248.png", png(9, 9, 9, 40, 30))
w("base/media/alpine/org/test/Editor/abc/icons/128x128/e.png", ED_ICON)
w("base/media/debian/shots/ff-1_752.png", png(50, 50, 120, 20, 10))
print("fixtures in", ROOT)
