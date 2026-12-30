// the data volume: DATAFS.CFG, KURONO-DATA discovery, mount and unmount. see datafs.h.
// the mount goes through the legacy static Ext4 driver (INTERFACES 1 fallback), because
// Ext4Vol is not in this tree yet. Active() returns false, so persist and power do not
// change behaviour.
#include "datafs.h"
#include "../drivers/ahci.h"
#include "../drivers/blockdev.h"
#include "../drivers/disklog.h"
#include "../drivers/nvme.h"
#include "../drivers/serial.h"
#include "../kernel/heap.h"
#include "../linux/ext4.h"
#include "../hal/hal.h"
#include "mount_table.h"
#include "kvfs.h"       // the migration copy walks the restored KVFS tree
#include "persist.h"    // RestoreApps for a large /apps before migrating it
#include "kfs.h"        // KFS::Exists: does the snapshot hold /apps?
#include "ext4_mkfs.h"  // blank partitions are formatted with kurono.datafs.format=1.
#include "../system/installer_disk.h"      // DataRoom
#include "../system/installer_service.h"   // MakeData puts KURONO-DATA in the free space.
#include "../linux/ls_mm.h"   // lsx::Ext4MapFlushAll: flush dirty MAP_SHARED pages before unmount (#16)
#include "../kernel/time.h"    // NowUTCDateTime fills in migrated=<date>.
#include "../drivers/fat_label.h"
#include "../kernel/kcrash.h"  // KPanicLog::LogTail for DATAFS.ERR
#include "../kernel/pmm.h"     // overlay cap from free frames (R1)
#include "../system/kos.h"     // Kos::Cmdline: QEMU-only hook that cuts a migration, for tests.

namespace DataFs { bool DiskIsQemu(int idx); }

namespace {

void log_str(const char* s) { SerialLogger::Log(s); }
void log_dec(int v) { SerialLogger::LogDec(v); }

// the UTC date as YYYY-MM-DD, written to the migrated= line of DATAFS.CFG.
void date_str(char* out, int cap) {
    if (!out || cap < 11) { if (out && cap > 0) out[0] = 0; return; }
    DateTime dt = TimeManager::NowUTCDateTime();
    int y = (int)dt.year;
    int n = 0;
    out[n++] = (char)('0' + (y / 1000) % 10);
    out[n++] = (char)('0' + (y / 100) % 10);
    out[n++] = (char)('0' + (y / 10) % 10);
    out[n++] = (char)('0' + y % 10);
    out[n++] = '-';
    out[n++] = (char)('0' + (dt.mon / 10) % 10);
    out[n++] = (char)('0' + dt.mon % 10);
    out[n++] = '-';
    out[n++] = (char)('0' + (dt.dom / 10) % 10);
    out[n++] = (char)('0' + dt.dom % 10);
    out[n] = 0;
    (void)cap;
}

// flushes the disk that carries KURONO-DATA. KURONO's FAT32 is on the same disk. the flush
// orders the CFG write before the KFS rename after a migration.
void flush_data_dev() {
    const DataFs::VolumeInfo* v = DataFs::Find();
    if (v && v->found) BlockDev::Flush(v->dev);
}

// small string helpers (no libc string routines in this tree)
bool s_eq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
//  exact boot token (QEMU-only test hooks for the migration cut).
bool cmdline_has(const char* tok) {
    const char* s = Kos::Cmdline();
    if (!s || !tok) return false;
    int n = 0;
    while (tok[n]) n++;
    for (const char* p = s; *p; p++) {
        if (p != s && p[-1] != ' ') continue;
        int i = 0;
        while (i < n && p[i] == tok[i]) i++;
        if (i == n && (p[n] == 0 || p[n] == ' ')) return true;
    }
    return false;
}
uint32_t cmdline_uint(const char* prefix, uint32_t def) {
    const char* s = Kos::Cmdline();
    if (!s || !prefix) return def;
    int n = 0; while (prefix[n]) n++;
    for (const char* p = s; *p; p++) {
        if (p != s && p[-1] != ' ') continue;
        int i = 0; while (prefix[i] && p[i] == prefix[i]) i++;
        if (prefix[i]) continue;
        uint64_t v = 0; int k = 0;
        for (const char* q = p + n; *q >= '0' && *q <= '9'; q++) {
            v = v * 10 + (uint32_t)(*q - '0'); k++;
            if (v > 0xFFFFFFFFull) v = 0xFFFFFFFFull;
        }
        if (!k) return def;
        return (uint32_t)v;
    }
    return def;
}
char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
bool s_ieq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && lower(*a) == lower(*b)) { a++; b++; }
    return lower(*a) == lower(*b);
}
void s_cpy(char* d, const char* s, int cap) {
    int i = 0;
    while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    if (cap > 0) d[i] = 0;
}
bool s_has_prefix_ci(const char* s, const char* p) {
    while (*p) { if (!*s || lower(*s) != lower(*p)) return false; s++; p++; }
    return true;
}

inline uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
inline uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

// gpt partition guid, lsblk PARTUUID text form (mixed endian).
void guid_text(const uint8_t* g, char* out) {
    static const char hx[] = "0123456789abcdef";
    static const int ord[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    int n = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
        uint8_t b = g[ord[i]];
        out[n++] = hx[b >> 4];
        out[n++] = hx[b & 15];
    }
    out[n] = 0;
}
bool guid_nonzero(const uint8_t* g) {
    for (int i = 0; i < 16; i++) if (g[i]) return true;
    return false;
}
// a GPT partition name (UTF-16LE) equals the ASCII word exactly.
bool name_eq(const uint8_t* nm, const char* want) {
    int i = 0;
    for (; want[i]; i++)
        if (nm[i * 2] != (uint8_t)want[i] || nm[i * 2 + 1] != 0) return false;
    return nm[i * 2] == 0 && nm[i * 2 + 1] == 0;
}

const char* kCfgFile = "DATAFS  CFG";   // 8.3 in the KURONO FAT32 root

DataFs::Cfg   g_cfg;
bool          g_cfg_done = false;
int           g_boot_mode = -1;          // -1 none, else DataFs::KFS / EXT4
bool          g_recovery = false;

DataFs::VolumeInfo g_vol;
bool          g_vol_done = false;

bool          g_mounted = false;
bool          g_active = false;          // routed through the mount table
bool          g_setup = false;           // the setup runs: the disk it installs to is not ours to open
bool          g_ro = false;              // served read-only: nothing is saved this boot
bool          g_rd_forced = false;       // a device write left the partition or failed: stop writing
bool          g_fell_back = false;       // the move to the volume failed: KURONO.KFS stays the store
int           g_why = 0;                 // DataFs::Why, for the notice on the screen
Ext4Vol*      g_vol_ptr = nullptr;       // our OWN volume, never the legacy facade (#18)
bool          g_migrate_pending = false; // upgrade: migrate after the KFS restore
bool          g_format_allowed = false;  // set by kurono.datafs.format=1.
bool          g_mkpart_allowed = false;  // set by kurono.datafs.mkpart=1.
const char*   g_mig_fail = "";           // first path a migration copy could not write
uint32_t      g_vol_id = 0;              // key for the nvme volume lift
int           g_nmounted = 0;            // mount-table entries this module added
char          g_mounted_paths[8][24];

// the subtrees the volume root may hold. /etc is mounted only once it has content,
// since an empty ext4 /etc would take the boot's config away.
const char* const kRoots[] = { "/home", "/root", "/apps", "/opt", "/etc", "/var", "/srv" };

bool ext4_dir_has_entries(const char* p) {
    if (!g_vol_ptr) return false;
    Ext4DirInfo ents[8];
    return g_vol_ptr->ListDir(p, ents, 8, 0) > 0;
}

//  a subtree the volume lacks would be served by neither store.
void ensure_roots() {
    if (g_ro) return;
    for (const char* r : kRoots) if (!g_vol_ptr->Exists(r)) g_vol_ptr->Mkdir(r, 0755);
}

void add_mounts() {
    g_nmounted = 0;
    if (!MountTable::Enabled()) {
        log_str("[datafs] mount table disabled (kurono.mounttable=0): Active() stays false\r\n");
        return;
    }
    for (int i = 0; i < (int)(sizeof(kRoots) / sizeof(kRoots[0])) && g_nmounted < 8; i++) {
        const char* r = kRoots[i];
        if (!g_vol_ptr || !g_vol_ptr->IsDir(r)) continue;   // the volume does not hold it
        if (r[1] == 'e' && r[2] == 't' && r[3] == 'c' && !ext4_dir_has_entries(r)) {
            log_str("[datafs] volume /etc is empty; keeping KVFS config until migration runs\r\n");
            continue;
        }
        // the mount point must exist as a KVFS directory. Mkdirs is idempotent and follows the
        // compat symlinks (/home, /var).
        if (!KVFS::Resolve(r)) KVFS::Mkdirs(r);
        int rc = MountTable::Add(r, g_vol_ptr, r, (uint8_t)(KM_KURONO | (g_ro ? KM_RO : 0)));   // our own volume (#18)
        if (rc == 0) {
            s_cpy(g_mounted_paths[g_nmounted], r, (int)sizeof(g_mounted_paths[0]));
            g_nmounted++;
            log_str("[datafs] mounted "); log_str(r); log_str(g_ro ? " from the data volume, read-only\r\n" : " from the data volume\r\n");
        } else {
            log_str("[datafs] mount point "); log_str(r); log_str(" refused rc="); log_dec(rc); log_str("\r\n");
        }
    }
    if (g_nmounted == 0)
        log_str("[datafs] the volume holds none of the persistent subtrees; Active() stays false\r\n");
}

//  Proof that the mount table reaches OUR volume, not the legacy facade: put a
//  marker only this volume has and ask the table to find it. A miss keeps us from
//  serving the wrong volume (the #18 #DE).
bool routing_probe() {
    if (!g_vol_ptr || g_nmounted == 0) return false;
    static const char* const dirs[] = { "/root", "/home" };
    for (int i = 0; i < 2; i++) {
        const char* d = dirs[i];
        if (!g_vol_ptr->IsDir(d)) continue;
        char marker[64];
        int n = 0;
        while (d[n] && n < 40) { marker[n] = d[n]; n++; }
        const char* suf = "/.kurono-data";
        for (int k = 0; suf[k] && n < 63; k++) marker[n++] = suf[k];
        marker[n] = 0;
        if (!g_vol_ptr->Exists(marker) && g_vol_ptr->CreateFile(marker, 0600) != 0) continue;
        KMountHit h;
        char rest[256];
        bool ok = false;
        if (MountTable::Lookup(marker, &h, rest, sizeof(rest))) {
            // the table must resolve to this volume, and the marker file must be visible through it.
            // the probe file is removed afterwards.
            ok = (h.vol == g_vol_ptr) && MountTable::VolExists(h, marker);
            MountTable::Unpin(h);
        }
        g_vol_ptr->Unlink(marker);
        return ok;
    }
    return false;
}

struct SavedProt { int slot; uint64_t lo, end; };
SavedProt     g_saved[16];
int           g_nsaved = 0;
uint64_t      g_prot_cleared = 0;

//  lift exactly this partition's foreign window and clear any never-write protect
//  range covering it (saved for restore on unmount). Returns true on nvme.
bool lift_volume(const DataFs::VolumeInfo* v) {
    bool nvme = (v->driver[0] == 'n' && v->driver[1] == 'v');
    g_nsaved = 0;
    g_prot_cleared = 0;
    if (nvme) {
        for (int s = 0; s < 16 && g_nsaved < 16; s++) {
            uint64_t plo = 0, pend = 0;
            if (!NVMe::GetProtectRange(s, &plo, &pend)) continue;
            if (plo <= v->lba_lo && v->lba_end <= pend) {
                g_saved[g_nsaved].slot = s; g_saved[g_nsaved].lo = plo; g_saved[g_nsaved].end = pend;
                g_nsaved++;
                NVMe::SetProtectRange(s, 0, 0);
                g_prot_cleared++;
            }
        }
        NVMe::SetForeignLiftVol(g_vol_id, v->lba_lo, v->lba_end);
    }
    return nvme;
}
void drop_lift() {
    if (g_vol.found && g_vol.driver[0] == 'n' && g_vol.driver[1] == 'v')
        NVMe::SetForeignLiftVol(g_vol_id, 0, 0);
    for (int i = 0; i < g_nsaved; i++) NVMe::SetProtectRange(g_saved[i].slot, g_saved[i].lo, g_saved[i].end);
    g_nsaved = 0;
}
//  the device ops for this partition: read/write/flush through BlockDev, our own
//  dev_id = BlockDev index + 1.
int read_cb(uint64_t off, uint32_t len, void* buf, void* ctx);
int write_cb(uint64_t off, uint32_t len, const void* buf, void* ctx);
bool flush_cb(void* ctx);
Ext4DevOps make_ops(const DataFs::VolumeInfo* v) {
    Ext4DevOps ops;
    ops.read = read_cb;
    ops.write = write_cb;
    ops.flush = flush_cb;
    ops.ctx = (void*)(intptr_t)v->dev;
    ops.flush_ctx = (void*)(intptr_t)v->dev;
    ops.part_offset = v->byte_off;
    ops.dev_id = (uint32_t)(v->dev + 1);
    return ops;
}

