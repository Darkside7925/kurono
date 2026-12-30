Debian-guest audio capture rig (qemu + kvm + nested vt-x, hda output into a wav).
1. disk.img: gpt disk with a KURONO fat32 partition holding DEBIAN.IMG (one contiguous file),
   DEBKERN.BIN, DEBINIT.BIN, KURONO.LOG, KURONO.KFS. Put autotest.sh into the guest image
   (debugfs on a copy with the journal removed: tune2fs -O ^has_journal first, or the journal
   replay undoes the write) as /root/autotest.sh and add "/root/autotest.sh &" to
   /usr/sbin/kurono-init; it plays /root/tone20.wav (20 s, 440 Hz, 48 kHz) idle and with
   4 busy loops.
2. T=<dir> ./run.sh TAG kurono_base.elf 120 "kurono.vaudio.trace=1"
3. python3 an.py <dir>/TAG.wav : per tone segment duration, frequency, dropouts, clicks.
The trace lines ([vaudio-t]) show the vm thread pump gap, the audio process pump gap
(apump_gapmax_ms), the backend queue (be_q) and every guest exit longer than 20 ms.
