#pragma once
// kurono.mkfstest=1: QEMU-only boot runner that formats a GPT partition named
// KURONO-LINUX from the kernel with Ext4Mkfs, then exercises EXT4TEST + bench
// on the fresh volume.
//
// Call MkfsRunnerMaybeSpawn() once at boot: it does nothing unless the boot
// cmdline carries kurono.mkfstest=1, in which case it spawns the runner
// process, which formats, tests and then idles for the host to e2fsck the disk.
void MkfsRunnerMaybeSpawn();
