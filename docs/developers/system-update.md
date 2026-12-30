# System updates

One click in Settings brings a signed set: the kernel, the EFI loader that hands it over,
and the pack files that belong to it. They change together or not at all.

## What a set holds

`system/update.txt` on the repository, with `system/update.txt.sig` next to it (ed25519, the
same key and the same signature line as the kpkg index, `tools/kpkg`; a `kurono.kpkg.key` boot
key counts only together with a `kurono.kpkg.repo` test server).

    KUPDATE 1
    serial 7
    version 2026.12.24
    file KURONO.EFI 48123904 <sha256>
    file GIT.ELF 4320008 <sha256>

`KURONO.EFI` (loader with the kernel inside) is required, the rest are pack files by their
8.3 name. The payloads are at `system/<serial>/<NAME>`. Every file is checked against its
sha-256 before anything can start it, and read back from the disk after it was written.

## Where old and new live

All in the root of the KURONO partition. There are three sets:

| set | loader and kernel | pack files |
| --- | --- | --- |
| 0, as installed | `EFI/BOOT/BOOTX64.EFI` (embedded) | `GIT.ELF`, `CURL.ELF` ... |
| 1 | `KSLOTA.EFI` | `GIT.EL1`, `CURL.EL1` ... (third letter of the extension replaced) |
| 2 | `KSLOTB.EFI` | `GIT.EL2` ... |

The kernel knows its set from `kurono.boot.slot` and asks for a pack file by its plain name:
DiskLog tries the set's name first. Nothing is renamed or overwritten in the set that runs.
An update goes into the slot that is not the default; if that slot is the "previous version",
KBOOT.CFG forgets it first, so a power cut never leaves a pointer to half a set.
`KSET1.TXT` / `KSET2.TXT` keep the signed manifest of a set, `KUPSER.TXT` the highest serial
ever staged. The first-stage loader (`BOOTX64.EFI`) is never written.

## Order of writes

1. download and check the manifest (signature, format, serial); refuse, nothing written
2. remove the staged files of an earlier try (`KSLOTN.EFI`, `*.xx3`)
3. write every file under its staged name (download, or copy from the running set when the
   hash is the same), read each back and hash it. a failure ends here: the previous version
   is still complete. this needs room for one more set
4. KBOOT.CFG: if `previous` names the target slot it becomes the set as installed (which is
   never overwritten), and a `trial` naming it is dropped
5. remove the old files of the target set, rename the staged ones into place
6. write `KSETn.TXT` and `KUPSER.TXT`
7. KBOOT.CFG: `trial = KSLOTx.EFI`, one try

Step 7 (`trial = KSLOTx.EFI`, one try) is the only switch, one 512 byte sector. A power cut anywhere before it leaves the
running set as the one that starts; the next try removes the leftovers.

## When the new one counts as good

The loader starts the trial once. 60 s after the desktop came up the boot watch makes it
the default and the running one `previous` (BootCfg::ConfirmDesktop).

## How it goes back

By itself: a trial that never reaches the desktop (panic, hang: the watch restarts after
180 s) is dropped by the loader on the next start, and the old default runs.
By hand: "Go back" in Settings swaps `previous` and the default and restarts. Both sets stay
complete, so it can be undone.

## Restarts by the user

Two starts in a row that never reach the desktop open Recovery. A restart or shutdown the
user asked for (PowerManager, the sign-in screen, the update page) is not one of them, even
in the first minute; a trial restarted from its desktop keeps its try.

## Why an older one is refused

A signed set stays signed forever, so whoever controls the server or the network could offer
a release with a known hole again. A set whose serial is below `KUPSER.TXT`, or not above the
serial of the running set, is refused. Going back with the button is the user's own choice
and needs no download.
