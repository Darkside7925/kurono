# Kernel hot swap: how, and why this way

a freshly built Kurono takes over from the running one without going through the firmware.
If it does not prove itself, the old one comes back by itself. It was tried in QEMU, and
the numbers are at the end.

## The way taken

**A direct jump, with a small keeper in reserved memory as the referee. The layer below (src/hyper) comes second.**

| way | for | against |
| --- | --- | --- |
| jump, old kernel frozen in memory, watchdog resumes it | programs would survive a failed try | every device must be put back exactly as it was, all memory is split in two, and the frozen kernel remembers a disk the new one may have changed |
| **jump, old kernel kept as a clean image, and started again when needed** | one mechanism for both directions, no state to repair, works with any memory size | programs are closed. They are closed in version 1 anyway |
| the layer below as referee | also catches a triple fault, which otherwise means the firmware | no test guest while it is on, never ran on real hardware, no answer for two kernels yet |

So "the old kernel comes back" means: the very same kernel starts fresh from a copy that lay untouched in memory, and
finds the disk as it left it. The session file then brings windows and terminal back, in the new kernel or in the old one.

**The keeper** (`src/hotswap/`) is a program of its own, linked apart like the hypervisor: position independent, own page
table, stack and GDT, no call into Kurono. It lives with two kernel images in memory that the memory map calls reserved.
It comes from the *old* kernel, so a broken new one cannot break it. It knows one thing: put image N in place and start it.

1. stop the other cpus (INIT; they wait for the start the new kernel sends anyway), silence IOAPIC, 8259, own APIC
2. take the bus from every PCI function except bridges, wait 100 ms, function level reset where a card has one; VT-d off
3. check the image's checksum, copy it to its load address, empty the rest, write a multiboot2 block, jump to
   `_start_efi64`, the entry the EFI loader uses

It must run on the boot cpu, because INIT there resets the PC. Any other cpu calls it with an NMI to the boot cpu.

**What is handed over**: the first start's multiboot2 block, kept from the first instruction on (memory map, ACPI, EFI
tables, command line), with the keeper's memory marked reserved, the framebuffer as it is *now*, and
`kurono.hot=ADDRESS`. **The old image** is not read from the disk, where it may have been replaced: code and constants
never change while running, and `.data` is copied before the first C code runs (as src/hyper does it).

## The order of a swap

1. `kwork swap` (`kos swap kernel FILE`): the file is checked (ELF, load addresses, size,
   hot swap stamp). Refused: a screen that is not a plain framebuffer, not enough memory in
   one piece, hypervisor on, a kernel that failed before and was not changed.
2. With the question on, the user is asked. Then a notice with **Stop** and a few seconds
   to use it.
3. The session is written down, programs close, files are saved, ext4 is unmounted clean,
   driver containers stop. This is the normal restart up to the reset, with no film in
   between: the last picture stays on screen.
4. e1000, USB, AHCI and NVMe are shut down as for sleep. Watchdogs are started. The keeper
   jumps.
5. The new kernel is **on trial**. It proves itself, or the keeper starts the old one.

## Without a question

