# The hypervisor (ring -1)

A small program of its own under Kurono. On with `kurono.hyper=1`, off by default. Needs Intel VT-x with EPT (1 GB pages) and unrestricted guest; on any other processor Kurono says so in one line and runs as today. The part of Kurono that runs Debian and Alpine is called the VM part and is something else.

State: everything below is built and tried in QEMU, with the mini kernel (`test/`) and with
Kurono itself (desktop, the seven standard tests, driver containers, a restart after a panic, and
guests beside it: Alpine, Debian and the mini guest through calls 22 to 31), unless a line says
otherwise. It has run on real hardware, on an older build. The guest work beside it is tried
in QEMU only.

## What it is made of

It is linked separately (`hv.ld`, build/hyper/hyper.bin) and carried inside the kernel file as data. So it cannot call into Kurono by accident: the linker would refuse. `load.cpp` and `selftest.cpp` belong to Kurono's kernel, everything else in this directory runs in ring -1. `hyper.h` is the contract between both.

## Memory it keeps

4 MB below 4 GB, aligned to 2 MB, 8 MB more for the device tables where there is VT-d, 10 MB for the pictures after a death and room for its own questions that grows with the screen: Kurono's picture, the soft one, the panel. 12 MB up to 1920x1080, 22 MB at 2560x1600, 44 MB at most. In it: code, page tables, the EPT, one MSR bitmap, a clean copy of Kurono's writable data (40 KB) and start information, and 28 KB per cpu (64 fit). The EPT has no entry for them: an access from Kurono is counted and comes back to it as a page fault.

The EPT is an identity map, 1 GB pages, split only where memory types change or something is protected. Under an EPT the processor ignores the MTRRs for the guest, so every entry carries the type the MTRRs give; later MTRR writes are ignored and counted. With Kurono's seals only five 2 MB pieces are split into 4 KB pages. If memory encryption uses address bits as key numbers, those bits are left out, or our memory would show up twice (cannot be tried in QEMU).

## How each cpu goes under it

Kurono boots as always and slides it underneath itself; what runs before that point is not guarded. Starting it from the EFI loader later changes only `load.cpp`.

1. The boot cpu, right after memory management is up: `load.cpp` copies the blob, maps it for a moment and calls it. VMLAUNCH returns to the caller, now as a guest.
2. `gather`: the hypervisor starts all other cpus itself (INIT, SIPI to everybody, own trampoline at 0x7000). Each goes under it and waits there for a SIPI. Kurono's normal start of the cpus then works unchanged, and a cpu it never uses is under it too.
3. Kurono starts each cpu once. An INIT to a cpu that runs is refused; on the boot cpu it means reset, as many chipsets do it.

`Finish` compares with the cpus Kurono knows and warns "NOT PROTECTED" when one is missing. The trampoline page stays, read-only for everybody, for a cpu that wakes later than the gathering.

## Which exits exist

