# Hardware report (`kos hwreport`)

A short text file that lists the hardware in a machine and says which part of
Kurono would drive each piece. It exists so a tester can send us real ids from
a real laptop. The ids decide which drivers get built next.

Nothing is sent anywhere. Both tools write one local file. The tester posts it
themselves, wherever they choose.

## Two tools, one format

| where | command | needs |
| --- | --- | --- |
| on Kurono | `kos hwreport` | a shell (desktop terminal, CLI boot, or `kcmd kos hwreport` from bash) |
| on Linux (live USB is fine) | `bash tools/hwreport/linux-hwreport.sh` | `bash`; `lspci` and `lsusb` if present; root helps but is not required |

Both print the same lines, so one machine can be run twice and the two reports
compared.

`kos hwreport` prints the report and saves it as `HWREP01.TXT` (then `02`,
`03`, up to `99`) in the root of the KURONO partition. It never overwrites an
older report. Copy it off by mounting that partition from Linux or Windows.
`kos hwreport --no-file` prints only.

The report text is also written to the boot log (`KURONO.LOG`, lines starting
`[hwreport]`) by the second hardware inventory of each boot. A machine that
never gets as far as a shell still leaves its ids there.

`linux-hwreport.sh [file]` prints the report and saves it as
`hwreport-linux-DATE.txt` in the current directory. If that directory is
read-only (live USB), it uses `$HOME`, then `/tmp`. It says where it put the
file.

## What is in the report

```
# kurono-hwreport format 1
# ...comment lines (tool, boot mode, whether KLD auto-match is on)
summary cpu="Intel(R) Core(TM) Ultra 7 255HX" cpus_online=20 ram_gb=32 gpu=8086:7d67,10de:2f58
pci 00:02.0 8086:7d67 sub=17aa:800e class=0300 claim=native:intel-gpu
pci 81:00.0 8086:125c sub=17aa:3801 class=0200 claim=native:igc
pci 82:00.0 8086:272b sub=8086:00f4 class=0280 claim=kld-candidate:iwlwifi
usb 8087:0036 class=e0 claim=none
acpi.rsdp 0x00000000a1b2c3d4
acpi.xsdt 0x00000000a1b2c4e0
acpi.rsdt none
acpi.table APIC x1
acpi.table SSDT x26
acpi.dmar present
acpi.ivrs absent
# end of report
```

- **`summary`** is the one-line answer: CPU name, logical CPUs online, RAM in
  GiB (rounded up), and the vendor:device of every display controller.
- **`pci`** has one line per PCI function: bus:device.function, vendor:device,
  subsystem vendor:device (`----:----` when there is none), the four-digit
  class (class and subclass), and the claim.
- **`usb`** has one line per attached device (root hubs left out): vendor:product,
  the device class byte and the claim. Sorted by text.
- **`acpi.rsdp`, `acpi.xsdt`, `acpi.rsdt`** are the physical addresses of the
  ACPI root tables. `unknown` means the system could not tell us (Kurono booted
  from BIOS, no loader tag; Linux without root). `none` means the table does
  not exist (ACPI 1.0 firmware has no XSDT).
- **`acpi.table SIG xN`** lists each table signature once, with how many tables
  carry it. Linux numbers repeats (`SSDT1`, `SSDT2`, ...). The report counts
  them under `SSDT`. DSDT and FACS are included, as on Linux.
- **`acpi.dmar`** is `present` when the firmware has a DMAR table, which means
  Intel VT-d is available. **`acpi.ivrs`** is the same for AMD-Vi. If either
  says `absent` on a machine that should have one, the firmware has the IOMMU
  switched off.

### The claim column

This is the part that differs between Kurono and Linux, on purpose.

On Kurono, for a PCI function:

| claim | meaning |
| --- | --- |
| `native:<name>` | A built-in Kurono driver wants it by the same id or class test the driver uses (`nvme`, `ahci`, `xhci`, `hda`, `ac97`, `e1000`, `igc`, `wifi-iwl`/`-ath`/`-brcm`/`-rtw`, `intel-gpu`, `nvidia-gpu`, `amd-gpu`, `virtio-gpu`, `bga`). This says the driver would take it, not that the hardware then worked. |
| `kld:<family>` | The KLD auto-matcher started a Linux driver container for it (`kurono.kld=auto`). The container may have exited since. Check `kos log 200 "[kld-auto]"`. |
| `kld-candidate:<family>` | A KLD family's id table matches and that container is built into this kernel, but nothing started it. Boot with `kurono.kld=auto`. |
| `kld-unbuilt:<family>` | A KLD family's id table matches, but its container is not built into this kernel. Real driver coverage that is not shipped yet. |
| `reserved:vm-passthrough` | Held back for a guest by `kurono.vm.pt=`. |
| `none` | Nothing in Kurono wants it. Host bridges, ISA/LPC bridges, SMBus and most PCIe root ports show `none`. That is normal. A bridge is not a driver. |

For USB devices on Kurono the claim is `native:` plus a comma list of
`hid-keyboard`, `hid-mouse`, `hub`, `usb-storage`, `usb-audio`, or `none`.

On Linux the claim is `linux:<driver>` (the kernel driver in use, as `lspci -k`
and sysfs show it) or `none`.

### Where the two reports should agree

Everything except the `claim=` column, the three `acpi.r*dt`/`rsdp` address
lines, and `ram_gb` (Linux and Kurono each reserve a little memory) should be
the same. Check it with:

```
diff <(grep -v '^#' linux.txt) <(grep -v '^#' kurono.txt)
```

Every line that differs outside those columns is a finding: a device Kurono's
scan misses, a different subsystem id, an ACPI table the loader did not pass on.

## How a tester uses it

1. Boot the machine from the Linux live USB. Run
   `bash linux-hwreport.sh`. Keep the file it saves.
2. Boot Kurono from the Kurono USB. Open a terminal and run `kos hwreport`.
   Boot the CLI entry and run `kos hwreport` there if the desktop does not come
   up.
3. Copy `HWREP01.TXT` off the KURONO partition.
4. Send both files to the developers. The report holds ids and driver names. No
   serial numbers, MAC addresses, host names or user names. Read it first if
   unsure.

## Notes for developers

- Code: `HwInfo::Report` in `src/drivers/hwinfo.cpp`; the `kos` wrapper and the
  file write (`DiskLog::WriteRootFile`, new files only) are `cmd_hwreport` in
  `src/system/kos.cpp`.
- Claims come from `KldAuto::MatchDevice`, `KldAuto::FamilyEmbedded` and
  `KldAuto::RunningFamilyFor` (`src/kernel/kld_auto.*`), plus the native test in
  `native_pci_name` in `hwinfo.cpp`. When a native driver's id list changes,
  update `native_pci_name`.
- The PCI scan reads config space through `KldBroker::CfgRead32Locked`, the same
  locked path as the inventory. It only reads.
- ACPI tables are read from the XSDT (or RSDT) in the boot RSDP copy, plus DSDT
  and FACS from the FADT, bounded by the identity map. A table the walk cannot
  read is counted in an `# acpi: N table pointer(s) unreadable` comment.
- The RSDP address is the firmware's own, from the EFI loader's ACPI tag
  (`BootAcpi::FwRsdp`). A BIOS or GRUB boot has no such tag, so it prints
  `unknown`.
- When a line changes, change both tools and bump the number in the first
  comment line.
