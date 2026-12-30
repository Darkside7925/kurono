// installer_disk.cpp: disk scan, gpt/mbr writing and a small fat32 writer for
// the graphical installer. this file is kernel only; the ring-3 app talks to
// installer_service.cpp over a unix socket.
#include "../drivers/fat_label.h"
#include "installer_disk.h"
#include "hw_trial.h"
#include "../drivers/ahci.h"      // SetEspWindow: the shared ESP lift
#include "../drivers/blockdev.h"
#include "../drivers/disklog.h"   // RefillPack
#include "../drivers/nvme.h"      // SetForeignLift2: the shared ESP lift
#include "../drivers/usb.h"       // SetEspWindow: the shared ESP lift
#include "../drivers/foreign_parts.h"   // SetGptLift: gpt repair lift
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../hal/hal.h"           // EfiSetVariable: the shared ESP's boot entry
#include "../kernel/heap.h"
#include "../kernel/pmm.h"       // PhysToVirt: the module's physical pages
#include "../proc/scheduler.h"   // sched=2: give the big lock and the cpu back between writes
#include "../linux/linux_syscall.h"
#include "../kernel/kcrash.h"    // KBOOT.CFG image for a new install
#include "../fs/persist.h"       // BlockRawStore before the table is written
#include "driver_set.h"            // DRVSET.TAR containers from the setup kernel
#include "kbackup_vol.h"          // the FAT32 writer the shared ESP uses
#include "setup_state.h"          // SETUP.CFG: the first boot continues the setup
#include "linux_get.h"            // CarriedPlan: the ISO's Wi-Fi firmware
#include "../system/kos.h"        // kurono.datafs=kfs|ext4 boot flag
#include "../fs/vol_copy.h"
#include "../fs/datafs.h"          // DataFs::DiskIsQemu: positive QEMU disk identification
#if __has_include("../fs/ext4_mkfs.h")
#include "../fs/ext4_mkfs.h"
#include "../linux/ext4.h"
#define INSTALLER_HAVE_EXT4MKFS 1
#endif
#include "wifi_fw.h"              // WiFiFw::Read: the carried bytes
#if __has_include("lg_fw_table.h")
#include "lg_fw_table.h"          // LG_FW_TAG for the manifest header
#else
#define LG_FW_TAG "unknown"
#endif

extern "C" {
    // the base kernel the setup loader hands over as an MB2 module (defined in
    // kurono_kernel.cpp); 0/0 on every boot that did not pass one.
    extern uint64_t g_kernel_module_phys;
    extern uint64_t g_kernel_module_len;
    extern uint64_t g_wall_module_phys, g_wall_module_len;
    extern uint8_t _binary_kurono_installer_efi_efi_start[] __attribute__((weak));
    extern uint8_t _binary_kurono_installer_efi_efi_end[] __attribute__((weak));
    extern uint8_t _binary_kurono_installer_emergency_efi_start[] __attribute__((weak));
    extern uint8_t _binary_kurono_installer_emergency_efi_end[] __attribute__((weak));
    // the base kernel the installed file-mode loader reads as \KURONO.ELF. the
    // installer kernel carries it once (install_kernel_embed); the embedded
    // loaders carry their own copy, which is why the file-mode build saves ~95 MB.
    extern uint8_t _binary_kurono_installer_kernel_elf_start[] __attribute__((weak));
    extern uint8_t _binary_kurono_installer_kernel_elf_end[] __attribute__((weak));
    // the pack payloads the installer kernel (kurono.elf) links back in; the slim
    // kurono_base.elf it installs reads them as KURONO root files.
    extern const uint8_t _binary_bash_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_bash_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_git_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_git_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_githttp_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_githttp_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_curl_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_curl_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_musl_libc_so_start[] __attribute__((weak));
    extern const uint8_t _binary_musl_libc_so_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_calculator_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_calculator_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_camera_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_camera_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_clock_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_clock_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_texteditor_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_texteditor_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_files_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_files_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_taskmgr_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_taskmgr_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_mediaplayer_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_mediaplayer_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_denji_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_denji_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_terminal_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_terminal_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_settings_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_settings_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kui_installer_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kui_installer_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kld_acpi_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kld_acpi_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_klkl_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_klkl_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_ffmpeg_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_ffmpeg_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_recovery_tools_tar_start[] __attribute__((weak));
    extern const uint8_t _binary_recovery_tools_tar_end[] __attribute__((weak));
    extern const uint8_t _binary_kurono_xkb_start[] __attribute__((weak));
    extern const uint8_t _binary_kurono_xkb_end[] __attribute__((weak));
    extern const uint8_t _binary_kurono_fonts_start[] __attribute__((weak));
    extern const uint8_t _binary_kurono_fonts_end[] __attribute__((weak));
    extern const uint8_t _binary_kurono_emojipak_start[] __attribute__((weak));
    extern const uint8_t _binary_kurono_emojipak_end[] __attribute__((weak));
    extern const uint8_t _binary_kurono_fallbkpak_start[] __attribute__((weak));
    extern const uint8_t _binary_kurono_fallbkpak_end[] __attribute__((weak));
    extern const uint8_t _binary_kurono_notoemoji_start[] __attribute__((weak));
    extern const uint8_t _binary_kurono_notoemoji_end[] __attribute__((weak));
    extern const uint8_t _binary_kurono_nsslibs_start[] __attribute__((weak));
    extern const uint8_t _binary_kurono_nsslibs_end[] __attribute__((weak));
    extern const uint8_t _binary_kurono_icudt_start[] __attribute__((weak));
    extern const uint8_t _binary_kurono_icudt_end[] __attribute__((weak));
    extern const uint8_t _binary_kurono_pixbuf_start[] __attribute__((weak));
    extern const uint8_t _binary_kurono_pixbuf_end[] __attribute__((weak));
    extern const uint8_t _binary_printrt_tar_start[] __attribute__((weak));
    extern const uint8_t _binary_printrt_tar_end[] __attribute__((weak));
    extern const uint8_t _binary_kcastd_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kcastd_elf_end[] __attribute__((weak));
    extern const uint8_t _binary_kpw_so_start[] __attribute__((weak));
    extern const uint8_t _binary_kpw_so_end[] __attribute__((weak));
    extern const uint8_t _binary_ffavc_so_start[] __attribute__((weak));
    extern const uint8_t _binary_ffavc_so_end[] __attribute__((weak));
    extern const uint8_t _binary_ffavu_so_start[] __attribute__((weak));
    extern const uint8_t _binary_ffavu_so_end[] __attribute__((weak));
    extern const uint8_t _binary_fault_BEND_start[] __attribute__((weak));      // the places of the fault screen
    extern const uint8_t _binary_fault_BEND_end[] __attribute__((weak));
    extern const uint8_t _binary_fault_DOOR_start[] __attribute__((weak));
    extern const uint8_t _binary_fault_DOOR_end[] __attribute__((weak));
    extern const uint8_t _binary_fault_SHELTER_start[] __attribute__((weak));
    extern const uint8_t _binary_fault_SHELTER_end[] __attribute__((weak));
    extern const uint8_t _binary_fault_POOL_start[] __attribute__((weak));
    extern const uint8_t _binary_fault_POOL_end[] __attribute__((weak));
}

// the setup's two clips (installer kernel only): copied to the new KURONO
// root so the installed system's first-boot setup plays them too
extern "C" {
extern const uint8_t _binary_setup_g2560x1600_kvd_start[] __attribute__((weak));
extern const uint8_t _binary_setup_g2560x1600_kvd_end[] __attribute__((weak));
extern const uint8_t _binary_setup_b2560x1600_kvd_start[] __attribute__((weak));
extern const uint8_t _binary_setup_b2560x1600_kvd_end[] __attribute__((weak));
}

// the base kernel bytes for \KURONO.ELF. the setup loader passes it as an MB2 module,
// so the installer links no second copy and the ISO carries it once. an embedded build passes no
// module and uses the linked copy.
const uint8_t* installer_kernel_payload(uint32_t* len) {
    if (len) *len = 0;
    if (g_kernel_module_len > 0 && g_kernel_module_len <= 0xFFFFFFFFull) {
        const uint8_t* p = (const uint8_t*)PMM::PhysToVirt(g_kernel_module_phys);
        if (len) *len = (uint32_t)g_kernel_module_len;
        return p;
    }
    const uint8_t* a = _binary_kurono_installer_kernel_elf_start;
    const uint8_t* b = _binary_kurono_installer_kernel_elf_end;
    if (!a || !b || b <= a || (uint64_t)(b - a) > 0xFFFFFFFFull) return nullptr;
    if (len) *len = (uint32_t)(b - a);
    return a;
}

