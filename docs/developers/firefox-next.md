# Firefox 153 ESR on Kurono

153 ESR is the default when `FFNEXT.TAR` is on the KURONO partition. 140 ESR (`FIREFOX.TAR`)
stays there as the way back. Without `FFNEXT.TAR`, or with a cut-short copy, 140 starts.

Why: Discord encrypts every call (DAVE) and names Firefox 142 as the oldest one that can do it. Before 142 a
receiver that got video before its worker was ready locked itself up inside Firefox
(https://discord.com/blog/bringing-dave-to-all-discord-platforms).

## Going back and forth

    firefox use 140      # kcmd firefox use 140 in a Linux shell
    firefox use 153

It holds from the next start of Firefox on (ui.conf `firefox.next`). `kurono.firefox=esr` / `=next` do the same for one
boot. The package is unpacked again at a change, so that start takes a few seconds longer.

Each has its own profile. 140 keeps `kurono.default`. The first start of 153 copies it to
`kurono.ff153` (logins, bookmarks, cookies, site data) and leaves the original alone. That
is the backup, and what 140 opens after going back. What was added in 153 is not in 140.
The copy is made as `kurono.ff153.new` and renamed when complete. If it does not fit, 140
starts instead. Log: `[fftl] profile carried over from ... files= kb= ms=`. To make the
copy again, delete `~/.mozilla/firefox/kurono.ff153` while Firefox is closed.

## Build the package

    MUSL=build/pack/MUSLLIBC.SO bash tools/media-av/mkffnext.sh FIREFOX_ESR22.TAR \
      firefox-esr-153.9.0-r0.apk FFNEXT.TAR LIB_DIRS...

Everything new in it is an unchanged file from Alpine edge, x86_64: firefox-esr 153.9.0-r0, libvpx 1.17.0-r0 (BSD-3-Clause),
icu-libs 78.3-r0 (Unicode-3.0), scudo-malloc 23.1.8-r0 (Apache-2.0 with the LLVM exception). Check each apk's signature
with the keys in `src/userprogs/kapk_keys.h` first. LIB_DIRS are the unpacked `usr/lib` folders of the last three.

## When no window opens

Alpine links Firefox 153 with scudo as its malloc, built with `SCUDO_CAN_USE_PRIMARY64=0`. That allocator works in blocks of
512 KB, and each time it gives memory back it makes a table with an entry for every 512 KB between its lowest
and its highest block, then walks all of them under a lock (`primary32.h`, `releaseToOSMaybe`; `release.h`, `RegionPageMap`).

Kurono placed a map without an address right behind the last one, and a map with a far hint counted as the last one.
Firefox's JavaScript engine asks for memory at random addresses, so from its first hint on every map landed up to
94 TB away from the ones before. The table then has 178 million entries: 2.7 GB at one bit per page, twice and four times that for
smaller sizes, exactly the sizes in the log. The walk took seconds, with the size class locked.

On Linux a hint moves nobody else's maps: the same package there never made a map above 1 MB for this in a minute.
`mm_stands_alone` in `src/linux/ls_mm.cpp` does the same now. `kurono.mm.hintdrag=1` brings the old placing back,
and with it the 2.7 GB and no window. Test: ktest `hintmap`.

## Tests

`KTEST_MEM=6G KTEST_FFNEXT=path tools/ktest/ktest ffnext dave rtc rtcnext ffprof firefox_video tonegaps -k CLONE`.
With the package there, every Firefox test runs on it; `KTEST_FF140=1` runs them on 140. `dave` is a call both ways with
a cipher per frame, keys that change and one that comes late. `ffprof` takes a made-up profile from 140 to 153 and back.

## Known

- 153 shows "The security sandbox is disabled". That is true for 140 as well, which does not
  say so: Kurono starts Firefox with `MOZ_DISABLE_CONTENT_SANDBOX=1`.
- 153 ignores `MOZ_FORCE_DISABLE_E10S=1`: pages run in processes of their own ("Web Content"),
  while 140 keeps them all in one.
- 151 stopped at its start with a null write. This has not been looked into yet.
