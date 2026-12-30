# Warm OS switch: the Linux <-> Kurono protocol

Owner of this file: the Kurono side. The Linux side reads it and notes any disagreement in the
"Open questions" section at the end, rather than changing the contract silently.

Status: draft 4 (2026-11-15). The facts below were read from Linux 7.1.6
`arch/x86/kernel/relocate_kernel_64.S`, `machine_kexec_64.c`, `kernel/kexec_core.c`
(`kernel_kexec`), `arch/x86/power/cpu.c` and kexec-tools 2.0.31
(`kexec/arch/i386/kexec-mb2-x86.c`, `purgatory/arch/x86_64/*`).

## 1. Memory split

Linux owns all RAM at first boot. It reserves Kurono's half with `memmap=`
(type reserved, so Linux never maps or allocates it). Kurono is told the same
ranges on its command line and hands only those to its physical memory manager.

Laptop (Core Ultra 7 255HX, 32 GB, firmware map in /sys/firmware/memmap):

| range | owner |
| --- | --- |
| `0x1000 .. 0x1CFFFFFF` (464 MB) | shared by swap: kexec backup range (section 2) |
| `0x40000000 .. 0x57FFFFFF` (384 MB below 4 GB) | Kurono window A |
| `0x480000000 .. 0x87FFFFFFF` (16 GB, 18 GB..34 GB) | Kurono window B |
| everything else | Linux |

Linux command line (GRUB needs `\$`):

    memmap=384M$0x40000000 memmap=16G$0x480000000 no5lvl

Kurono command line:

    kurono.ramwin=0x40000000,0x18000000,0x480000000,0x400000000

`kurono.ramwin=BASE,SIZE[,BASE,SIZE...]` (up to 4 pairs; hex with `0x`, or
decimal with an optional K/M/G suffix). Kurono's PMM only frees frames inside
these ranges. Kurono needs some window below 4 GB (its kernel page-table root
must be below 4 GB for the AP trampoline, and some devices are 32-bit DMA).

`no5lvl` is required only on CPUs with LA57 (the 255HX has none): the
jump-back lands in Linux code that loads a Linux CR3 while Kurono's CR4.LA57
is still in force, so both must use the same paging depth. Kurono uses 4-level.

## 2. What is loaded and how

Image: the normal `kurono_base.elf` (multiboot2 ELF64, same binary as a GRUB
boot). Its load segments are at fixed physical addresses:

- `.boot` at `0x100000 .. ~0x31B000` (32-bit entry `_start`, boot page tables)
- `.kernel` at `0x1000000 .. ~0x4700000` (grows with the build; < 128 MB)

kexec-tools type `multiboot2-x86` loads it (it is first in the x86_64 type
list, so it is picked automatically). Command:

    kexec -l --type multiboot2-x86 --load-preserve-context \
          --mem-min=0x1000 --mem-max=0x1CFFFFFF \
          --command-line="kurono.ramwin=... kurono.rsdp=0x... <other flags>" \
          /path/kurono_base.elf
    kexec -e        # first switch, later switches too

Notes:
- `--mem-max` is mandatory with `--load-preserve-context` (kexec-tools dies
  without it). It also bounds where the purgatory and the multiboot2 info are
  placed; they must be below 4 GB (the purgatory's `entry32` builds a 32-bit
  code segment from its own address, and EBX is 32-bit).
- With `--load-preserve-context`, kexec-tools adds empty "backup" segments
  over every RAM hole in `[mem-min, mem-max]`. Every segment page is SWAPPED
  with its source page on each jump (relocate_kernel `swap_pages`), so
  Linux's own contents of `0x1000 .. 0x1CFFFFFF` are preserved while Kurono
  runs there, and Kurono's are preserved while Linux runs. Cost: about
  3 x 464 MB of memcpy per switch (well under a second), and Linux needs
  464 MB free for the source pages. This range covers every fixed low
  physical address Kurono uses: the AP trampoline (0x8000..0x9FFF), the boot
  stub (1 MB), the kernel image (16 MB .. ~71 MB), the frames backing the
  fixed-address user image window (1 MB .. 0x1C000000, claude and static
  ET_EXECs map their identity frames) and the panic minidump slot
  (0x1C000000, 16 KB). So nothing needs a relink and no extra memmap.