namespace {

const uint64_t MIB = 1024ull * 1024ull;
const uint32_t MAX_GPT_ENTRIES = 128;
const uint64_t MIN_PART_BYTES = 300ull * MIB;
const uint64_t MAX_PART_BYTES = 4096ull * MIB;
const uint64_t LOG_BYTES = 16ull * MIB;
const uint64_t KFS_MAX = 3072ull * MIB;
// KURONO-DATA: the ext4 data volume's minimum size
const uint64_t DATA_MIN_BYTES = 64ull * MIB;
const char DATA_NAME[] = "KURONO-DATA";
// the layout page's choice of KURONO-DATA size (SetDataSize); 0 = all remaining
uint64_t g_want_data_bytes = 0;
// the KURONO-DATA entry's unique guid write_gpt chose, for DATAFS.CFG
uint8_t  g_data_guid[16];
bool     g_data_guid_ok = false;
// FAT32 with the 4 KiB clusters fat_format picks: 2^28 - 12 clusters at most, so just under 1 TiB;
// a partition past that cannot be one fat32 volume
const uint64_t FAT32_MAX_BYTES = 1000ull * 1024ull * MIB;
// the layout page's choice (SetPartChoice)
uint64_t g_want_gap = 0;
uint64_t g_want_part_bytes = 0;
// the partition must hold the EFI loader twice (KURONO.EFI and BOOTX64.EFI),
// the emergency loader, the log and the kfs. the exact payload sizes are
// known, so the reserve is computed below rather than guessed.
const uint64_t FAT_OVERHEAD = 32ull * MIB;
// the setup's linux disk (system/linux_get.cpp): a zero filled contiguous
// ALPINE.IMG / DEBIAN.IMG made with the volume, so the guest image is one run
// of clusters even on a partition that later fills up, plus LXSETUP.CFG with
// the choice. the partition grows by its size. none by default (the kui
// installer never sets it).
char     g_guest_file[16] = "";
char     g_guest_distro[16] = "";
uint64_t g_guest_bytes = 0;
const uint64_t GUEST_SLACK = 64ull * MIB;
uint64_t max_part_bytes() { return MAX_PART_BYTES + (g_guest_bytes ? g_guest_bytes + GUEST_SLACK : 0); }
// the setup's hand-off (system/setup_state.h): the job writes SETUP.CFG,
// 4 KiB, "state=pending", and the installed system's first boot finishes the
// setup and rewrites it in place. off: no file (the kui installer).
bool g_setup_want = false;
bool g_setup_fw = false;
// the guest on its own partition instead (InstallerDisk::SetGuestPartition): asked
// size, the distro, and the guid the gpt writer gave the new entry
char     g_lxp_distro[16] = "";
uint64_t g_lxp_bytes = 0;
uint8_t  g_lxp_guid[16];
bool     g_lxp_guid_ok = false;
// a reinstall formats the volume that says where the installed linux is: its LXSETUP.CFG,
// read before, when it names a partition of its own
char     g_old_lx[512];
uint32_t g_old_lx_len = 0;
// the shared ESP: where the boot files go and whether a UEFI
// boot entry is made. g_boot_target 0 = only the KURONO partition (today's
// behaviour), 1 = also \EFI\KURONO\ on an existing ESP. g_boot_esp_start is the
// ESP the setup chose; 0 = the first, the default when only one has room.
uint32_t g_boot_target = KIN_BOOT_OWN;
uint32_t g_boot_entry = 1;
// the "Kurono OS" line in the firmware boot menu: 0 not tried, 1 made and read
// back, 2 the firmware refused it.
int      g_entry_state = 0;
uint32_t g_entry_num = 0xFFFFFFFFu;
bool     g_entry_refuse = false;   // kurono.setup.nobootentry=1 (test)
uint64_t g_boot_esp_start = 0;
// the KURONO entry's unique guid write_gpt chose, for the shared loader's slot
uint8_t  g_kurono_guid[16];
bool     g_kurono_guid_ok = false;
// what the last plan found about the ESPs, so SetBootTarget can refuse a
// partition the caller did not see (Plan writes it, Install reads it).
struct EspSeen { uint64_t start; uint64_t bytes; uint64_t free_bytes; };
EspSeen g_esp_seen[KIN_MAX_PARTS];
int     g_esp_seen_n = 0;
bool    g_esp_scanned = false;
// the ESP the shared write handed to the disk driver's narrow lift: cleared by
// the lift's destructor when the write ends, so the range is never left open.
// (declared here, defined after the string helpers below)
struct EspLift {
    int      dev = -1;
    uint64_t lo = 0, end = 0;
    EspLift() {}
    explicit EspLift(int d) { dev = d; }
    void arm(uint64_t l, uint64_t e);
    void disarm();
    ~EspLift() { disarm(); }
};
const uint64_t LXP_MIN_BYTES = 4096ull * 1024ull * 1024ull;
const char LXP_NAME[] = "KURONO-LINUX";
const uint32_t FAT_EOC = 0x0FFFFFFFu;
const uint32_t FAT_FREE = 0;

#pragma pack(push, 1)
struct GptHdr {
    char     sig[8];
    uint32_t rev;
    uint32_t hsize;
    uint32_t hcrc;
    uint32_t reserved;
    uint64_t cur_lba;
    uint64_t backup_lba;
    uint64_t first_usable;
    uint64_t last_usable;
    uint8_t  disk_guid[16];
    uint64_t entries_lba;
    uint32_t nentries;
    uint32_t esize;
    uint32_t entries_crc;
};

struct GptEnt {
    uint8_t  type[16];
    uint8_t  unique[16];
    uint64_t first;
    uint64_t last;
    uint64_t attrs;
    uint16_t name[36];
};

struct MbrEnt {
    uint8_t  status;
    uint8_t  chs_first[3];
    uint8_t  type;
    uint8_t  chs_last[3];
    uint32_t first_lba;
    uint32_t sectors;
};
#pragma pack(pop)

const uint8_t GUID_ESP[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
};
const uint8_t GUID_LINUX_FS[16] = {
    0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
    0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4
};
const uint8_t GUID_BASIC_DATA[16] = {
    0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7
};

// type guids of other operating systems (mixed-endian on-disk byte order), used
// only to recognise what is already on a disk so it is never touched by
// accident.
const uint8_t GUID_MS_RESERVED[16] = {
    0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D,
    0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE
};
const uint8_t GUID_WIN_RE[16] = {
    0xA4, 0xBB, 0x94, 0xDE, 0xD1, 0x06, 0x40, 0x4D,
    0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC
};
const uint8_t GUID_LINUX_SWAP[16] = {
    0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43,
    0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F
};
const uint8_t GUID_LINUX_LVM[16] = {
    0x79, 0xD3, 0xD6, 0xE6, 0x07, 0xF5, 0xC2, 0x44,
    0xA2, 0x3C, 0x23, 0x8F, 0x2A, 0x3D, 0xF9, 0x28
};
const uint8_t GUID_LINUX_ROOT[16] = {
    0xE3, 0xBC, 0x68, 0x4F, 0xCD, 0xE8, 0xB1, 0x4D,
    0x96, 0xE7, 0xFB, 0xCA, 0xF9, 0x84, 0xB7, 0x09
};
const uint8_t GUID_LINUX_HOME[16] = {
    0xE1, 0xC7, 0x3A, 0x93, 0xB4, 0x2E, 0x13, 0x4F,
    0xB8, 0x44, 0x0E, 0x14, 0xE2, 0xAE, 0xF9, 0x15
};
const uint8_t GUID_LINUX_LUKS[16] = {
    0xCB, 0x7C, 0x7D, 0xCA, 0xED, 0x63, 0x53, 0x4C,
    0x86, 0x1C, 0x17, 0x42, 0x53, 0x60, 0x59, 0xCC
};
const uint8_t GUID_APPLE_HFS[16] = {
    0x00, 0x53, 0x46, 0x48, 0x00, 0x00, 0xAA, 0x11,
    0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xC3
};
const uint8_t GUID_APPLE_APFS[16] = {
    0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
    0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xC3
};

struct PartX {
    KinPart p;
    uint8_t type_guid[16];
    uint8_t unique[16];   // the gpt entry's unique guid (zero on mbr)
    uint32_t gpt_index;   // 1-based gpt entry number (the boot entry's partition number)
};

struct DiskX {
    int      dev;
    char     name[16];
    char     driver[16];
    char     model[64];
    uint64_t total_lba;
    uint32_t ssz;
    uint64_t bytes;
    bool     removable;
    uint32_t scheme;
    bool     gpt_ok;
    bool     protective;
    GptHdr   gpt;
    uint8_t  disk_guid[16];
    int      nparts;
    PartX    parts[KIN_MAX_PARTS];
    int      kurono_count;
    bool     has_other;
    uint32_t os_mask;      // KinOsMask bits found by scan_disk
    bool     stale_backup; // the backup gpt is ahead: an install of ours stopped between the two
};

int s_len(const char* s) { int n = 0; if (s) while (s[n]) n++; return n; }

void s_cpy(char* d, const char* s, int mx) {
    if (!d || mx < 1) return;
    int i = 0;
    if (s) while (s[i] && i < mx - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

void s_cat(char* d, const char* s, int mx) {
    if (!d || mx < 1) return;
    int n = s_len(d);
    int i = 0;
    if (s) while (s[i] && n < mx - 1) d[n++] = s[i++];
    d[n] = 0;
}

// append a decimal number to d (bounded).
void s_num(char* d, uint64_t v, int mx) {
    char tmp[24]; int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v && n < (int)sizeof(tmp)) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    // track the end locally: writing a digit over the terminator and re-reading
    // s_len(d) would scan into uninitialized bytes (the manifest size field was
    // garbage). terminate once, after the loop.
    int at = s_len(d);
    while (n > 0 && at < mx - 1) d[at++] = tmp[--n];
    d[at] = 0;
}

bool s_eq(const char* a, const char* b) {
    if (!a || !b) return false;
    int i = 0;
    while (a[i] && b[i]) { if (a[i] != b[i]) return false; i++; }
    return a[i] == 0 && b[i] == 0;
}

bool mem_eq(const void* a, const void* b, int n) {
    const uint8_t* pa = (const uint8_t*)a;
    const uint8_t* pb = (const uint8_t*)b;
    for (int i = 0; i < n; i++) if (pa[i] != pb[i]) return false;
    return true;
}

// whole-token match on the boot cmdline (kurono.datafs=kfs|ext4)
bool cmd_token(const char* cmdline, const char* token) {
    if (!cmdline || !token || !token[0]) return false;
    int tl = s_len(token);
    for (const char* p = cmdline; *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char* st = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if (p - st == tl) {
            bool same = true;
            for (int i = 0; i < tl; i++) if (st[i] != token[i]) { same = false; break; }
            if (same) return true;
        }
    }
    return false;
}

bool guid_zero(const uint8_t* g) {
    for (int i = 0; i < 16; i++) if (g[i]) return false;
    return true;
}

// the shared ESP's narrow lift (see EspLift above): one range on one disk, open
// for exactly the write and closed again by the destructor. nvme has its second
// foreign lift, sata and usb their own one-slot window.
void EspLift::arm(uint64_t l, uint64_t e) {
    lo = l; end = e;
    BlockDevice* bd = BlockDev::Get(dev);
    if (!bd) { end = 0; lo = 0; return; }
    if (s_eq(bd->driver, "nvme")) NVMe::SetForeignLift2(lo, end);
    else if (s_eq(bd->driver, "ahci")) Ahci::SetEspWindow((int)(intptr_t)bd->ctx, lo, end);
    else if (s_eq(bd->driver, "usb")) USB::SetEspWindow((int)(intptr_t)bd->ctx, lo, end);
    else { end = 0; lo = 0; }
}
void EspLift::disarm() {
    if (!end) return;
    BlockDevice* bd = BlockDev::Get(dev);
    if (bd && s_eq(bd->driver, "nvme")) NVMe::SetForeignLift2(0, 0);
    else if (bd && s_eq(bd->driver, "ahci")) Ahci::SetEspWindow((int)(intptr_t)bd->ctx, 0, 0);
    else if (bd && s_eq(bd->driver, "usb")) USB::SetEspWindow((int)(intptr_t)bd->ctx, 0, 0);
    lo = end = 0;
}

uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
uint64_t rd64(const uint8_t* p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
void wr16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
void wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
void wr64(uint8_t* p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

uint32_t crc32(const uint8_t* p, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
    }
    return ~c;
}

// raw-write guard helpers, defined below
void ext_arm(int dev);
void ext_disarm();
bool ext_add(uint32_t ssz, uint64_t first_lba, uint64_t last_lba);
bool ext_clear_of_parts(const DiskX* d, bool allow_kurono);
bool disk_write(int dev, uint64_t off, uint32_t len, const void* buf);

// install marker: sector 12 of KURONO's reserved area (FAT32 never uses it). It says an
// install into this partition was started and which partition guid it belongs to.
static const char kMarkerMagic[] = "KURONO-INSTALL-1";
static const uint64_t kMarkerSector = 12;
// `fmt`: that install formats KURONO-DATA too, so what is in there after a cut was never the
// user's. without it the partition is kept by the next one.
static void marker_make(uint8_t* sec, uint32_t ssz, const uint8_t guid[16], bool fmt) {
    memset(sec, 0, ssz);
    memcpy(sec, kMarkerMagic, 16);
    memcpy(sec + 16, guid, 16);
    wr32(sec + 32, crc32(sec, 32));
    if (fmt) { wr32(sec + 36, 1); wr32(sec + 40, crc32(sec, 40)); }
}
static bool marker_is_right(const uint8_t* sec, uint32_t ssz, const uint8_t guid[16]) {
    if (ssz < 44) return false;
    if (memcmp(sec, kMarkerMagic, 16) != 0) return false;
    if (memcmp(sec + 16, guid, 16) != 0) return false;
    if (rd32(sec + 32) != crc32(sec, 32)) return false;
    if (rd32(sec + 36) && (rd32(sec + 36) != 1 || ssz < 44 || rd32(sec + 40) != crc32(sec, 40))) return false;
    for (uint32_t i = rd32(sec + 36) ? 44 : 36; i < ssz; i++) if (sec[i]) return false;
    return true;
}
static bool kurono_marker_valid(int dev, uint32_t ssz, uint64_t start_lba, const uint8_t guid[16], bool* fmt = nullptr) {
    if (ssz < 36 || ssz > 4096) return false;
    uint8_t* sec = (uint8_t*)KernelHeap::Alloc(ssz);
    if (!sec) return false;
    bool ok = BlockDev::Read(dev, start_lba + kMarkerSector, 1, sec) &&
              marker_is_right(sec, ssz, guid);
    if (fmt) *fmt = ok && rd32(sec + 36) == 1;
    KernelHeap::Free(sec);
    return ok;
}
static bool g_usb_flush_logged = false;
bool disk_flush(const DiskX* d) {
    if (!d) return false;
    BlockDevice* bd = BlockDev::Get(d->dev);
    bool usb = bd && s_eq(bd->driver, "usb");
    if (BlockDev::Flush(d->dev)) return true;
    if (usb) {
        if (!g_usb_flush_logged) {
            SerialLogger::Log("[installer] this usb disk refused the flush; continuing\r\n");
            g_usb_flush_logged = true;
        }
        return true;
    }
    return false;
}
static bool install_marker_write(const DiskX* d, uint64_t start_lba, const uint8_t guid[16],
                                 bool allow_kurono, bool fmt, char* why, int cap) {
    uint32_t ssz = d->ssz;
    uint64_t lba = start_lba + kMarkerSector;
    uint8_t* sec = (uint8_t*)KernelHeap::Alloc(ssz);
    uint8_t* chk = (uint8_t*)KernelHeap::Alloc(ssz);
    if (!sec || !chk) {
        if (sec) KernelHeap::Free(sec);
        if (chk) KernelHeap::Free(chk);
        s_cpy(why, "out of memory writing the install marker", cap);
        return false;
    }
    marker_make(sec, ssz, guid, fmt);
    ext_arm(d->dev);
    bool allowed = lba >= start_lba && lba < d->total_lba &&
                   ext_add(ssz, lba, lba) && ext_clear_of_parts(d, allow_kurono);
    bool w = allowed && disk_write(d->dev, lba * (uint64_t)ssz, ssz, sec);
    bool fl = w && disk_flush(d);
    bool rd = fl && BlockDev::Read(d->dev, lba, 1, chk) && memcmp(chk, sec, ssz) == 0;
    ext_disarm();
    KernelHeap::Free(sec);
    KernelHeap::Free(chk);
    if (!w) s_cpy(why, allowed ? "writing the install marker failed (disk write guard?)"
                               : "the install marker area overlaps a partition", cap);
    else if (!fl) s_cpy(why, "flushing the install marker failed", cap);
    else if (!rd) s_cpy(why, "the install marker did not read back equal", cap);
    return w && fl && rd;
}
static bool install_marker_clear(const DiskX* d, uint64_t start_lba, char* why, int cap) {
    uint32_t ssz = d->ssz;
    uint64_t lba = start_lba + kMarkerSector;
    uint8_t* sec = (uint8_t*)KernelHeap::Alloc(ssz);
    uint8_t* chk = (uint8_t*)KernelHeap::Alloc(ssz);
    if (!sec || !chk) {
        if (sec) KernelHeap::Free(sec);
        if (chk) KernelHeap::Free(chk);
        s_cpy(why, "out of memory clearing the install marker", cap);
        return false;
    }
    memset(sec, 0, ssz);
    ext_arm(d->dev);
    bool allowed = lba >= start_lba && lba < d->total_lba &&
                   ext_add(ssz, lba, lba) && ext_clear_of_parts(d, true);
    bool w = allowed && disk_write(d->dev, lba * (uint64_t)ssz, ssz, sec);
    bool fl = w && disk_flush(d);
    bool rd = fl && BlockDev::Read(d->dev, lba, 1, chk) && memcmp(chk, sec, ssz) == 0;
    ext_disarm();
    KernelHeap::Free(sec);
    KernelHeap::Free(chk);
    if (!w) s_cpy(why, "clearing the install marker failed (disk write guard?)", cap);
    else if (!fl) s_cpy(why, "flushing the cleared install marker failed", cap);
    else if (!rd) s_cpy(why, "the cleared install marker did not read back zero", cap);
    return w && fl && rd;
}

uint64_t g_guid_ctr = 0;
uint64_t mix64(uint64_t z) {   // splitmix64's finaliser
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
void make_guid(uint8_t g[16]) {
    // the tsc goes into both halves of a guid, each through its own mix, so the second
    // half differs from one install to the next.
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t tsc = ((uint64_t)hi << 32) | lo;
    uint64_t c = ++g_guid_ctr;
    uint64_t a = mix64(Timer::GetRealMs64() ^ tsc ^ (0x9E3779B97F4A7C15ull * c));
    uint64_t b = mix64(tsc * 0xD1B54A32D192ED03ull ^ a ^ (c << 32));
    wr64(g, a);
    wr64(g + 8, b);
    // rfc 4122 version 4: the third field is little endian on disk, so its top nibble is
    // the high nibble of byte 7.
    g[7] = (uint8_t)((g[7] & 0x0F) | 0x40);
    g[8] = (uint8_t)((g[8] & 0x3F) | 0x80);
}

uint64_t align_up(uint64_t v, uint64_t a) { return a ? ((v + a - 1) / a) * a : v; }

// a gpt guid as text, the form lsblk -o PARTUUID and drivers/disklog.cpp use:
// the first three fields little endian, the rest as stored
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

void part_sep(char* name, int cap) {
    int n = s_len(name);
    if (n > 0 && n < cap - 1 && name[n - 1] >= '0' && name[n - 1] <= '9') {
        name[n++] = 'p';
        name[n] = 0;
    }
}

void base_name(const DiskX* d, int idx, char* out, int mx) {
    s_cpy(out, d->name, mx);
    part_sep(out, mx);
    char num[8];
    int n = 0;
    int v = idx;
    if (v == 0) num[n++] = '0';
    char rev[8];
    int rn = 0;
    while (v) { rev[rn++] = (char)('0' + (v % 10)); v /= 10; }
    while (rn) num[n++] = rev[--rn];
    num[n] = 0;
    s_cat(out, num, mx);
}

void utf16_name(const uint16_t* in, int n, char* out, int mx) {
    int p = 0;
    if (!out || mx < 1) return;
    for (int i = 0; i < n && p < mx - 1; i++) {
        uint16_t c = in[i];
        if (c == 0) break;
        out[p++] = (c < 128) ? (char)c : '?';
    }
    out[p] = 0;
}

void utf16_set(uint16_t* out, int n, const char* s) {
    int i = 0;
    for (; i < n && s && s[i]; i++) out[i] = (uint16_t)(uint8_t)s[i];
    for (; i < n; i++) out[i] = 0;
}

// block helpers

// the single choke point for every raw write the installer makes. nothing may
// write until an install armed a list of allowed byte extents for exactly one
// disk; a write that is not fully inside one of them is refused and logged.
// the extents are the gpt areas and the new KURONO partition, never an existing
// partition.
struct WrExt { uint64_t lo, hi; };   // byte offsets, hi exclusive
WrExt g_ext[8];
int   g_next = 0;
int   g_ext_dev = -1;
uint32_t g_ext_refused = 0;

void ext_disarm() { g_next = 0; g_ext_dev = -1; }

void ext_arm(int dev) { g_next = 0; g_ext_dev = dev; }

// the optional recovery partition of a FRESH whole-disk install: about 1 GiB
// at the end of the usable area, FAT32 labelled KRECOVERY, GPT basic data with
// attributes required (bit 0) + hidden (bit 62) like the Windows RE partition,
// holding \RECOVERY\KURONO.EFI + KRECOVERY.TAG. Plan fills the range, only
// when the disk is empty and big enough; existing tables are never touched.
bool     g_rec_on = true;
uint64_t g_rec_start = 0, g_rec_last = 0;
const uint64_t REC_BYTES = 1024ull * 1024 * 1024;
const uint64_t REC_MIN_DISK = 4ull * 1024 * 1024 * 1024;

struct ExtGuard {
    ~ExtGuard() { ext_disarm(); }
};

bool ext_add(uint32_t ssz, uint64_t first_lba, uint64_t last_lba) {
    if (g_next >= 8 || last_lba < first_lba) return false;
    g_ext[g_next].lo = first_lba * (uint64_t)ssz;
    g_ext[g_next].hi = (last_lba + 1) * (uint64_t)ssz;
    g_next++;
    return true;
}

// an allowed extent must not touch any partition that already exists, except
// the mbr sector which is not a partition.
bool ext_clear_of_parts(const DiskX* d, bool allow_kurono = false) {
    for (int e = 0; e < g_next; e++) {
        for (int i = 0; i < d->nparts; i++) {
            // the partitions being formatted again (a reinstall)
            if (allow_kurono && (d->parts[i].p.flags & (KIN_PART_KURONO | KIN_PART_DATA))) continue;
            uint64_t plo = d->parts[i].p.start_lba * (uint64_t)d->ssz;
            uint64_t phi = (d->parts[i].p.last_lba + 1) * (uint64_t)d->ssz;
            if (g_ext[e].lo < phi && plo < g_ext[e].hi) return false;
        }
        if (g_ext[e].hi > d->bytes) return false;
    }
    return true;
}

bool g_kls_drop = true;   // kurono.installer.bg=0 turns it off
bool g_gpt_repair_on = true;   // kurono.gptrepair=0 hides it

bool disk_write(int dev, uint64_t off, uint32_t len, const void* buf) {
    uint64_t end = off + len;
    bool ok = (dev == g_ext_dev) && end > off;
    if (ok) {
        ok = false;
        for (int i = 0; i < g_next; i++) {
            if (off >= g_ext[i].lo && end <= g_ext[i].hi) { ok = true; break; }
        }
    }
    if (!ok) {
        if (g_ext_refused++ < 8) {
            SerialLogger::Log("[installer] REFUSED raw write outside the target extent off=");
            SerialLogger::LogHex64(off);
            SerialLogger::Log(" len=");
            SerialLogger::LogDec((int)len);
            SerialLogger::Log("\r\n");
        }
        return false;
    }
    // under sched=2 the installer job runs on a kernel process. zero filling KURONO.KFS would hold kls
    // for the whole install and freeze the gui, so kls is released around the writes. nvme serializes
    // its own queues, so that is safe there. ahci and usb keep kls held across their writes.
    // kurono.installer.bg=0 holds kls across the writes.
    BlockDevice* bd = BlockDev::Get(dev);
    if (g_kls_drop && bd && s_eq(bd->driver, "nvme") && Scheduler::SchedV2() && LinuxSyscall::KlsHeldHere()) {
        int depth = LinuxSyscall::KlsDropAll();
        bool wr = BlockDev::WriteBytes(dev, off, len, buf);
        Scheduler::CondResched();
        LinuxSyscall::KlsRestore(depth);
        return wr;
    }
    bool wr = BlockDev::WriteBytes(dev, off, len, buf);
    if (!LinuxSyscall::KlsHeldHere() && Scheduler::SchedV2()) Scheduler::CondResched();
    return wr;
}

// kls released for a loop of nvme writes that touches nothing but the job's own
// state, the progress spinlock and the nvme queues (which lock themselves).
// no-op for other drivers, outside sched=2, or with kurono.installer.bg=0.
struct IoRelax {
    int depth = 0;
    explicit IoRelax(int dev) {
        BlockDevice* bd = BlockDev::Get(dev);
        if (g_kls_drop && bd && s_eq(bd->driver, "nvme") && Scheduler::SchedV2() && LinuxSyscall::KlsHeldHere())
            depth = LinuxSyscall::KlsDropAll();
    }
    ~IoRelax() { if (depth) LinuxSyscall::KlsRestore(depth); }
};

const char* fs_name_for(const uint8_t* boot) {
    if (boot[3] == 'N' && boot[4] == 'T' && boot[5] == 'F' && boot[6] == 'S') return "ntfs";
    if ((boot[82] == 'F' && boot[83] == 'A' && boot[84] == 'T' && boot[85] == '3' && boot[86] == '2') ||
        (boot[54] == 'F' && boot[55] == 'A' && boot[56] == 'T' && boot[57] == '3' && boot[58] == '2'))
        return "fat32";
    if (boot[1024 + 56] == 0x53 && boot[1024 + 57] == 0xEF) return "ext4";
    return "unknown";
}

void fs_label(const uint8_t* boot, const char* fs, char* out, int mx) {
    out[0] = 0;
    if (!fs) return;
    if (s_eq(fs, "fat32")) {
        char v[12];
        for (int i = 0; i < 11; i++) v[i] = (char)boot[71 + i];
        v[11] = 0;
        int n = 11;
        while (n > 0 && (v[n - 1] == ' ' || v[n - 1] == 0)) { v[n - 1] = 0; n--; }
        s_cpy(out, v, mx);
    } else if (s_eq(fs, "ext4")) {
        char v[17];
        for (int i = 0; i < 16; i++) v[i] = (char)boot[1024 + 120 + i];
        v[16] = 0;
        s_cpy(out, v, mx);
    }
}

const char* type_name(const uint8_t* guid) {
    if (mem_eq(guid, GUID_ESP, 16)) return "EFI System";
    if (mem_eq(guid, GUID_LINUX_FS, 16)) return "Linux filesystem";
    if (mem_eq(guid, GUID_BASIC_DATA, 16)) return "Basic data";
    return "GPT partition";
}

// fill one partition row from its boot sector. only the first 4k are read.
void detect_part_fs(int dev, uint32_t ssz, uint64_t start_lba, uint64_t sectors,
                    uint8_t* boot, KinPart* p) {
    s_cpy(p->fstype, "unknown", sizeof(p->fstype));
    p->label[0] = 0;
    if (sectors == 0) return;
    uint32_t want = ssz * 2;
    if (want < 2048) want = 2048;
    if (want > 8192) want = 8192;
    uint32_t cnt = want / ssz;
    if (cnt == 0) cnt = 1;
    if (cnt > sectors) cnt = (uint32_t)sectors;
    memset(boot, 0, 8192);
    if (!BlockDev::Read(dev, start_lba, cnt, boot)) return;
    const char* fs = fs_name_for(boot);
    s_cpy(p->fstype, fs, sizeof(p->fstype));
    fs_label(boot, fs, p->label, sizeof(p->label));
    if (s_eq(fs, "fat32")) {   // windows keeps the label in the root directory only
        char root[12];
        if (Fat32RootLabel(dev, start_lba, ssz, root)) s_cpy(p->label, root, sizeof(p->label));
        else if (s_eq(p->label, "NO NAME")) p->label[0] = 0;
    }
}

bool name_is_kurono(const char* n) { return n && s_eq(n, "KURONO"); }
bool name_is_data(const char* n) { return n && s_eq(n, DATA_NAME); }
// datafs mode: kurono.datafs=kfs selects the kfs path, and =ext4 forces the ext4
// path. with no flag, ext4 is used only when DataFs::DiskIsQemu identifies the
// target disk as a QEMU disk. that is the disk safety rule for this phase.
bool disk_is_qemu(const DiskX* d) {
    if (!d) return false;
    return DataFs::DiskIsQemu(d->dev);
}
bool g_reinst_ok = false, g_reinst_want = false;   // AllowReinstall, SetReinstall
bool installer_datafs(const DiskX* d) {
    (void)d;
    return !cmd_token(Kos::Cmdline(), "kurono.datafs=kfs");   // the same on every disk
}

// other operating system detection
// read only. looks for what is already on a disk so the installer can say so
// and refuse to rewrite it without a second confirmation.

// true when the fat32 volume at start_lba has \EFI\Microsoft in its root. only
// the first cluster of each directory is read, which is where it always is on
// a windows esp.
bool esp_find_dir(int dev, uint32_t ssz, uint64_t data_lba, uint32_t spc, uint32_t cluster,
                  const char* prefix, uint32_t* next) {
    uint32_t bytes = spc * ssz;
    if (spc == 0 || bytes == 0 || bytes > 65536 || cluster < 2) return false;
    uint8_t* buf = (uint8_t*)KernelHeap::Alloc(bytes);
    if (!buf) return false;
    bool found = false;
    if (BlockDev::Read(dev, data_lba + (uint64_t)(cluster - 2) * spc, spc, buf)) {
        int pl = s_len(prefix);
        for (uint32_t o = 0; o + 32 <= bytes; o += 32) {
            const uint8_t* e = buf + o;
            if (e[0] == 0) break;
            if (e[0] == 0xE5 || e[11] == 0x0F || !(e[11] & 0x10)) continue;
            bool m = true;
            for (int i = 0; i < pl; i++) if (e[i] != (uint8_t)prefix[i]) { m = false; break; }
            if (!m) continue;
            if (next) *next = ((uint32_t)(e[20] | (e[21] << 8)) << 16) | (uint32_t)(e[26] | (e[27] << 8));
            found = true;
            break;
        }
    }
    KernelHeap::Free(buf);
    return found;
}

bool esp_has_microsoft(int dev, uint32_t ssz, uint64_t start_lba, const uint8_t* boot) {
    if (!(boot[82] == 'F' && boot[83] == 'A' && boot[84] == 'T' && boot[85] == '3' && boot[86] == '2'))
        return false;
    uint32_t bps = (uint32_t)boot[11] | ((uint32_t)boot[12] << 8);
    if (bps != ssz) return false;
    uint32_t spc = boot[13];
    uint32_t rsv = (uint32_t)boot[14] | ((uint32_t)boot[15] << 8);
    uint32_t nf = boot[16];
    uint32_t fsz = rd32(boot + 36);
    uint32_t root = rd32(boot + 44);
    uint64_t data_lba = start_lba + rsv + (uint64_t)nf * fsz;
    uint32_t efi = 0;
    if (!esp_find_dir(dev, ssz, data_lba, spc, root, "EFI", &efi)) return false;
    return esp_find_dir(dev, ssz, data_lba, spc, efi, "MICROS", nullptr);
}

bool sig_at(const uint8_t* b, int off, const char* s8) {
    for (int i = 0; s8[i]; i++) if (b[off + i] != (uint8_t)s8[i]) return false;
    return true;
}

// classify one existing (not KURONO) partition. boot holds its first sectors,
// already read by detect_part_fs.
uint32_t classify_part(int dev, uint32_t ssz, const PartX* px, bool is_gpt,
                       uint8_t mbr_type, const uint8_t* boot) {
    uint32_t m = 0;
    const char* fs = px->p.fstype;
    bool ntfs = sig_at(boot, 3, "NTFS    ");
    bool fve = sig_at(boot, 3, "-FVE-FS-");
    bool exfat = sig_at(boot, 3, "EXFAT   ");
    bool nxsb = sig_at(boot, 32, "NXSB");
    bool esp = (px->p.flags & KIN_PART_ESP) != 0;
    if (ntfs || fve) m |= KIN_OS_WINDOWS;
    if (s_eq(fs, "ext4")) m |= KIN_OS_LINUX;
    if (nxsb) m |= KIN_OS_MAC;
    if (is_gpt) {
        const uint8_t* g = px->type_guid;
        if (mem_eq(g, GUID_MS_RESERVED, 16) || mem_eq(g, GUID_WIN_RE, 16)) m |= KIN_OS_WINDOWS;
        // microsoft basic data holds windows volumes, but a plain fat32 or
        // exfat one is just a data stick.
        if (mem_eq(g, GUID_BASIC_DATA, 16) && !s_eq(fs, "fat32") && !exfat) m |= KIN_OS_WINDOWS;
        if (mem_eq(g, GUID_LINUX_FS, 16) || mem_eq(g, GUID_LINUX_SWAP, 16) ||
            mem_eq(g, GUID_LINUX_LVM, 16) || mem_eq(g, GUID_LINUX_ROOT, 16) ||
            mem_eq(g, GUID_LINUX_HOME, 16) || mem_eq(g, GUID_LINUX_LUKS, 16)) m |= KIN_OS_LINUX;
        if (mem_eq(g, GUID_APPLE_HFS, 16) || mem_eq(g, GUID_APPLE_APFS, 16)) m |= KIN_OS_MAC;
    } else {
        if (mbr_type == 0x07 && !exfat) m |= KIN_OS_WINDOWS;
        if (mbr_type == 0x27 || mbr_type == 0x42) m |= KIN_OS_WINDOWS;
        if (mbr_type == 0x82 || mbr_type == 0x83 || mbr_type == 0x8E || mbr_type == 0xFD) m |= KIN_OS_LINUX;
        if (mbr_type == 0xAF || mbr_type == 0xA8 || mbr_type == 0xAB) m |= KIN_OS_MAC;
    }
    if (esp && s_eq(fs, "fat32") && esp_has_microsoft(dev, ssz, px->p.start_lba, boot))
        m |= KIN_OS_WINDOWS;
    return m;
}

// a disk with no partition table at all may still hold a whole-disk
// filesystem; writing a gpt over it would destroy it. sec is lba 0.
uint32_t classify_whole(int dev, const uint8_t* sec) {
    uint32_t m = 0;
    if (sig_at(sec, 3, "NTFS    ") || sig_at(sec, 3, "-FVE-FS-")) m |= KIN_OS_WINDOWS | KIN_OS_WHOLE;
    if (sig_at(sec, 32, "NXSB")) m |= KIN_OS_MAC | KIN_OS_WHOLE;
    if (sig_at(sec, 3, "EXFAT   ")) m |= KIN_OS_WHOLE;
    if (sec[510] == 0x55 && sec[511] == 0xAA &&
        (sig_at(sec, 82, "FAT32") || sig_at(sec, 54, "FAT16") || sig_at(sec, 54, "FAT12")))
        m |= KIN_OS_WHOLE;
    uint8_t sb[64];
    if (BlockDev::ReadBytes(dev, 1024, 64, sb) && sb[56] == 0x53 && sb[57] == 0xEF)
        m |= KIN_OS_LINUX | KIN_OS_WHOLE;
    return m;
}

// "This disk has Windows and Linux on it". empty when nothing was found.
void os_line_for(uint32_t mask, char* out, int cap) {
    out[0] = 0;
    uint32_t os = mask & (KIN_OS_WINDOWS | KIN_OS_MAC | KIN_OS_LINUX);
    if (!os && !(mask & KIN_OS_WHOLE)) return;
    if (!os) { s_cpy(out, "This disk has files on it", cap); return; }
    const char* names[3] = { "Windows", "Mac", "Linux" };
    uint32_t bits[3] = { KIN_OS_WINDOWS, KIN_OS_MAC, KIN_OS_LINUX };
    int n = 0, seen = 0;
    for (int i = 0; i < 3; i++) if (os & bits[i]) n++;
    s_cpy(out, "This disk has ", cap);
    for (int i = 0; i < 3; i++) {
        if (!(os & bits[i])) continue;
        if (seen > 0) s_cat(out, seen == n - 1 ? " and " : ", ", cap);
        s_cat(out, names[i], cap);
        seen++;
    }
    s_cat(out, " on it", cap);
}


// the partition's name on the disk pages
uint32_t part_kind_for(const PartX* px, bool is_gpt, uint8_t mbr_type, uint32_t os) {
    const char* fs = px->p.fstype;
    if (px->p.flags & KIN_PART_KURONO) return KPK_KURONO;
    if (px->p.flags & KIN_PART_DATA) return KPK_KURONO_DATA;
    if (is_gpt) {
        const uint8_t* g = px->type_guid;
        if (mem_eq(g, GUID_MS_RESERVED, 16)) return KPK_MSR;
        if (mem_eq(g, GUID_WIN_RE, 16)) return KPK_RECOVERY;
        if (mem_eq(g, GUID_ESP, 16)) return (os & KIN_OS_WINDOWS) ? KPK_WINEFI : KPK_EFI;
        if (mem_eq(g, GUID_LINUX_SWAP, 16)) return KPK_SWAP;
        if (mem_eq(g, GUID_APPLE_HFS, 16) || mem_eq(g, GUID_APPLE_APFS, 16)) return KPK_MAC;
        if (mem_eq(g, GUID_LINUX_FS, 16) || mem_eq(g, GUID_LINUX_LVM, 16) || mem_eq(g, GUID_LINUX_ROOT, 16) ||
            mem_eq(g, GUID_LINUX_HOME, 16) || mem_eq(g, GUID_LINUX_LUKS, 16)) return KPK_LINUX;
    } else {
        if (mbr_type == 0xEF) return (os & KIN_OS_WINDOWS) ? KPK_WINEFI : KPK_EFI;
        if (mbr_type == 0x82) return KPK_SWAP;
        if (mbr_type == 0x83 || mbr_type == 0x8E || mbr_type == 0xFD) return KPK_LINUX;
        if (mbr_type == 0x27) return KPK_RECOVERY;
        if (mbr_type == 0xAF || mbr_type == 0xA8 || mbr_type == 0xAB) return KPK_MAC;
    }
    if (s_eq(fs, "ntfs")) return KPK_WINDOWS;
    if (s_eq(fs, "ext4")) return KPK_LINUX;
    if (os & KIN_OS_WINDOWS) return KPK_WINDOWS;
    if (s_eq(fs, "fat32")) return KPK_DATA;
    return KPK_OTHER;
}


// check whether a KURONO partition holds a working install: read the boot sector, both FAT media
// entries and the root directory, which must list a file an install ends with. erased marks a
// non-working install that is not a recognisable other filesystem; a foreign one stays refused.
static bool known_other_fs(int dev, uint32_t ssz, uint64_t start_lba, uint64_t sectors) {
    uint8_t b[1082];
    memset(b, 0, sizeof(b));
    uint64_t bytes = sectors * (uint64_t)ssz;
    uint32_t want = (uint32_t)(bytes < sizeof(b) ? bytes : sizeof(b));
    if (want < 8) return false;
    if (!BlockDev::ReadBytes(dev, start_lba * (uint64_t)ssz, want, b)) return true;   // a read error is never treated as erasable.
    if (mem_eq(b, "XFSB", 4)) return true;
    if (mem_eq(b, "LUKS", 4) && b[4] == 0xBA && b[5] == 0xBE) return true;
    if (sig_at(b, 3, "NTFS    ") || sig_at(b, 3, "-FVE-FS-") || sig_at(b, 3, "EXFAT   ")) return true;
    if (want >= 1024 + 58 && b[1024 + 56] == 0x53 && b[1024 + 57] == 0xEF) return true;
    if (bytes >= 0x10048) {
        uint8_t bt[8];
        if (!BlockDev::ReadBytes(dev, start_lba * (uint64_t)ssz + 0x10040, 8, bt)) return true;
        if (mem_eq(bt, "_BHRfS_M", 8)) return true;
    }
    return false;
}

bool kurono_vol_valid(int dev, uint32_t ssz, uint64_t start_lba, uint64_t sectors,
                      char* why, int cap, bool* erasable) {
    why[0] = 0;
    *erasable = false;
    uint8_t* bs = (uint8_t*)KernelHeap::Alloc(ssz);
    uint8_t* sc = (uint8_t*)KernelHeap::Alloc(ssz);
    uint8_t* cl = nullptr;
    bool ok = false;
    if (!bs || !sc) { s_cpy(why, "out of memory reading the partition", cap); goto out; }
    if (!BlockDev::Read(dev, start_lba, 1, bs)) { s_cpy(why, "the partition cannot be read", cap); goto out; }
    {
        bool blank = true;
        for (uint32_t i = 0; i < ssz; i++) if (bs[i]) { blank = false; break; }
        if (blank) { s_cpy(why, "it is empty", cap); *erasable = true; goto out; }
        if (known_other_fs(dev, ssz, start_lba, sectors)) {
            s_cpy(why, "it holds another file system", cap);
            goto out;
        }
        bool fat = bs[510] == 0x55 && bs[511] == 0xAA &&
                   bs[82] == 'F' && bs[83] == 'A' && bs[84] == 'T' && bs[85] == '3' && bs[86] == '2';
        if (!fat) { s_cpy(why, "its FAT32 header is damaged", cap); *erasable = true; goto out; }
        uint32_t bps = (uint32_t)bs[11] | ((uint32_t)bs[12] << 8);
        uint32_t spc = bs[13];
        uint32_t rsv = (uint32_t)bs[14] | ((uint32_t)bs[15] << 8);
        uint32_t nf = bs[16];
        uint32_t fsz = rd32(bs + 36);
        uint32_t tot = rd32(bs + 32);
        uint32_t root = rd32(bs + 44);
        if (bps != ssz || spc == 0 || (spc & (spc - 1)) || rsv < 2 || nf < 1 || nf > 2 ||
            fsz == 0 || tot == 0 || tot > sectors || root < 2 || spc * bps > 65536u ||
            (uint64_t)rsv + (uint64_t)nf * fsz >= tot) {
            s_cpy(why, "its FAT32 header is damaged", cap);
            *erasable = true;
            goto out;
        }
        uint64_t data_lba = start_lba + rsv + (uint64_t)nf * fsz;
        uint32_t nclu = (tot - rsv - nf * fsz) / spc;
        // the first two FAT entries of an intact volume carry the media byte and
        // the end mark; an install that stopped early left them zero
        if (!BlockDev::Read(dev, start_lba + rsv, 1, sc)) { s_cpy(why, "its FAT cannot be read", cap); goto out; }
        uint32_t e0 = rd32(sc) & 0x0FFFFFFFu, e1 = rd32(sc + 4) & 0x0FFFFFFFu;
        if (e0 == 0 && e1 == 0) {
            // both FAT entries zero: nothing was ever put on this volume (an install that stopped
            // after the boot sector), so formatting it again loses nothing
            s_cpy(why, "its FAT table is empty", cap);
            *erasable = true;
            goto out;
        }
        if ((e0 & 0xFFu) != bs[21] || e1 < 0x0FFFFFF8u) {
            s_cpy(why, "its FAT table is damaged", cap);
            *erasable = true;
            goto out;
        }
        cl = (uint8_t*)KernelHeap::Alloc(spc * bps);
        if (!cl) { s_cpy(why, "out of memory reading the partition", cap); goto out; }
        uint32_t cur = root;
        bool saw_file = false;
        for (int hop = 0; hop < 16; hop++) {
            if (cur < 2 || cur >= nclu + 2) break;
            if (!BlockDev::Read(dev, data_lba + (uint64_t)(cur - 2) * spc, spc, cl)) break;
            for (uint32_t o = 0; o + 32 <= spc * bps; o += 32) {
                const uint8_t* e = cl + o;
                if (e[0] == 0) {
                    if (!saw_file) {
                        // a formatted FAT32 with an empty root: a reinstall can format it again
                        s_cpy(why, "its root directory is empty", cap);
                        *erasable = true;
                    }
                    goto nofile;
                }
                if (e[0] == 0xE5 || e[11] == 0x0F || (e[11] & 0x08)) continue;
                saw_file = true;
                if (mem_eq(e, "KBOOT   CFG", 11) || mem_eq(e, "SETUP   CFG", 11) ||
                    mem_eq(e, "KURONO  KFS", 11) || (mem_eq(e, "EFI        ", 11) && (e[11] & 0x10))) {
                    ok = true;
                    goto out;
                }
            }
            // next cluster of the root directory
            uint64_t fo = (uint64_t)cur * 4;
            if (!BlockDev::Read(dev, start_lba + rsv + fo / ssz, 1, sc)) break;
            cur = rd32(sc + (fo % ssz)) & 0x0FFFFFFFu;
            if (cur >= 0x0FFFFFF8u) break;
        }
nofile:
        s_cpy(why, "it holds files that are not Kurono's", cap);
        *erasable = true;
    }
out:
    if (cl) KernelHeap::Free(cl);
    if (sc) KernelHeap::Free(sc);
    if (bs) KernelHeap::Free(bs);
    return ok;
}

bool gpt_scan_read_cb(void* ctx, uint64_t lba, uint32_t count, void* buf) {
    return BlockDev::Read((int)(intptr_t)ctx, lba, count, buf);
}

// write_gpt puts the backup copy on the disk first. when the power goes before the primary one is
// written, both are valid and the backup lists our new partitions as well. that is told from any
// other difference by the entries (only ours are added, or KURONO's own is shorter) and by the
// install marker, which names the guid of the KURONO entry in the backup.
bool own_leftover(int dev, uint32_t ssz, const GptRepair::Info* gi) {
    if (!gi || gi->state != GptRepair::COPIES_DIFFER || !gi->repairable) return false;
    if (gi->parts_n != gi->used_parts || gi->parts_alt_n != gi->used_alt) return false;   // not all listed
    const GptRepair::Part* kur = nullptr;
    uint32_t seen = 0;
    for (uint32_t i = 0; i < gi->parts_alt_n; i++) {
        const GptRepair::Part* a = &gi->parts_alt[i];
        const bool k = name_is_kurono(a->name);
        if (k) { if (kur) return false; kur = a; }
        const GptRepair::Part* p = nullptr;
        for (uint32_t j = 0; j < gi->parts_n && !p; j++) if (gi->parts[j].index == a->index) p = &gi->parts[j];
        if (!p) {
            if (!k && !name_is_data(a->name) && !s_eq(a->name, LXP_NAME)) return false;
            continue;
        }
        seen++;
        if (!mem_eq(p->type, a->type, 16) || !mem_eq(p->unique, a->unique, 16) || !s_eq(p->name, a->name) ||
            p->first_lba != a->first_lba) return false;
        if (p->last_lba != a->last_lba && !(k && a->last_lba < p->last_lba)) return false;
    }
    return seen == gi->parts_n && kur && kurono_marker_valid(dev, ssz, kur->first_lba, kur->unique);
}

bool scan_disk(int dev, DiskX* d) {
    BlockDevice* bd = BlockDev::Get(dev);
    if (!bd) return false;
    memset(d, 0, sizeof(*d));
    d->dev = dev;
    d->ssz = bd->sector_size ? bd->sector_size : 512;
    if (d->ssz < 512 || d->ssz > 4096) return false;
    d->total_lba = bd->capacity_lba;
    if (d->total_lba < 64) return false;
    d->bytes = d->total_lba * (uint64_t)d->ssz;
    d->removable = bd->removable;
    s_cpy(d->name, bd->name, sizeof(d->name));
    s_cpy(d->driver, bd->driver, sizeof(d->driver));
    s_cpy(d->model, bd->model, sizeof(d->model));
    d->scheme = KIN_SCHEME_NONE;

    uint8_t* sec = (uint8_t*)KernelHeap::Alloc(d->ssz);
    if (!sec) return false;
    if (!BlockDev::Read(dev, 0, 1, sec)) { KernelHeap::Free(sec); return false; }
    bool mbr_sig = (sec[510] == 0x55 && sec[511] == 0xAA);
    MbrEnt* mbr = (MbrEnt*)(sec + 446);
    bool protective = false;
    bool mbr_used = false;
    for (int i = 0; i < 4; i++) {
        if (mbr[i].type == 0xEE) protective = true;
        if (mbr[i].type != 0 && mbr[i].sectors != 0) mbr_used = true;
    }
    d->protective = protective;

    uint8_t* hdr = (uint8_t*)KernelHeap::Alloc(d->ssz);
    uint8_t* boot = (uint8_t*)KernelHeap::Alloc(8192);
    if (!hdr || !boot) {
        if (hdr) KernelHeap::Free(hdr);
        if (boot) KernelHeap::Free(boot);
        KernelHeap::Free(sec);
        return false;
    }

    GptRepair::Info* gi = (GptRepair::Info*)KernelHeap::Alloc(sizeof(GptRepair::Info));
    bool strict_gpt = false;
    bool gpt_bad = false;
    if (!gi) {
        gpt_bad = true;   // no memory: fail closed
    } else {
        memset(gi, 0, sizeof(*gi));
        GptRepair::Dev gd;
        memset(&gd, 0, sizeof(gd));
        gd.ctx = (void*)(intptr_t)dev;
        gd.sector_size = d->ssz;
        gd.total_lba = d->total_lba;
        gd.read = gpt_scan_read_cb;
        GptRepair::Inspect(&gd, gi);
        d->stale_backup = own_leftover(dev, d->ssz, gi);
        bool ok = gi->state == GptRepair::HEALTHY || d->stale_backup;
        bool damaged = !ok && gi->state != GptRepair::NOT_GPT;
        if (damaged || (protective && !ok)) gpt_bad = true;
        if (ok && (gi->esize != 128 || gi->nentries > MAX_GPT_ENTRIES || gi->used_parts > KIN_MAX_PARTS)) gpt_bad = true;
        if (ok && !gpt_bad) {
            if (!BlockDev::Read(dev, 1, 1, hdr)) {
                gpt_bad = true;
            } else {
                GptHdr* g = (GptHdr*)hdr;
                memcpy(&d->gpt, g, sizeof(GptHdr));
                memcpy(d->disk_guid, g->disk_guid, 16);
                d->gpt_ok = true;
                d->scheme = KIN_SCHEME_GPT;
                strict_gpt = true;
                uint8_t* ent = (uint8_t*)KernelHeap::Alloc(128);
                bool read_bad = !ent;
                if (ent) {
                    for (uint32_t i = 0; i < g->nentries && d->nparts < KIN_MAX_PARTS; i++) {
                        uint64_t off = g->entries_lba * (uint64_t)d->ssz + (uint64_t)i * g->esize;
                        if (!BlockDev::ReadBytes(dev, off, 128, ent)) { read_bad = true; break; }
                        GptEnt* e = (GptEnt*)ent;
                        if (guid_zero(e->type)) continue;
                        PartX* px = &d->parts[d->nparts];
                        memset(px, 0, sizeof(*px));
                        memcpy(px->type_guid, e->type, 16);
                        memcpy(px->unique, e->unique, 16);
                        px->gpt_index = i + 1;
                        base_name(d, i + 1, px->p.name, sizeof(px->p.name));
                        utf16_name(e->name, 36, px->p.label, sizeof(px->p.label));
                        px->p.start_lba = e->first;
                        px->p.last_lba = e->last;
                        px->p.bytes = (e->last - e->first + 1) * (uint64_t)d->ssz;
                        s_cpy(px->p.typestr, type_name(e->type), sizeof(px->p.typestr));
                        detect_part_fs(dev, d->ssz, e->first, e->last - e->first + 1, boot, &px->p);
                        if (mem_eq(e->type, GUID_ESP, 16)) px->p.flags |= KIN_PART_ESP;
                        char gname[40];
                        uint32_t pm = 0;
                        utf16_name(e->name, 36, gname, sizeof(gname));
                        // the partition this system already runs from is KURONO, whatever it is called
                        uint64_t klo = 0, kend = 0;
                        const bool running = d->name[0] == 'n' && d->name[1] == 'v' && DiskLog::PartitionRange(&klo, &kend) &&
                                             e->first == klo && e->last + 1 == kend;
                        if (running || name_is_kurono(gname) || name_is_kurono(px->p.label)) {
                            px->p.flags |= KIN_PART_KURONO;
                            d->kurono_count++;
                        } else if (name_is_data(gname) && mem_eq(e->type, GUID_LINUX_FS, 16)) {
                            px->p.flags |= KIN_PART_DATA;
                        } else {
                            d->has_other = true;
                            pm = classify_part(dev, d->ssz, px, true, 0, boot);
                            d->os_mask |= pm;
                        }
                        if (!(px->p.flags & KIN_PART_DATA) &&
                            (s_eq(px->p.fstype, "ntfs") || s_eq(px->p.fstype, "ext4")))
                            px->p.flags |= KIN_PART_OTHER_OS;
                        px->p.kind = part_kind_for(px, true, 0, pm);
                        d->nparts++;
                    }
                    KernelHeap::Free(ent);
                }
                if (read_bad) {
                    d->scheme = KIN_SCHEME_BAD;
                    d->gpt_ok = false;
                    d->nparts = 0;
                    d->kurono_count = 0;
                    d->has_other = false;
                    d->os_mask = 0;
                    strict_gpt = false;
                    gpt_bad = true;
                }
            }
        }
        KernelHeap::Free(gi);
    }
    if (gpt_bad) {
        d->scheme = KIN_SCHEME_BAD;
    }
    if (!strict_gpt && !gpt_bad && mbr_sig && mbr_used) {
        d->scheme = KIN_SCHEME_MBR;
        for (int i = 0; i < 4 && d->nparts < KIN_MAX_PARTS; i++) {
            if (mbr[i].type == 0 || mbr[i].sectors == 0) continue;
            PartX* px = &d->parts[d->nparts];
            memset(px, 0, sizeof(*px));
            px->p.start_lba = mbr[i].first_lba;
            px->p.last_lba = (uint64_t)mbr[i].first_lba + mbr[i].sectors - 1;
            if (px->p.last_lba >= d->total_lba) continue;
            px->p.bytes = (uint64_t)mbr[i].sectors * (uint64_t)d->ssz;
            base_name(d, i + 1, px->p.name, sizeof(px->p.name));
            if (mbr[i].status == 0x80) px->p.flags |= KIN_PART_BOOTABLE;
            if (mbr[i].type == 0xEF) px->p.flags |= KIN_PART_ESP;
            detect_part_fs(dev, d->ssz, px->p.start_lba, mbr[i].sectors, boot, &px->p);
            uint32_t pm = 0;
            char tn[24];
            s_cpy(tn, "MBR type 0x", sizeof(tn));
            const char* hex = "0123456789abcdef";
            char hx[3] = { hex[(mbr[i].type >> 4) & 0xF], hex[mbr[i].type & 0xF], 0 };
            s_cat(tn, hx, sizeof(tn));
            s_cpy(px->p.typestr, tn, sizeof(px->p.typestr));
            if (name_is_kurono(px->p.label)) {
                px->p.flags |= KIN_PART_KURONO;
                d->kurono_count++;
            } else {
                d->has_other = true;
                pm = classify_part(dev, d->ssz, px, false, mbr[i].type, boot);
                d->os_mask |= pm;
            }
            if (!(px->p.flags & KIN_PART_DATA) &&
                (s_eq(px->p.fstype, "ntfs") || s_eq(px->p.fstype, "ext4")))
                px->p.flags |= KIN_PART_OTHER_OS;
            px->p.kind = part_kind_for(px, false, mbr[i].type, pm);
            d->nparts++;
        }
    } else if (!strict_gpt && !gpt_bad) {
        d->scheme = KIN_SCHEME_NONE;
        d->os_mask |= classify_whole(dev, sec);
    }

    KernelHeap::Free(boot);
    KernelHeap::Free(hdr);
    KernelHeap::Free(sec);
    return true;
}

// the usb stick (or any removable disk) that carries a KURONO partition is the
// medium kurono booted from; it is never an install target.
bool is_running_disk(const DiskX* d) {
    return d->removable && d->kurono_count > 0;
}

void fill_disk(const DiskX* d, KinDisk* out) {
    memset(out, 0, sizeof(*out));
    out->index = d->dev;
    out->present = 1;
    s_cpy(out->name, d->name, sizeof(out->name));
    s_cpy(out->driver, d->driver, sizeof(out->driver));
    s_cpy(out->model, d->model, sizeof(out->model));
    out->bytes = d->bytes;
    out->sector_size = d->ssz;
    out->scheme = d->scheme;
    out->part_count = (uint32_t)d->nparts;
    if (d->kurono_count > 0) out->flags |= KIN_DISK_KURONO;
    if (d->has_other) out->flags |= KIN_DISK_OTHER_OS;
    if (d->removable) out->flags |= KIN_DISK_REMOVABLE;
    if (d->scheme == KIN_SCHEME_BAD) out->flags |= KIN_DISK_BADGPT;
    if (d->stale_backup && d->scheme == KIN_SCHEME_GPT) out->flags |= KIN_DISK_LEFTOVER;
    if (d->os_mask & KIN_OS_WINDOWS) out->flags |= KIN_DISK_WINDOWS;
    if (d->os_mask & KIN_OS_MAC) out->flags |= KIN_DISK_MAC;
    if (d->os_mask & KIN_OS_LINUX) out->flags |= KIN_DISK_LINUX;
    if (is_running_disk(d)) out->flags |= KIN_DISK_RUNNING;
    if (NVMe::WriteGuardOn()) out->flags |= KIN_DISK_READONLY;
}

void copy_parts(const DiskX* d, KinPlan* p) {
    p->parts_n = (uint32_t)d->nparts;
    for (int i = 0; i < d->nparts; i++) p->parts[i] = d->parts[i].p;
}

void plan_refuse(KinPlan* p, const char* why) {
    p->mode = KIN_PLAN_REFUSE;
    p->ok = 0;
    s_cpy(p->why, why, sizeof(p->why));
    SerialLogger::Log("[installer] plan refused: ");
    SerialLogger::Log(why);
    SerialLogger::Log("\r\n");
}

// every free stretch that can hold the smallest KURONO partition, in disk order, first lba aligned
// to 1 MiB, last lba the lba before the next partition
struct FreeGap { uint64_t s, e; };
int list_gaps(const DiskX* d, uint64_t first_usable, uint64_t last_usable, FreeGap* out, int cap,
              uint64_t min_bytes = MIN_PART_BYTES) {
    uint64_t starts[KIN_MAX_PARTS], lasts[KIN_MAX_PARTS];
    int n = 0;
    for (int i = 0; i < d->nparts; i++) { starts[n] = d->parts[i].p.start_lba; lasts[n] = d->parts[i].p.last_lba; n++; }
    for (int i = 1; i < n; i++) {
        uint64_t s = starts[i], l = lasts[i];
        int j = i - 1;
        while (j >= 0 && starts[j] > s) { starts[j + 1] = starts[j]; lasts[j + 1] = lasts[j]; j--; }
        starts[j + 1] = s; lasts[j + 1] = l;
    }
    uint64_t align = (MIB + d->ssz - 1) / d->ssz;
    uint64_t min_sectors = (min_bytes + d->ssz - 1) / d->ssz;
    uint64_t cursor = first_usable;
    int ng = 0;
    for (int i = 0; i <= n; i++) {
        uint64_t gap_last = (i < n) ? (starts[i] > 0 ? starts[i] - 1 : 0) : last_usable;
        if (gap_last >= cursor) {
            uint64_t s = align_up(cursor, align);
            if (s < cursor) s = cursor;
            if (s <= gap_last && gap_last - s + 1 >= min_sectors && ng < cap) { out[ng].s = s; out[ng].e = gap_last; ng++; }
        }
        if (i < n && lasts[i] + 1 > cursor) cursor = lasts[i] + 1;
    }
    return ng;
}

[[maybe_unused]] bool choose_gap(const DiskX* d, uint64_t first_usable, uint64_t last_usable,
                uint64_t* out_start, uint64_t* out_last, uint64_t* out_gap_last = nullptr) {
    uint64_t starts[KIN_MAX_PARTS];
    uint64_t lasts[KIN_MAX_PARTS];
    int n = 0;
    for (int i = 0; i < d->nparts; i++) {
        starts[n] = d->parts[i].p.start_lba;
        lasts[n] = d->parts[i].p.last_lba;
        n++;
    }
    for (int i = 1; i < n; i++) {
        uint64_t s = starts[i], l = lasts[i];
        int j = i - 1;
        while (j >= 0 && starts[j] > s) { starts[j + 1] = starts[j]; lasts[j + 1] = lasts[j]; j--; }
        starts[j + 1] = s; lasts[j + 1] = l;
    }
    uint64_t align = (MIB + d->ssz - 1) / d->ssz;
    uint64_t cursor = first_usable;
    uint64_t best_s = 0, best_l = 0, best_len = 0;
    for (int i = 0; i <= n; i++) {
        uint64_t gap_last = (i < n) ? (starts[i] > 0 ? starts[i] - 1 : 0) : last_usable;
        uint64_t gap_first = cursor;
        if (gap_last >= gap_first) {
            uint64_t s = align_up(gap_first, align);
            if (s < gap_first) s = gap_first;
            if (s <= gap_last) {
                uint64_t len = gap_last - s + 1;
                if (len > best_len) { best_len = len; best_s = s; best_l = gap_last; }
            }
        }
        if (i < n && lasts[i] + 1 > cursor) cursor = lasts[i] + 1;
    }
    uint64_t min_sectors = (MIN_PART_BYTES + d->ssz - 1) / d->ssz;
    if (best_len < min_sectors) return false;
    if (out_gap_last) *out_gap_last = best_l;   // the whole gap, before KURONO's cap
    uint64_t max_sectors = max_part_bytes() / d->ssz;
    if (best_len > max_sectors) best_l = best_s + max_sectors - 1;
    // end on the same 1 mib boundary sgdisk uses, so tools do not warn about
    // an unaligned partition end.
    uint64_t aligned_last = ((best_l + 1) / align) * align - 1;
    if (aligned_last >= best_s && aligned_last < best_l) best_l = aligned_last;
    *out_start = best_s;
    *out_last = best_l;
    return true;
}

// gpt writing

struct GptPlan {
    uint32_t scheme_mode;
    uint64_t entries_lba;
    uint64_t backup_lba;
    uint64_t backup_entries_lba;
    uint64_t first_usable;
    uint64_t last_usable;
    uint32_t nentries;
    uint8_t  disk_guid[16];
    uint8_t* entries;      // nentries * 128 bytes
    uint32_t entries_bytes;
    uint32_t entries_crc;
};

// the KURONO-LINUX entry of a plan that has one; its guid is what LXSETUP.CFG
// records
void lxp_entry(GptEnt* e, const KinPlan* p) {
    memcpy(e->type, GUID_LINUX_FS, 16);
    make_guid(e->unique);
    memcpy(g_lxp_guid, e->unique, 16);
    g_lxp_guid_ok = true;
    e->first = p->lx_start_lba;
    e->last = p->lx_last_lba;
    e->attrs = 0;
    utf16_set(e->name, 36, LXP_NAME);
}
bool plan_has_lxp(const KinPlan* p) { return p->lx_bytes && p->lx_last_lba > p->lx_start_lba && p->lx_start_lba > p->part_last_lba; }
// KURONO-DATA: the ext4 data volume, type Linux filesystem and its guid recorded
// in DATAFS.CFG
bool plan_has_data(const KinPlan* p) {
    uint64_t prev = plan_has_lxp(p) ? p->lx_last_lba : p->part_last_lba;
    return p->data_bytes && p->data_last_lba > p->data_start_lba && p->data_start_lba > prev;
}
void data_entry(GptEnt* e, const KinPlan* p) {
    memcpy(e->type, GUID_LINUX_FS, 16);
    make_guid(e->unique);
    memcpy(g_data_guid, e->unique, 16);
    g_data_guid_ok = true;
    e->first = p->data_start_lba;
    e->last = p->data_last_lba;
    e->attrs = 0;
    utf16_set(e->name, 36, DATA_NAME);
}

bool build_entries_new(const DiskX* d, const KinPlan* p, GptPlan* gp, const uint8_t* kguid) {
    (void)d;
    memset(gp, 0, sizeof(*gp));
    gp->nentries = MAX_GPT_ENTRIES;
    gp->entries_bytes = gp->nentries * 128;
    gp->entries = (uint8_t*)KernelHeap::Alloc(gp->entries_bytes);
    if (!gp->entries) return false;
    memset(gp->entries, 0, gp->entries_bytes);
    GptEnt* e = (GptEnt*)gp->entries;
    memcpy(e->type, GUID_BASIC_DATA, 16);
    if (kguid && !guid_zero(kguid)) { memcpy(e->unique, kguid, 16); memcpy(g_kurono_guid, kguid, 16); g_kurono_guid_ok = true; }
    else make_guid(e->unique);
    e->first = p->part_start_lba;
    e->last = p->part_last_lba;
    e->attrs = 0;
    utf16_set(e->name, 36, "KURONO");
    bool rec = g_rec_last > g_rec_start && g_rec_start;
    int idx = 1;
    if (rec) {
        GptEnt* r = e + 1;
        memcpy(r->type, GUID_BASIC_DATA, 16);
        make_guid(r->unique);
        r->first = g_rec_start;
        r->last = g_rec_last;
        r->attrs = (1ull << 62) | 1ull;   // hidden + required, like Windows RE
        utf16_set(r->name, 36, "KRECOVERY");
        idx = 2;
    }
    if (plan_has_lxp(p)) lxp_entry(e + idx++, p);   // KURONO, KRECOVERY when made, then linux
    if (plan_has_data(p)) data_entry(e + idx, p);   // KURONO-DATA last
    gp->entries_crc = crc32(gp->entries, gp->entries_bytes);
    return true;
}

bool build_entries_convert(const DiskX* d, const KinPlan* p, GptPlan* gp, const uint8_t* kguid) {
    memset(gp, 0, sizeof(*gp));
    gp->nentries = MAX_GPT_ENTRIES;
    gp->entries_bytes = gp->nentries * 128;
    gp->entries = (uint8_t*)KernelHeap::Alloc(gp->entries_bytes);
    if (!gp->entries) return false;
    memset(gp->entries, 0, gp->entries_bytes);
    GptEnt* arr = (GptEnt*)gp->entries;
    for (int i = 0; i < d->nparts; i++) {
        const KinPart* src = &d->parts[i].p;
        GptEnt* e = &arr[i];
        memcpy(e->type, d->parts[i].type_guid, 16);
        if (guid_zero(e->type)) {
            if (src->flags & KIN_PART_ESP) memcpy(e->type, GUID_ESP, 16);
            else if (s_eq(src->fstype, "ext4")) memcpy(e->type, GUID_LINUX_FS, 16);
            else memcpy(e->type, GUID_BASIC_DATA, 16);
        }
        make_guid(e->unique);
        e->first = src->start_lba;
        e->last = src->last_lba;
        e->attrs = (src->flags & KIN_PART_BOOTABLE) ? 4ull : 0ull;
        if (src->flags & KIN_PART_KURONO) utf16_set(e->name, 36, "KURONO");
        else if (src->label[0]) utf16_set(e->name, 36, src->label);
        else {
            char nm[24];
            s_cpy(nm, "Partition ", sizeof(nm));
            char num[4]; int nn = 0; int v = i + 1;
            char rev[4]; int rn = 0;
            while (v) { rev[rn++] = (char)('0' + (v % 10)); v /= 10; }
            while (rn) num[nn++] = rev[--rn];
            num[nn] = 0;
            s_cat(nm, num, sizeof(nm));
            utf16_set(e->name, 36, nm);
        }
    }
    int slot = d->nparts;
    int need = 1 + (plan_has_lxp(p) ? 1 : 0) + (plan_has_data(p) ? 1 : 0);
    if (slot + need > (int)gp->nentries) return false;
    GptEnt* e = &arr[slot];
    memcpy(e->type, GUID_BASIC_DATA, 16);
    if (kguid && !guid_zero(kguid)) memcpy(e->unique, kguid, 16);
    else make_guid(e->unique);
    // the KURONO entry's guid: the shared loader is pinned to it
    memcpy(g_kurono_guid, e->unique, 16);
    g_kurono_guid_ok = true;
    e->first = p->part_start_lba;
    e->last = p->part_last_lba;
    utf16_set(e->name, 36, "KURONO");
    int idx = slot + 1;
    if (plan_has_lxp(p)) lxp_entry(&arr[idx++], p);
    if (plan_has_data(p)) data_entry(&arr[idx], p);
    gp->entries_crc = crc32(gp->entries, gp->entries_bytes);
    return true;
}

bool build_entries_append(const DiskX* d, const KinPlan* p, GptPlan* gp, const uint8_t* kguid) {
    memset(gp, 0, sizeof(*gp));
    const GptHdr* h = &d->gpt;
    gp->nentries = h->nentries;
    gp->entries_bytes = gp->nentries * h->esize;
    gp->entries = (uint8_t*)KernelHeap::Alloc(gp->entries_bytes);
    if (!gp->entries) return false;
    if (!BlockDev::ReadBytes(d->dev, h->entries_lba * (uint64_t)d->ssz,
                             gp->entries_bytes, gp->entries)) {
        KernelHeap::Free(gp->entries);
        gp->entries = nullptr;
        return false;
    }
    // KURONO takes the first empty slot, the linux and data partitions the next
    int need = 1 + (plan_has_lxp(p) ? 1 : 0) + (plan_has_data(p) ? 1 : 0);
    int slots[3] = { -1, -1, -1 };
    int taken = 0;
    for (uint32_t i = 0; i < gp->nentries && taken < need; i++) {
        GptEnt* e = (GptEnt*)(gp->entries + i * h->esize);
        if (!guid_zero(e->type)) continue;
        slots[taken++] = (int)i;
    }
    if (taken < need) {
        KernelHeap::Free(gp->entries);
        gp->entries = nullptr;
        return false;
    }
    int slot = slots[0], slot2 = slots[1], slot3 = slots[2];
    GptEnt* e = (GptEnt*)(gp->entries + slot * h->esize);
    memcpy(e->type, GUID_BASIC_DATA, 16);
    if (kguid && !guid_zero(kguid)) memcpy(e->unique, kguid, 16);
    else make_guid(e->unique);
    // the KURONO entry's guid: the shared loader is pinned to it
    memcpy(g_kurono_guid, e->unique, 16);
    g_kurono_guid_ok = true;
    e->first = p->part_start_lba;
    e->last = p->part_last_lba;
    e->attrs = 0;
    utf16_set(e->name, 36, "KURONO");
    if (plan_has_lxp(p)) {
        GptEnt* l = (GptEnt*)(gp->entries + slot2 * h->esize);
        memset(l, 0, h->esize);
        lxp_entry(l, p);
    }
    if (plan_has_data(p)) {
        int dslot = plan_has_lxp(p) ? slot3 : slot2;
        GptEnt* d = (GptEnt*)(gp->entries + dslot * h->esize);
        memset(d, 0, h->esize);
        data_entry(d, p);
    }
    gp->entries_crc = crc32(gp->entries, gp->entries_bytes);
    return true;
}

void fill_header(GptHdr* h, uint64_t cur, uint64_t backup, uint64_t first_usable,
                 uint64_t last_usable, const uint8_t guid[16], uint64_t entries_lba,
                 uint32_t nentries, uint32_t esize, uint32_t ecrc) {
    memset(h, 0, sizeof(*h));
    memcpy(h->sig, "EFI PART", 8);
    h->rev = 0x00010000u;
    h->hsize = 92;
    h->cur_lba = cur;
    h->backup_lba = backup;
    h->first_usable = first_usable;
    h->last_usable = last_usable;
    memcpy(h->disk_guid, guid, 16);
    h->entries_lba = entries_lba;
    h->nentries = nentries;
    h->esize = esize;
    h->entries_crc = ecrc;
    h->hcrc = 0;
    h->hcrc = crc32((const uint8_t*)h, sizeof(GptHdr));
}

bool write_gpt(const DiskX* d, const KinPlan* p, char* why, int cap, const uint8_t* kguid = nullptr) {
    GptPlan gp;
    memset(&gp, 0, sizeof(gp));
    bool ok = false;
    if (p->mode == KIN_PLAN_CREATE) ok = build_entries_new(d, p, &gp, kguid);
    else if (p->mode == KIN_PLAN_CONVERT) ok = build_entries_convert(d, p, &gp, kguid);
    else if (p->mode == KIN_PLAN_APPEND) ok = build_entries_append(d, p, &gp, kguid);
    if (!ok) {
        s_cpy(why, "could not build the gpt entry table", cap);
        return false;
    }

    uint32_t entry_sectors = (gp.entries_bytes + d->ssz - 1) / d->ssz;
    uint64_t entries_lba, backup_lba, backup_entries_lba, first_usable, last_usable;
    uint8_t disk_guid[16];
    memcpy(disk_guid, d->disk_guid, 16);
    if (p->mode == KIN_PLAN_APPEND) {
        entries_lba = d->gpt.entries_lba;
        backup_lba = d->gpt.backup_lba;
        backup_entries_lba = (backup_lba > entry_sectors + 1) ? backup_lba - entry_sectors : 0;
        first_usable = d->gpt.first_usable;
        last_usable = d->gpt.last_usable;
        if (!backup_entries_lba) {
            KernelHeap::Free(gp.entries);
            s_cpy(why, "backup gpt has no room", cap);
            return false;
        }
    } else {
        entries_lba = 2;
        backup_lba = d->total_lba - 1;
        backup_entries_lba = backup_lba - entry_sectors;
        first_usable = 2 + entry_sectors;
        if (first_usable < 34) first_usable = 34;
        last_usable = backup_entries_lba - 1;
        if (!guid_zero(disk_guid)) {
            // keep an existing gpt disk guid on conversion if one was found
        } else {
            make_guid(disk_guid);
        }
    }
    if (last_usable <= first_usable || last_usable >= d->total_lba) {
        KernelHeap::Free(gp.entries);
        s_cpy(why, "disk has no room for a gpt", cap);
        return false;
    }

    // only the table areas of this disk may be written now: the entry arrays,
    // both headers and (for a new table) the protective mbr.
    ext_arm(d->dev);
    bool armed = ext_add(d->ssz, entries_lba, entries_lba + entry_sectors - 1) &&
                 ext_add(d->ssz, backup_entries_lba, backup_entries_lba + entry_sectors - 1) &&
                 ext_add(d->ssz, backup_lba, backup_lba) &&
                 ext_add(d->ssz, 1, 1) &&
                 (p->mode == KIN_PLAN_APPEND || ext_add(d->ssz, 0, 0)) &&
                 ext_clear_of_parts(d);
    if (!armed) {
        KernelHeap::Free(gp.entries);
        s_cpy(why, "the partition table area overlaps a partition; refusing to write", cap);
        return false;
    }

    // the backup copy whole (entries, header), then the primary copy whole, a flush between, and
    // for a new table the protective mbr last: one copy is good at every moment, whenever the
    // power goes.
    bool w = disk_write(d->dev, backup_entries_lba * (uint64_t)d->ssz, gp.entries_bytes, gp.entries);
    if (!w) {
        KernelHeap::Free(gp.entries);
        s_cpy(why, "writing the gpt entries failed (disk write guard?)", cap);
        return false;
    }

    GptHdr primary, backup;
    // append keeps the disk's own entry size (the array and its crc are in it)
    uint32_t esz = p->mode == KIN_PLAN_APPEND ? d->gpt.esize : 128;
    fill_header(&primary, 1, backup_lba, first_usable, last_usable, disk_guid,
                entries_lba, gp.nentries, esz, gp.entries_crc);
    fill_header(&backup, backup_lba, 1, first_usable, last_usable, disk_guid,
                backup_entries_lba, gp.nentries, esz, gp.entries_crc);
    w = disk_write(d->dev, backup_lba * (uint64_t)d->ssz, sizeof(backup), &backup);
    if (w) w = disk_flush(d);   // the other copy is only touched once this one is safe
    if (w) w = disk_write(d->dev, entries_lba * (uint64_t)d->ssz, gp.entries_bytes, gp.entries);
    if (w) w = disk_write(d->dev, (uint64_t)d->ssz, sizeof(primary), &primary);
    if (!w) {
        KernelHeap::Free(gp.entries);
        s_cpy(why, "writing the gpt header failed (disk write guard?)", cap);
        return false;
    }

    if (p->mode != KIN_PLAN_APPEND) {
        uint8_t* mbr = (uint8_t*)KernelHeap::Alloc(d->ssz);
        if (!mbr) {
            KernelHeap::Free(gp.entries);
            s_cpy(why, "out of memory writing the protective mbr", cap);
            return false;
        }
        memset(mbr, 0, d->ssz);
        MbrEnt* e = (MbrEnt*)(mbr + 446);
        e->type = 0xEE;
        e->first_lba = 1;
        uint64_t mbr_sectors = d->total_lba - 1;
        if (d->ssz > 512) mbr_sectors = (d->bytes / 512ull) - 1;
        if (mbr_sectors > 0xFFFFFFFFull) mbr_sectors = 0xFFFFFFFFull;
        e->sectors = (uint32_t)mbr_sectors;
        mbr[510] = 0x55;
        mbr[511] = 0xAA;
        w = disk_write(d->dev, 0, d->ssz, mbr);
        KernelHeap::Free(mbr);
        if (!w) {
            KernelHeap::Free(gp.entries);
            s_cpy(why, "writing the protective mbr failed (disk write guard?)", cap);
            return false;
        }
    }

    w = disk_flush(d);
    KernelHeap::Free(gp.entries);
    if (!w) { s_cpy(why, "the disk did not confirm the new partition table", cap); return false; }

    // read the primary header back and check the crc.
    uint8_t* chk = (uint8_t*)KernelHeap::Alloc(d->ssz);
    if (chk) {
        bool rok = BlockDev::Read(d->dev, 1, 1, chk);
        GptHdr* h = (GptHdr*)chk;
        uint32_t want = h->hcrc;
        h->hcrc = 0;
        bool crc_ok = rok && mem_eq(h->sig, "EFI PART", 8) && crc32(chk, sizeof(GptHdr)) == want;
        KernelHeap::Free(chk);
        if (!crc_ok) {
            s_cpy(why, "gpt verification failed after writing", cap);
            return false;
        }
    }
    return true;
}

// a free slot in the entry array, asked before the plan promises a new entry
bool gpt_free_entry(const DiskX* d) {
    const GptHdr* h = &d->gpt;
    if (!d->gpt_ok || h->esize < 128 || h->esize > 512 || !h->nentries || h->nentries > MAX_GPT_ENTRIES) return false;
    uint32_t bytes = h->nentries * h->esize;
    uint8_t* ent = (uint8_t*)KernelHeap::Alloc(bytes);
    if (!ent) return false;
    bool found = false;
    if (BlockDev::ReadBytes(d->dev, h->entries_lba * (uint64_t)d->ssz, bytes, ent))
        for (uint32_t i = 0; i < h->nentries && !found; i++) found = guid_zero(((GptEnt*)(ent + (uint64_t)i * h->esize))->type);
    KernelHeap::Free(ent);
    return found;
}

// writes the entries (freed here) and both headers, the backup copy first and safe before the
// other one is touched
bool write_gpt_entries(const DiskX* d, uint8_t* ent, uint32_t entries_bytes, char* why, int cap) {
    const GptHdr* h = &d->gpt;
    uint32_t ecrc = crc32(ent, entries_bytes);
    uint32_t entry_sectors = (entries_bytes + d->ssz - 1) / d->ssz;
    uint64_t backup_lba = h->backup_lba;
    uint64_t backup_entries_lba = backup_lba > entry_sectors + 1 ? backup_lba - entry_sectors : 0;
    if (!backup_entries_lba || backup_lba >= d->total_lba) {
        KernelHeap::Free(ent);
        s_cpy(why, "the backup gpt has no room", cap);
        return false;
    }
    ext_arm(d->dev);
    bool armed = ext_add(d->ssz, h->entries_lba, h->entries_lba + entry_sectors - 1) &&
                 ext_add(d->ssz, backup_entries_lba, backup_entries_lba + entry_sectors - 1) &&
                 ext_add(d->ssz, backup_lba, backup_lba) &&
                 ext_add(d->ssz, 1, 1) && ext_clear_of_parts(d);
    if (!armed) {
        ext_disarm();
        KernelHeap::Free(ent);
        s_cpy(why, "the partition table area overlaps a partition; refusing to write", cap);
        return false;
    }
    bool w = disk_write(d->dev, backup_entries_lba * (uint64_t)d->ssz, entries_bytes, ent);   // same order as write_gpt
    if (!w) {
        ext_disarm();
        KernelHeap::Free(ent);
        s_cpy(why, "writing the gpt entries failed (disk write guard?)", cap);
        return false;
    }
    GptHdr primary, backup;
    fill_header(&primary, 1, backup_lba, h->first_usable, h->last_usable, d->disk_guid,
                h->entries_lba, h->nentries, h->esize, ecrc);
    fill_header(&backup, backup_lba, 1, h->first_usable, h->last_usable, d->disk_guid,
                backup_entries_lba, h->nentries, h->esize, ecrc);
    w = disk_write(d->dev, backup_lba * (uint64_t)d->ssz, sizeof(backup), &backup);
    if (w) w = disk_flush(d);   // the other copy is only touched once this one is safe
    if (w) w = disk_write(d->dev, h->entries_lba * (uint64_t)d->ssz, entries_bytes, ent);
    if (w) w = disk_write(d->dev, (uint64_t)d->ssz, sizeof(primary), &primary);
    ext_disarm();
    KernelHeap::Free(ent);
    if (!w) { s_cpy(why, "writing the gpt header failed (disk write guard?)", cap); return false; }
    if (!disk_flush(d)) { s_cpy(why, "the disk did not confirm the new partition table", cap); return false; }
    return true;
}

// add ONE gpt entry (KURONO-DATA) to an existing gpt: every other entry, the
// disk guid and the usable bounds stay byte for byte; only the entry array (the
// new slot and its crc) and the two headers (new entries crc) are written.
// own_first/own_last: a reinstall also gives KURONO's own entry a new last lba.
bool write_gpt_data_entry(const DiskX* d, uint64_t first, uint64_t last,
                          const uint8_t guid[16], char* why, int cap,
                          uint64_t own_first = 0, uint64_t own_old = 0, uint64_t own_last = 0) {
    const GptHdr* h = &d->gpt;
    if (d->scheme != KIN_SCHEME_GPT || !d->gpt_ok || h->esize < 128 || h->esize > 512 ||
        h->nentries == 0 || h->nentries > MAX_GPT_ENTRIES) {
        s_cpy(why, "the disk has no readable gpt", cap);
        return false;
    }
    uint32_t entries_bytes = h->nentries * h->esize;
    uint8_t* ent = (uint8_t*)KernelHeap::Alloc(entries_bytes);
    if (!ent) { s_cpy(why, "out of memory reading the gpt", cap); return false; }
    if (!BlockDev::ReadBytes(d->dev, h->entries_lba * (uint64_t)d->ssz, entries_bytes, ent)) {
        KernelHeap::Free(ent);
        s_cpy(why, "could not read the gpt entries", cap);
        return false;
    }
    int slot = -1;
    int own = 0;
    for (uint32_t i = 0; i < h->nentries; i++) {
        GptEnt* e = (GptEnt*)(ent + (uint64_t)i * h->esize);
        if (guid_zero(e->type)) { if (slot < 0) slot = (int)i; continue; }
        if (own_last && e->first == own_first && e->last == own_old) { e->last = own_last; own++; }
    }
    if (slot < 0 || (own_last && own != 1)) {
        KernelHeap::Free(ent);
        s_cpy(why, slot < 0 ? "the gpt has no free entry for KURONO-DATA" : "the KURONO entry changed while the install was starting", cap);
        return false;
    }
    uint8_t* raw = ent + (uint64_t)slot * h->esize;
    memset(raw, 0, h->esize);
    GptEnt* e = (GptEnt*)raw;
    memcpy(e->type, GUID_LINUX_FS, 16);
    memcpy(e->unique, guid, 16);
    e->first = first;
    e->last = last;
    e->attrs = 0;
    utf16_set(e->name, 36, DATA_NAME);
    return write_gpt_entries(d, ent, entries_bytes, why, cap);
}

// fat32 writer

struct FatDir {
    uint32_t cluster;
    uint8_t* buf;
    int      used;
};

struct FatVol {
    int      dev;
    uint32_t ssz;
    uint64_t part_lba;
    uint32_t total_sectors;
    uint32_t reserved;
    uint32_t spc;
    uint32_t num_fats;
    uint32_t fat_sectors;
    uint32_t cluster_bytes;
    uint32_t clusters;
    uint32_t next;
    uint32_t free_clusters;
    uint64_t data_off;
    uint64_t fat_off;
    uint8_t* fat;
    uint32_t fat_bytes;
    uint8_t* zero;
    uint32_t zero_bytes;
    FatDir   dirs[8];
    int      ndirs;
    bool     recov;   // the KRECOVERY volume: its own label
};

uint64_t fat_cluster_off(const FatVol* f, uint32_t c) {
    return f->data_off + (uint64_t)(c - 2) * f->cluster_bytes;
}

bool fat_write(FatVol* f, uint64_t off, uint32_t len, const void* buf) {
    return disk_write(f->dev, f->part_lba * (uint64_t)f->ssz + off, len, buf);
}

bool fat_zero(FatVol* f, uint64_t off, uint64_t len) {
    if (!f->zero) return false;
    while (len > 0) {
        uint32_t n = (len > f->zero_bytes) ? f->zero_bytes : (uint32_t)len;
        if (!fat_write(f, off, n, f->zero)) return false;
        off += n;
        len -= n;
    }
    return true;
}

void fat_set(FatVol* f, uint32_t c, uint32_t v) {
    if (!f->fat || c >= f->clusters + 2) return;
    wr32(f->fat + (uint64_t)c * 4, v & 0x0FFFFFFFu);
}

uint32_t fat_get(FatVol* f, uint32_t c) {
    if (!f->fat || c >= f->clusters + 2) return FAT_EOC;
    return rd32(f->fat + (uint64_t)c * 4) & 0x0FFFFFFFu;
}

uint32_t fat_alloc_run(FatVol* f, uint32_t n) {
    if (n == 0) return 0;
    if ((uint64_t)f->next + n > (uint64_t)f->clusters + 2) return 0;
    uint32_t start = f->next;
    for (uint32_t i = 0; i < n; i++)
        fat_set(f, start + i, (i + 1 == n) ? FAT_EOC : (start + i + 1));
    f->next += n;
    if (f->free_clusters >= n) f->free_clusters -= n;
    return start;
}

void short_name(const char* src, uint8_t out[11]) {
    for (int i = 0; i < 11; i++) out[i] = ' ';
    if (!src) return;
    int last_dot = -1;
    for (int i = 0; src[i]; i++) if (src[i] == '.') last_dot = i;
    int di = 0, ei = 8;
    bool ext = false;
    for (int i = 0; src[i]; i++) {
        if (i == last_dot) { ext = true; continue; }
        char c = src[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '~') {
            if (!ext && di < 8) out[di++] = (uint8_t)c;
            else if (ext && ei < 11) out[ei++] = (uint8_t)c;
        }
    }
}

FatDir* fat_dir_new(FatVol* f, uint32_t cluster) {
    if (f->ndirs >= (int)(sizeof(f->dirs) / sizeof(f->dirs[0]))) return nullptr;
    FatDir* d = &f->dirs[f->ndirs];
    d->cluster = cluster;
    d->used = 0;
    d->buf = (uint8_t*)KernelHeap::Alloc(f->cluster_bytes);
    if (!d->buf) return nullptr;
    memset(d->buf, 0, f->cluster_bytes);
    f->ndirs++;
    return d;
}

FatDir* fat_dir_find(FatVol* f, uint32_t cluster) {
    for (int i = 0; i < f->ndirs; i++) if (f->dirs[i].cluster == cluster) return &f->dirs[i];
    return nullptr;
}

void fat_entry(uint8_t* e, const uint8_t name[11], uint8_t attr, uint32_t cluster, uint32_t size) {
    memset(e, 0, 32);
    memcpy(e, name, 11);
    e[11] = attr;
    wr16(e + 20, (uint16_t)(cluster >> 16));
    wr16(e + 26, (uint16_t)(cluster & 0xFFFF));
    wr32(e + 28, size);
    wr16(e + 14, 0);
    wr16(e + 16, (uint16_t)(((2026 - 1980) << 9) | (1 << 5) | 1));
    wr16(e + 18, (uint16_t)(((2026 - 1980) << 9) | (1 << 5) | 1));
    wr16(e + 22, 0);
    wr16(e + 24, (uint16_t)(((2026 - 1980) << 9) | (1 << 5) | 1));
}

bool fat_dir_add(FatVol* f, FatDir* d, const char* name, uint8_t attr,
                 uint32_t cluster, uint32_t size) {
    if (!d || d->used < 0 || d->used + 32 > (int)f->cluster_bytes) return false;
    uint8_t nm[11];
    short_name(name, nm);
    fat_entry(d->buf + d->used, nm, attr, cluster, size);
    d->used += 32;
    return true;
}

bool fat_dir_dots(FatVol* f, FatDir* d, uint32_t parent_cluster) {
    uint8_t dot[11];
    for (int i = 0; i < 11; i++) dot[i] = ' ';
    dot[0] = '.';
    fat_entry(d->buf, dot, 0x10, d->cluster, 0); d->used += 32;
    dot[1] = '.';
    uint32_t dotdot = (parent_cluster == 2) ? 0 : parent_cluster;
    fat_entry(d->buf + d->used, dot, 0x10, dotdot, 0); d->used += 32;
    (void)f;
    return true;
}

bool fat_mkdir(FatVol* f, FatDir* parent, const char* name, uint32_t parent_cluster, FatDir** out) {
    uint32_t c = fat_alloc_run(f, 1);
    if (!c) return false;
    FatDir* d = fat_dir_new(f, c);
    if (!d) return false;
    if (!fat_dir_dots(f, d, parent_cluster ? parent_cluster : 0)) return false;
    if (!fat_dir_add(f, parent, name, 0x10, c, 0)) return false;
    if (out) *out = d;
    return true;
}

// pct..pct+span is this file's share of the progress bar
bool fat_file_zero(FatVol* f, FatDir* dir, const char* name, uint64_t bytes,
                   uint32_t pct, uint32_t span, InstallerDisk::Progress* prog, char* why, int cap) {
    if (bytes == 0) return fat_dir_add(f, dir, name, 0x20, 0, 0);
    uint32_t need = (uint32_t)((bytes + f->cluster_bytes - 1) / f->cluster_bytes);
    uint32_t first = fat_alloc_run(f, need);
    if (!first) {
        s_cpy(why, "the new partition is too small for the requested file", cap);
        return false;
    }
    for (uint32_t i = 0; i < need; i++) {
        if (fat_get(f, first + i) != ((i + 1 == need) ? FAT_EOC : first + i + 1)) {
            s_cpy(why, "internal fat allocation is not contiguous", cap);
            return false;
        }
    }
    uint64_t off = fat_cluster_off(f, first);
    uint64_t left = bytes;
    uint64_t done = 0;
    IoRelax relax(f->dev);
    while (left > 0) {
        uint32_t n = (left > f->zero_bytes) ? f->zero_bytes : (uint32_t)left;
        if (!fat_write(f, off, n, f->zero)) {
            s_cpy(why, "writing the zero filled file failed", cap);
            return false;
        }
        off += n;
        left -= n;
        done += n;
        if (prog && prog->fn && (done % (32ull * MIB)) < f->zero_bytes) {
            uint32_t p = pct;
            if (bytes > 0) p = pct + (uint32_t)((done * span) / bytes);
            prog->fn(p, nullptr, prog->ctx);   // the stage stays the file being made
        }
    }
    return fat_dir_add(f, dir, name, 0x20, first, (uint32_t)(bytes > 0xFFFFFFFFull ? 0xFFFFFFFFu : bytes));
}

bool fat_file_data(FatVol* f, FatDir* dir, const char* name, const uint8_t* data,
                   uint32_t len, char* why, int cap) {
    if (len == 0) return fat_dir_add(f, dir, name, 0x20, 0, 0);
    uint32_t need = (len + f->cluster_bytes - 1) / f->cluster_bytes;
    uint32_t first = fat_alloc_run(f, need);
    if (!first) {
        s_cpy(why, "the new partition is too small for the efi loader", cap);
        return false;
    }
    uint64_t off = fat_cluster_off(f, first);
    uint32_t left = len;
    const uint8_t* p = data;
    while (left > 0) {
        uint32_t n = (left > 1u * MIB) ? (uint32_t)(1u * MIB) : left;
        if (!fat_write(f, off, n, p)) {
            s_cpy(why, "writing the efi loader failed", cap);
            return false;
        }
        off += n;
        p += n;
        left -= n;
    }
    uint32_t tail = len % f->cluster_bytes;
    if (tail) {
        uint32_t pad = f->cluster_bytes - tail;
        if (!fat_zero(f, off, pad)) {
            s_cpy(why, "zeroing the efi loader tail failed", cap);
            return false;
        }
    }
    return fat_dir_add(f, dir, name, 0x20, first, len);
}

bool fat_finish(FatVol* f, char* why, int cap) {
    for (int i = 0; i < f->ndirs; i++) {
        FatDir* d = &f->dirs[i];
        if (!fat_write(f, fat_cluster_off(f, d->cluster), f->cluster_bytes, d->buf)) {
            s_cpy(why, "writing a fat directory failed", cap);
            return false;
        }
    }
    for (uint32_t i = 0; i < f->num_fats; i++) {
        if (!fat_write(f, f->fat_off + (uint64_t)i * f->fat_bytes, f->fat_bytes, f->fat)) {
            s_cpy(why, "writing the fat table failed", cap);
            return false;
        }
    }
    // fsinfo sectors report the free count and the next free cluster.
    uint8_t* si = (uint8_t*)KernelHeap::Alloc(f->ssz);
    if (!si) {
        s_cpy(why, "out of memory writing fat metadata", cap);
        return false;
    }
    memset(si, 0, f->ssz);
    wr32(si + 0, 0x41615252u);
    wr32(si + 484, 0x61417272u);
    wr32(si + 488, f->free_clusters);
    wr32(si + 492, f->next);
    wr32(si + 508, 0xAA550000u);
    bool w = fat_write(f, (uint64_t)1 * f->ssz, f->ssz, si);
    if (w) w = fat_write(f, (uint64_t)7 * f->ssz, f->ssz, si);
    KernelHeap::Free(si);
    if (!w) {
        s_cpy(why, "writing the fat fsinfo failed", cap);
        return false;
    }
    return true;
}

void fat_boot_sector(FatVol* f, uint8_t* bs) {
    memset(bs, 0, f->ssz);
    bs[0] = 0xEB; bs[1] = 0x3C; bs[2] = 0x90;
    memcpy(bs + 3, "MSWIN4.1", 8);
    wr16(bs + 11, (uint16_t)f->ssz);
    bs[13] = (uint8_t)f->spc;
    wr16(bs + 14, (uint16_t)f->reserved);
    bs[16] = (uint8_t)f->num_fats;
    wr16(bs + 17, 0);
    wr16(bs + 19, 0);
    bs[21] = 0xF8;
    wr16(bs + 22, 0);
    wr16(bs + 24, 63);
    wr16(bs + 26, 255);
    wr32(bs + 28, (uint32_t)(f->part_lba > 0xFFFFFFFFull ? 0 : f->part_lba));
    wr32(bs + 32, f->total_sectors);
    wr32(bs + 36, f->fat_sectors);
    wr16(bs + 40, 0);
    wr16(bs + 42, 0);
    wr32(bs + 44, 2);
    wr16(bs + 48, 1);
    wr16(bs + 50, 6);
    bs[64] = 0x80;
    bs[66] = 0x29;
    uint8_t guid[16];
    make_guid(guid);
    uint32_t volid = (uint32_t)(rd64(guid) ^ (rd64(guid + 8) << 1));
    wr32(bs + 67, volid);
    memcpy(bs + 71, f->recov ? "KRECOVERY  " : "KURONO     ", 11);
    memcpy(bs + 82, "FAT32   ", 8);
    bs[510] = 0x55;
    bs[511] = 0xAA;
}

bool fat_boot_write(FatVol* f, char* why, int cap) {
    uint8_t* bs = (uint8_t*)KernelHeap::Alloc(f->ssz);
    if (!bs) {
        s_cpy(why, "out of memory writing the fat boot sector", cap);
        return false;
    }
    fat_boot_sector(f, bs);
    bool ok = fat_write(f, 0, f->ssz, bs);
    if (ok) ok = fat_write(f, (uint64_t)6 * f->ssz, f->ssz, bs);
    KernelHeap::Free(bs);
    if (!ok) s_cpy(why, "writing the fat boot sector failed", cap);
    return ok;
}

bool fat_format(FatVol* f, int dev, uint32_t ssz, uint64_t part_lba,
                uint32_t total_sectors, char* why, int cap) {
    memset(f, 0, sizeof(*f));
    if (ssz != 512 && ssz != 4096) {
        s_cpy(why, "unsupported sector size for fat32", cap);
        return false;
    }
    if (total_sectors < 32768u) {
        s_cpy(why, "the new partition is too small for fat32", cap);
        return false;
    }
    f->dev = dev;
    f->ssz = ssz;
    f->part_lba = part_lba;
    f->total_sectors = total_sectors;
    f->reserved = 32u;   // both 512 and 4K: boot/FSInfo/backup boots and the marker sector 12
    f->num_fats = 2;
    uint32_t spc;
    if (ssz == 512) {
        spc = 8;   // 4k clusters
        while (spc > 1) {
            uint32_t fat = 1;
            uint32_t clusters = 0;
            for (int it = 0; it < 8; it++) {
                uint32_t data = total_sectors - f->reserved - 2u * fat;
                clusters = data / spc;
                uint32_t need = (uint32_t)(((uint64_t)(clusters + 2) * 4 + ssz - 1) / ssz);
                if (need <= fat) break;
                fat = need;
            }
            if (clusters >= 65525u) break;
            spc /= 2;
        }
    } else {
        spc = 1;
    }
    f->spc = spc;
    f->cluster_bytes = ssz * spc;
    if (f->cluster_bytes > 65536u) {
        s_cpy(why, "unsupported fat cluster size", cap);
        return false;
    }
    uint32_t fat = 1;
    uint32_t clusters = 0;
    for (int it = 0; it < 12; it++) {
        uint32_t data = total_sectors - f->reserved - 2u * fat;
        clusters = data / spc;
        uint32_t need = (uint32_t)(((uint64_t)(clusters + 2) * 4 + ssz - 1) / ssz);
        if (need <= fat) break;
        fat = need;
    }
    f->fat_sectors = fat;
    f->fat_bytes = fat * ssz;
    f->clusters = clusters;
    f->fat_off = (uint64_t)f->reserved * ssz;
    f->data_off = (uint64_t)(f->reserved + f->num_fats * fat) * ssz;
    if (f->clusters < 4096u) {
        s_cpy(why, "the new partition is too small for fat32", cap);
        return false;
    }
    f->fat = (uint8_t*)KernelHeap::Alloc(f->fat_bytes);
    if (!f->fat) {
        s_cpy(why, "out of memory for the fat table", cap);
        return false;
    }
    memset(f->fat, 0, f->fat_bytes);
    f->zero_bytes = 1u * MIB;
    f->zero = (uint8_t*)KernelHeap::Alloc(f->zero_bytes);
    if (!f->zero) {
        KernelHeap::Free(f->fat);
        f->fat = nullptr;
        s_cpy(why, "out of memory for the fat writer", cap);
        return false;
    }
    memset(f->zero, 0, f->zero_bytes);
    f->next = 2;
    f->free_clusters = f->clusters;
    fat_set(f, 0, 0x0FFFFFF8u);
    fat_set(f, 1, 0x0FFFFFFFu);

    // clear the reserved area except sector 12 (the install marker) and both tables, then
    // lay down the boot sector and its backup. leftover tables under a new boot sector
    // would make a cut install look like another system's volume.
    bool cleared = fat_zero(f, 0, (uint64_t)kMarkerSector * ssz);
    if (cleared && f->reserved > kMarkerSector + 1)
        cleared = fat_zero(f, (uint64_t)(kMarkerSector + 1) * ssz,
                           (uint64_t)(f->reserved - kMarkerSector - 1) * ssz);
    if (!cleared || !fat_zero(f, f->fat_off, (uint64_t)f->num_fats * f->fat_bytes) ||
        !fat_boot_write(f, why, cap)) {
        KernelHeap::Free(f->zero);
        KernelHeap::Free(f->fat);
        f->zero = nullptr; f->fat = nullptr;
        return false;
    }

    // root directory is cluster 2.
    uint32_t root = fat_alloc_run(f, 1);
    if (root != 2) {
        s_cpy(why, "internal fat root cluster mismatch", cap);
        return false;
    }
    if (!fat_zero(f, fat_cluster_off(f, 2), f->cluster_bytes)) {
        s_cpy(why, "clearing the fat root directory failed", cap);
        return false;
    }
    FatDir* d = fat_dir_new(f, 2);
    if (!d) {
        s_cpy(why, "out of memory for the fat root directory", cap);
        return false;
    }
    return true;
}

void fat_free(FatVol* f) {
    for (int i = 0; i < f->ndirs; i++) if (f->dirs[i].buf) KernelHeap::Free(f->dirs[i].buf);
    if (f->fat) KernelHeap::Free(f->fat);
    if (f->zero) KernelHeap::Free(f->zero);
    memset(f, 0, sizeof(*f));
}

// install phases

void progress(InstallerDisk::Progress* p, uint32_t pct, const char* stage) {
    if (p && p->fn) p->fn(pct, stage, p->ctx);
}

bool payload_size(const uint8_t* a, const uint8_t* b, uint32_t* out) {
    if (!a || !b || b <= a) return false;
    uint64_t n = (uint64_t)(b - a);
    if (n == 0 || n > 0xFFFFFFFFull) return false;
    *out = (uint32_t)n;
    return true;
}

uint32_t payload_bytes(const uint8_t* a, const uint8_t* b) {
    uint32_t n = 0;
    payload_size(a, b, &n);
    return n;
}

// true when the EFI loader is file-mode and reads \KURONO.ELF, rather than embedded. the loader
// sizes differ 500x, so size is the test, and the file must exist. gates reserve and write.
bool installer_file_kernel() {
    uint32_t klen = 0;
    installer_kernel_payload(&klen);
    return payload_bytes(_binary_kurono_installer_efi_efi_start,
                         _binary_kurono_installer_efi_efi_end) < (1u << 20) && klen > 0;
}

// a file-mode setup loader (small) with no module and nothing linked: the
// installed disk would have no kernel to start, so refuse before any write.
bool installer_kernel_missing() {
    uint32_t klen = 0;
    installer_kernel_payload(&klen);
    return klen == 0 &&
           payload_bytes(_binary_kurono_installer_efi_efi_start,
                         _binary_kurono_installer_efi_efi_end) < (1u << 20);
}

// the system pack files: user programs, the firefox runtime, kld-acpi and the
// recovery toolbox. the daily kernel (kurono_base.elf) does not link them and
// reads them from the KURONO root; the installer kernel does, and writes each
// one it carries onto the new partition. names are the root files' 8.3 names.
struct PackFile { const char* name; const uint8_t* start; const uint8_t* end; };
const PackFile g_pack_files[] = {
    { "BASH.ELF", _binary_bash_elf_start, _binary_bash_elf_end },
    { "GIT.ELF", _binary_git_elf_start, _binary_git_elf_end },
    { "GITHTTP.ELF", _binary_githttp_elf_start, _binary_githttp_elf_end },
    { "CURL.ELF", _binary_curl_elf_start, _binary_curl_elf_end },
    { "MUSLLIBC.SO", _binary_musl_libc_so_start, _binary_musl_libc_so_end },
    { "KUICALC.ELF", _binary_kui_calculator_elf_start, _binary_kui_calculator_elf_end },
    { "KUICLOCK.ELF", _binary_kui_clock_elf_start, _binary_kui_clock_elf_end },
    { "KUICAM.ELF", _binary_kui_camera_elf_start, _binary_kui_camera_elf_end },
    { "KUIEDIT.ELF", _binary_kui_texteditor_elf_start, _binary_kui_texteditor_elf_end },
    { "KUIFILE.ELF", _binary_kui_files_elf_start, _binary_kui_files_elf_end },
    { "KUITASK.ELF", _binary_kui_taskmgr_elf_start, _binary_kui_taskmgr_elf_end },
    { "KUIMEDIA.ELF", _binary_kui_mediaplayer_elf_start, _binary_kui_mediaplayer_elf_end },
    { "KUIDENJI.ELF", _binary_kui_denji_elf_start, _binary_kui_denji_elf_end },
    { "KUITERM.ELF", _binary_kui_terminal_elf_start, _binary_kui_terminal_elf_end },
    { "KUISETT.ELF", _binary_kui_settings_elf_start, _binary_kui_settings_elf_end },
    { "KUIINST.ELF", _binary_kui_installer_elf_start, _binary_kui_installer_elf_end },
    { "KLDACPI.ELF", _binary_kld_acpi_elf_start, _binary_kld_acpi_elf_end },
    { "KLKL.ELF", _binary_klkl_elf_start, _binary_klkl_elf_end },
    { "FFMPEG.ELF", _binary_ffmpeg_elf_start, _binary_ffmpeg_elf_end },
    { "RTOOLS.TAR", _binary_recovery_tools_tar_start, _binary_recovery_tools_tar_end },
    { "XKB.TAR", _binary_kurono_xkb_start, _binary_kurono_xkb_end },
    { "FONTS.TAR", _binary_kurono_fonts_start, _binary_kurono_fonts_end },
    { "EMOJI.PAK", _binary_kurono_emojipak_start, _binary_kurono_emojipak_end },
    { "FALLBK.PAK", _binary_kurono_fallbkpak_start, _binary_kurono_fallbkpak_end },
    { "NOTOEMJI.TTF", _binary_kurono_notoemoji_start, _binary_kurono_notoemoji_end },
    { "NSSLIB.TAR", _binary_kurono_nsslibs_start, _binary_kurono_nsslibs_end },
    { "ICUDT.DAT", _binary_kurono_icudt_start, _binary_kurono_icudt_end },
    { "PIXBUF.SO", _binary_kurono_pixbuf_start, _binary_kurono_pixbuf_end },
    { "PRINTRT.TAR", _binary_printrt_tar_start, _binary_printrt_tar_end },
    { "KCASTD.ELF", _binary_kcastd_elf_start, _binary_kcastd_elf_end },
    { "KPW.SO", _binary_kpw_so_start, _binary_kpw_so_end },
    { "FFAVC.SO", _binary_ffavc_so_start, _binary_ffavc_so_end },
    { "FFAVU.SO", _binary_ffavu_so_start, _binary_ffavu_so_end },
    { "FBEND.PIC", _binary_fault_BEND_start, _binary_fault_BEND_end },
    { "FDOOR.PIC", _binary_fault_DOOR_start, _binary_fault_DOOR_end },
    { "FSHELTER.PIC", _binary_fault_SHELTER_start, _binary_fault_SHELTER_end },
    { "FPOOL.PIC", _binary_fault_POOL_start, _binary_fault_POOL_end },
};
const int PACK_FILE_N = (int)(sizeof(g_pack_files) / sizeof(g_pack_files[0]));

// optional setup module in the makefile's WALL_FILES order.
const char* const wall_names[] = {
    "WINKL.BGR", "WINKD.BGR", "WPRESSL.BGR", "WPRESSD.BGR",
    "WSTILLL.BGR", "WSTILLD.BGR", "WSIGNALL.BGR", "WSIGNALD.BGR",
    "WSORBETL.BGR", "WSORBETD.BGR", "WOBSERVL.BGR", "WOBSERVD.BGR"
};
constexpr uint32_t WALL_BYTES = 1440u * 900 * 3;
constexpr int WALL_N = sizeof(wall_names) / sizeof(*wall_names);
const uint8_t* wall_payload() {
    if (g_wall_module_len != WALL_BYTES * WALL_N) return nullptr;
    return (const uint8_t*)PMM::PhysToVirt(g_wall_module_phys);
}

// bytes the pack files take on the new volume, with a cluster of slack each.
uint64_t setup_clip_bytes() {
    const uint8_t* gs = _binary_setup_g2560x1600_kvd_start; const uint8_t* ge = _binary_setup_g2560x1600_kvd_end;
    const uint8_t* bs = _binary_setup_b2560x1600_kvd_start; const uint8_t* be = _binary_setup_b2560x1600_kvd_end;
    uint64_t n = 0;
    if (gs && ge > gs) n += (uint64_t)(ge - gs);
    if (bs && be > bs) n += (uint64_t)(be - bs);
    return n;
}

// a padded driver set name as the dotted 8.3 name fat_file_data takes.
void drvset_name(const char name83[11], char out[13]) {
    int n = 0;
    for (int i = 0; i < 8 && name83[i] != ' '; i++) out[n++] = name83[i];
    int e = 8;
    while (e < 11 && name83[e] == ' ') e++;
    if (e < 11) {
        out[n++] = '.';
        for (; e < 11 && name83[e] != ' '; e++) out[n++] = name83[e];
    }
    out[n] = 0;
}

uint64_t pack_files_bytes() {
    uint64_t t = wall_payload() ? WALL_N * (WALL_BYTES + 65536ull) : 0;
    for (int i = 0; i < PACK_FILE_N; i++) {
        uint32_t n = payload_bytes(g_pack_files[i].start, g_pack_files[i].end);
        if (n) t += n + 64ull * 1024ull;
    }
    int dn = DriverSet::Count();
    for (int i = 0; i < dn; i++) {
        char n83[12];
        const uint8_t* d = nullptr;
        uint32_t n = 0;
        if (DriverSet::At(i, n83, &d, &n) && n) t += n + 64ull * 1024ull;
    }
    return t;
}

// the wifi firmware the ISO carries and this machine needs, written under FIRMWARE with the same
// layout and manifest that Settings uses. an installed or resumed system needs no network.
void upper83i(const char* s, char* out, int mx) {   // local copy (linux_get.cpp has one too)
    int i = 0;
    for (; s[i] && i < mx - 1; i++) out[i] = (s[i] >= 'a' && s[i] <= 'z') ? (char)(s[i] - 32) : s[i];
    out[i] = 0;
}

// the store 8.3 name of one blob index, "LGnnnnnn.BIN" (6 digits).
void fw_store83(int idx, char* out, int mx) {
    char num[8];
    for (int k = 5; k >= 0; k--) { num[k] = (char)('0' + idx % 10); idx /= 10; }
    num[6] = 0;
    s_cpy(out, "LG", mx); s_cat(out, num, mx); s_cat(out, ".BIN", mx);
}

struct FwCopyItem { const char* name; const char* family; uint32_t size; const char* sha; int blob; };
int fw_copy_plan(FwCopyItem* out, int max) {
    const char* nm[96]; const char* fam[96]; uint32_t sz[96]; const char* sh[96]; int bl[96];
    int n = LinuxGet::CarriedPlan(nm, fam, sz, sh, bl, max < 96 ? max : 96);
    int k = 0;
    for (int i = 0; i < n; i++) {
        uint8_t* d = WiFiFw::Read(nm[i], nullptr);
        if (!d) continue;
        KernelHeap::Free(d);
        if (k < max) { out[k].name = nm[i]; out[k].family = fam[i]; out[k].size = sz[i]; out[k].sha = sh[i]; out[k].blob = bl[i]; k++; }
    }
    return k;
}

// the bytes the firmware copy adds to a fresh volume: each file padded to a
// cluster (4 KiB) plus a manifest per family with a cluster of slack.
uint64_t firmware_bytes() {
    FwCopyItem it[96];
    int n = fw_copy_plan(it, 96);
    if (n <= 0) return 0;
    uint64_t t = 0;
    const char* lastfam[8]; int nf = 0;
    t += 4096;   // the FIRMWARE/ directory itself
    for (int i = 0; i < n; i++) {
        t += (((uint64_t)it[i].size + 4095) & ~4095ull) + 4096;
        if (it[i].family[0]) {
            bool seen = false;
            for (int q = 0; q < nf; q++) if (lastfam[q] == it[i].family) seen = true;
            if (!seen) { if (nf < 8) lastfam[nf++] = it[i].family; t += 32ull * 1024ull; }
        }
    }
    return t;
}

// write the carried firmware to the fresh volume, families instead of a flat
// set so write_firmware() can write each MANIFEST.TXT once. returns false on a
// disk failure (a missing carried file is skipped, the download fills it).
bool write_firmware(FatVol* fv, FatDir* root, char* why, int cap) {
    FwCopyItem it[96];
    int n = fw_copy_plan(it, 96);
    if (n <= 0) return true;                         // nothing carried for this machine
    struct FamDir { const char* family; FatDir* dir; };
    FamDir fd[8]; int nf = 0;
    // the manifest text per family, built as we go
    struct FamMan { const char* family; FatDir* dir; char* txt; int used; };
    static const int MCAP = 32 * 1024;
    FamMan mm[8]; int nm_ = 0;
    // everything lives under FIRMWARE/ at the root, exactly as linux_get.cpp
    // writes it and kld_fw.cpp reads it (store_path "/firmware/<family>/...").
    FatDir* fwdir = nullptr;
    if (!fat_mkdir(fv, root, "FIRMWARE", 0, &fwdir)) {
        s_cpy(why, "could not create the FIRMWARE directory", cap);
        return false;
    }
    for (int i = 0; i < n; i++) {
        uint32_t got = 0;
        uint8_t* data = WiFiFw::Read(it[i].name, &got);
        if (!data) continue;
        bool ok;
        char s83[16];
        if (!it[i].family[0]) {
            // same rule as src/system/linux_get.cpp: regulatory.db -> DB, .p7s -> P7S
            const char* nm83 = s_eq(it[i].name, "regulatory.db") ? "REGULATO.DB" : "REGULATO.P7S";
            ok = fat_file_data(fv, fwdir, nm83, data, got, why, cap);
        } else {
            FatDir* dd = nullptr;
            for (int q = 0; q < nf; q++) if (fd[q].family == it[i].family) dd = fd[q].dir;
            if (!dd) {
                char famu[16]; upper83i(it[i].family, famu, sizeof(famu));
                if (nf >= 8 || !fat_mkdir(fv, fwdir, famu, fwdir->cluster, &dd)) {
                    KernelHeap::Free(data);
                    s_cpy(why, "could not create the FIRMWARE directory", cap);
                    return false;
                }
                fd[nf].family = it[i].family; fd[nf].dir = dd; nf++;
            }
            fw_store83(it[i].blob, s83, sizeof(s83));
            ok = fat_file_data(fv, dd, s83, data, got, why, cap);
            // one manifest per family: header + a line per carried file
            FamMan* m = nullptr;
            for (int q = 0; q < nm_; q++) if (mm[q].family == it[i].family) m = &mm[q];
            if (!m) {
                m = &mm[nm_++];
                m->family = it[i].family; m->dir = dd;
                m->txt = (char*)KernelHeap::Alloc(MCAP);
                m->used = 0;
                if (m->txt) {
                    s_cpy(m->txt, "# kld firmware store, written by the kurono setup from linux-firmware ",
                          MCAP);
                    s_cat(m->txt, LG_FW_TAG, MCAP);
                    s_cat(m->txt, "\n# name store size sha256\n", MCAP);
                    m->used = (int)s_len(m->txt);
                }
            }
            if (m && m->txt && m->used + 200 < MCAP) {
                s_cat(m->txt, it[i].name, MCAP);
                s_cat(m->txt, " ", MCAP); s_cat(m->txt, s83, MCAP);
                s_cat(m->txt, " ", MCAP); s_num(m->txt, (uint64_t)it[i].size, MCAP);
                s_cat(m->txt, " ", MCAP); s_cat(m->txt, it[i].sha, MCAP);
                s_cat(m->txt, "\n", MCAP);
                m->used = (int)s_len(m->txt);
            }
        }
        KernelHeap::Free(data);
        if (!ok) return false;
    }
    for (int q = 0; q < nm_; q++) {
        bool ok = true;
        if (mm[q].txt) ok = fat_file_data(fv, mm[q].dir, "MANIFEST.TXT",
                                          (const uint8_t*)mm[q].txt, (uint32_t)mm[q].used, why, cap);
        if (mm[q].txt) KernelHeap::Free(mm[q].txt);
        if (!ok) return false;
    }
    char cl[96];
    s_cpy(cl, "[installer] firmware copied for this machine: ", sizeof(cl));
    s_num(cl, (uint64_t)n, sizeof(cl)); s_cat(cl, " files, ", sizeof(cl));
    s_num(cl, firmware_bytes() >> 10, sizeof(cl)); s_cat(cl, " KiB", sizeof(cl));
    SerialLogger::Log(cl); SerialLogger::Log("\r\n");
    return true;
}

// the shared ESP: this install writes only two files under \EFI\KURONO\ and a boot entry, and
// touches no other file or FAT chain. entries go last and chains first, so a cut leaks clusters,
// never leaves a dangling entry.
bool esp_candidate(const PartX* px, uint64_t disk_total_lba, uint64_t* free_bytes, char* why, int cap) {
    if (free_bytes) *free_bytes = 0;
    if (!(px->p.flags & KIN_PART_ESP)) return false;
    if (px->p.start_lba >= disk_total_lba || px->p.last_lba < px->p.start_lba ||
        px->p.last_lba >= disk_total_lba) {
        if (why) s_cpy(why, "it lies outside the disk", cap);
        return false;
    }
    // only a FAT32 ESP holds the program and the passthrough its directory entry
    // needs; the scan already read its boot sector and named the file system
    if (!s_eq(px->p.fstype, "fat32")) {
        if (why) s_cpy(why, "it is not a FAT32 partition", cap);
        return false;
    }
    return true;
}

// free space of one ESP (opened read only). false when the volume will not open.
bool esp_free(int dev, const PartX* px, uint64_t* free_bytes, char* why, int cap) {
    const char* w = "";
    BkVol::Vol v;
    uint64_t s = px->p.last_lba - px->p.start_lba + 1;
    if (s == 0 || s > 0xFFFFFFFFull) { if (why) s_cpy(why, "its size is invalid", cap); return false; }
    if (!BkVol::Open(&v, dev, px->p.start_lba, s, false, &w)) {
        if (why) s_cpy(why, w[0] ? w : "its file system cannot be read", cap);
        return false;
    }
    uint64_t fr = 0, run = 0;
    bool ok = BkVol::FreeSpace(&v, &fr, &run);
    BkVol::Close(&v);
    if (!ok) { if (why) s_cpy(why, "its free space cannot be counted", cap); return false; }
    if (free_bytes) *free_bytes = fr;
    return true;
}

// every ESP on the disk, as the plan reports them. fills g_esp_seen.
int esp_candidates(const DiskX* d, KinPlan* out) {
    g_esp_seen_n = 0;
    g_esp_scanned = true;
    out->esp_n = 0;
    out->esp_sel = 0xFFFFFFFFu;
    out->esp_free_bytes = 0;
    out->esp_rec = 0;
    out->esp_why[0] = 0;
    int with_room = 0;
    uint64_t best_start = 0, best_free = 0;
    for (int i = 0; i < d->nparts; i++) {
        uint64_t fr = 0;
        char w[64]; w[0] = 0;
        if (!esp_candidate(&d->parts[i], d->total_lba, &fr, w, sizeof(w))) continue;
        out->esp_n++;
        if (g_esp_seen_n < KIN_MAX_PARTS) {
            g_esp_seen[g_esp_seen_n].start = d->parts[i].p.start_lba;
            g_esp_seen[g_esp_seen_n].bytes = d->parts[i].p.bytes;
            g_esp_seen[g_esp_seen_n].free_bytes = 0;
            g_esp_seen_n++;
        }
        uint64_t s = d->parts[i].p.last_lba - d->parts[i].p.start_lba + 1;
        const char* ow = "";
        BkVol::Vol v;
        if (!BkVol::Open(&v, d->dev, d->parts[i].p.start_lba, s, false, &ow)) {
            if (!out->esp_why[0]) s_cpy(out->esp_why, ow[0] ? ow : "an EFI partition cannot be read", sizeof(out->esp_why));
            continue;
        }
        uint64_t run = 0;
        bool ok = BkVol::FreeSpace(&v, &fr, &run);
        BkVol::Close(&v);
        if (!ok || g_esp_seen_n < 1) continue;
        g_esp_seen[g_esp_seen_n - 1].free_bytes = fr;
        // the roomiest ESP (whether or not it has room): with none large enough the
        // plan still names it, so the install can say "no room" about the partition
        // the person picked instead of "the EFI partition is gone".
        if (!best_start || fr > best_free) { best_start = d->parts[i].p.start_lba; best_free = fr; }
        if (fr >= out->esp_need_bytes) with_room++;
    }
    if (out->esp_n && !out->esp_why[0] && !with_room)
        s_cpy(out->esp_why, "an EFI partition has no room for Kurono's loader (need about 200 KB)", sizeof(out->esp_why));
    // esp_sel: the index among parts[] of the roomiest ESP. esp_free_bytes names
    // its free space, esp_rec is set only when exactly one has room (the plan's
    // recommendation).
    if (best_start) {
        for (int i = 0; i < d->nparts; i++)
            if (d->parts[i].p.start_lba == best_start) { out->esp_sel = (uint32_t)i; break; }
        out->esp_free_bytes = best_free;
        out->esp_rec = (with_room == 1) ? 1u : 0u;
    }
    return out->esp_n;
}

// the loader a shared install copies: the small file-mode one, with its
// partition-guid slot ("KURGUID!" + 16 bytes) patched with the KURONO partition's
// unique guid, so it opens that partition and no other volume's \KURONO.ELF.
// returns how many bytes it wrote into out (0 = nothing to patch, use the image
// unchanged: an embedded-kernel loader or a build without the slot).
int patch_loader_guid(const uint8_t* img, uint32_t len, const uint8_t guid[16], uint8_t* out, uint32_t cap) {
    if (!img || !len || !out || len > cap) return 0;
    for (uint32_t i = 0; i < len; i++) out[i] = img[i];
    static const uint8_t mark[8] = { 'K','U','R','G','U','I','D','!' };
    for (uint32_t i = 0; i + 24 <= len; i++) {
        if (!mem_eq(img + i, mark, 8)) continue;
        for (int k = 0; k < 16; k++) out[i + 8 + k] = guid[k];
        return (int)len;
    }
    return 0;
}

// a copy of the loader to patch: only an install needs it, so it is no bss of every boot
struct LoaderCopy {
    uint8_t* p;
    explicit LoaderCopy(uint32_t n) : p((uint8_t*)KernelHeap::Alloc(n)) {}
    ~LoaderCopy() { if (p) KernelHeap::Free(p); }
    LoaderCopy(const LoaderCopy&) = delete;
    LoaderCopy& operator=(const LoaderCopy&) = delete;
};

// the UEFI boot entry: build a Boot#### path from the disk's controller, the ESP partition and
// \EFI\KURONO\KURONO.EFI, then append it to BootOrder. never first unless asked, and never a
// duplicate. if the firmware refuses, the loader adds it on first start from KBESP.CFG.
static const uint8_t EFI_GLOBAL_GUID[16] = {
    0x61, 0xDF, 0xE4, 0x8B, 0xCA, 0x93, 0xD2, 0x11,
    0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C
};

// "BootOrder" as the efi variable service wants it (CHAR16, no wide literals here)
static const uint16_t* efi_name_bootorder() {
    static uint16_t n[10];
    static const char s[] = "BootOrder";
    for (int i = 0; i < 10; i++) n[i] = (uint16_t)(s[i] ? (uint8_t)s[i] : 0);
    return n;
}
static void dp_u16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void dp_u32(uint8_t* p, uint32_t v) { dp_u16(p, (uint16_t)v); dp_u16(p + 2, (uint16_t)(v >> 16)); }
static void dp_u64(uint8_t* p, uint64_t v) { dp_u32(p, (uint32_t)v); dp_u32(p + 4, (uint32_t)(v >> 32)); }
// a device path node: type, subtype, length
static int dp_node(uint8_t* p, uint8_t type, uint8_t sub, uint16_t len) {
    p[0] = type; p[1] = sub; dp_u16(p + 2, len);
    return len;
}
static void dp_str16(uint8_t* p, const char* s) {
    int i = 0;
    for (; s[i]; i++) { p[i * 2] = (uint8_t)s[i]; p[i * 2 + 1] = 0; }
    p[i * 2] = 0; p[i * 2 + 1] = 0;
}

// a LoadOption is attrs(4) fpl(2), then a null-terminated CHAR16 description
// whose length varies (it is not a fixed 74 chars), then the device path itself.
// false when the shape does not fit.
static bool lo_path(const uint8_t* lo, uint64_t len, const uint8_t** dp, uint16_t* fpl) {
    if (!lo || len < 8) return false;
    uint16_t f = (uint16_t)(lo[4] | (lo[5] << 8));
    uint64_t o = 6;
    while (o + 1 < len && !(lo[o] == 0 && lo[o + 1] == 0)) o += 2;
    if (o + 1 >= len) return false;
    o += 2;
    if (f < 4 || o + f > len) return false;
    if (dp) *dp = lo + o;
    if (fpl) *fpl = f;
    return true;
}

// the controller prefix of a firmware device path for this disk: nodes before first media node
// of a Boot#### entry that starts at PciRoot with this disk's PCI device and function. an entry
// whose HardDrive names our ESP is preferred.
static int fw_disk_prefix(uint8_t dv, uint8_t fn, const uint8_t esp_guid[16],
                          uint8_t* out, int cap) {
    static uint16_t order[128];
    uint64_t ol = sizeof(order);
    uint32_t oa = 0;
    if (!HAL::EfiGetVariable(efi_name_bootorder(), EFI_GLOBAL_GUID, &oa, &ol, order)) return 0;
    uint32_t on = (uint32_t)(ol / 2);
    static uint8_t lo[1024];
    static uint8_t best[192];
    int best_len = 0;
    bool best_hd = false;
    static const char hx[] = "0123456789ABCDEF";
    for (uint32_t i = 0; i < on; i++) {
        uint16_t nm[12] = { 'B','o','o','t','0','0','0','0',0,0,0,0 };
        uint32_t v = order[i];
        for (int k = 0; k < 4; k++) nm[4 + k] = (uint16_t)hx[(v >> (4 * (3 - k))) & 15];
        uint64_t ll = sizeof(lo);
        uint32_t la = 0;
        if (!HAL::EfiGetVariable(nm, EFI_GLOBAL_GUID, &la, &ll, lo)) continue;
        const uint8_t* d = nullptr;
        uint16_t fpl = 0;
        if (!lo_path(lo, ll, &d, &fpl)) continue;
        bool root_ok = false, pci_ok = false, hd_ok = false, msg_ok = false;
        int mstart = -1;
        for (uint16_t k = 0; k + 4 <= fpl; ) {
            uint16_t nl = (uint16_t)(d[k + 2] | (d[k + 3] << 8));
            if (nl < 4) break;
            uint8_t t = d[k], sub = d[k + 1];
            if (t == 0x7F) { if (mstart < 0) mstart = k; break; }
            if (k == 0 && t == 0x02 && sub == 0x01 && nl == 12) root_ok = true;
            if (t == 0x01 && sub == 0x01 && nl >= 6 && d[k + 4] == fn && d[k + 5] == dv) pci_ok = true;
            if (t == 0x03) msg_ok = true;   // NVMe/SATA/USB/...: the transport node a firmware path has
            if (t == 0x04 && sub == 0x01 && nl >= 42) {
                bool same = true;
                for (int q = 0; q < 16; q++) if (d[k + 24 + q] != esp_guid[q]) { same = false; break; }
                if (same) hd_ok = true;
            }
            if (t == 0x04 && mstart < 0) mstart = k;   // the controller part ends here
            k = (uint16_t)(k + nl);
        }
        // a prefix of only PciRoot/Pci would reproduce the very bug this replaces
        // (the old entries had no transport node); insist on a messaging node.
        if (!root_ok || !pci_ok || !msg_ok || mstart < 12 || mstart > cap) continue;
        if (hd_ok) {
            for (int q = 0; q < mstart; q++) best[q] = d[q];
            best_len = mstart;
            best_hd = true;
            break;
        }
        if (best_hd) continue;   // an exact-disk entry already won
        for (int q = 0; q < mstart; q++) best[q] = d[q];
        best_len = mstart;
    }
    if (best_len <= 0) return 0;
    for (int q = 0; q < best_len; q++) out[q] = best[q];
    return best_len;
}

// make the firmware boot entry for \EFI\KURONO\KURONO.EFI on the ESP. use the firmware's
// controller prefix, the ESP partition and the file, or a short HD and file path if no firmware
// the disk. returns 0 if in place, 1 if firmware refused, -1 if undescribable.
int esp_boot_entry(uint64_t esp_start_lba, uint64_t esp_sectors, uint32_t part_num,
                   const uint8_t esp_guid[16], bool first, char* note, int cap, uint32_t* out_num = nullptr) {
    uint8_t dp[256];
    // the controller part is only copied for an nvme disk on bus 0. behind a root port (any
    // laptop) or on sata the short form HD/File path goes in: the firmware finds the
    // partition by its guid on whatever disk it is on. giving up there left the machine
    // with no entry at all.
    uint8_t bus = 0, dv = 0, fn = 0;
    int n = 0;
    if (NVMe::PciBusDevFn(&bus, &dv, &fn) && bus == 0) n = fw_disk_prefix(dv, fn, esp_guid, dp, (int)sizeof(dp) - 96);
    bool full = n >= 12;
    // HardDrive: partition number, start lba, sector count, the ESP's gpt unique
    // guid; MBRType and SignatureType are both 0x02 for a GPT partition.
    dp_node(dp + n, 0x04, 0x01, 42);
    dp_u32(dp + n + 4, part_num);
    dp_u64(dp + n + 8, esp_start_lba);
    dp_u64(dp + n + 16, esp_sectors);               // the firmware matches the partition on it
    for (int k = 0; k < 16; k++) dp[n + 24 + k] = esp_guid[k];
    dp[n + 40] = 0x02;                              // MBRType: GPT protective
    dp[n + 41] = 0x02;                              // SignatureType: GPT guid
    n += 42;
    static const char path[] = "\\EFI\\KURONO\\KURONO.EFI";
    int sl = s_len(path);
    dp_node(dp + n, 0x04, 0x04, (uint16_t)(4 + 2 * (sl + 1)));
    dp_str16(dp + n + 4, path);
    n += 4 + 2 * (sl + 1);
    dp_node(dp + n, 0x7F, 0xFF, 4);                 // end
    n += 4;

    static uint16_t order[128];
    uint64_t ol = sizeof(order);
    uint32_t oa = 0;
    bool have_order = HAL::EfiGetVariable(efi_name_bootorder(), EFI_GLOBAL_GUID, &oa, &ol, order);
    uint32_t on = have_order ? (uint32_t)(ol / 2) : 0;
    // an existing boot entry counts as ours only when it names the ESP's partition GUID and ends in
    // our exact file path. an entry with no file node is not ours, or every firmware default entry
    // would look like one. an entry that names us but has the wrong controller path, from an older
    // build or after a port change, is rewritten in place instead of left to fail.
    uint32_t fix = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < on; i++) {
        uint16_t nm[12] = { 'B','o','o','t','0','0','0','0',0,0,0,0 };
        static const char hx[] = "0123456789ABCDEF";
        uint32_t v = order[i];
        for (int k = 0; k < 4; k++) nm[4 + k] = (uint16_t)hx[(v >> (4 * (3 - k))) & 15];
        static uint8_t lo[1024];
        uint64_t ll = sizeof(lo);
        uint32_t la = 0;
        if (!HAL::EfiGetVariable(nm, EFI_GLOBAL_GUID, &la, &ll, lo)) continue;
        const uint8_t* d = nullptr;
        uint16_t fpl = 0;
        if (!lo_path(lo, ll, &d, &fpl)) continue;
        bool part_ok = false, file_ok = false, spot_ok = false;
        for (uint16_t k = 0; k + 4 <= fpl; ) {
            uint16_t nlen = (uint16_t)(d[k + 2] | (d[k + 3] << 8));
            if (nlen < 4) break;
            if (d[k] == 0x04 && d[k + 1] == 0x01 && nlen >= 42) {   // MEDIA/HardDrive
                part_ok = true;
                for (int q = 0; q < 16; q++) if (d[k + 24 + q] != esp_guid[q]) part_ok = false;
                uint8_t lba[8]; dp_u64(lba, esp_start_lba);
                spot_ok = mem_eq(d + k + 8, lba, 8);
            } else if (d[k] == 0x04 && d[k + 1] == 0x04) {          // MEDIA/FilePath
                file_ok = nlen == (uint16_t)(4 + 2 * (sl + 1));
                for (int q = 0; file_ok && q < sl; q++)
                    if (d[k + 4 + q * 2] != (uint8_t)path[q] || d[k + 5 + q * 2] != 0) file_ok = false;
            }
            k = (uint16_t)(k + nlen);
        }
        // our own entry from an earlier install whose partition was deleted and made
        // again in the same place: updated, not added a second time.
        bool ours_name = ll >= 6 + 20;
        for (int q = 0; ours_name && q < 10; q++)
            if (lo[6 + q * 2] != (uint8_t)"Kurono OS"[q] || lo[7 + q * 2]) ours_name = false;
        if (!file_ok || !(part_ok || (spot_ok && ours_name))) continue;
        bool same = fpl == (uint16_t)n;
        for (int q = 0; same && q < n; q++) if (d[q] != dp[q]) same = false;
        if (same) { if (out_num) *out_num = v; s_cpy(note, "the boot entry is already there", cap); return 0; }
        fix = v;
        break;
    }
    // a free Boot#### number: EFI_NOT_FOUND is the one that is free. the raw status
    // carries the error bit (EFIERR(14) = 0x800000000000000E), so compare the code
    // with the high bit cleared; a zero-size query on a present variable answers
    // EFIERR(5), EFI_BUFFER_TOO_SMALL.
    uint32_t num = fix;
    if (num == 0xFFFFFFFFu) {
        for (uint32_t v = 0; v < 0x1000; v++) {
            uint16_t nm[12] = { 'B','o','o','t','0','0','0','0',0,0,0,0 };
            static const char hx[] = "0123456789ABCDEF";
            for (int k = 0; k < 4; k++) nm[4 + k] = (uint16_t)hx[(v >> (4 * (3 - k))) & 15];
            uint64_t l = 0;
            uint32_t a = 0;
            uint64_t st = HAL::EfiGetVariableStatus(nm, EFI_GLOBAL_GUID, &a, &l, nullptr);
            if ((st & 0x7FFFFFFFFFFFFFFFull) == 14u) { num = v; break; }
        }
    }
    if (num == 0xFFFFFFFFu) { s_cpy(note, "no free Boot#### number", cap); return 1; }
    static uint8_t opt[512];
    memset(opt, 0, sizeof(opt));
    dp_u32(opt, 1u | 4u);                           // LOAD_OPTION_ACTIVE | CATEGORY_APP
    dp_u16(opt + 4, (uint16_t)n);                   // FilePathListLength
    static const char desc[] = "Kurono OS";
    int dch = 0;
    for (; desc[dch]; dch++) { opt[6 + dch * 2] = (uint8_t)desc[dch]; opt[6 + dch * 2 + 1] = 0; }
    int dbytes = (dch + 1) * 2;                     // the description's null terminator too
    for (int k = 0; k < n; k++) opt[6 + dbytes + k] = dp[k];
    uint32_t olen = (uint32_t)(6 + dbytes + n);
    uint16_t nm[12] = { 'B','o','o','t','0','0','0','0',0,0,0,0 };
    static const char hx[] = "0123456789ABCDEF";
    for (int k = 0; k < 4; k++) nm[4 + k] = (uint16_t)hx[(num >> (4 * (3 - k))) & 15];
    if (!HAL::EfiSetVariable(nm, EFI_GLOBAL_GUID, 1u | 2u | 4u, olen, opt)) {   // NV|BS|RT, as Boot#### needs
        s_cpy(note, "the firmware would not take the boot entry", cap);
        return 1;                                    // the loader makes it on its first start
    }
    // BootOrder: append (never first unless asked), one copy of the number
    uint16_t ord[128];
    uint32_t cnt = 0;
    if (have_order) for (uint32_t i = 0; i < on && cnt < 127; i++) if (order[i] != (uint16_t)num) ord[cnt++] = order[i];
    if (first) {
        for (uint32_t i = cnt; i > 0; i--) ord[i] = ord[i - 1];
        ord[0] = (uint16_t)num; cnt++;
    } else ord[cnt++] = (uint16_t)num;
    if (!HAL::EfiSetVariable(efi_name_bootorder(), EFI_GLOBAL_GUID, 1u | 2u | 4u, (uint64_t)cnt * 2, ord)) {
        s_cpy(note, "BootOrder could not be updated", cap);
        return 1;
    }
    // read it back: some firmware says yes and keeps nothing
    static uint8_t back[512];
    uint64_t bl = sizeof(back);
    uint32_t ba = 0;
    if (!HAL::EfiGetVariable(nm, EFI_GLOBAL_GUID, &ba, &bl, back) || bl != olen || !mem_eq(back, opt, olen)) {
        s_cpy(note, "the boot entry could not be read back", cap);
        return 1;
    }
    if (out_num) *out_num = num;
    s_cpy(note, full ? "the boot entry is in the firmware menu"
                     : "the boot entry is in the firmware menu (short form)", cap);
    return 0;
}

// start that entry at the next restart, once; BootOrder stays as it is
static bool set_boot_next(uint32_t num) {
    static const char s[] = "BootNext";
    uint16_t nm[9];
    for (int i = 0; i < 9; i++) nm[i] = (uint16_t)(uint8_t)s[i];
    uint16_t v = (uint16_t)num, back = 0;
    uint64_t l = 2;
    uint32_t a = 0;
    bool ok = HAL::EfiSetVariable(nm, EFI_GLOBAL_GUID, 1u | 2u | 4u, 2, &v) &&
              HAL::EfiGetVariable(nm, EFI_GLOBAL_GUID, &a, &l, &back) && l == 2 && back == v;
    SerialLogger::Log(ok ? "[installer] the next restart starts Kurono\r\n"
                         : "[installer] BootNext was not taken\r\n");
    return ok;
}

// the installed system's side: find the "Kurono OS" entry again (the one for the
// running KURONO partition, else the newest) and arm it for the next restart.
static bool boot_next_kurono() {
    char mine[40]; mine[0] = 0;
    DiskLog::KuronoPartitionGuid(mine, sizeof(mine));
    static uint16_t order[128];
    uint64_t ol = sizeof(order);
    uint32_t oa = 0;
    if (!HAL::EfiGetVariable(efi_name_bootorder(), EFI_GLOBAL_GUID, &oa, &ol, order)) return false;
    uint32_t pick = 0xFFFFFFFFu;
    static const char hx[] = "0123456789ABCDEF";
    for (uint32_t i = 0; i < (uint32_t)(ol / 2); i++) {
        uint16_t nm[12] = { 'B','o','o','t','0','0','0','0',0,0,0,0 };
        uint32_t v = order[i];
        for (int k = 0; k < 4; k++) nm[4 + k] = (uint16_t)hx[(v >> (4 * (3 - k))) & 15];
        static uint8_t lo[1024];
        uint64_t ll = sizeof(lo);
        uint32_t la = 0;
        const uint8_t* d = nullptr;
        uint16_t fpl = 0;
        if (!HAL::EfiGetVariable(nm, EFI_GLOBAL_GUID, &la, &ll, lo) || ll < 6 + 20 || !lo_path(lo, ll, &d, &fpl)) continue;
        bool name = true;
        for (int q = 0; name && q < 10; q++) if (lo[6 + q * 2] != (uint8_t)"Kurono OS"[q] || lo[7 + q * 2]) name = false;
        if (!name) continue;
        pick = v;
        bool exact = false;
        for (uint16_t k = 0; k + 4 <= fpl && mine[0]; ) {
            uint16_t nl = (uint16_t)(d[k + 2] | (d[k + 3] << 8));
            if (nl < 4) break;
            if (d[k] == 0x04 && d[k + 1] == 0x01 && nl >= 42) {
                static const int at[16] = { 3,2,1,0, 5,4, 7,6, 8,9,10,11,12,13,14,15 };
                exact = true;
                int o = 0;
                for (int q = 0; q < 16 && exact; q++) {
                    if (q == 4 || q == 6 || q == 8 || q == 10) o++;
                    uint8_t b = d[k + 24 + at[q]];
                    if ((mine[o] | 32) != (hx[b >> 4] | 32) || (mine[o + 1] | 32) != (hx[b & 15] | 32)) exact = false;
                    o += 2;
                }
            }
            k = (uint16_t)(k + nl);
        }
        if (exact) break;
    }
    return pick != 0xFFFFFFFFu && set_boot_next(pick);
}

// write \EFI\KURONO\ on the chosen ESP: the loader above, KBESP.CFG (the boot
// entry request the loader reads next to itself) and perhaps README.TXT. every
// write goes through BkVol (inside the partition, entry last), and the ESP's own
// range is lifted from the other-systems table for exactly this call.
static bool loader_pinned_guid(BkVol::Vol* v, const BkVol::Ent& e, uint8_t guid[16]) {
    if (e.size < 24 || e.size > (4u << 20)) return false;
    uint8_t* b = (uint8_t*)KernelHeap::Alloc(e.size);
    if (!b) return false;
    BkVol::Rd r;
    BkVol::RdOpen(&r, &e);
    bool ok = true;
    uint32_t off = 0;
    while (ok && off < e.size) {
        uint32_t n = e.size - off;
        if (n > BkVol::IOBYTES) n = BkVol::IOBYTES;
        if (!BkVol::RdAt(v, &r, off, b + off, n)) ok = false;
        off += n;
    }
    bool found = false;
    static const uint8_t mark[8] = { 'K','U','R','G','U','I','D','!' };
    if (ok) {
        for (uint32_t i = 0; i + 24 <= e.size; i++) {
            if (!mem_eq(b + i, mark, 8)) continue;
            memcpy(guid, b + i + 8, 16);
            found = true;
            break;
        }
    }
    KernelHeap::Free(b);
    return found;
}
static bool guid_exists_other_kurono(const uint8_t guid[16], const uint8_t new_guid[16]) {
    if (mem_eq(guid, new_guid, 16)) return false;
    for (int dev = 0; dev < BlockDev::Count(); dev++) {
        BlockDevice* bd = BlockDev::Get(dev);
        if (!bd || !bd->present) continue;
        DiskX* dx = (DiskX*)KernelHeap::Alloc(sizeof(DiskX));
        if (!dx) return true;   // cannot tell: leave the loader that is there
        bool hit = false;
        if (scan_disk(dev, dx))
            for (int i = 0; i < dx->nparts; i++)
                if ((dx->parts[i].p.flags & KIN_PART_KURONO) && mem_eq(dx->parts[i].unique, guid, 16)) hit = true;
        KernelHeap::Free(dx);
        if (hit) return true;
    }
    return false;
}
static bool vol_file_matches(BkVol::Vol* v, uint32_t dir, const char* n83, const uint8_t* data, uint32_t len) {
    BkVol::Ent e;
    if (BkVol::Find(v, dir, n83, &e) != 0 || e.size != len) return false;
    uint8_t* tmp = (uint8_t*)KernelHeap::Alloc(65536);
    if (!tmp) return false;
    BkVol::Rd r;
    BkVol::RdOpen(&r, &e);
    bool ok = true;
    uint32_t off = 0;
    while (ok && off < len) {
        uint32_t n = len - off;
        if (n > 65536) n = 65536;
        if (!BkVol::RdAt(v, &r, off, tmp, n) || memcmp(tmp, data + off, n) != 0) ok = false;
        off += n;
    }
    KernelHeap::Free(tmp);
    return ok;
}

// KURONO.EFI in an open EFI/KURONO, new or over the old one: written as KURONO.NEW, flushed, read
// back, then renamed, so a power cut leaves one whole loader. only without the room for both the
// old one goes first.
static bool put_loader(const DiskX* d, BkVol::Vol* v, uint32_t kern, const uint8_t* loader, uint32_t llen,
                       const BkVol::Ent* olde, uint64_t need, char* why, int cap) {
    uint64_t freeb = 0, run = 0;
    if (!BkVol::FreeSpace(v, &freeb, &run)) { s_cpy(why, "the EFI partition free space cannot be counted", cap); return false; }
    BkVol::Ent newe;
    int nr = BkVol::Find(v, kern, "KURONO  NEW", &newe);
    if (nr == 0) {
        if (BkVol::Remove(v, kern, "KURONO  NEW") != 0) { s_cpy(why, "a leftover EFI/KURONO/KURONO.NEW cannot be removed", cap); return false; }
        if (!disk_flush(d)) { s_cpy(why, "flushing the removed leftover loader failed", cap); return false; }
        if (!BkVol::FreeSpace(v, &freeb, &run)) { s_cpy(why, "the EFI partition free space cannot be counted", cap); return false; }
    } else if (nr < 0) { s_cpy(why, "the EFI/KURONO directory cannot be read", cap); return false; }
    bool drop_first = false;
    if (freeb < need) {
        if (olde && freeb + olde->size >= need) drop_first = true;
        else { s_cpy(why, "an EFI partition has no room for Kurono's loader", cap); return false; }
    }
    if (drop_first) {
        if (BkVol::Remove(v, kern, "KURONO  EFI") != 0) { s_cpy(why, "the old EFI/KURONO/KURONO.EFI cannot be removed", cap); return false; }
        if (!disk_flush(d)) { s_cpy(why, "flushing the removed old loader failed", cap); return false; }
        olde = nullptr;
    }
    BkVol::Wr wr;
    if (!BkVol::WrOpen(v, &wr, kern, "KURONO  NEW")) { s_cpy(why, "an EFI/KURONO/KURONO.NEW is already there", cap); return false; }
    if (!BkVol::WrAppend(&wr, loader, llen) || !BkVol::WrClose(&wr)) {
        BkVol::WrAbort(&wr);
        s_cpy(why, "writing the loader to the EFI partition failed", cap);
        return false;
    }
    if (!disk_flush(d)) { s_cpy(why, "flushing the new loader failed", cap); return false; }
    if (!vol_file_matches(v, kern, "KURONO  NEW", loader, llen)) { s_cpy(why, "the new loader did not read back equal", cap); return false; }
    if (olde) {
        if (BkVol::Remove(v, kern, "KURONO  EFI") != 0) { s_cpy(why, "the old EFI/KURONO/KURONO.EFI cannot be removed", cap); return false; }
    }
    if (BkVol::Rename(v, kern, "KURONO  NEW", "KURONO  EFI") != 0) { s_cpy(why, "the new loader cannot be renamed to KURONO.EFI", cap); return false; }
    if (!disk_flush(d)) { s_cpy(why, "flushing the loader swap failed", cap); return false; }
    return true;
}

bool install_esp(const DiskX* d, const KinPlan* plan, char* why, int cap) {
    const PartX* px = nullptr;
    for (int i = 0; i < d->nparts; i++)
        if (d->parts[i].p.start_lba == g_boot_esp_start) { px = &d->parts[i]; break; }
    if (!px) { s_cpy(why, "the EFI partition this plan chose is gone", cap); return false; }
    uint64_t fr = 0;
    if (!esp_candidate(px, d->total_lba, &fr, why, cap)) return false;

    uint32_t efi_len = payload_bytes(_binary_kurono_installer_efi_efi_start,
                                     _binary_kurono_installer_efi_efi_end);
    if (!efi_len) { s_cpy(why, "this kernel carries no EFI loader", cap); return false; }
    const uint8_t* efi_img = _binary_kurono_installer_efi_efi_start;
    LoaderCopy tmp(efi_len);
    uint8_t* patched = tmp.p;
    if (!patched) { s_cpy(why, "not enough memory to prepare the EFI loader", cap); return false; }
    int plen = patch_loader_guid(efi_img, efi_len, plan->esp_guid, patched, efi_len);
    const uint8_t* loader = plen > 0 ? patched : efi_img;
    uint32_t llen = plen > 0 ? (uint32_t)plen : efi_len;
    if (!plen)
        SerialLogger::Log("[installer] shared ESP: this loader has no guid slot, writing it unchanged\r\n");

    uint64_t sectors = px->p.last_lba - px->p.start_lba + 1;
    if (sectors == 0 || sectors > 0xFFFFFFFFull) { s_cpy(why, "the EFI partition size is invalid", cap); return false; }
    EspLift lift(d->dev);
    lift.arm(px->p.start_lba, px->p.last_lba + 1);
    const char* w = "";
    BkVol::Vol v;
    if (!BkVol::Open(&v, d->dev, px->p.start_lba, sectors, true, &w)) {
        s_cpy(why, w[0] ? w : "the EFI partition cannot be opened", cap);
        return false;
    }
    struct Done { BkVol::Vol* v; ~Done() { BkVol::Close(v); } } done{&v};
    uint64_t freeb = 0, run = 0;
    if (!BkVol::FreeSpace(&v, &freeb, &run)) { s_cpy(why, "the EFI partition free space cannot be counted", cap); return false; }
    // a clean finish writes FSInfo's real free count and next hint (fsck.fat then
    // has nothing to note); the backup target keeps the "unknown" convention.
    v.real_fsinfo = true;
    // the loader (an exact copy of a file; FAT32 may even need it contiguous) also
    // needs its own directory entries and a FAT chain around it
    uint64_t need = (uint64_t)llen + 64ull * 1024ull;

    // no room and nothing of ours to replace: leave the partition as it is
    if (freeb < need) {
        BkVol::Ent a, b;
        if (BkVol::Find(&v, v.root, "EFI     ", &a) != 0 || !(a.attr & 0x10) || BkVol::Find(&v, a.first, "KURONO  ", &b) != 0) {
            s_cpy(why, "an EFI partition has no room for Kurono's loader", cap);
            return false;
        }
    }

    // reuse an existing EFI directory (Windows and Linux both have one), else make
    // it; never remove or rewrite anything in it
    uint32_t root = v.root, efi = 0, kern = 0;
    int r = BkVol::MkDir(&v, root, "EFI     ", &efi);
    if (r != 0) { s_cpy(why, r == -9 ? "EFI is a file on that partition, not a directory" : "the EFI directory cannot be created", cap); return false; }
    r = BkVol::MkDir(&v, efi, "KURONO  ", &kern);
    if (r != 0) { s_cpy(why, r == -9 ? "EFI/KURONO is a file on that partition" : "the EFI/KURONO directory cannot be created", cap); return false; }

    BkVol::Ent olde;
    bool has_old = BkVol::Find(&v, kern, "KURONO  EFI", &olde) == 0;
    if (has_old) {
        uint8_t og[16];
        if (loader_pinned_guid(&v, olde, og) && guid_exists_other_kurono(og, plan->esp_guid)) {
            s_cpy(why, "an EFI/KURONO/KURONO.EFI is already there", cap);
            return false;
        }
    }
    if (!put_loader(d, &v, kern, loader, llen, has_old ? &olde : nullptr, need, why, cap)) return false;
    BkVol::Wr wr;
    char cfg[96];
    int n = 0;
    auto add = [&](const char* s) { for (int i = 0; s[i] && n < (int)sizeof(cfg) - 1; i++) cfg[n++] = s[i]; };
    add(g_boot_entry ? "entry=1\r\n" : "entry=0\r\n");
    add("label=Kurono OS\r\n");
    cfg[n] = 0;
    if (!BkVol::WrOpen(&v, &wr, kern, "KBESP   CFG")) {
        // a leftover KBESP.CFG from an earlier install: remove and rewrite it
        BkVol::Remove(&v, kern, "KBESP   CFG");
        if (!BkVol::WrOpen(&v, &wr, kern, "KBESP   CFG")) { s_cpy(why, "EFI/KURONO/KBESP.CFG cannot be created", cap); return false; }
    }
    if (!BkVol::WrAppend(&wr, cfg, (uint32_t)n) || !BkVol::WrClose(&wr)) {
        BkVol::WrAbort(&wr);
        s_cpy(why, "writing KBESP.CFG to the EFI partition failed", cap);
        return false;
    }
    static const char readme[] =
        "Kurono OS boot files on this EFI system partition.\r\n"
        "KURONO.EFI loads the kernel from the KURONO partition.\r\n"
        "Nothing else on this partition was written by the Kurono installer.\r\n"
        "Remove this directory (EFI\\KURONO) and the Kurono boot entry to undo.\r\n";
    if (!BkVol::WrOpen(&v, &wr, kern, "README  TXT")) {
        BkVol::Remove(&v, kern, "README  TXT");
        BkVol::WrOpen(&v, &wr, kern, "README  TXT");
    }
    if (wr.v && (!BkVol::WrAppend(&wr, readme, (uint32_t)(sizeof(readme) - 1)) || !BkVol::WrClose(&wr)))
        BkVol::WrAbort(&wr);   // the readme is a nicety: the install does not fail on it
    disk_flush(d);
    // keep the range lift armed until BkVol::Close, because Close rewrites FSInfo and that write is
    // refused once the range is handed back. disarming earlier left shared ESP FSInfo stale. the
    // firmware boot entry is made here.
    if (g_boot_entry) {
        char en[72]; en[0] = 0;
        int rc = esp_boot_entry(px->p.start_lba, px->p.last_lba - px->p.start_lba + 1, px->gpt_index,
                                px->unique, false, en, sizeof(en), &g_entry_num);
        g_entry_state = rc == 0 ? 1 : 2;
        SerialLogger::Log("[installer] boot entry: ");
        SerialLogger::Log(en[0] ? en : (rc == 0 ? "done" : "not written"));
        SerialLogger::Log("\r\n");
    }
    char gt[40];
    guid_text(plan->esp_guid, gt);
    SerialLogger::Log("[installer] shared ESP: \\EFI\\KURONO\\ on ");
    SerialLogger::Log(d->name);
    SerialLogger::Log(" lba ");
    SerialLogger::LogHex64(px->p.start_lba);
    SerialLogger::Log(" (KURONO guid ");
    SerialLogger::Log(gt);
    SerialLogger::Log(", boot entry ");
    SerialLogger::Log(g_boot_entry ? "on" : "off");
    SerialLogger::Log(")\r\n");
    return true;
}

// refresh an old shared loader left on an ESP from an earlier install: overwrite
// its KURONO.EFI with one pinned to this install's KURONO guid, so an existing
// boot entry starts the new system. only a directory that already holds our
// KURONO.EFI is touched; no new file, directory or boot entry is made.
static int refresh_shared_loaders(const DiskX* d, const uint8_t kguid[16]) {
    uint32_t efi_len = payload_bytes(_binary_kurono_installer_efi_efi_start,
                                     _binary_kurono_installer_efi_efi_end);
    if (!efi_len) return 0;
    const uint8_t* efi_img = _binary_kurono_installer_efi_efi_start;
    LoaderCopy tmp(efi_len);
    if (!tmp.p) return 0;
    int plen = patch_loader_guid(efi_img, efi_len, kguid, tmp.p, efi_len);
    const uint8_t* loader = plen > 0 ? tmp.p : efi_img;
    uint32_t llen = plen > 0 ? (uint32_t)plen : efi_len;
    int updated = 0;
    for (int i = 0; i < d->nparts; i++) {
        const PartX* px = &d->parts[i];
        uint64_t fr = 0; char w[64]; w[0] = 0;
        if (!esp_candidate(px, d->total_lba, &fr, w, sizeof(w))) continue;
        uint64_t sectors = px->p.last_lba - px->p.start_lba + 1;
        if (!sectors || sectors > 0xFFFFFFFFull) continue;
        bool has = false;
        {
            const char* ow = "";
            BkVol::Vol v;
            if (!BkVol::Open(&v, d->dev, px->p.start_lba, sectors, false, &ow)) continue;
            BkVol::Ent h;
            if (BkVol::Find(&v, v.root, "EFI     ", &h) == 0 && (h.attr & 0x10) &&
                BkVol::Find(&v, h.first, "KURONO  ", &h) == 0 && (h.attr & 0x10) &&
                BkVol::Find(&v, h.first, "KURONO  EFI", &h) == 0) has = true;
            BkVol::Close(&v);
        }
        if (!has) continue;
        EspLift lift(d->dev);
        lift.arm(px->p.start_lba, px->p.last_lba + 1);
        const char* ow = "";
        BkVol::Vol v;
        if (!BkVol::Open(&v, d->dev, px->p.start_lba, sectors, true, &ow)) continue;
        struct Done { BkVol::Vol* v; ~Done() { BkVol::Close(v); } } done{&v};
        BkVol::Ent h;
        if (BkVol::Find(&v, v.root, "EFI     ", &h) != 0 || !(h.attr & 0x10) ||
            BkVol::Find(&v, h.first, "KURONO  ", &h) != 0 || !(h.attr & 0x10)) continue;
        uint32_t kern = h.first;
        BkVol::Ent olde;
        if (BkVol::Find(&v, kern, "KURONO  EFI", &olde) != 0) continue;
        // it starts a kurono on another disk: not ours to change
        uint8_t og[16];
        if (loader_pinned_guid(&v, olde, og) && guid_exists_other_kurono(og, kguid)) continue;
        v.real_fsinfo = true;
        char lw[96]; lw[0] = 0;
        if (!put_loader(d, &v, kern, loader, llen, &olde, (uint64_t)llen + 64ull * 1024ull, lw, sizeof(lw))) {
            SerialLogger::Log("[installer] old shared loader not updated: "); SerialLogger::Log(lw); SerialLogger::Log("\r\n");
            continue;
        }
        updated++;
    }
    return updated;
}

// removing a shared install (Recovery, sharedesp track)
// A Boot#### entry is Kurono's shared one when its load option's file path node is
// exactly \EFI\KURONO\KURONO.EFI (both the installer and the loader write that
// file for a shared entry; a Boot entry that names BOOTX64.EFI is somebody else's).
static const char KESP_PATH[] = "\\EFI\\KURONO\\KURONO.EFI";

static bool boot_entry_is_ours(const uint8_t* lo, uint64_t len) {
    const uint8_t* d = nullptr;
    uint16_t fpl = 0;
    if (!lo_path(lo, len, &d, &fpl)) return false;
    int sl = s_len(KESP_PATH);
    for (uint16_t k = 0; k + 4 <= fpl; ) {
        uint16_t nlen = (uint16_t)(d[k + 2] | (d[k + 3] << 8));
        if (nlen < 4) break;
        if (d[k] == 0x04 && d[k + 1] == 0x04) {  // MEDIA/FILE path node
            if (nlen != (uint16_t)(4 + 2 * (sl + 1))) return false;
            for (int q = 0; q < sl; q++)
                if (d[k + 4 + q * 2] != (uint8_t)KESP_PATH[q] || d[k + 5 + q * 2] != 0) return false;
            return true;
        }
        k = (uint16_t)(k + nlen);
    }
    return false;
}

// delete every Boot#### that points at our shared loader and scrub BootOrder. best
// effort: a firmware that refuses runtime variable writes leaves the entry, which
// is harmless -- the file it boots is gone. returns how many entries were removed.
static int esp_boot_entry_remove(char* note, int cap) {
    static uint16_t order[128];
    uint64_t ol = sizeof(order);
    uint32_t oa = 0;
    bool have = HAL::EfiGetVariable(efi_name_bootorder(), EFI_GLOBAL_GUID, &oa, &ol, order);
    uint32_t on = have ? (uint32_t)(ol / 2) : 0;
    static uint16_t kept[128];
    static uint8_t lo[1024];
    uint32_t kn = 0;
    int removed = 0;
    for (uint32_t i = 0; i < on && kn < 127; i++) {
        uint16_t v = order[i];
        uint16_t nm[12] = { 'B','o','o','t','0','0','0','0',0,0,0,0 };
        static const char hx[] = "0123456789ABCDEF";
        for (int k = 0; k < 4; k++) nm[4 + k] = (uint16_t)hx[(v >> (4 * (3 - k))) & 15];
        uint64_t l = 0;
        uint32_t a = 0;
        uint64_t st = HAL::EfiGetVariableStatus(nm, EFI_GLOBAL_GUID, &a, &l, nullptr);
        uint64_t code = st & 0x7FFFFFFFFFFFFFFFull;   // EFI_NOT_FOUND = EFIERR(14)
        if (code == 14u) continue;                    // absent: drop the stale order slot
        if (code != 0u && code != 5u) { kept[kn++] = v; continue; }   // 5 = present, size queried
        uint64_t ll = sizeof(lo);
        uint32_t la = 0;
        if (!HAL::EfiGetVariable(nm, EFI_GLOBAL_GUID, &la, &ll, lo)) { kept[kn++] = v; continue; }
        if (!boot_entry_is_ours(lo, ll)) { kept[kn++] = v; continue; }
        if (HAL::EfiSetVariable(nm, EFI_GLOBAL_GUID, 0, 0, nullptr)) removed++;
        else kept[kn++] = v;
    }
    if (removed) {
        if (kn) HAL::EfiSetVariable(efi_name_bootorder(), EFI_GLOBAL_GUID, 1u | 2u | 4u, (uint64_t)kn * 2, kept);
        else HAL::EfiSetVariable(efi_name_bootorder(), EFI_GLOBAL_GUID, 0, 0, nullptr);
    }
    if (note) s_cpy(note, removed ? "boot entries removed" : "no boot entry to remove", cap);
    return removed;
}

// remove \EFI\KURONO from one ESP, but only when it is really Kurono's (it holds
// KURONO.EFI). 0 = removed, 1 = not there, -1 = io/refused.
static int remove_esp_dir(const DiskX* d, const PartX* px, char* why, int cap) {
    uint64_t sectors = px->p.last_lba - px->p.start_lba + 1;
    if (!sectors || sectors > 0xFFFFFFFFull) return -1;
    EspLift lift(d->dev);
    lift.arm(px->p.start_lba, px->p.last_lba + 1);
    const char* w = "";
    BkVol::Vol v;
    if (!BkVol::Open(&v, d->dev, px->p.start_lba, sectors, true, &w)) {
        s_cpy(why, w[0] ? w : "an EFI partition cannot be opened", cap);
        return -1;
    }
    struct Done { BkVol::Vol* v; ~Done() { BkVol::Close(v); } } done{&v};
    v.real_fsinfo = true;
    BkVol::Ent efi, kd, lf;
    if (BkVol::Find(&v, v.root, "EFI     ", &efi) != 0) return 1;
    if (!(efi.attr & 0x10)) return 1;
    if (BkVol::Find(&v, efi.first, "KURONO  ", &kd) != 0) return 1;
    if (!(kd.attr & 0x10)) return 1;
    if (BkVol::Find(&v, kd.first, "KURONO  EFI", &lf) != 0) return 1;   // not ours: leave it
    if (BkVol::Remove(&v, efi.first, "KURONO  ") != 0) {
        s_cpy(why, "removing EFI/KURONO failed", cap);
        return -1;
    }
    disk_flush(d);
    return 0;
}

bool install_files(const DiskX* d, const KinPlan* plan, InstallerDisk::Progress* prog,
                   char* why, int cap) {
    int dev = d->dev;
    uint32_t ssz = d->ssz;
    uint64_t part_lba = plan->part_start_lba;
    uint64_t part_sectors64 = plan->part_last_lba - plan->part_start_lba + 1;
    if (part_sectors64 == 0 || part_sectors64 > 0xFFFFFFFFull) {
        s_cpy(why, "the planned partition has an invalid size", cap);
        return false;
    }
    uint32_t part_sectors = (uint32_t)part_sectors64;

    progress(prog, 18, "formatting the KURONO partition");
    FatVol fv;
    if (!fat_format(&fv, dev, ssz, part_lba, part_sectors, why, cap)) return false;

    FatDir* root = fat_dir_find(&fv, 2);
    if (!root) { fat_free(&fv); s_cpy(why, "internal fat root missing", cap); return false; }

    // the volume label lives in the boot sector and as a directory entry.
    uint8_t label[11];
    memcpy(label, "KURONO     ", 11);
    fat_entry((uint8_t*)root->buf + root->used, label, 0x08, 0, 0);
    root->used += 32;

    uint32_t efi_len = payload_bytes(_binary_kurono_installer_efi_efi_start,
                                     _binary_kurono_installer_efi_efi_end);
    uint32_t emg_len = payload_bytes(_binary_kurono_installer_emergency_efi_start,
                                     _binary_kurono_installer_emergency_efi_end);
    uint32_t kern_len = 0;
    const uint8_t* kern_data = installer_kernel_payload(&kern_len);
    if (efi_len == 0) {
        fat_free(&fv);
        s_cpy(why, "this kernel has no embedded EFI loader (boot the full kernel)", cap);
        return false;
    }
    bool file_kernel = installer_file_kernel();

    progress(prog, 22, "creating the EFI directories");
    FatDir* efi = nullptr;
    FatDir* kern = nullptr;
    FatDir* boot = nullptr;
    if (!fat_mkdir(&fv, root, "EFI", 0, &efi) ||
        !fat_mkdir(&fv, efi, "KURONO", efi->cluster, &kern) ||
        !fat_mkdir(&fv, efi, "BOOT", efi->cluster, &boot)) {
        fat_free(&fv);
        s_cpy(why, "could not create the EFI directories", cap);
        return false;
    }

    // EFI/KURONO/ and EFI/BOOT/ both get the loader. BOOTX64.EFI is the
    // removable-media fallback every UEFI firmware boots with no nvram entry.
    //
    progress(prog, 28, "copying the EFI loader");
    if (!fat_file_data(&fv, kern, "KURONO.EFI",
                       _binary_kurono_installer_efi_efi_start, efi_len, why, cap)) {
        fat_free(&fv);
        return false;
    }
    if (!fat_file_data(&fv, boot, "BOOTX64.EFI",
                       _binary_kurono_installer_efi_efi_start, efi_len, why, cap)) {
        fat_free(&fv);
        return false;
    }
    progress(prog, 42, "copying the emergency loader");
    if (emg_len > 0) {
        if (!fat_file_data(&fv, kern, "KEMERG.EFI",
                           _binary_kurono_installer_emergency_efi_start, emg_len, why, cap)) {
            fat_free(&fv);
            return false;
        }
    }

    // the kernel the loaders read. a file-mode loader has no kernel inside, so it
    // is written here once; an embedded loader needs nothing (grep the source).
    // the KURONO root is where the loader looks first.
    if (file_kernel) {
        progress(prog, 46, "writing the kernel file");
        IoRelax relax(dev);
        if (!fat_file_data(&fv, root, "KURONO.ELF",
                           kern_data, kern_len, why, cap)) {
            fat_free(&fv);
            return false;
        }
    }

    static const char readme[] =
        "Kurono OS installed by the Kurono installer.\r\n"
        "Primary loader: \\EFI\\KURONO\\KURONO.EFI\r\n"
        "Fallback loader: \\EFI\\BOOT\\BOOTX64.EFI\r\n"
        "Boot log: \\KURONO.LOG\r\n"
        "Persistent store: \\KURONO.KFS\r\n";
    static const char readme_data[] =
        "Kurono OS installed by the Kurono installer.\r\n"
        "Primary loader: \\EFI\\KURONO\\KURONO.EFI\r\n"
        "Fallback loader: \\EFI\\BOOT\\BOOTX64.EFI\r\n"
        "Boot log: \\KURONO.LOG\r\n"
        "Data volume: KURONO-DATA (ext4, see DATAFS.CFG)\r\n";
    const bool has_data = plan_has_data(plan) && !guid_zero(plan->data_guid);
    if (!fat_file_data(&fv, efi, "README.TXT",
                       (const uint8_t*)(has_data ? readme_data : readme),
                       (uint32_t)(has_data ? sizeof(readme_data) - 1 : sizeof(readme) - 1), why, cap)) {
        fat_free(&fv);
        return false;
    }
    static const char install_info[] =
        "name=Kurono OS\r\n"
        "partition=KURONO\r\n"
        "filesystem=fat32\r\n"
        "loader=EFI/BOOT/BOOTX64.EFI\r\n"
        "log=KURONO.LOG\r\n"
        "store=KURONO.KFS\r\n";
    static const char install_info_data[] =
        "name=Kurono OS\r\n"
        "partition=KURONO\r\n"
        "filesystem=fat32\r\n"
        "loader=EFI/BOOT/BOOTX64.EFI\r\n"
        "log=KURONO.LOG\r\n"
        "store=KURONO-DATA\r\n";
    if (!fat_file_data(&fv, root, "KURONO.INST",
                       (const uint8_t*)(has_data ? install_info_data : install_info),
                       (uint32_t)(has_data ? sizeof(install_info_data) - 1 : sizeof(install_info) - 1), why, cap)) {
        fat_free(&fv);
        return false;
    }
    static const char nsh[] =
        "echo Kurono OS\r\n"
        "fs0:\\EFI\\BOOT\\BOOTX64.EFI\r\n";
    if (!fat_file_data(&fv, root, "STARTUP.NSH", (const uint8_t*)nsh,
                       (uint32_t)(sizeof(nsh) - 1), why, cap)) {
        fat_free(&fv);
        return false;
    }
    progress(prog, 50, "creating KURONO.LOG");
    if (!fat_file_zero(&fv, root, "KURONO.LOG", LOG_BYTES, 50, 4, prog, why, cap)) {
        fat_free(&fv);
        return false;
    }
    {   // KBOOT.CFG: the boot watch, A/B kernel trials and Restore need it
        uint8_t kb[512];
        KCrash::BootFileImage(kb);
        if (!fat_file_data(&fv, root, "KBOOT.CFG", kb, (uint32_t)sizeof(kb), why, cap)) {
            fat_free(&fv);
            return false;
        }
    }
    if (g_setup_want) {
        // the clips, so the first boot's setup looks like this one
        IoRelax relax(dev);
        struct C { const char* n; const uint8_t* a; const uint8_t* b; };
        const C clips[] = { { "SETUPG.KVD", _binary_setup_g2560x1600_kvd_start, _binary_setup_g2560x1600_kvd_end },
                            { "SETUPB.KVD", _binary_setup_b2560x1600_kvd_start, _binary_setup_b2560x1600_kvd_end } };
        for (const C& c : clips) {
            if (!c.a || c.b <= c.a || (uint64_t)(c.b - c.a) > 0xFFFFFFFFull) continue;
            // a write that fails here is a failing disk: the install stops
            if (!fat_file_data(&fv, root, c.n, c.a, (uint32_t)(c.b - c.a), why, cap)) {
                fat_free(&fv);
                return false;
            }
        }
    }
    if (g_setup_want) {
        // one run of clusters, 4 KiB, rewritten in place by the first boot
        static uint8_t rec[SetupState::FILE_BYTES];
        memset(rec, 0, sizeof(rec));
        if (SetupState::FormatPending(g_setup_fw, (char*)rec, (int)sizeof(rec)) <= 0 ||
            !fat_file_data(&fv, root, "SETUP.CFG", rec, (uint32_t)sizeof(rec), why, cap)) {
            fat_free(&fv);
            if (!why[0]) s_cpy(why, "could not write SETUP.CFG", cap);
            return false;
        }
    }
    // the pack files, before KURONO.KFS takes the rest of the volume.
    {
        progress(prog, 54, "copying the system pack files");
        SerialLogger::Log("[installer] copying the pack files\r\n");
        IoRelax relax(dev);
        int copied = 0;
        for (int i = 0; i < PACK_FILE_N; i++) {
            uint32_t n = payload_bytes(g_pack_files[i].start, g_pack_files[i].end);
            if (!n) continue;
            if (!fat_file_data(&fv, root, g_pack_files[i].name, g_pack_files[i].start, n, why, cap)) {
                fat_free(&fv);
                return false;
            }
            copied++;
        }
        const uint8_t* walls = wall_payload();
        for (int i = 0; walls && i < WALL_N; ++i) {
            if (!fat_file_data(&fv, root, wall_names[i], walls + i * WALL_BYTES, WALL_BYTES, why, cap)) {
                fat_free(&fv);
                return false;
            }
            copied++;
        }
        int dn = DriverSet::Count();
        for (int i = 0; i < dn; i++) {
            char n83[12];
            const uint8_t* d = nullptr;
            uint32_t n = 0;
            if (!DriverSet::At(i, n83, &d, &n) || !n) continue;
            char fn[13];
            drvset_name(n83, fn);
            if (!fat_file_data(&fv, root, fn, d, n, why, cap)) {
                fat_free(&fv);
                return false;
            }
            copied++;
        }
        SerialLogger::Log("[installer] pack files copied: ");
        SerialLogger::LogDec(copied);
        SerialLogger::Log("\r\n");
    }
    // the Wi-Fi firmware this machine needs, from the ISO's carried set, so an
    // installed system loads its ucode with no download. placed before the kfs takes
    // the rest of the volume, like the pack files.
    {
        progress(prog, 56, "copying the drivers for this computer");
        IoRelax relax(dev);
        if (!write_firmware(&fv, root, why, cap)) {
            fat_free(&fv);
            return false;
        }
    }
    uint32_t kfs_at = 58;
    if (g_guest_bytes && g_guest_file[0]) {
        // the linux disk before the kfs, so it is one run near the system files
        progress(prog, 58, "making room for linux");
        uint64_t gb = (g_guest_bytes / fv.cluster_bytes) * fv.cluster_bytes;
        if (!fat_file_zero(&fv, root, g_guest_file, gb, 58, 14, prog, why, cap)) {
            fat_free(&fv);
            return false;
        }
        char cfg[160];
        s_cpy(cfg, "# the linux the kurono setup chose (system/linux_get.cpp)\ndistro=", sizeof(cfg));
        s_cat(cfg, g_guest_distro, sizeof(cfg));
        s_cat(cfg, "\nstate=pending\n", sizeof(cfg));
        if (!fat_file_data(&fv, root, "LXSETUP.CFG", (const uint8_t*)cfg, (uint32_t)s_len(cfg), why, cap)) {
            fat_free(&fv);
            return false;
        }
        SerialLogger::Log("[installer] linux disk ");
        SerialLogger::Log(g_guest_file);
        SerialLogger::Log(" reserved, ");
        SerialLogger::LogDec((int)(gb / MIB));
        SerialLogger::Log(" MB\r\n");
        kfs_at = 72;
    } else if (plan_has_lxp(plan) && g_lxp_guid_ok && g_lxp_distro[0]) {
        // the guest's own partition: LXSETUP.CFG names it by guid (drivers/disklog.cpp)
        char gt[40];
        guid_text(g_lxp_guid, gt);
        char cfg[320];
        s_cpy(cfg, "# the linux the kurono setup chose (system/linux_get.cpp)\ndistro=", sizeof(cfg));
        s_cat(cfg, g_lxp_distro, sizeof(cfg));
        s_cat(cfg, "\nstate=pending\ndisk=partition\npart=", sizeof(cfg));
        s_cat(cfg, gt, sizeof(cfg));
        s_cat(cfg, "\npartdistro=", sizeof(cfg));
        s_cat(cfg, g_lxp_distro, sizeof(cfg));
        s_cat(cfg, "\n", sizeof(cfg));
        if (!fat_file_data(&fv, root, "LXSETUP.CFG", (const uint8_t*)cfg, (uint32_t)s_len(cfg), why, cap)) {
            fat_free(&fv);
            return false;
        }
    } else if (g_old_lx_len) {
        if (!fat_file_data(&fv, root, "LXSETUP.CFG", (const uint8_t*)g_old_lx, g_old_lx_len, why, cap)) {
            fat_free(&fv);
            return false;
        }
        SerialLogger::Log("[installer] the linux partition stays recorded\r\n");
    }
    if (plan_has_data(plan) && !guid_zero(plan->data_guid)) {
        // DATAFS.CFG: where the data volume is (by guid) and that it is ready
        char gt[40];
        guid_text(plan->data_guid, gt);
        char cfg[160];
        s_cpy(cfg, "fs=ext4\npart=", sizeof(cfg));
        s_cat(cfg, gt, sizeof(cfg));
        s_cat(cfg, "\nstate=ready\njournal=1\n", sizeof(cfg));
        if (!fat_file_data(&fv, root, "DATAFS.CFG", (const uint8_t*)cfg, (uint32_t)s_len(cfg), why, cap)) {
            fat_free(&fv);
            return false;
        }
    }
    // KPANIC.LOG (kernel/kcrash.cpp, 16 slots of 8 KiB = 128 KiB) made here,
    // contiguous, before the kfs takes the rest of the volume: made at first
    // boot it landed in scattered clusters and the crash log stayed in ram only
    if (!fat_file_zero(&fv, root, "KPANIC.LOG", (uint64_t)KPanicLog::SLOT_BYTES * KPanicLog::SLOTS, kfs_at, 0, prog, why, cap)) {
        fat_free(&fv);
        return false;
    }
    if (plan->kfs_bytes > 0) {
        progress(prog, kfs_at, "creating KURONO.KFS");
        if (!fat_file_zero(&fv, root, "KURONO.KFS", plan->kfs_bytes, kfs_at, 94 - kfs_at, prog, why, cap)) {
            fat_free(&fv);
            return false;
        }
    }

    progress(prog, 94, "finishing the filesystem");
    if (!fat_finish(&fv, why, cap)) { fat_free(&fv); return false; }
    if (!fat_boot_write(&fv, why, cap)) { fat_free(&fv); return false; }
    disk_flush(d);
    fat_free(&fv);
    return true;
}

// format the KURONO-DATA ext4 volume with the kernel mkfs and create its skeleton
// directories. until fs/ext4_mkfs.h exists this only logs. the partition table,
// the geometry and DATAFS.CFG are still tested.
#if defined(INSTALLER_HAVE_EXT4MKFS)
struct DataDev { int dev; uint32_t ssz; const DiskX* dx; };
int data_dev_read(uint64_t off, uint32_t len, void* buf, void* ctx) {
    DataDev* dd = (DataDev*)ctx;
    BlockDevice* bd = BlockDev::Get(dd->dev);
    if (!bd) return -1;
    uint64_t bytes = bd->capacity_lba * (uint64_t)(bd->sector_size ? bd->sector_size : 512);
    if (off + len < off || off + len > bytes) return -1;
    return BlockDev::ReadBytes(dd->dev, off, len, buf) ? 0 : -1;
}
int data_dev_write(uint64_t off, uint32_t len, const void* buf, void* ctx) {
    DataDev* dd = (DataDev*)ctx;
    BlockDevice* bd = BlockDev::Get(dd->dev);
    if (!bd) return -1;
    uint64_t bytes = bd->capacity_lba * (uint64_t)(bd->sector_size ? bd->sector_size : 512);
    if (off + len < off || off + len > bytes) return -1;
    return disk_write(dd->dev, off, len, buf) ? 0 : -1;
}
bool data_dev_flush(void* ctx) {
    DataDev* dd = (DataDev*)ctx;
    return disk_flush(dd->dx);
}
#endif

bool install_data_volume(const DiskX* d, const KinPlan* plan, InstallerDisk::Progress* prog,
                         char* why, int cap) {
    uint64_t lo = plan->data_start_lba, hi = plan->data_last_lba;
    uint64_t bytes = (hi - lo + 1) * (uint64_t)d->ssz;
    progress(prog, 14, "formatting the KURONO-DATA partition");
#if defined(INSTALLER_HAVE_EXT4MKFS)
    DataDev dd;
    dd.dev = d->dev;
    dd.ssz = d->ssz;
    dd.dx = d;
    Ext4DevOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.read = data_dev_read;
    ops.write = data_dev_write;
    ops.flush = data_dev_flush;
    ops.ctx = &dd;
    ops.part_offset = lo * (uint64_t)d->ssz;
    ops.dev_id = 0xDA7A0000u + (uint32_t)d->dev;
    Ext4MkfsOpts o;
    memset(&o, 0, sizeof(o));
    o.label = DATA_NAME;
    o.block_size = 4096;
    o.inode_ratio = 16384;
    o.journal_blocks = 0;
    o.journal = true;
    int rc = Ext4Mkfs::Format(ops, bytes, o, nullptr, nullptr);
    if (rc != 0) {
        s_cpy(why, "formatting the KURONO-DATA ext4 volume failed", cap);
        return false;
    }
    int lrc = Ext4Mkfs::MakeLayout(ops);
    if (lrc != 0) {
        s_cpy(why, "creating the KURONO-DATA layout directories failed", cap);
        return false;
    }
    SerialLogger::Log("[installer] KURONO-DATA formatted, ");
    SerialLogger::LogDec((int)(bytes >> 20));
    SerialLogger::Log(" MB\r\n");
    return true;
#else
    (void)bytes;
    (void)prog;
    (void)why;
    (void)cap;
    SerialLogger::Log("[installer] KURONO-DATA: Ext4Mkfs is not in this build; the partition is left unformatted\r\n");
    return true;
#endif
}

// format the KRECOVERY partition and put the loader (with its embedded kernel,
// or with the kernel as \KURONO.ELF beside it in file mode) at
// \RECOVERY\KURONO.EFI plus the marker \RECOVERY\KRECOVERY.TAG.
bool install_recovery(const DiskX* d, char* why, int cap) {
    uint64_t sectors64 = g_rec_last - g_rec_start + 1;
    uint32_t efi_len = payload_bytes(_binary_kurono_installer_efi_efi_start, _binary_kurono_installer_efi_efi_end);
    if (!efi_len || sectors64 > 0xFFFFFFFFull) { s_cpy(why, "no payload or bad size", cap); return false; }
    FatVol fv;
    if (!fat_format(&fv, d->dev, d->ssz, g_rec_start, (uint32_t)sectors64, why, cap)) return false;
    fv.recov = true;
    FatDir* root = fat_dir_find(&fv, 2);
    if (!root) { fat_free(&fv); s_cpy(why, "internal fat root missing", cap); return false; }
    uint8_t label[11];
    memcpy(label, "KRECOVERY  ", 11);
    fat_entry((uint8_t*)root->buf + root->used, label, 0x08, 0, 0);
    root->used += 32;
    FatDir* rdir = nullptr;
    if (!fat_mkdir(&fv, root, "RECOVERY", 0, &rdir) ||
        !fat_file_data(&fv, rdir, "KURONO.EFI", _binary_kurono_installer_efi_efi_start, efi_len, why, cap)) {
        fat_free(&fv);
        if (!why[0]) s_cpy(why, "could not write the recovery kernel", cap);
        return false;
    }
    // a file-mode recovery loader reads the kernel from its own volume's root, so
    // the protected copy stays self-sufficient: it boots even if the KURONO
    // partition's loader or kernel is gone.
    if (installer_file_kernel()) {
        uint32_t kern_len = 0;
        const uint8_t* kern_data = installer_kernel_payload(&kern_len);
        IoRelax relax(d->dev);
        if (!fat_file_data(&fv, root, "KURONO.ELF",
                           kern_data, kern_len, why, cap)) {
            fat_free(&fv);
            return false;
        }
    }
    static const char tag[] = "kurono recovery partition\r\nkernel \\RECOVERY\\KURONO.EFI\r\nsource installer\r\n";
    if (!fat_file_data(&fv, rdir, "KRECOVERY.TAG", (const uint8_t*)tag, (uint32_t)(sizeof(tag) - 1), why, cap) ||
        !fat_finish(&fv, why, cap) || !fat_boot_write(&fv, why, cap)) {
        fat_free(&fv);
        return false;
    }
    disk_flush(d);
    fat_free(&fv);
    return true;
}

// read the gpt back and find the KURONO-LINUX entry by the guid we gave it:
// type, range and name exactly as planned, and no other entry with that guid
bool verify_lxp(int dev, uint32_t ssz, const KinPlan* plan, char* why, int cap) {
    uint8_t* ent = (uint8_t*)KernelHeap::Alloc(128);
    uint8_t* hdr = (uint8_t*)KernelHeap::Alloc(ssz);
    int hits = 0;
    bool good = false;
    if (ent && hdr && BlockDev::Read(dev, 1, 1, hdr)) {
        GptHdr* h = (GptHdr*)hdr;
        if (mem_eq(h->sig, "EFI PART", 8) && h->esize >= 128 && h->nentries <= 1024) {
            for (uint32_t i = 0; i < h->nentries; i++) {
                uint64_t off = h->entries_lba * (uint64_t)ssz + (uint64_t)i * h->esize;
                if (!BlockDev::ReadBytes(dev, off, 128, ent)) break;
                GptEnt* e = (GptEnt*)ent;
                if (guid_zero(e->type) || !mem_eq(e->unique, g_lxp_guid, 16)) continue;
                hits++;
                char nm[40];
                utf16_name(e->name, 36, nm, sizeof(nm));
                good = mem_eq(e->type, GUID_LINUX_FS, 16) && s_eq(nm, LXP_NAME) &&
                       e->first == plan->lx_start_lba && e->last == plan->lx_last_lba;
            }
        }
    }
    if (ent) KernelHeap::Free(ent);
    if (hdr) KernelHeap::Free(hdr);
    if (hits != 1 || !good) {
        s_cpy(why, "the Linux partition's gpt entry was not found after writing", cap);
        return false;
    }
    return true;
}

// read the gpt back and find the KURONO-DATA entry by the guid DATAFS.CFG names:
// type, range and name exactly as planned, exactly one match
bool verify_data(int dev, uint32_t ssz, const KinPlan* plan, char* why, int cap) {
    if (!plan_has_data(plan)) return true;
    uint8_t* ent = (uint8_t*)KernelHeap::Alloc(128);
    uint8_t* hdr = (uint8_t*)KernelHeap::Alloc(ssz);
    int hits = 0;
    bool good = false;
    if (ent && hdr && BlockDev::Read(dev, 1, 1, hdr)) {
        GptHdr* h = (GptHdr*)hdr;
        if (mem_eq(h->sig, "EFI PART", 8) && h->esize >= 128 && h->nentries <= 1024) {
            for (uint32_t i = 0; i < h->nentries; i++) {
                uint64_t off = h->entries_lba * (uint64_t)ssz + (uint64_t)i * h->esize;
                if (!BlockDev::ReadBytes(dev, off, 128, ent)) break;
                GptEnt* e = (GptEnt*)ent;
                if (guid_zero(e->type) || !mem_eq(e->unique, plan->data_guid, 16)) continue;
                hits++;
                char nm[40];
                utf16_name(e->name, 36, nm, sizeof(nm));
                good = mem_eq(e->type, GUID_LINUX_FS, 16) && s_eq(nm, DATA_NAME) &&
                       e->first == plan->data_start_lba && e->last == plan->data_last_lba;
            }
        }
    }
    if (ent) KernelHeap::Free(ent);
    if (hdr) KernelHeap::Free(hdr);
    if (hits != 1 || !good) {
        s_cpy(why, "the KURONO-DATA gpt entry was not found after writing", cap);
        return false;
    }
    return true;
}

bool verify_fat(int dev, uint32_t ssz, const KinPlan* plan, char* why, int cap) {
    uint8_t* bs = (uint8_t*)KernelHeap::Alloc(4096);
    if (!bs) { s_cpy(why, "out of memory verifying the new volume", cap); return false; }
    bool ok = BlockDev::Read(dev, plan->part_start_lba, 4096 / ssz, bs);
    bool fat = ok && bs[510] == 0x55 && bs[511] == 0xAA &&
               ((bs[82] == 'F' && bs[83] == 'A' && bs[84] == 'T' && bs[85] == '3' && bs[86] == '2') ||
                (bs[54] == 'F' && bs[55] == 'A' && bs[56] == 'T' && bs[57] == '3' && bs[58] == '2'));
    bool label = fat && mem_eq(bs + 71, "KURONO     ", 11);
    KernelHeap::Free(bs);
    if (!ok) { s_cpy(why, "could not read the new partition back", cap); return false; }
    if (!fat) { s_cpy(why, "the new partition is not fat32", cap); return false; }
    if (!label) { s_cpy(why, "the new partition label is not KURONO", cap); return false; }
    // read the gpt entry back and confirm the KURONO name is where we put it.
    uint8_t* ent = (uint8_t*)KernelHeap::Alloc(128);
    uint8_t* hdr = (uint8_t*)KernelHeap::Alloc(ssz);
    if (ent && hdr && BlockDev::Read(dev, 1, 1, hdr)) {
        GptHdr* h = (GptHdr*)hdr;
        if (mem_eq(h->sig, "EFI PART", 8) && h->esize == 128) {
            bool found = false;
            for (uint32_t i = 0; i < h->nentries; i++) {
                uint64_t off = h->entries_lba * (uint64_t)ssz + (uint64_t)i * h->esize;
                if (!BlockDev::ReadBytes(dev, off, 128, ent)) break;
                GptEnt* e = (GptEnt*)ent;
                if (guid_zero(e->type)) continue;
                char nm[40];
                utf16_name(e->name, 36, nm, sizeof(nm));
                if (s_eq(nm, "KURONO") && e->first == plan->part_start_lba &&
                    e->last == plan->part_last_lba) { found = true; break; }
            }
            if (!found) {
                if (ent) KernelHeap::Free(ent);
                if (hdr) KernelHeap::Free(hdr);
                s_cpy(why, "the KURONO gpt entry was not found after writing", cap);
                return false;
            }
        }
    }
    if (ent) KernelHeap::Free(ent);
    if (hdr) KernelHeap::Free(hdr);
    return true;
}

}  // namespace

namespace InstallerDisk {

// remove Kurono's shared boot files (Recovery, sharedesp track): \EFI\KURONO from
// every FAT32 ESP on every disk, then the Boot#### entries that point at
// \EFI\KURONO\KURONO.EFI and their BootOrder slots. only a directory that really
// holds our KURONO.EFI is removed; the KURONO partition and its own boot files are
// left alone.
int RemoveSharedBoot(char* why, int cap) {
    if (why && cap > 0) why[0] = 0;
    int cleaned = 0;
    int disks = BlockDev::Count();
    for (int i = 0; i < disks; i++) {
        DiskX d;
        if (!scan_disk(i, &d)) continue;
        for (int p = 0; p < d.nparts; p++) {
            uint64_t fr = 0;
            char w[64]; w[0] = 0;
            if (!esp_candidate(&d.parts[p], d.total_lba, &fr, w, sizeof(w))) continue;
            if (remove_esp_dir(&d, &d.parts[p], why, cap) == 0) cleaned++;
        }
    }
    esp_boot_entry_remove(nullptr, 0);
    if (why && cap > 0 && !why[0])
        s_cpy(why, cleaned ? "removed" : "no Kurono boot files on an EFI partition", cap);
    return cleaned;
}

void SetBackground(bool on) { g_kls_drop = on; }

void SetGuestImage(const char* file83, const char* distro, uint32_t mb) {
    g_lxp_bytes = 0; g_lxp_distro[0] = 0;   // one or the other
    if (!file83 || !file83[0] || !mb) { g_guest_file[0] = 0; g_guest_distro[0] = 0; g_guest_bytes = 0; return; }
    s_cpy(g_guest_file, file83, sizeof(g_guest_file));
    s_cpy(g_guest_distro, distro ? distro : "", sizeof(g_guest_distro));
    g_guest_bytes = (uint64_t)mb * MIB;
}
uint64_t GuestImageBytes() { return g_guest_bytes; }

void SetGuestPartition(const char* distro, uint32_t mb) {
    if (!distro || !distro[0] || !mb) { g_lxp_bytes = 0; g_lxp_distro[0] = 0; return; }
    g_guest_file[0] = 0; g_guest_distro[0] = 0; g_guest_bytes = 0;
    s_cpy(g_lxp_distro, distro, sizeof(g_lxp_distro));
    if (mb < GUEST_PART_MIN_MB) mb = GUEST_PART_MIN_MB;
    g_lxp_bytes = (uint64_t)mb * MIB;
}
uint64_t GuestPartitionBytes() { return g_lxp_bytes; }
bool Background() { return g_kls_drop; }

void SetPartChoice(uint64_t gap_start_lba, uint64_t part_mb) { g_want_gap = gap_start_lba; g_want_part_bytes = part_mb * MIB; }
void SetDataSize(uint64_t data_mb) { g_want_data_bytes = data_mb * MIB; }

uint64_t DataRoom() {
    static DiskX d;
    int k = DataFs::KuronoDisk();
    if (k < 0 || !scan_disk(k, &d) || d.kurono_count != 1 || d.removable) return 0;
    if (!installer_datafs(&d) || d.scheme != KIN_SCHEME_GPT || !d.gpt_ok || !gpt_free_entry(&d)) return 0;
    for (int i = 0; i < d.nparts; i++) if (d.parts[i].p.flags & KIN_PART_DATA) return 0;
    FreeGap fg[KIN_MAX_GAPS];
    int ng = list_gaps(&d, d.gpt.first_usable, d.gpt.last_usable, fg, KIN_MAX_GAPS, DATA_MIN_BYTES);
    uint64_t best = 0;
    for (int i = 0; i < ng; i++) if (fg[i].e - fg[i].s > best) best = fg[i].e - fg[i].s;
    return (best * d.ssz / MIB) * MIB;
}

// datafs migration: make ONE KURONO-DATA partition in the largest free gap of an
// existing GPT disk that already holds KURONO (no other entry changes), format it
// with Ext4Mkfs and make its layout. same safety checks as Install (running disk,
// guard, usable area, overlap check before any write); guid_out gets the new
// entry's unique guid. want_mb 0 = all the free space in that gap.
int MakeData(int disk, uint64_t want_mb, uint8_t guid_out[16], char* why, int cap) {
    if (!why || cap < 2) return -1;
    why[0] = 0;
    ExtGuard extguard;
    PersistStore::BlockRawStore();
    DiskX d;
    if (!scan_disk(disk, &d)) { s_cpy(why, "could not read this disk", cap); return -1; }
    if (!installer_datafs(&d)) {
        s_cpy(why, "kurono.datafs=kfs is set", cap);
        return -1;
    }
    if (is_running_disk(&d)) { s_cpy(why, "Kurono is running from this drive", cap); return -1; }
    if (d.scheme != KIN_SCHEME_GPT || !d.gpt_ok) {
        s_cpy(why, "this disk has no GPT partition table", cap);
        return -1;
    }
    if (d.kurono_count != 1) {
        s_cpy(why, "this disk does not have exactly one KURONO partition", cap);
        return -1;
    }
    for (int i = 0; i < d.nparts; i++)
        if (d.parts[i].p.flags & KIN_PART_DATA) {
            s_cpy(why, "this disk already has a KURONO-DATA partition", cap);
            return -1;
        }
    if (NVMe::WriteGuardOn()) {
        s_cpy(why, NVMe::GuardPolicy() == 1
                       ? "the disk write guard (kurono.diskguard=1) blocks partition changes"
                       : "the disk write guard is on: turn it off in Settings > Storage", cap);
        return -1;
    }
    FreeGap fg[KIN_MAX_GAPS];
    int ng = list_gaps(&d, d.gpt.first_usable, d.gpt.last_usable, fg, KIN_MAX_GAPS, DATA_MIN_BYTES);
    if (!ng) {
        s_cpy(why, "no free space for KURONO-DATA (need at least 64 MB)", cap);
        return -1;
    }
    int gi = 0;
    for (int i = 1; i < ng; i++) if (fg[i].e - fg[i].s > fg[gi].e - fg[gi].s) gi = i;
    uint64_t al = (MIB + d.ssz - 1) / d.ssz;
    uint64_t ds = align_up(fg[gi].s, al);
    uint64_t lim = d.total_lba > 34 ? ((d.total_lba - 34) / al) * al : 0;
    uint64_t ae = ((fg[gi].e + 1) / al) * al;
    if (ae > lim) ae = lim;
    uint64_t avail = ae > ds ? ((ae - ds) * (uint64_t)d.ssz / MIB) * MIB : 0;
    if (avail < DATA_MIN_BYTES) {
        s_cpy(why, "not enough free space for KURONO-DATA (need at least 64 MB)", cap);
        return -1;
    }
    uint64_t want = want_mb ? want_mb * MIB : avail;
    if (want > avail) want = avail;
    if (want < DATA_MIN_BYTES) want = DATA_MIN_BYTES;
    want = (want / MIB) * MIB;
    uint64_t de = ds + want / d.ssz - 1;
    ext_arm(d.dev);
    bool ok = de > ds && ds >= d.gpt.first_usable && de <= d.gpt.last_usable && de + 34 <= d.total_lba &&
              ext_add(d.ssz, ds, de) && ext_clear_of_parts(&d);
    ext_disarm();
    if (!ok) { s_cpy(why, "the new partition would overlap an existing one; refusing to write", cap); return -1; }

    uint8_t guid[16];
    make_guid(guid);
    KinPlan tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.data_start_lba = ds;
    tmp.data_last_lba = de;
    tmp.data_bytes = want;
    memcpy(tmp.data_guid, guid, 16);
    ext_arm(d.dev);
    if (!ext_add(d.ssz, ds, de) || !ext_clear_of_parts(&d)) {
        ext_disarm();
        s_cpy(why, "the new partition would overlap an existing one; refusing to write", cap);
        return -1;
    }
    bool fok = install_data_volume(&d, &tmp, nullptr, why, cap);
    ext_disarm();
    if (!fok) return -1;
    if (!write_gpt_data_entry(&d, ds, de, guid, why, cap)) return -1;
    if (!verify_data(d.dev, d.ssz, &tmp, why, cap)) return -1;
    if (guid_out) memcpy(guid_out, guid, 16);
    SerialLogger::Log("[installer] KURONO-DATA created in free space, lba ");
    SerialLogger::LogDec((int)ds);
    SerialLogger::Log(" - ");
    SerialLogger::LogDec((int)de);
    SerialLogger::Log("\r\n");
    return 0;
}
// kurono.growcut=N, only in a virtual machine: stop at step N, the test takes the power away
static void grow_cut(int step) {
    char f[24] = "kurono.growcut=0";
    f[15] = (char)('0' + step);
    SerialLogger::Log("[grow] step "); SerialLogger::LogDec(step); SerialLogger::Log("\r\n");
    if (!DataFs::KuronoDiskIsQemu() || !cmd_token(Kos::Cmdline(), f)) return;
    SerialLogger::Log("[grow] CUT HERE\r\n");
    SerialLogger::FlushAll();
    for (;;) __asm__ __volatile__("pause");
}

// KURONO-DATA grows into KURONO, which lies right before it and is mostly empty. KURONO-DATA keeps
// its entry and its guid; its first lba moves down, KURONO's last one with it.
namespace {
struct Grow {
    DiskX    d;
    uint64_t ks, ke, ds, de;      // KURONO and KURONO-DATA, first and last lba
    uint64_t lowest;              // the first lba KURONO can do without
    uint32_t tot, data0, spc, nf, fatsz, rsvd, fsinfo, bkboot;
    uint64_t ns;                  // where the new KURONO-DATA starts
};
Grow* g_grow = nullptr;
const uint64_t GROW_KURONO_FREE = 1024ull * MIB;   // room KURONO keeps for updates and logs
const uint64_t GROW_KURONO_MIN  = 4096ull * MIB;
const uint64_t GROW_KURONO_AUTO = 8192ull * MIB;

// the highest cluster any copy of the fat has something in, 0 when it cannot be read
uint32_t fat_highest(const Grow* g, uint32_t clusters) {
    const uint32_t CH = 256 * 1024;
    uint8_t* b = (uint8_t*)KernelHeap::Alloc(CH);
    if (!b) return 0;
    uint32_t hi = 0;
    bool ok = true;
    const uint64_t bytes = (uint64_t)(clusters + 2) * 4;
    for (uint32_t f = 0; ok && f < g->nf; f++) {
        const uint64_t base = (g->ks + g->rsvd + (uint64_t)f * g->fatsz) * g->d.ssz;
        for (uint64_t off = 0; ok && off < bytes; off += CH) {
            const uint32_t n = bytes - off > CH ? CH : (uint32_t)(bytes - off);
            ok = BlockDev::ReadBytes(g->d.dev, base + off, (n + 511) & ~511u, b);
            for (uint32_t i = 0; ok && i + 4 <= n; i += 4)
                if (rd32(b + i) & 0x0FFFFFFFu) { const uint32_t c = (uint32_t)((off + i) / 4); if (c > hi) hi = c; }
        }
    }
    KernelHeap::Free(b);
    return ok ? hi : 0;
}

bool grow_look(int disk, Grow* g, char* why, int cap) {
    if (!scan_disk(disk, &g->d)) { s_cpy(why, "the disk could not be read", cap); return false; }
    const DiskX* d = &g->d;
    if (d->scheme != KIN_SCHEME_GPT || !d->gpt_ok || d->stale_backup) { s_cpy(why, "the partition table is not in order", cap); return false; }
    int k = -1, v = -1, kn = 0, vn = 0;
    for (int i = 0; i < d->nparts; i++) {
        if (d->parts[i].p.flags & KIN_PART_DATA) { v = i; vn++; }
        else if (d->parts[i].p.flags & KIN_PART_KURONO) { k = i; kn++; }
    }
    if (kn != 1 || vn != 1) { s_cpy(why, "there is not exactly one KURONO and one KURONO-DATA", cap); return false; }
    g->ks = d->parts[k].p.start_lba; g->ke = d->parts[k].p.last_lba;
    g->ds = d->parts[v].p.start_lba; g->de = d->parts[v].p.last_lba;
    const uint64_t al = (MIB + d->ssz - 1) / d->ssz;
    if (g->ds <= g->ke || g->ds - g->ke - 1 > al) { s_cpy(why, "KURONO-DATA is not right behind KURONO", cap); return false; }
    for (int i = 0; i < d->nparts; i++)
        if (i != k && i != v && d->parts[i].p.start_lba < g->ds && d->parts[i].p.last_lba >= g->ks) { s_cpy(why, "another partition lies in between", cap); return false; }
    uint8_t* b = (uint8_t*)KernelHeap::Alloc(4096);
    if (!b) { s_cpy(why, "out of memory", cap); return false; }
    bool ok = BlockDev::ReadBytes(d->dev, g->ks * (uint64_t)d->ssz, 512, b);
    auto r16 = [&](int o) { return (uint32_t)(b[o] | (b[o + 1] << 8)); };
    g->spc = b[13]; g->rsvd = r16(14); g->nf = b[16];
    g->tot = rd32(b + 32); g->fatsz = rd32(b + 36); g->fsinfo = r16(48); g->bkboot = r16(50);
    ok = ok && b[510] == 0x55 && b[511] == 0xAA && r16(11) == d->ssz && g->spc && !(g->spc & (g->spc - 1)) &&
         g->rsvd >= 8 && (g->nf == 1 || g->nf == 2) && !r16(17) && !r16(19) && !r16(22) && g->tot && g->fatsz &&
         memcmp(b + 82, "FAT32   ", 8) == 0 && g->tot <= g->ke - g->ks + 1 &&
         g->fsinfo && g->fsinfo < g->rsvd && g->bkboot && g->bkboot < g->rsvd;
    KernelHeap::Free(b);
    const uint64_t d0 = g->rsvd + (uint64_t)g->nf * g->fatsz;
    if (!ok || d0 + 65600ull * g->spc >= g->tot) { s_cpy(why, "KURONO is not a FAT32 volume that can get smaller", cap); return false; }
    g->data0 = (uint32_t)d0;
    const uint32_t clusters = (g->tot - g->data0) / g->spc;
    if (((uint64_t)clusters + 2) * 4 > (uint64_t)g->fatsz * d->ssz) { s_cpy(why, "KURONO's file table does not fit its size", cap); return false; }
    const uint32_t hi = fat_highest(g, clusters);
    if (hi < 2) { s_cpy(why, "KURONO's file table could not be read", cap); return false; }
    uint64_t need = d0 + (uint64_t)(hi - 1) * g->spc + GROW_KURONO_FREE / d->ssz;
    if (need < GROW_KURONO_MIN / d->ssz) need = GROW_KURONO_MIN / d->ssz;
    if (need < d0 + 65600ull * g->spc) need = d0 + 65600ull * g->spc;   // fewer clusters would be a FAT16
    g->lowest = align_up(g->ks + need, al);
    if (g->lowest > g->ks + g->tot || g->lowest >= g->ds) { s_cpy(why, "KURONO has no room to give away", cap); return false; }
    return true;
}
}

// how big KURONO-DATA could get, 0 when it cannot or it is not worth it. now: its size today. reads only.
uint64_t GrowRoom(uint64_t* now) {
    const int disk = DataFs::KuronoDisk();
    char why[96] = "";
    Grow* g = disk < 0 ? nullptr : (Grow*)KernelHeap::Alloc(sizeof(Grow));
    if (!g) return 0;
    const bool ok = grow_look(disk, g, why, sizeof(why));
    const uint64_t have = ok ? (g->de - g->ds + 1) * g->d.ssz : 0, room = ok ? (g->ds - g->lowest) * g->d.ssz : 0;
    KernelHeap::Free(g);
    if (now) *now = have;
    if (!ok) { SerialLogger::Log("[grow] no offer: "); SerialLogger::Log(why); SerialLogger::Log("\r\n"); }
    return room >= 2048ull * MIB && room >= 2 * have ? room : 0;
}

// a new volume in the empty end of KURONO with everything `from` holds, read back and compared.
// nothing that is in use changes: a power cut here leaves the disk as it was.
int GrowPrepare(int disk, uint64_t want_mb, Ext4Vol* from, char* why, int cap) {
    if (!why || cap < 2 || !from) return -1;
    why[0] = 0;
    ExtGuard extguard;
    if (!g_grow) g_grow = (Grow*)KernelHeap::Alloc(sizeof(Grow));
    Grow* g = g_grow;
    if (!g) { s_cpy(why, "out of memory", cap); return -1; }
    if (NVMe::WriteGuardOn()) { s_cpy(why, "the disk write guard is on: turn it off in Settings > Storage", cap); return -1; }
    if (!grow_look(disk, g, why, cap)) return -1;
    const DiskX* d = &g->d;
    const uint64_t al = (MIB + d->ssz - 1) / d->ssz;
    g->ns = align_up(g->ks + GROW_KURONO_AUTO / d->ssz, al);
    if (want_mb) {
        const uint64_t want = want_mb * MIB / d->ssz;
        g->ns = want >= g->ds - g->lowest ? g->lowest : ((g->ds - want) / al) * al;
    }
    if (g->ns < g->lowest) g->ns = g->lowest;
    uint64_t blocks = 0, bfree = 0, files = 0, ffree = 0;
    uint32_t bs = 0;
    if (from->StatFs(&blocks, &bfree, &files, &ffree, &bs) != 0) { s_cpy(why, "the size of your files could not be read", cap); return -1; }
    const uint64_t used = (blocks - bfree) * bs, size = g->ns < g->ds ? (g->ds - g->ns) * d->ssz : 0;
    if (g->ns > g->ks + g->tot || size < used + used / 4 + 256 * MIB || size < 2 * (g->de - g->ds + 1) * d->ssz) {
        s_cpy(why, "there is too little room for it", cap);
        return -1;
    }
    ext_arm(d->dev);
    if (!ext_add(d->ssz, g->ns, g->ds - 1)) { s_cpy(why, "the new place is not free", cap); return -1; }
    for (int i = 0; i < d->nparts; i++) {
        const KinPart& p = d->parts[i].p;
        if (p.start_lba != g->ks && p.start_lba < g->ds && p.last_lba >= g->ns) { s_cpy(why, "the new place is not free", cap); return -1; }
    }
    SerialLogger::Log("[grow] new volume of "); SerialLogger::LogDec((int)(size >> 20)); SerialLogger::Log(" MB at lba ");
    SerialLogger::LogDec((int)g->ns); SerialLogger::Log("\r\n");
    KinPlan plan;
    memset(&plan, 0, sizeof(plan));
    plan.data_start_lba = g->ns;
    plan.data_last_lba = g->ds - 1;
    if (!install_data_volume(d, &plan, nullptr, why, cap)) return -1;
    DataDev dd = { d->dev, d->ssz, d };
    Ext4DevOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.read = data_dev_read; ops.write = data_dev_write; ops.flush = data_dev_flush;
    ops.ctx = &dd;
    ops.part_offset = g->ns * (uint64_t)d->ssz;
    ops.dev_id = 0xDA7A0000u + (uint32_t)d->dev;
    VolCopy::Stats st;
    int err = 0;
    Ext4Vol* to = Ext4Vol::Mount(ops, E4V_JOURNAL, &err);
    if (!to) { s_cpy(why, "the new volume could not be opened", cap); return -1; }
    bool ok = VolCopy::Copy(from, to, &st);
    const int un = to->Unmount(true);
    if (!ok || un != 0) {
        s_cpy(why, "a file could not be copied: ", cap); s_cat(why, st.bad[0] ? st.bad : "the last write", cap);
        return -1;
    }
    // the volume counts its own files: a listing that misses some would miss them in the comparison
    // too. ten numbers are the file system's own.
    if (files - ffree != (uint64_t)st.nodes + 10) {
        SerialLogger::Log("[grow] the volume holds "); SerialLogger::LogDec((int)(files - ffree - 10)); SerialLogger::Log(" files and folders, seen ");
        SerialLogger::LogDec((int)st.nodes); SerialLogger::Log("\r\n");
        s_cpy(why, "not every file was found, so nothing was changed", cap);
        return -1;
    }
    grow_cut(1);
    // opened again: the bytes come from the disk, not from what was kept in memory
    ops.write = nullptr;
    to = Ext4Vol::Mount(ops, E4V_RO, &err);
    if (!to) { s_cpy(why, "the new volume could not be read again", cap); return -1; }
    ok = VolCopy::Same(from, to, &st);
    to->Unmount(true);
    if (!ok) { s_cpy(why, "a copied file is not the same: ", cap); s_cat(why, st.bad, cap); return -1; }
    SerialLogger::Log("[grow] copied and compared: "); SerialLogger::LogDec((int)st.files); SerialLogger::Log(" files, ");
    SerialLogger::LogDec((int)st.dirs); SerialLogger::Log(" folders, "); SerialLogger::LogDec((int)st.links); SerialLogger::Log(" links, ");
    SerialLogger::LogDec((int)(st.bytes >> 10)); SerialLogger::Log(" KB, left out "); SerialLogger::LogDec((int)st.skipped); SerialLogger::Log("\r\n");
    return 0;
}

// KURONO's file system gets smaller first: inside its old partition that is a good volume, whenever
// the power goes. then the partition table. the old volume stays untouched behind the new one.
int GrowCommit(char* why, int cap) {
    if (!why || cap < 2 || !g_grow) return -1;
    why[0] = 0;
    ExtGuard extguard;
    Grow* now = (Grow*)KernelHeap::Alloc(sizeof(Grow));
    Grow* g = g_grow;
    if (!now) { s_cpy(why, "out of memory", cap); return -1; }
    const bool same = grow_look(g->d.dev, now, why, cap) && now->ks == g->ks && now->ke == g->ke && now->ds == g->ds && now->de == g->de &&
                      now->tot == g->tot && now->lowest <= g->ns;
    KernelHeap::Free(now);
    if (!same) { if (!why[0]) s_cpy(why, "the disk changed meanwhile", cap); return -1; }
    const DiskX* d = &g->d;
    const uint32_t ssz = d->ssz, tot = (uint32_t)(g->ns - g->ks);
    uint8_t* b = (uint8_t*)KernelHeap::Alloc(ssz);
    if (!b) { s_cpy(why, "out of memory", cap); return -1; }
    ext_arm(d->dev);
    bool ok = ext_add(ssz, g->ks, g->ks + g->rsvd - 1);
    auto put = [&](uint32_t sec, bool boot) {
        const uint64_t off = (g->ks + sec) * (uint64_t)ssz;
        if (!BlockDev::ReadBytes(d->dev, off, ssz, b)) return false;
        if (boot) {
            if (b[510] != 0x55 || b[511] != 0xAA || rd32(b + 32) != g->tot) return false;
            wr32(b + 32, tot);
        } else {
            if (rd32(b) != 0x41615252u || rd32(b + 484) != 0x61417272u) return true;
            wr32(b + 488, 0xFFFFFFFFu);   // free clusters: not known, whoever needs it counts
            wr32(b + 492, 0xFFFFFFFFu);
        }
        return disk_write(d->dev, off, ssz, b);
    };
    ok = ok && put(g->bkboot, true) && put(g->fsinfo, false) && put(0, true) && disk_flush(d);
    ext_disarm();
    KernelHeap::Free(b);
    if (!ok) { s_cpy(why, "KURONO's size could not be written", cap); return -1; }
    grow_cut(2);
    const GptHdr* h = &d->gpt;
    const uint32_t eb = h->nentries * h->esize;
    uint8_t* ent = (uint8_t*)KernelHeap::Alloc(eb);
    if (!ent || !BlockDev::ReadBytes(d->dev, h->entries_lba * (uint64_t)ssz, eb, ent)) {
        if (ent) KernelHeap::Free(ent);
        s_cpy(why, "the partition table could not be read", cap);
        return -1;
    }
    int kn = 0, vn = 0;
    for (uint32_t i = 0; i < h->nentries; i++) {
        GptEnt* e = (GptEnt*)(ent + (uint64_t)i * h->esize);
        if (guid_zero(e->type)) continue;
        if (e->first == g->ks && e->last == g->ke) { e->last = g->ns - 1; kn++; }
        else if (e->first == g->ds && e->last == g->de) { e->first = g->ns; vn++; }
    }
    if (kn != 1 || vn != 1) { KernelHeap::Free(ent); s_cpy(why, "the partition table changed meanwhile", cap); return -1; }
    if (!write_gpt_entries(d, ent, eb, why, cap)) return -1;
    grow_cut(3);
    SerialLogger::Log("[grow] done: KURONO-DATA starts at lba "); SerialLogger::LogDec((int)g->ns); SerialLogger::Log("\r\n");
    return 0;
}
void AllowReinstall(bool on) { g_reinst_ok = on; }
void SetReinstall(bool on) { g_reinst_want = on && g_reinst_ok; }
void SetSetupFile(bool on, bool fw) { g_setup_want = on; g_setup_fw = on && fw; }

// where boot files go: only the KURONO partition, or also \EFI\KURONO on an existing ESP.
// esp_start picks the ESP by first lba, or 0 for the plan's choice. a shared request matching no
// partition is kept and Install refuses it clearly.
void SetBootTarget(uint32_t mode, uint64_t esp_start) {
    g_boot_target = mode == KIN_BOOT_SHARED ? KIN_BOOT_SHARED : KIN_BOOT_OWN;
    g_boot_esp_start = esp_start;
}
void SetBootEntry(bool on) { g_boot_entry = on ? 1u : 0u; }
int  BootEntryState() { return g_entry_state; }
void RefuseBootEntry() { g_entry_refuse = true; }
bool KuronoBootNext() { return boot_next_kurono(); }
uint32_t BootTarget() { return g_boot_target; }
// what the last Plan saw: how many EFI partitions the disk has, and the choice
int EspCount() { return g_esp_scanned ? g_esp_seen_n : 0; }
bool EspAt(int i, uint64_t* start_lba, uint64_t* bytes, uint64_t* free_bytes) {
    if (i < 0 || i >= g_esp_seen_n) return false;
    if (start_lba) *start_lba = g_esp_seen[i].start;
    if (bytes) *bytes = g_esp_seen[i].bytes;
    if (free_bytes) *free_bytes = g_esp_seen[i].free_bytes;
    return true;
}

int RefillPack() {
    int wrote = 0;
    for (int i = 0; i < PACK_FILE_N; i++) {
        uint32_t len = payload_bytes(g_pack_files[i].start, g_pack_files[i].end);
        if (!len) continue;
        uint8_t n83[11];
        short_name(g_pack_files[i].name, n83);
        uint64_t sz = 0;
        if (DiskLog::StatRootFile((const char*)n83, &sz) == 0 && sz > 0) continue;
        if (DiskLog::WriteRootFile((const char*)n83, g_pack_files[i].start, len) == 0) wrote++;
    }
    const uint8_t* walls = wall_payload();
    for (int i = 0; walls && i < WALL_N; ++i) {
        uint8_t n83[11];
        short_name(wall_names[i], n83);
        uint64_t sz = 0;
        if (DiskLog::StatRootFile((const char*)n83, &sz) == 2 &&
            DiskLog::WriteRootFile((const char*)n83, walls + i * WALL_BYTES, WALL_BYTES) == 0) wrote++;
    }
    int dn = DriverSet::Count();
    for (int i = 0; i < dn; i++) {
        char n83[12];
        const uint8_t* d = nullptr;
        uint32_t len = 0;
        if (!DriverSet::At(i, n83, &d, &len) || !len) continue;
        uint64_t sz = 0;
        if (DiskLog::StatRootFile(n83, &sz) == 0 && sz > 0) continue;
        if (DiskLog::WriteRootFile(n83, d, len) == 0) wrote++;
    }
    return wrote;
}

bool PayloadAvailable() {
    return payload_bytes(_binary_kurono_installer_efi_efi_start,
                         _binary_kurono_installer_efi_efi_end) > 0;
}

int Scan(KinList* out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->magic = KIN_LIST_MAGIC;
    int n = BlockDev::Count();
    for (int i = 0; i < n && (int)out->count < KIN_MAX_DISKS; i++) {
        DiskX d;
        if (!scan_disk(i, &d)) continue;
        fill_disk(&d, &out->disks[out->count]);
        out->count++;
    }
    return (int)out->count;
}

void SetRecoveryPartition(bool on) { g_rec_on = on; }

bool Safety(int dev, DiskSafety* out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    DiskX d;
    if (!scan_disk(dev, &d)) return false;
    out->os_mask = d.os_mask;
    out->running = is_running_disk(&d);
    out->readonly = NVMe::WriteGuardOn();
    os_line_for(d.os_mask, out->line, sizeof(out->line));
    return true;
}

// false only when DATAFS.CFG on that KURONO says that this volume is not finished
static bool data_is_store(const DiskX* d, const PartX* k, const uint8_t guid[16]) {
    BkVol::Vol v;
    BkVol::Ent e;
    const char* w = "";
    const uint64_t n = k->p.last_lba - k->p.start_lba + 1;
    if (n > 0xFFFFFFFFull || !BkVol::Open(&v, d->dev, k->p.start_lba, n, false, &w)) return true;
    static char b[4097];
    b[0] = 0;
    if (BkVol::Find(&v, v.root, "DATAFS  CFG", &e) == 0 && e.size > 0 && e.size < sizeof(b)) {
        BkVol::Rd rd;
        BkVol::RdOpen(&rd, &e);
        b[BkVol::RdAt(&v, &rd, 0, b, (uint32_t)e.size) ? e.size : 0] = 0;
    }
    BkVol::Close(&v);
    char gt[40];
    guid_text(guid, gt);
    auto has = [&](const char* s) {
        for (const char* p = b; *p; p++) { int i = 0; while (s[i] && p[i] == s[i]) i++; if (!s[i]) return true; }
        return false;
    };
    return !has("state=") || has("state=ready") || !has(gt);
}

int Plan(int disk, uint32_t kfs_mb, KinPlan* out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->magic = KIN_PLAN_MAGIC;
    out->disk_index = disk;
    out->payloads = PayloadAvailable() ? 1 : 0;
    DiskX d;
    if (!scan_disk(disk, &d)) {
        plan_refuse(out, "could not read this disk");
        return -1;
    }
    s_cpy(out->disk_name, d.name, sizeof(out->disk_name));
    s_cpy(out->model, d.model, sizeof(out->model));
    out->has_other_os = d.has_other ? 1 : 0;
    out->os_mask = d.os_mask;
    os_line_for(d.os_mask, out->os_line, sizeof(out->os_line));
    copy_parts(&d, out);
    // the shared ESP: what is on the disk, for the layout page's choice (read only)
    out->boot_target = g_boot_target;
    out->boot_entry = g_boot_entry;
    out->esp_need_bytes = (uint64_t)payload_bytes(_binary_kurono_installer_efi_efi_start,
                                                _binary_kurono_installer_efi_efi_end) + 64ull * 1024ull;
    esp_candidates(&d, out);
    if (is_running_disk(&d)) {
        out->running_disk = 1;
        plan_refuse(out, "Kurono is running from this drive");
        return -1;
    }
    if (!out->payloads) {
        plan_refuse(out, "this kernel has no embedded EFI loader; boot the full kernel");
        return -1;
    }
    if (installer_kernel_missing()) {
        plan_refuse(out, "this setup has no kernel to write (the base kernel was not passed as a module); boot from the setup EFI loader");
        return -1;
    }
    if (d.scheme == KIN_SCHEME_BAD) {
        plan_refuse(out, "the partition table on this disk is damaged; refusing to touch it");
        return -1;
    }
    if (d.kurono_count > 1) {
        plan_refuse(out, "this disk has more than one KURONO partition; refusing to guess");
        return -1;
    }
    bool reinstall = false;
    int ri = -1;
    if (d.kurono_count == 1) {
        for (int i = 0; i < d.nparts; i++)
            if (d.parts[i].p.flags & KIN_PART_KURONO) { ri = i; break; }
        char vwhy[72];
        vwhy[0] = 0;
        bool erasable = false;
        uint64_t part_sectors = ri >= 0 ? d.parts[ri].p.last_lba - d.parts[ri].p.start_lba + 1 : 0;
        bool good = ri >= 0 && (s_eq(d.parts[ri].p.fstype, "fat32") || s_eq(d.parts[ri].p.fstype, "unknown")) &&
                    kurono_vol_valid(d.dev, d.ssz, d.parts[ri].p.start_lba,
                                     part_sectors, vwhy, sizeof(vwhy), &erasable);
        bool was_fmt = false;
        bool marker_ok = ri >= 0 && d.scheme == KIN_SCHEME_GPT &&
                         kurono_marker_valid(d.dev, d.ssz, d.parts[ri].p.start_lba, d.parts[ri].unique, &was_fmt);
        // a KURONO-DATA with a file system is the user's files and stays: a reinstall formats KURONO.
        // not when an install was cut off that was making it, nor when the files are still in
        // KURONO.KFS and on their way there
        for (int i = 0; ri >= 0 && i < d.nparts; i++)
            if ((d.parts[i].p.flags & KIN_PART_DATA) && s_eq(d.parts[i].p.fstype, "ext4") && !was_fmt)
                out->data_keep = data_is_store(&d, &d.parts[ri], d.parts[i].unique) ? 1u : 0u;
        bool other_fs = ri >= 0 && known_other_fs(d.dev, d.ssz, d.parts[ri].p.start_lba, part_sectors);
        if (ri >= 0) {
            out->part_start_lba = d.parts[ri].p.start_lba;
            out->part_last_lba = d.parts[ri].p.last_lba;
            out->part_bytes = d.parts[ri].p.bytes;
        }
        bool erase = good && g_reinst_ok && g_reinst_want && d.scheme == KIN_SCHEME_GPT &&
                     mem_eq(d.parts[ri].type_guid, GUID_BASIC_DATA, 16);
        if (good) SerialLogger::Log("[installer] KURONO partition holds a working install\r\n");
        else if (other_fs) SerialLogger::Log("[installer] KURONO partition holds another filesystem; refused\r\n");
        else if (marker_ok) SerialLogger::Log("[installer] KURONO partition is an unfinished install (marker matches)\r\n");
        else SerialLogger::Log("[installer] KURONO partition is not a working install; no valid marker (real reinstall only)\r\n");
        if (good && !erase) {
            out->can_erase = g_reinst_ok && d.scheme == KIN_SCHEME_GPT && mem_eq(d.parts[ri].type_guid, GUID_BASIC_DATA, 16) ? 1u : 0u;
            out->mode = KIN_PLAN_EXISTING;
            out->has_existing = 1;
            out->kfs_bytes = 0;
            out->log_bytes = 0;
            out->ok = 1;
            s_cpy(out->why, "Kurono is already installed on this disk", sizeof(out->why));
            return 0;
        }
        // no working install: the right install marker alone makes it an unfinished install;
        // without it, only the real reinstall text and tick box may erase it. a recognisable
        // other filesystem on a KURONO-named partition stays refused.
        if (ri < 0 || d.scheme != KIN_SCHEME_GPT || other_fs ||
            (!marker_ok && (!mem_eq(d.parts[ri].type_guid, GUID_BASIC_DATA, 16) || (!erasable && !erase)))) {
            plan_refuse(out, "The KURONO partition on this disk holds other data, not Kurono; refusing to erase it");
            return -1;
        }
        if (!vwhy[0]) s_cpy(vwhy, marker_ok ? "its install did not finish" : "it has no working install", sizeof(vwhy));
        reinstall = true;
        out->has_existing = 1;
        out->reinstall = 1;
        out->erase_valid = (erase || !marker_ok) ? 1u : 0u;
        s_cpy(out->broken_why, vwhy, sizeof(out->broken_why));
    }

    uint64_t first_usable = 0, last_usable = 0;
    if (d.scheme == KIN_SCHEME_GPT) {
        out->mode = KIN_PLAN_APPEND;
        first_usable = d.gpt.first_usable;
        last_usable = d.gpt.last_usable;
    } else if (d.scheme == KIN_SCHEME_MBR) {
        // only the four primary entries are carried over: logical partitions would be gone
        for (int i = 0; i < d.nparts; i++)
            if (s_eq(d.parts[i].p.typestr, "MBR type 0x05") || s_eq(d.parts[i].p.typestr, "MBR type 0x0f") ||
                s_eq(d.parts[i].p.typestr, "MBR type 0x85")) {
                plan_refuse(out, "this disk has logical partitions, which converting it would remove; refusing");
                return -1;
            }
        out->mode = KIN_PLAN_CONVERT;
        out->need_convert = 1;
        uint32_t entry_sectors = (MAX_GPT_ENTRIES * 128u + d.ssz - 1) / d.ssz;
        first_usable = 2 + entry_sectors;
        if (first_usable < 34) first_usable = 34;
        last_usable = d.total_lba - 2 - entry_sectors;
    } else {
        out->mode = KIN_PLAN_CREATE;
        uint32_t entry_sectors = (MAX_GPT_ENTRIES * 128u + d.ssz - 1) / d.ssz;
        first_usable = 2 + entry_sectors;
        if (first_usable < 34) first_usable = 34;
        last_usable = d.total_lba - 2 - entry_sectors;
        if (last_usable <= first_usable) {
            plan_refuse(out, "the disk is too small for a gpt");
            return -1;
        }
    }
    if (d.scheme != KIN_SCHEME_MBR) {
        // existing gpt partitions may not intrude into the backup area.
        for (int i = 0; i < d.nparts; i++) {
            if (d.parts[i].p.start_lba < first_usable || d.parts[i].p.last_lba > last_usable) {
                plan_refuse(out, "an existing partition leaves no room for a gpt backup table");
                return -1;
            }
        }
    } else {
        for (int i = 0; i < d.nparts; i++) {
            if (d.parts[i].p.start_lba < first_usable) {
                plan_refuse(out, "an existing partition starts inside the area gpt needs");
                return -1;
            }
            if (d.parts[i].p.last_lba > last_usable) {
                plan_refuse(out, "an existing partition reaches the end of the disk; no room for the backup gpt");
                return -1;
            }
        }
    }
    // a fresh whole-disk install also gets a hidden recovery partition at the end
    // of the disk when there is plenty of room. never on an existing table.
    g_rec_start = g_rec_last = 0;
    if (g_rec_on && out->mode == KIN_PLAN_CREATE && d.nparts == 0 &&
        (last_usable - first_usable + 1) * (uint64_t)d.ssz >= REC_MIN_DISK) {
        uint64_t al = (MIB + d.ssz - 1) / d.ssz;
        uint64_t rs = ((last_usable + 1 - REC_BYTES / d.ssz) / al) * al;
        uint64_t rl = ((last_usable + 1) / al) * al - 1;
        if (rs > first_usable && rl > rs && rl <= last_usable) {
            g_rec_start = rs; g_rec_last = rl;
            last_usable = rs - 1;
        }
    }
    // what the install itself needs on the volume, before it can say how small KURONO may be
    out->log_bytes = LOG_BYTES;
    uint64_t efi_len = payload_bytes(_binary_kurono_installer_efi_efi_start,
                                     _binary_kurono_installer_efi_efi_end);
    uint64_t emg_len = payload_bytes(_binary_kurono_installer_emergency_efi_start,
                                     _binary_kurono_installer_emergency_efi_end);
    uint64_t reserve = FAT_OVERHEAD + LOG_BYTES + 2ull * efi_len + emg_len + pack_files_bytes() + setup_clip_bytes();
    reserve += firmware_bytes();   // the ISO's Wi-Fi firmware for this machine
    if (installer_file_kernel()) {
        uint32_t klen = 0;
        installer_kernel_payload(&klen);
        reserve += klen;
    }
    uint64_t copied = reserve;     // what the install really copies, without an inside guest image
    uint64_t guest_extra = g_guest_bytes ? g_guest_bytes + GUEST_SLACK : 0;
    if (g_guest_bytes) reserve += guest_extra;
    // KURONO-DATA: on unless kurono.datafs=kfs. A reinstall uses the KURONO-DATA that is
    // there; without one KURONO's own range is split in two (see split below).
    bool dfs = installer_datafs(&d);
    uint64_t min_part, def_part;
    if (dfs) {
        // default max(1 GiB, 2 x copied + 256 MiB) + the guest image when inside;
        // the user can lower it on the layout page to copied + 256 MiB + guest
        min_part = copied + guest_extra + 256ull * MIB;
        def_part = 2ull * copied + 256ull * MIB;
        if (def_part < 1024ull * MIB) def_part = 1024ull * MIB;
        def_part += guest_extra;
        min_part = align_up(min_part, MIB);
        def_part = align_up(def_part, MIB);
    } else {
        min_part = reserve + (g_guest_bytes ? 256ull * MIB : 64ull * MIB);
        if (min_part < MIN_PART_BYTES) min_part = MIN_PART_BYTES;
        min_part = align_up(min_part, MIB);
        def_part = max_part_bytes();
    }
    int data_idx = -1;
    if (reinstall) {
        int dc = 0;
        for (int i = 0; i < d.nparts; i++)
            if (d.parts[i].p.flags & KIN_PART_DATA) { dc++; data_idx = i; }
        if (dc > 1) { plan_refuse(out, "this disk has more than one KURONO-DATA partition; refusing to guess"); return -1; }
    }
    bool split = false;

    uint64_t ps, pl, gap_last = 0;
    if (reinstall) {
        // the same partition again: its range is the target, nothing else moves
        ps = d.parts[ri].p.start_lba;
        pl = d.parts[ri].p.last_lba;
        gap_last = pl;
        if ((pl - ps + 1) * (uint64_t)d.ssz < MIN_PART_BYTES) {
            plan_refuse(out, "The KURONO partition on this disk is too small to install into (it needs about 300 MB)");
            return -1;
        }
        out->mode = KIN_PLAN_REINSTALL;
        out->part_min_bytes = out->part_max_bytes = (pl - ps + 1) * (uint64_t)d.ssz;
        if (dfs && data_idx < 0) {
            // KURONO gets smaller at the same start, KURONO-DATA takes the rest of its range and
            // the free space right behind it. no other entry is touched.
            uint64_t end = last_usable;
            for (int i = 0; i < d.nparts; i++)
                if (d.parts[i].p.start_lba > ps && d.parts[i].p.start_lba - 1 < end) end = d.parts[i].p.start_lba - 1;
            if (d.total_lba > 34 && end > d.total_lba - 35) end = d.total_lba - 35;
            uint64_t al = (MIB + d.ssz - 1) / d.ssz;
            uint64_t end_ex = ((end + 1) / al) * al;
            uint64_t range = end_ex > ps ? ((end_ex - ps) * (uint64_t)d.ssz / MIB) * MIB : 0;
            bool free_entry = false;
            if (range >= min_part + DATA_MIN_BYTES + MIB) free_entry = gpt_free_entry(&d);
            if (free_entry) {
                uint64_t maxp = range - DATA_MIN_BYTES - MIB;
                if (maxp > FAT32_MAX_BYTES) maxp = FAT32_MAX_BYTES;
                uint64_t want = g_want_part_bytes ? g_want_part_bytes : def_part;
                // small ranges: files matter more than spare room beside the kernels
                if (!g_want_part_bytes && want > range / 2) want = range / 2;
                if (want > maxp) want = maxp;
                if (want < min_part) want = min_part;
                want = (want / MIB) * MIB;
                out->old_last_lba = pl;
                pl = ps + want / d.ssz - 1;
                gap_last = end;
                split = true;
                out->split = 1;
            } else {
                dfs = false;
                SerialLogger::Log("[installer] KURONO is too small to split: this install keeps its files in KURONO.KFS\r\n");
            }
        }
    } else {
        FreeGap fg[KIN_MAX_GAPS];
        int ng = list_gaps(&d, first_usable, last_usable, fg, KIN_MAX_GAPS);
        if (!ng) {
            plan_refuse(out, "not enough free space for a KURONO partition (need about 300 MB)");
            return -1;
        }
        int gi = 0;
        for (int i = 1; i < ng; i++) if (fg[i].e - fg[i].s > fg[gi].e - fg[gi].s) gi = i;
        if (g_want_gap) for (int i = 0; i < ng; i++) if (fg[i].s == g_want_gap) gi = i;
        out->gaps_n = (uint32_t)ng;
        out->gap_sel = (uint32_t)gi;
        for (int i = 0; i < ng; i++) { out->gaps[i].start_lba = fg[i].s; out->gaps[i].last_lba = fg[i].e; }
        ps = fg[gi].s;
        gap_last = fg[gi].e;
        // never past the 34 lbas the gpt backup keeps, and in whole MiB
        uint64_t al = (MIB + d.ssz - 1) / d.ssz;
        uint64_t lim = d.total_lba > 34 ? ((d.total_lba - 34) / al) * al : 0;
        uint64_t end_ex = ((gap_last + 1) / al) * al;
        if (end_ex > lim) end_ex = lim;
        uint64_t avail = end_ex > ps ? ((end_ex - ps) * (uint64_t)d.ssz / MIB) * MIB : 0;
        uint64_t lx_need = g_lxp_bytes ? LXP_MIN_BYTES : 0;      // a Linux partition keeps its 4 GB
        uint64_t data_need = dfs ? DATA_MIN_BYTES : 0;           // KURONO-DATA keeps its 64 MB
        uint64_t max_part = avail > lx_need + data_need ? avail - lx_need - data_need : 0;
        if (max_part > FAT32_MAX_BYTES) max_part = FAT32_MAX_BYTES;
        if (avail < min_part) {
            plan_refuse(out, g_guest_bytes ? "not enough free space for kurono and its 3 GB linux disk (choose no linux, or free more space)"
                                           : "not enough free space for a KURONO partition (need about 300 MB)");
            return -1;
        }
        if (max_part < min_part) {
            plan_refuse(out, lx_need ? "not enough free space for a Linux partition next to Kurono (it needs 4 GB)"
                         : (dfs ? "not enough free space for the Kurono data partition (need at least 64 MB)"
                                : "not enough free space for a KURONO partition (need about 300 MB)"));
            return -1;
        }
        uint64_t want = g_want_part_bytes ? g_want_part_bytes : (dfs ? def_part : max_part_bytes());
        if (want > max_part) want = max_part;
        if (want < min_part) want = min_part;
        want = (want / MIB) * MIB;
        pl = ps + want / d.ssz - 1;
        out->part_min_bytes = min_part;
        out->part_max_bytes = max_part;
    }
    out->kfs_cap_bytes = dfs ? 0 : KFS_MAX;
    out->part_start_lba = ps;
    out->part_last_lba = pl;
    out->part_bytes = (pl - ps + 1) * (uint64_t)d.ssz;
    // the guest's own partition: after KURONO, in the rest of the same gap, 1 MiB
    // aligned at both ends, never past the gap (so never over a partition or the
    // recovery range, which the gap already excludes)
    if (g_lxp_bytes && !reinstall) {
        uint64_t al = (MIB + d.ssz - 1) / d.ssz;
        uint64_t ls = align_up(pl + 1, al);
        uint64_t ae = ((gap_last + 1) / al) * al;   // exclusive, aligned down
        // and 34 lbas clear of the disk's end, the same margin Install checks
        uint64_t lim = d.total_lba > 34 ? ((d.total_lba - 34) / al) * al : 0;
        if (ae > lim) ae = lim;
        uint64_t avail = ae > ls ? (ae - ls) * (uint64_t)d.ssz : 0;
        avail = (avail / MIB) * MIB;
        // KURONO-DATA stays after the Linux partition, so keep its minimum
        if (dfs && avail > DATA_MIN_BYTES) avail = ((avail - DATA_MIN_BYTES) / MIB) * MIB;
        else if (dfs) avail = 0;
        out->lx_max_bytes = avail;
        if (avail < LXP_MIN_BYTES) {
            plan_refuse(out, dfs ? "not enough free space for a Linux partition next to Kurono and its data partition"
                                 : "not enough free space for a Linux partition next to Kurono (it needs 4 GB)");
            return -1;
        }
        uint64_t want = g_lxp_bytes < avail ? g_lxp_bytes : avail;
        out->lx_start_lba = ls;
        out->lx_last_lba = ls + want / d.ssz - 1;
        out->lx_bytes = want;
        if (out->lx_last_lba > gap_last || out->lx_last_lba > last_usable || out->lx_start_lba <= pl) {
            plan_refuse(out, "the Linux partition does not fit in the free space");
            return -1;
        }
    }
    // KURONO-DATA after KURONO (and KURONO-LINUX when present): default all the
    // remaining free space in the same gap, -/+ on the layout page
    if (dfs && (!reinstall || split)) {
        uint64_t al = (MIB + d.ssz - 1) / d.ssz;
        uint64_t prev = plan_has_lxp(out) ? out->lx_last_lba : out->part_last_lba;
        uint64_t ds = align_up(prev + 1, al);
        uint64_t ae = ((gap_last + 1) / al) * al;
        uint64_t lim = d.total_lba > 34 ? ((d.total_lba - 34) / al) * al : 0;
        if (ae > lim) ae = lim;
        uint64_t davail = ae > ds ? ((ae - ds) * (uint64_t)d.ssz / MIB) * MIB : 0;
        out->data_min_bytes = DATA_MIN_BYTES;
        out->data_max_bytes = davail;
        if (davail < DATA_MIN_BYTES) {
            plan_refuse(out, "not enough free space for the Kurono data partition (need at least 64 MB)");
            return -1;
        }
        uint64_t dw = g_want_data_bytes ? g_want_data_bytes : davail;
        if (dw > davail) dw = davail;
        if (dw < DATA_MIN_BYTES) dw = DATA_MIN_BYTES;
        dw = (dw / MIB) * MIB;
        out->data_start_lba = ds;
        out->data_last_lba = ds + dw / d.ssz - 1;
        out->data_bytes = dw;
        if (out->data_last_lba > gap_last || out->data_last_lba > last_usable) {
            plan_refuse(out, "the Kurono data partition does not fit in the free space");
            return -1;
        }
    } else if (dfs && reinstall && data_idx >= 0) {
        const PartX* dp = &d.parts[data_idx];
        if (dp->p.start_lba <= pl) {
            plan_refuse(out, "the KURONO-DATA partition is not after KURONO; refusing");
            return -1;
        }
        out->data_start_lba = dp->p.start_lba;
        out->data_last_lba = dp->p.last_lba;
        out->data_bytes = dp->p.bytes;
        out->data_min_bytes = out->data_max_bytes = dp->p.bytes;
        memcpy(out->data_guid, dp->unique, 16);
    }
    if (g_guest_bytes && out->part_bytes < reserve + 256ull * MIB) {
        plan_refuse(out, "not enough free space for kurono and its 3 GB linux disk (choose no linux, or free more space)");
        return -1;
    }
    uint64_t kfs = out->part_bytes > reserve ? out->part_bytes - reserve : 0;
    if (kfs > KFS_MAX) kfs = KFS_MAX;
    if (kfs_mb) {
        uint64_t want = (uint64_t)kfs_mb * MIB;
        if (want > kfs) want = kfs;
        if (want < 64ull * MIB) want = 64ull * MIB;
        kfs = want;
    }
    kfs = (kfs / MIB) * MIB;
    if (dfs) {
        out->kfs_bytes = 0;   // the persistent tree lives on KURONO-DATA
    } else {
        if (kfs < 64ull * MIB) {
            plan_refuse(out, "not enough free space for KURONO.KFS (need at least 64 MB)");
            return -1;
        }
        out->kfs_bytes = kfs;
    }
    // rewriting a table that holds another os, or writing a table over a whole
    // disk filesystem, needs the second confirmation. a gpt disk with free
    // space for the new partition does not.
    if (out->os_mask && (out->mode == KIN_PLAN_CONVERT ||
                         (out->mode == KIN_PLAN_CREATE && (out->os_mask & KIN_OS_WHOLE))))
        out->need_os_ack = 1;
    if (reinstall) out->need_os_ack = 1;   // formatting a partition: its own tick box
    if (NVMe::WriteGuardOn()) {
        out->guard_blocked = 1;
        // off by default; on through Settings > Storage or kurono.diskguard=1
        plan_refuse(out, NVMe::GuardPolicy() == 1
                             ? "the disk write guard (kurono.diskguard=1) blocks partition changes"
                             : "the disk write guard is on: turn it off in Settings > Storage");
        return -1;
    }
    out->ok = 1;
    s_cpy(out->why, out->mode == KIN_PLAN_CONVERT
                        ? "an old MBR table will be converted to GPT; existing partitions are preserved"
                        : (reinstall ? "the unfinished KURONO partition will be formatted again"
                                     : "a KURONO partition will be created in free space"),
           sizeof(out->why));
    return 0;
}

static bool g_stale_test = false;
void SetStaleTest(bool on) { g_stale_test = on; }   // kurono.disklog.staletest=1

int Install(int disk, uint32_t kfs_mb, uint32_t convert_ack, uint32_t keep_ack,
            uint32_t os_ack, Progress* prog, char* why, int cap) {
    if (!why || cap < 2) return -1;
    why[0] = 0;
    ExtGuard extguard;   // no raw write is allowed once this function returns
    // an unguarded live session must not autosave its raw store over the table
    // this install is about to write (fs/persist.cpp)
    PersistStore::BlockRawStore();
    progress(prog, 1, "checking the disk");
    KinPlan plan;
    if (Plan(disk, kfs_mb, &plan) != 0 || !plan.ok) {
        s_cpy(why, plan.why[0] ? plan.why : "no safe install plan for this disk", cap);
        return -1;
    }
    if (plan.mode == KIN_PLAN_EXISTING) {
        s_cpy(why, "Kurono is already installed on this disk", cap);
        return 0;
    }
    if (plan.need_convert && !convert_ack) {
        s_cpy(why, "the MBR to GPT conversion was not confirmed", cap);
        return -1;
    }
    if (plan.has_other_os && !keep_ack) {
        s_cpy(why, "the existing partitions were not confirmed", cap);
        return -1;
    }
    if (plan.need_os_ack && !os_ack) {
        s_cpy(why, plan.os_line[0] ? plan.os_line : "the other system on this disk was not confirmed", cap);
        return -1;
    }
    progress(prog, 2, "the disk plan is valid");

    DiskX d;
    if (!scan_disk(disk, &d)) {
        s_cpy(why, "could not re-read this disk", cap);
        return -1;
    }
    const bool reinstall = plan.mode == KIN_PLAN_REINSTALL;
    if (reinstall ? d.kurono_count != 1 : d.kurono_count != 0) {
        s_cpy(why, "a KURONO partition appeared on this disk during the install", cap);
        return -1;
    }

    // shared mode: the ESP the setup chose (0 = the plan's recommendation) must be
    // one this disk has, with room. checked before the partition table is written,
    // so a full or vanished ESP leaves the disk exactly as it was.
    const bool shared = g_boot_target == KIN_BOOT_SHARED;
    if (shared) {
        uint64_t want = g_boot_esp_start;
        if (!want && plan.esp_sel != 0xFFFFFFFFu && plan.esp_sel < plan.parts_n) want = plan.parts[plan.esp_sel].start_lba;
        bool found = false;
        for (int i = 0; i < d.nparts && want; i++) {
            uint64_t fr = 0;
            char w[96]; w[0] = 0;
            if (d.parts[i].p.start_lba != want) continue;
            if (!esp_candidate(&d.parts[i], d.total_lba, &fr, w, sizeof(w)) || !esp_free(d.dev, &d.parts[i], &fr, w, sizeof(w))) {
                s_cpy(why, w[0] ? w : "the chosen EFI partition cannot be written", cap);
                return -1;
            }
            uint64_t need = (uint64_t)payload_bytes(_binary_kurono_installer_efi_efi_start,
                                                   _binary_kurono_installer_efi_efi_end) + 64ull * 1024ull;
            if (fr < need) { s_cpy(why, "the chosen EFI partition has no room for Kurono's loader", cap); return -1; }
            g_boot_esp_start = want;
            found = true;
            break;
        }
        if (!found) { s_cpy(why, "the EFI partition this plan chose is gone", cap); return -1; }
    }

    // both copies the same before anything else is written: the primary one counts, the
    // entries only the backup has are our own, never filled ones
    if (d.stale_backup) {
        GptRepair::Info* gi = (GptRepair::Info*)KernelHeap::Alloc(sizeof(GptRepair::Info));
        bool same = false;
        if (!gi) s_cpy(why, "out of memory checking the partition table", cap);
        else if (GptInspect(disk, gi) != 0 || !own_leftover(disk, d.ssz, gi)) s_cpy(why, "the partition table changed while the install was starting", cap);
        else { GptRepair::Fingerprint fp = gi->fp; same = GptRepairNow(disk, fp, gi, why, cap); }
        if (gi) KernelHeap::Free(gi);
        if (!same) return -1;
        SerialLogger::Log("[installer] the backup partition table of an install that was cut off is undone\r\n");
    }

    progress(prog, 4, reinstall ? "keeping the partition table"
                                : plan.mode == KIN_PLAN_CONVERT ? "converting the partition table"
                                                                : "writing the partition table");
    g_lxp_guid_ok = false;
    g_data_guid_ok = false;
    bool lxp = !reinstall && plan_has_lxp(&plan);
    g_old_lx_len = 0;
    for (int i = 0; reinstall && i < d.nparts; i++) {
        if (!(d.parts[i].p.flags & KIN_PART_KURONO) || d.parts[i].p.start_lba != plan.part_start_lba) continue;
        BkVol::Vol v;
        BkVol::Ent e;
        const char* w = "";
        uint64_t n = d.parts[i].p.last_lba - d.parts[i].p.start_lba + 1;
        if (n > 0xFFFFFFFFull || !BkVol::Open(&v, d.dev, d.parts[i].p.start_lba, n, false, &w)) continue;
        if (BkVol::Find(&v, v.root, "LXSETUP CFG", &e) == 0 && e.size > 0 && e.size < sizeof(g_old_lx)) {
            BkVol::Rd rd;
            BkVol::RdOpen(&rd, &e);
            if (BkVol::RdAt(&v, &rd, 0, g_old_lx, (uint32_t)e.size)) {
                g_old_lx[e.size] = 0;
                for (uint32_t k = 0; k + 14 <= e.size; k++)
                    if (__builtin_memcmp(g_old_lx + k, "disk=partition", 14) == 0) g_old_lx_len = (uint32_t)e.size;
            }
        }
        BkVol::Close(&v);
    }
    if (lxp && (!g_lxp_bytes || !g_lxp_distro[0])) { s_cpy(why, "the Linux partition plan is stale", cap); return -1; }
    const uint64_t lx_mib = MIB / d.ssz;
    if (lxp) {
        // every check of the linux partition before the table is written: a refusal
        // after write_gpt would leave a table with an unformatted KURONO
        uint64_t lo = plan.lx_start_lba, hi = plan.lx_last_lba;
        ext_arm(d.dev);
        bool okx = hi - lo + 1 >= 4 * lx_mib && lo > plan.part_last_lba && hi + 34 <= d.total_lba &&
                   ext_add(d.ssz, lo, lo + lx_mib - 1) && ext_add(d.ssz, hi + 1 - lx_mib, hi) && ext_clear_of_parts(&d);
        ext_disarm();
        if (!okx) { s_cpy(why, "the Linux partition would overlap an existing one; refusing to write", cap); return -1; }
    }
    if (plan_has_data(&plan) && !reinstall) {
        // every check of KURONO-DATA before the table is written
        uint64_t lo = plan.data_start_lba, hi = plan.data_last_lba;
        uint64_t prev = plan_has_lxp(&plan) ? plan.lx_last_lba : plan.part_last_lba;
        ext_arm(d.dev);
        bool okd = hi > lo && lo > prev && hi + 34 <= d.total_lba &&
                   ext_add(d.ssz, lo, hi) && ext_clear_of_parts(&d);
        ext_disarm();
        if (!okd) { s_cpy(why, "the Kurono data partition would overlap an existing one; refusing to write", cap); return -1; }
    }
    bool split_reinstall = reinstall && plan.split;
    uint8_t marker_guid[16];
    memset(marker_guid, 0, sizeof(marker_guid));
    if (reinstall) {
        // the KURONO entry is already in the table: it must be the exact range the plan
        // names, and the table itself is not written at all
        bool same = false;
        for (int i = 0; i < d.nparts; i++)
            if ((d.parts[i].p.flags & KIN_PART_KURONO) && d.parts[i].p.start_lba == plan.part_start_lba &&
                d.parts[i].p.last_lba == (plan.split ? plan.old_last_lba : plan.part_last_lba)) {
                same = true;
                memcpy(marker_guid, d.parts[i].unique, 16);
            }
        if (!same) { s_cpy(why, "the KURONO partition changed while the install was starting", cap); return -1; }
        if (split_reinstall) {
            uint64_t lo = plan.data_start_lba, hi = plan.data_last_lba;
            ext_arm(d.dev);
            bool oks = plan.part_last_lba > plan.part_start_lba && lo > plan.part_last_lba && hi > lo && hi + 34 <= d.total_lba &&
                       ext_add(d.ssz, plan.part_start_lba, plan.part_last_lba) && ext_add(d.ssz, lo, hi) && ext_clear_of_parts(&d, true);
            ext_disarm();
            if (!oks) { s_cpy(why, "the Kurono data partition would overlap an existing one; refusing to write", cap); return -1; }
        }
        // this session may have that volume open: its log, its saves, its files
        PersistStore::BlockSavesThisBoot();
        if (s_eq(d.driver, "nvme")) DiskLog::Close();
    } else {
        make_guid(marker_guid);
    }
    // the planned KURONO range must still be safe to format before the marker goes into it
    ext_arm(d.dev);
    bool okr = plan.part_start_lba >= 34 && plan.part_last_lba + 34 <= d.total_lba &&
               ext_add(d.ssz, plan.part_start_lba, plan.part_last_lba) && ext_clear_of_parts(&d, reinstall);
    ext_disarm();
    if (!okr) { s_cpy(why, "the new partition would overlap an existing one; refusing to write", cap); return -1; }
    // the marker is written and flushed before anything else, the partition table included
    if (!install_marker_write(&d, plan.part_start_lba, marker_guid, reinstall, plan_has_data(&plan) && !plan.data_keep, why, cap)) return -1;
    if (reinstall) {
        if (split_reinstall) {
            uint64_t lo = plan.data_start_lba, hi = plan.data_last_lba;
            uint8_t g[16];
            make_guid(g);
            if (!write_gpt_data_entry(&d, lo, hi, g, why, cap, plan.part_start_lba, plan.old_last_lba, plan.part_last_lba)) return -1;
            memcpy(plan.data_guid, g, 16);
            memcpy(g_data_guid, g, 16);
            g_data_guid_ok = true;
            SerialLogger::Log("[installer] KURONO made smaller, KURONO-DATA added behind it; no other entry changed\r\n");
        }
    } else if (!write_gpt(&d, &plan, why, cap, marker_guid)) return -1;
    if (lxp && !g_lxp_guid_ok) { s_cpy(why, "the Linux partition entry was not written", cap); return -1; }
    if (plan_has_data(&plan)) {
        if (plan.split) {
            // written just above
        } else if (reinstall) {
            // the table is not touched: find the KURONO-DATA entry again by its range and guid
            bool found = false;
            for (int i = 0; i < d.nparts; i++)
                if ((d.parts[i].p.flags & KIN_PART_DATA) && d.parts[i].p.start_lba == plan.data_start_lba &&
                    d.parts[i].p.last_lba == plan.data_last_lba) { found = true; break; }
            if (!found || guid_zero(plan.data_guid)) {
                s_cpy(why, "the KURONO-DATA partition changed while the install was starting", cap);
                return -1;
            }
            memcpy(g_data_guid, plan.data_guid, 16);
            g_data_guid_ok = true;
        } else {
            if (!g_data_guid_ok) { s_cpy(why, "the Kurono data partition entry was not written", cap); return -1; }
            memcpy(plan.data_guid, g_data_guid, 16);
        }
    }
    // the KURONO entry's guid, which a shared loader is pinned to. a reinstall keeps
    // the entry that is already there.
    if (reinstall) {
        bool have = false;
        for (int i = 0; i < d.nparts; i++)
            if ((d.parts[i].p.flags & KIN_PART_KURONO) && d.parts[i].p.start_lba == plan.part_start_lba) {
                memcpy(g_kurono_guid, d.parts[i].unique, 16); have = true; break;
            }
        g_kurono_guid_ok = have;
    }
    // shared mode: pin the loader to the KURONO partition's guid now that the table
    // (or the existing entry) carries it.
    if (shared) {
        if (!g_kurono_guid_ok) { s_cpy(why, "this install has no KURONO partition guid to pin the loader to", cap); return -1; }
        memcpy(plan.esp_guid, g_kurono_guid, 16);
    }

    if (!reinstall) SerialLogger::Log("[installer] partition table written\r\n");
    progress(prog, 12, "preparing the KURONO partition");
    // from here on only the new partition may be written.
    ext_arm(d.dev);
    if (plan.part_start_lba < 34 || plan.part_last_lba + 34 > d.total_lba ||
        !ext_add(d.ssz, plan.part_start_lba, plan.part_last_lba) || !ext_clear_of_parts(&d, reinstall)) {
        s_cpy(why, "the new partition would overlap an existing one; refusing to write", cap);
        return -1;
    }
    bool rec_ok = g_rec_last > g_rec_start && g_rec_start && plan.mode == KIN_PLAN_CREATE &&
                  ext_add(d.ssz, g_rec_start, g_rec_last) && ext_clear_of_parts(&d);
    if (plan_has_data(&plan)) {
        if (!ext_add(d.ssz, plan.data_start_lba, plan.data_last_lba) || !ext_clear_of_parts(&d, reinstall)) {
            s_cpy(why, "the Kurono data partition would overlap an existing one; refusing to write", cap);
            return -1;
        }
    }
    if (lxp) {
        // the linux partition: only its first and last MiB are written here (zeros, so
        // no filesystem signature left in that free space survives); the builder vm
        // formats the rest later, through guard window 3
        uint64_t mib = lx_mib;
        uint64_t lo = plan.lx_start_lba, hi = plan.lx_last_lba;
        if (hi - lo + 1 < 4 * mib || lo <= plan.part_last_lba || hi + 34 > d.total_lba ||
            !ext_add(d.ssz, lo, lo + mib - 1) || !ext_add(d.ssz, hi + 1 - mib, hi) || !ext_clear_of_parts(&d)) {
            s_cpy(why, "the Linux partition would overlap an existing one; refusing to write", cap);
            return -1;
        }
        progress(prog, 13, "preparing the Linux partition");
        const uint32_t ZB = 256u * 1024u;
        uint8_t* z = (uint8_t*)KernelHeap::Alloc(ZB);
        if (!z) { s_cpy(why, "out of memory clearing the Linux partition", cap); return -1; }
        memset(z, 0, ZB);
        bool zok = true;
        for (int end = 0; end < 2 && zok; end++) {
            uint64_t base = (end == 0 ? lo : hi + 1 - mib) * (uint64_t)d.ssz;
            for (uint64_t o = 0; o < MIB && zok; o += ZB) zok = disk_write(d.dev, base + o, ZB, z);
        }
        KernelHeap::Free(z);
        if (!zok) { s_cpy(why, "clearing the Linux partition failed", cap); return -1; }
        char gt[40];
        guid_text(g_lxp_guid, gt);
        SerialLogger::Log("[installer] linux partition KURONO-LINUX ");
        SerialLogger::Log(gt);
        SerialLogger::Log(" lba ");
        SerialLogger::LogHex64(lo); SerialLogger::Log(" - "); SerialLogger::LogHex64(hi);
        SerialLogger::Log(", ");
        SerialLogger::LogDec((int)(plan.lx_bytes / MIB));
        SerialLogger::Log(" MB, for ");
        SerialLogger::Log(g_lxp_distro);
        SerialLogger::Log("\r\n");
    }
    // a reinstall formats KURONO, the box that was ticked. a KURONO-DATA that already holds
    // the user's files stays and only DATAFS.CFG is written again
    const bool keep_data = reinstall && !plan.split && plan.data_keep;
    if (keep_data) SerialLogger::Log("[installer] KURONO-DATA kept as it is\r\n");
    if (plan_has_data(&plan) && !keep_data) {
        if (!install_data_volume(&d, &plan, prog, why, cap)) return -1;
    }
    if (!install_files(&d, &plan, prog, why, cap)) return -1;
    // an old shared loader on this disk's ESP is repinned to the new KURONO guid,
    // so its existing boot entry starts this install
    if (!shared && g_kurono_guid_ok) {
        int n = refresh_shared_loaders(&d, g_kurono_guid);
        if (n > 0) {
            SerialLogger::Log("[installer] old shared loader updated on ");
            SerialLogger::LogDec(n);
            SerialLogger::Log(" EFI partition(s)\r\n");
        }
    }
    // the default card writes nothing on another partition: one line, "Kurono OS",
    // in the firmware's boot list, appended, pointing into KURONO itself.
    g_entry_state = 0;
    g_entry_num = 0xFFFFFFFFu;
    if (!shared && g_boot_entry && g_kurono_guid_ok) {
        static DiskX dd;
        char en[72]; en[0] = 0;
        int rc = -1;
        if (scan_disk(disk, &dd))
            for (int i = 0; i < dd.nparts; i++) {
                if (!mem_eq(dd.parts[i].unique, g_kurono_guid, 16)) continue;
                if (!g_entry_refuse)
                    rc = esp_boot_entry(dd.parts[i].p.start_lba, dd.parts[i].p.last_lba - dd.parts[i].p.start_lba + 1,
                                    dd.parts[i].gpt_index, g_kurono_guid, false, en, sizeof(en), &g_entry_num);
            }
        g_entry_state = rc == 0 ? 1 : 2;
        SerialLogger::Log("[installer] boot entry: ");
        SerialLogger::Log(en[0] ? en : "the new partition was not found again");
        SerialLogger::Log("\r\n");
    }
    // shared mode: the boot files on the other system's ESP. it runs after the
    // KURONO volume is complete, so a refusal here leaves a working install that
    // boots from its own partition, and the install does not fail on it.
    if (shared) {
        progress(prog, 94, "copying the boot loader to the EFI partition");
        char ew[96]; ew[0] = 0;
        plan.esp_ok = install_esp(&d, &plan, ew, sizeof(ew)) ? 1u : 0u;
        if (plan.esp_ok) s_cpy(plan.esp_result, g_boot_entry ? "boot files on the EFI partition, boot entry added"
                                                              : "boot files on the EFI partition", sizeof(plan.esp_result));
        else {
            s_cpy(plan.esp_result, ew[0] ? ew : "the boot files could not be copied to the EFI partition", sizeof(plan.esp_result));
            SerialLogger::Log("[installer] shared ESP not written: ");
            SerialLogger::Log(plan.esp_result);
            SerialLogger::Log("\r\n");
        }
    }
    if (g_entry_state == 1 && !set_boot_next(g_entry_num)) g_entry_state = 2;
    if (rec_ok) {
        // best effort: the KURONO volume is the install, the recovery volume an extra
        char rwhy[96];
        rwhy[0] = 0;
        progress(prog, 95, "creating the recovery partition");
        if (!install_recovery(&d, rwhy, sizeof(rwhy))) {
            SerialLogger::Log("[installer] recovery partition not filled: ");
            SerialLogger::Log(rwhy);
            SerialLogger::Log("\r\n");
        }
    }

    progress(prog, 97, "verifying the installation");
    if (!verify_fat(d.dev, d.ssz, &plan, why, cap)) return -1;
    if (lxp && !verify_lxp(d.dev, d.ssz, &plan, why, cap)) return -1;
    if (!verify_data(d.dev, d.ssz, &plan, why, cap)) return -1;
    // everything is written and read back: the marker is cleared and flushed last
    progress(prog, 98, "finishing the installation");
    if (!disk_flush(&d)) { s_cpy(why, "flushing the installed data failed", cap); return -1; }
    if (!install_marker_clear(&d, plan.part_start_lba, why, cap)) return -1;
    if (g_stale_test && reinstall && NVMe::IsQemu() && s_eq(d.driver, "nvme")) {
        DiskLog::Reopen();
        if (DiskLog::FindKuronoWindow()) DiskLog::Init();
        HwTrial::StaleTest();
        DiskLog::Close();
    }

    progress(prog, 100, "installation complete");
    return 0;
}

// QEMU test hook (kurono.installertest=mkdata): make KURONO-DATA in free space
// on the disk that holds KURONO, print the verdict, idle for the host check.
[[noreturn]] void SelfTestMkDataEntry() {
    static KinList list;
    memset(&list, 0, sizeof(list));
    int n = Scan(&list);
    int disk = -1;
    for (int i = 0; i < n && i < KIN_MAX_DISKS; i++)
        if (list.disks[i].flags & KIN_DISK_KURONO) { disk = list.disks[i].index; break; }
    if (disk < 0) {
        SerialLogger::Log("[installertest] FAIL no disk with a KURONO partition\r\n");
    } else {
        uint8_t guid[16];
        char why[128];
        why[0] = 0;
        int rc = MakeData(disk, 0, guid, why, sizeof(why));
        if (rc == 0) {
            char gt[40];
            guid_text(guid, gt);
            SerialLogger::Log("[installertest] PASS KURONO-DATA ");
            SerialLogger::Log(gt);
            SerialLogger::Log("\r\n");
        } else {
            SerialLogger::Log("[installertest] FAIL ");
            SerialLogger::Log(why[0] ? why : "MakeData failed");
            SerialLogger::Log("\r\n");
        }
    }
    for (;;) Scheduler::SleepMs(60000);
}

void SetGptRepair(bool on) { g_gpt_repair_on = on; }
bool GptRepairEnabled() { return g_gpt_repair_on; }

namespace {
bool gpt_bd_read(void* ctx, uint64_t lba, uint32_t count, void* buf) {
    return BlockDev::Read((int)(intptr_t)ctx, lba, count, buf);
}
bool gpt_bd_write(void* ctx, uint64_t lba, uint32_t count, const void* buf) {
    return BlockDev::Write((int)(intptr_t)ctx, lba, count, buf);
}
bool gpt_bd_flush(void* ctx) { return BlockDev::Flush((int)(intptr_t)ctx); }
void gpt_wait(void*) {
    if (Scheduler::GetCurrentProcess()) Scheduler::SleepMs(1);
    else for (int i = 0; i < 200; i++) __asm__ __volatile__("pause");
}
uint64_t gpt_now_ms(void*) { return Timer::GetRealMs64(); }
GptRepair::Dev gpt_dev(int dev) {
    GptRepair::Dev d;
    memset(&d, 0, sizeof(d));
    BlockDevice* bd = BlockDev::Get(dev);
    if (!bd) return d;
    d.ctx = (void*)(intptr_t)dev;
    d.sector_size = bd->sector_size;
    d.total_lba = bd->capacity_lba;
    d.read = gpt_bd_read;
    d.write = gpt_bd_write;
    d.flush = gpt_bd_flush;
    d.wait = gpt_wait;
    d.now_ms = gpt_now_ms;
    return d;
}
struct GptLift {
    int kind = -1, id = -1;
    bool armed = false;
    void arm(int dev, const GptRepair::Info& in) {
        BlockDevice* bd = BlockDev::Get(dev);
        if (!bd || in.wr_n <= 0) return;
        uint64_t l0 = in.wr_lo[0], e0 = in.wr_end[0];
        uint64_t l1 = in.wr_n > 1 ? in.wr_lo[1] : 0, e1 = in.wr_n > 1 ? in.wr_end[1] : 0;
        if (s_eq(bd->driver, "nvme")) { kind = 0; id = 0; }
        else if (s_eq(bd->driver, "ahci")) { kind = 1; id = (int)(intptr_t)bd->ctx; }
        else if (s_eq(bd->driver, "usb")) { kind = 2; id = (int)(intptr_t)bd->ctx; }
        else return;
        ForeignParts::SetGptLift(kind, id, l0, e0, l1, e1);
        armed = true;
    }
    void disarm() {
        if (!armed) return;
        ForeignParts::SetGptLift(kind, id, 0, 0, 0, 0);
        armed = false;
    }
    ~GptLift() { disarm(); }
};
}  // namespace

int GptInspect(int dev, GptRepair::Info* out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->state = GptRepair::READ_ERROR;
    BlockDevice* bd = BlockDev::Get(dev);
    if (!bd) { s_cpy(out->reason, "the disk could not be read", (int)sizeof(out->reason)); return -1; }
    GptRepair::Dev d = gpt_dev(dev);
    GptRepair::Inspect(&d, out);
    SerialLogger::Log("[gptrepair] inspect ");
    SerialLogger::Log(bd->name);
    SerialLogger::Log(": ");
    SerialLogger::Log(GptRepair::StateName(out->state));
    if (out->reason[0]) { SerialLogger::Log(" ("); SerialLogger::Log(out->reason); SerialLogger::Log(")"); }
    SerialLogger::Log("\r\n");
    return 0;
}

bool GptRepairNow(int dev, const GptRepair::Fingerprint& fp, GptRepair::Info* out, char* why, int cap) {
    if (why && cap > 0) why[0] = 0;
    if (!g_gpt_repair_on) { s_cpy(why, "partition table repair is turned off (kurono.gptrepair=0)", cap); return false; }
    BlockDevice* bd = BlockDev::Get(dev);
    if (!bd) { s_cpy(why, "the disk could not be read", cap); return false; }
    if (NVMe::WriteGuardOn()) {
        s_cpy(why, "turn off the disk write guard first", cap);
        SerialLogger::Log("[gptrepair] refused ");
        SerialLogger::Log(bd->name);
        SerialLogger::Log(": turn off the disk write guard first\r\n");
        return false;
    }
    GptRepair::Info pre;
    memset(&pre, 0, sizeof(pre));
    GptRepair::Dev d = gpt_dev(dev);
    GptRepair::Inspect(&d, &pre);
    GptLift lift;
    if (pre.repairable) lift.arm(dev, pre);
    GptRepair::Info post;
    memset(&post, 0, sizeof(post));
    bool ok = GptRepair::Repair(&d, fp, &post, why, cap);
    lift.disarm();
    if (out) *out = post;
    if (ok) {
        // the table changed: read it again for the never-write table
        if (s_eq(bd->driver, "nvme")) {
            NVMe::ResetForeign();
            DiskLog::ProtectForeignPartitions();
        } else if (s_eq(bd->driver, "ahci")) {
            Ahci::RescanForeign((int)(intptr_t)bd->ctx);
        } else if (s_eq(bd->driver, "usb")) {
            USB::RescanForeign((int)(intptr_t)bd->ctx);
        }
        SerialLogger::Log("[gptrepair] repaired ");
        SerialLogger::Log(bd->name);
        SerialLogger::Log(": ");
        SerialLogger::Log(GptRepair::StateName(pre.state));
        SerialLogger::Log("\r\n");
    } else {
        SerialLogger::Log("[gptrepair] refused ");
        SerialLogger::Log(bd->name);
        SerialLogger::Log(": ");
        SerialLogger::Log(why && why[0] ? why : "repair failed");
        SerialLogger::Log("\r\n");
    }
    return ok;
}

}  // namespace InstallerDisk

// end of file.