// DATAFS.CFG
void parse_cfg(char* t) {
    g_cfg.present = true;
    g_cfg.fs_ext4 = false;
    g_cfg.journal = false;
    g_cfg.part[0] = 0;
    g_cfg.migrated[0] = 0;
    g_cfg.restored = false;
    g_cfg.tries = 0;
    g_cfg.state = DataFs::Cfg::UNKNOWN;
    for (char* p = t; *p; ) {
        char* line = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        while (*line == ' ' || *line == '\t' || *line == '\r') line++;
        char* e = line;
        while (*e && *e != '\r') e++;
        *e = 0;
        if (s_has_prefix_ci(line, "fs=")) {
            g_cfg.fs_ext4 = s_ieq(line + 3, "ext4");
        } else if (s_has_prefix_ci(line, "part=")) {
            s_cpy(g_cfg.part, line + 5, (int)sizeof(g_cfg.part));
        } else if (s_has_prefix_ci(line, "state=")) {
            const char* v = line + 6;
            if (s_ieq(v, "ready")) g_cfg.state = DataFs::Cfg::READY;
            else if (s_ieq(v, "migrating")) g_cfg.state = DataFs::Cfg::MIGRATING;
            else if (s_ieq(v, "none")) g_cfg.state = DataFs::Cfg::NONE;
            else if (s_ieq(v, "wanted")) g_cfg.state = DataFs::Cfg::WANTED;
        } else if (s_has_prefix_ci(line, "journal=")) {
            const char* v = line + 8;
            g_cfg.journal = (v[0] == '1') || s_ieq(v, "true") || s_ieq(v, "on");
        } else if (s_has_prefix_ci(line, "migrated=")) {
            s_cpy(g_cfg.migrated, line + 9, (int)sizeof(g_cfg.migrated));
        } else if (s_has_prefix_ci(line, "tries=")) {
            for (const char* v = line + 6; *v >= '0' && *v <= '9' && g_cfg.tries < 100000; v++) g_cfg.tries = g_cfg.tries * 10 + (*v - '0');
        } else if (s_has_prefix_ci(line, "restored=")) {
            const char* v = line + 9;
            g_cfg.restored = (v[0] == '1') || s_ieq(v, "true") || s_ieq(v, "on");
        }
    }
}

inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }

//  One GPT partition is Kurono's own KURONO partition: named KURONO, or a FAT32
//  whose BPB volume label is KURONO (a Windows-formatted KURONO partition).
bool part_is_kurono(int dev, const uint8_t* pe, uint32_t ss) {
    if (name_eq(pe + 56, "KURONO")) return true;
    uint64_t first = rd64(pe + 32), last = rd64(pe + 40);
    if (last <= first) return false;
    // the partition this system runs from, and one windows labelled (root directory only)
    uint64_t klo = 0, kend = 0;
    const BlockDevice* bd = BlockDev::Get(dev);
    if (bd && bd->driver[0] == 'n' && DiskLog::PartitionRange(&klo, &kend) && first == klo && last + 1 == kend) return true;
    char label[12];
    if (Fat32RootLabel(dev, first, ss, label) && s_eq(label, "KURONO")) return true;
    uint8_t bs[90];
    if (!BlockDev::ReadBytes(dev, first * ss, 90, bs)) return false;
    static const char fs[8] = { 'F','A','T','3','2',' ',' ',' ' };
    for (int k = 0; k < 8; k++) if (bs[82 + k] != (uint8_t)fs[k]) return false;
    static const char lab[11] = { 'K','U','R','O','N','O',' ',' ',' ',' ',' ' };
    for (int k = 0; k < 11; k++) if (bs[71 + k] != (uint8_t)lab[k]) return false;
    return true;
}

// finds a GPT partition by its exact name on one device. SATA has no DiskLog, so
// DATAFS.CFG is read from the KURONO FAT32 on the data volume's own disk.
bool gpt_find_named(int dev, const char* want, uint64_t* lo_out, uint64_t* end_out, uint32_t* ss_out) {
    BlockDevice* bd = BlockDev::Get(dev);
    if (!bd || !bd->present) return false;
    uint32_t ss = bd->sector_size ? bd->sector_size : 512u;
    if (ss < 512 || ss > 4096) return false;
    uint8_t* hdr = (uint8_t*)KernelHeap::Alloc(ss);
    if (!hdr) return false;
    bool ok = BlockDev::Read(dev, 1, 1, hdr);
    bool gpt = ok && hdr[0] == 'E' && hdr[1] == 'F' && hdr[2] == 'I' && hdr[3] == ' ';
    uint64_t ent_lba = ok ? rd64(hdr + 72) : 0;
    uint32_t ne = ok ? rd32(hdr + 80) : 0;
    uint32_t es = ok ? rd32(hdr + 84) : 0;
    KernelHeap::Free(hdr);
    if (!gpt || ne == 0 || ne > 256 || es < 128 || es > 512 || ent_lba < 2) return false;
    uint64_t bytes = (uint64_t)ne * es;
    if (bytes > (1u << 20)) return false;
    uint32_t nsec = (uint32_t)((bytes + ss - 1) / ss);
    uint8_t* e = (uint8_t*)KernelHeap::Alloc(nsec * ss);
    if (!e) return false;
    bool rok = BlockDev::Read(dev, ent_lba, nsec, e);
    bool found = false;
    for (uint32_t i = 0; rok && i < ne && !found; i++) {
        const uint8_t* pe = e + (uint64_t)i * es;
        if (!guid_nonzero(pe)) continue;
        if (!name_eq(pe + 56, want)) continue;
        uint64_t first = rd64(pe + 32), last = rd64(pe + 40);
        if (last <= first) continue;
        *lo_out = first; *end_out = last + 1; *ss_out = ss;
        found = true;
    }
    KernelHeap::Free(e);
    return found;
}

//  read an 8.3 root file of the FAT32 volume at [lo, end) on `dev` into dst
//  (up to cap bytes). Read-only; used for DATAFS.CFG when DiskLog has no KURONO.
bool fat_root_file(int dev, uint64_t lo, uint64_t end, const char* want83, void* dstv, uint32_t cap, uint32_t* out_len) {
    BlockDevice* bd = BlockDev::Get(dev);
    if (!bd) return false;
    uint32_t ss = bd->sector_size ? bd->sector_size : 512u;
    if (ss < 512 || ss > 4096) return false;
    uint8_t bpb[512];
    if (!BlockDev::ReadBytes(dev, lo * ss, 512, bpb)) return false;
    if (bpb[510] != 0x55 || bpb[511] != 0xAA) return false;
    uint32_t bps = rd16(bpb + 11);
    uint32_t spc = bpb[13];
    uint32_t reserved = rd16(bpb + 14);
    uint32_t nfats = bpb[16];
    uint32_t fat_sz = rd32(bpb + 36);
    uint32_t root_cl = rd32(bpb + 44);
    if (bps < 512 || bps > 4096 || spc == 0 || spc > 128 || reserved == 0 ||
        nfats == 0 || fat_sz == 0 || root_cl < 2) return false;
    uint64_t fat_lba = lo + reserved;
    uint64_t data_lba = fat_lba + (uint64_t)nfats * fat_sz;
    if (data_lba >= end) return false;
    uint64_t cl_bytes = (uint64_t)spc * bps;
    uint64_t nclusters = (end - data_lba) / spc;
    uint8_t* cl = (uint8_t*)KernelHeap::Alloc((uint32_t)cl_bytes);
    if (!cl) return false;
    bool found = false;
    uint32_t cln = root_cl;
    for (int guard = 0; guard < 1000000 && !found && cln >= 2 && cln < nclusters + 2; guard++) {
        uint64_t coff = data_lba + (uint64_t)(cln - 2) * spc;
        if (coff + spc > end || !BlockDev::Read(dev, coff, spc, cl)) break;
        bool enddir = false;
        for (uint32_t o = 0; o + 32 <= (uint32_t)cl_bytes && !found && !enddir; o += 32) {
            const uint8_t* de = cl + o;
            if (de[0] == 0) { enddir = true; break; }
            if (de[0] == 0xE5) continue;
            if ((de[11] & 0x0F) == 0x0F) continue;      // LFN entry
            if (de[11] & 0x08) continue;                // volume label
            bool same = true;
            for (int k = 0; k < 11; k++) if (de[k] != (uint8_t)want83[k]) { same = false; break; }
            if (!same) continue;
            uint32_t first = (uint32_t)rd16(de + 26) | ((uint32_t)rd16(de + 20) << 16);
            uint32_t size = rd32(de + 28);
            uint32_t want = size < cap ? size : cap;
            uint32_t got = 0;
            uint8_t* d = (uint8_t*)dstv;
            uint32_t fcl = first;
            for (int g2 = 0; g2 < 1000000 && got < want && fcl >= 2; g2++) {
                uint64_t foff = data_lba + (uint64_t)(fcl - 2) * spc;
                if (foff + spc > end || !BlockDev::Read(dev, foff, spc, cl)) break;
                uint32_t n = want - got;
                if (n > cl_bytes) n = (uint32_t)cl_bytes;
                memcpy(d + got, cl, n);
                got += n;
                uint8_t fe[4];
                if (!BlockDev::ReadBytes(dev, fat_lba * bps + (uint64_t)fcl * 4, 4, fe)) break;
                uint32_t next = rd32(fe) & 0x0FFFFFFFu;
                if (next >= 0x0FFFFFF8u) break;
                fcl = next;
            }
            *out_len = got;
            found = true;
        }
        if (enddir || found) break;
        uint8_t fe[4];
        if (!BlockDev::ReadBytes(dev, fat_lba * bps + (uint64_t)cln * 4, 4, fe)) break;
        uint32_t next = rd32(fe) & 0x0FFFFFFFu;
        if (next >= 0x0FFFFFF8u) break;
        cln = next;
    }
    KernelHeap::Free(cl);
    return found;
}

bool gpt_find_kurono(int dev, uint64_t* lo_out, uint64_t* end_out, uint32_t* ss_out);

// reads DATAFS.CFG from the FAT32 on the one KURONO disk. it is never read from a second
// Kurono disk, such as a USB stick.
bool cfg_read_from_fat() {
    int d = DataFs::KuronoDisk();
    if (d < 0) return false;
    uint64_t klo = 0, kend = 0;
    uint32_t ss = 0;
    if (!gpt_find_kurono(d, &klo, &kend, &ss)) return false;
    char buf[1024];
    uint32_t n = 0;
    if (!fat_root_file(d, klo, kend, kCfgFile, buf, (uint32_t)sizeof(buf) - 1, &n) || n == 0) return false;
    buf[n] = 0;
    parse_cfg(buf);
    log_str("[datafs] DATAFS.CFG read from the KURONO FAT32 on ");
    log_str(BlockDev::Get(d) ? BlockDev::Get(d)->name : "disk");
    log_str("\r\n");
    return true;
}

bool cfg_read() {
    g_cfg_done = true;
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.state = DataFs::Cfg::UNKNOWN;
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(kCfgFile, &sz) == 0 && sz > 0 && sz <= 1023) {
        char buf[1024];
        if (DiskLog::ReadRootFile(kCfgFile, buf, (uint64_t)sz, nullptr) == 0) {
            buf[sz] = 0;
            parse_cfg(buf);
            return true;
        }
    }
    // SATA (or any disk DiskLog does not cover): read the FAT32 root ourselves.
    return cfg_read_from_fat();
}

// KURONO-DATA discovery
//  Read one partition's ext4 superblock for the facts the log/self-test report.
void read_super(const DataFs::VolumeInfo& v, uint8_t* sb, uint32_t len) {
    if (len < 2048) return;
    if (!BlockDev::ReadBytes(v.dev, v.byte_off, len, sb)) return;
    const uint8_t* s = sb + 1024;
    uint32_t lbs = rd32(s + 0x18);
    if (lbs > 6) return;
    uint32_t bs = 1024u << lbs;
    uint64_t blocks = rd32(s + 0x4);
    uint64_t freeb = rd32(s + 0xC);
    uint32_t incompat = rd32(s + 0x60);
    if (incompat & 0x80) { blocks |= (uint64_t)rd32(s + 0x150) << 32; freeb |= (uint64_t)rd32(s + 0x158) << 32; }
    g_vol.block_size = bs;
    g_vol.total_blocks = blocks;
    g_vol.free_blocks = freeb;
    int n = 0;
    for (; n < 16 && s[0x78 + n] >= 32 && s[0x78 + n] < 127; n++) g_vol.label[n] = (char)s[0x78 + n];
    g_vol.label[n] = 0;
}

//  find the KURONO partition on ONE device (GPT name KURONO or FAT32 label).
bool gpt_find_kurono(int dev, uint64_t* lo_out, uint64_t* end_out, uint32_t* ss_out) {
    BlockDevice* bd = BlockDev::Get(dev);
    if (!bd || !bd->present) return false;
    uint32_t ss = bd->sector_size ? bd->sector_size : 512u;
    if (ss < 512 || ss > 4096) return false;
    uint8_t* hdr = (uint8_t*)KernelHeap::Alloc(ss);
    if (!hdr) return false;
    bool ok = BlockDev::Read(dev, 1, 1, hdr);
    bool gpt = ok && hdr[0] == 'E' && hdr[1] == 'F' && hdr[2] == 'I' && hdr[3] == ' ';
    uint64_t ent_lba = ok ? rd64(hdr + 72) : 0;
    uint32_t ne = ok ? rd32(hdr + 80) : 0;
    uint32_t es = ok ? rd32(hdr + 84) : 0;
    KernelHeap::Free(hdr);
    if (!gpt || ne == 0 || ne > 256 || es < 128 || es > 512 || ent_lba < 2) return false;
    uint64_t bytes = (uint64_t)ne * es;
    if (bytes > (1u << 20)) return false;
    uint32_t nsec = (uint32_t)((bytes + ss - 1) / ss);
    uint8_t* e = (uint8_t*)KernelHeap::Alloc(nsec * ss);
    if (!e) return false;
    bool rok = BlockDev::Read(dev, ent_lba, nsec, e);
    bool found = false;
    for (uint32_t i = 0; rok && i < ne && !found; i++) {
        const uint8_t* pe = e + (uint64_t)i * es;
        if (!guid_nonzero(pe)) continue;
        if (!part_is_kurono(dev, pe, ss)) continue;
        uint64_t first = rd64(pe + 32), last = rd64(pe + 40);
        if (last <= first) continue;
        *lo_out = first; *end_out = last + 1; *ss_out = ss;
        found = true;
    }
    KernelHeap::Free(e);
    return found;
}

