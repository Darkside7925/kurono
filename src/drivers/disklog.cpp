#include "../kernel/kcrash.h"   // KPanicLog
#include "../system/freezerec.h"   // freeze recorder monitor
#include "disklog.h"
#include "media_fat.h"   // long-name MEDIA FAT32 edits, also host tested
#include "../system/update_set.h"
#include "blockdev.h"   // DATAFS.CFG: the nvme BlockDev index for KURONO-DATA
#include "nvme.h"
#include "usb.h"
#include "ahci.h"
#include "../system/kbackup_vol.h"   // a halted cpu may hold a sata port lock.
#include "serial.h"
#include "../kernel/pmm.h"
#include "../kernel/heap.h"      // root file extent cache
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"
#include "../system/power.h"   // power actions + autosave are also driven from this worker
#include "hwinfo.h"
#include "timer.h"   // panic flush wait
#include "../linux/linux_syscall.h"   // kurono.usnap thread snapshots

// see disklog.h. everything here reads/writes through one pmm bounce buffer,
// page aligned and identity mapped, like persist.cpp. all offsets inside the
// partition are kept in BYTES and only turned into device lbas at the edge,
// so a 4k-lba ssd and a 512-byte fat sector size mix correctly.

namespace {
    const uint32_t BOUNCE = 256u * 1024u;

    uint8_t*  g_buf      = nullptr;
    uint32_t  g_lbasz    = 512;
    uint32_t  g_vol_gen  = 1;      // which volume a file position belongs to
    uint64_t  g_part_lo  = 0;      // partition first lba
    uint64_t  g_part_end = 0;      // partition end lba, exclusive
    bool      g_closed   = false;     // the setup took the partition over
    bool      g_window   = false;
    bool      g_narrowed = false;  // Init has cut the write window down; never widen it again

    // backend: the nvme disk (installed system) or the live usb stick's KURONO
    // partition (kurono.liveusb=1). every disk read/write in this file goes
    // through the helpers below, so the root files, log, KBOOT/KPANIC records,
    // firmware store and KFS all work on the stick.
    enum { BE_NONE = 0, BE_NVME = 1, BE_USB = 2 };
    int       g_be = BE_NONE;
    bool      g_live = false;
    int       g_usb_bd = -1;
    char      g_usb_name[16];
    int       g_usb_gid = -1;

    int usb_blockdev() {
        int idx = g_usb_bd;
        BlockDevice* bd = idx >= 0 ? BlockDev::Get(idx) : nullptr;
        if (bd && bd->present && bd->name[0] == g_usb_name[0]) {
            bool same = true;
            for (int i = 0; i < 15 && (bd->name[i] || g_usb_name[i]); i++)
                if (bd->name[i] != g_usb_name[i]) { same = false; break; }
            if (same) return idx;
        }
        for (int i = 0; i < BlockDev::Count(); i++) {
            bd = BlockDev::Get(i);
            if (!bd || !bd->present) continue;
            bool same = true;
            for (int k = 0; k < 15 && (bd->name[k] || g_usb_name[k]); k++)
                if (bd->name[k] != g_usb_name[k]) { same = false; break; }
            if (same) { g_usb_bd = i; return i; }
        }
        return -1;
    }

    bool be_read(uint64_t lba, uint32_t count, void* buf) {
        if (g_be == BE_NVME) return NVMe::Read(lba, count, buf);
        if (g_be == BE_USB) {
            int idx = usb_blockdev();
            if (idx < 0) { SerialLogger::Log("[disklog] be_read: usb blockdev lost\r\n"); return false; }
            bool ok = BlockDev::Read(idx, lba, count, buf);
            if (!ok) {
                BlockDevice* bd = BlockDev::Get(idx);
                static int once = 0;
                if (once++ < 12) {
                    SerialLogger::Log("[disklog] be_read FAIL idx="); SerialLogger::LogDec(idx);
                    SerialLogger::Log(" cap="); SerialLogger::LogHex64(bd ? bd->capacity_lba : 0);
                    SerialLogger::Log(" lba="); SerialLogger::LogHex64(lba);
                    SerialLogger::Log(" n="); SerialLogger::LogDec((int)count); SerialLogger::Log("\r\n");
                }
            }
            return ok;
        }
        return false;
    }
    bool be_write(uint64_t lba, uint32_t count, const void* buf) {
        if (g_be == BE_NVME) return NVMe::Write(lba, count, buf);
        if (g_be == BE_USB) {
            if (!g_window || count == 0 || lba < g_part_lo || lba + count < lba || lba + count > g_part_end) {
                SerialLogger::Log("[disklog] REFUSED a write outside the KURONO partition\r\n");
                return false;
            }
            int idx = usb_blockdev();
            if (idx < 0) return false;
            return BlockDev::Write(idx, lba, count, buf);
        }
        return false;
    }
    bool be_flush() {
        if (g_be == BE_NVME) return NVMe::Flush();
        if (g_be == BE_USB) {
            int idx = usb_blockdev();
            return idx >= 0 && BlockDev::Flush(idx);
        }
        return false;
    }
    void be_window(int which, uint64_t lo, uint64_t end) {
        if (g_be != BE_NVME) return;
        switch (which) {
            case 1: NVMe::SetWriteWindow(lo, end); break;
            case 2: NVMe::SetWriteWindow2(lo, end); break;
            case 3: NVMe::SetWriteWindow3(lo, end); break;
            case 5: NVMe::SetWriteWindow5(lo, end); break;
            default: break;
        }
    }
    uint64_t be_capacity() {
        if (g_be == BE_NVME) return NVMe::GetCapacityLBA();
        if (g_be == BE_USB) {
            int idx = usb_blockdev();
            BlockDevice* bd = idx >= 0 ? BlockDev::Get(idx) : nullptr;
            return bd ? bd->capacity_lba : 0;
        }
        return 0;
    }

    bool      g_ready    = false;
    uint64_t  g_file_lba = 0;      // device lba of KURONO.LOG's first byte
    uint32_t  g_file_len = 0;      // bytes, whole lbas only
    uint64_t  g_done     = 0;      // stream bytes already on disk in full lbas
    // the log file layout. bytes before the head stay at the same offsets and are never
    // overwritten, and the rest goes round a ring so a long session keeps its boot and newest part.
    uint32_t  g_head     = 0;
    uint32_t  g_ring     = 0;
    uint64_t  g_lost     = 0;      // stream bytes the ring overran before they reached disk
    uint64_t  g_lost_said = 0;
    const uint32_t STREAM_RING = 4u * 1024u * 1024u;   // in-memory session ring
    volatile uint32_t g_busy = 0;  // a flush is in flight (worker vs panic)
    // why the log is or is not running, shown on screen at boot.
    const char* g_status = "not started";
    char g_status_buf[64];

    uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
    uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
    uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
    void wr16le(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
    void wr32le(uint8_t* p, uint32_t v) {
        p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
    }

    bool ensure_buf() {
        if (!g_buf) g_buf = (uint8_t*)PMM::AllocBytes(BOUNCE);
        return g_buf != nullptr;
    }

    // read len bytes at byte offset off from the start of the DISK into out
    // (out may alias g_buf only when it is g_buf itself).
    bool disk_read(uint64_t off, uint32_t len, uint8_t* out) {
        uint64_t lba  = off / g_lbasz;
        uint32_t skip = (uint32_t)(off % g_lbasz);
        uint32_t n    = (skip + len + g_lbasz - 1) / g_lbasz;
        if ((uint64_t)n * g_lbasz > BOUNCE) return false;
        if (!be_read(lba, n, g_buf)) return false;
        if (out != g_buf || skip) {
            for (uint32_t i = 0; i < len; i++) out[i] = g_buf[skip + i];
        }
        return true;
    }

    // fat32 geometry of the KURONO partition, in bytes from the disk start.
    uint64_t f_fat_off  = 0;
    uint64_t f_data_off = 0;
    uint32_t f_clus     = 0;       // bytes per cluster
    uint32_t f_root     = 0;
    // first cluster to consider when allocating: files are written in
    // increasing order, so rescanning from cluster 2 for every delivered asset
    // walked a million fat entries each time.
    uint32_t g_alloc_hint = 2;
    // bpb fields needed to allocate clusters in the root (write path)
    uint32_t f_totsec   = 0;
    uint32_t f_nfats    = 0;
    uint32_t f_bps      = 0;
    uint32_t f_spc      = 0;
    uint32_t f_rsvd     = 0;
    uint32_t f_fsinfo   = 0;       // fsinfo sector number, 0 = none
    uint32_t f_bkboot   = 0;       // backup boot sector number, 0 = none
    uint64_t f_fatsz    = 0;       // bytes per fat copy

    // one 4k window of the fat is cached so walking a multi-gb file's chain
    // costs one read per 1024 entries instead of one per entry.
    uint8_t  g_fat_win[4096];
    uint64_t g_fat_win_off = ~0ull;

    uint32_t fat_next(uint32_t c) {
        uint64_t eoff = f_fat_off + (uint64_t)c * 4u;
        uint64_t woff = eoff & ~4095ull;
        if (woff != g_fat_win_off) {
            if (!disk_read(woff, 4096, g_fat_win)) return 0x0FFFFFFFu;
            g_fat_win_off = woff;
        }
        return rd32(g_fat_win + (eoff - woff)) & 0x0FFFFFFFu;
    }
    uint64_t clus_off(uint32_t c) { return f_data_off + (uint64_t)(c - 2) * f_clus; }

    // the kfs backing file, found by Init (device lba, bytes, whole lbas).
    uint64_t  g_kfs_lba    = 0;
    // guest vm disk images (ALPINE.IMG, DEBIAN.IMG) found by Init: extent or
    // 0, plus why not (1 missing, 2 fragmented, 3 misaligned)
    // part: the extent is the guest's own gpt partition (LXSETUP.CFG disk=partition),
    // not a file; the file lookups leave such an entry alone
    struct GuestImg { char name83[11]; uint64_t lba, len; int why; bool part; };
    GuestImg  g_guest_img[2] = {
        { { 'A','L','P','I','N','E',' ',' ','I','M','G' }, 0, 0, 1, false },
        { { 'D','E','B','I','A','N',' ',' ','I','M','G' }, 0, 0, 1, false },
    };
    uint64_t  g_kfs_len    = 0;
    const char* g_kfs_status = "KURONO partition not opened";

    // look up a named 8.3 file in the KURONO root, require it to be one
    // contiguous cluster run and return its device lba + whole-cluster length.
    // 0 ok, 1 missing/empty, 2 fragmented, 3 misaligned or outside the partition.
    // reads only. needs the f_* geometry set up by Init.
    // small: a file of less than a cluster too (KBOOT.CFG), its cluster is the length
    int find_root_file(const char* name83, uint64_t* out_lba, uint64_t* out_len, bool small = false) {
        uint32_t first = 0, size = 0;
        uint32_t c = f_root;
        for (int guard = 0; guard < 4096 && c >= 2 && c < 0x0FFFFFF8u && !first; guard++) {
            uint8_t* d = g_buf;
            if (!disk_read(clus_off(c), f_clus, d)) return 1;
            bool end = false;
            for (uint32_t o = 0; o + 32 <= f_clus; o += 32) {
                uint8_t* ent = d + o;
                if (ent[0] == 0) { end = true; break; }
                if (ent[0] == 0xE5 || ent[11] == 0x0F || (ent[11] & 0x18)) continue;
                bool m = true;
                for (int k = 0; k < 11; k++) if (ent[k] != (uint8_t)name83[k]) { m = false; break; }
                if (!m) continue;
                first = ((uint32_t)rd16(ent + 20) << 16) | rd16(ent + 26);
                size  = rd32(ent + 28);
                break;
            }
            if (first || end) break;
            c = fat_next(c);
        }
        if (small && size && size < f_clus) size = f_clus;
        if (first < 2 || size < f_clus) return 1;
        // a file must be one contiguous run so the writer can treat it as a
        // flat lba range. a fresh fsutil createnew on an empty volume always is.
        uint32_t nclus = size / f_clus;
        for (uint32_t i = 0; i + 1 < nclus; i++) {
            if (fat_next(first + i) != first + i + 1) return 2;
        }
        uint64_t foff = clus_off(first);
        uint64_t flen = (uint64_t)nclus * f_clus;
        if (foff % g_lbasz || flen % g_lbasz) return 3;
        uint64_t flba = foff / g_lbasz;
        if (flba < g_part_lo || flba + flen / g_lbasz > g_part_end) return 3;
        *out_lba = flba; *out_len = flen;
        return 0;
    }

    // is the fat32 volume at partition lba plo labelled KURONO? checks the
    // boot sector label AND the root directory's volume-label entry: windows
    // writes "NO NAME" into the boot sector and keeps the real label only in
    // the root dir, so the boot-sector check alone never matched a partition
    // formatted by windows.
    bool fat32_label_is_kurono(uint64_t plo) {
        uint8_t bs[90];
        if (!disk_read(plo * g_lbasz, 90, bs)) return false;
        const char fs[8] = { 'F','A','T','3','2',' ',' ',' ' };
        for (int k = 0; k < 8; k++) if (bs[82 + k] != (uint8_t)fs[k]) return false;
        static const char lab[11] = { 'K','U','R','O','N','O',' ',' ',' ',' ',' ' };
        bool bpb = true;
        for (int k = 0; k < 11; k++) if (bs[71 + k] != (uint8_t)lab[k]) { bpb = false; break; }
        if (bpb) return true;
        uint32_t bps = rd16(bs + 11), spc = bs[13], rsvd = rd16(bs + 14), nfats = bs[16];
        uint32_t fatsz = rd32(bs + 36), root = rd32(bs + 44);
        if (bps < 512 || bps > 4096 || spc == 0 || nfats == 0 || fatsz == 0 || root < 2) return false;
        uint32_t clus = bps * spc;
        if (clus > BOUNCE) return false;
        uint64_t data = plo * g_lbasz + ((uint64_t)rsvd + (uint64_t)nfats * fatsz) * bps;
        // the label entry lives in the root dir's first cluster on a windows format
        if (!disk_read(data + (uint64_t)(root - 2) * clus, clus, g_buf)) return false;
        for (uint32_t o = 0; o + 32 <= clus; o += 32) {
            const uint8_t* ent = g_buf + o;
            if (ent[0] == 0) break;
            if (ent[0] == 0xE5 || ent[11] == 0x0F || (ent[11] & 0x08) == 0) continue;
            bool m = true;
            for (int k = 0; k < 11; k++) if (ent[k] != (uint8_t)lab[k]) { m = false; break; }
            if (m) return true;
        }
        return false;
    }
}

static void resolve_guest_part();   // the guest's own partition, defined by GuestImage
static void resolve_datafs_part();  // DATAFS.CFG: the KURONO-DATA ext4 partition

void DiskLog::SetLiveUsb(bool on) {
    g_live = on;
    if (on) { g_be = BE_USB; g_status = "live usb stick: looking for its KURONO partition"; }
    else if (g_be == BE_USB) g_be = BE_NONE;
}

bool DiskLog::LiveUsb() { return g_live; }

// the live stick: a usb mass-storage disk whose FAT32 KURONO partition carries
// LIVEUSB.TXT in its root. exactly one such stick, or nothing is opened.
static bool find_usb_stick() {
    if (!ensure_buf()) { g_status = "no bounce buffer"; return false; }
    int hit_bd = -1, hit_gid = -1;
    uint64_t hit_lo = 0, hit_end = 0;
    uint32_t hit_ss = 512;
    int hits = 0;
    for (int i = 0; i < BlockDev::Count(); i++) {
        BlockDevice* bd = BlockDev::Get(i);
        if (!bd || !bd->present) continue;
        const char* drv = bd->driver;
        if (!(drv[0] == 'u' && drv[1] == 's' && drv[2] == 'b')) continue;
        int gid = (int)(intptr_t)bd->ctx;
        uint64_t lo = 0, end = 0;
        if (!USB::MsdKuronoWindow(gid, &lo, &end)) continue;
        if (end <= lo || end > bd->capacity_lba) continue;
        BkVol::Vol v;
        const char* why = "";
        if (!BkVol::Open(&v, i, lo, end - lo, false, &why)) {
            SerialLogger::Log("[disklog] live stick: KURONO volume did not open: ");
            SerialLogger::Log(why ? why : "?"); SerialLogger::Log("\r\n");
            continue;
        }
        BkVol::Ent e;
        int f = BkVol::Find(&v, v.root, "LIVEUSB TXT", &e);
        BkVol::Close(&v);
        if (f != 0) continue;
        hits++;
        hit_bd = i; hit_gid = gid; hit_lo = lo; hit_end = end;
        hit_ss = bd->sector_size ? bd->sector_size : 512;
        // remember the name for lookups after blocks shift (hot-unplug)
        int k = 0;
        for (; k < 15 && bd->name[k]; k++) g_usb_name[k] = bd->name[k];
        g_usb_name[k] = 0;
    }
    if (hits != 1) {
        SerialLogger::Log(hits ? "[disklog] live stick: more than one LIVEUSB.TXT KURONO volume, not opening\r\n"
                               : "[disklog] live stick: no usb KURONO volume with LIVEUSB.TXT\r\n");
        g_status = hits ? "live stick: more than one live KURONO volume" : "live stick: no live KURONO volume";
        return false;
    }
    if (hit_ss < 512 || hit_ss > 4096) hit_ss = 512;
    if (g_part_end && (g_part_lo != hit_lo || g_part_end != hit_end)) __atomic_add_fetch(&g_vol_gen, 1u, __ATOMIC_ACQ_REL);
    g_be = BE_USB;
    g_usb_bd = hit_bd;
    g_usb_gid = hit_gid;
    g_lbasz = hit_ss;
    g_part_lo = hit_lo; g_part_end = hit_end;
    g_window = true;
    g_status = "live usb stick: partition found, log file not opened yet";
    USB::SetLiveWindow(hit_gid, hit_lo, hit_end);
    SerialLogger::Log("[disklog] live usb stick: KURONO partition lba ");
    SerialLogger::LogHex64(hit_lo); SerialLogger::Log(" - "); SerialLogger::LogHex64(hit_end);
    SerialLogger::Log(" on "); SerialLogger::Log(g_usb_name);
    SerialLogger::Log(" (only this partition may be written)\r\n");
    return true;
}

bool DiskLog::FindKuronoWindow() {
    if (g_closed) return false;
    if (g_live) {
        if (g_window && g_be == BE_USB) return true;
        return find_usb_stick();
    }
    g_be = BE_NVME;
    if (!NVMe::IsDetected()) { g_status = "nvme not detected"; return false; }
    if (!ensure_buf()) { g_status = "no dma buffer"; return false; }
    g_lbasz = NVMe::GetLBASize();
    if (g_lbasz < 512 || g_lbasz > 4096) g_lbasz = 512;

    uint8_t hdr[92];
    if (!disk_read((uint64_t)g_lbasz, 92, hdr)) { g_status = "nvme READ FAILED (gpt header)"; return false; }
    const char sig[8] = { 'E','F','I',' ','P','A','R','T' };
    for (int i = 0; i < 8; i++) if (hdr[i] != (uint8_t)sig[i]) {
        SerialLogger::Log("[disklog] nvme has no gpt, staying read-only\r\n");
        g_status = "no gpt signature at lba 1 (wrong lba size or read garbage)";
        return false;
    }
    uint64_t ent_lba = rd64(hdr + 72);
    uint32_t nent    = rd32(hdr + 80);
    uint32_t esz     = rd32(hdr + 84);
    if (esz < 128 || esz > 512 || nent == 0 || nent > 256) { g_status = "bad gpt entry table"; return false; }

    static const char want[] = "KURONO";
    int hits = 0;
    uint64_t lo = 0, end = 0;
    for (uint32_t i = 0; i < nent; i++) {
        uint8_t e[128];
        if (!disk_read(ent_lba * g_lbasz + (uint64_t)i * esz, 128, e)) { g_status = "nvme READ FAILED (gpt entries)"; return false; }
        bool used = false;
        for (int k = 0; k < 16; k++) if (e[k]) { used = true; break; }
        if (!used) continue;
        // name is utf-16le at +56, 36 code units, zero padded. exact match only.
        bool match = true;
        for (int k = 0; k < 36; k++) {
            uint16_t ch = rd16(e + 56 + k * 2);
            uint16_t w  = (k < 6) ? (uint16_t)want[k] : 0;
            if (ch != w) { match = false; break; }
        }
        if (!match) {
            // windows cannot set a gpt partition name, but it can format fat32
            // with a volume label. so a fat32 partition labelled KURONO counts
            // too. still exactly one match overall, or nothing is writable.
            uint64_t plo = rd64(e + 32);
            if (!fat32_label_is_kurono(plo)) continue;
        }
        hits++;
        lo  = rd64(e + 32);
        end = rd64(e + 40) + 1;
    }
    if (hits != 1 || end <= lo || end > be_capacity()) {
        SerialLogger::Log("[disklog] no single gpt partition named KURONO, staying read-only\r\n");
        {
            const char* m = "KURONO partitions found: ";
            int n = 0;
            while (m[n]) { g_status_buf[n] = m[n]; n++; }
            g_status_buf[n++] = (char)('0' + (hits > 9 ? 9 : hits));
            g_status_buf[n] = 0;
            g_status = g_status_buf;
        }
        return false;
    }
    if (g_part_end && (g_part_lo != lo || g_part_end != end)) __atomic_add_fetch(&g_vol_gen, 1u, __ATOMIC_ACQ_REL);
    g_part_lo = lo; g_part_end = end; g_window = true;
    g_status = "partition found, log file not opened yet";
    // a second call (the boot retry) must not re-widen a window Init already cut down to the
    // two files; the partition-wide window only exists until the first Init narrows it.
    if (!g_narrowed) {
        be_window(1, lo, end);
        SerialLogger::Log("[disklog] write window = KURONO partition lba ");
        SerialLogger::LogHex64(lo); SerialLogger::Log(" - "); SerialLogger::LogHex64(end);
        SerialLogger::Log("\r\n");
    }
    return true;
}

// the other systems' partitions on the nvme disk become never-write (nvme.h,
// drivers/foreign_parts.h), minus the open KURONO partition. run at boot right
// after FindKuronoWindow, before anything writes.
int DiskLog::ProtectForeignPartitions() {
    if (!NVMe::IsDetected()) return -1;
    if (DiskLog::LiveUsb()) return NVMe::ScanForeign(0, 0);   // every nvme partition is foreign on a live stick
    uint64_t klo = 0, kend = 0;
    if (!DiskLog::PartitionRange(&klo, &kend)) klo = kend = 0;
    return NVMe::ScanForeign(klo, kend);
}

// 8.3 base name from kurono.logname, blank = KURONO.LOG.
static char g_alt_name[11] = { ' ',' ',' ',' ',' ',' ',' ',' ','L','O','G' };
void DiskLog::SetLogName(const char* base) {
    for (int k = 0; k < 8; k++) g_alt_name[k] = ' ';
    if (!base) return;
    for (int k = 0; k < 8 && base[k] && base[k] != ' ' && base[k] != '.'; k++) {
        char c = base[k];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) { for (int j = 0; j < 8; j++) g_alt_name[j] = ' '; return; }
        g_alt_name[k] = c;
    }
}

