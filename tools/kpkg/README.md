# kpkg: the Kurono package repository

`tools/kpkg/` builds, signs and publishes the packages that `kpkg` (the Kurono package manager,
`src/packages/pkgmgr.cpp` + `kpkg_repo.cpp`) installs from `https://kurono.satorut.com/packages/`.

## Repository format v3

Everything lives under `/packages/` on the server:

| file | what |
| --- | --- |
| `index.json` | the package list, JSON, `"version": 3`, one package per line |
| `index.json.sig` | `kpkg-sig-1 <keyid> <128 hex>`: ed25519 over the exact bytes of `index.json` |
| `pool/<name>/<name>-<version>.tar` | a package payload: a plain ustar archive |
| anything else | untouched (`firefox/`, `debian/`, `compat/` keep serving the old flows) |

Each index entry:

```
name version description category license source   text (ASCII, no quotes or backslashes)
size sha256 url                                     the payload: byte size, sha-256, a path under /packages/
chunk chunks[]                                      payloads over 4 MiB: chunk size (4194304) + sha-256 of each chunk
deps[]                                              package names that are installed first
min_kurono                                          this client level or lower (KR_LEVEL in kpkg_repo.h, 1 today)
installs[]                                          the absolute paths the package owns; remove deletes exactly these
root strip                                          where the archive unpacks ("/" or "/apps/firefox") and how many
                                                    leading path components of each archive entry are dropped
post                                                optional built-in post-install step ("firefox")
unpacked                                            bytes after unpacking (informational)
```

Old v2 clients keep listing packages from `index.json` (a superset of the fields they read) and cannot install them.

### Trust

* The ed25519 public key is compiled into the kernel (`KR_KEYS` in `src/packages/kpkg_repo.cpp`). The client verifies
  `index.json` against it before parsing a byte of it. A failed signature, an index whose serial is lower than the
  highest one this machine has accepted (rollback), or a malformed index is refused, and the previous verified index
  stays in use. There is no fallback to the old unsigned list or installer (only `kurono.kpkg.legacy=1`, a test flag).
* The signed index carries the sha-256 of every 4 MiB chunk of a payload. Each chunk is checked before its bytes are
  unpacked, so a tampered payload never reaches the file tree, and a big package unpacks while it streams: no whole
  archive buffer, no 16 MB limit. The transport (https through `kfetch` with a verified certificate, first via DNS then
  straight to the origin address kurono.satorut.com, plain http last) therefore only matters for privacy.
* A package may only write under the `installs` paths the signed index lists; no entry may go through a symlink;
  paths such as `/system/bin` or kpkg's own state are refused as install paths.
* Resume: an install that was stopped (Ctrl+C, a dropped connection that exhausted the retries, the daemon stopped)
  continues at the last finished file, or inside a file that was part way. The state is kept in the RAM tree
  (`/var/lib/kpkg/partial/`), so it survives anything but a reboot.
* Firefox is also compiled into the kernel (`src/packages/kpkg_builtin.inc`, made by `mkbuiltin.py` from the firefox
  package metadata: url, size, per chunk sha-256). The first-launch install uses the `FIREFOX.TAR` root file on the
  KURONO partition if there is one, else the index entry, else this built-in table, so it is chunk-verified and
  resumable even before the server has a signed index. The old plain-http stream is only reachable with
  `kurono.kpkg.legacy=1`. Regenerate the table whenever the firefox recipe points at a new tar.

### Signing key

The private key is `$HOME/kpkg-signing/kpkg-ed25519.pem` (mode 600, directory 700), outside every repository.
It is never printed, copied or committed. The public half is `kpkg-ed25519.pub.hex` next to it and in
`kpkg_repo.cpp`. `kpkg-TEST-ed25519.pem` in the same directory signs the local test mirror only; the kernel trusts it
only when `kurono.kpkg.repo=` points at a mirror. To rotate: add the new public key to `KR_KEYS`, ship a kernel, then
sign with the new key.

## Known problem outside kpkg