// real-disk rule helpers. a disk counts as QEMU only with a positive controller
// identification, and everything else is treated as real hardware.
bool model_is_qemu(const char* m) {
    return m && m[0] == 'Q' && m[1] == 'E' && m[2] == 'M' && m[3] == 'U';
}
bool blockdev_is_qemu(const BlockDevice* bd) {
    if (!bd || !bd->present) return false;
    if (s_eq(bd->driver, "nvme")) {
        if (!NVMe::IsDetected()) return false;
        const NVMeControllerInfo& in = NVMe::GetInfo();
        // identify must have completed (info.detected). NVMe::IsQemu() starts out true until
        // Identify sets it, so it cannot be used alone.
        return in.detected && model_is_qemu(in.model);
    }
    if (s_eq(bd->driver, "ahci")) return Ahci::IsQemu();   // 8086:2922 + 1af4:1100
    if (s_eq(bd->driver, "usb")) return model_is_qemu(bd->model);
    return false;
}

// true when this BlockDev holds the KURONO partition (the same-disk rule).
bool disk_has_kurono(int dev) {
    BlockDevice* bd = BlockDev::Get(dev);
    if (!bd || !bd->present) return false;
    uint32_t ss = bd->sector_size ? bd->sector_size : 512u;
    if (ss < 512 || ss > 4096) return false;
    uint8_t* hdr = (uint8_t*)KernelHeap::Alloc(ss);
    if (!hdr) return false;
    bool ok = BlockDev::Read(dev, 1, 1, hdr);
    bool gpt = ok && hdr[0] == 'E' && hdr[1] == 'F' && hdr[2] == 'I' && hdr[3] == ' ';
    uint64_t ent_lba = ok ? rd64(hdr + 72) : 0;
    uint32_t ne = ok ? rd32(hdr + 80) : 0;
    uint32_t es = ok ? rd32(hdr + 84) : 0;
    KernelHeap::Free(hdr);
    if (!gpt || ne == 0 || ne > 256 || es < 128 || es > 512 || ent_lba < 2) return false;
    uint64_t bytes = (uint64_t)ne * es;
    if (bytes > (1u << 20)) return false;
    uint32_t nsec = (uint32_t)((bytes + ss - 1) / ss);
    uint8_t* e = (uint8_t*)KernelHeap::Alloc(nsec * ss);
    if (!e) return false;
    bool rok = BlockDev::Read(dev, ent_lba, nsec, e);
    bool found = false;
    for (uint32_t i = 0; rok && i < ne && !found; i++) {
        const uint8_t* pe = e + (uint64_t)i * es;
        if (!guid_nonzero(pe)) continue;
        if (part_is_kurono(dev, pe, ss)) found = true;
    }
    KernelHeap::Free(e);
    return found;
}

// picks the one KURONO disk. when DiskLog::Ready() says its nvme KURONO window is in
// use, only that nvme BlockDev is used. otherwise the first BlockDev in index order that
// holds a KURONO partition is used. if several hold one, that is logged and only the
// first is used.
uint32_t g_kurono_devgen = 0;
bool     g_kurono_dlready = false;
bool     g_kurono_cache_ok = false;
int      g_kurono_cache = -1;

int kurono_disk_raw() {
    if (DiskLog::Ready()) {
        for (int d = 0; d < BlockDev::Count(); d++) {
            BlockDevice* bd = BlockDev::Get(d);
            if (!bd || !bd->present) continue;
            if (s_eq(bd->driver, "nvme") && disk_has_kurono(d)) return d;
        }
        for (int d = 0; d < BlockDev::Count(); d++) {
            BlockDevice* bd = BlockDev::Get(d);
            if (bd && bd->present && s_eq(bd->driver, "nvme")) return d;
        }
    }
    int hits = 0, first = -1;
    for (int d = 0; d < BlockDev::Count(); d++) {
        BlockDevice* bd = BlockDev::Get(d);
        if (!bd || !bd->present) continue;
        if (!disk_has_kurono(d)) continue;
        hits++;
        if (first < 0) first = d;
    }
    if (hits > 1) {
        BlockDevice* bd = BlockDev::Get(first);
        log_str("[datafs] ");
        log_dec(hits);
        log_str(" disks hold a KURONO partition; using ");
        log_str(bd && bd->name[0] ? bd->name : "disk");
        log_str("\r\n");
    }
    return first;
}

void scan_volume() {
    g_vol_done = true;
    memset(&g_vol, 0, sizeof(g_vol));
    const DataFs::Cfg* c = DataFs::Config();
    int kdisk = DataFs::KuronoDisk();
    for (int d = 0; d < BlockDev::Count(); d++) {
        BlockDevice* bd = BlockDev::Get(d);
        if (!bd || !bd->present) continue;
        uint32_t ss = bd->sector_size ? bd->sector_size : 512u;
        if (ss < 512 || ss > 4096) continue;

        uint8_t* hdr = (uint8_t*)KernelHeap::Alloc(ss);
        if (!hdr) return;
        bool ok = BlockDev::Read(d, 1, 1, hdr);
        bool gpt = ok && hdr[0] == 'E' && hdr[1] == 'F' && hdr[2] == 'I' && hdr[3] == ' ' &&
                   rd32(hdr + 84) >= 128 && (rd32(hdr + 84) & (rd32(hdr + 84) - 1)) == 0;
        uint64_t ent_lba = ok ? rd64(hdr + 72) : 0;
        uint32_t ne = ok ? rd32(hdr + 80) : 0;
        uint32_t es = ok ? rd32(hdr + 84) : 0;
        KernelHeap::Free(hdr);
        if (!gpt || ne == 0 || ne > 256 || es < 128 || es > 512 || ent_lba < 2) continue;

        uint64_t bytes = (uint64_t)ne * es;
        if (bytes > (1u << 20)) continue;
        uint32_t nsec = (uint32_t)((bytes + ss - 1) / ss);
        uint8_t* e = (uint8_t*)KernelHeap::Alloc(nsec * ss);
        if (!e) return;
        bool rok = BlockDev::Read(d, ent_lba, nsec, e);
        for (uint32_t i = 0; rok && i < ne && !g_vol.found; i++) {
            const uint8_t* pe = e + (uint64_t)i * es;
            if (!guid_nonzero(pe)) continue;
            char pu[40];
            guid_text(pe + 16, pu);        // partition unique GUID (PARTUUID), not the type GUID
            bool by_guid = c && c->present && c->part[0] && s_ieq(c->part, pu);
            bool by_name = name_eq(pe + 56, "KURONO-DATA");
            if (!by_guid && !by_name) continue;
            // only the one KURONO disk (KuronoDisk()) may supply KURONO-DATA. a KURONO-DATA on any
            // other disk is logged and ignored, the same-disk rule.
            if (d != kdisk) {
                log_str("[datafs] ignoring KURONO-DATA on ");
                log_str(bd->name);
                if (!disk_has_kurono(d))
                    log_str(": that disk has no KURONO partition (same-disk rule)\r\n");
                else
                    log_str(": it is not the KURONO disk in use (same-disk rule)\r\n");
                continue;
            }
            // DATAFS.CFG's part guid is authoritative; the name is the fallback only
            // when the config does not name one.
            bool match = (c && c->present && c->part[0]) ? by_guid : by_name;
            if (!match) continue;
            uint64_t first = rd64(pe + 32), last = rd64(pe + 40);
            if (last <= first) continue;
            // classifies the partition: ext4 magic, otherwise a blank first 64 KiB, otherwise
            // someone else's filesystem. a named partition is found either way, and the boot decides
            // whether to use, format or refuse it.
            uint8_t magic[2] = { 0, 0 };
            int kind = DataFs::VolumeInfo::FS_OTHER;
            if (BlockDev::ReadBytes(d, first * ss + 1024 + 56, 2, magic)) {
                if (magic[0] == 0x53 && magic[1] == 0xEF) kind = DataFs::VolumeInfo::FS_EXT4;
            }
            if (kind != DataFs::VolumeInfo::FS_EXT4) {
                uint8_t* probe = (uint8_t*)KernelHeap::Alloc(64 * 1024);
                if (!probe) continue;
                bool zero = BlockDev::ReadBytes(d, first * ss, 64 * 1024, probe);
                for (int k = 0; zero && k < 64 * 1024; k++) if (probe[k]) zero = false;
                KernelHeap::Free(probe);
                kind = zero ? DataFs::VolumeInfo::FS_BLANK : DataFs::VolumeInfo::FS_OTHER;
            }
            g_vol.found = true;
            g_vol.fskind = kind;
            g_vol.dev = d;
            s_cpy(g_vol.devname, bd->name, (int)sizeof(g_vol.devname));
            s_cpy(g_vol.driver, bd->driver, (int)sizeof(g_vol.driver));
            g_vol.sector = ss;
            g_vol.lba_lo = first;
            g_vol.lba_end = last + 1;
            g_vol.byte_off = first * ss;
            s_cpy(g_vol.partuuid, pu, (int)sizeof(g_vol.partuuid));
        }
        KernelHeap::Free(e);
        if (g_vol.found) break;
    }
    if (g_vol.found) {
        if (g_vol.fskind == DataFs::VolumeInfo::FS_EXT4) {
            uint8_t* sb = (uint8_t*)KernelHeap::Alloc(2048);
            if (sb) { read_super(g_vol, sb, 2048); KernelHeap::Free(sb); }
        }
        uint32_t h = 2166136261u;
        for (const char* p = g_vol.partuuid; *p; p++) { h ^= (uint8_t)*p; h *= 16777619u; }
        g_vol_id = h ? h : 1;
    }
}

bool in_partition(const DataFs::VolumeInfo* v, uint64_t off, uint32_t len) {
    if (!v || v->lba_end <= v->lba_lo || !v->sector) return false;
    if (v->lba_lo > (uint64_t)-1 / v->sector || v->lba_end > (uint64_t)-1 / v->sector) return false;
    uint64_t lo = v->lba_lo * (uint64_t)v->sector;
    uint64_t end = v->lba_end * (uint64_t)v->sector;
    if (off < lo || off > end) return false;
    if (len > end - off) return false;
    return true;
}
int read_cb(uint64_t off, uint32_t len, void* buf, void* ctx) {
    int d = (int)(intptr_t)ctx;
    const DataFs::VolumeInfo* v = DataFs::Find();
    if (!v || !v->found || v->dev != d || !in_partition(v, off, len)) {
        log_str("[datafs] refused read outside the partition off="); log_dec((int)off);
        log_str(" len="); log_dec((int)len); log_str("\r\n");
        return -1;
    }
    return BlockDev::ReadBytes(d, off, len, buf) ? 0 : -1;
}
int write_cb(uint64_t off, uint32_t len, const void* buf, void* ctx) {
    int d = (int)(intptr_t)ctx;
    const DataFs::VolumeInfo* v = DataFs::Find();
    if (!v || !v->found || v->dev != d || !in_partition(v, off, len)) {
        log_str("[datafs] refused write outside the partition off="); log_dec((int)off);
        log_str(" len="); log_dec((int)len); log_str(": forcing read-only\r\n");
        g_rd_forced = true;
        // a corrupt block number is a corrupt volume: never touch the device, force RO
        if (g_vol_ptr) g_vol_ptr->JournalAbortReadOnly(-5);
        return -1;
    }
    return BlockDev::WriteBytes(d, off, len, buf) ? 0 : -1;
}
bool flush_cb(void* ctx) {
    return BlockDev::Flush((int)(intptr_t)ctx);
}

// a read-only volume whose log still holds work: the replay goes into ram, so the files are
// current and the disk is not written.
struct OvPage { uint64_t pg; OvPage* next; uint8_t d[4096]; };
const uint32_t OV_HASH = 1024, OV_MAX = 16384;   // 64 MB at most
OvPage** g_ov = nullptr;
uint32_t g_ov_n = 0;
uint32_t g_ov_max = OV_MAX;
bool g_ov_full = false;                          // a write hit the cap or an allocation failed (R1)
void ov_set_limit(const DataFs::VolumeInfo* v) {
    uint64_t cap = OV_MAX;
    uint64_t q = PMM::GetFreeFrames() / 4;
    if (q < cap) cap = q;
    if (v && DataFs::DiskIsQemu(v->dev)) {
        uint32_t o = cmdline_uint("kurono.datafs.ovmax=", 0);
        if (o && o < cap) cap = o;
    }
    g_ov_max = (uint32_t)(cap > OV_MAX ? OV_MAX : cap);
    g_ov_full = false;
}
OvPage* ov_find(uint64_t pg) {
    for (OvPage* p = g_ov ? g_ov[pg % OV_HASH] : nullptr; p; p = p->next) if (p->pg == pg) return p;
    return nullptr;
}
void ov_drop() {
    g_ov_full = false;
    if (!g_ov) return;
    for (uint32_t i = 0; i < OV_HASH; i++)
        for (OvPage* p = g_ov[i]; p; ) { OvPage* n = p->next; KernelHeap::Free(p); p = n; }
    KernelHeap::Free(g_ov);
    g_ov = nullptr; g_ov_n = 0;
}
int ov_read(uint64_t off, uint32_t len, void* buf, void* ctx) {
    const DataFs::VolumeInfo* v = DataFs::Find();
    if (!v || !v->found || !in_partition(v, off, len)) {
        log_str("[datafs] refused overlay read outside the partition off="); log_dec((int)off);
        log_str(" len="); log_dec((int)len); log_str("\r\n");
        return -1;
    }
    if (read_cb(off, len, buf, ctx) != 0) return -1;
    if (!g_ov_n || !len) return 0;
    for (uint64_t pg = off / 4096; pg <= (off + len - 1) / 4096; pg++) {
        OvPage* p = ov_find(pg);
        if (!p) continue;
        uint64_t a = pg * 4096, lo = a > off ? a : off, hi = a + 4096 < off + len ? a + 4096 : off + len;
        memcpy((uint8_t*)buf + (lo - off), p->d + (lo - a), (size_t)(hi - lo));
    }
    return 0;
}
int ov_write(uint64_t off, uint32_t len, const void* buf, void* ctx) {
    const DataFs::VolumeInfo* v = DataFs::Find();
    if (!v || !v->found || !in_partition(v, off, len)) {
        log_str("[datafs] refused overlay write outside the partition off="); log_dec((int)off);
        log_str(" len="); log_dec((int)len); log_str("\r\n");
        g_rd_forced = true;
        return -1;
    }
    if (!g_ov || !len) return g_ov ? 0 : -1;
    for (uint64_t pg = off / 4096; pg <= (off + len - 1) / 4096; pg++) {
        uint64_t a = pg * 4096, lo = a > off ? a : off, hi = a + 4096 < off + len ? a + 4096 : off + len;
        OvPage* p = ov_find(pg);
        if (!p) {
            if (g_ov_n >= g_ov_max) { g_ov_full = true; return -1; }
            p = (OvPage*)KernelHeap::Alloc(sizeof(OvPage));
            if (!p) { g_ov_full = true; return -1; }
            if (hi - lo != 4096 && read_cb(a, 4096, p->d, ctx) != 0) { KernelHeap::Free(p); return -1; }
            p->pg = pg;
            p->next = g_ov[pg % OV_HASH];
            g_ov[pg % OV_HASH] = p;
            g_ov_n++;
        }
        memcpy(p->d + (lo - a), (const uint8_t*)buf + (lo - off), (size_t)(hi - lo));
    }
    return 0;
}
bool ov_flush(void*) { return true; }

