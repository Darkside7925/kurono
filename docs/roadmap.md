# Roadmap

What comes next, in the order I would like to do it. There are no dates here. I work on this alone, next to other things, and what breaks on a real machine always goes first.

## Before the first release

Kintsugi will be version 1.0. Until then the numbers just count up; this is 0.7.9.

- **Stability.** Long runs without a freeze, on both laptops, with Firefox and a guest open. A drive or a memory that is full should end in a message, never in lost work.
- **A setup that cannot be used wrongly.** It should always leave enough room for your files, and explain every partition it makes.
- **Firefox with its sandbox.** It works today, but without that protection it is not the place for your bank.
- **Updates everybody gets.** The signed update over the internet works. What is missing is a list of what changed, shown before you install it.
- **Secure Boot.** Kurono needs it switched off for now.

## Hardware

- **3D on the graphics chip.** The Intel driver is built as a container and has only met a simulated card. Until it runs on the real one, the processor draws everything.
- **More touchpads.** The one in my laptop works. The next one is a 12th generation Intel laptop, where the pins of the touchpad are wired differently.
- **Wi-Fi with WPA3 only.**
- **AMD.** Nobody has started Kurono on an AMD machine yet.
- **Battery level and sleep.**
- **Printers and Bluetooth** beyond the few devices I have here.

## Later

- **Moving into Kurono.** Taking your files, browser profile and Wi-Fi over from the Windows or Linux beside it.
- **Guests as ordinary programs.** Alpine and Debian in the task manager, sharing the devices Kurono already drives.
- **Windows programs.** Not started, and a very big job.
- **ARM.** Also not started.

[STATUS](../STATUS.md) says what works today and where it was tried.