A kernel-thread download occasionally delivers a corrupted 4 MiB range (about 1 chunk in 60 in QEMU/KVM; the
chunk hash catches it and the chunk is fetched again, `[kpkg] chunk checksum MISMATCH, retrying`). The old
long-connection Firefox stream had no such check and ended with a bad tar. Suspect: the tcp receive ring is filled by
`E1000::Poll` on one cpu while another cpu's `TCPStack::Recv` drains it, with no lock between them (ring-3 callers
are serialised by kls). `E1000::Poll` itself is a try-lock now (see CLAUDE.md); the rx ring race is not fixed.

## Build

```
tools/kpkg/kpkg_build.py [--only git,bash]      # recipes/*.json -> $KPKG_OUT/pool + meta (default kw/imggen/tmp/kpkg/out)
tools/kpkg/kpkg_index.py --out $KPKG_OUT --key $HOME/kpkg-signing/kpkg-ed25519.pem
```

Archives are reproducible (sorted members, fixed mtime `KPKG_EPOCH`, uid/gid 0, plain ustar, hard links stored as
files): building twice gives identical sha-256. `firefox` wraps the tar that is already on the server
(`/packages/firefox/firefox-140.11.0esr-full2.tar`): it is hashed, not copied or re-uploaded. To build the index you
need a local copy once: `curl -o $KPKG_OUT/../firefox-140.11.0esr-full2.tar https://kurono.satorut.com/packages/firefox/...`
(the recipe checks its sha-256, `2cb67f...`).

Packages today: git (with git-remote-http), bash, curl, ffmpeg, devkit
(gcc 14.3 toolchain, 220 MB), lkl-tools (cptofs/cpfromfs), firefox. Each recipe records its
license. GPL ones carry `usr/share/doc/<name>/NOTICE` in the payload with the license and the
source address, and the index entry has a `source` URL. Nothing else is packaged yet.
`python` is missing because `KPYTHON.ELF` is a 10 KB stub, not an interpreter.

The old index held zlib 1.3.0, openssl 3.2.0 and python 3.12.0 (10-20 KB dummy .kpkg
files), and a Debian-style Packages list (kurono-core, kurono-shell, kurono-net, 32-byte
payloads). They are not in v3. `publish.sh --prune-old` moves them to `old-<date>/` on the
server. The `debian` entry is also gone from v3: the Debian and Alpine guests come from the
Linux download job in the setup, and `/packages/debian/manifest.json` and `compat/` are left
alone.

## Publish

```
tools/kpkg/publish.sh [--dest DEST] [--dry-run] [--page] [--prune-old]
```

builds, signs, verifies the signature again, then uploads payloads (never overwriting an
existing file), then `index.json.sig.new` / `index.json.new`, then moves both into place after
copying the old ones to `*.bak.<date>`.
`DEST` is a local directory (a test mirror, or the default stage directory) or
`user@host:/path`. A remote DEST needs `KPKG_DEPLOY_CONFIRM=owner-approved` in the environment.
Deploying to kurono.satorut.com needs that explicit confirmation. `--page` adds the public
listing `index.html` (`mkpage.py`, generated from the index, no scripts).

## Tests

`tools/kpkg/test/run_test.sh` builds a signed test repository (`mktestrepo.py`), serves it with `mirror.py` (Range,
fault injection) and boots the kernel in QEMU/KVM with `kurono.kpkgtest=all kurono.kpkg.repo=10.0.2.2:8099
kurono.kpkg.key=<test key>`. 35 checks: ed25519/sha-512 known answers, sync, install/run/remove git, update (and the
old version's stale files go), a tampered index, a rollback, a tampered package, a symlink escape, an index claiming
`/system/bin`, a 45 MiB package that is stopped after 5 chunks and resumed inside a file, a connection dropped
mid-chunk, dependencies, installed records re-read from disk. Boot flags: `kurono.kpkg.repo=IP:PORT`,
`kurono.kpkg.key=<64 hex>`, `kurono.kpkg.killafter=N`, `kurono.kpkg.legacy=1`, `kurono.kpkgtest=all`.