const char* const kKfsFile = "KURONO  KFS";
const char* const kOldFile = "KURONO  OLD";
bool root_file(const char* n83) { uint64_t sz = 0; return DiskLog::StatRootFile(n83, &sz) == 0; }
// surely not there: a read error is not an answer
bool root_no_file(const char* n83) { uint64_t sz = 0; return DiskLog::StatRootFile(n83, &sz) == 2; }

bool name_is(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

// true when the mounted volume's root holds nothing but lost+found and the empty folders
// the installer makes.
bool volume_root_empty() {
    if (!g_vol_ptr) return false;
    Ext4DirInfo e[16];
    int n = g_vol_ptr->ListDir("/", e, 16, 0);
    if (n < 0 || n >= 16) return false;
    for (int i = 0; i < n; i++) {
        const char* nm = e[i].name;
        if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) continue;
        if (name_is(nm, "lost+found")) continue;
        static const char* const own[] = { "home", "root", "apps", "opt", "etc", "var", "srv" };
        bool ours = false;
        for (unsigned k = 0; k < sizeof(own) / sizeof(own[0]); k++) if (name_is(nm, own[k])) ours = true;
        if (!ours) return false;
        char p[16] = "/";
        s_cpy(p + 1, nm, (int)sizeof(p) - 1);
        Ext4DirInfo in[4];
        int m = g_vol_ptr->ListDir(p, in, 4, 0);
        if (m < 0) return false;
        for (int k = 0; k < m; k++) if (!name_is(in[k].name, ".") && !name_is(in[k].name, "..")) return false;
    }
    return true;
}

void cfg_append(char* b, int cap, int* n, const char* s) {
    while (*s && *n < cap - 1) b[(*n)++] = *s++;
    b[*n] = 0;
}
//  write DATAFS.CFG with this volume's PARTUUID and the given state.
int write_cfg(const char* state) {
    char b[320];
    int n = 0;
    b[0] = 0;
    cfg_append(b, (int)sizeof(b), &n, "fs=ext4\r\npart=");
    cfg_append(b, (int)sizeof(b), &n, g_vol.partuuid);
    cfg_append(b, (int)sizeof(b), &n, "\r\nstate=");
    cfg_append(b, (int)sizeof(b), &n, state);
    // the completion time of the migration is recorded, so going back can say when it
    // happened.
    if (s_ieq(state, "ready")) {
        char dt[16];
        date_str(dt, (int)sizeof(dt));
        cfg_append(b, (int)sizeof(b), &n, "\r\nmigrated=");
        cfg_append(b, (int)sizeof(b), &n, dt);
    } else if (g_cfg.restored) {
        cfg_append(b, (int)sizeof(b), &n, "\r\nrestored=1");
    }
    cfg_append(b, (int)sizeof(b), &n, "\r\njournal=1\r\n");
    int rc = DiskLog::WriteRootFileReplace(kCfgFile, b, (uint32_t)n);
    // lets DiskLog's DataFsKnown, State and Partition see the new record.
    if (rc == 0 && DiskLog::Ready()) DiskLog::RescanGuestImages();
    return rc;
}

const uint32_t MIG_CHUNK = 256 * 1024;
uint8_t* g_mig_buf = nullptr;   // source bytes
uint8_t* g_cmp_buf = nullptr;   // bytes read back from the volume
uint32_t g_mig_files = 0, g_mig_dirs = 0, g_mig_links = 0;
uint32_t g_mig_skipped = 0, g_mig_resumed = 0;
char g_mig_first_skip[256];
uint64_t g_mig_bytes = 0;

// one bad entry is skipped and counted. it does not stop the whole run.
void note_skip(const char* path) {
    if (g_mig_skipped == 0) s_cpy(g_mig_first_skip, path ? path : "?", (int)sizeof(g_mig_first_skip));
    g_mig_skipped++;
}

//  preserve mode/owner/times on a migrated node. A failure
//  is logged (a few times) but does not fail the copy: content is what is verified.
void set_meta(const char* path, const KVFSStatInfo& si) {   // path: on the volume
    if (!g_vol_ptr) return;
    int rc = g_vol_ptr->SetMeta(path, (int32_t)(si.mode & 07777), (int64_t)si.uid,
                                (int64_t)si.gid, (int64_t)si.atime, (int64_t)si.mtime);
    if (rc != 0) {
        static int n = 0;
        if (n++ < 4) {
            log_str("[datafs] migrate SetMeta rc="); log_dec(rc);
            log_str(" on "); log_str(path); log_str("\r\n");
        }
    }
}

//  a restored KVFS node (home/etc/root) carries the snapshot's mode/uid/times; a
//  KFS-only root (/apps, /opt) has no KVFS node, so use plain defaults.
void set_meta_default(const char* path, const char* dst, bool dir) {
    KVFSStatInfo si;
    if (KVFS::StatInfo(path, &si, false) == KVFS_OK) { set_meta(dst, si); return; }
    if (!g_vol_ptr) return;
    KFSInode ki;   // the snapshot keeps mode, owner and time since version 3
    bool kept = KFS::GetInode(path, &ki) && (ki.flags & KFS_FLAG_META);
    int rc = kept ? g_vol_ptr->SetMeta(dst, ki.mode & 07777, (int)ki.uid, (int)ki.gid, (int64_t)ki.mtime, (int64_t)ki.mtime)
                  : g_vol_ptr->SetMeta(dst, dir ? 0755 : 0644, 0, 0, -1, -1);
    if (rc != 0) {
        static int n = 0;
        if (n++ < 4) {
            log_str("[datafs] migrate SetMeta(default) rc="); log_dec(rc);
            log_str(" on "); log_str(path); log_str("\r\n");
        }
    }
}

bool mig_write_all(int fd, const uint8_t* p, uint32_t len) {
    while (len) {
        int k = g_vol_ptr->Write(fd, p, len);
        if (k <= 0) return false;
        p += k; len -= (uint32_t)k;
    }
    return true;
}

// resume check: compares an existing destination file with the KFS source without writing
// anything. returns true when the copy is already there and verified.
bool kfs_verify_copy(const char* path, const char* dst, uint64_t sz) {
    if (!g_mig_buf || !g_cmp_buf || !g_vol_ptr) return false;
    int rfd = g_vol_ptr->Open(dst, 1);
    if (rfd < 0) return false;
    bool ok = true;
    uint64_t off = 0;
    while (ok && off < sz) {
        uint32_t want = (uint32_t)((sz - off) > MIG_CHUNK ? MIG_CHUNK : (sz - off));
        int64_t n = KFS::ReadFileAt(path, off, g_cmp_buf, want);
        if (n <= 0) { ok = false; break; }
        uint32_t got = 0;
        while (got < (uint32_t)n) {
            int k = g_vol_ptr->Read(rfd, g_mig_buf + got, (uint32_t)n - got);
            if (k <= 0) { ok = false; break; }
            got += (uint32_t)k;
        }
        if (!ok || memcmp(g_cmp_buf, g_mig_buf, (uint32_t)n) != 0) { ok = false; break; }
        off += (uint64_t)n;
    }
    g_vol_ptr->Close(rfd);
    return ok;
}

// copies from the KFS snapshot itself, not from the restored KVFS tree, which never holds
// /apps or /opt. each file is copied, then every byte is read back and compared.
bool kfs_copy_file(const char* path, const char* dst) {
    int64_t sz64 = KFS::FileSize(path);
    if (sz64 < 0) { g_mig_fail = path; return false; }
    uint64_t sz = (uint64_t)sz64;
    if (sz > 0xFFFFFFFFull) { g_mig_fail = path; return false; }   // chunk offset is 32-bit
    if (!g_mig_buf) g_mig_buf = (uint8_t*)KernelHeap::Alloc(MIG_CHUNK);
    if (!g_cmp_buf) g_cmp_buf = (uint8_t*)KernelHeap::Alloc(MIG_CHUNK);
    if (!g_mig_buf || !g_cmp_buf || !g_vol_ptr) { g_mig_fail = path; return false; }
    bool existed = g_vol_ptr->Exists(dst);
    if (existed) {
        int64_t esz = g_vol_ptr->FileSize(dst);
        if (esz >= 0 && (uint64_t)esz == sz && kfs_verify_copy(path, dst, sz)) {
            // resume: this file is already on the volume and matches byte for byte (M4).
            g_mig_resumed++;
            set_meta_default(path, dst, false);
            g_mig_bytes += sz;
            return true;
        }
    }
    if (!existed) {
        if (g_vol_ptr->CreateFile(dst, 0644) != 0) { g_mig_fail = path; return false; }
    }
    int fd = g_vol_ptr->Open(dst, 2);
    if (fd < 0) { g_mig_fail = path; return false; }
    if (existed) g_vol_ptr->TruncateFd(fd);   // a resume overwrites; a fresh file is already empty
    uint64_t off = 0;
    bool ok = true;
    while (ok && off < sz) {
        uint32_t want = (uint32_t)((sz - off) > MIG_CHUNK ? MIG_CHUNK : (sz - off));
        int64_t n = KFS::ReadFileAt(path, off, g_mig_buf, want);
        if (n <= 0 || !mig_write_all(fd, g_mig_buf, (uint32_t)n)) { ok = false; break; }
        off += (uint64_t)n;
    }
    g_vol_ptr->Close(fd);
    if (!ok) { g_mig_fail = path; return false; }
    int rfd = g_vol_ptr->Open(dst, 1);
    if (rfd < 0) { g_mig_fail = path; return false; }
    off = 0;
    while (ok && off < sz) {
        uint32_t want = (uint32_t)((sz - off) > MIG_CHUNK ? MIG_CHUNK : (sz - off));
        int64_t n = KFS::ReadFileAt(path, off, g_cmp_buf, want);        // source bytes
        if (n <= 0) { ok = false; break; }
        uint32_t got = 0;
        while (got < (uint32_t)n) {                                     // bytes on the volume
            int k = g_vol_ptr->Read(rfd, g_mig_buf + got, (uint32_t)n - got);
            if (k <= 0) { ok = false; break; }
            got += (uint32_t)k;
        }
        if (!ok || memcmp(g_cmp_buf, g_mig_buf, (uint32_t)n) != 0) { ok = false; break; }
        off += (uint64_t)n;
    }
    g_vol_ptr->Close(rfd);
    if (!ok) { g_mig_fail = path; return false; }
    set_meta_default(path, dst, false);
    g_mig_bytes += sz;
    return true;
}