- The mb2 memory map kexec-tools builds comes from /sys/firmware/memmap (the
  firmware map, before `memmap=`). It shows ALL RAM as available, which is why
  `kurono.ramwin=` on the command line is the authoritative contract.
- kexec-tools gets the framebuffer from `/dev/fb0`. With i915/xe the DRM fbdev
  reports `smem_start = 0`, so Kurono gets NO framebuffer tag and must drive
  the display itself (DEVICES.md). With efifb/simplefb it gets the GOP buffer.
- No EFI system table and no ACPI RSDP tag are passed (kexec-tools mb2 does
  not build tags 12/14/15). Linux must pass `kurono.rsdp=0x...`: the value
  is the `ACPI20=` line of `/sys/firmware/efi/systab`.

### kexec-tools patch (required for the jump-back address)

The x86_64 purgatory reads the return address at `[rsp]` on entry and, if it
is non-zero and `cmdline_end` is set, appends ` kexec_jump_back_entry=0x...`
to the command line. Only the bzImage loaders set `cmdline_end`; the mb2
loader does not, so without a patch Kurono never learns where to return.
`docs/warmswitch/kexec-tools-mb2-jumpback.patch` makes the mb2 loader reserve
48 bytes after the cmdline string in the mb2 cmdline tag and point
`cmdline_end` at its NUL. Kurono parses `kexec_jump_back_entry=0x...` (the
same name Linux uses) from its command line.

## 3. CPU state at Kurono's FIRST entry (cold boot through purgatory)

Path: Linux `relocate_kernel` -> `call *%rdx` into the purgatory ->
purgatory `entry64` -> `entry32` (drops to 32-bit protected mode) ->
`_start` in Kurono's `.boot`.

- 32-bit protected mode, paging OFF, CR4 = 0, EFER.LME = 0.
- CS = 0x10 (flat 32-bit code), DS/ES/SS/FS/GS = 0x18 (flat data), purgatory GDT.
- EAX = 0x36D76289 (multiboot2 magic), EBX = mb2 info (< 4 GB), ESP = 0.
- IF = 0. PAT, MTRRs, TSC and microcode are Linux's.
- LAPIC: Linux's `lapic_suspend` (syscore) has software-disabled it; it may be
  in x2APIC mode. Interrupt remapping is disabled (`lapic_suspend` ->
  `irq_remapping_disable`), VT-d DMA translation is disabled
  (`iommu_suspend`), and all IOAPIC RTEs are cleared (`clear_IO_APIC`).
- All other cpus are offline in Linux's play_dead (they accept INIT/SIPI).
- Linux's devices are in `PMSG_FREEZE` (quiesced, no DMA, no IRQs). On return
  Linux runs `PMSG_RESTORE` callbacks, which assume the device state is
  unknown and re-initialise. Kurono may therefore reset and program any device.

This is the normal multiboot2 entry Kurono already supports; nothing in
`kurono_boot.asm` changes.

## 4. Jump back: Kurono -> Linux