// the log of a kernel on trial (disklog.h)
static char g_trial_slot[32];
static bool g_trial_swap = false;
static const char TRIAL83[12] = "KTRIAL  LOG";
void DiskLog::SetTrial(const char* slot, bool swapped) {
    int i = 0;
    for (; slot && slot[i] && i < 31; i++) g_trial_slot[i] = slot[i];
    g_trial_slot[i] = 0;
    g_trial_swap = swapped;
}
static bool on_trial() {
    if (g_trial_swap) return true;
    if (!g_trial_slot[0]) return false;
    // the slot that KBOOT.CFG has on trial (system/bootcfg.cpp: 'KBOT', the name at 52)
    static const char boot83[12] = "KBOOT   CFG";
    uint64_t lba = 0, len = 0;
    uint8_t b[512];
    if (find_root_file(boot83, &lba, &len, true) != 0 || len < 512 || !disk_read(lba * g_lbasz, 512, b)) return false;
    if (rd32(b) != 0x544F424Bu || !b[52]) return false;
    for (int i = 0; i < 31; i++) { if ((char)b[52 + i] != g_trial_slot[i]) return false; if (!b[52 + i]) break; }
    return true;
}
void DiskLog::PrepareTrialLog() {
    static const char note[] = "the kernel on trial has written nothing: it stopped before its log was open\r\n";
    if (!g_ready) return;
    uint64_t size = 0;
    int rc = StatRootFile(TRIAL83, &size);
    if (rc == 2) rc = CreateRootFileContig(TRIAL83, 16ull << 20);
    uint8_t* z = (uint8_t*)KernelHeap::Alloc(65536);
    if (z) {
        for (uint32_t i = 0; i < 65536; i++) z[i] = i < sizeof(note) - 1 ? (uint8_t)note[i] : 0;
        if (rc == 0) rc = WriteRootFileAt(TRIAL83, 0, z, 65536);
        KernelHeap::Free(z);
    } else rc = 4;
    SerialLogger::Log(rc == 0 ? "[disklog] KTRIAL.LOG is ready for a kernel on trial\r\n" : "[disklog] no KTRIAL.LOG for the kernel on trial\r\n");
}
int DiskLog::TrialLog(char* out, uint32_t cap) {
    uint64_t size = 0;
    if (!out || !cap || StatRootFile(TRIAL83, &size) != 0) return -1;
    uint8_t* b = (uint8_t*)KernelHeap::Alloc(65536);
    if (!b) return -1;
    uint32_t n = 0;
    // the head and the tail of the file are filled on their own: only whole empty stretches are left out
    for (uint64_t at = 0; at < size && n < cap - 1; at += 65536) {
        const uint64_t want = size - at < 65536 ? size - at : 65536;
        if (ReadRootFileAt(TRIAL83, at, b, want) != (int64_t)want) break;
        for (uint32_t i = 0; i < want && n < cap - 1; i++) if (b[i] && b[i] != '\r') out[n++] = (char)b[i];
    }
    out[n] = 0;
    KernelHeap::Free(b);
    return (int)n;
}

bool DiskLog::Init() {
    if (!g_window) return false;
    // start from nothing writable on EVERY exit path, including the allocation failure
    // below: the partition-wide window FindKuronoWindow set must not outlive a failed Init.
    // window 2 (KURONO.KFS) is NOT zeroed up front - a retry would briefly refuse a KFS save
    // already in flight; it is replaced with the real extent (or cleared) once known.
    be_window(1, 0, 0);
    g_narrowed = true;
    if (!ensure_buf()) return false;
    uint64_t base = g_part_lo * g_lbasz;
    uint8_t bs[90];
    if (!disk_read(base, 90, bs)) { g_status = "nvme READ FAILED (kurono boot sector)"; return false; }
    uint32_t bps   = rd16(bs + 11);
    uint32_t spc   = bs[13];
    uint32_t rsvd  = rd16(bs + 14);
    uint32_t nfats = bs[16];
    uint32_t fatsz = rd32(bs + 36);
    f_root         = rd32(bs + 44);
    const char fs[8] = { 'F','A','T','3','2',' ',' ',' ' };
    bool is32 = true;
    for (int i = 0; i < 8; i++) if (bs[82 + i] != (uint8_t)fs[i]) is32 = false;
    if (!is32 || bps < 512 || bps > 4096 || spc == 0 || nfats == 0 || fatsz == 0 || f_root < 2) {
        SerialLogger::Log("[disklog] KURONO partition is not fat32, no log file\r\n");
        g_status = "KURONO partition is not fat32";
        return false;
    }
    f_clus     = bps * spc;
    f_fat_off  = base + (uint64_t)rsvd * bps;
    f_data_off = f_fat_off + (uint64_t)nfats * fatsz * bps;
    f_totsec   = rd32(bs + 32);
    f_nfats    = nfats;
    f_bps      = bps;
    f_spc      = spc;
    f_rsvd     = rsvd;
    f_fsinfo   = rd16(bs + 48);
    if (f_fsinfo >= rsvd) f_fsinfo = 0;
    f_bkboot   = rd16(bs + 50);
    if (f_bkboot == 0 || f_bkboot >= rsvd) f_bkboot = 0;
    f_fatsz    = (uint64_t)fatsz * bps;
    if (f_clus > BOUNCE) return false;
    {   // the volume as the bpb describes it must fit in the partition
        uint64_t pbytes = (g_part_end - g_part_lo) * (uint64_t)g_lbasz;
        uint64_t meta = ((uint64_t)rsvd + (uint64_t)nfats * fatsz) * bps;
        uint64_t vol = (uint64_t)f_totsec * bps;
        if (f_totsec == 0 || vol > pbytes || meta >= vol) {
            SerialLogger::Log("[disklog] KURONO fat32 volume is larger than its partition, not opening it\r\n");
            g_status = "KURONO fat32 volume does not fit its partition";
            f_clus = 0;
            return false;
        }
    }

    g_fat_win_off = ~0ull;
    // both writable extents are located first, then the guard window is cut down
    // to exactly those two files (no fat, no loader files).
    g_kfs_lba = 0; g_kfs_len = 0;
    static const char kfs83[11] = { 'K','U','R','O','N','O',' ',' ','K','F','S' };
    {
        uint64_t klba = 0, klen = 0;
        int kr = find_root_file(kfs83, &klba, &klen);
        if (kr == 0) {
            g_kfs_lba = klba; g_kfs_len = klen; g_kfs_status = "ok";
            be_window(2, klba, klba + klen / g_lbasz);
            SerialLogger::Log("[disklog] KURONO.KFS extent lba ");
            SerialLogger::LogHex64(klba); SerialLogger::Log(" size ");
            SerialLogger::LogDec((int)(klen >> 20)); SerialLogger::Log(" MB\r\n");
        } else {
            be_window(2, 0, 0);   // no usable extent: nothing writable
            if (kr == 1) g_kfs_status = "KURONO.KFS not found in the KURONO partition root";
            else if (kr == 2) g_kfs_status = "KURONO.KFS is fragmented";
            else g_kfs_status = "KURONO.KFS misaligned or outside the partition";
        }
    }

    // guest vm disks: preallocated contiguous files in the partition root. they
    // are found here (the root walk shares the log buffer) but stay read-only
    // until a vm that uses one starts (ArmGuestImage, a third guard window).
    be_window(3, 0, 0);
    for (int gi = 0; gi < 2; gi++) {
        GuestImg& im = g_guest_img[gi];
        im.lba = im.len = 0;
        im.part = false;
        uint64_t dlba = 0, dlen = 0;
        im.why = find_root_file(im.name83, &dlba, &dlen);
        if (im.why == 0) {
            im.lba = dlba; im.len = dlen;
            SerialLogger::Log("[disklog] guest disk ");
            for (int k = 0; k < 8 && im.name83[k] != ' '; k++) { char cc[2] = { im.name83[k], 0 }; SerialLogger::Log(cc); }
            SerialLogger::Log(".IMG extent lba ");
            SerialLogger::LogHex64(dlba); SerialLogger::Log(" size ");
            SerialLogger::LogDec((int)(dlen >> 20)); SerialLogger::Log(" MB\r\n");
        } else if (im.why == 2) {
            SerialLogger::Log("[disklog] a guest disk image is fragmented, not usable\r\n");
        }
    }

    FinishReplace("DATAFS  CFG");
    FinishReplace("LXSETUP CFG");
    resolve_guest_part();   // a guest on its own partition (LXSETUP.CFG) replaces its file
    resolve_datafs_part();  // KURONO-DATA by guid (DATAFS.CFG)

    static const char name83[11] = { 'K','U','R','O','N','O',' ',' ','L','O','G' };
    uint64_t flba = 0, flen = 0;
    int lr = 1;
    const bool trial = on_trial();
    if (trial) {
        lr = find_root_file(TRIAL83, &flba, &flen);
        SerialLogger::Log(lr == 0 ? "[disklog] this kernel is on trial, logging to KTRIAL.LOG\r\n" : "[disklog] this kernel is on trial, but there is no KTRIAL.LOG\r\n");
    }
    if (lr != 0 && g_alt_name[0] != ' ') {
        lr = find_root_file(g_alt_name, &flba, &flen);
        SerialLogger::Log("[disklog] kurono.logname: ");
        for (int k = 0; k < 8 && g_alt_name[k] != ' '; k++) { char cc[2] = { g_alt_name[k], 0 }; SerialLogger::Log(cc); }
        SerialLogger::Log(lr == 0 ? ".LOG found, logging there\r\n" : ".LOG not usable, falling back to KURONO.LOG\r\n");
    }
    if (lr != 0) lr = find_root_file(name83, &flba, &flen);
    if (lr == 1) {
        SerialLogger::Log("[disklog] KURONO.LOG not found (or empty) in the KURONO root\r\n");
        g_status = "KURONO.LOG not found in the partition root";
        return false;
    }
    if (lr == 2) {
        SerialLogger::Log("[disklog] KURONO.LOG is fragmented, not writing to it\r\n");
        g_status = "KURONO.LOG is fragmented";
        return false;
    }
    if (lr != 0) { g_status = "KURONO.LOG misaligned or outside the partition"; return false; }
    if (flen > 0xFFFFF000ull) flen = 0xFFFFF000ull;
    g_file_lba = flba;
    g_file_len = (uint32_t)flen;
    be_window(1, g_file_lba, g_file_lba + g_file_len / g_lbasz);

    // blank the old contents so this boot's log never mixes with the last one.
    for (uint32_t i = 0; i < BOUNCE; i++) g_buf[i] = 0;
    for (uint32_t off = 0; off < g_file_len; off += BOUNCE) {
        uint32_t n = g_file_len - off; if (n > BOUNCE) n = BOUNCE;
        if (!be_write(g_file_lba + off / g_lbasz, n / g_lbasz, g_buf)) {
            SerialLogger::Log("[disklog] blanking KURONO.LOG failed\r\n");
            g_status = (g_be == BE_NVME && NVMe::GuardDenied()) ? "nvme WRITE REFUSED by the guard" : "backing WRITE FAILED (blanking KURONO.LOG)";
            return false;
        }
    }
    // no NVMe::Flush() anywhere in here: on the batched io queues it times out
    // (the poll misses a completion SubmitIOBatch already consumed) and spins
    // ~10M iterations each call - a stutter every second from the worker. the
    // writes themselves are complete when they return, and a warm reboot keeps
    // the drive's cache.
    g_done = 0;
    // whole-session log: a heap ring behind the linear capture, and
    // the file split into a kept boot head (1/4) and a wrapping tail. files
    // under 1 MB keep the old fill-once behaviour.
    g_head = g_file_len; g_ring = 0;
    if (g_file_len >= (1u << 20) && SerialLogger::EnableStreamRing(STREAM_RING)) {
        uint32_t al = (g_lbasz > 4096u) ? g_lbasz : 4096u;
        g_head = (g_file_len / 4u) / al * al;
        g_ring = (g_file_len - g_head) / al * al;
    }
    g_ready = true;
    g_status = "OK, streaming";
    SerialLogger::Log("[disklog] streaming boot log to KURONO.LOG (");
    SerialLogger::LogDec((int)(g_file_len / 1024)); SerialLogger::Log(" KB)\r\n");
    Flush();
    return true;
}

// read-only root file access
// everything below uses its own bounce buffer and fat window, never g_buf, so
// it can run from any task while the log worker is flushing. reads only.
namespace {
    struct RootRd {
        uint8_t* buf;          // BOUNCE_RD + one lba of slack
        uint8_t  fat[4096];
        uint64_t fat_off;
    };
    const uint32_t BOUNCE_RD = 1024u * 1024u;

    bool rr_read(RootRd* r, uint64_t off, uint32_t len, uint8_t* out) {
        uint64_t lba  = off / g_lbasz;
        uint32_t skip = (uint32_t)(off % g_lbasz);
        uint32_t n    = (skip + len + g_lbasz - 1) / g_lbasz;
        if ((uint64_t)n * g_lbasz > BOUNCE_RD + 4096) return false;
        // an occasional queue hiccup (seen once at boot beside the log worker) must not
        // fail a 300 MB load: retry a few times.
        bool okr = false;
        for (int t = 0; t < 4 && !okr; t++) okr = be_read(lba, n, r->buf);
        if (!okr) {
            SerialLogger::Log("[disklog] rr_read failed lba="); SerialLogger::LogHex64(lba);
            SerialLogger::Log(" n="); SerialLogger::LogDec((int)n); SerialLogger::Log(" off="); SerialLogger::LogHex64(off);
            SerialLogger::Log(" len="); SerialLogger::LogDec((int)len); SerialLogger::Log(" be="); SerialLogger::LogDec(g_be); SerialLogger::Log("\r\n");
            return false;
        }
        memcpy(out, r->buf + skip, len);
        return true;
    }
    uint32_t rr_next(RootRd* r, uint32_t c) {
        uint64_t eoff = f_fat_off + (uint64_t)c * 4u;
        uint64_t woff = eoff & ~4095ull;
        if (woff != r->fat_off) {
            if (!rr_read(r, woff, 4096, r->fat)) return 0x0FFFFFFFu;
            r->fat_off = woff;
        }
        return rd32(r->fat + (eoff - woff)) & 0x0FFFFFFFu;
    }
    int g_file_set = 0;   // system/sysupdate: which set's pack files this boot reads

    int rr_find_exact(RootRd* r, const char* name83, uint32_t* first, uint32_t* size);
    // locate the root dir entry. 0 ok, 1 no partition/geometry, 2 missing, 4 read error.
    int rr_find(RootRd* r, const char* name83, uint32_t* first, uint32_t* size) {
        char alt[12];
        if (UpdSet::AltName(name83, g_file_set, alt)) {
            int rc = rr_find_exact(r, alt, first, size);
            if (rc == 0) {
                static bool told = false;
                if (!told) { told = true; SerialLogger::Log("[disklog] reading the pack files of this update set, first: "); SerialLogger::Log(alt); SerialLogger::Log("\r\n"); }
            }
            if (rc != 2) return rc;
        }
        return rr_find_exact(r, name83, first, size);
    }
    int rr_find_exact(RootRd* r, const char* name83, uint32_t* first, uint32_t* size) {
        if (!g_window || f_clus == 0 || f_root < 2 || f_clus > BOUNCE_RD) return 1;
        uint32_t c = f_root;
        // one cluster, f_clus <= 256k here. only root-file lookups need it,
        // so it is taken from the pmm on the first lookup.
        static uint8_t* dirbuf = nullptr;
        if (!dirbuf) {
            dirbuf = (uint8_t*)PMM::AllocBytes(256 * 1024);
            if (!dirbuf) return 1;
        }
        if (f_clus > 256 * 1024) return 1;
        for (int guard = 0; guard < 4096 && c >= 2 && c < 0x0FFFFFF8u; guard++) {
            if (!rr_read(r, clus_off(c), f_clus, dirbuf)) return 4;
            for (uint32_t o = 0; o + 32 <= f_clus; o += 32) {
                uint8_t* ent = dirbuf + o;
                if (ent[0] == 0) return 2;
                if (ent[0] == 0xE5 || ent[11] == 0x0F || (ent[11] & 0x18)) continue;
                bool m = true;
                for (int k = 0; k < 11; k++) if (ent[k] != (uint8_t)name83[k]) { m = false; break; }
                if (!m) continue;
                *first = ((uint32_t)rd16(ent + 20) << 16) | rd16(ent + 26);
                *size  = rd32(ent + 28);
                // an empty file is present (size 0, fat32 gives it no cluster):
                // the KUROMODE.OFF kill switch is a zero byte file and used to
                // read as missing. only a non empty file needs a real chain.
                if (*size == 0) { *first = 0; return 0; }
                if (*first < 2) return 2;
                return 0;
            }
            c = rr_next(r, c);
        }
        return 2;
    }
    RootRd* rr_open() {
        // the log worker and this reader share the nvme io queue; two tasks inside a batched
        // submit at once corrupt it (seen as an lba-out-of-range error mid load). g_busy is the
        // log flush's own gate, so holding it keeps the worker out for the duration.
        bool got = false;
        for (uint32_t i = 0; !got; i++) {
            uint32_t e = 0;
            got = __atomic_compare_exchange_n(&g_busy, &e, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
            if (!got) __asm__ __volatile__("pause" ::: "memory");
            // as long as a slow stick is waited for, everybody behind it waits too: giving up here
            // means the files could not be saved.
            if (!got && i >= 20000000u && !USB::WaitingForStick()) break;
            if (!got && i >= 20000000u) i = 19000000u;
        }
        if (!got) { SerialLogger::Log("[disklog] rr_open: busy gate\r\n"); return nullptr; }
        // the setup closed the volume while this one waited: there are no clusters any more to count in, and
        // the readers divide by their size
        if (f_clus == 0) { SerialLogger::Log("[disklog] rr_open: no clusters\r\n"); __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE); return nullptr; }
        RootRd* r = (RootRd*)PMM::AllocBytes(sizeof(RootRd) + 0);
        if (!r) { SerialLogger::Log("[disklog] rr_open: no rootrd\r\n"); __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE); return nullptr; }
        r->buf = (uint8_t*)PMM::AllocBytes(BOUNCE_RD + 4096);
        if (!r->buf) { SerialLogger::Log("[disklog] rr_open: no bounce\r\n"); PMM::FreeBytes(r, sizeof(RootRd)); __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE); return nullptr; }
        r->fat_off = ~0ull;
        return r;
    }
    void rr_close(RootRd* r) {
        if (!r) return;
        PMM::FreeBytes(r->buf, BOUNCE_RD + 4096);
        PMM::FreeBytes(r, sizeof(RootRd));
        __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    }
}

