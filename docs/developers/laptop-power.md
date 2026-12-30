# Screen off, lock, lid and sleep on a laptop

Code: `src/system/screen_power.*` (what turns the screen off and on),
`src/system/power.*` (shutdown, restart, sleep), `src/system/battery.*` and
`power_saver.*` (level, warnings, critical level), `kld/power/kpower.c` (reads the
battery, charger and lid), `src/kernel/kld_acpi_events.*` (its reports in the kernel).

## What happens now

| event | default | Settings > Power & Battery |
| --- | --- | --- |
| no key, pointer or sound for a while | screen off after 15 minutes plugged in, 5 on battery | "Turn off when plugged in", "Turn off on battery" |
| lid closed | screen off, unless a second screen is on | "Closing the lid" |
| power button | shut down; wakes a dark screen | "Power button" |
| Sleep | saves, then screen off | |
| battery at 5 % and falling | 60 second countdown, then a normal shutdown that saves first | "At 5%" |

When the screen comes back the lock screen is already up ("Ask for the password
after"). A session that signed itself in (`kurono.autologin=1`) is not locked this way,
because nobody typed its password. Super+L and the lock button always lock.

Off means: a black frame, no compositing, the live wallpaper stopped. Programs keep
running. The panel lamp is only switched off with `kurono.backlight=1`; an OLED panel
is dark with a black picture anyway.

## Where the readings come from

The touchpad container runs the ACPI interpreter, so it also reads the battery, the
charger and the lid (`--power`). With the touchpad off, or held back by its start
guard, it runs for the battery alone (`--power-only`) under the guard name `battery`.
`kurono.battery=0` leaves the readings out.

Only documented methods and one memory window are read. Everything those methods try to
write is shadowed, never stored, and no embedded controller port is touched. A reading
is used while the container has reported in the last 30 seconds; after that the battery
counts as absent.

## Keys the firmware keeps

On the Legion Pro 7 (83F5) the brightness keys and the airplane key are not keyboard
keys. The embedded controller raises an SCI and answers a query (`_Q11`, `_Q12`, `_Q44`).
Reading a query takes the controller's command port, so Kurono does not do it.
Super+F5 and Super+F6 change the brightness on any keyboard. The keyboard light
(Fn+Space) is handled by the controller itself.

With the panel on the NVIDIA card there is no ACPI brightness method either: `_BCM` of
that output is empty. Kurono then dims the picture instead of the lamp.

## Sleep

Without a flag `Sleep` turns the screen off. It does not put the machine into a low power
state.

| flag | effect |
| --- | --- |
| none | save, screen off, lock |
| `kurono.sleep=idle` | the same with every program paused (SIGSTOP) until the wake. Off by default until it was tried on the laptop |
| `kurono.sleep=s3` | sleep to ram: the machine is off except for its memory and comes back where it was. Off by default until it was tried on the laptop |
| `kurono.s3.wake=N` | the clock wakes it after N seconds, for tests |

Which state the hardware offers: the firmware of the 83F5 tested here offers S3, not
S0 low power idle. Windows lists "Standby (S3)" and says the firmware does not support
S0ix, bit 21 of the FADT flags is clear, and the DSDT has `_S3_`. Another
machine may be the other way round, so read the FADT before choosing.

### Sleep to ram

Code: `src/system/suspend.cpp`, `src/boot/s3_cpu.asm`. The order:

1. Everything is saved, the screen goes black, programs get SIGSTOP.
2. `kld-acpi --sleep 3` runs `_TTS`, `_PTS` and `_SST`, and arms the lid, the buttons and
   the built-in keyboard (`_PRW`, `_DSW`). Without KLDACPI.ELF this is skipped.
3. The driver containers stop (`KldSupervisor::Hold`). Native drivers follow: NIC, USB,
   SATA (cache flushed, heads parked), NVMe (shutdown notice). Reads and writes that come
   now wait at a gate until the disk is back.
4. Interrupt 0x43 stops every cpu. Each saves its registers, MSRs, MTRRs and local APIC
   and halts, at whatever point it was, also in the middle of kernel code. From here on
   no lock may be taken, because a halted cpu may hold it.
5. The boot cpu saves PCI config space, the I/O APICs and the 8259, puts 0x8000 (the ap
   trampoline) into the FACS waking vector and writes SLP_TYP and SLP_EN.
6. The firmware wakes it at the trampoline in real mode. It loads its state, sets the TSC
   forward so that no clock runs backwards, puts PCI and the interrupt controllers back
   and starts the other cpus with INIT-SIPI at the same trampoline.
7. Native drivers start, then `_WAK`, the IOMMU, and last the driver containers.
8. The wall clock follows the CMOS clock. The kernel's own clock does not count the sleep.

The clock's alarm wakes the machine for an alarm or a timer of the Clock app.

It is refused, with a line in the log, when the firmware has no S3, a Linux guest runs, a
driver container does not stop, an AMD IOMMU is on (its way back is not written) or no
driver can set the picture again: a firmware picture is gone after S3, only the graphics
container (or QEMU's plain card) brings it back.

Not done: devices on a USB disk stay unplugged and plugged again as far as programs see
it, the PCIe extended capabilities (LTR, L1 substates) stay at their reset values.

### What S0ix needs

1. Every device in D3: NVMe, xHCI, NIC, Wi-Fi, audio, both graphics cards. One device in
   D0 keeps the package awake.
2. All cpus in the deepest `MWAIT` state with the tick stopped. Kurono idles with `hlt`.
3. The low power idle `_DSM` (screen off, entry, exit) called by the ACPI container.
4. Wake sources armed: the SCI for lid and power button, the keyboard, the CMOS alarm.
5. The residency counter read after the wake, to see that the state was reached.

## Tests

`kurono.powertest=STEP+STEP+...` drives the same entry points as the hardware. The steps
are listed in `screen_power.cpp`. Example:

```
kurono.powertest=lid:1+lid:0+want:off+lid:1+want:locked
```

Sleep in QEMU, twice, with a write and a read of the disk between:

```
kurono.sleep=s3 kurono.s3.wake=5 kurono.powertest=disk:1+sleep+wait:15+disk:2+sleep+wait:15+disk:3
```

`[s3]` lines name every phase. `system_wakeup` in the QEMU monitor is a person's wake.

`kurono.idleoff=0` turns the idle timer off for one boot. A boot with `kurono.gui.run=` has
it off too, so that a test keeps its picture.