`kexec_jump_back_entry` is an identity-mapped address in Linux's kexec
control page, right after `call *%rdx` in `identity_mapped`. Linux's code
there does, in order: `popq %rbp` (the peer's next entry), reads
`kexec_pa_swap_page(%rip)` etc., loads `kexec_pa_table_page` into CR3, swaps
the pages back, loads its saved CR4, CR3, CR0, lgdt, `popf`, and returns
into `machine_kexec`, which calls `restore_processor_state()` (EFER, CR4,
CR3, CR0, IDT, SS/DS/ES, GS base, TSS/LDT, syscall MSRs, FPU, PAT/MTRR via
`cache_bp_restore`, microcode). CS is NOT reloaded by Linux until its next
far transfer, so it must already be Linux's `__KERNEL_CS`.

Kurono performs, on the boot cpu, with IF = 0:

1. Device freeze list (DEVICES.md), IOAPIC RTEs masked, PIC masked, own
   LAPIC LVTs masked, VT-d translation and interrupt remapping off if Kurono
   turned them on, VMXOFF on every cpu.
2. APs: each AP saves its full context (section 6) and is then put in the
   INIT (wait-for-SIPI) state by the boot cpu. Linux's
   `suspend_enable_secondary_cpus` starts them again with INIT-SIPI-SIPI.
3. Save the boot cpu context.
4. Load a CR3 that identity-maps the return address page and the stack in
   use (Kurono's kernel CR3 identity-maps all RAM below 512 GB).
5. Load a GDT laid out like Linux's `kexec_debug_gdt`
   (0x08 32-bit code, 0x10 64-bit code, 0x18 data), far-jump to CS = 0x10,
   load DS/ES/SS/FS/GS = 0x18, load a zero-limit IDT.
6. Required at the `ret`:
   - 64-bit long mode, paging on, CR0.PG|PE, CR4.PAE, CR4.LA57 = Linux's,
     CR4.PCIDE = 0, CR4.CET = 0, EFER.LME|LMA|NXE = 1 (Linux's kernel page
     tables use NX; NXE = 0 makes them reserved-bit faults before Linux
     restores EFER).
   - CS = 0x10 (64-bit code), SS = 0x18.
   - `[rsp]` = `kexec_jump_back_entry`, `[rsp+8]` = Kurono's re-entry address
     (`ws_resume_entry`, physical, in `.boot`). Linux pops it into %rbp and
     `machine_kexec` stores it as `image->start` for the next `kexec -e`.
   - TSC and IA32_TSC_ADJUST untouched (Linux checks them). PAT restored to
     the value Kurono saw at re-entry (first time: Kurono's own, which only
     differs in entry 1 = WC, like Linux's). MTRRs untouched.
   - GPRs: no requirement.

How Kurono does it (draft 4, `src/boot/ws_trampoline.asm`):
- `ws_switch` (high half) saves the context, moves to a 4 KB stack in `.boot`
  and loads the **bridge CR3** `ws_bridge_pml4` (in `.boot`): slot 0 is an
  identity map of [0, 512 GB) in 1 GB pages, every other slot is a copy of
  Kurono's live root, so the high-half code still runs. It is rebuilt before
  every switch. Without 1 GB pages (no `pdpe1gb`) slot 0 stays Kurono's own
  identity map (the boot one: 0..16 GB).
- `ws_low_exit` (`.boot`, phys == virt) loads the `kexec_debug_gdt` copy,
  `lretq` to CS = 0x10, DS/ES/SS/FS/GS = 0x18 (FS/GS bases 0, as Linux's
  `load_segments()` leaves them), a zero-limit IDT, CR4 = PAE, then pushes
  the re-entry address and jumps to the peer: at the peer's first instruction
  `[rsp]` = Kurono's re-entry, which `identity_mapped` pops into %rbp.
- Before that, in C (`SwitchTo`): device freeze list, watchdog disarmed, bus
  mastering off on every non-bridge PCI function (command registers saved),
  own LAPIC LVTs masked and the timer stopped (LAPIC state saved, section 6),
  8259 fully masked (masks saved).

## 5. Re-entry: Linux -> Kurono (every switch after the first)

The next `kexec -e` on Linux calls `image->start` = `ws_resume_entry` from
`identity_mapped` with the same convention as the first call:

- 64-bit long mode. CR3 = Linux's kexec identity table: it maps all Linux RAM
  and every kexec segment (Kurono's image pages are segments, so
  `ws_resume_entry` and everything in the image are reachable at their
  physical addresses; Kurono's `memmap=` windows are NOT mapped).
- CR0 = PG|PE (+ Linux's ET/NE/MP), WP/AM/TS/EM cleared. CR4 = PAE (+LA57).
- CS = 0x10 of the control page GDT, IF = 0, IDT = kexec debug IDT.
- RSP = top of Linux's swap page - 16: `[rsp]` = Linux's return address
  (same `identity_mapped` site as before), `[rsp+8]` = `ws_resume_entry`.
- Same device / LAPIC / IOMMU / AP state as at the first entry (section 3).

`ws_resume_entry` (physical, in `.boot`; draft 4: it loads the low
`kexec_debug_gdt` copy and the bridge CR3 first, then jumps to the high-half
restore, which loads CR0/CR3/CR4/EFER, Kurono's GDT with a far return to its
CS, IDT, TR and the MSRs, then FXRSTOR; after it the C side re-initialises the
8259 at vectors 32/40, the PIT channel 0, the LAPIC mode (x2APIC <-> xAPIC as
Kurono had it) and registers, and the PCI command registers) records `[rsp]`
as the new return
address, records the peer's PAT/EFER, loads Kurono's saved CR0/CR3/CR4 (the
loaded CR3 identity-maps `.boot`), and jumps to the high-half restore code.

## 6. What Kurono saves to resume (per cpu)

Saved in Kurono's own memory (image `.bss`, preserved by the swap):

- GPRs callee-saved (rbx, rbp, r12-r15), rsp, rip, rflags (the switch is a
  function call: `setjmp`-like).
- CR0, CR3, CR4, CR8, XCR0, XSAVE/FXSAVE area (all components in XCR0).
- GDTR, IDTR, TR (busy bit cleared before `ltr`), LDTR, CS/DS/ES/SS/FS/GS.
- MSRs: EFER, FS_BASE, GS_BASE, KERNEL_GS_BASE, STAR, LSTAR, CSTAR, SFMASK,
  PAT, TSC_AUX, SYSENTER_CS/ESP/EIP, IA32_APIC_BASE.
- LAPIC: TPR, LDR, DFR, SVR, LVT timer/thermal/perf/LINT0/LINT1/error,
  timer divide and initial count.
- Boot cpu only: IOAPIC RTEs, 8259 masks (device list), the Linux return
  address.

APs: an AP is asked to park through the resched IPI (vector 0x42). It saves
its context inside the handler and halts; the boot cpu sends INIT. On resume
the boot cpu sends INIT-SIPI-SIPI with the normal trampoline at 0x8000 but
with the trampoline entry pointed at `ws_ap_resume`, one AP at a time. The AP
restores its context and returns from the IPI handler where it was.

## 7. Unattended safety: watchdog, panic return, results

Nobody is at the laptop while a test session switches and runs its tests.
A hung or panicked Kurono must always give the machine back to Linux.

### 7.1 Hardware watchdog (`kurono.wdt=SECS`)

- Armed by Kurono on every entry: the first boot and every re-entry through
  `ws_resume_entry`, when `kurono.wdt=SECS` is on the command line (the
  loader should always pass it on the laptop, e.g. `kurono.wdt=60`).
- Device: the Intel PCH TCO timer.
  - Laptop (Arrow Lake-HX PCH, TCO v6): SMBus function 80:1f.4
    (8086:7F23, `\_SB.PC02.SBUS`), TCOBASE = config 0x50 & 0xFFE0,
    TCOCTL = config 0x54 bit 8 (TCO_BASE_EN). NO_REBOOT is TCO1_CNT bit 0
    (Linux `iTCO_wdt` version 6, `update_no_reboot_bit_cnt`). The laptop
    has no ACPI WDAT table (checked in vm-lab/acpi/tables). The DSDT keeps
    the TCO base in GNVS field `TCOB` (runtime value only).
  - QEMU q35 (ICH9 LPC 00:1f.0, TCO v2): TCOBASE = PMBASE (config 0x40) +
    0x60; NO_REBOOT = GCS (RCBA + 0x3410) bit 5. Used for the QEMU test.
  - Registers (both): TCO_RLD +0x00 (write = reload), TCO1_STS +0x04,
    TCO2_STS +0x06, TCO1_CNT +0x08 (bit 11 TCO_TMR_HLT), TCO_TMR +0x12
    (ticks of 0.6 s). The hardware reboots on the SECOND expiry, so the
    worst case to reset is about 2 x SECS.
- Petting: a Kurono kernel process (`wsd`) reloads the timer once a second,
  but only while the scheduler runs it AND the desktop's frame counter (or,
  headless, the scheduler tick) has advanced since the last pet. A wedge
  stops the petting and the TCO resets the machine.
- Disarmed (TCO_TMR_HLT set) on a clean switch back to Linux, and on a
  successful panic return.
- What a TCO reset gives: a cold reboot. Firmware -> GRUB -> its default
  entry, which must be Linux. Linux's frozen state is lost (it was in RAM),
  but the machine is back in Linux unattended.
- If the TCO cannot be made to reset (NO_REBOOT strapped, or locked by
  firmware TCO_LOCK), Kurono logs `[wdt] cannot arm` and the fallback is
  software: the surviving `wsd` checks the heartbeat of the boot cpu and,
  if it is stuck past SECS, does an ACPI reset (FADT RESET_REG), then a
  port 0xCF9 reset. This does not cover a full machine hang.

### 7.2 Panic returns to Linux

When `kexec_jump_back_entry` is known, the panic path writes KURONO.LOG and
KPANIC.LOG as usual, then returns to Linux instead of rebooting:

- Minimal path, no scheduler, no heap, no locks: mask the IOAPIC, clear PCI
  bus mastering on every non-bridge function (stops DMA into memory Linux
  gets back; Linux's PMSG_RESTORE path restores the command register), INIT
  every other cpu, disarm the watchdog, write the mailbox (7.3), then the
  same jump-back sequence as section 4.
- A panic on an AP: the AP asks the boot cpu (the cpu Linux resumes on) to
  do it. The boot cpu is parked in the panic NMI handler and polls the
  request. If the boot cpu does not take over within 2 s, the normal panic
  reboot runs (watchdog as the last resort).
- The re-entry address handed back after a panic is `ws_dead_entry`, which
  returns to Linux at once. Linux must `kexec -u` and load Kurono again for
  a cold start (the mailbox says why).

### 7.3 Result hand-off

- KURONO partition root (FAT32, the laptop's L:): `KURONO.LOG` (the serial
  log, flushed on panic and before every switch back), `KPANIC.LOG` (crash
  records, `kos crash`), and `WSRESULT.TXT`: a few `key=value` lines written
  before every switch back: `seq`, `status` (`switch`, `panic`, `test-pass`,
  `test-fail`), `uptime_ms`, `reason`, `boot_id`.
- RAM mailbox, readable even when the disk path failed: the first 4 KB page
  of the first `kurono.ramwin` window (never handed out by the PMM).
  Layout (little endian): `char magic[8] = "KWSMBOX1"`, `u32 version = 1`,
  `u32 seq`, `u32 status` (1 running, 2 switched back cleanly, 3 panic
  return, 4 watchdog armed), `u32 wdt_secs`, `u64 uptime_ms`,
  `u64 heartbeat_ms`, `u64 jump_back_entry`, `char reason[256]`,
  `char result[1024]`. Linux reads it with
  `dd if=/dev/mem bs=4096 skip=$((BASE/4096)) count=1` (the window is
  reserved, not System RAM, so STRICT_DEVMEM allows it).

## 8. Boot flags (Kurono)

| flag | meaning |
| --- | --- |
| `kurono.ramwin=B,S[,B,S..]` | PMM only uses these ranges |
| `kexec_jump_back_entry=0x..` | written by the patched purgatory: enables the switch back |
| `kurono.rsdp=0x..` | ACPI RSDP physical address (no mb2 ACPI tag under kexec) |
| `kurono.ws.test=1` | self-test: NVMe write, freeze, jump to a built-in stub "other OS", thaw, NVMe verify, logs `[ws]` lines |
| `kurono.ws.apspin=1` | park APs by spinning instead of INIT (stub test only) |
| `kurono.wdt=SECS` | arm the PCH TCO watchdog, pet it from `wsd` (7.1) |
| `kurono.wdt.test=1` | stop petting after 20 s: proves the reset (QEMU) |
| `kurono.ws.paniktest=1` | panic 20 s after boot (or after `autoback` s): proves the panic return path |
| `kurono.ws.autoback=N` | switch back to Linux N s after the first entry and after every re-entry (scripted multi-round tests). Refused while more than one cpu is online (AP parking is not built) |

Without these flags nothing changes in a normal boot.

## 9. Open questions / for the Linux side

- Please confirm the kexec-tools patch applies to your kexec-tools tree and
  that `/sys/firmware/memmap` on your test kernel still lists the `memmap=`
  windows as RAM (needed: valid_memory_range must accept the image ranges).
- How does Linux trigger the switch back? Kurono exits to Linux on its
  own command (`kos switch`, planned). Linux re-enters with `kexec -e`.
- Kurono needs `kurono.rsdp=` from `/sys/firmware/efi/systab`.
- GRUB's default entry must be Linux, so a watchdog reset lands in Linux.
- Linux's own `iTCO_wdt` must not be running a timeout across the jump, or
  it must be stopped before `kexec -e` (systemd's RuntimeWatchdogSec, or
  close `/dev/watchdog` with the magic `V`). Kurono re-programs the timer.

end