// root access can be asked for on a boot without diskguard (no early Init):
// locate the KURONO partition and parse its fat geometry on first use. the log
// file itself may be absent; only geometry is needed for stat/read/write.
static bool ensure_root() {
    if (f_clus != 0 && g_window) return true;
    if (!g_window && !DiskLog::FindKuronoWindow()) return false;
    if (f_clus == 0) DiskLog::Init();
    return f_clus != 0 && g_window;
}

const char* DiskLog::RootFileMsg(int code) {
    switch (code) {
        case 0: return "ok";
        case 1: return "the KURONO partition is not open (no single fat32 partition labelled KURONO)";
        case 2: return "file not found in the KURONO partition root";
        case 3: return "file is larger than the memory reserved for it";
        case 4: return "disk read error";
        case 5: return "broken fat chain (file damaged or truncated)";
        case 6: return "the KURONO partition is full (a running linux guest's disk chunks grow on it; delete a file or stop the guest)";
        case 7: return "a file of that name already exists";
        case 8: return "not a plain 8.3 path";
        case 9: return "a file and a directory would share a name";
        default: return "unknown error";
    }
}

int DiskLog::ProbeRootFile(const char* name83, uint64_t* size) {
    if (!g_window) return 1;
    // geometry parse only (see Init below); nothing here writes.
    uint64_t base = g_part_lo * g_lbasz;
    uint8_t bs[90];
    if (!disk_read(base, 90, bs)) return 4;
    uint32_t bps   = rd16(bs + 11);
    uint32_t spc   = bs[13];
    uint32_t rsvd  = rd16(bs + 14);
    uint32_t nfats = bs[16];
    uint32_t fatsz = rd32(bs + 36);
    uint32_t root  = rd32(bs + 44);
    const char fs[8] = { 'F','A','T','3','2',' ',' ',' ' };
    bool is32 = true;
    for (int i = 0; i < 8; i++) if (bs[82 + i] != (uint8_t)fs[i]) is32 = false;
    if (!is32 || bps < 512 || bps > 4096 || spc == 0 || nfats == 0 || fatsz == 0 || root < 2)
        return 1;
    f_clus     = bps * spc;
    f_fat_off  = base + (uint64_t)rsvd * bps;
    f_data_off = f_fat_off + (uint64_t)nfats * fatsz * bps;
    f_root     = root;
    g_fat_win_off = ~0ull;
    return StatRootFile(name83, size);
}

void DiskLog::SetFileSet(int set) { g_file_set = set; }

int DiskLog::StatRootFile(const char* name83, uint64_t* size) {
    if (!ensure_root()) return 1;
    RootRd* r = rr_open();
    if (!r) return 4;
    uint32_t first = 0, sz = 0;
    int rc = rr_find(r, name83, &first, &sz);
    if (rc == 0 && size) *size = sz;
    rr_close(r);
    return rc;
}

int DiskLog::ReadRootFile(const char* name83, void* dst, uint64_t cap, RootFileProgress prog) {
    if (!ensure_root()) return 1;
    RootRd* r = rr_open();
    if (!r) return 4;
    uint32_t first = 0, sz = 0;
    int rc = rr_find(r, name83, &first, &sz);
    if (rc != 0) { rr_close(r); return rc; }
    if ((uint64_t)sz > cap) { rr_close(r); return 3; }
    // empty file: nothing to read, no chain to follow.
    if (sz == 0) { if (prog) prog(0, 0); rr_close(r); return 0; }
    uint8_t* out = (uint8_t*)dst;
    uint64_t done = 0, next_report = 0;
    uint32_t c = first;
    uint64_t nclus_total = ((uint64_t)sz + f_clus - 1) / f_clus;
    uint64_t seen = 0;
    while (done < sz) {
        if (c < 2 || c >= 0x0FFFFFF8u || seen >= nclus_total) {
            // say exactly where a load stopped, a bad read looks like a broken chain otherwise
            SerialLogger::Log("[rootfile] stop c=");  SerialLogger::LogDec((int)c);
            SerialLogger::Log(" seen=");  SerialLogger::LogDec((int)seen);
            SerialLogger::Log(" of ");    SerialLogger::LogDec((int)nclus_total);
            SerialLogger::Log(" fat_off="); SerialLogger::LogDec((int)(r->fat_off >> 12));
            SerialLogger::Log(" first="); SerialLogger::LogDec((int)first);
            SerialLogger::Log("\r\n");
            rc = 5; break;
        }
        // coalesce a run of consecutive clusters into one sequential read
        uint32_t run = 1;
        uint32_t cur = c, nxt = rr_next(r, cur);
        while (seen + run < nclus_total && nxt == cur + 1) { run++; cur = nxt; nxt = rr_next(r, cur); }
        uint64_t roff = clus_off(c);
        uint64_t rlen = (uint64_t)run * f_clus;
        uint64_t rpos = 0;
        while (rpos < rlen && done < sz) {
            uint32_t n = (rlen - rpos > BOUNCE_RD) ? BOUNCE_RD : (uint32_t)(rlen - rpos);
            // never read past the file size: the last cluster is only partly
            // used and dst is exactly file sized (an overrun trashed the gdt).
            if ((uint64_t)n > sz - done) n = (uint32_t)(sz - done);
            if (!rr_read(r, roff + rpos, n, out + done)) { rc = 4; break; }
            done += n;
            rpos += n;
            if (prog && done >= next_report) { prog(done, sz); next_report = done + (16ull << 20); }
        }
        if (rc) break;
        seen += run;
        c = nxt;
        if (done < sz && seen >= nclus_total) { rc = 5; break; }
    }
    if (rc == 0 && prog) prog(sz, sz);
    rr_close(r);
    return rc;
}

// ranged read of a root file, for the kvfs "root:" lazy nodes (user programs and
// runtime assets that are not linked into the kernel). the first cluster and size
// of each name are cached (under the g_busy gate rr_open holds), so a 256 kb mmap
// chunk costs the fat walk to its offset plus one coalesced read, no directory
// scan. the cache only ever holds files that were found.
namespace {
    struct RootPos { char name[11]; uint32_t first; uint32_t size; bool valid; };
    // WriteRootFileAt's one cached extent (kbackup restores write one file at a time);
    // any create/remove/rename of a name drops it
    struct WatCache { bool valid; char name[11]; uint64_t byte_off; uint32_t size; };
    WatCache g_wat = {};
    const int ROOTPOS_N = 24;
    RootPos g_rootpos[ROOTPOS_N];
    int g_rootpos_next = 0;
    RootPos* rootpos_find(const char* n) {
        for (int i = 0; i < ROOTPOS_N; i++) {
            if (!g_rootpos[i].valid) continue;
            bool m = true;
            for (int k = 0; k < 11; k++) if (g_rootpos[i].name[k] != n[k]) { m = false; break; }
            if (m) return &g_rootpos[i];
        }
        return nullptr;
    }
    void rootpos_drop(const char* n) {
        g_wat.valid = false;
        RootPos* e = rootpos_find(n);
        if (e) e->valid = false;
    }
}

static int s_readerr_left = 0;   // kurono.fftarreaderr=1 test hook: one failed read of this file
static char s_readerr_name[11];
void DiskLog::SetReadErrorTest(const char* name83, int n) {
    for (int i = 0; i < 11; i++) s_readerr_name[i] = name83 ? name83[i] : 0;
    s_readerr_left = n;
}
int64_t DiskLog::ReadRootFileAt(const char* name83, uint64_t off, void* dst, uint64_t len) {
    if (!name83 || !dst) return -1;
    if (len == 0) return 0;
    if (s_readerr_left != 0 && name83[0] == s_readerr_name[0]) {
        bool same = true;
        for (int i = 1; i < 11; i++) if (name83[i] != s_readerr_name[i]) { same = false; break; }
        if (same) {
            if (s_readerr_left > 0) __atomic_sub_fetch(&s_readerr_left, 1, __ATOMIC_ACQ_REL);
            return -1;
        }
    }
    if (!ensure_root()) return -1;
    RootRd* r = rr_open();
    if (!r) return -1;
    uint32_t first = 0, sz = 0;
    RootPos* e = rootpos_find(name83);
    if (e) { first = e->first; sz = e->size; }
    else {
        if (rr_find(r, name83, &first, &sz) != 0) { rr_close(r); return -1; }
        RootPos* slot = &g_rootpos[g_rootpos_next];
        g_rootpos_next = (g_rootpos_next + 1) % ROOTPOS_N;
        for (int k = 0; k < 11; k++) slot->name[k] = name83[k];
        slot->first = first; slot->size = sz; slot->valid = true;
    }
    if (off >= sz) { rr_close(r); return 0; }
    if (len > sz - off) len = sz - off;
    uint8_t* out = (uint8_t*)dst;
    uint32_t c = first;
    for (uint64_t i = 0, skip = off / f_clus; i < skip; i++) {
        c = rr_next(r, c);
        if (c < 2 || c >= 0x0FFFFFF8u) { rr_close(r); return -1; }
    }
    uint64_t pos = off, done = 0;
    int64_t rc = 0;
    while (done < len) {
        if (c < 2 || c >= 0x0FFFFFF8u) { rc = -1; break; }
        uint32_t in = (uint32_t)(pos % f_clus);
        uint64_t want_clus = ((uint64_t)in + (len - done) + f_clus - 1) / f_clus;
        uint32_t run = 1, cur = c, nxt = rr_next(r, cur);
        while (run < want_clus && nxt == cur + 1) { run++; cur = nxt; nxt = rr_next(r, cur); }
        uint64_t roff = clus_off(c) + in;
        uint64_t rlen = (uint64_t)run * f_clus - in;
        if (rlen > len - done) rlen = len - done;
        uint64_t rpos = 0;
        while (rpos < rlen) {
            uint32_t n = (rlen - rpos > BOUNCE_RD) ? BOUNCE_RD : (uint32_t)(rlen - rpos);
            if (!rr_read(r, roff + rpos, n, out + done + rpos)) { rc = -1; break; }
            rpos += n;
        }
        if (rc) break;
        done += rlen;
        pos += rlen;
        c = nxt;
    }
    rr_close(r);
    return rc ? rc : (int64_t)done;
}

// write a new file into the fat32 root. a fresh stick gets the firefox assets on first
// launch, and writes use the fifth nvme guard window so only this partition is touched.
namespace {
    bool dl_wr(uint64_t lba, uint32_t count, const void* buf) {
        // window 5 is opened for exactly this range, so it never refuses it; the
        // partition bound has to be here. a KURONO volume whose bpb or fat chain
        // points past the partition must not write into a neighbour.
        if (!g_window || count == 0 || lba < g_part_lo || lba + count < lba || lba + count > g_part_end) {
            SerialLogger::Log("[disklog] REFUSED a write outside the KURONO partition\r\n");
            return false;
        }
        be_window(5, lba, lba + count);
        bool ok = be_write(lba, count, (const uint8_t*)buf);
        be_window(5, 0, 0);
        return ok;
    }
    // write an arbitrary byte span through the guard window. a fat copy inside a partition
    // need not be lba or 4k aligned, so an unaligned span does a read-modify-write of the
    // covering sectors. tmp must hold 16 kb, and src and tmp must differ.
    bool dl_wr_span(uint64_t off, uint32_t len, const uint8_t* src, uint8_t* tmp) {
        if (len == 0) return true;
        uint64_t start = (off / g_lbasz) * g_lbasz;
        uint64_t end = ((off + len + g_lbasz - 1) / g_lbasz) * g_lbasz;
        uint32_t span = (uint32_t)(end - start);
        if (span > 16384) return false;
        const uint8_t* out = src;
        if (start != off || span != len) {
            if (!disk_read(start, span, tmp)) return false;
            for (uint32_t i = 0; i < len; i++) tmp[(off - start) + i] = src[i];
            out = tmp;
        }
        return dl_wr(start / g_lbasz, span / g_lbasz, out);
    }
    // read-modify-write one fat entry in both fat copies. the window is indexed
    // RELATIVE to the fat start (the fat itself is not 4k aligned on many
    // volumes) and its length is clamped to the end of the fat.
    bool dl_fat_set(uint32_t clus, uint32_t val, uint8_t* win, uint64_t* win_rel, uint8_t* iobuf) {
        uint64_t eoff = (uint64_t)clus * 4u;                 // relative to fat 0
        uint64_t rel  = eoff & ~4095ull;
        if (rel >= f_fatsz) return false;
        uint32_t span = 4096;
        if (rel + span > f_fatsz) span = (uint32_t)(f_fatsz - rel);
        if ((uint32_t)(eoff - rel) + 4u > span) return false;
        if (rel != *win_rel) {
            if (!disk_read(f_fat_off + rel, span, win)) return false;
            *win_rel = rel;
        }
        uint32_t idx = (uint32_t)(eoff - rel);
        uint32_t cur = rd32(win + idx);
        cur = (cur & 0xF0000000u) | (val & 0x0FFFFFFFu);
        win[idx + 0] = (uint8_t)cur;
        win[idx + 1] = (uint8_t)(cur >> 8);
        win[idx + 2] = (uint8_t)(cur >> 16);
        win[idx + 3] = (uint8_t)(cur >> 24);
        for (uint32_t k = 0; k < f_nfats; k++) {
            if (!dl_wr_span(f_fat_off + (uint64_t)k * f_fatsz + rel, span, win, iobuf))
                return false;
        }
        g_fat_win_off = ~0ull;   // the next fat_next must re-read
        return true;
    }
    // FSInfo free count / next free become unknown (0xffffffff) after we
    // allocate without scanning the whole table. both the primary and the
    // backup copy (through the backup boot sector's fsinfo field) are updated
    // when they carry the fsinfo signatures.
    bool dl_fsinfo_unknown(uint8_t* buf, uint8_t* iobuf) {
        if (f_rsvd == 0 || f_bps < 512 || f_bps > 4096) return true;
        for (int copy = 0; copy < 2; copy++) {
            uint32_t sec = f_fsinfo;
            if (copy) {
                if (!f_bkboot) break;
                if (!disk_read(g_part_lo * g_lbasz + (uint64_t)f_bkboot * f_bps, f_bps, buf)) return false;
                uint32_t bs_fs = rd16(buf + 48);
                if (bs_fs == 0 || bs_fs >= f_rsvd) break;
                sec = bs_fs;
            }
            if (!sec || sec >= f_rsvd) continue;
            uint64_t off = g_part_lo * g_lbasz + (uint64_t)sec * f_bps;
            if (!disk_read(off, f_bps, buf)) return false;
            if (rd32(buf) != 0x41615252u || rd32(buf + 484) != 0x61417272u) continue;
            wr32le(buf + 488, 0xFFFFFFFFu);
            wr32le(buf + 492, 0xFFFFFFFFu);
            if (!dl_wr_span(off, f_bps, buf, iobuf)) return false;
        }
        return true;
    }
}

int DiskLog::WriteRootFile(const char* name83, const void* data, uint32_t len) {
    if (!ensure_root() || !name83 || !data || len == 0) return 1;
    rootpos_drop(name83);   // a ranged reader must look the new entry up again
    if (f_clus == 0 || f_clus > 65536 || f_totsec == 0 || f_fatsz == 0) return 1;
    // one writer at a time, same gate as the log flusher (batched io queues).
    bool got = false;
    for (uint32_t i = 0; i < 20000000u && !got; i++) {
        uint32_t e = 0;
        got = __atomic_compare_exchange_n(&g_busy, &e, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
        if (!got) __asm__ __volatile__("pause" ::: "memory");
    }
    if (!got) return 4;
    uint8_t* bounce = (uint8_t*)PMM::AllocBytes(65536);
    if (!bounce) { __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE); return 4; }
    uint32_t* freec = nullptr;
    uint32_t freec_cap = 0;
    uint8_t* fatwin = (uint8_t*)PMM::AllocBytes(4096);
    uint8_t* iobuf = (uint8_t*)PMM::AllocBytes(16384);
    if (!fatwin || !iobuf) {
        if (fatwin) PMM::FreeBytes(fatwin, 4096);
        if (iobuf) PMM::FreeBytes(iobuf, 16384);
        PMM::FreeBytes(bounce, 65536);
        __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE); return 4;
    }
    int rc = 4;

    // 1. walk the root chain: existing file, or a free dir slot.
    uint32_t slot_c = 0, slot_o = 0, last_c = 0, c = f_root;
    bool have_slot = false, exists = false;
    for (int guard = 0; guard < 65536 && c >= 2 && c < 0x0FFFFFF8u; guard++) {
        if (!disk_read(clus_off(c), f_clus, bounce)) goto out;
        for (uint32_t o = 0; o + 32 <= f_clus; o += 32) {
            uint8_t* e = bounce + o;
            if (e[0] == 0) {
                if (!have_slot) { slot_c = c; slot_o = o; have_slot = true; }
                goto root_done;
            }
            if (e[0] == 0xE5) {
                if (!have_slot) { slot_c = c; slot_o = o; have_slot = true; }
                continue;
            }
            if (e[11] == 0x0F || (e[11] & 0x18)) continue;
            bool m = true;
            for (int k = 0; k < 11; k++) if (e[k] != (uint8_t)name83[k]) { m = false; break; }
            if (m) { exists = true; goto root_done; }
        }
        last_c = c;
        c = fat_next(c);
    }
