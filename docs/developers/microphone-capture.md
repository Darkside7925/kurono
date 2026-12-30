# Microphone sample loss came from the test rig

The rig's microphone is an ALSA `file` input over a `null` device, and nothing clocks it: in
Kurono the capture DMA delivered 1.35 MB a second (7 times real time). With QEMU's clocked
`-audiodev none` it delivers exactly 192,000 bytes a second. Kurono's record stream takes 48,000
frames a second, so most of the file is dropped, which showed as 449 Hz for 440 and about 40
breaks a second. A plain Linux `arecord` in the same QEMU showed none because it takes every
frame it is given, however fast, so that comparison did not prove what it seemed to.

So: no fault is known in Kurono's HDA capture, and the rig can only check that sound arrives, not
its pitch or breaks. A clocked source with a known signal (a loopback device, or a real machine)
is needed for that.