//  what programs changed under /etc is saved as /system/etc. on the volume both share /etc, and
//  a file kurono has there itself wins.
const char* const kSysEtc = "/system/etc";
uint32_t g_mig_shadowed = 0;
bool g_restored_merge = false;
bool under(const char* p, const char* base) {
    while (*base) if (*p++ != *base++) return false;
    return *p == 0 || *p == '/';
}
int join(char* out, int cap, const char* base, const char* name) {
    int p = 0;
    while (base[p] && p < cap - 1) { out[p] = base[p]; p++; }
    if (p > 0 && out[p - 1] != '/' && p < cap - 1) out[p++] = '/';
    for (int k = 0; name[k]; k++) { if (p >= cap - 1) return -1; out[p++] = name[k]; }
    out[p] = 0;
    return p;
}
bool vol_remove(const char* path, bool dir) {
    if (!dir) return g_vol_ptr->Unlink(path) == 0;
    Ext4DirInfo* e = (Ext4DirInfo*)KernelHeap::Alloc(sizeof(Ext4DirInfo) * 32);
    char* child = (char*)KernelHeap::Alloc(4096);
    bool ok = e && child;
    for (bool more = ok; ok && more; ) {
        int n = g_vol_ptr->ListDir(path, e, 32, 0);
        if (n < 0) { ok = false; break; }
        more = false;
        for (int i = 0; ok && i < n; i++) {
            const char* nm = e[i].name;
            if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) continue;
            char t[2];
            bool d = join(child, 4096, path, nm) > 0 && g_vol_ptr->ReadLink(child, t, 1) < 0 && g_vol_ptr->IsDir(child);
            ok = vol_remove(child, d);
            more = true;
        }
    }
    if (e) KernelHeap::Free(e);
    if (child) KernelHeap::Free(child);
    return ok && g_vol_ptr->Rmdir(path) == 0;
}
//  a move that was cut short left files on the volume, and the user went on with KURONO.KFS:
//  what is not in KURONO.KFS any more, or is something else there now, goes first.
bool prune_stale(const char* path, int depth, uint32_t* removed) {
    uint32_t cap = 64;
    char* child = (char*)KernelHeap::Alloc(4096);
    char* alt = (char*)KernelHeap::Alloc(4096);
    bool ok = child && alt;
    for (int off = 0; ok; ) {
        Ext4DirInfo* e = (Ext4DirInfo*)KernelHeap::Alloc(sizeof(Ext4DirInfo) * cap);
        if (!e) { ok = false; break; }
        int n = g_vol_ptr->ListDir(path, e, (int)cap, off);
        bool cut = false;
        if (n < 0) ok = false;
        for (int i = 0; ok && i < n && !cut; i++) {
            const char* nm = e[i].name;
            if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) continue;
            if (join(child, 4096, path, nm) < 0) { ok = false; break; }
            char t[2];
            bool link = g_vol_ptr->ReadLink(child, t, 1) >= 0;
            bool dir = !link && g_vol_ptr->IsDir(child);
            const char* src = child;
            if (!KFS::Exists(src) && !KFS::IsSymlink(src) && under(child, "/etc") && join(alt, 4096, kSysEtc, child + 5) > 0) src = alt;
            bool sl = KFS::IsSymlink(src), sd = !sl && KFS::IsDir(src), have = sl || KFS::Exists(src);
            if (have && sl == link && sd == dir) {
                if (dir) ok = prune_stale(child, depth + 1, removed);
                continue;
            }
            if (!have && dir && depth == 0) continue;   // /home/user and friends come with the volume
            ok = vol_remove(child, dir);
            (*removed)++;
            cut = true;   // the directory moved under the list: start over
        }
        KernelHeap::Free(e);
        if (!ok) break;
        if (cut) { off = 0; continue; }
        if (n < (int)cap) break;
        off += n;
    }
    if (child) KernelHeap::Free(child);
    if (alt) KernelHeap::Free(alt);
    return ok;
}

struct KfsWalk { const char* base; const char* dst; bool ok; };
bool kfs_copy_tree(const char* path, const char* dst);

// restored backup with a different kind here: keep this install's item as NAME.before-restore (R3)
bool volume_has(const char* path) {
    char t[2];
    return g_vol_ptr->ReadLink(path, t, 1) >= 0 || g_vol_ptr->Exists(path);
}
// out of line and on the heap: the tree walk below recurses. a long name is cut so the new one
// still fits in 255 bytes.
__attribute__((noinline)) bool volume_rename_aside(const char* dst) {
    int len = 0, base = 0;
    for (; dst[len]; len++) if (dst[len] == '/') base = len + 1;
    if (len > 4095) return false;
    char* bak = (char*)KernelHeap::Alloc(4096 + 32);
    if (!bak) return false;
    int keep = len;
    if (keep - base > 255 - 20) keep = base + 255 - 20;
    while (keep > base && keep < len && ((uint8_t)dst[keep] & 0xC0) == 0x80) keep--;   // whole utf-8 letters
    bool ok = false;
    for (int k = 1; k < 1000; k++) {
        int n = 0;
        while (n < keep) { bak[n] = dst[n]; n++; }
        const char* sfx = ".before-restore";
        for (int i = 0; sfx[i]; i++) bak[n++] = sfx[i];
        if (k > 1) {
            char rev[4]; int rn = 0, v = k;
            while (v) { rev[rn++] = (char)('0' + v % 10); v /= 10; }
            bak[n++] = '-';
            while (rn) bak[n++] = rev[--rn];
        }
        bak[n] = 0;
        if (n > 4095) break;
        if (volume_has(bak)) continue;
        ok = g_vol_ptr->Rename(dst, bak) == 0;
        if (ok) {
            log_str("[datafs] migrate: restored kind conflict, kept "); log_str(dst);
            log_str(" as "); log_str(bak); log_str("\r\n");
        }
        break;
    }
    KernelHeap::Free(bak);
    return ok;
}
void kfs_list_cb(const char* name, bool /*is_dir*/, void* ctx) {
    KfsWalk* w = (KfsWalk*)ctx;
    bool same = w->base == w->dst;
    char* child = (char*)KernelHeap::Alloc(same ? 4096 : 8192);
    if (!child) { w->ok = false; note_skip(w->base); return; }
    char* to = same ? child : child + 4096;
    if (join(child, 4096, w->base, name) < 0 || (!same && join(to, 4096, w->dst, name) < 0)) {
        w->ok = false; note_skip(w->base); KernelHeap::Free(child); return;
    }
    // a failed entry is counted and skipped, and the walk goes on.
    if (!kfs_copy_tree(child, to)) w->ok = false;
    KernelHeap::Free(child);
}

bool kfs_copy_tree(const char* path, const char* dst) {
    if (!g_vol_ptr) { g_mig_fail = path; note_skip(path); return false; }
    if (path != dst && (KFS::IsSymlink(dst) || (KFS::Exists(dst) && !(KFS::IsDir(dst) && KFS::IsDir(path))))) {
        g_mig_shadowed++;
        log_str("[datafs] migrate: "); log_str(path); log_str(" stays only in the old store, /etc has its own\r\n");
        return true;
    }
    if (g_restored_merge) {
        bool sl = KFS::IsSymlink(path), sd = !sl && KFS::IsDir(path);
        char et[2];
        bool dl = g_vol_ptr->ReadLink(dst, et, 1) >= 0;
        bool de = dl || g_vol_ptr->Exists(dst);
        bool dd = !dl && g_vol_ptr->IsDir(dst);
        if (de && (dl != sl || dd != sd)) {
            if (!volume_rename_aside(dst)) { g_mig_fail = path; note_skip(path); return false; }
        }
    }
    if (KFS::IsSymlink(path)) {
        char* tg = (char*)KernelHeap::Alloc(4096);
        if (!tg) { g_mig_fail = path; note_skip(path); return false; }
        int n = KFS::ReadLink(path, tg, 4095);
        bool ok = false;
        if (n >= 0) {
            char cur[128];
            int cn = g_vol_ptr->ReadLink(dst, cur, (int)sizeof(cur) - 1);
            if (cn >= 0) {
                cur[cn] = 0;
                // resume: the link is already there with the same target (M4)
                if (cn == n && s_eq(cur, tg)) ok = true;
                else if (g_vol_ptr->Unlink(dst) == 0) ok = (g_vol_ptr->Symlink(tg, dst) == 0);
            } else {
                ok = (g_vol_ptr->Symlink(tg, dst) == 0);
            }
        }
        if (!ok) { g_mig_fail = path; note_skip(path); }
        else { g_mig_links++; set_meta_default(path, dst, false); }
        KernelHeap::Free(tg);
        return ok;
    }
    if (KFS::IsDir(path)) {
        if (!g_vol_ptr->IsDir(dst) && g_vol_ptr->Mkdir(dst, 0755) != 0 && !g_vol_ptr->IsDir(dst)) {
            g_mig_fail = path;
            note_skip(path);
            return false;
        }
        g_mig_dirs++;
        KfsWalk w;
        w.base = path;
        w.dst = dst;
        w.ok = true;
        int n = KFS::List(path, kfs_list_cb, &w);
        if (path == dst || !KFS::Exists(dst)) set_meta_default(path, dst, true);   // last: the entries moved its times
        return n >= 0 && w.ok;
    }
    if (!kfs_copy_file(path, dst)) { note_skip(path); return false; }
    g_mig_files++;
    return true;   // device/pipe/etc: nothing to migrate
}

}  // namespace

