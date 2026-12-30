# ktest: Kurono tests from a frozen start

    $HOME/kw/fast/ktest                       all tests, the clone ktest lives in
    $HOME/kw/fast/ktest terminal files -k NAME  some tests, on $HOME/kw/wt/NAME (needs `make iso pack` there)
    $HOME/kw/fast/ktest hunt player_next -n 100  one test over and over, bad machines kept
    $HOME/kw/fast/ktest --changed [BASE] -k NAME  only what the changes since BASE (default HEAD) can touch
    $HOME/kw/fast/ktest list
    $HOME/kw/fast/ktest open $HOME/kw/fast/bad/DIR   run a kept bad machine again, as often as wanted
    -j N   at most N machines at once, without watching load and memory

Run as root in WSL Debian. A result is ok, BAD or NOT RUN. NOT RUN is never counted as ok.
A BAD run is frozen itself into $HOME/kw/fast/bad/ with screen.png, serial.log and its disk.

## How a run goes (sched.py)

1. States are frozen side by side, each test starts as soon as its own state is there, longest first.
   How many machines run comes from the cores (`KTEST_CORES_SHARE`, 0.8), the load measured
   right then (`KTEST_BUSY`, 0.75) and free memory (`KTEST_SPARE_GB`, 1.5).
2. Then the tests that judge speed or timing, at most two at once with nothing else running. A test module
   says so with `ALONE = True` (or a set of names), `SOLO = True` keeps even the other timing test away.
3. Then every test that was not ok, once more and alone. One that passes then is `LOAD` ("only under load"):
   counted ok, listed at the end. A panic is never forgiven. A test that is `LOAD` often belongs in `ALONE`.

Results print as they come, with the count; the full table is in `$KTEST_HOME/summary-*.txt`. Times of the
last run are in `$KTEST_HOME/times.json` (first run of a PC: `times.json` beside ktest) and give the order.
`--changed` (changed.py) picks all tests whenever it is not sure, and says what it left out.
The hot swap tests need `KTEST_QX='-global hpet.msi=on'`.

## The freeze recipe (klib.py `freeze` and `restore`)

1. One disk per build: a qcow2 overlay on $HOME/kw/gold/laptop.img (only read), with the clone's EFI, boot
   and pack files put in (only changed ones) through qemu-nbd.
2. One frozen state per entry in states.py: boot it with guest ram in a file (`memory-backend-file,share=on`),
   wait for the state's `setup`, `stop`, migrate to a file with `x-ignore-shared` (8 MB, the ram stays
   in its file). Kept under cache/<build hash>/<state>-<hash of its definition>/.
3. A test restores it: the same ram file with `share=off` (copy on write, about 100 MB private per
   machine), a new overlay on the state's disk, `-incoming defer`, `migrate-incoming`, `cont`. About 0.1 s.

The build hash covers the EFI image, the pack files, the gold disk, the QEMU binary and KTEST_MEM /
KTEST_SMP (default 2G and 4), so a changed kernel freezes new states by itself. See "Disk use".

## The test QEMU

`qemu/build.sh` builds it into $HOME/kw/qemu-fast (from 10.0.13 source). `qemu/qemu_patch.py` adds:
- a vmstate for the nvme device (stock QEMU refuses to migrate it). Refuses a command in flight.
- a 1024 entry usb keyboard queue. Stock holds 16 and drops keys without a word when the guest
  does not read for about 0.2 s, which looked like lost typing in Kurono.

## Adding a test

A file tests/t_NAME.py: `STATE` (a key of states.py, or None for a host program), `BUDGET` seconds and
`def test(t)`; or `TESTS = {name: function}`. `t.m` is the machine (klib.Machine): `type`, `key`, `click`,
`scroll`, `wait`/`expect` (serial log), `region`/`changed` (pixels), `t.cold()` (hard kill, start again
from its disk). In the `term` state `k CMD` in the shell sends the output to the serial log, lines marked @@.
Raise klib.Bad for a wrong result, klib.NotRun when it could not be judged.

## Page titles in the serial log

