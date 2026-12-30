#pragma once
//  datafs self-test entry (src/kernel/datafs_runner.cpp). Registered by one line in
//  kurono_kernel.cpp next to the ext4test runner, behind kurono.datafstest=1, QEMU
//  disks only. Never returns.
[[noreturn]] void DataFsRunnerEntry();
// end