namespace DataFs {

void SetBootMode(Mode m) { g_boot_mode = (int)m; }
void SetRecoveryBoot(bool on) { g_recovery = on; }
void SetFormatAllowed(bool on) { g_format_allowed = on; }
void SetMkpartAllowed(bool on) { g_mkpart_allowed = on; }
bool RecoveryBoot() { return g_recovery; }
void SetSetupBoot(bool on) { g_setup = on; }

const Cfg* Config() {
    if (!g_cfg_done) cfg_read();
    return g_cfg.present ? &g_cfg : nullptr;
}

const VolumeInfo* Find() {
    if (!g_vol_done) scan_volume();
    return &g_vol;
}

// the mount table is in this tree. Ext4Vol is not, so the table serves the legacy static
// volume (null volume).
bool VolumeApiInBuild() { return true; }

// a disk or controller counts as QEMU only with a positive identification. NVMe::IsQemu()
// alone is never enough, since it starts out true until Identify runs.
// kurono.datafs.fakereal=1 forces false, so a QEMU boot can test the real-hardware path.
bool DiskIsQemu(int idx) {
    if (cmdline_has("kurono.datafs.fakereal=1")) return false;
    if (idx < 0) return false;
    return blockdev_is_qemu(BlockDev::Get(idx));
}
// the disk used for KURONO-DATA must be the QEMU controller. the rule is applied to that
// disk only: KuronoDiskIsQemu() = DiskIsQemu(KuronoDisk()). other disks that hold a KURONO
// partition need not be QEMU.
bool KuronoDiskIsQemu() {
    if (cmdline_has("kurono.datafs.fakereal=1")) return false;
    return DiskIsQemu(KuronoDisk());
}

int KuronoDisk() {
    uint32_t gen = BlockDev::Generation();
    bool dlready = DiskLog::Ready();
    if (g_kurono_cache_ok && g_kurono_devgen == gen && g_kurono_dlready == dlready)
        return g_kurono_cache;
    g_kurono_devgen = gen;
    g_kurono_dlready = dlready;
    g_kurono_cache = kurono_disk_raw();
    g_kurono_cache_ok = true;
    return g_kurono_cache;
}

// DATAFS.CFG is gone or unreadable as text, there is no KURONO.KFS, and the disk has a KURONO-DATA:
// that volume is where the files are, the record just got lost. going back to a kept KURONO.OLD takes
// both, no DATAFS.CFG and kurono.datafs=kfs.
static bool record_lost() {
    const Cfg* c = Config();
    if (c && c->state != Cfg::UNKNOWN) return false;
    if (!root_no_file(kKfsFile)) return false;
    if (g_boot_mode == (int)KFS && !root_no_file(kOldFile)) return false;
    if (!c && !root_no_file(kCfgFile) && !root_file(kCfgFile)) return false;   // the root cannot be read
    const VolumeInfo* v = Find();
    return v && v->found && v->fskind == VolumeInfo::FS_EXT4;
}

// the same on every disk, qemu's or a real one: a write to a partition needs a record on the disk
// that says it is ours, or a user who asked for the move.
Mode ModeForThisBoot() {
    if (g_fell_back) return KFS;
    const Cfg* c = Config();
    if (c && c->fs_ext4 && c->state == Cfg::READY) return EXT4;
    if (record_lost()) return EXT4;
    if (g_boot_mode != -1) return (Mode)g_boot_mode;
    if (c && c->fs_ext4 && (c->state == Cfg::MIGRATING || c->state == Cfg::WANTED)) return EXT4;
    return KFS;
}

static int serve_readonly(int why);

bool Mounted() {
    if (!g_mounted || !g_vol_ptr) return false;
    // the volume object answers safely when it is not mounted (no geometry divides);
    // never treat a volume someone unmounted under us as usable (#18).
    uint64_t a = 0, b = 0, c = 0, d = 0;
    uint32_t bs = 0;
    return g_vol_ptr->StatFs(&a, &b, &c, &d, &bs) == 0;
}
uint64_t ProtectRangesCleared() { return g_prot_cleared; }

//  mount the discovered volume. serve=false is the upgrade path: the volume is
//  mounted so Migrate can write it, but no MountTable entry exists yet and
//  Active() stays false until the migration completes.
static int mount_volume(bool serve) {
    g_rd_forced = false;
    if (g_mounted) {
        if (serve && !g_active) {
            add_mounts();
            if (g_nmounted > 0 && !routing_probe()) {
                for (int i = g_nmounted - 1; i >= 0; i--) MountTable::Remove(g_mounted_paths[i]);
                g_nmounted = 0;
            }
            g_active = g_nmounted > 0;
        }
        return 0;
    }
    const VolumeInfo* v = Find();
    if (!v || !v->found || v->fskind != VolumeInfo::FS_EXT4) {
        log_str("[datafs] no ext4 KURONO-DATA partition on any disk\r\n");
        return -2;
    }
    log_str("[datafs] KURONO-DATA on ");
    log_str(v->devname);
    log_str(" lba ");
    log_dec((int)v->lba_lo);
    log_str("..");
    log_dec((int)(v->lba_end - 1));
    log_str(", lifting its foreign window and clearing its own protect range(s)\r\n");

    // a crashed volume (RECOVER set): replay it in ram first. If that fails, do not let the direct
    // mount write part of the log before it fails: the disk must stay untouched and serve_readonly
    // will mount the old blocks read-only.
    {
        uint8_t inc[4] = { 0, 0, 0, 0 };
        if (BlockDev::ReadBytes(v->dev, v->byte_off + 1024 + 0x60, 4, inc) && (rd32(inc) & 4)) {
            ov_drop();
            ov_set_limit(v);
            g_ov = (OvPage**)KernelHeap::Alloc(sizeof(OvPage*) * OV_HASH);
            if (!g_ov) {
                log_str("[datafs] the overlay cannot be allocated; replaying the journal on the disk\r\n");
            } else {
                memset(g_ov, 0, sizeof(OvPage*) * OV_HASH);
                Ext4DevOps rops = make_ops(v);
                rops.flush = ov_flush;
                rops.read = ov_read;
                rops.write = ov_write;
                int rerr = 0;
                Ext4Vol* t = Ext4Vol::Mount(rops, E4V_JOURNAL | E4V_KURONO_OWNED, &rerr);
                bool replayed = t && !t->IsReadOnly() && !g_rd_forced;
                bool full = g_ov_full;
                bool forced = g_rd_forced;
                if (t) t->Unmount(true);
                ov_drop();
                if (!replayed) {
                    if (!forced && full) {
                        log_str("[datafs] the overlay is full; replaying the crashed journal on the disk\r\n");
                    } else {
                        log_str("[datafs] the crashed volume's journal replay failed in ram; not writing the disk\r\n");
                        return -4;
                    }
                }
            }
        }
    }
    lift_volume(v);
    //  our OWN volume (#18): never the legacy static facade, which kinit / Linux
    //  guest probes / SharedMount may unmount or re-mount under us. dev_id is the
    //  BlockDev index + 1; the flush is that device's own.
    Ext4DevOps ops = make_ops(v);
    int err = 0;
    g_vol_ptr = Ext4Vol::Mount(ops, E4V_JOURNAL | E4V_KURONO_OWNED, &err);
    if (g_vol_ptr && g_rd_forced) g_vol_ptr->JournalAbortReadOnly(-5);
    if (!g_vol_ptr || err != 0) {
        drop_lift();
        log_str("[datafs] Ext4Vol mount FAILED err=");
        log_dec(err);
        log_str("\r\n");
        g_vol_ptr = nullptr;
        return -3;
    }
    if (g_vol_ptr->IsReadOnly()) {
        g_vol_ptr->Unmount(true);
        g_vol_ptr = nullptr;
        drop_lift();
        // never mount an empty-looking tree over KVFS or KFS. the volume is not served at all,
        // and that is logged. KVFS and KURONO.KFS stay in use.
        log_str("[datafs] NOT SERVING KURONO-DATA: the volume needs recovery / was mounted "
                "read-only; KVFS + KURONO.KFS keep serving the tree (run e2fsck or use the "
                "Recovery 'Check the data volume' entry)\r\n");
        return -4;
    }
    g_mounted = true;
    log_str("[datafs] own Ext4Vol mounted (devid=");
    log_dec((int)g_vol_ptr->DevId());
    log_str(", legacy facade untouched=");
    log_str(Ext4::IsMounted() ? "0" : "1");
    log_str(")\r\n");
    uint64_t blocks = 0, bfree = 0, files = 0, ffree = 0;
    uint32_t bsize = 0;
    g_vol_ptr->StatFs(&blocks, &bfree, &files, &ffree, &bsize);
    log_str("[datafs] mounted KURONO-DATA read-write (");
    log_dec((int)bsize);
    log_str(" B blocks, ");
    log_dec((int)((blocks * bsize) >> 20));
    log_str(" MiB)\r\n");
    if (serve) {
        ensure_roots();
        // route the subtrees the volume actually holds. Active() only when at least
        // one mount was installed AND the table demonstrably reaches this volume.
        add_mounts();
        if (g_nmounted > 0 && !routing_probe()) {
            log_str("[datafs] the mount table does not reach this Ext4Vol; not serving\r\n");
            for (int i = g_nmounted - 1; i >= 0; i--) MountTable::Remove(g_mounted_paths[i]);
            g_nmounted = 0;
        }
        g_active = g_nmounted > 0;
        log_str(g_active ? "[datafs] Active: the mount table serves the volume\r\n"
                         : "[datafs] not Active: KVFS/KFS keeps serving the tree (volume stays mounted)\r\n");
    } else {
        log_str("[datafs] mounted for migration (not serving the tree yet)\r\n");
    }
    return 0;
}

int MountVolume() { return mount_volume(true); }

void UnmountVolume() {
    if (!g_mounted) return;
    // dirty file-backed MAP_SHARED pages must reach the disk before the unmount (#16)
    if (g_vol_ptr) lsx::Ext4MapFlushAll(g_vol_ptr);
    // drop the mounts first so no reader is routed to the volume while it unmounts.
    // Remove refuses (EBUSY) while a reader is pinned; unmounting under a pinned
    // reader would hand it a dead volume, so stay mounted and let the journal
    // replay next boot. At power-off ring 3 is down, so this should not happen.
    for (int i = g_nmounted - 1; i >= 0; i--) {
        int rc = MountTable::Remove(g_mounted_paths[i]);
        if (rc != 0) {
            log_str("[datafs] unmount: mount point "); log_str(g_mounted_paths[i]);
            log_str(" is pinned rc="); log_dec(rc);
            log_str("; syncing and keeping the volume mounted\r\n");
            // MAP_SHARED was flushed above, so commit and sync before giving up.
            if (Mounted()) Sync();
            return;
        }
    }
    g_nmounted = 0;
    g_active = false;
    if (g_vol_ptr) {
        // #18: the pool object can be left unmounted/zeroed by the platform. Unmounting
        // such an object would follow its (null) lock/journal pointers, so only unmount
        // one that still answers as mounted; else just drop our reference.
        if (Mounted()) {
            int urc = g_vol_ptr->Unmount(true);   // commit + flush while lifted
            if (urc == -5) {
                // -5 means the clean-marker flush failed or the journal aborted. the volume is unmounted,
                // but not marked clean.
                log_str("[datafs] unmount: the volume was not marked clean, rc=-5\r\n");
            } else if (urc != 0) {
                // EBUSY or a failed unmount: flush and sync, and stay mounted.
                log_str("[datafs] unmount returned rc="); log_dec(urc);
                log_str("; syncing before giving up (volume stays mounted)\r\n");
                if (Mounted()) Sync();
                return;
            }
        } else {
            log_str("[datafs] volume no longer reports mounted; dropping it without unmount\r\n");
        }
        g_vol_ptr = nullptr;
    }
    drop_lift();
    g_mounted = false;
    ov_drop();
    log_str("[datafs] unmounted KURONO-DATA, foreign window dropped\r\n");
}

//  the user's files are on the volume, but it may not be written (the start option is missing) or
//  cannot be (it needs a check). an empty home that forgets everything is the worst answer: show
//  the files, refuse every write, and say so on the screen. nothing here writes the disk: the
//  volume's write window stays shut, and a log that still holds work is replayed in ram.
static int serve_readonly(int why) {
    g_why = why;
    const VolumeInfo* v = Find();
    if (g_mounted || !v || !v->found || v->fskind != VolumeInfo::FS_EXT4) return -2;
    Ext4DevOps ops = make_ops(v);
    ops.flush = ov_flush;
    int err = 0;
    uint8_t inc[4] = { 0, 0, 0, 0 };
    if (!BlockDev::ReadBytes(v->dev, v->byte_off + 1024 + 0x60, 4, inc)) return -5;
    if (rd32(inc) & 4) {
        ov_set_limit(v);
        g_ov = (OvPage**)KernelHeap::Alloc(sizeof(OvPage*) * OV_HASH);
        if (!g_ov) {
            log_str("[datafs] the overlay cannot be allocated for the last session's log\r\n");
            return -12;
        }
        memset(g_ov, 0, sizeof(OvPage*) * OV_HASH);
        ops.read = ov_read;
        ops.write = ov_write;
        Ext4Vol* t = Ext4Vol::Mount(ops, E4V_JOURNAL | E4V_KURONO_OWNED, &err);
        bool replayed = t && !t->IsReadOnly();
        bool full = g_ov_full;
        if (t) t->Unmount(true);
        if (replayed) {
            log_str("[datafs] the last session's log was replayed in ram, pages="); log_dec((int)g_ov_n);
            if (full) log_str(" (the overlay is full)");
            log_str("\r\n");
        } else {
            // the replay failed: drop its half-written ram pages, clear RECOVER only in the overlay's
            // superblock page and mount that read-only; the disk is never written.
            ov_drop();
            ov_set_limit(v);
            g_ov = (OvPage**)KernelHeap::Alloc(sizeof(OvPage*) * OV_HASH);
            if (!g_ov) return -12;
            memset(g_ov, 0, sizeof(OvPage*) * OV_HASH);
            uint32_t inc2 = 0;
            if (!BlockDev::ReadBytes(v->dev, v->byte_off + 1024 + 0x60, 4, &inc2)) { ov_drop(); return -5; }
            uint32_t cleared = inc2 & ~4u;
            if (ov_write(v->byte_off + 1024 + 0x60, 4, &cleared, ops.ctx) != 0) { ov_drop(); return -12; }
            log_str("[datafs] the last session's log could NOT be replayed in ram");
            if (full) log_str(" (the overlay is full)");
            log_str("; RECOVER cleared in the ram copy, mounting the disk read-only\r\n");
        }
    }
    ops.write = nullptr;
    err = 0;
    g_vol_ptr = Ext4Vol::Mount(ops, E4V_RO | E4V_KURONO_OWNED, &err);
    if (!g_vol_ptr) {
        ov_drop();
        g_why = WHY_NO_VOLUME;   // nothing can be read: do not claim the files are readable
        log_str("[datafs] read-only mount FAILED err="); log_dec(err); log_str(": NOTHING IS SAVED THIS BOOT\r\n");
        return -3;
    }
    g_mounted = true;
    g_ro = true;
    add_mounts();
    g_active = g_nmounted > 0;
    log_str("[datafs] serving KURONO-DATA READ-ONLY: ");
    log_str("it could not be mounted for writing. NOTHING IS SAVED THIS BOOT\r\n");
    return 0;
}

int WhyNotSaved() {
    if (g_why == WHY_NONE && g_active && g_vol_ptr && g_vol_ptr->IsReadOnlyForced()) return WHY_DISK;
    return g_why;
}
bool ReadOnly() { return g_ro; }

//  what became of a move, kept in DATAFS.LOG in the KURONO root. the kernel's log starts again
//  with every boot, so a move that failed left nothing behind to say why.
static char g_move_note[220];
static bool g_moved_now = false;
static void note_num(char* b, int cap, int* n, uint64_t v) {
    char t[24]; int k = 0;
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k && *n < cap - 1) b[(*n)++] = t[--k];
    b[*n] = 0;
}
static void move_note(const char* what, const char* detail) {
    int n = 0;
    g_move_note[0] = 0;
    cfg_append(g_move_note, (int)sizeof(g_move_note), &n, what);
    if (detail && detail[0]) {
        cfg_append(g_move_note, (int)sizeof(g_move_note), &n, ": ");
        cfg_append(g_move_note, (int)sizeof(g_move_note), &n, detail);
    }
    log_str("[datafs] move: "); log_str(g_move_note); log_str("\r\n");
    static const char kNote[] = "DATAFS  LOG";
    const int cap = 8192, keep = 6000;
    char* b = (char*)KernelHeap::Alloc(cap);
    if (!b) return;
    uint64_t size = 0;
    int len = 0;
    if (DiskLog::StatRootFile(kNote, &size) == 0 && size > 0) {
        const uint64_t from = size > (uint64_t)keep ? size - (uint64_t)keep : 0;
        const int64_t got = DiskLog::ReadRootFileAt(kNote, from, b, size - from);
        len = got > 0 ? (int)got : 0;
    }
    DateTime dt = TimeManager::NowUTCDateTime();
    char day[16];
    date_str(day, (int)sizeof(day));
    cfg_append(b, cap, &len, day);
    const char hm[8] = { ' ', (char)('0' + dt.h / 10), (char)('0' + dt.h % 10), ':', (char)('0' + dt.m / 10), (char)('0' + dt.m % 10), ' ', 0 };
    cfg_append(b, cap, &len, hm);
    cfg_append(b, cap, &len, "UTC  ");
    cfg_append(b, cap, &len, g_move_note);
    cfg_append(b, cap, &len, "\r\n");
    if (DiskLog::WriteRootFileReplace(kNote, b, (uint32_t)len) != 0) log_str("[datafs] move: DATAFS.LOG could not be written\r\n");
    KernelHeap::Free(b);
    flush_data_dev();
}
//  the kernel's own lines up to a failed try, in DATAFS.ERR: what the disk or the installer said
//  is there, and only a later failed try writes over it.
static void keep_log() {
    const int cap = 48 * 1024;
    char* b = (char*)KernelHeap::Alloc(cap);
    if (!b) return;
    KPanicLog::Buf o{ b, 0, (uint32_t)cap };
    b[0] = 0;
    KPanicLog::LogTail(o, 400);
    if (o.p && DiskLog::WriteRootFileReplace("DATAFS  ERR", b, o.p) != 0) log_str("[datafs] move: DATAFS.ERR could not be written\r\n");
    KernelHeap::Free(b);
    flush_data_dev();
}
const char* MoveNote() { return g_move_note; }
bool TakeMovedNow() { const bool was = g_moved_now; g_moved_now = false; return was; }

// the move that was asked for could not be done this time: this run goes on as before,
// on KURONO.KFS. the request stays in DATAFS.CFG so the next start tries again, and why
// it failed is shown and kept.
static void keep_request(const char* why_not) {
    const Cfg* c = Config();
    const bool wanted = c && c->state == Cfg::WANTED;
    move_note("your files were not moved", why_not);
    keep_log();
    if (wanted) {   // the count and the reason go into the request itself
        char b[320];
        int n = 0;
        b[0] = 0;
        cfg_append(b, (int)sizeof(b), &n, "fs=ext4\r\npart=\r\nstate=wanted\r\njournal=1\r\ntries=");
        note_num(b, (int)sizeof(b), &n, (uint64_t)c->tries + 1);
        cfg_append(b, (int)sizeof(b), &n, "\r\nwhy=");
        cfg_append(b, (int)sizeof(b), &n, why_not);
        cfg_append(b, (int)sizeof(b), &n, "\r\n");
        if (DiskLog::WriteRootFileReplace(kCfgFile, b, (uint32_t)n) != 0) log_str("[datafs] move: the try could not be counted\r\n");
        flush_data_dev();
    }
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_fell_back = true;
    g_why = WHY_NOT_MOVED;
}