root_done:
    if (exists) { rc = 0; goto out; }

    {
        uint64_t nclus = ((uint64_t)len + f_clus - 1) / f_clus;
        uint32_t need = (uint32_t)nclus + (have_slot ? 0 : 1);
        // bpb arithmetic in bytes: total sectors * 512 is implicit in the bpb
        uint32_t fatsectors = (uint32_t)(f_fatsz / f_bps);
        uint32_t total_clus = (f_totsec - f_rsvd - f_nfats * fatsectors) / f_spc + 2;
        freec = (uint32_t*)PMM::AllocBytes((size_t)need * sizeof(uint32_t));
        freec_cap = need;
        if (!freec) { rc = 6; goto out; }
        uint32_t got_n = 0;
        uint8_t* fw = fatwin; uint64_t fwoff = ~0ull;
        uint32_t scan_from = g_alloc_hint ? g_alloc_hint : 2;
        if (scan_from < 2) scan_from = 2;
        for (uint32_t cl = scan_from; cl < total_clus && got_n < need; cl++) {
            uint64_t rel = ((uint64_t)cl * 4u) & ~4095ull;
            if (rel >= f_fatsz) break;
            uint32_t span = 4096;
            if (rel + span > f_fatsz) span = (uint32_t)(f_fatsz - rel);
            if (rel != fwoff) {
                if (!disk_read(f_fat_off + rel, span, fw)) { rc = 4; goto out; }
                fwoff = rel;
            }
            uint32_t idx = (uint32_t)((uint64_t)cl * 4u - rel);
            if ((rd32(fw + idx) & 0x0FFFFFFFu) == 0) freec[got_n++] = cl;
        }
        if (got_n < need) { rc = 6; goto out; }   // partition full
        g_alloc_hint = freec[got_n - 1] + 1;

        // 2. chain fat entries: file clusters, plus the root-extension cluster.
        uint8_t* setwin = fw; uint64_t setoff = ~0ull;
        for (uint32_t i = 0; i < (uint32_t)nclus; i++) {
            uint32_t val = (i + 1 < (uint32_t)nclus) ? freec[i + 1] : 0x0FFFFFFFu;
            if (!dl_fat_set(freec[i], val, setwin, &setoff, iobuf)) { rc = 4; goto out; }
        }
        if (!have_slot) {
            uint32_t ext = freec[nclus];
            if (!dl_fat_set(ext, 0x0FFFFFFFu, setwin, &setoff, iobuf)) { rc = 4; goto out; }
            if (!dl_fat_set(last_c, ext, setwin, &setoff, iobuf)) { rc = 4; goto out; }
        }

        // 3. data clusters, zero padded in the tail.
        uint32_t written = 0;
        for (uint32_t i = 0; i < (uint32_t)nclus; i++) {
            uint32_t n = len - written;
            if (n > f_clus) n = f_clus;
            for (uint32_t k = 0; k < f_clus; k++) bounce[k] = (k < n) ? ((const uint8_t*)data)[written + k] : 0;
            uint64_t off = clus_off(freec[i]);
            if (!dl_wr(off / g_lbasz, f_clus / g_lbasz, bounce)) { rc = 4; goto out; }
            written += n;
        }

        // 4. directory entry (last, so a torn write never exposes a short file).
        if (!have_slot) {
            slot_c = freec[nclus];
            slot_o = 0;
            for (uint32_t k = 0; k < f_clus; k++) bounce[k] = 0;
            uint64_t off = clus_off(slot_c);
            if (!dl_wr(off / g_lbasz, f_clus / g_lbasz, bounce)) { rc = 4; goto out; }
        }
        if (!disk_read(clus_off(slot_c), f_clus, bounce)) { rc = 4; goto out; }
        uint8_t* e = bounce + slot_o;
        for (int k = 0; k < 32; k++) e[k] = 0;
        for (int k = 0; k < 11; k++) e[k] = (uint8_t)name83[k];
        e[11] = 0x20;                                    // archive
        e[20] = (uint8_t)(freec[0] >> 16);               // cluster high
        e[21] = (uint8_t)(freec[0] >> 24);
        e[26] = (uint8_t)(freec[0] & 0xFF);              // cluster low
        e[27] = (uint8_t)((freec[0] >> 8) & 0xFF);
        e[28] = (uint8_t)(len & 0xFF);
        e[29] = (uint8_t)((len >> 8) & 0xFF);
        e[30] = (uint8_t)((len >> 16) & 0xFF);
        e[31] = (uint8_t)((len >> 24) & 0xFF);
        uint64_t off = clus_off(slot_c);
        if (!dl_wr(off / g_lbasz, f_clus / g_lbasz, bounce)) { rc = 4; goto out; }
        // Windows and fsck read the free count / next-free hint; we allocated
        // without a full-table scan, so mark both unknown.
        if (!dl_fsinfo_unknown(bounce, iobuf)) { rc = 4; goto out; }
        rc = 0;
    }
out:
    if (freec) PMM::FreeBytes(freec, (size_t)freec_cap * sizeof(uint32_t));
    PMM::FreeBytes(iobuf, 16384);
    PMM::FreeBytes(fatwin, 4096);
    PMM::FreeBytes(bounce, 65536);
    __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    return rc;
}

// chunked guest disks
// a guest disk can be an image plus chunk files NAME.000, NAME.001 ... of a fixed size, created
// on the first write into their range. every chunk is one contiguous cluster run, zero filled
// before it is linked in, so the vm treats it as a flat lba range like the image itself.

int DiskLog::GuestChunkScan(const char* prefix8, uint32_t chunk_bytes, uint64_t* lbas, int max) {
    if (!prefix8 || !lbas || max <= 0 || chunk_bytes == 0 || !ensure_root()) return -1;
    if (f_clus == 0 || f_clus > 256 * 1024) return -1;
    RootRd* r = rr_open();
    if (!r) return -1;
    uint8_t* dirbuf = (uint8_t*)PMM::AllocBytes(f_clus);
    int found = 0;
    for (int i = 0; i < max; i++) lbas[i] = 0;
    if (dirbuf) {
        uint32_t c = f_root;
        bool end = false;
        for (int guard = 0; guard < 4096 && !end && c >= 2 && c < 0x0FFFFFF8u; guard++) {
            // half a list is no list: a chunk that is missing from it reads as zeros in the guest
            if (!rr_read(r, clus_off(c), f_clus, dirbuf)) { found = -1; break; }
            for (uint32_t o = 0; o + 32 <= f_clus; o += 32) {
                uint8_t* e = dirbuf + o;
                if (e[0] == 0) { end = true; break; }
                if (e[0] == 0xE5 || e[11] == 0x0F || (e[11] & 0x18)) continue;
                bool m = true;
                for (int k = 0; k < 8; k++) if (e[k] != (uint8_t)prefix8[k]) { m = false; break; }
                if (!m || e[8] < '0' || e[8] > '9' || e[9] < '0' || e[9] > '9' || e[10] < '0' || e[10] > '9') continue;
                int idx = (e[8] - '0') * 100 + (e[9] - '0') * 10 + (e[10] - '0');
                uint32_t first = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26), size = rd32(e + 28);
                if (idx >= max || first < 2 || size != chunk_bytes || size % f_clus) continue;
                uint32_t nclus = size / f_clus;
                bool ok = true;
                for (uint32_t i = 0; i + 1 < nclus && ok; i++) if (rr_next(r, first + i) != first + i + 1) ok = false;
                uint64_t foff = clus_off(first);
                if (!ok || foff % g_lbasz || (uint64_t)size % g_lbasz) continue;
                uint64_t flba = foff / g_lbasz;
                if (flba < g_part_lo || flba + size / g_lbasz > g_part_end) continue;
                lbas[idx] = flba;
                found++;
            }
            if (!end) c = rr_next(r, c);
        }
        PMM::FreeBytes(dirbuf, f_clus);
    } else found = -1;
    rr_close(r);
    return found;
}