Interrupts, HLT, page faults, CR3, device memory and the read of the TSC never exit. The ports that exit are 0x60 and 0x64 (the old keyboard controller, only when a keyboard answers there) and the PM1 control blocks from the firmware's FADT, watched from the start: only a write that asks for off gets through, S3 and the other sleep types are refused. A missing FADT says so in the log; the emulator poweroff ports (0x604, 0xB004, 0x4004) are watched only inside a virtual machine (0x4004 may be a graphics card on a real PC). #DB, #AC and #MC are intercepted in Kurono's VMCS and handed back to it, so a delivery loop comes out here and NMIs and the timer get through. MWAIT, MONITOR, RDPMC and WBINVD exit as well (RDPMC reads as zero, WBINVD flushes when the CPU offers the exit; MWAIT cannot hold the preemption timer still). Monitored MSR writes include the TSC (refused) and TSC_ADJUST (only the boot's sanitize to zero).

| exit | answer |
| --- | --- |
| CPUID, XSETBV, INVD, WBINVD | done for Kurono; VT-x, processor trace, debug store and counters hidden |
| #DB, #AC, #MC | intercepted, handed back to Kurono with the DR6 bits from the exit qualification; an icebp (#DB type 5) goes back as type 5 with its length; a loop cannot hide from NMIs or the timer |
| MWAIT, MONITOR, RDPMC | MWAIT and MONITOR just leave (no deep sleep); RDPMC is zero, never the host's counters |
| VMX, SEAMCALL, TDCALL | invalid opcode |
| VMCALL | the list below, ring 0 only |
| CR0, CR4 | only for watched bits. WP, PG, SMEP, SMAP, UMIP that are on stay on |
| MSR write | refused unless listed (`g_free_writes`, `write_msr`): some MSRs make the cpu write memory past every page table |
| EPT violation | own memory, sealed memory |
| port 0x60, 0x64 | read and written by the hypervisor, handed on in order (`hv_keys.cpp`) |
| PM1 control ports | watched from the start; reads pass through, writes pass only without SLP_EN or asking for the firmware's off type (`hv_keys.cpp`, `hv_pm1`) |
| INIT, SIPI | see above |
| NMI | handed to Kurono, or the order to stop |
| triple fault | Kurono is dead; with an empty IDT it asked for a reset |
| timer | every cpu, about once a second, so a cpu with interrupts off still comes out |

Anything else is a bug: reason to the serial port, reset.

## The calls it accepts

Number in RAX, arguments in RBX, RCX, RDX, answer in RAX. No pointers that are followed while Kurono runs.

| nr | call |
| --- | --- |
| 1 | hello: version, cpus under it |
| 2 | count(what): exits, refusals, restarts, longest silence |
| 3 | seal(what, start, length): code, constants, start code, IDT; in force with "close", never undone |
| 4 | alive(seconds): heartbeat; may ask for up to 120 s of silence once |
| 5, 6 | note(24 letters), dead |
| 7 | screen(address, size, pitch, rate). Not on its own memory, sealed memory, VT-d registers or the first MB |
| 8 | why(i): the note of the last death |
| 9 | gather, once |
| 10 | leaving: being switched off, silence is no death now, a crash still is |
| 11 to 15 | devices: assign, map, unmap, close a domain, next fault |
| 16 to 18 | after a death: pictures, memory to draw in, power off |
| 19 | ask(number, up to 96 letters in registers): allowed, denied, nobody there, cannot, busy, refused; or the three setup tiles: set, later, failed |
| 20 | record: is there a new closed record, its two halves, it is on the disk |
| 21 | password(rounds, salt, digest): the check value of the administrator's account |
| 22 | vm cap(msr): one VT-x capability MSR (0x480 to 0x490) |
| 23 | vm create: a guest (handle has a generation); only when the seals are closed and the CPU is safe enough |
| 24 | vm destroy(vm): only when its cpus are gone; a refused teardown is retried and the memory kept |
| 25 | cpu create(vm, state page, kick vector): a guest cpu; the state page is one 4 KB `HvVcpu` in Kurono's memory |
| 26 | cpu destroy(vcpu): only when no other cpu has it; busy is its own answer (`HV_RUN_BUSY`) |
| 27 | vm map(vm, pages, guest address and rights, memory): 4 KB page by page, or one 2 MB page with `HV_MAP_LARGE`; only firmware RAM, never ours, sealed, trampoline or VT-d registers |
| 28 | vm unmap(vm, pages, guest address): whole large pages only; pages that were there; a refused unmap changes nothing and is not followed by a free |
| 29 | cpu run(vcpu, forget): one stay of one guest cpu; why it ended, or refused / elsewhere / busy / failed |
| 30 | cpu put(vcpu): another cpu may have it now, its translations are dropped |
| 31 | cpu read(vcpu): every field into the state page; it releases a vcpu it only looked at |

## How it finds out that Kurono died, and how Kurono comes back

Triple fault at once; panic says so; hang means 20 s without heartbeat (120 s during a start). It stops all cpus by NMI, keeps reason and registers and paints a plain screen. Then, at most three times in ten minutes:

1. every PCI device except bridges and the display with the picture loses the bus, those that can get a function level reset; with VT-d every device is back at the first table and all containers' domains are gone;
2. the clean data is copied back, early page tables emptied, the IDT opened; code and constants were sealed all the time;
3. the other cpus wait for their SIPI, the boot cpu enters `_start` as a multiboot2 loader leaves it, with `kurono.hyper.back=N` on the command line and our 4 MB marked as taken in the memory map.

nvme, xhci and e1000 give the bus back only after they stopped the controller, when the hypervisor is on.

## Its own questions

The design notes are kept in the hypervisor notes folder as `PROMPT.md`. The files:

| file | what |
| --- | --- |
| `hv_keys.cpp` | the keyboard controller, Ctrl+Alt+Del |
| `hv_record.cpp` | word, password and rescue code: kept, checked, counted |
| `hv_ask.cpp` | Kurono stands still, one tile after the other, Kurono goes on |
| `hv_draw.cpp` | letters and boxes, the ground of the tiles, work in bands for the cpus that stand still |
| `hv_look.cpp` | the question: a small panel over Kurono's soft, dark picture |
| `hv_water.cpp` | the moving glass of the setup tiles |
| `hv_math.h` | arithmetic for those two, the only files with floating point |
| `tile_*.cpp` | what each tile and each page of the panel says, and its keys |
| `ask_text.h` | the sentences, by number, the same file on both sides |
| `ask_font.h` | Inter as pictures, made by `tools/hyper/gen_font.py` |
| `load_ask.cpp` | Kurono's side |
| `../boot/efi_hvkey.h` | the loader's side: the key from the TPM |

**Standing still.** The asking cpu sends an NMI to all others, again after 5 ms if one is late. Every cpu counts what was sent to it and what it saw, so Kurono never hears of them. Two can arrive as one, and a second one can wait behind the first until its handler returns; both are covered, and `ask_test.py twice` forces the case with a build that is slow on purpose (`LATE=1 run_mini.sh`). They wait at the last instruction before the way back. The cpu clock of every cpu (TSC offset) is set back by the length of the pause, counted from the moment the last one stood. What was sent to the local interrupt controllers waits there. If one does not stop within 50 ms, everybody goes on and the answer is "busy".

**The panel.** It is drawn first, from the middle of the screen alone, and waits for nothing. Meanwhile the other cpus copy the whole picture, make it four times smaller, take most of its colour and light and blur it; then it fades in over 260 ms. A line of the screen is always put together in memory and written once, with the panel in it. Its size follows the desktop's scale, which Kurono names with the screen (call 7). A screen that is larger than the room kept at the start gets the panel without the soft picture. At the end Kurono's own pixels go back. Only the setup tiles paint over everything: then the next sign of life (call 4) is answered with 1 and Kurono draws its desktop again.

**The word** is small and grey, at the right end of the line above the password. So that a missing one is noticed, "no word set" or "word can't be read" stands there in the warning colour. The three keys are the protection, the word is a second look.

**Keys.** Kurono's reads get what the hypervisor read before. Commands that switch the keyboard off, change its codes, reset it or make up bytes (0xAD, 0xD1 to 0xD3, 0xF0, 0xF5, 0xFF ...) get their answer and are not carried out; lamps and the mouse go through. About once a second it looks for bytes nobody fetches. A key that went down during a question belongs to it, its release too.

**The record.** nonce 16, closed 160, seal 16 bytes; HMAC-SHA256 as stream and as seal, two keys derived from the loader's. Kurono keeps it as `HYPER.REC` in the KURONO root. In it: word, account salt and PBKDF2 digest, rescue code digest, spares, keyboard layout.

**The key.** Tag 0x4B48 of the start information. `Hyper::Early` takes it out as Kurono's very first act and it is wiped after the launch.

**Spare drivers.** The third tile keeps four bits, `HV_COUNT_SPARES`, for later use. The plan is
a call that names a range of Kurono's memory while Kurono stands still. The hypervisor copies that
range, checks an ed25519 signature and a hash, and only then keeps it. None of that is built yet.

## Devices

Every VT-d unit belongs to the hypervisor, its registers are out of Kurono's reach. By default a device walks the EPT itself: it sees what Kurono sees, so our memory is not there and sealed memory cannot be written. A driver container's device gets a domain of its own, filled page by page through calls that refuse our memory, sealed memory and the VT-d registers; `kld_iommu_hyper.cpp` is Kurono's side of it. Needs a queue and 1 GB pages in every unit, otherwise it owns none.

## The VM part (guests beside Kurono)

The hypervisor keeps VT-x and runs a guest as a sibling of Kurono: `hv_guest.cpp` builds the guest's VMCS in its own pages (from the 16 MB guest room kept at the start), its EPT and its MSR bitmap, and `src/virt/hvcalls.cpp` is Kurono's side of the calls (VMM and EPTManager ask `HvCalls::On()`). One call is one stay of one guest cpu (`HV_CALL_CPU_RUN`); it returns the exit reason and fields in the shared state page, which ring -1 reads once into its own copy and validates before use. Two guests can run at once through the calls; Kurono's VMHost still has one guest at a time (one VM, several vcpus). Device passthrough is refused with a clear message while the hypervisor runs (`src/virt/pci_passthrough.cpp`). The guest gets only the firmware's usable RAM from the start information (the list is sorted, neighbours joined and up to 128 ranges kept, the rest logged; the same answer holds on every guest create attempt), never executable 2 MB pages where the CPU has the ITLB page-size machine check bug, L1D and CPU buffers are cleared around a stay where IA32_ARCH_CAPABILITIES does not report the CPU safe, IBPB is issued when a guest is entered and again on the way back to Kurono, BHI is reported and kept disabled inside the hypervisor, XCR0=1 is allowed (ring -1 turns SSE state on around its own floating point code), PV EOI's byte is read and written under the EPT lock, exceptions carry DR6 and put back an event they cut off, and IBRS is kept on inside the hypervisor. The mini kernel's `h=1 n=N g=1` runs one or two guests and tries the attacks; `src/hyper/test/run_mini.sh` is the rig.

## Limits

- Seals protect physical pages. Ring 0 can still map other pages at the kernel's addresses and run them; mode-based execute control would close that.
- Without VT-d nothing stops a device: whoever controls a driver in the kernel, or a card, can write into the hypervisor. It says so at every start. It still catches crashes and hangs there, but it is no protection against an attacker. Cards behind AMD's IOMMU do not matter yet, it needs VT-x.
- The IDT register is looked at once a second and only counted.
- The display with the picture keeps the bus over a restart, with its copy engines.
- Some cpus leak through the first cache despite the EPT. The word, the key and the digests are only touched while all cpus stand still, and that cache is emptied on every cpu before it goes on, unless the cpu says it does not leak. Not tried on a cpu that does.
- A question protects the password and stops programs. It does not stop a core that is taken over: that can act without asking. Only what the hypervisor itself enforces would.
- Some laptop keyboard chips let the core press keys through their own small memory. Has to be looked at per model.
- A warm switch to Linux is refused while it runs. So are performance counters and with them the freeze recorder's counter NMI; the hang watch takes that part.
- Guests beside it: a refused unmap or teardown never frees the page, vcpu, vm or EPT memory; it is kept until the hypervisor agrees. A guest cannot switch the APIC off or turn the clock behind the password waits (TSC and TSC_ADJUST writes are refused after the start, except the boot's sanitize to zero), and it cannot enter S3 (PM1 control writes other than off are refused).

## Rules for the code

The rule was to stay below 5,000 lines of ring -1 code, and that limit has been passed. The ring -1
sources under `src/hyper` (`.cpp`, `.h`, `.asm`, without the kernel-side `load.cpp`, `load_ask.cpp`,
`selftest.cpp` and the test kernel) are 5,150 lines (`hv_guest.cpp` is the largest piece), about
6,256 with the crash screen player (`src/faultscreen`, 842 lines) and shared SHA-256 code
(`src/security/kcrypto.cpp`, 264). Candidates to move out of ring -1, in order of size and of how
little of the hypervisor they need:
(1) the crash screen player and picture unpacking (`player.cpp`, `pic.cpp`, `format.h`). It runs only
after Kurono is dead, so it could be a separate image read from the KURONO root by the death screen,
with the plain screen if it is missing.
(2) the question drawing and motion (`hv_look.cpp`, `hv_water.cpp`, `hv_draw.cpp`, `tile_*.cpp`,
`ask_font.h`/`ask_text.h`). They are big and use floating point, so they could be one optional
module used while the CPUs stand still.
(3) the shared crypto (`kcrypto.cpp`) is Kurono's code too.
(4) `hv_dma.cpp` device-table code could load only where VT-d is present.
General registers only (except `hv_water.cpp` and `hv_look.cpp`, which run with Kurono's registers put
away), no heap, no locks over an exit. Every value from Kurono is a number to check.
Host tests cover plain arithmetic, the mini kernel covers the rest (`test/run_mini.sh`), with a script
that presses the keys (`test/ask_test.py`), Kurono in QEMU with a TPM (`tools/hyper/ask_vm.py`), and
water and panel as pictures and as a measurement on the host (`tools/hyper/water.sh`).

## A USB keyboard below Kurono (plan, nothing built)

Today the screen after a death and the questions read only the old keyboard controller (ports 0x60/0x64). Built-in laptop keyboards mostly sit there; a desktop PC with a USB keyboard has no key and goes on by itself after 30 seconds.

**Way 1, take over one ring of Kurono's xHCI.** Little code, no waiting: the keyboard is set up already, only its ring has to be read on. But everything we would read (contexts, rings, the event ring's place) was written by the Kurono that just died and may be what killed it. We would also have to leave the controller its bus access, and with it the way into memory. And the layout of Kurono's driver would become part of the contract. Not safe enough.

**Way 2, a driver of our own after a reset of the controller. This one.** Nothing of the old state is used.

1. When: after `hv_stop_devices`, with the first picture on the screen already. The search runs in small steps between two frames, so it never delays the picture, and it gives up after 2 seconds. No keyboard found means what happens today.
2. Controllers: found by our own PCI scan (class 0C 03 30), at most four. Address from the BAR, only below 512 GB, never inside our memory.
3. Reset: stop, wait for halted, HCRST, wait for ready. Every wait has an end.
4. Memory: one block of 256 KB in our own region for device context, command ring, one event ring, scratch pages, one transfer ring per device. With VT-d the controller gets a domain that holds this block and nothing else, and only then the bus. Without VT-d it works the same but the controller could write elsewhere; the DESIGN page says so for every device already.
5. Devices: root ports, one level of hubs (keyboards in monitors and docks), at most 16 devices. Only interfaces of class 3, subclass 1, protocol 1: boot keyboards. They are switched to the boot protocol: 8 bytes, always the same. No report descriptors are read, that is where most of the mistakes in such drivers live.
6. Bounds: descriptors go into a 512 byte buffer, every length is checked against it, unknown things are skipped. No interrupts, the event ring is looked at once per frame.
7. A fault in this code ends in `hv_draw_broke`, like a fault in the drawing: plain screen, PS/2 only.

Size: about 500 lines, 256 KB, only used when Kurono is dead. While Kurono runs nothing of it is active, so nothing new can be attacked from there. What is new: a hostile USB device at the moment of a crash. That is why points 5 and 6 are that narrow.

Tests: QEMU with `usb-kbd` on a root port, behind `usb-hub`, two keyboards, a keyboard together with a stick and a mouse, unplugged in the middle, none at all; with and without `intel-iommu`; descriptors with wrong lengths through a host test of the parser. Then real hardware, with the owner.

Order: parser and host test, controller and root ports, hubs, VT-d domain. Not before the hypervisor is on by default anywhere.