bool MoveOffer(uint64_t* bytes, uint64_t* need) {
    static int s_have = -1;
    static uint64_t s_bytes = 0;
    if (g_recovery || g_setup || g_mounted || ModeForThisBoot() != KFS) return false;
    const Cfg* c = Config();
    if (c && (c->state == Cfg::READY || c->state == Cfg::MIGRATING || c->state == Cfg::WANTED)) return false;
    if (s_have < 0) {   // the disk is looked at once per start
        s_have = 0;
        if (root_file(kKfsFile)) {
            const VolumeInfo* v = Find();
            if (!v || !v->found) s_bytes = InstallerDisk::DataRoom();
            else if (v->fskind != VolumeInfo::FS_OTHER) s_bytes = (v->lba_end - v->lba_lo) * (uint64_t)v->sector;
            s_have = s_bytes ? 1 : 0;
        }
    }
    uint64_t used = KFS::IsMounted() && KFS::TotalBytes() > KFS::FreeBytes() ? KFS::TotalBytes() - KFS::FreeBytes() : 0;
    if (bytes) *bytes = s_bytes;
    if (need) *need = used;
    // room for the files, the journal and the inode tables
    return s_have == 1 && s_bytes > used + used / 8 + (96ull << 20);
}

bool MoveRequest() {
    if (!MoveOffer(nullptr, nullptr)) return false;
    if (write_cfg("wanted") != 0) return false;
    NVMe::Flush();
    memset(&g_cfg, 0, sizeof(g_cfg));   // this session goes on as it was, the next start reads the file
    g_fell_back = true;
    log_str("[datafs] move to KURONO-DATA asked for in Settings: the next start does it\r\n");
    return true;
}

// GROWDATA.CFG: Settings asked for a bigger KURONO-DATA. from = where it started then, so the
// start after the change knows that it is done.
static const char kGrowFile[] = "GROWDATACFG";
static bool g_grown_now = false;
static void grow_write(uint64_t mb, uint64_t from, uint64_t tries) {
    char b[120]; int n = 0; b[0] = 0;
    cfg_append(b, (int)sizeof(b), &n, "mb="); note_num(b, (int)sizeof(b), &n, mb);
    cfg_append(b, (int)sizeof(b), &n, "\r\nfrom="); note_num(b, (int)sizeof(b), &n, from);
    cfg_append(b, (int)sizeof(b), &n, "\r\ntries="); note_num(b, (int)sizeof(b), &n, tries);
    cfg_append(b, (int)sizeof(b), &n, "\r\n");
    if (DiskLog::WriteRootFileReplace(kGrowFile, b, (uint32_t)n) != 0) log_str("[grow] the request could not be written\r\n");
    flush_data_dev();
}
static uint64_t grow_value(const char* t, const char* key) {
    for (const char* p = t; *p; p++) {
        if (p != t && p[-1] != '\n') continue;
        int k = 0;
        while (key[k] && p[k] == key[k]) k++;
        if (key[k]) continue;
        uint64_t v = 0;
        for (p += k; *p >= '0' && *p <= '9'; p++) v = v * 10 + (uint64_t)(*p - '0');
        return v;
    }
    return 0;
}
static void grow_at_boot() {
    char t[121];
    const int64_t got = DiskLog::ReadRootFileAt(kGrowFile, 0, t, sizeof(t) - 1);
    if (got <= 0) return;
    t[got] = 0;
    const uint64_t mb = grow_value(t, "mb="), from = grow_value(t, "from="), tries = grow_value(t, "tries=");
    const VolumeInfo* v = Find();
    if (v->lba_lo != from) {
        DiskLog::RemoveRootFile(kGrowFile);
        flush_data_dev();
        g_grown_now = true;
        move_note("your files have more room now", "KURONO-DATA was made bigger");
        return;
    }
    char why[200];
    why[0] = 0;
    if (tries >= 2) s_cpy(why, "it was started twice and did not finish", (int)sizeof(why));
    else {
        grow_write(mb, from, tries + 1);
        int rc = mount_volume(false);
        if (rc != 0) return;
        rc = InstallerDisk::GrowPrepare(KuronoDisk(), mb, g_vol_ptr, why, sizeof(why));
        UnmountVolume();
        if (rc == 0 && !g_mounted) rc = InstallerDisk::GrowCommit(why, sizeof(why));
        if (rc == 0 && !why[0]) {
            log_str("[grow] starting again with the new sizes\r\n");
            HAL::Reboot();
        }
    }
    DiskLog::RemoveRootFile(kGrowFile);
    flush_data_dev();
    move_note("your files did not get more room, nothing was changed", why);
    keep_log();
}

bool TakeGrownNow() { const bool was = g_grown_now; g_grown_now = false; return was; }

uint64_t GrowOffer(uint64_t* now) {
    static int s_have = -1;
    static uint64_t s_room = 0, s_now = 0;
    if (g_recovery || g_setup || g_ro || !Active()) return 0;
    if (s_have < 0) { s_have = 0; s_room = InstallerDisk::GrowRoom(&s_now); }   // reads KURONO's whole file table once
    if (now) *now = s_now;
    return s_room;
}

bool GrowRequest(uint32_t mb) {
    const VolumeInfo* v = Find();
    if (!v || !v->found || !GrowOffer(nullptr)) return false;
    grow_write(mb, v->lba_lo, 0);
    return root_file(kGrowFile);
}

int MountAtBoot() {
    if (g_recovery) {
        log_str("[datafs] recovery boot: not mounting the data volume (the backup worker runs e2fsck)\r\n");
        return -1;
    }
    if (g_setup) {
        log_str("[datafs] the setup is running: no store on the disk is opened\r\n");
        return 0;
    }
    Mode m = ModeForThisBoot();
    const Cfg* c = Config();
    if (m != EXT4) {
        log_str("[datafs] mode=kfs (KVFS + KURONO.KFS as before)\r\n");
        // an unreadable KURONO root, or no KURONO.KFS while an ext4 KURONO-DATA exists and this
        // session is not served from it, must not look like an empty new home.
        uint64_t ksz = 0;
        int kst = DiskLog::StatRootFile(kKfsFile, &ksz);
        if (kst != 0 && kst != 2) {
            int kd = KuronoDisk();
            BlockDevice* kb = kd >= 0 ? BlockDev::Get(kd) : nullptr;
            bool root_here = kb && kb->present && s_eq(kb->driver, "nvme") && disk_has_kurono(kd);
            if (root_here) {
                g_why = WHY_NO_VOLUME;
                PersistStore::BlockSavesThisBoot();
                log_str("[datafs] the KURONO root cannot be read (stat rc="); log_dec(kst);
                log_str("): NOTHING IS SAVED THIS BOOT\r\n");
            }
            return 0;
        }
        if (kst == 2) {
            uint64_t osz = 0;
            bool going_back = g_boot_mode == (int)KFS && DiskLog::StatRootFile(kOldFile, &osz) == 0;
            const VolumeInfo* dv = Find();
            bool has_data = dv && dv->found && dv->fskind == VolumeInfo::FS_EXT4;
            if (has_data && !going_back) {
                g_why = WHY_NO_VOLUME;
                PersistStore::BlockSavesThisBoot();
                log_str("[datafs] KURONO.KFS is missing while ext4 KURONO-DATA exists and is not "
                        "served: NOTHING IS SAVED THIS BOOT\r\n");
            }
        }
        return 0;
    }
    bool ready = c && c->fs_ext4 && c->state == Cfg::READY;
    if (ready && g_boot_mode == (int)KFS)
        log_str("[datafs] kurono.datafs=kfs ignored: DATAFS.CFG says the files are on KURONO-DATA\r\n");
    const VolumeInfo* v = Find();
    if (ready && (!v || !v->found || v->fskind != VolumeInfo::FS_EXT4)) {
        log_str("[datafs] DATAFS.CFG names a KURONO-DATA that is not there or not ext4: NOTHING IS SAVED THIS BOOT\r\n");
        g_why = WHY_NO_VOLUME;
        PersistStore::BlockSavesThisBoot();
        return -2;
    }
    if (!ready && record_lost()) {
        //
        int rc = mount_volume(true);
        if (rc != 0) { serve_readonly(WHY_VOLUME); return rc; }
        rc = write_cfg("ready");
        flush_data_dev();
        log_str("[datafs] DATAFS.CFG was lost: the files are on KURONO-DATA, record written again rc="); log_dec(rc); log_str("\r\n");
        return 0;
    }
    const bool asked = c && c->state == Cfg::WANTED;   // Settings > Storage
    if (!v || !v->found) {
        if (!g_mkpart_allowed && !asked) {
            log_str("[datafs] mode=ext4 but no KURONO-DATA partition was found; staying on KFS\r\n");
            return -2;
        }
        // creates KURONO-DATA in the largest free gap of the KURONO disk. the installer's MakeData
        // formats it and makes the layout. this runs on QEMU rigs only, unless the flag is given.
        log_str("[datafs] no KURONO-DATA yet: asking the installer to make it\r\n");
        int disk = KuronoDisk();
        if (disk < 0) {
            log_str("[datafs] MakeData: no disk with a KURONO partition; staying on KFS\r\n");
            keep_request("no disk with a KURONO partition was found");
            return -2;
        }
        uint8_t guid[16];
        char why[160];
        why[0] = 0;
        int rc = InstallerService::MakeData(disk, 0, guid, why, sizeof(why));
        if (rc != 0) {
            log_str("[datafs] MakeData failed: ");
            log_str(why[0] ? why : "unknown error");
            log_str("; staying on KFS\r\n");
            keep_request(why[0] ? why : "the data partition could not be made");
            return -2;
        }
        // the GPT changed: drop the cached scan and find the new partition.
        g_vol_done = false;
        g_vol.found = false;
        v = Find();
        if (!v || !v->found || v->fskind != VolumeInfo::FS_EXT4) {
            log_str("[datafs] MakeData succeeded but the new KURONO-DATA was not found; staying on KFS\r\n");
            keep_request("the new data partition was made but not found again");
            return -2;
        }
        g_migrate_pending = true;
        log_str("[datafs] MakeData created KURONO-DATA; migrating the KFS tree after the restore\r\n");
        return 0;
    }
    bool resuming = c && c->present && c->state == Cfg::MIGRATING;
    if (ready) {                           // a completed install/migration: serve it now
        if (root_file(kGrowFile)) grow_at_boot();
        int rc = MountVolume();
        if (rc != 0) {
            PersistStore::BlockSavesThisBoot();   // an older KURONO.KFS beside it must not come alive
            serve_readonly(WHY_VOLUME);
            return rc;
        }
        // one live store: an old KURONO.KFS beside a served volume (the power went before the rename,
        // or the user came back from kurono.datafs=kfs) would be started from the day the option is
        // missing, and look like lost work.
        if (Active() && root_file(kKfsFile)) {
            if (root_file(kOldFile)) log_str("[datafs] KURONO.KFS and KURONO.OLD both exist: both left alone\r\n");
            else if (DiskLog::RenameRootFile(kKfsFile, kOldFile) == 0) {
                flush_data_dev();
                DiskLog::RescanKfs();
                log_str("[datafs] the volume is the store: KURONO.KFS put aside as KURONO.OLD\r\n");
            }
        }
        return 0;
    }

    // the upgrade of an existing install.
    if (v->fskind == VolumeInfo::FS_OTHER && !resuming) {
        log_str("[datafs] KURONO-DATA holds a filesystem with data and no DATAFS.CFG says it is "
                "ours; refusing to touch it, staying on KFS\r\n");
        keep_request("KURONO-DATA holds another file system");
        return -8;
    }
    if (v->fskind == VolumeInfo::FS_BLANK && !resuming) {
        if (!g_format_allowed && !asked) {
            log_str("[datafs] KURONO-DATA has no filesystem; not formatting it without "
                    "kurono.datafs.format=1, staying on KFS\r\n");
            return -7;
        }
        // a blank partition is formatted only after an explicit double opt-in. it is formatted
        // with the kernel mkfs, then the volume layout is created and the KFS tree is migrated.
        log_str("[datafs] KURONO-DATA is blank: formatting with Ext4Mkfs\r\n");
        lift_volume(v);
        Ext4DevOps fops = make_ops(v);
        Ext4MkfsOpts o;
        memset(&o, 0, sizeof(o));
        o.label = "KURONO-DATA";
        o.block_size = 4096;
        o.inode_ratio = 16384;
        o.journal = true;
        uint64_t bytes = (v->lba_end - v->lba_lo) * (uint64_t)v->sector;
        int frc = Ext4Mkfs::Format(fops, bytes, o, nullptr, nullptr);
        if (frc == 0) frc = Ext4Mkfs::MakeLayout(fops);
        drop_lift();
        if (frc != 0) {
            log_str("[datafs] Ext4Mkfs failed rc="); log_dec(frc);
            log_str("; staying on KFS\r\n");
            keep_request("the data partition could not be formatted");
            return -9;
        }
        g_vol.fskind = VolumeInfo::FS_EXT4;
        g_migrate_pending = true;
        log_str("[datafs] formatted KURONO-DATA; migrating the KFS tree after the restore\r\n");
        return 0;
    }
    // ext4: mount it without serving, then let the post-LoadTree step migrate.
    int rc = mount_volume(false);
    if (rc != 0) { keep_request("the data volume could not be opened"); return rc; }
    if (!resuming && !volume_root_empty()) {
        log_str("[datafs] KURONO-DATA has data but no DATAFS.CFG says it is ours; refusing "
                "(lead #9c), staying on KFS\r\n");
        UnmountVolume();
        keep_request("KURONO-DATA already holds files");
        return -6;
    }
    g_migrate_pending = true;
    log_str("[datafs] upgrade: KURONO-DATA is usable; migrating the KFS tree after the restore\r\n");
    return 0;
}

