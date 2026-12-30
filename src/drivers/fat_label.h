#pragma once
// the name of a fat32 volume as windows shows it: the volume label entry in the root directory.
// windows writes "NO NAME" into the boot sector and keeps the real label only there.
#include <stdint.h>
#include "blockdev.h"

//  start_lba in sectors of ssz bytes. false: no fat32 there, or no label entry.
inline bool Fat32RootLabel(int dev, uint64_t start_lba, uint32_t ssz, char out[12]) {
    uint8_t s[512];
    out[0] = 0;
    const uint64_t base = start_lba * (uint64_t)ssz;
    if (!BlockDev::ReadBytes(dev, base, 90, s)) return false;
    for (int k = 0; k < 8; k++) if (s[82 + k] != (uint8_t)"FAT32   "[k]) return false;
    const uint32_t bps = (uint32_t)(s[11] | (s[12] << 8)), spc = s[13], reserved = (uint32_t)(s[14] | (s[15] << 8)), fats = s[16];
    const uint32_t fat_size = (uint32_t)s[36] | ((uint32_t)s[37] << 8) | ((uint32_t)s[38] << 16) | ((uint32_t)s[39] << 24);
    const uint32_t root = (uint32_t)s[44] | ((uint32_t)s[45] << 8) | ((uint32_t)s[46] << 16) | ((uint32_t)s[47] << 24);
    if (bps < 512 || bps > 4096 || !spc || !fats || !fat_size || root < 2) return false;
    //  the first cluster of the root directory is where a label is written
    const uint64_t dir = base + ((uint64_t)reserved + (uint64_t)fats * fat_size + (uint64_t)(root - 2) * spc) * bps;
    for (uint32_t at = 0; at < spc * bps; at += 512) {
        if (!BlockDev::ReadBytes(dev, dir + at, 512, s)) return false;
        for (int o = 0; o < 512; o += 32) {
            const uint8_t* e = s + o;
            if (e[0] == 0) return false;
            if (e[0] == 0xE5 || e[11] == 0x0F || !(e[11] & 0x08)) continue;
            int n = 11;
            while (n > 0 && e[n - 1] == ' ') n--;
            for (int k = 0; k < n; k++) out[k] = (char)e[k];
            out[n] = 0;
            return n > 0;
        }
    }
    return false;
}
