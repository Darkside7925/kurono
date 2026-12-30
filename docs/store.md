# The Store

One place to get, update and remove apps on Kurono: Kurono's own kpkg packages
and the Linux apps of Alpine's catalog, each one tried on Kurono before it
installs. The design is `kw/store-design/FINAL/DESIGN.md`.

## Where an app comes from, where it runs

| shown as | what it is | where its files are |
| --- | --- | --- |
| Built in | Kurono's own apps (Files, Terminal, Clock, ...) | the kernel image / pack files |
| Runs on Kurono (Kurono package) | a kpkg package from the signed repository (`tools/kpkg/README.md`) | `/apps/<name>` |
| Runs on Kurono (Alpine app) | an Alpine package that passed its trial | `/apps/alpine/root` |
| Runs in Linux | an Alpine (or Debian) package installed in the Linux guest | the guest's disk |
| On your Linux | an app of the Linux install found on this disk (My Linux) | read-only, never changed |

Apps are keyed by their AppStream component id. An app installed in any of
these places shows as installed and is never offered twice.

## Installing an Alpine app

`StoreNative::Install` (`src/store/store_native.cpp`), on the `store` worker:

1. **Index.** `APKINDEX.tar.gz` of `main` and `community` (v3.23), once per
   boot, the cached copy when offline. `kapk` checks Alpine's RSA signature.
2. **Resolve.** `kapk resolve` computes the closure of the package's `D:`
   dependencies through `p:` provides. What Kurono already supplies is skipped
   (musl, busybox, alpine-baselayout, alpine-keys, apk-tools, ca-certificates).
3. **Space.** The sum of the fresh packages' installed sizes against the real
   free space (`StoreStorage::FreeBytes`: the KURONO.KFS free blocks and free RAM
   less 256 MB; KVFS is RAM persisted to KURONO.KFS). Never a fixed cap.
4. **Download and check.** `kfetch` from `dl-cdn.alpinelinux.org`; `kapk unpack`
   checks each `.apk` against the signed index (control sha1, data sha256),
   refuses unsafe paths and writes the files into a trial layer
   (`/apps/alpine/trial/tNNNNN`). Packages already installed are linked in.
5. **Triggers.** glib-compile-schemas, gdk-pixbuf-query-loaders,
   gtk-query-immodules-3.0, update-mime-database, fc-cache, in their own sealed
   profile so their faults never count against the app.
6. **Trial.** The app runs sealed (below) for up to 20 s. It passes when its
   window comes up and stays 10 s with no crash; it fails on a fault, an exit
   before a window, or no window in 20 s (missing syscalls are named in the
   reason). Console apps: see the rule below.
7. **Install.** On a pass the trial's files move into `/apps/alpine/root`, the
   triggers run there, and the app record (`apps/<id>.app`) and its package
   closure (`apps/<id>.pkgs`) are written. On a fail nothing is kept and the
   app is installed in the Linux guest instead (`StoreVm::Install`), started
   first if it is off, and added to the dock.

The verdict is remembered per app and version on this computer only
(`/apps/alpine/verdicts`); nothing is shared. The user can switch either way:
"On Kurono" runs the trial again (it stays in Linux if it still fails), "Use
Kurono anyway" installs without the trial, "In Linux" moves it. Kurono packages
skip the trial.

**Console apps** (AppStream `console-application`, or no desktop entry) have no
window to wait for: the app runs once with `--version` (then `--help`), sealed,
for 5 s. Exit 0 or any output, and no crash, means it runs on Kurono and opens
in Kurono's Terminal; otherwise Linux. They are listed in search and categories,
never on Discover.

## The app sandbox

