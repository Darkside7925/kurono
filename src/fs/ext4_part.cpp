#include "ext4_part.h"
#include "../drivers/blockdev.h"
#include "../drivers/serial.h"
#include "../kernel/heap.h"

// see ext4_part.h. one pass per registered disk; the first match wins.

namespace {

    inline uint32_t rd32(const uint8_t* p) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    inline uint64_t rd64(const uint8_t* p) {
        return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
    }

    // gpt entry name is 36 utf-16le chars; keep the ascii low byte of each.
    void name_of(const uint8_t* e, char* out, int cap) {
        int q = 0;
        for (; q < 36 && q < cap - 1; q++) {
            uint16_t c = (uint16_t)(e[56 + q * 2] | (e[57 + q * 2] << 8));
            if (!c) break;
            out[q] = (c < 128) ? (char)c : '?';
        }
        out[q] = 0;
    }

    bool name_is(const char* nm, const char* want) {
        if (!want) return true;
        int i = 0;
        for (; want[i]; i++) if (nm[i] != want[i]) return false;
        return nm[i] == 0;
    }

    // does this partition start with an ext4 superblock? read 2 bytes of s_magic
    // at part_off + 1024 + 56 through the registry (block layer bounds apply).
    bool has_ext4(BlockDevice* d, int bd, uint64_t start_lba) {
        uint64_t off = start_lba * (uint64_t)d->sector_size + 1024 + 56;
        uint16_t magic = 0;
        return BlockDev::ReadBytes(bd, off, 2, &magic) && magic == 0xEF53;
    }

    int scan_disk(int bd, const char* want, Ext4PartLoc* out, uint8_t* sec) {
        BlockDevice* d = BlockDev::Get(bd);
        if (!d) return -1;
        const uint32_t ss = d->sector_size;
        if (ss < 512 || ss > 4096) return -1;
        if (!BlockDev::Read(bd, 1, 1, sec)) return -1;
        static const char sig[8] = { 'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T' };
        for (int i = 0; i < 8; i++) if (sec[i] != (uint8_t)sig[i]) return -1;
        const uint64_t ent = rd64(sec + 72);
        uint32_t ne = rd32(sec + 80);
        uint32_t es = rd32(sec + 84);
        if (es < 128 || es > 512 || (es & (es - 1)) || (ss % es) || ne == 0 || ent < 2 ||
            ent >= d->capacity_lba)
            return -1;
        if (ne > 1024) ne = 1024;
        const uint32_t per = ss / es;
        for (uint32_t ei = 0; ei < ne; ei++) {
            uint64_t lba = ent + ei / per;
            if (!BlockDev::Read(bd, lba, 1, sec)) return -1;
            const uint8_t* e = sec + (ei % per) * es;
            bool used = false;
            for (int q = 0; q < 16; q++) if (e[q]) { used = true; break; }
            if (!used) continue;
            uint64_t start = rd64(e + 32), last = rd64(e + 40);
            if (last < start) continue;
            if (start >= d->capacity_lba) continue;
            char nm[37];
            name_of(e, nm, sizeof(nm));
            if (!name_is(nm, want)) continue;
            if (!has_ext4(d, bd, start)) continue;
            uint64_t sectors = last - start + 1;
            if (start + sectors > d->capacity_lba) sectors = d->capacity_lba - start;
            if (out) {
                out->bd = bd;
                out->start_lba = start;
                out->sectors = sectors;
                out->sector_size = ss;
                int i = 0;
                for (; nm[i] && i < (int)sizeof(out->name) - 1; i++) out->name[i] = nm[i];
                out->name[i] = 0;
            }
            return 0;
        }
        return -1;
    }
}

int Ext4Part::FindNamed(const char* want, Ext4PartLoc* out) {
    uint8_t* sec = (uint8_t*)KernelHeap::Alloc(4096);
    if (!sec) return -1;
    int found = -1;
    for (int bd = 0; bd < BlockDev::Count() && found != 0; bd++) {
        BlockDevice* d = BlockDev::Get(bd);
        if (!d || !d->present) continue;
        found = scan_disk(bd, want, out, sec);
    }
    KernelHeap::Free(sec);
    if (found == 0 && out) {
        SerialLogger::Log("[ext4part] ");
        SerialLogger::Log(out->name[0] ? out->name : "(unnamed)");
        SerialLogger::Log(" on ");
        SerialLogger::Log(BlockDev::Get(out->bd) ? BlockDev::Get(out->bd)->name : "?");
        SerialLogger::Log(" @lba ");
        SerialLogger::LogHex64(out->start_lba);
        SerialLogger::Log(" (");
        SerialLogger::LogDec((int)(out->sectors * (uint64_t)out->sector_size / (1024u * 1024u)));
        SerialLogger::Log(" MiB)\r\n");
    }
    return found;
}

// end of file.
