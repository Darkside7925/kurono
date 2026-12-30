#pragma once
#include "../kernel/types.h"

//  fat32_bench - headless FAT32 throughput benchmark, the FAT32 leg of the
//  ext4/KFS comparison the ext4 track needs. Gated behind kurono.fat32bench=1
//  (parsed in kurono_kernel.cpp). It mounts an attached raw FAT32 volume
//  (mkfs.vfat; found by its BPB fs_type "FAT32", as a qemu sata disk) and runs
//  the same workload as Ext4Bench so the numbers are comparable:
//
//    - sequential write/read MB/s of one 32 MB file
//    - small-file create+write throughput (512 x 512 B)
//    - small-file random read IOPS (2000 reads)
//    - directory listing time
//
//  FAT32 has no unlink in this driver, so the benchmark leaves what it made on
//  a throwaway test image. It refuses a non-qemu disk because it writes hard.
//  Same rdtsc timing and integer-only math as KfsBench/Ext4Bench (no SSE).
//

class Fat32Bench {
public:
    //  run the suite against the mounted FAT32 volume. false if not mounted.
    static bool Run();
};