// one new contiguous file. zero: the clusters are zero filled first (a guest chunk); the
// restore (kbackup) creates its files unzeroed under a temporary name and writes every
// byte itself.
static int create_contig(const char* name83, uint32_t bytes, bool zero, uint64_t* lba_out) {
    if (!ensure_root() || !name83 || bytes == 0) return 1;
    rootpos_drop(name83);
    if (f_clus == 0 || f_clus > 65536 || f_totsec == 0 || f_fatsz == 0 || (zero && bytes % f_clus)) return 1;
    if (clus_off(2) % g_lbasz || (uint64_t)f_clus % g_lbasz) return 3;
    bool got = false;
    for (uint32_t i = 0; i < 20000000u && !got; i++) {
        uint32_t e = 0;
        got = __atomic_compare_exchange_n(&g_busy, &e, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
        if (!got) __asm__ __volatile__("pause" ::: "memory");
    }
    if (!got) return 4;
    const uint32_t ZB = 256 * 1024;
    uint8_t* bounce = (uint8_t*)PMM::AllocBytes(65536);
    uint8_t* fatwin = (uint8_t*)PMM::AllocBytes(4096);
    uint8_t* iobuf = (uint8_t*)PMM::AllocBytes(16384);
    uint8_t* zbuf = (uint8_t*)PMM::AllocBytes(ZB);
    int rc = 4;
    if (!bounce || !fatwin || !iobuf || !zbuf) goto out;
    {
        for (uint32_t i = 0; i < ZB; i++) zbuf[i] = 0;
        // 1. existing file / free dir slot
        uint32_t slot_c = 0, slot_o = 0, last_c = 0, c = f_root;
        bool have_slot = false;
        for (int guard = 0; guard < 65536 && c >= 2 && c < 0x0FFFFFF8u; guard++) {
            if (!disk_read(clus_off(c), f_clus, bounce)) goto out;
            for (uint32_t o = 0; o + 32 <= f_clus; o += 32) {
                uint8_t* e = bounce + o;
                if (e[0] == 0) { if (!have_slot) { slot_c = c; slot_o = o; have_slot = true; } goto root_done; }
                if (e[0] == 0xE5) { if (!have_slot) { slot_c = c; slot_o = o; have_slot = true; } continue; }
                if (e[11] == 0x0F || (e[11] & 0x18)) continue;
                bool m = true;
                for (int k = 0; k < 11; k++) if (e[k] != (uint8_t)name83[k]) { m = false; break; }
                if (m) { rc = 7; goto out; }
            }
            last_c = c;
            c = fat_next(c);
        }
    root_done:
        uint32_t nclus = (uint32_t)(((uint64_t)bytes + f_clus - 1) / f_clus);
        uint32_t need = nclus + (have_slot ? 0 : 1);
        uint32_t fatsectors = (uint32_t)(f_fatsz / f_bps);
        uint32_t total_clus = (f_totsec - f_rsvd - f_nfats * fatsectors) / f_spc + 2;
        // 2. first run of `need` free clusters, from the hint and then from the start
        uint32_t run_start = 0, run_len = 0, found_at = 0;
        for (int pass = 0; pass < 2 && !found_at; pass++) {
            uint32_t from = pass == 0 ? (g_alloc_hint > 2 ? g_alloc_hint : 2) : 2;
            uint32_t to = pass == 0 ? total_clus : (g_alloc_hint > 2 ? g_alloc_hint + need : total_clus);
            if (to > total_clus) to = total_clus;
            uint64_t fwoff = ~0ull;
            run_start = 0; run_len = 0;
            for (uint32_t cl = from; cl < to; cl++) {
                uint64_t rel = ((uint64_t)cl * 4u) & ~4095ull;
                if (rel >= f_fatsz) break;
                uint32_t span = 4096;
                if (rel + span > f_fatsz) span = (uint32_t)(f_fatsz - rel);
                if (rel != fwoff) { if (!disk_read(f_fat_off + rel, span, fatwin)) goto out; fwoff = rel; }
                bool fr = (rd32(fatwin + (uint32_t)((uint64_t)cl * 4u - rel)) & 0x0FFFFFFFu) == 0;
                if (fr) { if (!run_len) run_start = cl; if (++run_len >= need) { found_at = run_start; break; } }
                else run_len = 0;
            }
        }
        if (!found_at) { rc = 6; goto out; }          // no contiguous run: full or too fragmented
        uint32_t first = found_at, ext = have_slot ? 0 : first + nclus;
        g_alloc_hint = first + need;
        // 3. chain: first .. first+nclus-1, one fat window at a time, both copies
        {
            uint64_t wrel = ~0ull;
            uint32_t span = 0;
            auto flush = [&]() -> bool {
                if (wrel == ~0ull) return true;
                for (uint32_t k = 0; k < f_nfats; k++)
                    if (!dl_wr_span(f_fat_off + (uint64_t)k * f_fatsz + wrel, span, fatwin, iobuf)) return false;
                return true;
            };
            auto setv = [&](uint32_t cl, uint32_t val) -> bool {
                uint64_t rel = ((uint64_t)cl * 4u) & ~4095ull;
                if (rel != wrel) {
                    if (!flush()) return false;
                    span = 4096; if (rel + span > f_fatsz) span = (uint32_t)(f_fatsz - rel);
                    if (!disk_read(f_fat_off + rel, span, fatwin)) { wrel = ~0ull; return false; }
                    wrel = rel;
                }
                uint32_t idx = (uint32_t)((uint64_t)cl * 4u - rel);
                uint32_t cur = (rd32(fatwin + idx) & 0xF0000000u) | (val & 0x0FFFFFFFu);
                wr32le(fatwin + idx, cur);
                return true;
            };
            for (uint32_t i = 0; i < nclus; i++) if (!setv(first + i, i + 1 < nclus ? first + i + 1 : 0x0FFFFFFFu)) goto out;
            if (!have_slot) {
                if (!setv(ext, 0x0FFFFFFFu) || !setv(last_c, ext)) goto out;
            }
            if (!flush()) goto out;
            g_fat_win_off = ~0ull;
        }
        // 4. zero the data, so nothing a deleted file left behind shows through
        if (zero) {
            uint64_t base = clus_off(first);
            for (uint64_t done = 0; done < bytes; ) {
                uint32_t n = ZB; if (bytes - done < n) n = (uint32_t)(bytes - done);
                if (!dl_wr((base + done) / g_lbasz, n / g_lbasz, zbuf)) goto out;
                done += n;
            }
        }
        // 5. directory entry last
        if (!have_slot) {
            slot_c = ext; slot_o = 0;
            for (uint32_t k = 0; k < f_clus; k++) bounce[k] = 0;
            if (!dl_wr(clus_off(slot_c) / g_lbasz, f_clus / g_lbasz, bounce)) goto out;
        }
        if (!disk_read(clus_off(slot_c), f_clus, bounce)) goto out;
        uint8_t* e = bounce + slot_o;
        for (int k = 0; k < 32; k++) e[k] = 0;
        for (int k = 0; k < 11; k++) e[k] = (uint8_t)name83[k];
        e[11] = 0x20;
        e[20] = (uint8_t)(first >> 16); e[21] = (uint8_t)(first >> 24);
        e[26] = (uint8_t)(first & 0xFF); e[27] = (uint8_t)((first >> 8) & 0xFF);
        wr32le(e + 28, bytes);
        if (!dl_wr(clus_off(slot_c) / g_lbasz, f_clus / g_lbasz, bounce)) goto out;
        if (!dl_fsinfo_unknown(bounce, iobuf)) goto out;
        if (lba_out) *lba_out = clus_off(first) / g_lbasz;
        rc = 0;
    }
out:
    if (zbuf) PMM::FreeBytes(zbuf, ZB);
    if (iobuf) PMM::FreeBytes(iobuf, 16384);
    if (fatwin) PMM::FreeBytes(fatwin, 4096);
    if (bounce) PMM::FreeBytes(bounce, 65536);
    __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    return rc;
}

int DiskLog::CreateGuestChunk(const char* name83, uint32_t bytes, uint64_t* lba_out) {
    return create_contig(name83, bytes, true, lba_out);
}

int DiskLog::CreateRootFileContig(const char* name83, uint64_t bytes) {
    if (bytes == 0 || bytes > 0xFFFFFFFFull) return 1;
    return create_contig(name83, (uint32_t)bytes, false, nullptr);
}

// files below the root and replacement of root files. a new file's data and fat chain
// go first and its directory entry last, so a crash never leaves an entry pointing at free space.
namespace {
    bool dl_lock() {
        bool got = false;
        for (uint32_t i = 0; !got; i++) {
            uint32_t e = 0;
            got = __atomic_compare_exchange_n(&g_busy, &e, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
            if (!got) __asm__ __volatile__("pause" ::: "memory");
            // as long as a slow stick is waited for, everybody behind it waits too: giving up here
            // means the files could not be saved.
            if (!got && i >= 20000000u && !USB::WaitingForStick()) break;
            if (!got && i >= 20000000u) i = 19000000u;
        }
        return got;
    }
    void dl_unlock() { __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE); }

    // scratch for one directory operation, allocated per call
    struct DlOp {
        uint8_t* dir;     // one cluster
        uint8_t* fatwin;  // 4 kb fat window
        uint8_t* iobuf;   // 16 kb for dl_wr_span
        uint8_t* data;    // one cluster of file data
        uint64_t wrel;    // window offset relative to fat 0, ~0 = none
        uint32_t wspan;
        bool     dirty;
    };
    bool op_open(DlOp* op) {
        op->dir = (uint8_t*)PMM::AllocBytes(f_clus);
        op->data = (uint8_t*)PMM::AllocBytes(f_clus);
        op->fatwin = (uint8_t*)PMM::AllocBytes(4096);
        op->iobuf = (uint8_t*)PMM::AllocBytes(16384);
        op->wrel = ~0ull; op->wspan = 0; op->dirty = false;
        return op->dir && op->data && op->fatwin && op->iobuf;
    }
    void op_close(DlOp* op) {
        if (op->dir) PMM::FreeBytes(op->dir, f_clus);
        if (op->data) PMM::FreeBytes(op->data, f_clus);
        if (op->fatwin) PMM::FreeBytes(op->fatwin, 4096);
        if (op->iobuf) PMM::FreeBytes(op->iobuf, 16384);
    }
    // batched fat edits: entries of one 4 kb window are changed in memory and
    // the window goes to both fat copies when the next edit leaves it
    bool op_flush(DlOp* op) {
        if (op->wrel == ~0ull || !op->dirty) return true;
        for (uint32_t k = 0; k < f_nfats; k++)
            if (!dl_wr_span(f_fat_off + (uint64_t)k * f_fatsz + op->wrel, op->wspan, op->fatwin, op->iobuf)) return false;
        op->dirty = false;
        g_fat_win_off = ~0ull;
        return true;
    }
    bool op_window(DlOp* op, uint32_t cl) {
        uint64_t rel = ((uint64_t)cl * 4u) & ~4095ull;
        if (rel >= f_fatsz) return false;
        if (rel == op->wrel) return true;
        if (!op_flush(op)) return false;
        uint32_t span = 4096;
        if (rel + span > f_fatsz) span = (uint32_t)(f_fatsz - rel);
        if (!disk_read(f_fat_off + rel, span, op->fatwin)) { op->wrel = ~0ull; return false; }
        op->wrel = rel; op->wspan = span;
        return true;
    }
    bool op_get(DlOp* op, uint32_t cl, uint32_t* v) {
        if (!op_window(op, cl)) return false;
        *v = rd32(op->fatwin + (uint32_t)((uint64_t)cl * 4u - op->wrel)) & 0x0FFFFFFFu;
        return true;
    }
    bool op_set(DlOp* op, uint32_t cl, uint32_t val) {
        if (!op_window(op, cl)) return false;
        uint32_t idx = (uint32_t)((uint64_t)cl * 4u - op->wrel);
        uint32_t cur = (rd32(op->fatwin + idx) & 0xF0000000u) | (val & 0x0FFFFFFFu);
        wr32le(op->fatwin + idx, cur);
        op->dirty = true;
        return true;
    }
    uint32_t total_clusters() {
        uint32_t fatsectors = (uint32_t)(f_fatsz / f_bps);
        return (f_totsec - f_rsvd - f_nfats * fatsectors) / f_spc + 2;
    }
    // one free cluster from the hint on, then from the start. 0 = full
    uint32_t op_alloc(DlOp* op) {
        uint32_t total = total_clusters();
        for (int pass = 0; pass < 2; pass++) {
            uint32_t from = pass == 0 ? (g_alloc_hint > 2 ? g_alloc_hint : 2) : 2;
            uint32_t to = pass == 0 ? total : (g_alloc_hint > 2 && g_alloc_hint < total ? g_alloc_hint : total);
            for (uint32_t cl = from; cl < to; cl++) {
                uint32_t v = 1;
                if (!op_get(op, cl, &v)) return 0;
                if (v == 0) { g_alloc_hint = cl + 1; return cl; }
            }
        }
        return 0;
    }

    struct DirHit {
        bool     found;
        uint32_t ent_c, ent_o;         // where the entry is
        uint8_t  attr;
        uint32_t first, size;
        bool     slot;                 // a free entry exists
        uint32_t slot_c, slot_o;
        uint32_t last_c;               // last cluster of the directory chain
    };
    // walk the directory that starts at dc for an 8.3 name. want_dir picks a
    // directory entry (attr 0x10), else a plain file (not a dir, not a label).
    // 0 = walked (hit->found says if it is there), 4 = io
    int op_find(DlOp* op, uint32_t dc, const char* name83, bool want_dir, DirHit* h) {
        h->found = false; h->slot = false; h->last_c = 0;
        uint32_t c = dc;
        for (int guard = 0; guard < 65536 && c >= 2 && c < 0x0FFFFFF8u; guard++) {
            if (!disk_read(clus_off(c), f_clus, op->dir)) return 4;
            h->last_c = c;
            for (uint32_t o = 0; o + 32 <= f_clus; o += 32) {
                uint8_t* e = op->dir + o;
                if (e[0] == 0) {
                    if (!h->slot) { h->slot = true; h->slot_c = c; h->slot_o = o; }
                    return 0;
                }
                if (e[0] == 0xE5) {
                    if (!h->slot) { h->slot = true; h->slot_c = c; h->slot_o = o; }
                    continue;
                }
                if (e[11] == 0x0F || (e[11] & 0x08)) continue;
                bool isdir = (e[11] & 0x10) != 0;
                bool m = true;
                for (int k = 0; k < 11; k++) if (e[k] != (uint8_t)name83[k]) { m = false; break; }
                if (!m) continue;
                // the name is taken by the other kind (a file where a directory
                // is wanted or the reverse): never make a second entry for it
                if (isdir != want_dir) return 9;
                h->found = true; h->ent_c = c; h->ent_o = o; h->attr = e[11];
                h->first = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
                h->size = rd32(e + 28);
                return 0;
            }
            uint32_t nx = 0x0FFFFFFFu;
            if (!op_get(op, c, &nx)) return 4;
            c = nx;
        }
        return 0;
    }
    // mark the entry free, then give back its cluster chain
    int op_remove(DlOp* op, const DirHit& h) {
        if (!disk_read(clus_off(h.ent_c), f_clus, op->dir)) return 4;
        op->dir[h.ent_o] = 0xE5;
        if (!dl_wr(clus_off(h.ent_c) / g_lbasz, f_clus / g_lbasz, op->dir)) return 4;
        uint32_t c = h.first;
        uint32_t limit = h.size / f_clus + 2;
        for (uint32_t i = 0; i < limit && c >= 2 && c < 0x0FFFFFF8u; i++) {
            uint32_t nx = 0x0FFFFFFFu;
            if (!op_get(op, c, &nx) || !op_set(op, c, 0)) return 4;
            if (c < g_alloc_hint) g_alloc_hint = c;
            c = nx;
        }
        return op_flush(op) ? 0 : 4;
    }
    // write a new entry (file or directory) into the directory at dc. is_dir:
    // one zeroed cluster with "." and ".." (parent 0 = the root). the name must
    // not exist yet (the caller checked). first_out = its first cluster
    int op_create_body(DlOp* op, uint32_t dc, const DirHit& h, const char* name83, const uint8_t* data,
                       uint32_t len, bool is_dir, uint32_t parent, uint32_t* first_out, uint32_t* chain);
    // a failed create gives its clusters back, so a retry on a nearly full
    // volume does not leak a chain each time (best effort)
    int op_create(DlOp* op, uint32_t dc, const DirHit& h, const char* name83, const uint8_t* data,
                  uint32_t len, bool is_dir, uint32_t parent, uint32_t* first_out) {
        uint32_t chain = 0;
        int rc = op_create_body(op, dc, h, name83, data, len, is_dir, parent, first_out, &chain);
        if (rc != 0 && chain >= 2) {
            uint32_t c = chain;
            for (uint32_t i = 0; i < 0x400000u && c >= 2 && c < 0x0FFFFFF8u; i++) {
                uint32_t nx = 0x0FFFFFFFu;
                if (!op_get(op, c, &nx) || !op_set(op, c, 0)) break;
                if (c < g_alloc_hint) g_alloc_hint = c;
                c = nx;
            }
            op_flush(op);
        }
        return rc;
    }
    int op_create_body(DlOp* op, uint32_t dc, const DirHit& h, const char* name83, const uint8_t* data,
                       uint32_t len, bool is_dir, uint32_t parent, uint32_t* first_out, uint32_t* chain) {
        uint32_t nclus = is_dir ? 1 : (len + f_clus - 1) / f_clus;
        uint32_t first = 0, prev = 0;
        uint32_t written = 0;
        // data clusters one at a time: allocate, write the bytes, chain it
        for (uint32_t i = 0; i < nclus; i++) {
            uint32_t cl = op_alloc(op);
            if (!cl) return 6;
            if (!op_set(op, cl, 0x0FFFFFFFu)) return 4;
            if (prev && !op_set(op, prev, cl)) return 4;
            if (!first) { first = cl; *chain = cl; }
            prev = cl;
            for (uint32_t k = 0; k < f_clus; k++) op->data[k] = 0;
            if (is_dir) {
                uint8_t* d = op->data;
                for (int k = 0; k < 11; k++) { d[k] = ' '; d[32 + k] = ' '; }
                d[0] = '.'; d[32] = '.'; d[33] = '.';
                d[11] = 0x10; d[32 + 11] = 0x10;
                d[20] = (uint8_t)(cl >> 16); d[21] = (uint8_t)(cl >> 24);
                d[26] = (uint8_t)cl; d[27] = (uint8_t)(cl >> 8);
                d[32 + 20] = (uint8_t)(parent >> 16); d[32 + 21] = (uint8_t)(parent >> 24);
                d[32 + 26] = (uint8_t)parent; d[32 + 27] = (uint8_t)(parent >> 8);
            } else {
                uint32_t n = len - written;
                if (n > f_clus) n = f_clus;
                for (uint32_t k = 0; k < n; k++) op->data[k] = data[written + k];
                written += n;
            }
            if (!dl_wr(clus_off(cl) / g_lbasz, f_clus / g_lbasz, op->data)) return 4;
        }
        // a full directory grows by one zeroed cluster
        uint32_t slot_c = h.slot_c, slot_o = h.slot_o;
        if (!h.slot) {
            uint32_t ext = op_alloc(op);
            if (!ext) return 6;
            for (uint32_t k = 0; k < f_clus; k++) op->data[k] = 0;
            if (!dl_wr(clus_off(ext) / g_lbasz, f_clus / g_lbasz, op->data)) return 4;
            if (!op_set(op, ext, 0x0FFFFFFFu) || !op_set(op, h.last_c, ext)) return 4;
            slot_c = ext; slot_o = 0;
        }
        if (!op_flush(op)) return 4;
        // the entry last
        if (!disk_read(clus_off(slot_c), f_clus, op->dir)) return 4;
        uint8_t* e = op->dir + slot_o;
        for (int k = 0; k < 32; k++) e[k] = 0;
        for (int k = 0; k < 11; k++) e[k] = (uint8_t)name83[k];
        e[11] = is_dir ? 0x10 : 0x20;
        e[20] = (uint8_t)(first >> 16); e[21] = (uint8_t)(first >> 24);
        e[26] = (uint8_t)first; e[27] = (uint8_t)(first >> 8);
        wr32le(e + 28, is_dir ? 0 : len);
        uint16_t dt = (uint16_t)(((2026 - 1980) << 9) | (1 << 5) | 1);
        e[16] = (uint8_t)dt; e[17] = (uint8_t)(dt >> 8);
        e[18] = (uint8_t)dt; e[19] = (uint8_t)(dt >> 8);
        e[24] = (uint8_t)dt; e[25] = (uint8_t)(dt >> 8);
        if (!dl_wr(clus_off(slot_c) / g_lbasz, f_clus / g_lbasz, op->dir)) return 4;
        (void)dc;
        if (first_out) *first_out = first;
        return 0;
    }
    // "FIRMWARE/IWLWIFI/MANIFEST.TXT" -> 11 char 8.3 component, uppercased.
    // false on anything that is not a plain 8.3 name
    bool comp83(const char* s, int n, char out[11]) {
        for (int k = 0; k < 11; k++) out[k] = ' ';
        int dot = -1;
        for (int i = 0; i < n; i++) if (s[i] == '.') { if (dot >= 0) return false; dot = i; }
        int bl = dot < 0 ? n : dot, el = dot < 0 ? 0 : n - dot - 1;
        if (bl < 1 || bl > 8 || el > 3 || (dot >= 0 && el == 0)) return false;
        for (int i = 0; i < n; i++) {
            if (i == dot) continue;
            char c = s[i];
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '~';
            if (!ok) return false;
            if (i < bl) out[i] = c; else out[8 + (i - dot - 1)] = c;
        }
        return true;
    }
}

int DiskLog::RemoveRootFile(const char* name83) {
    if (!name83 || !ensure_root()) return 1;
    if (f_clus == 0 || f_clus > 65536 || f_totsec == 0 || f_fatsz == 0) return 1;
    rootpos_drop(name83);
    if (!dl_lock()) return 4;
    DlOp op;
    int rc = 4;
    if (op_open(&op)) {
        DirHit h;
        rc = op_find(&op, f_root, name83, false, &h);
        if (rc == 0) rc = h.found ? op_remove(&op, h) : 2;
        if (rc == 0 && !dl_fsinfo_unknown(op.data, op.iobuf)) rc = 4;
    }
    op_close(&op);
    dl_unlock();
    // a guest image that is gone must not stay armed or reported
    for (int gi = 0; gi < 2 && rc == 0; gi++) {
        bool m = true;
        for (int k = 0; k < 11; k++) if (g_guest_img[gi].name83[k] != name83[k]) { m = false; break; }
        if (m && !g_guest_img[gi].part) { g_guest_img[gi].lba = g_guest_img[gi].len = 0; g_guest_img[gi].why = 1; }
    }
    return rc;
}

int DiskLog::CreateRootFileEmpty(const char* name83) {
    if (!name83 || !ensure_root()) return 1;
    if (f_clus == 0 || f_clus > 65536 || f_totsec == 0 || f_fatsz == 0) return 1;
    rootpos_drop(name83);
    if (!dl_lock()) return 4;
    DlOp op;
    int rc = 4;
    if (op_open(&op)) {
        DirHit h;
        rc = op_find(&op, f_root, name83, false, &h);
        if (rc == 0 && h.found) rc = 7;
        else if (rc == 0) {
            uint32_t first = 0;
            rc = op_create(&op, f_root, h, name83, nullptr, 0, false, 0, &first);
        }
    }
    op_close(&op);
    dl_unlock();
    return rc;
}

int DiskLog::RenameRootFile(const char* from83, const char* to83) {
    if (!from83 || !to83 || !ensure_root()) return 1;
    if (f_clus == 0 || f_clus > 65536) return 1;
    rootpos_drop(from83);
    rootpos_drop(to83);
    if (!dl_lock()) return 4;
    DlOp op;
    int rc = 4;
    if (op_open(&op)) {
        DirHit h, t;
        rc = op_find(&op, f_root, to83, false, &t);
        if (rc == 0 && t.found) rc = 7;
        if (rc == 0) rc = op_find(&op, f_root, from83, false, &h);
        if (rc == 0 && !h.found) rc = 2;
        // one directory sector rewritten in place: the file has one name or the other
        if (rc == 0 && !disk_read(clus_off(h.ent_c), f_clus, op.dir)) rc = 4;
        if (rc == 0) {
            for (int k = 0; k < 11; k++) op.dir[h.ent_o + k] = (uint8_t)to83[k];
            if (!dl_wr(clus_off(h.ent_c) / g_lbasz, f_clus / g_lbasz, op.dir)) rc = 4;
        }
    }
    op_close(&op);
    dl_unlock();
    return rc;
}

// the new bytes land under a side name first; the old file goes only once they
// are all on disk, then the side name becomes the real one. a full partition or
// an io error leaves the old file as it was
int DiskLog::WriteRootFileReplace(const char* name83, const void* data, uint32_t len) {
    char side[11];
    for (int k = 0; k < 11; k++) side[k] = name83[k];
    side[8] = '~'; side[9] = 'N'; side[10] = 'W';
    FinishReplace(name83);
    int r = RemoveRootFile(side);
    if (r != 0 && r != 2) return r;
    r = WriteRootFile(side, data, len);
    if (r != 0) { RemoveRootFile(side); return r; }
    be_flush();
    // both names live in one directory cluster on every root we make: one write takes the old name
    // away and gives it to the new file, so a power cut finds one or the other.
    if (!dl_lock()) return 4;
    DlOp op;
    int rc = 4;
    bool done = false;
    if (op_open(&op)) {
        DirHit o, n;
        rc = op_find(&op, f_root, name83, false, &o);
        if (rc == 0) rc = op_find(&op, f_root, side, false, &n);
        if (rc == 0 && !n.found) rc = 2;
        if (rc == 0 && o.found && o.ent_c == n.ent_c) {
            if (!disk_read(clus_off(o.ent_c), f_clus, op.dir)) rc = 4;
            if (rc == 0) {
                op.dir[o.ent_o] = 0xE5;
                for (int k = 0; k < 11; k++) op.dir[n.ent_o + k] = (uint8_t)name83[k];
                if (!dl_wr(clus_off(o.ent_c) / g_lbasz, f_clus / g_lbasz, op.dir)) rc = 4;
            }
            if (rc == 0) {
                done = true;
                be_flush();   // before the old clusters are free to be used again
                if (op_remove(&op, o) == 0) dl_fsinfo_unknown(op.data, op.iobuf);   // a failure only leaks them
            }
        }
    }
    op_close(&op);
    dl_unlock();
    if (rc || done) { rootpos_drop(name83); rootpos_drop(side); return rc; }
    r = RemoveRootFile(name83);
    if (r != 0 && r != 2) return r;
    return RenameRootFile(side, name83);   // cut between the two: FinishReplace
}

// a cut between the last two steps of WriteRootFileReplace left the new file under its side
// name only
void DiskLog::FinishReplace(const char* name83) {
    char side[11];
    for (int k = 0; k < 11; k++) side[k] = name83[k];
    side[8] = '~'; side[9] = 'N'; side[10] = 'W';
    uint64_t sz = 0;
    if (StatRootFile(name83, &sz) != 2 || StatRootFile(side, &sz) != 0 || sz == 0) return;
    int rc = RenameRootFile(side, name83);
    SerialLogger::Log("[disklog] finished an interrupted replace of ");
    for (int k = 0; k < 8 && name83[k] != ' '; k++) { char c[2] = { name83[k], 0 }; SerialLogger::Log(c); }
    SerialLogger::Log(rc == 0 ? "\r\n" : ": FAILED\r\n");
}

// the setup formats the KURONO partition this session has open: from here on nothing is read from
// it or written to it, log included, until Reopen.
static void rext_forget();
void DiskLog::Close() {
    // one gate, taken once: taking it here and then waiting for it again spins for a second.
    for (int i = 0; i < 5000; i++) {   // a log flush under way ends first
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&g_busy, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
        Scheduler::SleepMs(1);
    }
    g_closed = true;
    __atomic_add_fetch(&g_vol_gen, 1u, __ATOMIC_ACQ_REL);   // every file position known so far is void
    g_ready = false;
    g_window = false;
    f_clus = 0;
    g_kfs_lba = 0; g_kfs_len = 0; g_kfs_status = "closed: the setup formats this partition";
    for (int gi = 0; gi < 2; gi++) { g_guest_img[gi].lba = g_guest_img[gi].len = 0; g_guest_img[gi].part = false; g_guest_img[gi].why = 1; }
    be_window(1, 0, 0); be_window(2, 0, 0); be_window(3, 0, 0);
    g_narrowed = true;
    g_status = "closed: the setup formats this partition";
    // where files were on the old volume means nothing on the new one
    for (auto& e : g_rootpos) e.valid = false;
    g_wat.valid = false;
    rext_forget();
    __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    SerialLogger::Log("[disklog] closed: the KURONO partition is about to be formatted\r\n");
}
void DiskLog::Reopen() { g_closed = false; }

int DiskLog::WritePathFile(const char* path, const void* data, uint32_t len) {
    if (!path || !data || len == 0 || !ensure_root()) return 1;
    if (f_clus == 0 || f_clus > 65536 || f_totsec == 0 || f_fatsz == 0) return 1;
    // split into at most 4 components, all plain 8.3
    char comps[4][11];
    int nc = 0;
    for (int i = 0; path[i]; ) {
        int j = i;
        while (path[j] && path[j] != '/') j++;
        if (j == i || nc >= 4 || !comp83(path + i, j - i, comps[nc])) return 8;
        nc++;
        i = path[j] ? j + 1 : j;
    }
    if (nc < 2) return 8;                 // root files go through WriteRootFile
    if (!dl_lock()) return 4;
    DlOp op;
    int rc = 4;
    if (op_open(&op)) {
        uint32_t dc = f_root;
        rc = 0;
        for (int i = 0; i < nc - 1 && rc == 0; i++) {
            DirHit h;
            rc = op_find(&op, dc, comps[i], true, &h);
            if (rc) break;
            if (h.found) { dc = h.first; if (dc < 2) rc = 5; continue; }
            uint32_t nd = 0;
            rc = op_create(&op, dc, h, comps[i], nullptr, 0, true, dc == f_root ? 0 : dc, &nd);
            dc = nd;
        }
        if (rc == 0) {
            DirHit h;
            rc = op_find(&op, dc, comps[nc - 1], false, &h);
            if (rc == 0 && h.found) {
                rc = op_remove(&op, h);
                if (rc == 0) rc = op_find(&op, dc, comps[nc - 1], false, &h);
            }
            if (rc == 0) rc = op_create(&op, dc, h, comps[nc - 1], (const uint8_t*)data, len, false, 0, nullptr);
        }
        if (rc == 0 && !dl_fsinfo_unknown(op.data, op.iobuf)) rc = 4;
    }
    op_close(&op);
    dl_unlock();
    return rc;
}

int DiskLog::ReadPathFile(const char* path, void* dst, uint32_t cap, uint32_t* size_out) {
    if (size_out) *size_out = 0;
    if (!path || !dst || !ensure_root()) return 1;
    if (f_clus == 0 || f_clus > 65536) return 1;
    char comps[4][11];
    int nc = 0;
    for (int i = 0; path[i]; ) {
        int j = i;
        while (path[j] && path[j] != '/') j++;
        if (j == i || nc >= 4 || !comp83(path + i, j - i, comps[nc])) return 8;
        nc++;
        i = path[j] ? j + 1 : j;
    }
    if (nc < 1) return 8;
    if (!dl_lock()) return 4;
    DlOp op;
    int rc = 4;
    if (op_open(&op)) {
        uint32_t dc = f_root;
        rc = 0;
        DirHit h;
        for (int i = 0; i < nc && rc == 0; i++) {
            rc = op_find(&op, dc, comps[i], i < nc - 1, &h);
            if (rc == 0 && !h.found) rc = 2;
            if (rc == 0 && i < nc - 1) { dc = h.first; if (dc < 2) rc = 5; }
        }
        if (rc == 0 && h.size > cap) rc = 3;
        if (rc == 0) {
            // follow the chain one cluster at a time (small files: manifests)
            uint32_t c = h.first, done = 0;
            while (done < h.size) {
                if (c < 2 || c >= 0x0FFFFFF8u) { rc = 5; break; }
                if (!disk_read(clus_off(c), f_clus, op.data)) { rc = 4; break; }
                uint32_t n = h.size - done;
                if (n > f_clus) n = f_clus;
                for (uint32_t k = 0; k < n; k++) ((uint8_t*)dst)[done + k] = op.data[k];
                done += n;
                uint32_t nx = 0x0FFFFFFFu;
                if (done < h.size && !op_get(&op, c, &nx)) { rc = 4; break; }
                c = nx;
            }
            if (rc == 0 && size_out) *size_out = h.size;
        }
    }
    op_close(&op);
    dl_unlock();
    return rc;
}


// backup and restore support on the KURONO partition, behind the same busy gate as other
// root writers. restore builds each file under a temporary name and swaps names.
static uint8_t lfn_checksum(const uint8_t* n11) {
    uint8_t s = 0;
    for (int k = 0; k < 11; k++) s = (uint8_t)(((s & 1) ? 0x80 : 0) + (s >> 1) + n11[k]);
    return s;
}
static void lfn_piece(uint16_t* dst, uint32_t base, const uint8_t* p, uint32_t chars) {
    for (uint32_t i = 0; i < chars; i++) {
        uint32_t at = base + i;
        if (at >= 255) break;
        dst[at] = (uint16_t)(p[2 * i] | ((uint16_t)p[2 * i + 1] << 8));
    }
}
static void utf16_to_utf8(const uint16_t* in, uint32_t n, char* out, int cap) {
    int o = 0;
    for (uint32_t i = 0; i < n && o < cap - 1; i++) {
        uint32_t c = in[i];
        if (c == 0 || c == 0xFFFF) break;
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (in[i + 1] - 0xDC00);
            i++;
        }
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) {
            if (o + 2 > cap - 1) break;
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            if (o + 3 > cap - 1) break;
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            if (o + 4 > cap - 1) break;
            out[o++] = (char)(0xF0 | (c >> 18));
            out[o++] = (char)(0x80 | ((c >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = 0;
}

int DiskLog::ListDirEntries(const char* path, DirEnt* out, int max) {
    if (!out || max <= 0 || !ensure_root()) return -1;
    if (f_clus == 0 || f_clus > 65536) return -1;
    char comps[4][11];
    int nc = 0;
    for (int i = 0; path && path[i]; ) {
        int j = i;
        while (path[j] && path[j] != '/') j++;
        if (j == i || nc >= 4 || !comp83(path + i, j - i, comps[nc])) return -1;
        nc++;
        i = path[j] ? j + 1 : j;
    }
    if (!dl_lock()) return -1;
    DlOp op;
    int n = -1;
    if (op_open(&op)) {
        uint32_t dc = f_root;
        int rc = 0;
        for (int i = 0; i < nc && rc == 0; i++) {
            DirHit h;
            rc = op_find(&op, dc, comps[i], true, &h);
            if (rc == 0 && !h.found) rc = 2;
            if (rc == 0) { dc = h.first; if (dc < 2) rc = 5; }
        }
        if (rc == 2) n = -2;
        else if (rc == 0) {
            n = 0;
            uint32_t c = dc;
            bool end = false;
            uint16_t lfn[255];
            bool lfn_have = false;
            uint8_t lfn_ck = 0;
            for (int guard = 0; guard < 65536 && !end && c >= 2 && c < 0x0FFFFFF8u && n >= 0; guard++) {
                if (!disk_read(clus_off(c), f_clus, op.dir)) { n = -1; break; }
                for (uint32_t o = 0; o + 32 <= f_clus; o += 32) {
                    const uint8_t* e = op.dir + o;
                    if (e[0] == 0) { end = true; break; }
                    if (e[0] == 0xE5) { lfn_have = false; continue; }
                    if (e[11] == 0x0F) {
                        uint8_t ord = e[0] & 0x1F;
                        if (e[0] & 0x40) { for (int k = 0; k < 255; k++) lfn[k] = 0xFFFF; lfn_have = true; lfn_ck = e[13]; }
                        if (lfn_have && ord >= 1 && ord <= 20) {
                            uint32_t base = (uint32_t)(ord - 1) * 13;
                            lfn_piece(lfn, base, e + 1, 5);
                            lfn_piece(lfn, base + 5, e + 14, 6);
                            lfn_piece(lfn, base + 11, e + 28, 2);
                        }
                        continue;
                    }
                    if (e[11] & 0x08) { lfn_have = false; continue; }
                    if (e[0] == '.' ) { lfn_have = false; continue; }   // "." and ".."
                    if (n >= max) { n = -3; break; }   // more than the caller made room for
                    DirEnt& d = out[n++];
                    for (int k = 0; k < 11; k++) d.name83[k] = (char)e[k];
                    d.name83[11] = 0;
                    d.name[0] = 0;
                    if (lfn_have && lfn_checksum(e) == lfn_ck) utf16_to_utf8(lfn, 255, d.name, sizeof(d.name));
                    lfn_have = false;
                    d.attr = e[11];
                    d.size = (e[11] & 0x10) ? 0 : rd32(e + 28);
                    d.first = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
                    d.wtime = rd16(e + 22); d.wdate = rd16(e + 24);
                }
                if (end || n < 0) break;
                uint32_t nx = 0x0FFFFFFFu;
                if (!op_get(&op, c, &nx)) { n = -1; break; }
                c = nx;
            }
        }
    }
    op_close(&op);
    dl_unlock();
    return n;
}

// long-name media files below the KURONO root MEDIA folder: delete and rename through
// FAT32 (src/drivers/media_fat.cpp, host tested on a real image). all FAT copies and
// FSInfo are kept consistent.
namespace {
    struct MediaKernelIo { uint8_t* tmp; };
    bool mk_read(void*, uint64_t off, uint32_t len, uint8_t* out) {
        return disk_read(off, len, out);
    }
    bool mk_write(void*, uint64_t off, const void* src, uint32_t len,
                  uint8_t* scratch, uint32_t scratch_len) {
        if (!scratch || scratch_len < 16384) return false;
        const uint8_t* p = (const uint8_t*)src;
        uint32_t done = 0;
        while (done < len) {
            uint32_t n = len - done;
            if (n > 8192) n = 8192;
            // an aligned 8 kb span plus one lba on each side fits the 16 kb scratch
            if (!dl_wr_span(off + done, n, p + done, scratch)) return false;
            done += n;
        }
        return true;
    }
    bool mk_flush(void*) { return be_flush(); }
    void* mk_alloc(void*, uint32_t n) { return PMM::AllocBytes(n); }
    void mk_free(void*, void* p, uint32_t n) { PMM::FreeBytes(p, n); }
}

int DiskLog::MediaRemove(const char* rel) {
    if (!rel || !ensure_root()) return 1;
    if (f_clus == 0 || f_clus > 65536 || f_totsec == 0 || f_fatsz == 0) return 1;
    if (!dl_lock()) return 4;
    MediaFatGeom g = {};
    g.vol_base = g_part_lo * g_lbasz;
    g.fat_off = f_fat_off;
    g.data_off = f_data_off;
    g.fatsz = f_fatsz;
    g.clus = f_clus;
    g.root = f_root;
    g.totsec = f_totsec;
    g.nfats = f_nfats;
    g.bps = f_bps;
    g.spc = f_spc;
    g.rsvd = f_rsvd;
    g.fsinfo = f_fsinfo;
    g.bkboot = f_bkboot;
    g.alloc_hint = g_alloc_hint;
    MediaKernelIo ki = { nullptr };
    MediaFatIo io = { &ki, mk_read, mk_write, mk_flush, mk_alloc, mk_free };
    int rc = MediaFatRemove(&g, &io, rel);
    g_alloc_hint = g.alloc_hint;
    dl_unlock();
    return rc;
}

int DiskLog::MediaRename(const char* old_rel, const char* new_rel) {
    if (!old_rel || !new_rel || !ensure_root()) return 1;
    if (f_clus == 0 || f_clus > 65536 || f_totsec == 0 || f_fatsz == 0) return 1;
    if (!dl_lock()) return 4;
    MediaFatGeom g = {};
    g.vol_base = g_part_lo * g_lbasz;
    g.fat_off = f_fat_off;
    g.data_off = f_data_off;
    g.fatsz = f_fatsz;
    g.clus = f_clus;
    g.root = f_root;
    g.totsec = f_totsec;
    g.nfats = f_nfats;
    g.bps = f_bps;
    g.spc = f_spc;
    g.rsvd = f_rsvd;
    g.fsinfo = f_fsinfo;
    g.bkboot = f_bkboot;
    g.alloc_hint = g_alloc_hint;
    MediaKernelIo ki = { nullptr };
    MediaFatIo io = { &ki, mk_read, mk_write, mk_flush, mk_alloc, mk_free };
    int rc = MediaFatRename(&g, &io, old_rel, new_rel);
    g_alloc_hint = g.alloc_hint;
    dl_unlock();
    return rc;
}

// write bytes into an existing, contiguous, root file: [off, off+len) must lie inside its
// size. 0 ok, 1 no partition / bad args, 2 missing, 3 outside the file, 4 io, 5 fragmented
int DiskLog::WriteRootFileAt(const char* name83, uint64_t off, const void* data, uint32_t len) {
    if (!name83 || !data || !ensure_root()) return 1;
    if (len == 0) return 0;
    if (len > (1u << 20) || f_clus == 0 || f_clus > 65536 || g_lbasz > 4096) return 1;
    if (!dl_lock()) return 4;
    static uint8_t* wbuf = nullptr;          // 1 MiB + two lbas, under the gate
    int rc = 4;
    if (!wbuf) wbuf = (uint8_t*)PMM::AllocBytes((1u << 20) + 8192);
    bool same = g_wat.valid;
    for (int k = 0; same && k < 11; k++) if (g_wat.name[k] != name83[k]) same = false;
    if (!wbuf) { dl_unlock(); return 4; }
    if (!same) {
        g_wat.valid = false;
        DlOp op;
        DirHit h;
        bool ok = op_open(&op) && op_find(&op, f_root, name83, false, &h) == 0;
        if (ok && (!h.found || h.size == 0 || h.first < 2)) rc = 2;
        else if (ok) {
            uint32_t nclus = (h.size + f_clus - 1) / f_clus;
            bool contig = true;
            for (uint32_t i = 0; i + 1 < nclus && contig; i++) {
                uint32_t nx = 0;
                if (!op_get(&op, h.first + i, &nx)) { ok = false; break; }
                if (nx != h.first + i + 1) contig = false;
            }
            uint64_t foff = clus_off(h.first);
            if (ok && !contig) rc = 5;
            else if (ok && (foff < g_part_lo * g_lbasz || foff + (uint64_t)nclus * f_clus > g_part_end * g_lbasz)) rc = 5;
            else if (ok) {
                for (int k = 0; k < 11; k++) g_wat.name[k] = name83[k];
                g_wat.byte_off = foff; g_wat.size = h.size; g_wat.valid = true;
                same = true;
            }
        }
        op_close(&op);
    }
    if (same && g_wat.valid) {
        if (off + len > g_wat.size) rc = 3;
        else {
            uint64_t abs = g_wat.byte_off + off;
            uint64_t start = abs / g_lbasz * g_lbasz;
            uint64_t end = (abs + len + g_lbasz - 1) / g_lbasz * g_lbasz;
            uint32_t span = (uint32_t)(end - start);
            bool ok = true;
            // the partial first / last lba keep the file's own bytes around the new ones
            if (start != abs) ok = disk_read(start, g_lbasz, wbuf);
            if (ok && end != abs + len && (span > g_lbasz || start == abs)) ok = disk_read(end - g_lbasz, g_lbasz, wbuf + span - g_lbasz);
            if (ok) {
                memcpy(wbuf + (abs - start), data, len);
                // a bound check against the whole partition on top of the file's extent
                ok = start >= g_part_lo * g_lbasz && end <= g_part_end * g_lbasz &&
                     dl_wr(start / g_lbasz, span / g_lbasz, wbuf);
            }
            rc = ok ? 0 : 4;
        }
    }
    dl_unlock();
    return rc;
}

int DiskLog::SetRootFileTime(const char* name83, uint16_t wdate, uint16_t wtime) {
    if (!name83 || !ensure_root() || f_clus == 0 || f_clus > 65536) return 1;
    if (!dl_lock()) return 4;
    DlOp op;
    int rc = 4;
    if (op_open(&op)) {
        DirHit h;
        rc = op_find(&op, f_root, name83, false, &h);
        if (rc == 0 && !h.found) rc = 2;
        if (rc == 0 && !disk_read(clus_off(h.ent_c), f_clus, op.dir)) rc = 4;
        if (rc == 0) {
            uint8_t* e = op.dir + h.ent_o;
            if (wdate == 0) wdate = (uint16_t)(((2026 - 1980) << 9) | (1 << 5) | 1);
            wr16le(e + 14, wtime); wr16le(e + 16, wdate); wr16le(e + 18, wdate);
            wr16le(e + 22, wtime); wr16le(e + 24, wdate);
            if (!dl_wr(clus_off(h.ent_c) / g_lbasz, f_clus / g_lbasz, op.dir)) rc = 4;
        }
    }
    op_close(&op);
    dl_unlock();
    rootpos_drop(name83);
    return rc;
}

// free bytes on the volume and the longest run of contiguous free clusters, in bytes
bool DiskLog::RootSpace(uint64_t* free_bytes, uint64_t* longest_run_bytes) {
    if (!ensure_root() || f_clus == 0 || f_totsec == 0 || f_fatsz == 0) return false;
    if (!dl_lock()) return false;
    uint32_t total = total_clusters();
    uint64_t freec = 0, run = 0, best = 0;
    bool ok = true;
    const uint32_t WIN = 128u * 1024u;          // fat bytes per read (g_buf is 256 KiB)
    uint32_t cl = 2;
    while (cl < total && ok) {
        uint64_t rel = (uint64_t)cl * 4u;
        uint64_t rstart = rel & ~(uint64_t)(g_lbasz - 1);
        uint32_t span = WIN;
        if (rstart + span > f_fatsz) span = (uint32_t)(f_fatsz - rstart);
        if (span == 0 || !disk_read(f_fat_off + rstart, span, g_buf)) { ok = false; break; }
        for (; cl < total; cl++) {
            uint64_t eo = (uint64_t)cl * 4u;
            if (eo < rstart || eo + 4 > rstart + span) break;
            if ((rd32(g_buf + (eo - rstart)) & 0x0FFFFFFFu) == 0) { freec++; run++; if (run > best) best = run; }
            else run = 0;
        }
    }
    dl_unlock();
    if (!ok) return false;
    if (free_bytes) *free_bytes = freec * f_clus;
    if (longest_run_bytes) *longest_run_bytes = best * f_clus;
    return true;
}

// the kfs file was replaced (a restore): point the kfs write window at the new extent, and
// close it when the file is not usable. KfsFile / KfsStatus then answer for the new one.
bool DiskLog::RescanKfs() {
    if (!ensure_root()) return false;
    if (!dl_lock()) return false;
    static const char kfs83[11] = { 'K','U','R','O','N','O',' ',' ','K','F','S' };
    uint64_t klba = 0, klen = 0;
    int kr = find_root_file(kfs83, &klba, &klen);
    g_fat_win_off = ~0ull;
    if (kr == 0) {
        g_kfs_lba = klba; g_kfs_len = klen; g_kfs_status = "ok";
        be_window(2, klba, klba + klen / g_lbasz);
    } else {
        g_kfs_lba = 0; g_kfs_len = 0;
        be_window(2, 0, 0);
        g_kfs_status = kr == 2 ? "KURONO.KFS is fragmented" : "KURONO.KFS not usable";
    }
    dl_unlock();
    return kr == 0;
}

bool DiskLog::IoGateTake() { return dl_lock(); }
void DiskLog::IoGateGive() { dl_unlock(); }

void DiskLog::RescanGuestImages() {
    if (!ensure_root()) return;
    if (!dl_lock()) return;
    for (int gi = 0; gi < 2; gi++) {
        GuestImg& im = g_guest_img[gi];
        if (im.part) continue;   // resolve_guest_part below owns it
        uint64_t dlba = 0, dlen = 0;
        im.why = find_root_file(im.name83, &dlba, &dlen);
        im.lba = im.why == 0 ? dlba : 0;
        im.len = im.why == 0 ? dlen : 0;
    }
    dl_unlock();
    resolve_guest_part();   // after the unlock: it reads LXSETUP.CFG under the io gate itself
    resolve_datafs_part();  // and DATAFS.CFG
}

uint32_t DiskLog::ClusterBytes() { return f_clus; }
bool DiskLog::PartitionRange(uint64_t* lo, uint64_t* end) {
    if (!g_window) return false;
    if (lo) *lo = g_part_lo;
    if (end) *end = g_part_end;
    return true;
}

uint32_t DiskLog::LbaSize() { return g_lbasz; }

int DiskLog::ListRootFiles(const char* ext3, char (*names)[12], uint32_t* sizes, int max) {
    if (!ext3 || !names || max <= 0 || !ensure_root()) return -1;
    if (f_clus == 0 || f_clus > 256 * 1024) return -1;
    RootRd* r = rr_open();
    if (!r) return -1;
    uint8_t* dirbuf = (uint8_t*)PMM::AllocBytes(f_clus);
    int n = 0;
    if (dirbuf) {
        uint32_t c = f_root;
        bool end = false;
        for (int guard = 0; guard < 4096 && !end && c >= 2 && c < 0x0FFFFFF8u && n < max; guard++) {
            if (!rr_read(r, clus_off(c), f_clus, dirbuf)) break;
            for (uint32_t o = 0; o + 32 <= f_clus && n < max; o += 32) {
                uint8_t* e = dirbuf + o;
                if (e[0] == 0) { end = true; break; }
                if (e[0] == 0xE5 || e[11] == 0x0F || (e[11] & 0x18)) continue;
                if (e[8] != (uint8_t)ext3[0] || e[9] != (uint8_t)ext3[1] || e[10] != (uint8_t)ext3[2]) continue;
                for (int k = 0; k < 11; k++) names[n][k] = (char)e[k];
                names[n][11] = 0;
                if (sizes) sizes[n] = rd32(e + 28);
                n++;
            }
            if (!end) c = rr_next(r, c);
        }
        PMM::FreeBytes(dirbuf, f_clus);
    } else n = -1;
    rr_close(r);
    return n;
}

namespace {
    struct RootRun { uint64_t foff; uint32_t clus; uint32_t n; };   // file offset, first cluster, cluster count
    struct RootExt { char name[12]; uint32_t size; RootRun* runs; int nruns; uint32_t use; };
    RootExt g_rext[8];
    uint32_t g_rext_clock = 0;
    Spinlock g_rext_lock;
}
static void rext_forget() {
    SpinLockGuard _g(g_rext_lock);
    for (auto& e : g_rext) { if (e.runs) KernelHeap::Free(e.runs); e.runs = nullptr; e.nruns = 0; }
}

static int stream_read(const char* name83, uint32_t first_hint, uint32_t size_hint, uint64_t off, void* dst, uint32_t len);

int DiskLog::ReadRootFileStream(const char* name83, uint64_t off, void* dst, uint32_t len) {
    return stream_read(name83, 0, 0, off, dst, len);
}

int DiskLog::ReadChainAt(uint32_t first, uint32_t size, uint64_t off, void* dst, uint32_t len) {
    if (first < 2 || size == 0) return -1;
    // the run cache is keyed by 11 characters; '#' cannot start an 8.3 name
    char key[12] = "#          ";
    for (int i = 0; i < 8; i++) key[1 + i] = "0123456789ABCDEF"[(first >> (28 - 4 * i)) & 15];
    return stream_read(key, first, size, off, dst, len);
}

static int stream_read(const char* name83, uint32_t first_hint, uint32_t size_hint, uint64_t off, void* dst, uint32_t len) {
    if (!name83 || !dst || !ensure_root()) return -1;
    if (len == 0) return 0;
    // the cached extent list, or build it (one walk of the chain)
    // the reader works on a private copy of the entry's runs: another caller may
    // evict the cache entry (and free its runs) while this one reads.
    RootRun* runs = nullptr; int nruns = 0; uint32_t fsize = 0;
    auto take = [&](const RootExt* e) -> bool {
        runs = (RootRun*)KernelHeap::Alloc(sizeof(RootRun) * (size_t)(e->nruns ? e->nruns : 1));
        if (!runs) return false;
        memcpy(runs, e->runs, sizeof(RootRun) * (size_t)e->nruns);
        nruns = e->nruns; fsize = e->size;
        return true;
    };
    bool found = false;
    {
        SpinLockGuard _g(g_rext_lock);
        for (int i = 0; i < 8; i++)
            if (g_rext[i].runs && !memcmp(g_rext[i].name, name83, 11)) {
                g_rext[i].use = ++g_rext_clock;
                if (!take(&g_rext[i])) return -1;
                found = true;
                break;
            }
    }
    if (!found) {
        RootRd* r = rr_open();
        if (!r) return -1;
        uint32_t first = first_hint, sz = size_hint;
        int rc = first_hint ? 0 : rr_find(r, name83, &first, &sz);
        if (rc != 0 || sz == 0) { rr_close(r); return -1; }
        uint32_t nclus = (uint32_t)(((uint64_t)sz + f_clus - 1) / f_clus);
        int cap = 16, nr = 0;
        RootRun* bld = (RootRun*)KernelHeap::Alloc(sizeof(RootRun) * cap);
        uint32_t c = first, seen = 0;
        while (bld && seen < nclus && c >= 2 && c < 0x0FFFFFF8u) {
            if (nr == cap) {
                RootRun* g = (RootRun*)KernelHeap::Alloc(sizeof(RootRun) * cap * 2);
                if (!g) { KernelHeap::Free(bld); bld = nullptr; break; }
                memcpy(g, bld, sizeof(RootRun) * cap); KernelHeap::Free(bld); bld = g; cap *= 2;
            }
            RootRun& rn = bld[nr++];
            rn.foff = (uint64_t)seen * f_clus; rn.clus = c; rn.n = 1;
            uint32_t cur = c, nxt = rr_next(r, cur);
            seen++;
            while (seen < nclus && nxt == cur + 1) { rn.n++; seen++; cur = nxt; nxt = rr_next(r, cur); }
            c = nxt;
        }
        rr_close(r);
        if (!bld || seen < nclus) { if (bld) KernelHeap::Free(bld); return -1; }
        RootRun* built = bld;
        {
            SpinLockGuard _g(g_rext_lock);
            int v = 0;
            for (int i = 1; i < 8; i++) if (!g_rext[i].runs || (g_rext[v].runs && g_rext[i].use < g_rext[v].use)) v = i;
            if (g_rext[v].runs) KernelHeap::Free(g_rext[v].runs);
            memcpy(g_rext[v].name, name83, 11); g_rext[v].name[11] = 0;
            g_rext[v].size = sz; g_rext[v].runs = built; g_rext[v].nruns = nr; g_rext[v].use = ++g_rext_clock;
            if (!take(&g_rext[v])) return -1;
        }
    }
    struct RunsFree { RootRun* p; ~RunsFree() { if (p) KernelHeap::Free(p); } } _rf{runs};
    if (off >= fsize) return 0;
    if ((uint64_t)len > fsize - off) len = (uint32_t)(fsize - off);
    RootRd* r = rr_open();
    if (!r) return -1;
    uint8_t* out = (uint8_t*)dst;
    uint32_t done = 0;
    int ri = 0;
    while (done < len) {
        uint64_t pos = off + done;
        while (ri < nruns && pos >= runs[ri].foff + (uint64_t)runs[ri].n * f_clus) ri++;
        if (ri >= nruns || pos < runs[ri].foff) break;
        uint64_t in = pos - runs[ri].foff;
        uint64_t avail = (uint64_t)runs[ri].n * f_clus - in;
        uint32_t n = (uint32_t)((len - done) < avail ? (len - done) : avail);
        if (n > BOUNCE_RD - 4096) n = BOUNCE_RD - 4096;
        if (!rr_read(r, clus_off(runs[ri].clus) + in, n, out + done)) break;
        done += n;
    }
    rr_close(r);
    return done ? (int)done : -1;
}

namespace {
    struct MediaWalk {
        RootRd* r;
        DiskLog::MediaFileFn fn;
        void* ctx;
        int files, skipped;
        char path[1024];
    };

    // one utf-16 long name (or the 8.3 name) to utf-8, at most cap-1 bytes. a name too long
    // for the file system keeps its ending, so the type still shows.
    void media_name(const uint16_t* w, int n, char* out, int cap) {
        static char full[256 * 3 + 1];
        int p = 0;
        for (int i = 0; i < n && w[i] && w[i] != 0xFFFF; i++) {
            uint32_t c = w[i];
            if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && w[i + 1] >= 0xDC00 && w[i + 1] < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (w[++i] - 0xDC00);
            if (c == '/' || c < 32) c = '_';
            if (c < 0x80) full[p++] = (char)c;
            else if (c < 0x800) { full[p++] = (char)(0xC0 | (c >> 6)); full[p++] = (char)(0x80 | (c & 63)); }
            else if (c < 0x10000) { full[p++] = (char)(0xE0 | (c >> 12)); full[p++] = (char)(0x80 | ((c >> 6) & 63)); full[p++] = (char)(0x80 | (c & 63)); }
            else { full[p++] = (char)(0xF0 | (c >> 18)); full[p++] = (char)(0x80 | ((c >> 12) & 63)); full[p++] = (char)(0x80 | ((c >> 6) & 63)); full[p++] = (char)(0x80 | (c & 63)); }
        }
        full[p] = 0;
        if (p < cap) { memcpy(out, full, (size_t)p + 1); return; }
        int ext = p;
        while (ext > 0 && full[ext - 1] != '.' && p - ext < 10) ext--;
        int tail = full[ext ? ext - 1 : 0] == '.' ? p - ext + 1 : 0;
        int keep = cap - 1 - tail;
        while (keep > 0 && ((uint8_t)full[keep] & 0xC0) == 0x80) keep--;
        memcpy(out, full, (size_t)keep);
        memcpy(out + keep, full + p - tail, (size_t)tail);
        out[keep + tail] = 0;
    }

    bool media_dir(MediaWalk* m, uint32_t dir, int plen, int depth) {
        uint8_t* d = (uint8_t*)PMM::AllocBytes(f_clus);
        if (!d) return false;
        uint16_t lfn[20 * 13];
        int lfn_n = 0;
        uint8_t sum = 0;
        uint32_t c = dir;
        bool ok = true, end = false;
        for (int guard = 0; guard < 65536 && !end && c >= 2 && c < 0x0FFFFFF8u; guard++, c = rr_next(m->r, c)) {
            if (!rr_read(m->r, clus_off(c), f_clus, d)) { ok = false; break; }
            for (uint32_t o = 0; o + 32 <= f_clus; o += 32) {
                const uint8_t* e = d + o;
                if (e[0] == 0) { end = true; break; }
                if (e[0] == 0xE5) { lfn_n = 0; continue; }
                if (e[11] == 0x0F) {   // a long name piece, last piece first
                    int seq = e[0] & 0x1F;
                    if (seq < 1 || seq > 20) { lfn_n = 0; continue; }
                    if (e[0] & 0x40) { lfn_n = seq * 13; sum = e[13]; memset(lfn, 0, sizeof(lfn)); }
                    if (!lfn_n || e[13] != sum || seq * 13 > lfn_n) { lfn_n = 0; continue; }
                    static const uint8_t at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
                    for (int k = 0; k < 13; k++) lfn[(seq - 1) * 13 + k] = rd16(e + at[k]);
                    continue;
                }
                if (e[11] & 0x08) { lfn_n = 0; continue; }
                uint8_t cs = 0;
                for (int k = 0; k < 11; k++) cs = (uint8_t)(((cs & 1) << 7) + (cs >> 1) + e[k]);
                int n = lfn_n;
                if (n && cs != sum) n = 0;
                lfn_n = 0;
                if (e[0] == '.' || (e[11] & 0x06)) continue;   // hidden and system: desktop.ini and friends
                if (!n) {
                    for (int k = 0; k < 8 && e[k] != ' '; k++) { uint8_t ch = k == 0 && e[0] == 0x05 ? 0xE5 : e[k]; lfn[n++] = (e[12] & 0x08) && ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }
                    if (e[8] != ' ') lfn[n++] = '.';
                    for (int k = 8; k < 11 && e[k] != ' '; k++) lfn[n++] = (e[12] & 0x10) && e[k] >= 'A' && e[k] <= 'Z' ? e[k] + 32 : e[k];
                }
                char name[256];
                media_name(lfn, n, name, sizeof(name));
                int nl = (int)strlen(name);
                if (plen + nl + 2 >= (int)sizeof(m->path) || !nl) { m->skipped++; continue; }
                memcpy(m->path + plen, name, (size_t)nl + 1);
                uint32_t first = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26), size = rd32(e + 28);
                if (e[11] & 0x10) {
                    m->path[plen + nl] = '/';
                    if (depth >= 8 || first < 2 || !media_dir(m, first, plen + nl + 1, depth + 1)) m->skipped++;
                } else if (size && first >= 2) {
                    m->files++;
                    m->fn(m->ctx, m->path, first, size);
                }
            }
        }
        PMM::FreeBytes(d, f_clus);
        return ok;
    }
}

int DiskLog::MediaScan(MediaFileFn fn, void* ctx) {
    if (!fn || !ensure_root() || f_clus == 0 || f_clus > 256 * 1024) return -1;
    RootRd* r = rr_open();
    if (!r) return -1;
    uint32_t first = 0, sz = 0;
    int rc = -2;
    // the directory entry of MEDIA itself (rr_find skips directories)
    uint8_t* d = (uint8_t*)PMM::AllocBytes(f_clus);
    if (d) {
        uint32_t c = f_root;
        bool end = false;
        for (int guard = 0; guard < 4096 && !end && !first && c >= 2 && c < 0x0FFFFFF8u; guard++, c = rr_next(r, c)) {
            if (!rr_read(r, clus_off(c), f_clus, d)) { rc = -1; break; }
            for (uint32_t o = 0; o + 32 <= f_clus; o += 32) {
                const uint8_t* e = d + o;
                if (e[0] == 0) { end = true; break; }
                if (e[0] == 0xE5 || e[11] == 0x0F || !(e[11] & 0x10) || memcmp(e, "MEDIA      ", 11)) continue;
                first = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
                break;
            }
        }
        PMM::FreeBytes(d, f_clus);
    } else rc = -1;
    (void)sz;
    if (first >= 2) {
        static MediaWalk m;
        m.r = r; m.fn = fn; m.ctx = ctx; m.files = 0; m.skipped = 0; m.path[0] = 0;
        rc = media_dir(&m, first, 0, 0) ? m.files : -1;
        if (m.skipped) { SerialLogger::Log("[media] left out (too deep, name too long or unreadable): "); SerialLogger::LogDec(m.skipped); SerialLogger::Log("\r\n"); }
    }
    rr_close(r);
    return rc;
}

int DiskLog::RootFileExtent(const char* name83, uint64_t* lba, uint64_t* bytes, uint32_t* size) {
    if (!name83 || !ensure_root()) return 1;
    RootRd* r = rr_open();
    if (!r) return 4;
    uint32_t first = 0, sz = 0;
    int rc = rr_find(r, name83, &first, &sz);
    if (rc == 0 && (sz == 0 || first < 2)) rc = 2;
    if (rc == 0) {
        uint32_t nclus = (sz + f_clus - 1) / f_clus;
        for (uint32_t i = 0; i + 1 < nclus && rc == 0; i++)
            if (rr_next(r, first + i) != first + i + 1) rc = 5;
        uint64_t foff = clus_off(first);
        uint64_t flen = (uint64_t)nclus * f_clus;
        if (rc == 0 && (foff % g_lbasz || flen % g_lbasz)) rc = 5;
        uint64_t flba = foff / g_lbasz;
        if (rc == 0 && (flba < g_part_lo || flba + flen / g_lbasz > g_part_end)) rc = 5;
        if (rc == 0) {
            if (lba) *lba = flba;
            if (bytes) *bytes = flen;
            if (size) *size = sz;
        }
    }
    rr_close(r);
    return rc;
}

uint32_t DiskLog::VolumeGen() { return __atomic_load_n(&g_vol_gen, __ATOMIC_ACQUIRE); }

bool DiskLog::WriteRootExtent(uint64_t lba, const void* data, uint32_t len, uint32_t gen) {
    if (!g_window || !g_buf || !data || len == 0 || len > 65536 || len % g_lbasz) return false;
    uint32_t n = len / g_lbasz;
    if (lba < g_part_lo || lba + n > g_part_end) return false;   // inside KURONO only
    // a short try only: the holder may be a cooperative proc parked on this very
    // cpu, so a long spin could never succeed. busy = false, the caller keeps
    // the data and retries later.
    bool got = false;
    for (uint32_t i = 0; i < 20000u && !got; i++) {
        uint32_t e = 0;
        got = __atomic_compare_exchange_n(&g_busy, &e, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
        if (!got) __asm__ __volatile__("pause" ::: "memory");
    }
    if (!got) return false;
    // Close() changes both under the same gate: no write starts on a volume that is going
    if (!g_window || gen != VolumeGen()) { __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE); return false; }
    memcpy(g_buf, data, len);
    // the root-file guard window (5): the vm's windows 3 (guest image) and 4 (its disk
    // chunks, vblk) are never touched, so a kernel slot overwritten in place cannot close a
    // guest window mid-write.
    be_window(5, lba, lba + n);
    bool ok = be_write(lba, n, g_buf);
    be_window(5, 0, 0);
    __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    return ok;
}

// the linux guest can live on its own gpt partition instead of an image file.
// LXSETUP.CFG names it by PARTUUID, and it is only taken when it is that one entry, of
// the right type and name, and clear of KURONO.
namespace {
    const uint8_t LXP_TYPE[16] = { 0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
                                   0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 };
    const uint32_t LXP_BUF = 132u * 1024u;   // a 256 x 512 byte entry array + one lba
    uint8_t* g_lxp_buf = nullptr;
    char     g_lxp_guid[40] = "";
    int      g_lxp_distro = -1;              // 0 alpine, 1 debian (the g_guest_img index)
    const char* g_lxp_why = "no partition asked for";
    bool     g_lxp_ioerr = false;            // the last lxp_find failed on a read, not on what it read
    volatile bool g_lxp_known = false;       // LXSETUP.CFG was read (or is missing) and the gpt answered

    uint32_t lxp_crc(const uint8_t* p, uint32_t n) {
        uint32_t c = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < n; i++) {
            c ^= p[i];
            for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
        }
        return ~c;
    }
    // the text form: the first three fields little endian, the rest as stored
    void guid_text(const uint8_t* g, char* out) {
        static const char hx[] = "0123456789abcdef";
        static const int ord[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
        int n = 0;
        for (int i = 0; i < 16; i++) {
            if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
            uint8_t b = g[ord[i]];
            out[n++] = hx[b >> 4]; out[n++] = hx[b & 15];
        }
        out[n] = 0;
    }
    bool lxp_ieq(const char* a, const char* b) {
        for (;; a++, b++) {
            char x = *a, y = *b;
            if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
            if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
            if (x != y) return false;
            if (!x) return true;
        }
    }
    bool lxp_read(uint64_t lba, uint32_t bytes) {
        uint32_t n = (bytes + g_lbasz - 1) / g_lbasz;
        if (!n || (uint64_t)n * g_lbasz > LXP_BUF) return false;
        bool ok = false;
        for (int t = 0; t < 3 && !ok; t++) ok = be_read(lba, n, g_lxp_buf);
        return ok;
    }
    // call under the io gate (dl_lock)
    bool gpt_find_part(const char* want, const char* want_name, uint64_t* lo_out, uint64_t* end_out) {
        g_lxp_ioerr = true;
        if (!g_lxp_buf) g_lxp_buf = (uint8_t*)PMM::AllocBytes(LXP_BUF);
        if (!g_lxp_buf) { g_lxp_why = "no memory"; return false; }
        uint64_t cap = be_capacity();
        if (!lxp_read(1, 512)) { g_lxp_why = "the gpt header could not be read"; return false; }
        g_lxp_ioerr = false;
        uint8_t hdr[512];
        memcpy(hdr, g_lxp_buf, 512);
        static const char sig[8] = { 'E','F','I',' ','P','A','R','T' };
        for (int i = 0; i < 8; i++) if (hdr[i] != (uint8_t)sig[i]) { g_lxp_why = "the disk has no gpt"; return false; }
        uint32_t hsize = rd32(hdr + 12), hcrc = rd32(hdr + 16);
        if (hsize < 92 || hsize > 512) { g_lxp_why = "bad gpt header"; return false; }
        wr32le(hdr + 16, 0);
        if (lxp_crc(hdr, hsize) != hcrc) { g_lxp_why = "the gpt header checksum is wrong"; return false; }
        uint64_t first_usable = rd64(hdr + 40), last_usable = rd64(hdr + 48);
        uint64_t ent_lba = rd64(hdr + 72);
        uint32_t nent = rd32(hdr + 80), esz = rd32(hdr + 84), ecrc = rd32(hdr + 88);
        if (esz < 128 || esz > 512 || nent == 0 || nent > 256 || (uint64_t)nent * esz > LXP_BUF - 4096 ||
            last_usable >= cap || first_usable > last_usable) { g_lxp_why = "bad gpt entry table"; return false; }
        if (!lxp_read(ent_lba, nent * esz)) { g_lxp_ioerr = true; g_lxp_why = "the gpt entries could not be read"; return false; }
        if (lxp_crc(g_lxp_buf, nent * esz) != ecrc) { g_lxp_why = "the gpt entry checksum is wrong"; return false; }
        int hits = 0, hit = -1;
        for (uint32_t i = 0; i < nent; i++) {
            const uint8_t* e = g_lxp_buf + (uint64_t)i * esz;
            bool used = false;
            for (int k = 0; k < 16; k++) if (e[k]) { used = true; break; }
            if (!used) continue;
            char t[40];
            guid_text(e + 16, t);
            if (lxp_ieq(t, want)) { hits++; hit = (int)i; }
        }
        if (hits == 0) { g_lxp_why = "no partition has that guid"; return false; }
        if (hits > 1) { g_lxp_why = "more than one partition has that guid"; return false; }
        const uint8_t* e = g_lxp_buf + (uint64_t)hit * esz;
        for (int k = 0; k < 16; k++) if (e[k] != LXP_TYPE[k]) { g_lxp_why = "the partition is not of the linux filesystem type"; return false; }
        int nl = 0; while (want_name[nl]) nl++;
        for (int k = 0; k < 36; k++) {
            uint16_t ch = rd16(e + 56 + k * 2);
            uint16_t w = (k < nl) ? (uint16_t)want_name[k] : 0;
            if (ch != w) { g_lxp_why = "the partition name does not match"; return false; }
        }
        uint64_t lo = rd64(e + 32), last = rd64(e + 40);
        if (last < lo || lo < first_usable || last > last_usable || last >= cap) { g_lxp_why = "the partition lies outside the disk's usable area"; return false; }
        uint64_t end = last + 1;
        if (g_window && lo < g_part_end && g_part_lo < end) { g_lxp_why = "the partition overlaps KURONO"; return false; }
        for (uint32_t i = 0; i < nent; i++) {
            if ((int)i == hit) continue;
            const uint8_t* o = g_lxp_buf + (uint64_t)i * esz;
            bool used = false;
            for (int k = 0; k < 16; k++) if (o[k]) { used = true; break; }
            if (!used) continue;
            uint64_t olo = rd64(o + 32), oend = rd64(o + 40) + 1;
            if (olo < end && lo < oend) { g_lxp_why = "the partition overlaps another partition"; return false; }
        }
        *lo_out = lo; *end_out = end;
        return true;
    }
    bool lxp_find(const char* want, uint64_t* lo_out, uint64_t* end_out) {
        return gpt_find_part(want, "KURONO-LINUX", lo_out, end_out);
    }
}   // namespace

// DATAFS.CFG names the KURONO-DATA ext4 partition. The partition is found on the nvme gpt by its
// guid, with the same checks as KURONO-LINUX.
static Spinlock g_df_lock;
static bool     g_df_known = false;
static bool     g_df_has = false;
static bool     g_df_journal = false;
static char     g_df_guid[40] = "";
static char     g_df_state[16] = "";
static uint64_t g_df_lo = 0, g_df_end = 0;
static int      g_df_dev = -1;
static const char* g_df_why = "no DATAFS.CFG";

static void resolve_datafs_part() {
        static const char n83[12] = "DATAFS  CFG";
        uint64_t sz = 0;
        char b[513];
        for (unsigned i = 0; i < sizeof(b); i++) b[i] = 0;
        char guid[40]; guid[0] = 0;
        char state[16]; state[0] = 0;
        bool journal = false, fs_ok = true;
        int src = DiskLog::StatRootFile(n83, &sz);
        if (src != 0 && src != 2) {
            SpinLockGuard g(g_df_lock);
            g_df_known = false;
            return;
        }
        if (src == 0 && sz > 0 && sz <= 512 && DiskLog::ReadRootFile(n83, b, sizeof(b) - 1, nullptr) != 0) {
            SpinLockGuard g(g_df_lock);
            g_df_known = false;
            return;
        }
        if (src == 0 && sz > 0 && sz <= 512) {
            b[sizeof(b) - 1] = 0;
            for (char* p = b; *p; ) {
                char* l = p;
                while (*p && *p != '\n') p++;
                if (*p) *p++ = 0;
                int ln = 0; while (l[ln]) ln++;
                while (ln && (l[ln - 1] == '\r' || l[ln - 1] == ' ')) l[--ln] = 0;
                auto key = [&](const char* k) { int i = 0; while (k[i] && l[i] == k[i]) i++; return k[i] == 0 ? l + i : (char*)nullptr; };
                char* v;
                if ((v = key("fs="))) fs_ok = lxp_ieq(v, "ext4");
                else if ((v = key("state="))) { int i = 0; for (; v[i] && i < 15; i++) state[i] = v[i]; state[i] = 0; }
                else if ((v = key("journal="))) journal = (v[0] == '1');
                else if ((v = key("part="))) { int i = 0; for (; v[i] && i < 39; i++) guid[i] = v[i]; guid[i] = 0; }
            }
        }
        if (src == 2) { fs_ok = true; state[0] = 0; guid[0] = 0; }
        bool known = true;
        bool has = false;
        uint64_t lo = 0, end = 0;
        int dev = -1;
        const char* why = "no DATAFS.CFG";
        if (src == 0 && guid[0] != 0) {
            if (!fs_ok) {
                why = "DATAFS.CFG is not ext4";
            } else if (!dl_lock()) {
                known = false;
                why = "busy";
            } else {
                const char* saved_why = g_lxp_why;
                bool saved_io = g_lxp_ioerr;
                bool found = gpt_find_part(guid, "KURONO-DATA", &lo, &end);
                bool ioerr = g_lxp_ioerr;
                const char* gwhy = g_lxp_why;
                dl_unlock();
                g_lxp_why = saved_why;
                g_lxp_ioerr = saved_io;   // the guest partition's diagnostics stay intact
                if (found) {
                    has = true;
                    for (int d = 0; d < BlockDev::Count(); d++) {
                        BlockDevice* bd = BlockDev::Get(d);
                        if (bd && bd->present && bd->driver[0] == 'n' && bd->driver[1] == 'v' &&
                            bd->driver[2] == 'm' && bd->driver[3] == 'e') { dev = d; break; }
                    }
                } else if (!ioerr) {
                    why = gwhy;
                } else {
                    known = false;
                    why = "the gpt could not be read";
                }
            }
        } else if (src == 0) {
            why = "DATAFS.CFG has no part=";
        }
        SpinLockGuard g(g_df_lock);
        g_df_known = known;
        if (!known) return;   // a failed read keeps the last answer (like LXSETUP)
        g_df_has = has;
        g_df_journal = journal;
        g_df_lo = lo; g_df_end = end; g_df_dev = dev;
        g_df_why = why;
        int i = 0; for (; guid[i] && i < 39; i++) g_df_guid[i] = guid[i];
        g_df_guid[i] = 0;
        i = 0; for (; state[i] && i < 15; i++) g_df_state[i] = state[i];
        g_df_state[i] = 0;
        if (has) {
            SerialLogger::Log("[disklog] DATAFS.CFG: KURONO-DATA on its own partition ");
            SerialLogger::Log(guid);
            SerialLogger::Log(", state=");
            SerialLogger::Log(state);
            SerialLogger::Log("\r\n");
        } else if (src == 0) {
            SerialLogger::Log("[disklog] DATAFS.CFG: KURONO-DATA not used, ");
            SerialLogger::Log(why);
            SerialLogger::Log("\r\n");
        }
    }

static void resolve_guest_part() {
    int want = -1;
    char guid[40]; guid[0] = 0;
    bool part = false;
    {
        // only a missing record means "no partition": a read that failed (busy, no
        // memory, io) keeps what was resolved before, so a hiccup never moves the
        // guest back to a file
        static const char n83[12] = "LXSETUP CFG";
        uint64_t sz = 0;
        char b[513];
        for (unsigned i = 0; i < sizeof(b); i++) b[i] = 0;
        int src = DiskLog::StatRootFile(n83, &sz);
        if (src != 0 && src != 2) { g_lxp_known = false; return; }
        if (src == 0 && sz > 0 && sz <= 512 && DiskLog::ReadRootFile(n83, b, sizeof(b) - 1, nullptr) != 0) { g_lxp_known = false; return; }
        if (src == 0 && sz > 0 && sz <= 512) {
            b[sizeof(b) - 1] = 0;
            for (char* p = b; *p; ) {
                char* l = p;
                while (*p && *p != '\n') p++;
                if (*p) *p++ = 0;
                int ln = 0; while (l[ln]) ln++;
                while (ln && (l[ln - 1] == '\r' || l[ln - 1] == ' ')) l[--ln] = 0;
                auto key = [&](const char* k) { int i = 0; while (k[i] && l[i] == k[i]) i++; return k[i] == 0 ? l + i : (char*)nullptr; };
                char* v;
                if ((v = key("disk="))) part = lxp_ieq(v, "partition");
                else if ((v = key("partdistro="))) want = lxp_ieq(v, "debian") ? 1 : lxp_ieq(v, "alpine") ? 0 : -1;
                else if ((v = key("part="))) { int i = 0; for (; v[i] && i < 39; i++) guid[i] = v[i]; guid[i] = 0; }
            }
        }
    }
    if (!part || want < 0 || guid[0] == 0) want = -1;
    g_lxp_known = true;   // the record is read; a failed gpt read below clears it again
    uint64_t lo = 0, end = 0;
    bool found = false;
    if (want >= 0) {
        if (!dl_lock()) { g_lxp_known = false; return; }   // busy: keep the last answer
        found = lxp_find(guid, &lo, &end);
        dl_unlock();
        if (!found && g_lxp_ioerr) { g_lxp_known = false; return; }   // a failed read is not a missing partition
    } else g_lxp_why = "no partition asked for";
    for (int gi = 0; gi < 2; gi++) {
        GuestImg& im = g_guest_img[gi];
        if (gi == want) {
            bool was = im.part && im.lba == lo && im.len == (end - lo) * g_lbasz;
            // readers (GuestImage, ArmGuestImage) take why, then lba and len, unlocked:
            // why goes non-zero first, and to zero only after the extent is in place
            __atomic_store_n(&im.why, 1, __ATOMIC_RELEASE);
            __atomic_thread_fence(__ATOMIC_RELEASE);   // the extent stores stay after it
            im.part = true;
            im.lba = found ? lo : 0;
            im.len = found ? (end - lo) * g_lbasz : 0;
            if (found) __atomic_store_n(&im.why, 0, __ATOMIC_RELEASE);
            if (!was) {
                SerialLogger::Log("[disklog] guest disk on its own partition ");
                SerialLogger::Log(guid);
                if (found) {
                    SerialLogger::Log(": lba "); SerialLogger::LogHex64(lo);
                    SerialLogger::Log(" size "); SerialLogger::LogDec((int)(im.len >> 20)); SerialLogger::Log(" MB\r\n");
                } else {
                    SerialLogger::Log(": not used, "); SerialLogger::Log(g_lxp_why); SerialLogger::Log("\r\n");
                }
            }
        } else if (im.part) {
            // the record names no partition, so it falls back to its file.
            __atomic_store_n(&im.why, 1, __ATOMIC_RELEASE);
            __atomic_thread_fence(__ATOMIC_RELEASE);
            im.part = false;
            im.lba = im.len = 0;
            if (dl_lock()) {
                uint64_t dlba = 0, dlen = 0;
                int w = find_root_file(im.name83, &dlba, &dlen);
                if (w == 0) { im.lba = dlba; im.len = dlen; }
                __atomic_store_n(&im.why, w, __ATOMIC_RELEASE);
                dl_unlock();
            }
        }
    }
    int i = 0; for (; guid[i] && i < 39; i++) g_lxp_guid[i] = guid[i];
    g_lxp_guid[i] = 0;
    g_lxp_distro = want;
}

bool DiskLog::GuestPartitionKnown() { return g_lxp_known; }

// DATAFS.CFG readers: safe to call from any cpu; the record is
// published once per Init/rescan under g_df_lock.
bool DiskLog::DataFsKnown() {
    SpinLockGuard g(g_df_lock);
    return g_df_known;
}
bool DiskLog::DataFsState(char* state, int cap) {
    SpinLockGuard g(g_df_lock);
    if (state && cap > 0) {
        int i = 0; for (; g_df_state[i] && i < cap - 1; i++) state[i] = g_df_state[i];
        state[i] = 0;
    }
    return g_df_known && g_df_state[0] != 0;
}
bool DiskLog::DataFsPartition(uint64_t* lo_lba, uint64_t* end_lba, int* dev) {
    SpinLockGuard g(g_df_lock);
    if (!g_df_has) return false;
    if (lo_lba) *lo_lba = g_df_lo;
    if (end_lba) *end_lba = g_df_end;
    if (dev) *dev = g_df_dev;
    return true;
}

bool DiskLog::GuestIsPartition(const char* name83) {
    for (int gi = 0; gi < 2; gi++) {
        bool m = true;
        for (int k = 0; k < 11; k++) if (g_guest_img[gi].name83[k] != name83[k]) { m = false; break; }
        if (m) return g_guest_img[gi].part;
    }
    return false;
}

const char* DiskLog::GuestPartition(char* guid, int cap, const char** why) {
    if (guid && cap > 0) { int i = 0; for (; g_lxp_guid[i] && i < cap - 1; i++) guid[i] = g_lxp_guid[i]; guid[i] = 0; }
    if (why) *why = g_lxp_why;
    return g_lxp_distro == 0 ? "alpine" : g_lxp_distro == 1 ? "debian" : nullptr;
}

int64_t DiskLog::GuestDiskRead(const char* name83, uint64_t off, void* dst, uint32_t len) {
    uint64_t l = 0, b = 0;
    if (!dst || !len || GuestImage(name83, &l, &b) != 0) return -1;
    if (off >= b || len > b - off || len > 64u * 1024u) return -1;
    if (!dl_lock()) return -1;
    if (!g_lxp_buf) g_lxp_buf = (uint8_t*)PMM::AllocBytes(LXP_BUF);
    if (!g_lxp_buf) { dl_unlock(); return -1; }
    uint64_t lba = l + off / g_lbasz;
    uint32_t skip = (uint32_t)(off % g_lbasz);
    bool ok = lxp_read(lba, skip + len);
    if (ok) memcpy(dst, g_lxp_buf + skip, len);
    dl_unlock();
    return ok ? (int64_t)len : -1;
}

int DiskLog::GuestImage(const char* name83, uint64_t* lba, uint64_t* bytes) {
    for (int gi = 0; gi < 2; gi++) {
        GuestImg& im = g_guest_img[gi];
        bool m = true;
        for (int k = 0; k < 11; k++) if (im.name83[k] != name83[k]) { m = false; break; }
        if (!m) continue;
        int w = __atomic_load_n(&im.why, __ATOMIC_ACQUIRE);
        if (w != 0) return w;
        if (lba) *lba = im.lba;
        if (bytes) *bytes = im.len;
        return 0;
    }
    return 1;
}

bool DiskLog::ArmGuestImage(const char* name83, uint64_t* lba, uint64_t* bytes) {
    uint64_t l = 0, b = 0;
    if (GuestImage(name83, &l, &b) != 0) { be_window(3, 0, 0); return false; }
    // never a window over the table area at the disk's start, whatever raced
    if (l < 34 || b < g_lbasz) { be_window(3, 0, 0); return false; }
    be_window(3, l, l + b / g_lbasz);
    if (lba) *lba = l;
    if (bytes) *bytes = b;
    return true;
}

void DiskLog::DisarmGuestImage() { be_window(3, 0, 0); }

bool DiskLog::KfsFile(uint64_t* lba, uint64_t* bytes) {
    if (g_kfs_len == 0) return false;
    if (lba) *lba = g_kfs_lba;
    if (bytes) *bytes = g_kfs_len;
    return true;
}
const char* DiskLog::KfsStatus() { return g_kfs_status; }

bool DiskLog::BackingRead(uint64_t lba, uint32_t count, void* buf) {
    if (!g_window || !buf || count == 0 || lba < g_part_lo || lba + count < lba || lba + count > g_part_end) return false;
    return be_read(lba, count, buf);
}

bool DiskLog::BackingWrite(uint64_t lba, uint32_t count, const void* buf) {
    if (!g_window || !buf || count == 0 || lba < g_part_lo || lba + count < lba || lba + count > g_part_end) return false;
    return be_write(lba, count, buf);
}

bool DiskLog::BackingFlush() { return be_flush(); }

bool DiskLog::Ready() { return g_ready; }
const char* DiskLog::Status() { return g_status; }

// eager mode flushes the serial hook after every line, on cpu 0 only and not while an nvme
// command is in flight. a firefox launch turns it on until the first window paints, cmd_firefox
// returns, or 90 s. kurono.ffeager=old keeps the old rule.
static volatile bool g_eager_launch = false;
static uint32_t g_eager_t0 = 0;
static void eager_hook() {
    if (g_eager_launch && (uint32_t)(Timer::GetTicks() - g_eager_t0) > 90000u) { DiskLog::LaunchPainted(); return; }
    if (!g_ready || (g_be == BE_NVME && NVMe::Busy())) return;
    DiskLog::Flush();
}
void DiskLog::SetEager(bool on) { if (!on) g_eager_launch = false; SerialLogger::SetLineHook(on ? eager_hook : nullptr); }
extern bool ls_boot_flag(const char* token);
void DiskLog::SetEagerLaunch() {
    g_eager_t0 = Timer::GetTicks();
    g_eager_launch = !ls_boot_flag("kurono.ffeager=old");
    SerialLogger::SetLineHook(eager_hook);
}
bool DiskLog::LaunchPainted() {
    if (!g_eager_launch) return false;
    SetEager(false);
    return true;
}

volatile uint32_t g_usnap_secs = 0;   // kurono.usnap=N
static volatile bool g_worker_flush = false;   // Flush called from WorkerEntry

// stream offset -> file offset, and how many bytes from there before the
// region (head, or the ring's end) ends.
static uint32_t dl_map(uint64_t s, uint32_t* room) {
    if (s < g_head || g_ring == 0) { *room = (s < g_head) ? (uint32_t)(g_head - s) : 0; return (uint32_t)s; }
    uint32_t r = (uint32_t)((s - g_head) % g_ring);
    *room = g_ring - r;
    return g_head + r;
}

bool DiskLog::Flush() {
    if (!g_ready) return true;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&g_busy, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return false;
    bool ok = true;
    uint64_t len = SerialLogger::StreamTotal();
    if (g_ring == 0 && len > g_file_len) len = g_file_len;
    // the writers lapped the memory ring (a log burst > 4 MB between two
    // flushes): skip to what is still there, keep lba alignment, count it.
    uint32_t rs = SerialLogger::StreamRingSize();
    if (rs && len > g_done && len - g_done > rs) {
        uint64_t nd = (len - rs / 2) / g_lbasz * g_lbasz;
        if (nd > g_done) { g_lost += nd - g_done; g_done = nd; }
    }
    // rewrite from the first not-yet-complete lba up to the current end; the
    // trailing partial lba is zero padded and rewritten next time.
    uint64_t start = g_done;
    while (start < len) {
        uint32_t room = 0;
        uint32_t fo = dl_map(start, &room);
        if (room == 0) break;   // no-wrap file is full
        uint64_t left = len - start;
        uint32_t n = (left > BOUNCE) ? BOUNCE : (uint32_t)left;
        // one lba of slack for the wrap marker below
        if (n > BOUNCE - g_lbasz) n = BOUNCE - g_lbasz;
        if (n > room) n = room;
        uint32_t got = SerialLogger::StreamRead(start, (char*)g_buf, n);
        if (got == 0) {
            if (!rs) break;   // linear capture exhausted (no ring)
            // lapped while we copied: jump to what the ring still holds
            uint64_t nd = (SerialLogger::StreamTotal() - rs / 2) / g_lbasz * g_lbasz;
            if (nd <= start) nd = start + g_lbasz;
            g_lost += nd - start; start = nd; g_done = nd;
            continue;
        }
        n = got;
        uint32_t nl = (n + g_lbasz - 1) / g_lbasz;
        for (uint32_t i = n; i < nl * g_lbasz; i++) g_buf[i] = 0;
        uint32_t full = (n / g_lbasz) * g_lbasz;
        bool last = (start + n >= len);
        // once the ring has wrapped, the newest end is followed by the oldest
        // tail lines: put a marker lba right after the newest data so a reader
        // (and tools/disklog_unwrap.py) knows where the session ends.
        uint32_t wl = nl;
        if (last && g_ring && start + n > (uint64_t)g_head + g_ring &&
            fo + (nl + 1) * g_lbasz <= g_head + g_ring) {
            uint8_t* mk = g_buf + nl * g_lbasz;
            for (uint32_t i = 0; i < g_lbasz; i++) mk[i] = 0;
            const char* m1 = "\n===== [disklog] END OF NEWEST DATA. older lines follow; head=";
            uint32_t k = 0;
            for (const char* q = m1; *q && k < g_lbasz - 40; q++) mk[k++] = (uint8_t)*q;
            char d[12]; int nd = 0; uint32_t hv = g_head;
            if (!hv) d[nd++] = '0';
            while (hv && nd < 12) { d[nd++] = (char)('0' + hv % 10); hv /= 10; }
            while (nd) mk[k++] = (uint8_t)d[--nd];
            const char* m2 = " =====\n";
            for (const char* q = m2; *q; q++) mk[k++] = (uint8_t)*q;
            wl = nl + 1;
        }
        if (!be_write(g_file_lba + fo / g_lbasz, wl, g_buf)) { g_status = (g_be == BE_NVME ? "nvme WRITE FAILED while streaming" : "stick WRITE FAILED while streaming"); ok = false; break; }
        start += full;
        g_done = start;
        if (full < n) break;
        // between chunks, from the worker only: Flush also runs from the eager serial hook after
        // any log line, where a yield would land mid-sequence in whatever process logged.
        // g_busy keeps a second flush out.
        if (g_worker_flush) Scheduler::CondResched();
    }
    __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    return ok;
}

// the panic path flushes several times so the disk shows how far it got. the first call stops the
// eager hook and puts nvme in bounded panic mode. interrupted flush keeps g_busy: wait ~250 ms,
// take over, and retry a failed write once.
void DiskLog::PanicFlush() {
    if (!g_ready) return;
    // a fault inside a panic flush re-enters the panic, which flushes again:
    // never nest, the reset must still be reached.
    static volatile uint32_t s_in = 0;
    if (__atomic_exchange_n(&s_in, 1u, __ATOMIC_ACQ_REL)) return;
    static volatile uint32_t s_first = 0;
    if (!__atomic_exchange_n(&s_first, 1u, __ATOMIC_ACQ_REL)) {
        SetEager(false);
        if (g_be == BE_NVME) NVMe::SetPanicIo(true);
        if (g_be == BE_NVME) Ahci::SetPanicIo(true);   // a halted cpu may hold a sata port lock (ahci-perf)
        SerialLogger::Log("[disklog] panic: flushing log to KURONO.LOG\r\n");
    }
    uint64_t t0 = Timer::GetRealMs64();   // tsc ms clock, fine with interrupts off
    for (uint64_t n = 0; __atomic_load_n(&g_busy, __ATOMIC_ACQUIRE) != 0; n++) {
        __asm__ __volatile__("pause");
        if (Timer::GetRealMs64() - t0 > 250u || n > 100000000ull) {
            __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
            break;
        }
    }
    if (!Flush()) Flush();
    __atomic_store_n(&s_in, 0u, __ATOMIC_RELEASE);
}

namespace VmTrace { void Tick(); }
[[noreturn]] void DiskLog::WorkerEntry() {
    // heartbeat every 5 s (uptime + input counters) and a second full
    // inventory at ~20 s for usb devices that enumerate late.
    for (uint32_t tick = 1; ; tick++) {
        VmTrace::Tick();
        if (tick % 5 == 0) HwInfo::Heartbeat();
        if (tick == 20) HwInfo::DumpAll();
        if (tick == 22) HwInfo::KbDiag(1);
        if (tick == 180) HwInfo::KbDiag(2);
        // this worker is the one kernel proc that keeps running while firefox
        // loads the bsp, so it also services the power button, queued power
        // actions and the autosave cadence, before a flush that can block for
        // seconds on a busy disk. one caller wins each via CAS.
        PowerManager::BackgroundTick();
        if (g_lost != g_lost_said) {   // said here, never from inside Flush
            uint64_t d = g_lost - g_lost_said; g_lost_said = g_lost;
            SerialLogger::Log("[disklog] log burst overran the 4 MB memory ring: ");
            SerialLogger::LogDec((int)(d / 1024)); SerialLogger::Log(" KB never reached KURONO.LOG\r\n");
        }
        if (g_usnap_secs && tick % g_usnap_secs == 0) {   // kurono.usnap=N, before the flush, kls dropped for it
            LinuxSyscall::LayerLock();
            LinuxSyscall::DumpAllUserThreads("usnap");
            LinuxSyscall::LayerUnlock();
        }
        // `kos crash` records: KPANIC.LOG found (or made) once the log runs,
        // then user-fault records queued since go out
        if (tick == 2) KPanicLog::BootInit();
        else if (tick > 2) KPanicLog::FlushPending();
        FreezeRec::Poll();   // one of the two freeze monitor heartbeats
        g_worker_flush = true;
        Flush();
        g_worker_flush = false;
        Scheduler::SleepMs(1000);
    }
}

// the gpt unique guid of the KURONO partition, for the backup manifest
bool DiskLog::KuronoPartitionGuid(char* out, int cap) {
    if (!out || cap < 37 || !g_window) return false;
    out[0] = 0;
    if (!dl_lock()) return false;
    bool found = false;
    uint8_t hdr[92];
    if (disk_read((uint64_t)g_lbasz, 92, hdr) && hdr[0] == 'E' && hdr[1] == 'F' && hdr[2] == 'I') {
        uint64_t ent_lba = rd64(hdr + 72);
        uint32_t nent = rd32(hdr + 80), esz = rd32(hdr + 84);
        if (esz >= 128 && esz <= 512 && nent && nent <= 256) {
            for (uint32_t i = 0; i < nent && !found; i++) {
                uint8_t e[128];
                if (!disk_read(ent_lba * g_lbasz + (uint64_t)i * esz, 128, e)) break;
                if (rd64(e + 32) == g_part_lo) { guid_text(e + 16, out); found = true; }
            }
        }
    }
    dl_unlock();
    return found;
}

// end of file.
