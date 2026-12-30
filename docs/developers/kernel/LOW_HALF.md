# Plan: the lower half belongs to programs

Not built. Today only the first 448 MB, the main stack window and one page at 24 GB may hold a program's pages below 512 GB.

## Why it is like this

`KernelVMM::CreateAddressSpace` copies all 512 top entries of the kernel root, the first one included. That entry is the boot identity map: address = physical address, up to 512 GB, supervisor only. So every program carries the kernel's view of RAM and of device registers in its lower half. Three things follow:

- A program's page at address X hides physical X from kernel code that still uses the identity view
  while that program is current. `user_va_shadows_managed_ram` refuses such maps, and that refusal
  is how this case was found.
- A stray kernel pointer below 512 GB does not fault. It reads or writes RAM.
- Every new fixed-address program needs its place found by hand.

RAM itself does not need this view: the direct map (`PMM::PhysToVirt`) is on by default, and the
kernel image sits in the high half.

## What still uses it (counted on fdb21395)

| who | how many | becomes |
| --- | --- | --- |
| device registers mapped at their own address, `MapPage(x, x)` | 21 calls in 20 files (intel, nvidia, amd, xhci, e1000, hda, wifi, vt-d) | `KDF::MapMMIO`, as nvme, igc and ahci do |
| physical addresses cast to pointers | about 60 likely places in 28 files (a text search, so some are harmless and some are missed) | `PhysToVirt`, or `MapMMIO` outside RAM |
| `AllocContiguousIdentity` | 17 files, mostly DMA rings | keep the frame, reach it through the direct map |
| local and io apic, framebuffer, ACPI tables, low 1 MB | few, but used at any moment, also in interrupts | fixed high mappings made at boot |
| cpu start at 0x8000, warm switch, kexec, suspend | must run at address = physical address | the kernel's own root, which keeps the identity view |
| guest VMs, hypervisor blob | own tables | nothing |

## Stages

1. **See it.** A flag `kurono.lowhalf=log`: new user roots get an empty first entry. When kernel code
   faults below 512 GB and the kernel root has that address, the fault handler logs the caller once
   and copies the 2 MB entry in, so the machine runs on. That turns a text search into a real list.
   `kurono.imgwin.guard=1` covers a small part of this already: it takes the identity view of the
   released window frames out of the kernel root, so a leftover user of those faults at once. Its
   walk and its table splitting can be reused. It cannot find device registers, because it only
   covers window RAM.
2. **Move the registers and the fixed things** (apic, io apic, framebuffer, ACPI, then the drivers
   one by one). Each is a small commit, and the log gets shorter.
3. **Move the casts and the DMA rings.** After this, `log` stays empty in the seven tests, Firefox,
   Claude Code, sound, USB, the containers and a full install.
4. **Make it strict.** `kurono.lowhalf=strict`: no healing, a kernel access below 512 GB on a user
   root is a panic with the caller's name. Default once a week of use shows nothing. `=0` turns the
   check off.
5. **Take the fences down.** `user_va_shadows_managed_ram` keeps only the first 64 KB (null pointers)
   and the high half. The image window, its reservation at boot, the overlay windows and
   `choose_mmap_base`'s start at 512 GB go. Small machines get fixed-address programs too.

## What can break

- Drivers for hardware QEMU does not have (intel and nvidia graphics, wifi): `log` finds their
  accesses only on the laptop. So stage 1 has to go onto the laptop with `log` before stage 4 may
  become the default.
- Interrupt handlers and the panic path run on whatever root is current. The apic and the framebuffer
  must be done first, or the first interrupt faults.
- Kernel code that checks a user pointer only by its value and then touches it: today it meets
  supervisor RAM, then it meets nothing and faults. That is better, but such a fault needs the copy
  helpers' recovery.
- Speed: no change expected, since the direct map uses large pages too. Not measured yet.
- `kurono.directmap=0` cannot work with it and has to go in stage 5.

## How long

Estimate, not measured: stages 1 and 2 take about two to three hours, stage 3 about the same, and
stage 5 one hour, each with tests. Stage 4 needs days of normal daily use and cannot be shortened.
Stage 1 alone is worth having. It changes nothing without its flag, and it replaces guessing with a
list.
