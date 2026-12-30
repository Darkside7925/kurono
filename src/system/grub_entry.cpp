// grub_entry.cpp: see grub_entry.h. Debian/Ubuntu/Arch ship
// /etc/grub.d/41_custom, which appends `source ${config_directory}/custom.cfg`
// to grub.cfg when that file exists. Dropping one file there adds a Kurono
// entry with no update-grub and no other file touched.
//
// Safety is the point of this module. Before a single byte is written:
//  - only the nvme path is supported (the lift is NVMe::SetForeignLift);
//  - the volume must be a clean ext4: valid state, no error flag, no orphan
//    inodes, no journal replay pending (the same conditions My Linux's
//    examine() refuses);
//  - the disk write guard must be off, and no ext4 volume may be mounted
//    (the driver is a singleton shared with KLS);
//  - a My Linux guest must not be running.
// Then the partition is lifted from ForeignParts and from the installed-Linux
// protect slots for exactly the mount, and both are put back afterwards. The
// ext4 block callbacks are bounded to the partition, so a driver bug cannot
// reach another range.
#include "grub_entry.h"
#include "installer.h"
#include "../linux/ext4.h"
#include "../third_party/lwext4_port/lwext4_port.h"
#include "../drivers/blockdev.h"
#include "../drivers/nvme.h"
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../virt/ownlinux.h"

