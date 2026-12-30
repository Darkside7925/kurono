#!/usr/bin/env python3
"""mkpage.py INDEX_JSON OUT_HTML - a plain public page listing the repository (what `kpkg search` shows).

It is generated from the same index.json the clients verify, so it can never list something the repository does
not have. It is meant for https://kurono.satorut.com/packages/ (as index.html next to index.json); publish.sh copies
it there only with --page. No scripts, no external requests.
"""
import html, json, sys

idx = json.load(open(sys.argv[1]))
rows = []
for p in sorted(idx["packages"], key=lambda p: p["name"]):
    mb = p["size"] / 1048576.0
    size = "%.1f MB" % mb if mb >= 1 else "%d KB" % ((p["size"] + 1023) // 1024)
    src = p.get("source", "")
    src_cell = '<a href="%s">source</a>' % html.escape(src.split(" ")[0]) if src.startswith("http") else ""
    deps = ", ".join(p.get("deps", [])) or "-"
    rows.append(
        "<tr><td><b>%s</b><br><code>kpkg install %s</code></td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td></tr>"
        % (html.escape(p["name"]), html.escape(p["name"]), html.escape(p["version"]), html.escape(p["description"]),
           size, html.escape(p["license"]), html.escape(deps), src_cell))

page = """<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Kurono packages</title>
<style>
:root{color-scheme:light dark;--bg:#fff;--fg:#1c1c1e;--mut:#6b6b70;--line:#e3e3e6;--code:#f2f2f5}
@media (prefers-color-scheme:dark){:root{--bg:#141416;--fg:#ececf0;--mut:#9a9aa2;--line:#2a2a2f;--code:#202024}}
body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.5 system-ui,sans-serif}
main{max-width:1000px;margin:0 auto;padding:32px 16px}
h1{font-size:26px;margin:0 0 4px}p{color:var(--mut);margin:4px 0 20px}
table{border-collapse:collapse;width:100%%}th,td{text-align:left;padding:10px 8px;border-bottom:1px solid var(--line);vertical-align:top}
th{font-size:12px;text-transform:uppercase;letter-spacing:.04em;color:var(--mut)}
code{background:var(--code);padding:1px 5px;border-radius:4px;font-size:12px}
a{color:inherit}.wrap{overflow-x:auto}
</style></head><body><main>
<h1>Kurono packages</h1>
<p>The package repository of Kurono. Install from the Kurono shell with <code>kpkg install &lt;name&gt;</code>
or from Settings &rarr; Apps. The package list is signed (ed25519) and every download is checked against it before it
is unpacked, so a mirror or a network in between cannot change what you get. Index serial %(serial)s,
%(count)d packages. <a href="index.json">index.json</a> &middot; <a href="index.json.sig">signature</a></p>
<div class="wrap"><table>
<tr><th>Package</th><th>Version</th><th>What it is</th><th>Download</th><th>License</th><th>Needs</th><th></th></tr>
%(rows)s
</table></div>
<p style="margin-top:24px">Free software packages are shipped with their license notice, and the source or its address is linked above.
Questions about a package: ask the Kurono author.</p>
</main></body></html>
""" % {"serial": idx["serial"], "count": len(idx["packages"]), "rows": "\n".join(rows)}
open(sys.argv[2], "w").write(page)
