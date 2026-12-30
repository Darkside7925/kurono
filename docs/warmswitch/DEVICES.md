# Warm switch: device freeze and thaw

When Kurono hands the machine to Linux (a clean switch or a panic return), every
device Kurono has programmed must be put back to a state Linux's resume path can
take over, and on a re-entry Kurono must re-initialise them. This is the same
problem Linux solves with `dpm_suspend`/`dpm_resume` around a kexec jump; Kurono
keeps an explicit ordered freeze/thaw list (`system/warmswitch.*`, `WsDevice`).

Each participant provides `freeze()` (stop DMA, mask its IRQs; bounded, no
scheduler, no heap) and `thaw()` (re-init). Freeze runs in ascending `order`,
thaw in descending. Registration is idempotent by name.

Scope: this part implements the framework and NVMe. The rest of the table is the design for the remaining drivers, with the register-level work each one needs. They are not wired to the list yet.

## Order

| order | device | why here |
| --- | --- | --- |
| 10 | NVMe | stop disk DMA early, after higher layers stopped issuing I/O |
| 20 | igc / iwlwifi (KLD) | network DMA, before the IOMMU teardown |
| 20 | xHCI / HID | USB DMA (event + transfer rings) |
| 20 | HDA / USB audio | audio DMA (BDL ring) |
| 30 | Intel display | scanout DMA (the framebuffer), after everything drawing stopped |
| 80 | IOMMU (VT-d) | disable translation last, after every DMA master is quiet |
| 90 | LAPIC / IOAPIC / timers | mask interrupts last so the quiesce steps above still get IRQs |

Thaw reverses this: interrupts first, DMA masters last.

## NVMe (implemented)

Freeze (`NVMe::WsFreeze`):
1. `Flush` (IO flush command) so the write cache reaches the media.
2. `CC.EN = 0`, wait `CSTS.RDY = 0` (bounded 2 s): the controller stops
   fetching from the submission queues, so no DMA is in flight.
3. Clear PCI command bit 2 (bus master) on the NVMe function, so the controller
   cannot touch the RAM Linux gets back even if it somehow stayed live.

Thaw (`NVMe::WsThaw`): re-run `NVMe::Init`, which re-probes the BAR, re-enables
the controller and recreates the admin + I/O queues. The namespace data is on
the SSD and is untouched, so the KFS/persist store and the GPT are intact. The
queues and DMA buffers are fresh KDF allocations inside Kurono's window.

What is NOT yet handled: if Linux reprogrammed the controller while it owned the
machine (its own nvme driver bound), Kurono's thaw still works because it does a
full controller reset, but the two drivers must not both think they own it at
once. In the warm-switch model only one OS runs at a time, so this is fine; the
freeze/thaw contract is "leave it disabled, the next owner resets it".

## Intel display (design)

The hardest one. Kurono drives the Intel GPU directly (`drivers/intel_*`). It does its own modeset (DPLL, pipe, plane, transcoder, DDI/DP link training). On a switch:
- Freeze: disable the plane (scanout DMA), disable the pipe/transcoder, park the DDI, stop the GT (if used). Save the current mode so thaw can restore it.
- Thaw: re-run the modeset from scratch. This machine has an eDP panel, and re-training the DP link and re-enabling the pipe is the same path Kurono's boot modeset takes, so thaw calls back into `IntelModeset` with the saved mode. Linux's i915/xe will have reprogrammed everything while it owned the machine, so a full re-modeset (not a register restore) is required.
- Fallback: if re-modeset is unreliable, leave the GOP/efifb linear framebuffer mapping in place and do not touch the Intel registers at all. Kurono then paints into whatever scanout Linux left. This is the safe first step, and it is how the kexec entry already behaves when kexec-tools passes no fb tag.

## NVMe aside: KLD-contained NICs (igc, iwlwifi) (design)

igc (`drivers/igc`) and iwlwifi (`drivers/wifi_iwl`) run inside KLD containers.
Freeze: tell the container to stop the rings (RX/TX DMA) and mask the device's
MSI/MSI-X, then clear bus master. Thaw: restart the container's init, which
re-uploads firmware (iwlwifi) and re-creates the rings. The KLD firmware blobs
are embedded, so thaw needs no disk. Link state (DHCP lease, Wi-Fi association)
is lost across the switch and re-acquired on thaw; this is acceptable.

## xHCI and HID (design)

Freeze: stop the controller (USBCMD R/S = 0, wait HCHalted), which stops the
command/event/transfer ring DMA, then clear bus master. HID state (the keyboard
and the accelerated PS/2-emulated or USB mouse) is re-enumerated on thaw. Thaw:
reset and re-init the controller, re-enumerate ports. The USB watchdog
(`kurono.usbwd`) must be stopped during freeze so it does not re-arm endpoints
on a halted controller.

## HDA and USB audio (design)

Freeze: stop the stream (DMA engine for the BDL ring), clear RUN, clear bus
master. Thaw: re-init the codec and the output stream. Audio is dropped across
the switch; the ring buffers are re-allocated on thaw.

## LAPIC / IOAPIC / timers / TSC (design)

- IOAPIC: mask every RTE before the switch so no device IRQ is delivered to
  Linux through Kurono's redirection entries. Linux's resume path
  (`clear_IO_APIC` + `restore_boot_irq_mode`) reprograms them anyway, but
  masking first avoids a spurious IRQ during the window.
- LAPIC: mask the LVT entries (timer, thermal, perf, LINT0/1, error) and stop
  the periodic timer. Save SVR/TPR/LVT/timer so thaw restores them. On the
  laptop the LAPIC may be in x2APIC mode (locked); that mode is preserved.
- Timers: stop the LAPIC periodic timer on every cpu and, on the BSP, the PIT /
  HPET if used. The TSC and IA32_TSC_ADJUST are left exactly as they are - both
  OSes share the hardware TSC and Linux verifies TSC_ADJUST on resume, so Kurono
  must not touch it.
- APs: each AP saves its LAPIC and GPR/control state inside the resched-IPI
  handler, then halts. The BSP sends INIT to put them in wait-for-SIPI so Linux
  can start them with its own trampoline (section 6 of PROTOCOL.md). On a
  Kurono re-entry the BSP starts them again with the normal 0x8000 trampoline.

## IOMMU (VT-d) (design)

If Kurono enabled DMA remapping, disable translation (clear TES in the global
command register) and the interrupt remapping before handing off, so Linux's
IOMMU driver re-initialises from a known-off state. On the laptop Linux boots
with `intel_iommu=on iommu=pt`; Kurono leaves VT-d as the firmware/Linux set it
unless Kurono itself turned it on for a guest.

## TSC

Shared, never frozen. See the timers row above.

end