namespace GrubEntry {

namespace {

constexpr int CFG_IN_MAX  = 24576;   // an existing custom.cfg larger than this: refuse
constexpr int CFG_OUT_MAX = 32768;

char     g_in[CFG_IN_MAX];
char     g_out[CFG_OUT_MAX];
int      g_dev = -1;
uint64_t g_lo = 0, g_hi = 0;          // absolute byte range of the target partition
bool     g_enabled = false;
int      g_last_result = -1;
char     g_last_why[200];

int  slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
bool seq(const char* a, const char* b) { for (;; a++, b++) { if (*a != *b) return false; if (!*a) return true; } }
void scpy(char* d, const char* s, int cap) { int i = 0; for (; s && s[i] && i < cap - 1; i++) d[i] = s[i]; if (cap > 0) d[i] = 0; }
uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

bool in_target(uint64_t off, uint64_t len) { return len && off >= g_lo && off + len > off && off + len <= g_hi; }

int gr_read(uint64_t off, uint32_t len, void* buf, void*) {
    if (!in_target(off, len)) return -1;
    return BlockDev::ReadBytes(g_dev, off, len, buf) ? 0 : -1;
}
int gr_write(uint64_t off, uint32_t len, const void* buf, void*) {
    if (!in_target(off, len)) return -1;
    return BlockDev::WriteBytes(g_dev, off, len, buf) ? 0 : -1;
}

// the entry block. the installer always writes EFI/KURONO/KURONO.EFI on the
// ESP (installer.cpp writes it and EFI/BOOT/BOOTX64.EFI together), so only that
// path is chainloaded. it must not fall back to EFI/BOOT/BOOTX64.EFI: on a
// dual-boot disk that file is the other system's GRUB, and chainloading it
// would just re-enter the menu.
const char* kBlock =
    "# BEGIN Kurono OS (added by Kurono; do not edit by hand)\n"
    "menuentry 'Kurono OS' --class kurono {\n"
    "    insmod chain\n"
    "    search --no-floppy --file --set=kroot /EFI/KURONO/KURONO.EFI\n"
    "    if [ -n \"$kroot\" ]; then\n"
    "        chainloader ($kroot)/EFI/KURONO/KURONO.EFI\n"
    "    else\n"
    "        echo \"Kurono OS: EFI/KURONO/KURONO.EFI was not found on any EFI partition\"\n"
    "    fi\n"
    "}\n"
    "# END Kurono OS\n";
const char* kBegin = "# BEGIN Kurono OS (added by Kurono; do not edit by hand)";
const char* kEnd   = "# END Kurono OS";

// find `needle` in [s, s+n); returns the index or -1
int find_sub(const char* s, int n, const char* needle) {
    int m = slen(needle);
    for (int i = 0; i + m <= n; i++) {
        int k = 0;
        while (k < m && s[i + k] == needle[k]) k++;
        if (k == m) return i;
    }
    return -1;
}

int dev_index(const char* name) {
    for (int i = 0; i < BlockDev::Count(); i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (d && seq(d->name, name)) return i;
    }
    return -1;
}

// the installer gives a partition a name ending in its 1-based number; the scan
// reuses that so a test can address a partition the same way the backup does.
int part_no_of(const InstallerPartitionInfo* pi) {
    int k = slen(pi->name), mul = 1, v = 0;
    while (k > 0 && pi->name[k - 1] >= '0' && pi->name[k - 1] <= '9') { v += (pi->name[k - 1] - '0') * mul; mul *= 10; k--; }
    return v ? v : pi->part_index + 1;
}

// refuse anything that is not a clean ext4. byte_off is the partition start.
bool gate_ext4(int dev, uint64_t byte_off, char* why, int cap) {
    uint8_t sb[1024];
    if (!BlockDev::ReadBytes(dev, byte_off + 1024, sizeof(sb), sb)) {
        scpy(why, "could not read the ext4 superblock", cap); return false;
    }
    if (rd16(sb + 0x38) != 0xEF53) { scpy(why, "that partition is not ext4", cap); return false; }
    const uint16_t state = rd16(sb + 0x3A);
    const uint32_t incompat = rd32(sb + 0x60);
    const uint32_t ro_compat = rd32(sb + 0x64);
    const uint32_t last_orphan = rd32(sb + 0xE4);
    if (state & 0x0002) { scpy(why, "the ext4 volume has errors (e2fsck it first)", cap); return false; }
    if (!(state & 0x0001)) { scpy(why, "the ext4 volume was not cleanly unmounted", cap); return false; }
    if (incompat & 0x0004) { scpy(why, "the ext4 volume has a journal to replay", cap); return false; }
    if (ro_compat & 0x00010000) { scpy(why, "the ext4 volume has orphan inodes", cap); return false; }
    if (last_orphan) { scpy(why, "the ext4 volume has orphan inodes", cap); return false; }
    return true;
}

struct Boot {
    bool ok;
    int  dev;
    uint64_t part_off, part_lba, sectors, part_bytes;
    uint32_t ssz;
    char cfgpath[48];
};

// mount read-only and see whether this partition carries a grub.cfg. ext4's
// config_directory is /boot/grub for a root install, /grub for a separate
// /boot partition, and 41_custom sources custom.cfg next to it.
bool has_grub(int dev, uint64_t part_off, char* cfgpath, int cap) {
    (void)dev;   // g_dev/g_lo/g_hi are set by the caller, before the mount
    if (Ext4::MountRo(gr_read, nullptr, part_off) != 0) return false;
    bool ok = false;
    if (Ext4::Exists("/boot/grub/grub.cfg")) { scpy(cfgpath, "/boot/grub/custom.cfg", cap); ok = true; }
    else if (Ext4::Exists("/grub/grub.cfg")) { scpy(cfgpath, "/grub/custom.cfg", cap); ok = true; }
    Ext4::Unmount();
    return ok;
}

Boot find_boot(char* why, int cap) {
    Boot b = {};
    b.dev = -1;
    if (Ext4::IsMounted()) { scpy(why, "an ext4 volume is already mounted", cap); return b; }
    Installer::Rescan();
    for (int i = 0; i < Installer::GetPartitionCount(); i++) {
        InstallerPartitionInfo* pi = Installer::GetPartition(i);
        if (!pi || !pi->present || pi->esp) continue;
        InstallerDiskInfo* di = Installer::GetDisk(pi->disk_index);
        if (!di) continue;
        int dev = dev_index(di->name);
        BlockDevice* bd = dev >= 0 ? BlockDev::Get(dev) : nullptr;
        if (!bd || bd->driver[0] != 'n') continue;          // nvme only
        uint64_t ssz = di->sector_size ? di->sector_size : 512;
        uint64_t off = pi->start_lba * ssz;
        if (!gate_ext4(dev, off, why, cap)) continue;
        g_dev = dev; g_lo = off; g_hi = off + pi->sector_count * ssz;
        char cp[48];
        if (!has_grub(dev, off, cp, sizeof(cp))) continue;
        b.ok = true; b.dev = dev; b.part_off = off; b.part_lba = pi->start_lba;
        b.sectors = pi->sector_count; b.part_bytes = pi->sector_count * ssz; b.ssz = (uint32_t)ssz;
        scpy(b.cfgpath, cp, sizeof(b.cfgpath));
        return b;
    }
    if (!why[0]) scpy(why, "no installed Linux ext4 with a grub.cfg was found", cap);
    return b;
}

// lay out the new file: replace an existing marked block, else append one. Pad
// with newlines if the result is shorter than the old file, so WriteFile (which
// writes from offset 0) cannot leave a stale tail.
bool build_cfg(const char* old, int oldn, char* out, int outmax, int* outn) {
    int n = 0;
    int ob = oldn ? find_sub(old, oldn, kBegin) : -1;
    int oe = -1;
    if (ob >= 0) oe = find_sub(old + ob, oldn - ob, kEnd);
    if (ob >= 0 && oe >= 0) {
        int end = ob + oe + slen(kEnd);
        if (end < oldn && old[end] == '\n') end++;
        if (ob > outmax) return false;
        for (int i = 0; i < ob; i++) out[n++] = old[i];
        for (const char* p = kBlock; *p && n < outmax - 1; p++) out[n++] = *p;
        for (int i = end; i < oldn && n < outmax - 1; i++) out[n++] = old[i];
    } else {
        for (int i = 0; i < oldn && n < outmax - 1; i++) out[n++] = old[i];
        if (n > 0 && out[n - 1] != '\n' && n < outmax - 1) out[n++] = '\n';
        if (n > 0 && n < outmax - 1) out[n++] = '\n';
        for (const char* p = kBlock; *p && n < outmax - 1; p++) out[n++] = *p;
    }
    while (n < oldn && n < outmax - 1) out[n++] = '\n';
    out[n] = 0;
    *outn = n;
    return true;
}

// read + rewrite through lwext4, which maintains the htree directory index and
// the metadata checksums (Kurono's own ext4 driver inserts a linear dirent and
// corrupts an indexed /boot/grub, which is the ordinary Debian layout).
bool write_cfg(const Boot& b, char* why, int cap) {
    uint32_t oldn = 0;
    int rr = LwExt4::ReadFile(gr_read, gr_write, nullptr, b.part_off, b.part_bytes,
                              b.ssz, b.cfgpath, g_in, CFG_IN_MAX - 1, &oldn);
    if (rr < 0) { scpy(why, "could not read custom.cfg", cap); return false; }
    if (rr == 0 && oldn >= (uint32_t)(CFG_IN_MAX - 1)) {
        scpy(why, "custom.cfg is too large to edit safely", cap); return false;
    }
    g_in[oldn] = 0;
    int outn = 0;
    if (!build_cfg(g_in, (int)oldn, g_out, CFG_OUT_MAX, &outn)) { scpy(why, "custom.cfg is too large", cap); return false; }
    if (LwExt4::WriteFile(gr_read, gr_write, nullptr, b.part_off, b.part_bytes,
                          b.ssz, b.cfgpath, g_out, (uint32_t)outn) != 0) {
        scpy(why, "writing custom.cfg failed", cap); return false;
    }
    return true;
}

bool do_write(const Boot& b, char* why, int cap) {
    scpy(why, "", cap);
    if (NVMe::WriteGuardOn()) { scpy(why, "the disk write guard is on; turn it off first", cap); return false; }
    if (OwnLinux::Running()) { scpy(why, "My Linux is running; stop it first", cap); return false; }
    if (Ext4::IsMounted()) { scpy(why, "an ext4 volume is already mounted", cap); return false; }

    // the partition is another system's: lift the never-write slot(s) and the
    // foreign table for exactly this range.
    struct Saved { int slot; uint64_t lo, end; } saved[16];
    int nsaved = 0;
    for (int i = 0; i < 16; i++) {
        uint64_t lo = 0, end = 0;
        if (!NVMe::GetProtectRange(i, &lo, &end) || end == 0) continue;
        if (b.part_lba < end && lo < b.part_lba + b.sectors) {
            NVMe::SetProtectRange(i, 0, 0);
            saved[nsaved].slot = i; saved[nsaved].lo = lo; saved[nsaved].end = end; nsaved++;
        }
    }
    NVMe::SetForeignLift(b.part_lba, b.part_lba + b.sectors);

    g_dev = b.dev; g_lo = b.part_off; g_hi = b.part_off + b.part_bytes;
    bool ok = write_cfg(b, why, cap);
    NVMe::Flush();

    NVMe::SetForeignLift(0, 0);
    for (int i = nsaved - 1; i >= 0; i--) NVMe::SetProtectRange(saved[i].slot, saved[i].lo, saved[i].end);
    return ok;
}

}  // namespace

bool Enabled() { return g_enabled; }
void SetEnabled(bool on) { g_enabled = on; }

int LastResult() { return g_last_result; }
const char* LastWhy() { return g_last_why; }

bool Ready(char* why, int cap) {
    if (cap > 0) why[0] = 0;
    if (!g_enabled) { scpy(why, "off: boot with kurono.grubentry=1 (or turn it on in Settings)", cap); return false; }
    Boot b = find_boot(why, cap);
    return b.ok;
}

bool Write(char* why, int cap) {
    char w[sizeof(g_last_why)]; w[0] = 0;
    bool ok = false;
    if (!g_enabled) {
        scpy(w, "off: boot with kurono.grubentry=1", sizeof(w));
    } else {
        Boot b = find_boot(w, sizeof(w));
        ok = b.ok;
        if (ok) {
            SerialLogger::Log("[grubentry] writing ");
            SerialLogger::Log(b.cfgpath);
            SerialLogger::Log(" on lba="); SerialLogger::LogHex64(b.part_lba);
            SerialLogger::Log("\r\n");
            ok = do_write(b, w, sizeof(w));
            if (ok) SerialLogger::Log("[grubentry] wrote the Kurono entry\r\n");
        }
    }
    g_last_result = ok ? 1 : 0;
    scpy(g_last_why, w, (int)sizeof(g_last_why));
    scpy(why, w, cap);
    return ok;
}

bool WritePartition(const char* dev_name, int part_no, char* why, int cap) {
    if (cap > 0) why[0] = 0;
    Installer::Rescan();
    for (int i = 0; i < Installer::GetPartitionCount(); i++) {
        InstallerPartitionInfo* pi = Installer::GetPartition(i);
        if (!pi || !pi->present) continue;
        InstallerDiskInfo* di = Installer::GetDisk(pi->disk_index);
        if (!di || !seq(di->name, dev_name) || part_no_of(pi) != part_no) continue;
        int dev = dev_index(di->name);
        BlockDevice* bd = dev >= 0 ? BlockDev::Get(dev) : nullptr;
        if (!bd || bd->driver[0] != 'n') { scpy(why, "not an nvme partition", cap); return false; }
        uint64_t ssz = di->sector_size ? di->sector_size : 512;
        Boot b = {};
        b.ok = true; b.dev = dev; b.part_off = pi->start_lba * ssz; b.part_lba = pi->start_lba;
        b.sectors = pi->sector_count; b.part_bytes = pi->sector_count * ssz; b.ssz = (uint32_t)ssz;
        if (!gate_ext4(dev, b.part_off, why, cap)) return false;
        g_dev = dev; g_lo = b.part_off; g_hi = b.part_off + b.part_bytes;
        char cp[48];
        if (!has_grub(dev, b.part_off, cp, sizeof(cp))) { scpy(why, "no grub.cfg on that partition", cap); return false; }
        scpy(b.cfgpath, cp, sizeof(b.cfgpath));
        return do_write(b, why, cap);
    }
    scpy(why, "no such partition", cap);
    return false;
}

// boot test hook
static char g_spec[128];
static bool g_pending = false;

void BootTest(const char* spec) {
    int i = 0;
    for (; spec[i] && i < (int)sizeof(g_spec) - 1; i++) g_spec[i] = spec[i];
    g_spec[i] = 0;
    g_pending = i > 0;
}
bool BootTestPending() { return g_pending; }

[[noreturn]] void BootTestEntry() {
    Scheduler::SleepMs(3000);
    char why[200]; why[0] = 0;
    bool ok;
    if (seq(g_spec, "auto")) {
        ok = Write(why, sizeof(why));
    } else {
        char dev[16]; int n = 0;
        while (g_spec[n] && g_spec[n] != '/' && n < 15) { dev[n] = g_spec[n]; n++; }
        dev[n] = 0;
        int part = 0;
        if (g_spec[n] == '/') { for (const char* p = g_spec + n + 1; *p >= '0' && *p <= '9'; p++) part = part * 10 + (*p - '0'); }
        ok = WritePartition(dev, part, why, sizeof(why));
    }
    SerialLogger::Log(ok ? "[grubentry] ok" : "[grubentry] FAILED: ");
    if (!ok) SerialLogger::Log(why);
    SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace GrubEntry

// end of file.