setting `workshop.swap_ask` (on for everybody, off on the developer's own machine) makes
the question come up. It only counts for a command that Claude Code started. Anybody else
still needs the administrator's yes. Then the machine itself is careful:

- The kernel must have run in the test window since the PC started, 20 s with its desktop up, and not have died there.
- **It waits** while a program uses the microphone, the screen is shared, a program fills the screen, a guest, an install, a file copy, a
  backup or a download runs, an editor holds unsaved text, a command runs in a terminal, or another program's window is open
  (nobody can ask it; Firefox alone is closed after ten minutes without anybody). And until nobody has typed or moved the
  mouse for a minute. After twelve hours it gives up.
- `kwork swap hold [reason] [3h]` and `release`: survives restarts and swaps. Held means refused, with the reason.
- After two failures in a row Claude may not swap until `release`.
- A locked screen is locked again before anything of the desktop shows, a dark one goes dark again (it lights up in between).
- Every swap leaves a line, `kwork swap list` and the Workshop window: when, what changed, how long, or why it came back.

## The trial: 20 seconds

| proof | how |
| --- | --- |
| screen | the desktop has drawn new frames, and what stands in the real framebuffer is what was drawn, and not one colour |
| keyboard | every keyboard and pointer the old kernel had was found again: the PS/2 keyboard answered its start command, the USB ones their questions while they were set up, and their reports are asked for |
| disk | 64 blocks, whose checksums the old kernel left behind, read back; one block of a scratch file written and read back |
| processors | as many as before, and every one still ticks |

**The disk during the trial.** The new kernel mounts everything as always, but writes do not reach the disk: they go to a
list in memory, in order, and reads look there first. After the proof the list is written in that order, flushes
included, so a power cut in there is an ordinary power cut for ext4. If the proof fails the list is thrown away. So going
back never meets a changed disk. More than 256 MB in 20 seconds ends the trial. Writes to other disks (SATA, USB) are refused
until the proof.

**After the proof** the old kernel stays at hand for one more minute: a crash or ten seconds without a sign of life still bring it
back. It then finds the disk as after a power cut, because the new one was allowed to write.

**Four nets, each for what gets through the one before:**

| what happens | who notices |
| --- | --- |
| panic, fatal fault | the panic path calls the keeper, on another cpu through an NMI. In the first moments, before the new kernel has its own fault table, the keeper's own table is in force |
| hangs with interrupts on, black screen, no input, disk not readable | the timer tick of any cpu: no proof by the deadline |
| interrupts off, on the boot cpu or on all | an HPET timer whose message is an NMI. Set by the old kernel, nothing in the new one has to work except its NMI entry |
| triple fault, NMI entry broken, keeper broken | TCO watchdog of the chipset: reset. The start files on the disk were not touched, so the cold start takes the old kernel. The same holds for a power cut |

The reason is left in the keeper's memory; the kernel that comes up writes it to `/home/user/.kurono/hotswap/last.txt`,
with the new kernel's last log lines. After a reset memory cannot be trusted, then the file says so and what was running.

the performance counter was not used: it once stopped the boot on a laptop. The HPET
alarm (freezerec) already exists, so it is used instead.

## Afterwards

The new kernel runs for this session. A cold start takes the old one until it is installed (`kos kernel install`).
`kwork swap back` swaps to the old one. Both images stay in memory until the PC is restarted, about 80 MB.

**Lost in a swap (version 1):** running programs and what they had not saved, network connections, the Linux guest,
clipboard, uptime, undo history; more than one window of the same program; windows the kernel itself draws (Workshop).
Kept: files, windows of Kurono's own programs with their state and place, the terminal's text and folder, Claude's session
(`claude --continue` with a word about what happened), who is signed in.

## Later: programs stay open

Needed: process table, address spaces and open files written in a form with a version, not as C++ structures; every
program's memory left in place and named in the memory map; sockets, pipes, epoll, futexes and Wayland surfaces described the
same way; devices reopened behind the same file numbers. The way is kept open: the reserved memory, the hand-over block with
a version number and the trial with the disk held back serve this version unchanged. What changes is that going back would
have to give the programs back too, so they must stand still until the proof is done. Estimate: several times this work.

## The layer below, second

It would replace net 3 and 4: a triple fault becomes a return in two seconds. Needed: a call "these two images, this
deadline", restart from an image instead of its clean copy, seals opened. Worth it once its guests run as siblings
(GUESTS.md); until then the workshop would lose its test guest.

## Measured in QEMU (4 processors, 2 GB, the PC otherwise quiet)

From the click to the desktop 3 to 4 s, of which the picture stands still about 2.5 s; proved 1 s later. Under heavy load of the PC
up to 18 s. A crashing kernel: the old desktop is back 4 s after the start of the swap. A hanging one: 24 s.
Tests: `tools/ktest/tests/t_hot*.py`, run with `KTEST_QX='-global hpet.msi=on'` (QEMU's board timer sends messages only then).

What the laptop needs before the first try: HOTSWAP-LAPTOP.md.
