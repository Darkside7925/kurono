// see klkl_client.h
#include "klkl_client.h"
#include "kasset.h"
#include "installer.h"
#include "../virt/ownlinux.h"   // mount My Linux: ro while a write guest runs
#include "../drivers/blockdev.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../fs/kvfs.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../proc/scheduler.h"
#include "../shell/shell.h"

namespace lsx {
bool klkl_find_mount(const char* device, char* root, int max);   // linux/klkl_mount.cpp
bool klkl_stop_mount(const char* root);
bool klkl_allow_name(const char* name);
}

extern "C" {
    extern const uint8_t _binary_klkl_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_klkl_elf_end[] __attribute__((weak));
}

namespace {
    constexpr int SERVERS = 8;
    DetachedHandle g_srv[SERVERS];
    bool g_used[SERVERS];

    bool same(const char* a, const char* b) { if (!a || !b) return false; while (*a && *a == *b) { a++; b++; } return *a == *b; }
    void put(char* d, int max, const char* a, const char* b = nullptr, const char* c = nullptr) {
        int n = 0;
        const char* parts[3] = { a, b, c };
        for (const char* s : parts)
            for (; s && *s && n < max - 1; s++) d[n++] = *s;
        d[n] = 0;
    }
    void reap_dead() {
        for (int i = 0; i < SERVERS; i++)
            if (g_used[i] && !Userspace::DetachedAlive(g_srv[i])) { Userspace::ReapDetached(g_srv[i]); g_used[i] = false; }
    }
}

