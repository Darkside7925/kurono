#pragma once
// runs /usr/bin/mmaptest on a QEMU ext4 test volume (kurono.mmaptest=1).
// The runner has its own file, so kurono_kernel.cpp only needs one SpawnKernelProcess line.

// true when kurono.mmaptest=1 is on the boot cmdline.
bool mmap_runner_wanted();

// [[noreturn]]: mounts the volume, runs the test, prints MMAPTEST: PASS|FAIL, idles.
void mmap_runner_entry();