`src/store/app_sandbox.*`. A process carries an app profile id
(`g_proc_appprof`, inherited over fork, clone and exec). The profile changes
how `LinuxSyscall::ResolvePath` (and ld-kurono's absolute library names) see
the file system, before the normal Linux path table:

- **Layers.** `/usr /lib /lib64 /etc /bin /sbin /opt /var/lib`: the first
  layer that has the file wins (the Alpine root for installed apps, the trial
  directory in a trial), else the normal Kurono path. A new file whose name no
  layer and no system path has is made in the top layer when its directory is
  there (caches, configs next to the package files).
- **Sealed** (trials only): `/home/user` is a throwaway home inside the trial
  directory; every other `/home`, `/apps`, `/linux` and `/boot` path does not
  exist. The app cannot see the user's files.
- **Evidence.** The compositor notes the first window of a profile
  (`[appsb] profile N window after_ms=`), the fault dump notes a fault, the
  ENOSYS trace notes missing syscalls.

A trial or app is ended by SIGKILL to its thread-group leaders.

## Layout

```
/apps/alpine/root/            installed Alpine files (the shared layer)
/apps/alpine/db/installed     package name, version, Q1, size per line
/apps/alpine/db/lists/<pkg>   the files of each package
/apps/alpine/apps/<id>.app    app record; <id>.pkgs its package closure
/apps/alpine/verdicts         id version verdict window_ms reason
/apps/alpine/cache/           indexes and downloads
/apps/alpine/trial/tNNNNN/    a trial (removed after it)
```

Removing an app deletes the packages of its closure that no other app's
closure holds.

## The UI

`src/apps/store.cpp`, a kui app (in-kernel build; `kos app launch store`, the
dock, Settings > Apps > Open Store). It talks only to `src/store/store_api.h`,
which never blocks: every job runs on the `store` worker
(`src/store/store_service.cpp`), one at a time, and the UI polls its progress.

## Updates

The `store` worker checks a minute after boot and then every 6 hours. The Updates page has Check now. Native apps: the newest APKINDEX is fetched, and one `kapk resolve` over every native app's package gives the index's versions (`StoreNative::CheckUpdates`). An update is an install of the new version, trial again included, so an update that stops working on Kurono goes to Linux. Linux apps: `StoreVm::CheckUpdates` asks the guest through its own service, and only while the guest runs (the check never starts it). Kurono packages: the kpkg daemon.

## Boot flags

| flag | effect |
| --- | --- |
| `kurono.storetest=nativecli[:pkg]` | the same for a console app (default jq): the console rule instead of a window |
| `kurono.storetest=native[:pkg]` | boot test of the native path: install `pkg` (default foot) with its trial, launch it, check for updates (none, then a pretend old version is found and updated), remove it; `[storetest] native PASS` / `FAIL why` |
| `kurono.storetest=catalog` / `=catreal` | catalog self test against a local fixture mirror (`tools/store/test/run_test.sh`) / against the real servers |
| `kurono.storetest=inst\|installed\|vm` | installed-app recognition unit checks / the guest install round trip (`kurono.storetest.pkg=` names the package) |
| `kurono.storetest=all` | every Store test above |
| `kurono.store.mirror=http://10.0.2.2:PORT` | the catalog from a test mirror instead of the official servers |
| `kurono.store.alpine=vX.Y` | the Alpine branch of the catalog (default v3.23) |
| `kurono.store.sandbox=0` | no layer overlay in path resolution (the sealed view stays); for comparing a failure with and without it |
| `kurono.kuitest=store` | the toolkit test card: display face, gradients, rounded images, png/jpeg decode and cache |

## What runs on Kurono today

19 apps run natively. The blockers, by the apps they stop: Qt 6 on Wayland null-derefs in `libQt6WaylandClient` (3), X11-only or no Wayland plugin in the closure (3), two kernel SMAP panics (fixed), missing `shmget`/`mknod` (2), the session bus auth handshake (1 dies, 8+ degraded), and one each: AVX2 `#UD` in babl (gimp; the trial catches it and sends gimp to Linux), Alpine's gdk-pixbuf 2.44 without loaders (inkscape), .NET Adw init, vlc, mpv.

## Tests

- `kurono.storetest=native:foot` in QEMU (KVM, user-mode net, the real Alpine mirror): resolve 28 packages, trial window after 1.1 s, installed natively, launched (window), removed (28 packages).
- The UI driven by keys in QEMU (type `foot`, Enter, Enter): the catalog refresh took 22.4 s (708 Alpine apps, 696 icons), the trial window came up after 0.38 s, foot installed natively. Screenshots were saved while it ran.
- `kurono.storetest=nativecli:jq`: the console rule (`jq --version`, exit 0), installed natively, update found and applied.
- gimp from the UI: the trial saw the `#UD` in `avx2-int8.so` within 0.25 s (faults=1), so it went to Linux. On a disk without a Linux guest the app page says "It crashed during its trial. Linux isn't set up on this computer, so it couldn't go there."
- Host test of kapk resolve/unpack against the real v3.23 mirror: the `host_kapk_test.sh` script (mpv 164 packages, gimp 164, mousepad 89, foot 28; a wrong Q1 is refused).