`[wl] title ...` is printed only with `kurono.fftrace=1` (a page title is private, so a normal boot keeps it
out of the log). Without the flag a wait for it never matches. Every Firefox state here sets it; a new one must too.
`fftrace` also makes Firefox log much more and run slower: for speed numbers measure pixels, not titles.

## Disk use

C: holds all of this, so every run limits it: the newest two builds' states, 5 bad runs, 5 GB in all
(`KTEST_DISK_GB`), `run/` leftovers of ended processes removed, zero pages of ram files punched out.
A build that a running ktest uses is never removed (shared lock on `cache/<build>/.use`).

## Publishing

$HOME/kw/fast/ktest is a finished copy (rel-HASH). Work in the clone and run `tools/ktest/ktest` from it;
`tools/ktest/ktest publish -k CLONE` runs every test and, with no BAD one, moves the link in one step.
The relay must write nothing but the server's bytes to stdout or stderr: slirp gives both to the guest.

## Inside Kurono (`kwork test`)

The same test files run on Kurono itself, against the test guest of the workshop (docs/workshop/DESIGN.md):

- `kwork_ktest.py` takes the place of `ktest`, `kmachine.py` gives the tests a `klib.Machine` that talks to the guest
  through `/dev/kshell` instead of QMP. A test needs no change as long as it uses `t.m` and `input-send-event`.
- There is no frozen start there. One guest is started per state and shared by the tests of that state; a test that
  fails runs once more in a fresh guest before it counts.
- What the guest has not got is said as NOT RUN with the reason: Firefox and network, folders on the test disk, an ext4
  partition, a sound card, host programs with sanitizers.
- Time limits are stretched by how slow the guest starts (at most 8 times). A limit that proves speed is only
  worth something on real hardware.

## The soak (torture test)

`tools/ktest/soak.py --seed N --actions M` packs hours of ordinary use into minutes, back to
back in an order the seed fixes: terminals, apps (editor, files, settings, media player, clock,
camera, store, task manager), Firefox with `--ff`, the Claude stand-in (`soakw agent`), spawns,
git, devkit gcc compiles, snapping, alt-tab, full screen, clipboard copy/paste, big files with
checksums, network cut and restore, screen off and on, a kernel swap, a hard power cut and a new
start with file checks, and near-edge hogs (memory, sockets, processes, fds, mappings, disk).
It ends with the share of an hour of real laptop use that the run covers (rates from a real
laptop's log: 3300 program starts, 3220 forks, 155 Claude starts, 23 windows, 310 saves per
hour) and growth per 100 actions (heap, page tables, frames, processes, handles). It fails on
panics, `[usrflt]`, `[mmlk]`, `[pmm] refused`, stalls, lost typed input, sound gaps, bad file
checksums and any line in `WRONG`.

Environment: `KTEST_HOME` (default `$HOME/kw/fast`), `KTEST_WEBPORT`, `KTEST_SMP`, `KTEST_MEM`, `KTEST_DEVKIT` (DEVKIT.TAR for the
compile actions; `--devkit` also takes it). `--flags` adds boot flags; `--without net,media,firefox` leaves out real-time actions for
the warp clock; `--only` runs just those actions; `--shuffle 0` stops the host from taking cpus away. `--suite-wait S` (default 0: no pause)
is how long a running full suite pauses the soak.

CPU/Linux near the edge: `kurono.stress.race=SEED` adds small seeded delays around locks, wakes, free and TLB shootdowns and lets
program threads change cpus; `kurono.stress.warp=MS` (QEMU only, scheduler v2 with TSC) jumps all clocks to the next timer when every
cpu is idle and no nvme command is in flight (off for network, sound and Firefox actions); `kurono.stress.uptime=SECS` starts the
clock at an age (weeks, near the 32-bit ms wrap); `kurono.stress.free=MB` / `kurono.stress.low=MB` take ram away (or leave so
much below 4 GB); `kurono.stress.after=SECS` delays them.

`soakw timers` checks sleeps, polls and timerfds from inside the guest; `soakw hog` holds a resource until killed.