namespace KlklClient {

const char* Probe(int bd, uint64_t off) {
    uint8_t b[16];
    if (BlockDev::ReadBytes(bd, off, 16, b)) {
        const char* oem = (const char*)b + 3;
        auto is = [&](const char* s) { for (int i = 0; i < 8; i++) if (oem[i] != s[i]) return false; return true; };
        if (is("-FVE-FS-")) return "bitlocker";
        if (is("NTFS    ")) return "ntfs3";
        if (is("EXFAT   ")) return "exfat";
        if (b[0] == 'X' && b[1] == 'F' && b[2] == 'S' && b[3] == 'B') return "xfs";
    }
    if (BlockDev::ReadBytes(bd, off + 1024 + 56, 2, b) && b[0] == 0x53 && b[1] == 0xEF) return "ext4";
    if (BlockDev::ReadBytes(bd, off + 0x10040, 8, b) && b[0] == '_' && b[1] == 'B' && b[2] == 'H' && b[3] == 'R') return "btrfs";
    return nullptr;
}

bool MountedRoot(const char* dev, char* root, int max) {
    char path[40];
    put(path, sizeof(path), "/dev/", dev);
    return lsx::klkl_find_mount(path, root, max);
}

bool AllowWrite(const char* dev) { return lsx::klkl_allow_name(dev); }

bool Mount(const char* dev, const char* fs, char* root, int root_max, char* why, int why_max, bool rw) {
    reap_dead();
    if (MountedRoot(dev, root, root_max)) return true;
    if (!KAsset::EnsureVfsFile("/usr/bin/klkl", "KLKL    ELF", _binary_klkl_elf_start, _binary_klkl_elf_end)) {
        put(why, why_max, "the klkl program is missing (no KLKL.ELF on the KURONO partition)");
        return false;
    }
    if (!Userspace::IsReady()) Userspace::Init();
    if (!Userspace::CanSpawnDetached()) { put(why, why_max, "this boot cannot run a program in the background"); return false; }
    int slot = -1;
    for (int i = 0; i < SERVERS; i++) if (!g_used[i]) { slot = i; break; }
    if (slot < 0) { put(why, why_max, "eight volumes are mounted already"); return false; }

    char path[40], err[64];
    put(path, sizeof(path), "/dev/", dev);
    KVFS::Mkdirs("/system/run");
    put(err, sizeof(err), "/system/run/klkl-", dev, ".err");
    KVFS::Unlink(err);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/klkl", "klkl");
    if (!p) { put(why, why_max, "the klkl program could not be loaded"); return false; }
    const char* av_rw[] = { "klkl", "mount", path, "-t", fs, "--rw", nullptr };
    const char* av_ro[] = { "klkl", "mount", path, "-t", fs, "--status", err, nullptr };
    const char* const* av = rw ? av_rw : av_ro;
    const char* ev[] = { "PATH=/usr/bin:/system/bin", "HOME=/root", nullptr };
    g_srv[slot] = DetachedHandle();
    if (Userspace::SpawnDetached(p, av, ev, 0, 0, &g_srv[slot]) < 0) {
        Scheduler::DestroyProcess(p);
        put(why, why_max, "the klkl program could not be started");
        return false;
    }
    g_used[slot] = true;
    const uint64_t end = Timer::GetRealMs64() + 60000;
    while (Timer::GetRealMs64() < end) {
        if (MountedRoot(dev, root, root_max)) { WriteDriveList(); return true; }
        if (!Userspace::DetachedAlive(g_srv[slot])) break;
        KuronoShell::PumpUI();
        Scheduler::SleepMs(20);
    }
    char line[160];
    int n = KVFS::ReadFile(err, line, sizeof(line) - 1);
    if (n < 0) n = 0;
    line[n] = 0;
    for (int i = 0; i < n; i++) if (line[i] == '\n') line[i] = 0;
    put(why, why_max, line[0] ? line : "klkl did not mount it (see the log)");
    reap_dead();
    return false;
}

bool Umount(const char* what) {
    char root[64];
    if (what[0] == '/' && what[1] == 'm') put(root, sizeof(root), what);
    else if (!MountedRoot(what, root, sizeof(root))) return false;
    if (!lsx::klkl_stop_mount(root)) return false;
    const uint64_t end = Timer::GetRealMs64() + 30000;
    while (Timer::GetRealMs64() < end && KVFS::Exists(root)) {
        KuronoShell::PumpUI();
        Scheduler::SleepMs(20);
    }
    reap_dead();
    WriteDriveList();
    return true;
}

bool MountAuto(const char* dev, char* root, int root_max, char* why, int why_max) {
    Installer::Rescan();
    InstallerPartitionInfo* pt = nullptr;
    InstallerDiskInfo* dk = nullptr;
    for (int i = 0; i < Installer::GetPartitionCount() && !pt; i++) {
        InstallerPartitionInfo* q = Installer::GetPartition(i);
        if (q && q->present && q->name[0] && same(q->name, dev)) { pt = q; dk = Installer::GetDisk(q->disk_index); }
    }
    if (!pt || !dk) { put(why, why_max, "no such partition"); return false; }
    int bd = -1;
    for (int k = 0; k < BlockDev::Count(); k++) { BlockDevice* b = BlockDev::Get(k); if (b && same(b->name, dk->name)) { bd = k; break; } }
    if (bd < 0) { put(why, why_max, "the disk is not in the block registry"); return false; }
    const char* fs = Probe(bd, pt->start_lba * (uint64_t)dk->sector_size);
    if (!fs) { put(why, why_max, "unrecognised filesystem"); return false; }
    bool own = OwnLinux::IsChosenLba(pt->start_lba);
    bool rw = false;
    if (own) {
        if (OwnLinux::FilesMayWrite(pt->start_lba, nullptr) && AllowWrite(dev)) rw = true;
    }
    return Mount(dev, fs, root, root_max, why, why_max, rw);
}

void WriteDriveList() {
    static char list[1024];
    int n = 0;
    Installer::Rescan();
    for (int i = 0; i < Installer::GetPartitionCount() && n < (int)sizeof(list) - 160; i++) {
        InstallerPartitionInfo* pt = Installer::GetPartition(i);
        if (!pt || !pt->present || pt->esp) continue;
        InstallerDiskInfo* dk = Installer::GetDisk(pt->disk_index);
        if (!dk) continue;
        int bd = -1;
        for (int k = 0; k < BlockDev::Count(); k++) {
            BlockDevice* b = BlockDev::Get(k);
            const char* x = b ? b->name : "";
            const char* y = dk->name;
            while (*x && *x == *y) { x++; y++; }
            if (b && !*x && !*y) { bd = k; break; }
        }
        if (bd < 0 || pt->size_bytes < (1ull << 30)) continue;   // recovery and msr are small
        const char* fs = Probe(bd, pt->start_lba * (uint64_t)dk->sector_size);
        if (!fs || !(fs[0] == 'n' || fs[0] == 'e')) continue;
        if (fs[0] == 'e' && fs[1] == 'x' && fs[2] == 't') continue;   // linux installs are not offered here
        char root[64];
        if (MountedRoot(pt->name, root, sizeof(root))) continue;   // it is under /mnt already
        const char* p = pt->name;
        while (p[0] && !(p[0] == 'p' && p[1] >= '0' && p[1] <= '9')) p++;
        put(list + n, 160, pt->name, "\t", fs);
        while (list[n]) n++;
        put(list + n, 60, fs[0] == 'n' ? "\tWindows (" : "\texFAT (", p[0] ? p : pt->name, ")\n");
        while (list[n]) n++;
    }
    // My Linux: one click in Files mounts its partition through klkl
    {
        int ci = OwnLinux::Chosen();
        OwnLinux::Found cf;
        if (ci >= 0 && OwnLinux::Get(ci, &cf) && cf.state == OwnLinux::ST_OK && n < (int)sizeof(list) - 100) {
            char dev[24]; put(dev, sizeof(dev), "nvme0n1p");
            { char num[16]; int k = 0, v = cf.partno; if (!v) num[k++] = '0'; while (v) { num[k++] = (char)('0' + v % 10); v /= 10; } for (int i = 0; i < k; i++) { int l = 0; while (dev[l]) l++; dev[l] = num[k - 1 - i]; dev[l + 1] = 0; } }
            char root[64];
            if (!MountedRoot(dev, root, sizeof(root))) {
                put(list + n, 100, dev, "\text4\tMy Linux\n");
                while (list[n]) n++;
            }
        }
    }
    list[n] = 0;
    KVFS::Mkdirs("/system/run");
    KVFS::WriteFile("/system/run/drives", list, (uint32_t)n);
}

}  // namespace KlklClient
// end of file.