// the migration runs after PersistStore::LoadTree, when the KFS snapshot is in KVFS. it
// copies every persisted root and verifies every byte, writes DATAFS.CFG=ready, renames
// KURONO.KFS to KURONO.OLD (kept), then serves the volume. a cut-short copy leaves
// state=migrating, and the next boot restarts it from the KVFS snapshot.
int MigrateIfPending() {
    if (!g_migrate_pending) return 0;
    g_migrate_pending = false;
    return Migrate();
}

//  the copy did not finish: KURONO.KFS is complete and stays the store of this session, saves
//  included. the next boot compares again, removes what is gone and copies what changed.
static int mig_failed(int rc) {
    move_note("your files were not moved yet, the next start tries again", g_mig_first_skip[0] ? "an item could not be copied" : "the copy did not finish");
    keep_log();
    UnmountVolume();
    g_fell_back = true;
    g_why = WHY_NOT_MOVED;
    log_str("[datafs] KURONO.KFS stays the store: this session saves there\r\n");
    return rc;
}

int Migrate() {
    const VolumeInfo* v = Find();
    if (!v || !v->found || v->fskind != VolumeInfo::FS_EXT4) {
        log_str("[datafs] migrate: no ext4 KURONO-DATA to migrate into\r\n");
        return -1;
    }
    if (!g_mounted) {
        int rc = mount_volume(false);
        if (rc != 0) { g_fell_back = true; move_note("your files were not moved yet", "the data volume could not be opened for the copy"); keep_log(); g_why = WHY_NOT_MOVED; return rc; }
    }
    // the copy source is the KFS snapshot itself. LoadTree restores only /home /etc /root into
    // KVFS and /apps is deferred, so every persist root is read straight from KFS. copying from
    // KVFS would drop /apps and /opt.
    const Cfg* c0 = Config();
    const bool resuming = c0 && c0->present && c0->state == Cfg::MIGRATING;
    bool have_kfs = KFS::IsMounted() || KFS::Mount();
    if (!have_kfs) {
        // only a store that was never written is "nothing to move". one that cannot be read, or one
        // that vanished in the middle of a move, must not end as an empty home.
        bool blank = true;
        uint64_t lba = 0, bytes = 0;
        if (DiskLog::KfsFile(&lba, &bytes) && bytes >= 4096) {
            uint8_t* b = (uint8_t*)KernelHeap::Alloc(4096);
            uint32_t lsz = NVMe::GetLBASize() ? NVMe::GetLBASize() : 512;
            blank = b && NVMe::Read(lba, 4096 / lsz, b);
            for (int k = 0; blank && k < 4096; k++) if (b[k]) blank = false;
            if (b) KernelHeap::Free(b);
        } else if (!root_no_file(kKfsFile)) blank = false;   // a read error is not "no KFS"
        if (!blank || resuming) {
            log_str("[datafs] migrate: KURONO.KFS cannot be read, nothing is moved\r\n");
            return mig_failed(-7);
        }
        log_str("[datafs] migrate: no KFS snapshot to copy from (fresh volume)\r\n");
    }
    // the state is written to the disk first, before the first file is copied. an interrupted
    // copy is then resumed, and it is never mistaken for someone else's filesystem.
    if (!resuming) {
        if (write_cfg("migrating") != 0) {
            log_str("[datafs] migrate: could not write DATAFS.CFG state=migrating\r\n");
            return mig_failed(-3);
        }
        flush_data_dev();
    }
    g_mig_fail = "";
    g_mig_files = g_mig_dirs = g_mig_links = 0;
    g_mig_skipped = g_mig_resumed = g_mig_shadowed = 0;
    g_mig_first_skip[0] = 0;
    g_mig_bytes = 0;
    // /var/lib: which packages are installed
    static const char* const roots[] = { "/home", "/etc", "/root", "/apps", "/opt", "/system/etc", "/var/lib", "/system/var/lib" };
    bool all_ok = true;
    // QEMU-only test hooks: cut=1 stops after 2 roots (for the resume test), cut=2 stops right
    // after state=ready (KFS kept, the next boot serves).
    bool qemu = KuronoDiskIsQemu();
    int cut = 0;
    int roots_done = 0;
    if (qemu && cmdline_has("kurono.datafs.cut=1")) cut = 1;
    else if (qemu && cmdline_has("kurono.datafs.cut=2")) cut = 2;
    uint32_t stale = 0;
    bool restored_move = c0 && c0->restored;
    g_restored_merge = restored_move;
    if (restored_move) log_str("[datafs] migrate: restored backup, merging into the volume without pruning\r\n");
    else for (int i = 0; have_kfs && i < 5; i++)
        if (g_vol_ptr->IsDir(roots[i]) && !prune_stale(roots[i], 0, &stale)) all_ok = false;
    if (stale) { log_str("[datafs] migrate: removed "); log_dec((int)stale); log_str(" stale item(s) of an earlier try\r\n"); }
    for (int i = 0; i < 8; i++) {
        if (!have_kfs || !KFS::Exists(roots[i])) continue;
        log_str("[datafs] migrate "); log_str(roots[i]); log_str(" from KFS...\r\n");
        // kfs_copy_tree visits every child even when one fails.
        if (!kfs_copy_tree(roots[i], i == 5 ? "/etc" : i == 7 ? "/var/lib" : roots[i])) all_ok = false;
        roots_done++;
        if (cut == 1 && roots_done >= 2) {
            g_restored_merge = false;
            log_str("[datafs] TEST CUT after 2 roots (kurono.datafs.cut=1): leaving state=migrating, "
                    "KURONO.KFS kept; the next boot resumes\r\n");
            return -5;
        }
    }
    g_restored_merge = false;
    if (!all_ok || g_mig_skipped > 0) {
        log_str("[datafs] migrate INCOMPLETE: skipped ");
        log_dec((int)g_mig_skipped);
        log_str(" item(s), first: ");
        log_str(g_mig_first_skip[0] ? g_mig_first_skip
               : (g_mig_fail && g_mig_fail[0] ? g_mig_fail : "?"));
        log_str("; state stays migrating and KURONO.KFS is kept - the next boot resumes "
                "(already verified items are not copied again)\r\n");
        return mig_failed(-2);
    }
    ensure_roots();
    // the copied tree must be durable before the CFG says ready and before KURONO.KFS is renamed
    // away. the order is: Sync (rc 0 required), CFG ready and a device flush, Sync again, the
    // rename, then a device flush.
    int src = Sync();
    if (src != 0) {
        log_str("[datafs] migrate: volume Sync FAILED rc="); log_dec(src);
        log_str("; keeping state=migrating and KURONO.KFS\r\n");
        return mig_failed(-4);
    }
    int crc = write_cfg("ready");
    if (crc == 0) { flush_data_dev(); src = Sync(); }
    if (crc != 0 || src != 0) {
        // the record may or may not have changed. it must not say ready while this session saves
        // to KURONO.KFS.
        bool back = write_cfg("migrating") == 0;
        flush_data_dev();
        log_str("[datafs] migrate: DATAFS.CFG or the last sync FAILED rc="); log_dec(crc ? crc : src);
        log_str(back ? "; back to state=migrating\r\n" : "; DATAFS.CFG cannot be written\r\n");
        if (back) return mig_failed(-3);
        g_why = WHY_NO_VOLUME;   // which store the next boot uses is unknown: do not save to either
        return -3;
    }
    if (cut == 2) {
        log_str("[datafs] TEST CUT right after state=ready (kurono.datafs.cut=2): "
                "KURONO.KFS kept, the next boot serves the synced volume\r\n");
        return -6;
    }
    int rr = have_kfs || root_file(kKfsFile) ? DiskLog::RenameRootFile(kKfsFile, kOldFile) : 0;
    if (rr == 0) log_str("[datafs] migrate: KURONO.KFS renamed to KURONO.OLD (kept)\r\n");
    else { log_str("[datafs] migrate: KURONO.KFS not renamed rc="); log_dec(rr); log_str(" (kept)\r\n"); }
    flush_data_dev();
    if (rr == 0) { KFS::Unmount(); DiskLog::RescanKfs(); }   // nothing writes the old store any more
    {
        char t[96]; int n = 0; t[0] = 0;
        note_num(t, (int)sizeof(t), &n, g_mig_files);
        cfg_append(t, (int)sizeof(t), &n, " files, ");
        note_num(t, (int)sizeof(t), &n, g_mig_bytes >> 20);
        cfg_append(t, (int)sizeof(t), &n, " MB, checked. the old store is kept as KURONO.OLD");
        move_note("your files were moved to the data partition", t);
        g_moved_now = true;
    }
    log_str("[datafs] migrate ok (devid=");
    log_dec(g_vol_ptr ? (int)g_vol_ptr->DevId() : -1);
    log_str("): ");
    log_dec((int)g_mig_files); log_str(" files, "); log_dec((int)g_mig_dirs);
    log_str(" dirs, "); log_dec((int)g_mig_links); log_str(" links");
    if (g_mig_resumed) { log_str(", resumed "); log_dec((int)g_mig_resumed); }
    log_str(", ");
    log_dec((int)(g_mig_bytes >> 20)); log_str(" MB verified\r\n");
    add_mounts();
    g_active = g_nmounted > 0;
    log_str(g_active ? "[datafs] Active: the mount table serves the migrated volume\r\n"
                     : "[datafs] migrated, but no subtree was mounted\r\n");
    return 0;
}

void UnmountAll() { UnmountVolume(); }

//  Recovery boot (MountAtBoot is skipped): the backup worker's entry points. A
//  restore mounts the volume writable; a backup mounts it read-only (no write
//  callback, so the driver cannot write at all). Neither serves the tree.
int MountForRecovery(bool rw) {
    if (g_mounted) return 0;
    const VolumeInfo* v = Find();
    if (!v || !v->found || v->fskind != VolumeInfo::FS_EXT4) {
        log_str("[datafs] recovery: no ext4 KURONO-DATA partition\r\n");
        return -2;
    }
    if (rw) {
        int rc = mount_volume(false);
        if (rc == 0) log_str("[datafs] recovery: KURONO-DATA mounted read-write\r\n");
        return rc;
    }
    Ext4DevOps ops = make_ops(v);
    ops.write = nullptr;   // E4V_RO is also set below: the driver gets no write path
    int err = 0;
    g_vol_ptr = Ext4Vol::Mount(ops, E4V_RO | E4V_KURONO_OWNED, &err);
    if (!g_vol_ptr) {
        log_str("[datafs] recovery: read-only mount FAILED err="); log_dec(err); log_str("\r\n");
        g_vol_ptr = nullptr;
        return err ? err : -3;
    }
    g_mounted = true;
    log_str("[datafs] recovery: KURONO-DATA mounted read-only\r\n");
    return 0;
}
void UnmountRecovery() { UnmountVolume(); }

int RestoreKfsGoingBack() {
    // only the KFS path goes back. an ext4 boot leaves the migrated volume alone and never
    // renames anything.
    if (ModeForThisBoot() != KFS) return 1;
    uint64_t sz = 0;
    if (DiskLog::StatRootFile("KURONO  KFS", &sz) == 0) return 1;   // KURONO.KFS is present
    if (DiskLog::StatRootFile("KURONO  OLD", &sz) != 0) return 1;   // nothing to go back to
    // only an explicit kurono.datafs=kfs may rename OLD back, on every disk.
    if (g_boot_mode != (int)KFS) {
        log_str("[datafs] going back: KURONO.OLD left alone: no explicit kurono.datafs=kfs\r\n");
        return 1;
    }
    int rc = DiskLog::RenameRootFile("KURONO  OLD", "KURONO  KFS");
    if (rc != 0) {
        log_str("[datafs] going back: could not rename KURONO.OLD rc=");
        log_dec(rc);
        log_str("; staying on the default tree\r\n");
        return -rc;
    }
    // nothing is destroyed here. The ext4 volume keeps its files, and a later boot with
    // kurono.datafs=ext4 serves them again. Say so clearly and name the migration date
    // recorded in DATAFS.CFG. There is no copy back.
    const Cfg* c = Config();
    log_str("[datafs] going back: renamed KURONO.OLD back to KURONO.KFS");
    if (c && c->migrated[0]) { log_str(" (migrated "); log_str(c->migrated); log_str(")"); }
    log_str("\r\n");
    log_str("[datafs] going back: files changed on KURONO-DATA since the migration stay "
            "on KURONO-DATA and are NOT in KURONO.KFS\r\n");
    DiskLog::RescanKfs();   // re-point the KFS write window at the restored file
    return 0;
}

// the Active() check must also turn false the moment the volume stops answering as
// mounted. Otherwise persist would keep saving a tree that the syscall layer cannot
// write to.
bool Active() { return g_active && Mounted(); }

// a KFS snapshot must not overwrite the migration source while the data volume is
// mounted but not served yet. That covers a migration in progress, a volume that is
// ready and waits for the next boot, and a CFG that still says migrating.
bool KfsSnapshotBlocked() {
    return Mounted() && !Active();
}

Ext4Vol* Volume() { return g_vol_ptr; }

bool Serves(const char* path) {
    if (!path || !Active()) return false;
    // exactly the entries this module installed, so persist skips precisely the
    // subtrees the syscall layer routes to the volume.
    return MountTable::IsUnderFlag(path, KM_KURONO);
}

int Sync() {
    if (g_ro) return 0;          // no write was accepted
    if (!Mounted()) return -1;   // StatFs is safe on a stale object; Sync is not.
    int rc = g_vol_ptr->Sync();
    if (rc != 0) {
        static bool once = false;
        if (!once) { once = true; log_str("[datafs] Sync rc="); log_dec(rc); log_str("\r\n"); }
    }
    return rc;
}

// dirty MAP_SHARED pages must reach the volume before a power path that bypasses
// power.cpp restarts the machine.
int SyncAll() {
    if (!Mounted()) return -1;
    lsx::Ext4MapFlushAll(g_vol_ptr);
    return Sync();
}

}  // namespace DataFs
// end
