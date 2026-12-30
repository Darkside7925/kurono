// KLD auto-match implementation. see kld_auto.h for the contract.
//
//

#include "kld_auto.h"
#include "kld_touch.h"
#include "kld_acpi_events.h"   // battery reports from the touchpad container
#include "kld_nvidia.h"
#include "kld_broker.h"
#include "kld_display.h"
#include "kld_iommu.h"
#include "kld_gpu_auto.h"
#include "kld_model.h"
#include "elf_loader.h"
#include "heap.h"   // imgtest staging buffer
#include "userspace.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../fs/kvfs.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../net/network.h"
#include "../ui/notification.h"
#include "../net/wifi_store.h"   // ClearHandoff when the wi-fi container is gone
#include "kld_supervisor.h"
#include "kld_reset.h"   // device reset between a killed driver and the next start
#include "../system/kswap.h"   // swapping a running container
#include "kld_bt.h"
#include "../drivers/usb_bridge.h"
#include "../system/ui_config.h"   // the touchpad switch
#include "../system/hw_trial.h"   // shared start guard for experimental drivers
#include "../system/kasset.h"   // H2: container images on the KURONO partition
#include "../system/driver_set.h"   // DRVSET.TAR in the setup kernel

namespace KldAuto {

// the generated table, through weak accessors: a default build has no table
// and the function pointers are null.
extern "C" {
extern const MatchFamily* kld_auto_families_get(void) __attribute__((weak));
extern unsigned kld_auto_layout_get(void) __attribute__((weak));
extern unsigned kld_auto_family_count_get(void) __attribute__((weak));
extern const MatchId* kld_auto_ids_get(void) __attribute__((weak));
extern unsigned kld_auto_id_count_get(void) __attribute__((weak));
extern unsigned kld_auto_layout_get(void) __attribute__((weak));
}

// set only by the kernel self check.
bool g_table_absent_for_test;

bool table_present()
{
    if (g_table_absent_for_test)
        return false;
    if (!(kld_auto_families_get && kld_auto_family_count_get &&
          kld_auto_ids_get && kld_auto_id_count_get &&
          kld_auto_family_count_get() != 0u && kld_auto_id_count_get() != 0u))
        return false;
    if (!kld_auto_layout_get || kld_auto_layout_get() != FLAG_LAYOUT_VERSION) {
        // a table built for another flag layout would grant wrong privileges.
        static bool warned;
        if (!warned) {
            warned = true;
            SerialLogger::Log("[kld-warn] match table flag layout version differs from the kernel's: table refused\r\n");
        }
        return false;
    }
    return true;
}

const MatchFamily* families()
{
    return kld_auto_families_get ? kld_auto_families_get() : nullptr;
}

unsigned family_count()
{
    return kld_auto_family_count_get ? kld_auto_family_count_get() : 0u;
}

const MatchId* ids()
{
    return kld_auto_ids_get ? kld_auto_ids_get() : nullptr;
}

unsigned ids_count()
{
    return kld_auto_id_count_get ? kld_auto_id_count_get() : 0u;
}

namespace {

// the container ELFs the kernel may embed, linked by src/Makefile only when
// KURONO_KLD_EMBED=1 and the file exists. weak: absent in a default build.
//
extern "C" {
extern const uint8_t _binary_kld_e1000e_elf_start[]  __attribute__((weak));
extern const uint8_t _binary_kld_e1000e_elf_end[]    __attribute__((weak));
extern const uint8_t _binary_kld_rtl8139_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_rtl8139_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_e1000_elf_start[]   __attribute__((weak));
extern const uint8_t _binary_kld_e1000_elf_end[]     __attribute__((weak));
extern const uint8_t _binary_kld_igb_elf_start[]     __attribute__((weak));
extern const uint8_t _binary_kld_igb_elf_end[]       __attribute__((weak));
extern const uint8_t _binary_kld_r8169_elf_start[]   __attribute__((weak));
extern const uint8_t _binary_kld_r8169_elf_end[]     __attribute__((weak));
extern const uint8_t _binary_kld_igc_elf_start[]     __attribute__((weak));
extern const uint8_t _binary_kld_igc_elf_end[]       __attribute__((weak));
extern const uint8_t _binary_kld_tg3_elf_start[]     __attribute__((weak));
extern const uint8_t _binary_kld_tg3_elf_end[]       __attribute__((weak));
extern const uint8_t _binary_kld_atlantic_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_atlantic_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_alx_elf_start[]      __attribute__((weak));
extern const uint8_t _binary_kld_alx_elf_end[]        __attribute__((weak));
extern const uint8_t _binary_kld_pcnet32_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_pcnet32_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_ne2k_pci_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_ne2k_pci_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_vmxnet3_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_vmxnet3_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_virtio_net_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_virtio_net_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_virtio_blk_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_virtio_blk_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_usbxhci_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_usbxhci_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_usb_storage_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_usb_storage_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_usbnet_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_usbnet_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_ahci_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_ahci_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_iwlwifi_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_iwlwifi_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_drmcirrus_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_drmcirrus_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_bochs_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_bochs_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_i915_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_i915_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_sndhda_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_sndhda_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_virtio_gpu_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_virtio_gpu_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_sndusb_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_sndusb_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_usbserial_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_usbserial_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_hwsim_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_i2chid_elf_start[] __attribute__((weak));
extern const uint8_t _binary_kld_i2chid_elf_end[]   __attribute__((weak));
extern const uint8_t _binary_kld_hwsim_elf_end[]   __attribute__((weak));
}

// families this kernel knows how to launch. the match table may name more
// (built but not embedded here); those log "(not embedded)".
struct EmbedFamily {
    const char* name;
    const char* path;
    bool        network;
    // H2: the same container as a root file of the KURONO partition (the pack,
    // build/pack/KLD*.ELF), as a fat 8.3 name, 11 chars space padded. the
    // runner prefers this copy and falls back to the one linked into the
    // kernel image.
    const char* name83;
};

const EmbedFamily kEmbed[] = {
    { "e1000e",  "/usr/bin/kld-e1000e",  true,  "KLDE1K  ELF" },
    { "rtl8139", "/usr/bin/kld-rtl8139", true,  "KLD8139 ELF" },
    { "e1000",   "/usr/bin/kld-e1000",   true,  "KLD1000 ELF" },
    { "igb",     "/usr/bin/kld-igb",     true,  "KLDIGB  ELF" },
    { "r8169",   "/usr/bin/kld-r8169",   true,  "KLDR8169ELF" },
    { "igc",     "/usr/bin/kld-igc",     true,  "KLDIGC  ELF" },
    { "tg3",     "/usr/bin/kld-tg3",     true,  "KLDTG3  ELF" },
    { "atlantic", "/usr/bin/kld-atlantic", true, "KLDATL  ELF" },
    { "alx",      "/usr/bin/kld-alx",      true, "KLDALX  ELF" },
    { "pcnet32", "/usr/bin/kld-pcnet32", true,  "KLDPCNT ELF" },
    { "ne2k_pci", "/usr/bin/kld-ne2k_pci", true, "KLDNE2K ELF" },
    { "vmxnet3", "/usr/bin/kld-vmxnet3", true, "KLDVMX3 ELF" },
    { "virtio_net", "/usr/bin/kld-virtio_net", true, "KLDVIRT ELF" },
    { "virtio_blk", "/usr/bin/kld-virtio_blk", false, "KLDVBLK ELF" },
    { "usbxhci", "/usr/bin/kld-usbxhci", false, "KLDUSB  ELF" },
    { "usb_storage", "/usr/bin/kld-usb_storage", false, "KLDUSBS ELF" },
    // usb-net: usbnet + cdc_ether + rndis_host on the same xhci controller. it
    // attaches eth0, so its boot test uses the nic runner.
    { "usbnet", "/usr/bin/kld-usbnet", true, "KLDUSBN ELF" },
    // sata: the unmodified Linux libata/ahci stack. storage is class 01, so
    // only an explicit take starts it.
    { "ahci", "/usr/bin/kld-ahci", false, "KLDAHCI ELF" },
    { "iwlwifi", "/usr/bin/kld-iwlwifi", true,  "KLDIWL  ELF" },
    { "drmcirrus", "/usr/bin/kld-drmcirrus", false, "KLDCIR  ELF" },
    { "bochs",   "/usr/bin/kld-bochs",   false, "KLDBOC  ELF" },
    { "i915",    "/usr/bin/kld-i915",    false, "KLDI915 ELF" },
    // nouveau from linux 6.18.71, pack file only, kurono.kld.nvidia=1
    { "nouveau", "/usr/bin/kld-nouveau", false, "KLDNVID ELF" },
    // intel hd-audio: the ALSA/snd-hda-intel container. the
    // device is pci class 0x04, normally native-owned; only an explicit take
    // (kurono.kld.take=8086:2668 or kurono.kldtest=sndhda) hands it over.
    { "sndhda",  "/usr/bin/kld-sndhda",  false, "KLDHDA  ELF" },
    // virtio-gpu: the unmodified upstream virtio-gpu driver (KMS + GEM + render
    // node + 3D submit). The one GPU whose real drawing path QEMU can emulate,
    // so this family is what proves the DRM app path without Intel hardware.
    //
    { "virtio_gpu", "/usr/bin/kld-virtio_gpu", false, "KLDVGPU ELF" },
    // usb audio class: the snd-usb-audio container over the same xhci controller
    // the usbxhci family owns. the audio interface is a usb
    // interface, not a pci device, so the device handed over is the controller.
    { "sndusb",  "/usr/bin/kld-sndusb",  false, "KLDSNDU ELF" },
    // usb-serial: the usb serial core + ftdi_sio on the TTY core, under the
    // same xhci controller. a usb_interface driver, so the
    // device handed over is the controller, like usbxhci/sndusb.
    { "usbserial", "/usr/bin/kld-usbserial", false, "KLDUSBR ELF" },
    // bluetooth: btusb + the upstream stack over the usb bridge. pack only,
    // started by kld_bt.cpp when a controller is there.
    { "btusb",   "/usr/bin/kld-btusb",   false, "KLDBT   ELF" },
    // the simulated wifi radio: a platform family with no pci
    // device; kurono.kldtest=hwsim starts it directly (see RunnerEntry).
    { "hwsim",   "/usr/bin/kld-hwsim",   false, "KLDSIM  ELF" },
    { "uvc",     "/usr/bin/kld-uvc",     false, "KLDUVC  ELF" },   // cameras
    // the other wi-fi families and the i2c-hid touchpad: pack files
    { "mt7921e", "/usr/bin/kld-mt7921e", true,  "KLDMT21 ELF" },
    { "mt7925",  "/usr/bin/kld-mt7925",  true,  "KLDMT25 ELF" },
    { "ath11k",  "/usr/bin/kld-ath11k",  true,  "KLDATH11ELF" },
    { "ath12k",  "/usr/bin/kld-ath12k",  true,  "KLDATH12ELF" },
    { "rtw89",   "/usr/bin/kld-rtw89",   true,  "KLDRTW89ELF" },
    { "i2chid",  "/usr/bin/kld-i2chid",  false, "KLDI2C  ELF" },
};
constexpr int EMBED_COUNT = (int)(sizeof(kEmbed) / sizeof(kEmbed[0]));
// one job is one container, and the runner refuses a second container of the same
// family, so this is the number of distinct families that can run at once. the
// broker grows its tables on demand.
constexpr int MAX_JOBS = 32;
constexpr uint32_t NO_PIN = 0xfffffffeu;

// kurono.kld.disk=1 (default): look for the container image on the KURONO
// partition first, the linked copy second. =0: linked copies only (the
// pre-H2 behaviour). =only: the partition only (what a slim image does; the
// match policy then treats a family with no pack file as not available).
enum { DISK_OFF = 0, DISK_PREFER = 1, DISK_ONLY = 2 };
int g_disk_mode = DISK_PREFER;
// kurono.installer=1: the setup boot; only input and network containers start.
bool g_setup_boot;

struct Job {
    bool used;
    const EmbedFamily* fam;
    uint32_t bdf;   // the device the auto matcher selected
    bool late;      // StartLate
    volatile bool gave_up;
    volatile bool stop;         // StopLate
    volatile bool off;          // start guard / switch / iommu kept it off
    volatile bool stopped;      // ended cleanly or was stopped for good
    volatile bool restart_req;  // a non-supervised container is asked to stop and start again
    volatile bool reset_req;    // reset its device before the next start
    volatile uint32_t pid;
    volatile uint32_t starts;   // container starts in this run
    volatile uint64_t since_ms;
    bool spawned;               // a job process was made for this row
    volatile bool claimed;      // a job process took this row
    char reason[128];           // last reason in words
};
Job g_jobs[MAX_JOBS];
int g_job_count;
Spinlock g_job_lock;
const char* g_platform_arg;

void job_reason_locked(Job& j, const char* r)
{
    int k = 0;
    while (r && r[k] && k < 127) { j.reason[k] = r[k]; k++; }
    j.reason[k] = 0;
    j.since_ms = Timer::GetRealMs64();
}
void job_set_reason(Job* j, const char* r)
{
    if (!j) return;
    uint64_t f; g_job_lock.LockIrqSave(&f);
    job_reason_locked(*j, r);
    g_job_lock.UnlockIrqRestore(f);
}

// one row and one process for it, whoever asks (RunnerEntry, StartLate, ...). the row is
// complete before the count publishes it and before a job process may claim it.
static int job_add(const EmbedFamily* ef, uint32_t bdf, bool late, bool spawn)
{
    uint64_t f; g_job_lock.LockIrqSave(&f);
    const int n = g_job_count;
    if (n < 0 || n >= MAX_JOBS) { g_job_lock.UnlockIrqRestore(f); return -1; }
    Job& j = g_jobs[n];
    j.used = true;
    j.fam = ef;
    j.bdf = bdf;
    j.late = late;
    j.gave_up = false;
    j.stop = false;
    j.off = false;
    j.stopped = false;
    j.restart_req = false;
    j.reset_req = false;
    j.pid = 0;
    j.starts = 0;
    j.since_ms = Timer::GetRealMs64();
    j.reason[0] = 0;
    j.spawned = spawn;
    j.claimed = false;
    __atomic_store_n(&g_job_count, n + 1, __ATOMIC_RELEASE);
    g_job_lock.UnlockIrqRestore(f);
    return n;
}
static int job_take(void)
{
    int idx = -1;
    uint64_t f; g_job_lock.LockIrqSave(&f);
    const int n = __atomic_load_n(&g_job_count, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) {
        Job& j = g_jobs[i];
        if (!j.used || j.claimed) continue;
        j.claimed = true;
        idx = i;
        break;
    }
    g_job_lock.UnlockIrqRestore(f);
    return idx;
}

// kurono.kld.take=vvvv:dddd overrides the native-owner skip for one device.
//
bool g_take_valid;
uint16_t g_take_vendor, g_take_device;
bool g_take_bdf_valid;
uint32_t g_take_bdf;
// H2: kurono.kld.take=A,B,C hands up to 4 devices to their families, so several
// containers (net + display + ...) can run from one boot. the first spec is the
// classic take above (the model/igpu rules apply to it); the rest are these.
struct TakeSpec {
    uint16_t vendor, device;
    bool     bdf_valid;
    uint32_t bdf;
};
constexpr int MAX_MORE_TAKES = 3;
TakeSpec g_more_takes[MAX_MORE_TAKES];
int g_more_take_n;

// kurono.kldtest=<family>: the family the test asked for, so RunnerEntry can
// hand its device to that exact family when another embedded family declares
// the same match id (usbxhci and usb_storage both claim QEMU's xhci class row).
// empty unless a test set it; the normal auto path keeps first-match order.
//
char g_test_family[16];
// kurono.kld.skip=<family>[,<family>...]: test only, the boot runner leaves these
// families without a job so `kos driver restart` can be tried on a never-started one.
char g_skip_fams[4][16];
int g_skip_n;
bool is_skipped(const char* name)
{
    for (int i = 0; i < g_skip_n; i++) {
        int k = 0; while (name[k] && g_skip_fams[i][k] == name[k]) k++;
        if (!name[k] && !g_skip_fams[i][k]) return true;
    }
    return false;
}

// kurono.kldtest=ahci (or an explicit take of a sata controller): the native
// Ahci::Init must leave the controller alone so the container can own it.
//
bool g_storage_kld_owned;

// kurono.kld.imgtest=1: stage a same-size stale container image before the
// runner writes, then prove the runner replaced it. rig only.
bool g_imgtest;
bool g_aliastest;   // kurono.kld.aliastest=1: display families get "aliastest"
bool g_restoretest; // kurono.kld.restoretest=1: display families get "restoretest"
bool g_bartest;     // kurono.kld.bartest=1: display families get "bartest" (d4 policy rig)
bool g_failsetup;   // kurono.kld.failsetup=1: display families get "failsetup" (rollback rig)
bool g_gtbroker;    // kurono.kld.gtbroker=1: model gt writes go through the broker allowlist
bool g_d44dump;     // kurono.kld.d44dump=1: display families get "d44dump" (read-only dump)
bool g_model_wlog;  // kurono.kld.model.wlog=1: the model logs every register write
bool g_model_hfail; // kurono.igpu.test=healthfail: the copy engine blits do nothing
// kurono.kld.replug=1: the hot-unplug test's re-plug half. a
// disk family is started with "diskexit" so its container exits cleanly after
// the kernel has read kld0; the auto-loop then runs the REAL teardown
// (release_container on a dead address space: Detach + ring unmap + free) and
// relaunches it ONCE without "diskexit", so the second container re-probes,
// re-attaches kld0 and serves forever. the kernel disk self-test watches kld0
// leave and come back. off by default; nothing here runs without the flag.
bool g_replug;
// kurono.kld.i2chid.serve=1: the simulated touchpad stays and keeps touching (swap test rig)
int g_latetest;                       // kurono.kld.latetest
bool g_i2chid_serve, g_lose_pad_job;
int g_i2chid_deaf;                    // 1 one interrupt gets lost, 2 none comes until the second new start
static const char* serve_arg()
{
    if (g_i2chid_deaf == 2 && KldTouch::NewStarts() < 2) return "--serve-dead";
    return g_i2chid_deaf == 1 ? "--serve-deaf" : "--serve";
}
// test-only btusb kill/reload loop handshake
static bool g_bt_killtest;
static volatile uint32_t g_bt_test_pid;
static volatile uint64_t g_bt_test_as;
static volatile uint32_t g_bt_launch_seq;
static volatile uint32_t g_bt_exit_seq;
static volatile bool g_bt_go;
// kurono.kld.hid=1 makes the usbxhci container start its usbhid keyboard bridge. A
// decoded boot protocol report is then forwarded to the kernel's InputManager. Off
// by default: without the flag the container gets no "usbhid" argument and never
// posts a key.
bool g_hid;
// kurono.kld.hid=tablet makes the usbxhci boot test drive the absolute pointer instead
// of the keyboard. Off by default.
bool g_input_tablet;
bool g_imgtest_staged, g_imgtest_checked;
uint32_t g_imgtest_off;
uint8_t g_imgtest_byte;

// the boot policy, parsed once before Network::Init.
struct Policy {
    bool     take_valid;
    uint32_t take_vendor;
    uint32_t take_device;
    bool     take_bdf_valid;   // take=vvvv:dddd@bb:dd.f selects one adapter
    uint32_t take_bdf;
    TakeSpec more_takes[MAX_MORE_TAKES];   // take=A,B,C: the 2nd..4th
    int      more_take_n;
    bool     wifi_native;   // kurono.kld.wifi=native: native keeps wifi
    bool     net_ok;        // kurono.kld.net=0: native wired stays active
    // the out of the box policy: only wi-fi cards are matched, every other
    // device stays with its native driver.
    bool     wifi_only;
};
Policy g_policy;
bool g_legacy_vga_forced;

// whether the native drivers were really told to stand down. this is per kind, not per device, so
// one KLD wired nic makes the native driver leave another wired nic unclaimed; that needs a
// per-device claim check in the native drivers.
bool g_native_wired_deferred;
bool g_usb_kld_owned;

// kurono.kld.auto=hwsim / =hwsim-nofw: the auto-start proof's test card
// (0 off, 1 svc, 2 svc simulating missing firmware).
int g_auto_hwsim;
bool g_hwsim_arp;   // test: hwsim ap sends same-subnet ARP at the station

bool is_wifi_family(const char* n)
{
    static const char* const k[] = { "iwlwifi", "mt7921e", "mt7925", "ath11k", "ath12k", "rtw89", "hwsim" };
    for (const char* w : k) {
        const char* a = n;
        const char* b = w;
        while (*a && *a == *b) { a++; b++; }
        if (!*a && !*b) return true;
    }
    return false;
}
bool g_native_wifi_deferred;
// a kld wi-fi container serves the network: no wired family was taken, so
// wlan0 goes through the same KLD bridge as eth0 and the native wired driver
// stands down (Kurono's stack has one interface). kurono.kld.net=0 keeps the
// wired driver; the picker still scans and associates, with no address.
//
bool g_wifi_bridge;
const char* const ARG_POWER = "--power";
const char* const ARG_POWER_ONLY = "--power-only";
bool g_batt_ok = false;           // this start's container may read the battery
bool g_pad_refused = false;       // the start guard left the touchpad off
volatile int g_pad_flag = -1;     // kurono.touchpad=0|1, -1 = the switch in settings
bool g_battery_only = false;    // the acpi host runs for battery alone.

// tiny string helpers (the kernel has no libc)
bool streq(const char* a, const char* b)
{
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

// start guard name for a container family.
const char* trial_for(const char* family)
{
    if (is_wifi_family(family)) return "wifi";
    if (streq(family, "i2chid")) return g_battery_only ? "battery" : "touchpad";
    if (streq(family, "r8169")) return "r8169";
    if (streq(family, "igc")) return "igc";
    if (streq(family, "tg3")) return "tg3";
    if (streq(family, "atlantic")) return "atlantic";
    if (streq(family, "alx")) return "alx";
    if (streq(family, "usbnet")) return "usbnet";
    return nullptr;
}

bool streq_n(const char* a, const char* b, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        if (a[i] != b[i])
            return false;
    return true;
}

unsigned slen(const char* s)
{
    unsigned n = 0;
    while (s && s[n]) n++;
    return n;
}

void log_dec(uint32_t v)   { SerialLogger::LogDec((int)v); }

void log_hex4(uint32_t v)
{
    static const char dig[] = "0123456789abcdef";
    char b[5];
    for (int i = 3; i >= 0; i--) { b[i] = dig[v & 15u]; v >>= 4; }
    b[4] = 0;
    SerialLogger::Log(b);
}

void log_bdf(uint32_t bdf)
{
    log_dec((bdf >> 16) & 0xFFu);
    SerialLogger::Log(":");
    log_dec((bdf >> 8) & 0xFFu);
    SerialLogger::Log(".");
    log_dec(bdf & 0xFFu);
}

// the driver's own table and linux's matching rule
// drivers/pci/pci.h pci_match_one_device: vendor, device, subsystem ids with
// PCI_ANY_ID wildcards, then the masked class comparison.
bool id_matches(const MatchId& id, uint32_t vendor, uint32_t device,
                uint32_t subvendor, uint32_t subdevice, uint32_t class_code)
{
    if (id.vendor != 0xFFFFFFFFu && id.vendor != vendor) return false;
    if (id.device != 0xFFFFFFFFu && id.device != device) return false;
    if (id.subvendor != 0xFFFFFFFFu && id.subvendor != subvendor) return false;
    if (id.subdevice != 0xFFFFFFFFu && id.subdevice != subdevice) return false;
    if ((id.class_id ^ class_code) & id.class_mask) return false;
    return true;
}

const MatchFamily* family_by_name(const char* name)
{
    const MatchFamily* f = families();
    for (unsigned i = 0; i < family_count(); i++)
        if (streq(f[i].name, name))
            return &f[i];
    return nullptr;
}

const EmbedFamily* embed_by_name(const char* name)
{
    for (int i = 0; i < EMBED_COUNT; i++)
        if (streq(kEmbed[i].name, name))
            return &kEmbed[i];
    return nullptr;
}

bool embed_elf(const char* name, const uint8_t** start, const uint8_t** end)
{
    *start = nullptr;
    *end = nullptr;
    if (streq(name, "e1000e")) {
        *start = _binary_kld_e1000e_elf_start;
        *end   = _binary_kld_e1000e_elf_end;
    } else if (streq(name, "rtl8139")) {
        *start = _binary_kld_rtl8139_elf_start;
        *end   = _binary_kld_rtl8139_elf_end;
    } else if (streq(name, "e1000")) {
        *start = _binary_kld_e1000_elf_start;
        *end   = _binary_kld_e1000_elf_end;
    } else if (streq(name, "igb")) {
        *start = _binary_kld_igb_elf_start;
        *end   = _binary_kld_igb_elf_end;
    } else if (streq(name, "r8169")) {
        *start = _binary_kld_r8169_elf_start;
        *end   = _binary_kld_r8169_elf_end;
    } else if (streq(name, "igc")) {
        *start = _binary_kld_igc_elf_start;
        *end   = _binary_kld_igc_elf_end;
    } else if (streq(name, "tg3")) {
        *start = _binary_kld_tg3_elf_start;
        *end   = _binary_kld_tg3_elf_end;
    } else if (streq(name, "atlantic")) {
        *start = _binary_kld_atlantic_elf_start;
        *end   = _binary_kld_atlantic_elf_end;
    } else if (streq(name, "alx")) {
        *start = _binary_kld_alx_elf_start;
        *end   = _binary_kld_alx_elf_end;
    } else if (streq(name, "pcnet32")) {
        *start = _binary_kld_pcnet32_elf_start;
        *end   = _binary_kld_pcnet32_elf_end;
    } else if (streq(name, "ne2k_pci")) {
        *start = _binary_kld_ne2k_pci_elf_start;
        *end   = _binary_kld_ne2k_pci_elf_end;
    } else if (streq(name, "vmxnet3")) {
        *start = _binary_kld_vmxnet3_elf_start;
        *end   = _binary_kld_vmxnet3_elf_end;
    } else if (streq(name, "virtio_net")) {
        *start = _binary_kld_virtio_net_elf_start;
        *end   = _binary_kld_virtio_net_elf_end;
    } else if (streq(name, "virtio_blk")) {
        *start = _binary_kld_virtio_blk_elf_start;
        *end   = _binary_kld_virtio_blk_elf_end;
    } else if (streq(name, "usbxhci")) {
        *start = _binary_kld_usbxhci_elf_start;
        *end   = _binary_kld_usbxhci_elf_end;
    } else if (streq(name, "usb_storage")) {
        *start = _binary_kld_usb_storage_elf_start;
        *end   = _binary_kld_usb_storage_elf_end;
    } else if (streq(name, "usbnet")) {
        *start = _binary_kld_usbnet_elf_start;
        *end   = _binary_kld_usbnet_elf_end;
    } else if (streq(name, "ahci")) {
        *start = _binary_kld_ahci_elf_start;
        *end   = _binary_kld_ahci_elf_end;
    } else if (streq(name, "iwlwifi")) {
        *start = _binary_kld_iwlwifi_elf_start;
        *end   = _binary_kld_iwlwifi_elf_end;
    } else if (streq(name, "drmcirrus")) {
        *start = _binary_kld_drmcirrus_elf_start;
        *end   = _binary_kld_drmcirrus_elf_end;
    } else if (streq(name, "bochs")) {
        *start = _binary_kld_bochs_elf_start;
        *end   = _binary_kld_bochs_elf_end;
    } else if (streq(name, "i915")) {
        *start = _binary_kld_i915_elf_start;
        *end   = _binary_kld_i915_elf_end;
    } else if (streq(name, "sndhda")) {
        *start = _binary_kld_sndhda_elf_start;
        *end   = _binary_kld_sndhda_elf_end;
    } else if (streq(name, "virtio_gpu")) {
        *start = _binary_kld_virtio_gpu_elf_start;
        *end   = _binary_kld_virtio_gpu_elf_end;
    } else if (streq(name, "sndusb")) {
        *start = _binary_kld_sndusb_elf_start;
        *end   = _binary_kld_sndusb_elf_end;
    } else if (streq(name, "usbserial")) {
        *start = _binary_kld_usbserial_elf_start;
        *end   = _binary_kld_usbserial_elf_end;
    } else if (streq(name, "i2chid")) {
        *start = _binary_kld_i2chid_elf_start;
        *end   = _binary_kld_i2chid_elf_end;
    } else if (streq(name, "hwsim")) {
        *start = _binary_kld_hwsim_elf_start;
        *end   = _binary_kld_hwsim_elf_end;
    }
    return *start && *end && *end > *start;
}

// the pack file for a family: size from the directory entry (no payload read).
// 0 = not on the partition (or the partition is not open yet; KAsset never
// caches that as missing).
uint32_t disk_image_size(const char* name)
{
    const EmbedFamily* ef = embed_by_name(name);
    if (!ef || g_disk_mode == DISK_OFF) return 0;
    return KAsset::Size(ef->name83, nullptr, nullptr);
}

// is a container image for this family available from ANY source? what the
// match policy asks. cheap: directory lookups only.
bool image_available(const char* name)
{
    if (disk_image_size(name)) return true;
    if (g_disk_mode == DISK_ONLY) return false;
    const uint8_t* s;
    const uint8_t* e;
    if (embed_elf(name, &s, &e)) return true;
    const EmbedFamily* ef = embed_by_name(name);
    return ef && DriverSet::Find(ef->name83, nullptr) != nullptr;
}

// the image to run. disk first (when allowed), the linked copy otherwise;
// *src names where it came from for the log. loads the pack file on first
// use (KAsset keeps it).
bool image_elf(const char* name, const uint8_t** start, const uint8_t** end,
               const char** src)
{
    *start = nullptr;
    *end = nullptr;
    *src = "";
    const EmbedFamily* ef = embed_by_name(name);
    if (ef && g_disk_mode != DISK_OFF) {
        uint32_t sz = KAsset::Size(ef->name83, nullptr, nullptr);
        if (sz) {
            const uint8_t* d = KAsset::Data(ef->name83, nullptr, nullptr);
            if (d) {
                *start = d;
                *end = d + sz;
                *src = "KURONO partition";
                return true;
            }
            SerialLogger::Log("[kld-auto] pack file present but unreadable, trying the linked copy\r\n");
        }
    }
    if (g_disk_mode == DISK_ONLY) return false;
    if (embed_elf(name, start, end)) {
        *src = "linked into the kernel image";
        return true;
    }
    if (ef) {
        uint32_t n = 0;
        const uint8_t* d = DriverSet::Find(ef->name83, &n);
        if (d && n) {
            *start = d;
            *end = d + n;
            *src = "driver set in the kernel image";
            return true;
        }
    }
    return false;
}

// device policy: native owners and native stand-down
// classes the kernel drives itself. read from src/drivers: nvme (01:08),
// ahci (01:06), usb xhci (0c:03:30), hda (04:03), intel/amd/nvidia gpu and
// the display drivers (03). these are never taken.
uint32_t class_base(uint32_t cc) { return (cc >> 16) & 0xFFu; }
uint32_t class_sub(uint32_t cc)  { return (cc >> 8) & 0xFFu; }

bool native_class(uint32_t class_code)
{
    uint32_t b = class_base(class_code);
    if (b == 0x01) return true;                       // mass storage
    if (b == 0x03) return true;                       // display
    if (b == 0x04) return true;                       // multimedia audio
    if (b == 0x0C && class_sub(class_code) == 0x03)   // usb host (xhci)
        return true;
    return false;
}

enum DevKind { DEV_OTHER, DEV_WIRED, DEV_WIFI };

DevKind dev_kind(uint32_t class_code)
{
    if (class_base(class_code) == 0x02)
        return class_sub(class_code) == 0x80 ? DEV_WIFI : DEV_WIRED;
    return DEV_OTHER;
}

// exact ids the native wired drivers bind: src/drivers/e1000.h
// (8086:100e/100f/10d3), src/drivers/igc.cpp IsIgcId (i225/i226 ...) and
// IGC_ID_82576.
bool native_wired_id(uint32_t vendor, uint32_t device)
{
    if (vendor != 0x8086) return false;
    switch (device) {
    case 0x100E: case 0x100F: case 0x10D3:                            // e1000
    case 0x10C9:                                                      // 82576
    case 0x125C: case 0x125B: case 0x125D: case 0x125E:
    case 0x3102: case 0x5503:                                         // i226
    case 0x15F3: case 0x15F2: case 0x15F8: case 0x15F7:
    case 0x3100: case 0x3101:                                         // i225/i220
    case 0x5502: case 0x0D9F:
        return true;
    default:
        return false;
    }
}

struct DevView {
    uint32_t vendor;
    uint32_t device;
    uint32_t subvendor;
    uint32_t subdevice;
    uint32_t class_code;
    uint32_t bdf;   // last: the policy self check initialisers leave it 0
};

enum DevVerdict {
    VERDICT_NO_DRIVER,
    VERDICT_NATIVE,
    VERDICT_NOT_EMBEDDED,
    VERDICT_TAKE,
    VERDICT_START
};

struct Decision {
    DevVerdict verdict;
    DevKind    kind;
    const char* family;
    uint32_t   bdf;
};

typedef bool (*MatchFn)(const DevView& d, const char** family, bool* needs_table_page);
typedef bool (*EmbedFn)(const char* family);

bool real_match(const DevView& d, const char** family, bool* need)
{
    return MatchDevice(d.vendor, d.device, d.subvendor, d.subdevice,
                       d.class_code, family, need);
}

bool real_embedded(const char* family)
{
    return image_available(family);   // name kept: the policy callback's role
}

// one device under the policy. pure over its inputs, so the self check can
// feed it synthetic device lists and has no second copy of the rules.
Decision decide_device(const DevView& d, const Policy& p, MatchFn mf, EmbedFn ef)
{
    Decision r = { VERDICT_NO_DRIVER, dev_kind(d.class_code), nullptr, d.bdf };
    if (p.wifi_only && r.kind != DEV_WIFI) {
        r.verdict = VERDICT_NATIVE;
        return r;
    }
    // a take by id may also name one adapter's bdf (take=vvvv:dddd@bb:dd.f):
    // two identical display adapters are the normal bochs/cirrus rig.
    bool take_id = p.take_valid && d.vendor == p.take_vendor &&
                   d.device == p.take_device &&
                   (!p.take_bdf_valid || d.bdf == p.take_bdf);
    for (int k = 0; k < p.more_take_n && !take_id; k++) {
        const TakeSpec& t = p.more_takes[k];
        take_id = d.vendor == t.vendor && d.device == t.device &&
                  (!t.bdf_valid || d.bdf == t.bdf);
    }
    if (native_class(d.class_code)) {
        // a display controller is normally the native owner's, but an explicit
        // take of an id that a built family declares hands it to that family.
        // this is how the kld display containers get their gpu; nothing changes
        // without the take flag.
        bool take_display = take_id;
        if (take_display && mf) {
            const char* dfam = nullptr;
            bool dneed = false;
            if (mf(d, &dfam, &dneed) && ef && ef(dfam)) {
                r.verdict = VERDICT_TAKE;
                r.family = dfam;
                return r;
            }
        }
        r.verdict = VERDICT_NATIVE;
        return r;
    }

    const char* fam = nullptr;
    bool need = false;
    bool matched = mf && mf(d, &fam, &need);
    bool embedded = matched && ef && ef(fam);
    bool take = take_id;

    // b: a wired id the native driver binds stays native, unless the take
    // override names it and the matched family is really embedded.
    if (r.kind == DEV_WIRED && native_wired_id(d.vendor, d.device) &&
        !(take && embedded)) {
        r.verdict = VERDICT_NATIVE;
        return r;
    }
    // d reverse: kurono.kld.wifi=native keeps a wifi controller native.
    //
    if (r.kind == DEV_WIFI && p.wifi_native && !(take && embedded)) {
        r.verdict = VERDICT_NATIVE;
        return r;
    }
    if (!matched) {
        r.verdict = VERDICT_NO_DRIVER;
        return r;
    }
    r.family = fam;
    if (!embedded) {
        r.verdict = VERDICT_NOT_EMBEDDED;
        return r;
    }
    r.verdict = take ? VERDICT_TAKE : VERDICT_START;
    return r;
}

struct StandDown {
    bool wired;
    bool wifi;
    bool usb;     // a usb host family takes an xhci controller: native USB::Init stands down
    bool storage; // an ahci family takes the sata controller: native Ahci::Init stands down
    // a native wired nic (wired-only boot policy): it stays eth0 while its cable
    // has link and the wi-fi bridge waits in standby.
    bool native_wired;
};

// native drivers stand down only for a kind with a device the kernel will
// really start.
StandDown evaluate_devices(const DevView* devs, int n, const Policy& p,
                           MatchFn mf, EmbedFn ef)
{
    StandDown s = { false, false, false, false, false };
    for (int i = 0; i < n; i++) {
        Decision d = decide_device(devs[i], p, mf, ef);
        if (d.verdict == VERDICT_NATIVE && p.wifi_only &&
            d.kind == DEV_WIRED &&
            native_wired_id(devs[i].vendor, devs[i].device))
            s.native_wired = true;
        if (d.verdict != VERDICT_START && d.verdict != VERDICT_TAKE)
            continue;
        if (d.kind == DEV_WIRED) s.wired = true;
        if (d.kind == DEV_WIFI)  s.wifi = true;
        // usb-net is a network family whose claimed device is the xhci
        // CONTROLLER (class 0c03), not a wired NIC, so the device kind above
        // cannot see it. the family still attaches eth0 through the KLD bridge,
        // so the native wired driver must stand down exactly as it does for a
        // pci nic.
        if (d.family && streq(d.family, "usbnet")) s.wired = true;
        // ahci: the controller is class 01:06:01 (storage), which the native
        // Ahci::Init claims at boot; an explicit take hands it to the container
        // and the native driver must not reset or own it.
        if (d.family && streq(d.family, "ahci")) s.storage = true;
        // the native xhci driver (src/drivers/usb.cpp) is the class owner; only
        // an explicit take hands a controller to the usb family, and then the
        // native scan must not touch it. usb_storage and sndusb own the same
        // xhci controller as usbxhci, so they stand the native scan down too.
        //
        if (d.family && (streq(d.family, "usbxhci") ||
                         streq(d.family, "usb_storage") ||
                         streq(d.family, "usbnet") ||
                         streq(d.family, "sndusb") ||
                         streq(d.family, "usbserial"))) s.usb = true;
    }
    if (!p.net_ok)
        s.wired = false;
    return s;
}

constexpr int MAX_SCAN_DEVS = 64;

int read_scan(DevView* out, int max)
{
    int n = KldBroker::ScanDeviceCount();
    if (n > max) n = max;
    for (int i = 0; i < n; i++) {
        uint32_t bdf;
        if (!KldBroker::ScanDeviceAt(i, &bdf, &out[i].vendor, &out[i].device,
                                     &out[i].subvendor, &out[i].subdevice,
                                     &out[i].class_code))
            return i;
        out[i].bdf = bdf;
    }
    return n;
}

// boot cmdline
const char* token_find(const char* cmdline, const char* token)
{
    unsigned want = slen(token);
    const char* p = cmdline;
    while (p && *p) {
        while (*p == ' ' || *p == '\t') p++;
        const char* t = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if ((unsigned)(p - t) == want && streq_n(t, token, want))
            return t;
    }
    return nullptr;
}

const char* token_prefix(const char* cmdline, const char* prefix)
{
    unsigned want = slen(prefix);
    const char* p = cmdline;
    while (p && *p) {
        while (*p == ' ' || *p == '\t') p++;
        const char* t = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if ((unsigned)(p - t) > want && streq_n(t, prefix, want))
            return t;
    }
    return nullptr;
}

void parse_skip(const char* boot_cmdline)
{
    if (token_find(boot_cmdline, "kurono.kld.resetwipe=1")) KldBroker::SetResetWipeTest(true);
    const char* sp = token_prefix(boot_cmdline, "kurono.kld.skip=");
    g_skip_n = 0;
    if (!sp) return;
    const char* p = sp + slen("kurono.kld.skip=");
    while (*p && *p != ' ' && *p != '\t' && g_skip_n < 4) {
        int k = 0;
        while (*p && *p != ',' && *p != ' ' && *p != '\t' && k < 15) g_skip_fams[g_skip_n][k++] = *p++;
        g_skip_fams[g_skip_n][k] = 0;
        if (k) g_skip_n++;
        if (*p == ',') p++;
        else while (*p && *p != ' ' && *p != '\t') p++;
    }
}

int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// one vvvv:dddd[@bb:dd.f] spec; advances *pp past it.
bool parse_take_spec(const char** pp, TakeSpec* out)
{
    const char* p = *pp;
    uint32_t v = 0, d = 0;
    for (int i = 0; i < 4; i++) {
        int h = hexval(*p++);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    if (*p++ != ':') return false;
    for (int i = 0; i < 4; i++) {
        int h = hexval(*p++);
        if (h < 0) return false;
        d = (d << 4) | (uint32_t)h;
    }
    out->bdf_valid = false;
    out->bdf = 0;
    // optional @bus:dev.fn (hex, 1-2 digits each): select one of two adapters
    // with the same vendor/device.
    if (*p == '@') {
        p++;
        uint32_t bus = 0, dev = 0, fn = 0;
        int hn = 0;
        while (hn < 2 && hexval(*p) >= 0) { bus = (bus << 4) | (uint32_t)hexval(*p++); hn++; }
        if (!hn || *p++ != ':') return false;
        hn = 0;
        while (hn < 2 && hexval(*p) >= 0) { dev = (dev << 4) | (uint32_t)hexval(*p++); hn++; }
        if (!hn || *p++ != '.') return false;
        hn = 0;
        while (hn < 2 && hexval(*p) >= 0) { fn = (fn << 4) | (uint32_t)hexval(*p++); hn++; }
        if (!hn || bus > 255 || dev > 31 || fn > 7) return false;
        out->bdf = (bus << 16) | (dev << 8) | fn;
        out->bdf_valid = true;
    }
    out->vendor = (uint16_t)v;
    out->device = (uint16_t)d;
    *pp = p;
    return true;
}

bool parse_take(const char* cmdline)
{
    const char* t = token_prefix(cmdline, "kurono.kld.take=");
    if (!t) return false;
    const char* p = t + slen("kurono.kld.take=");
    TakeSpec first;
    if (!parse_take_spec(&p, &first)) return false;
    // up to MAX_MORE_TAKES more, comma separated. a malformed extra spec drops
    // the extras and keeps the first (the classic one-device behaviour).
    g_more_take_n = 0;
    while (*p == ',') {
        p++;
        TakeSpec x;
        if (g_more_take_n >= MAX_MORE_TAKES || !parse_take_spec(&p, &x)) {
            SerialLogger::Log("[kld-auto] kurono.kld.take: extra spec ignored (bad or more than 4)\r\n");
            g_more_take_n = 0;
            while (*p && *p != ' ' && *p != '\t') p++;
            break;
        }
        g_more_takes[g_more_take_n++] = x;
    }
    if (*p != 0 && *p != ' ' && *p != '\t') return false;
    g_take_bdf_valid = first.bdf_valid;
    g_take_bdf = first.bdf;
    g_take_vendor = first.vendor;
    g_take_device = first.device;
    return true;
}

// job execution
void sleep_forever()
{
    for (;;) Scheduler::SleepMs(60000);
}

// the picker's radio has no driver any more: a pending connect fails now
// instead of after the picker's 45 s, the passphrase hand-off is wiped and the
// old scan list goes.
void wifi_gone()
{
    char cur[16];
    int n = KVFS::ReadFile("/system/run/kld/wifi_state", cur, sizeof(cur) - 1);
    bool no_fw = n >= 9 && cur[7] == 'f' && cur[8] == 'w';   // keep the container's "failed fw"
    KVFS::Unlink("/system/run/kld/wifi_scan");
    KVFS::Unlink("/system/run/kld/wifi_ctl");
    WifiStore::ClearHandoff();
    KVFS::Mkdirs("/system/run/kld");
    if (!no_fw)
        KVFS::WriteFile("/system/run/kld/wifi_state", "failed\tdriver\n", 14);
    SerialLogger::Log("[kld-auto] wi-fi picker told: no radio\r\n");
}

// the battery, charger and lid are read by the touchpad's container: it is the
// one that runs the acpi interpreter. with the touchpad off, or left off by its
// start guard, the container runs for the battery alone under the guard name
// "battery". so a hang found with both on is tried again with one.
bool g_battery_want = true;      // kurono.battery=0
bool g_touchpad_want = true;

bool battery_allowed()
{
    HwTrial::St st;
    if (!g_battery_want || g_setup_boot || !HwTrial::GetState("battery", &st)) return false;
    if (st.guard_off) return true;
    return !st.safe_boot && !st.marked && (st.flag_set ? st.flag_on : st.enabled);
}

// the supervisor's end of a container run
void sup_exit(const char* family, bool gave_up, int rc)
{
    bool wifi = is_wifi_family(family);
    const char* trial = trial_for(family);
    if (wifi) wifi_gone();
    if (!gave_up) {
        if (trial && rc == 0) {
            HwTrial::St st;
            if (HwTrial::GetState(trial, &st) && st.marked) HwTrial::Healthy(trial);
        }
        return;
    }
    // the start guard posts its own notice for a start it had marked: one is enough
    HwTrial::St st;
    bool told = trial && HwTrial::GetState(trial, &st) && st.marked;
    if (trial) HwTrial::Failed(trial, "driver stopped 3 times");
    if (!told) {
        char body[96];
        const char* who = trial ? (wifi ? "Wi-Fi" : streq(trial, "battery") ? "battery" : streq(trial, "touchpad") ? "touchpad" : trial) : family;
        const char* parts[] = { "The ", who,
                                trial ? " driver stopped 3 times. Settings > Devices: Try again"
                                      : " driver stopped 3 times. Restart to try again" };
        int k = 0;
        for (const char* q : parts) while (q && *q && k < (int)sizeof(body) - 1) body[k++] = *q++;
        body[k] = 0;
        NotificationManager::Post(wifi ? "Wi-Fi" : streq(trial ? trial : "", "touchpad") ? "Touchpad" :
                                  streq(trial ? trial : "", "battery") ? "Battery" : "Hardware driver", body,
                                  NotificationManager::ICON_WARNING, 8000);
    }
    SerialLogger::Log("[kld-auto] ");
    SerialLogger::Log(family);
    SerialLogger::Log(told ? " gave up after 3 stops, the start guard told the user\r\n"
                          : " gave up after 3 stops, notification posted\r\n");
}

// a device has a driver but this pc gives no way to confine it: say it once on
// the screen and in the driver's row in Settings.
void iommu_missing(const char* family)
{
    const char* trial = is_wifi_family(family) ? "wifi" : nullptr;
    if (trial) {
        wifi_gone();
        HwTrial::NotStarted(trial, KldIommu::Why());
    }
    static uint32_t s_told;
    if (KldIommu::ReportOnly() || __atomic_exchange_n(&s_told, 1u, __ATOMIC_SEQ_CST)) return;
    char body[96];
    const char* parts[] = { trial ? "Wi-Fi" : family, " stays off, it ", KldIommu::Why() };
    int k = 0;
    for (const char* q : parts) while (*q && k < (int)sizeof(body) - 1) body[k++] = *q++;
    body[k] = 0;
    NotificationManager::Post("Hardware driver left off", body, NotificationManager::ICON_WARNING, 12000);
}

// the drivers run without protection on this pc: said once per boot, not per driver.
void unprotected_notice()
{
    static uint32_t s_told;
    if (!KldIommu::Unprotected() || __atomic_exchange_n(&s_told, 1u, __ATOMIC_SEQ_CST)) return;
    SerialLogger::Log("[kld-auto] drivers run without dma protection: ");
    SerialLogger::Log(KldIommu::Why());
    SerialLogger::Log("\r\n");
    NotificationManager::Post("Driver protection is off",
                              "Drivers work, but nothing shields memory from a faulty one. Turn on VT-d or IOMMU in the firmware setup.",
                              NotificationManager::ICON_INFO, 12000);
}

// the touchpad's switch in settings, live: off keeps the container for the battery alone, or
// ends it. it counted only from the next start before.
const char* want_now(const char* family, const char* arg, bool* stop)
{
    if (!streq(family, "i2chid")) return arg;
    bool pad = g_pad_flag >= 0 ? g_pad_flag == 1 : UIConfig::Bool("input.touchpad_driver", true);
    if (!pad) g_pad_refused = false;   // when the pad is off, an earlier refusal is forgotten.
    if (g_pad_refused) pad = false;
    if (g_i2chid_serve) { *stop = !pad; return serve_arg(); }   // the test pad has no battery
    if (!pad && !g_batt_ok) { *stop = true; return arg; }
    g_battery_only = !pad;
    return !pad ? ARG_POWER_ONLY : g_batt_ok ? ARG_POWER : nullptr;
}

// the supervisor's view of a job row: pid while it runs, StopLate, no-restart families and
// the gave-up flag LateGaveUp reads.
static Job* job_family(const char* family)
{
    for (int i = 0; i < g_job_count; i++)
        if (g_jobs[i].used && g_jobs[i].fam && streq(g_jobs[i].fam->name, family)) return &g_jobs[i];
    return nullptr;
}
static void sup_pid(const char* family, uint32_t pid)
{
    uint64_t f; g_job_lock.LockIrqSave(&f);
    Job* j = job_family(family);
    if (j) {
        j->pid = pid;
        if (pid) {
            j->starts = j->starts + 1;
            j->since_ms = Timer::GetRealMs64();
            j->off = false;
            j->stopped = false;
            j->gave_up = false;
            job_reason_locked(*j, "running");
        }
    }
    g_job_lock.UnlockIrqRestore(f);
}
static bool sup_stop(const char* family)
{
    bool stop = false;
    uint64_t f; g_job_lock.LockIrqSave(&f);
    Job* j = job_family(family);
    if (j) stop = j->stop;
    g_job_lock.UnlockIrqRestore(f);
    return stop;
}
static bool sup_no_restart(const char* family, int rc)
{
    bool late = false;
    uint64_t f; g_job_lock.LockIrqSave(&f);
    Job* j = job_family(family);
    if (j) late = j->late;
    g_job_lock.UnlockIrqRestore(f);
    if (streq(family, "nouveau")) { KldNvidia::ContainerExited(rc); return true; }
    return late && rc == 77;
}
static void sup_gone(const char* family)
{
    uint64_t f; g_job_lock.LockIrqSave(&f);
    Job* j = job_family(family);
    if (j) j->gave_up = true;
    g_job_lock.UnlockIrqRestore(f);
}

void job_entry()
{
    const int idx = job_take();
    if (idx < 0) {
        SerialLogger::Log("[kld-auto] spurious job process\r\n");
        sleep_forever();
    }
    const EmbedFamily* fam = g_jobs[idx].fam;
    // the setup boot runs only input and network containers, never a gpu.
    if (g_setup_boot && !fam->network && !streq(fam->name, "i2chid")) {
        SerialLogger::Log("[kld-auto] ");
        SerialLogger::Log(fam->name);
        SerialLogger::Log(" not started on the setup boot (input and network only)\r\n");
        g_jobs[idx].off = true;
        job_set_reason(&g_jobs[idx], "off: not started on the setup boot");
        sleep_forever();
    }
    // the late starts (gpu, camera) come here without RunnerEntry's look.
    if (g_jobs[idx].bdf < NO_PIN && !KldModel::IsModel(g_jobs[idx].bdf) && !KldIommu::Usable()) {
        SerialLogger::Log("[kld-auto] ");
        SerialLogger::Log(fam->name);
        SerialLogger::Log(" not started: ");
        SerialLogger::Log(KldIommu::Why());
        SerialLogger::Log("\r\n");
        iommu_missing(fam->name);
        g_jobs[idx].gave_up = true;
        g_jobs[idx].off = true;
        job_set_reason(&g_jobs[idx], KldIommu::Why());
        sleep_forever();
    }
    if (g_jobs[idx].bdf < NO_PIN && !KldModel::IsModel(g_jobs[idx].bdf) &&
        !(FamilyFlags(fam->name) & FAMILY_BAR_POLICY))
        unprotected_notice();
    const char* trial = trial_for(fam->name);
    // a driver that hung the machine last time waits here; guard off, safe
    // boot and the Settings switch all fail closed without marking.
    const bool acpi_host = streq(fam->name, "i2chid");
    const char* power_arg = nullptr;   // i2chid only
    bool may = !trial || (!(acpi_host && !g_touchpad_want) && HwTrial::MayStart(trial));
    if (acpi_host && may && battery_allowed()) {
        power_arg = ARG_POWER;
        HwTrial::NotStarted("battery", "read by the touchpad driver");
    }
    // MayStart waits for the mark file. checking it too early says no on every boot
    // and leaves the touchpad switched off.
    if (acpi_host && !may && g_battery_want && !g_setup_boot && HwTrial::MayStart("battery")) {
        may = true;
        g_battery_only = true;
        g_pad_refused = g_touchpad_want;
        power_arg = ARG_POWER_ONLY;
        trial = "battery";
    }
    if (power_arg) KldAcpiEvents::SetEnabled(true);
    if (acpi_host) g_batt_ok = power_arg != nullptr;
    if (!may) {
        SerialLogger::Log("[kld-auto] ");
        SerialLogger::Log(trial);
        SerialLogger::Log(" start guard says no\r\n");
        g_jobs[idx].off = true;
        job_set_reason(&g_jobs[idx], "off: the start guard left it off (HWTRIAL.CFG)");
        sleep_forever();
    }
    KldDisplay::ResetAttachBudget();
    // hwsim auto-start proof: one argument combining service, bridge, nofw.
    char hwsim_arg[32];
    hwsim_arg[0] = 0;
    if (streq(fam->name, "hwsim") && g_auto_hwsim) {
        int hk = 0;
        const char* base = g_auto_hwsim == 2 ? "svc-nofw" : "svc";
        while (base[hk] && hk < 24) { hwsim_arg[hk] = base[hk]; hk++; }
        if (g_wifi_bridge) {
            const char* suf = "-bridge";
            for (int si = 0; suf[si] && hk < 31; si++) hwsim_arg[hk++] = suf[si];
        }
        if (g_hwsim_arp) {
            const char* suf = "-arp";
            for (int si = 0; suf[si] && hk < 31; si++) hwsim_arg[hk++] = suf[si];
        }
        hwsim_arg[hk] = 0;
    }
    int restarts = 0;
    int bt_fast = 0;
    bool image_written = false;   // per boot, per family
load_again:
    for (;;) {
        const uint8_t* start;
        const uint8_t* end;

        if (__atomic_exchange_n(&g_jobs[idx].reset_req, false, __ATOMIC_ACQ_REL)) {
            char how[64]; how[0] = 0;
            const bool rok = KldReset::Device(fam->name, g_jobs[idx].bdf, how, (int)sizeof(how), 2000);
            SerialLogger::Log("[kld-auto] ");
            SerialLogger::Log(fam->name);
            SerialLogger::Log(" reset device: ");
            SerialLogger::Log(rok ? how : (how[0] ? how : "no reset method"));
            SerialLogger::Log("\r\n");
        }
        const char* src = "";
        if (!image_elf(fam->name, &start, &end, &src)) {
            SerialLogger::Log("[kld-auto] container vanished before launch\r\n");
            if (trial) HwTrial::Failed(trial, "container image is missing");
            g_jobs[idx].off = true;
            job_set_reason(&g_jobs[idx], "container image is missing");
            sleep_forever();
        }

        uint32_t flen = (uint32_t)(end - start);
        SerialLogger::Log("[kld-auto] launching ");
        SerialLogger::Log(fam->path);
        SerialLogger::Log(" (image: ");
        SerialLogger::Log(src);
        SerialLogger::Log(", ");
        SerialLogger::LogDec((int)(flen >> 10));
        SerialLogger::Log(" KiB)\r\n");
        // only rewrite the embedded image once per boot. each WriteFile allocates new fs
        // blocks and old ones are never reclaimed, so a restart loop runs the heap out.
        // the flag is per boot, not a size comparison, so rebuilt bytes of the same length still land.
        if (!image_written && g_imgtest) {
            // a stale image of the SAME length with different bytes: the old
            // size-compare path would have kept it.
            uint8_t* junk = (uint8_t*)KernelHeap::Alloc(flen);
            if (junk) {
                memcpy(junk, start, flen);
                g_imgtest_off = flen / 2;
                g_imgtest_byte = start[g_imgtest_off];
                junk[g_imgtest_off] ^= 0xFF;
                KVFS::Mkdirs("/usr/bin");
                g_imgtest_staged = KVFS::WriteFile(fam->path, junk, flen) >= 0;
                KernelHeap::Free(junk);
            }
            SerialLogger::Log("[kld-auto] imgtest: staged same-size stale image=");
            SerialLogger::Log(g_imgtest_staged ? "PASS\r\n" : "FAIL\r\n");
        }
        if (!image_written) {
            KVFS::Mkdirs("/usr/bin");
            int wr = KVFS::WriteFile(fam->path, start, flen);
            if (wr == KVFS_OK) {
                KVFS::Chmod(fam->path, 0755);
                image_written = true;   // only a real write counts
            } else {
                SerialLogger::Log("[kld-auto] image write FAILED rc=");
                SerialLogger::LogDec(wr);
                SerialLogger::Log("\r\n");
            }
            if (g_imgtest && g_imgtest_staged && !g_imgtest_checked) {
                g_imgtest_checked = true;
                KVFSNode* n = KVFS::Resolve(fam->path);
                bool ok = n && n->size == flen && n->content &&
                          n->content[g_imgtest_off] == g_imgtest_byte;
                SerialLogger::Log("[kld-auto] imgtest: same-size stale image replaced=");
                SerialLogger::Log(ok ? "PASS\r\n" : "FAIL\r\n");
            }
        }

        KSwap::DriverNamed(fam->name, fam->name83);   // what "keep" writes for this family
        // kurono.kld.sup=1: the recovery supervisor owns load, run, release
        // and restart. btusb keeps its dongle-aware hotplug loop below.
        // a wi-fi driver always: without it one stop ended wi-fi ("failed fw").
        const bool sup = KldSupervisor::Enabled() ||
                         (is_wifi_family(fam->name) && !KldSupervisor::DisabledByBoot() &&
                          (!streq(fam->name, "hwsim") || hwsim_arg[0]));
        if (sup && !streq(fam->name, "btusb")) {
            KldSupervisor::SetExitHook(sup_exit);
            KldSupervisor::SetWantHook(want_now);
            KldSupervisor::SetJobHooks(sup_pid, sup_stop, sup_no_restart, sup_gone);
            const char* run_arg = power_arg ? power_arg : hwsim_arg[0] ? hwsim_arg
                                 : (is_wifi_family(fam->name) && g_wifi_bridge) ? "bridge"
                                 : streq(fam->name, "uvc") ? g_platform_arg
                                 : nullptr;
            if (g_i2chid_serve && streq(fam->name, "i2chid")) run_arg = serve_arg();
            // the picker rig's "svc" was lost under the supervisor (the touchpad start turns it on)
            if (!run_arg && streq(fam->name, "hwsim") && (g_latetest || (g_test_family[0] && streq(g_test_family, "hwsimsvc"))))
                run_arg = (g_latetest == 4 || g_latetest == 6) ? "svc-nofw" : "svc";   // nofw exits cleanly at once
            // the register model: the container has to be told, here as without the supervisor.
            char model_run[24] = "model:";
            if (!run_arg && streq(fam->name, "i915") && KldModel::IsModel(g_jobs[idx].bdf)) {
                const char* v = KldModel::Variant();
                int k = 6;
                while (*v && k < 23) model_run[k++] = *v++;
                model_run[k] = 0;
                run_arg = model_run;
            }
            KldSupervisor::Run(fam->name, fam->path, run_arg,
                               g_jobs[idx].bdf == NO_PIN ? 0xFFFFFFFFu : g_jobs[idx].bdf);
            sleep_forever();
        }

        const char* image_path = KSwap::DriverPath(fam->name, fam->path);
        Process* p = ElfLoader::LoadELF64FromVFS(image_path, fam->name);
        // the old instance's fixed image window may still be on its way to the reaper
        for (int t = 0; !p && KSwap::DriverSwapping(fam->name) && t < 10; t++) {
            Scheduler::SleepMs(500);
            p = ElfLoader::LoadELF64FromVFS(image_path, fam->name);
        }
        if (!p) {
            SerialLogger::Log("[kld-auto] load FAILED\r\n");
            if (KSwap::DriverLoadFailed(fam->name)) continue;
            if (trial) HwTrial::Failed(trial, "container did not load");
            g_jobs[idx].off = true;
            job_set_reason(&g_jobs[idx], "container did not load");
            sleep_forever();
        }
        // kurono.kld.iommutest=1 appends the vt-d test argument to the
        // family's own argv; every other boot is unchanged.
        const char* av_test[] = { fam->path, "iommutest", nullptr };
        const char* av[] = { fam->path, nullptr };
        const char* inj = KldSupervisor::FaultInjectEnv(fam->name);
        const char* envp[4];
        int envn = 0;
        envp[envn++] = "PATH=/usr/bin";
        if (inj) {
            envp[envn++] = "KLD_SUPERVISED=1";
            envp[envn++] = inj;
        }
        envp[envn] = nullptr;
        // kurono.kld.aliastest=1 keeps a scattered-page vmap alias live for a display family (rig only).
        // kurono.kld.restoretest=1 does the same for the drm restore test. kurono.kld.model= tells the
        // container that its register model answers the bar.
        const char* av_rig[16] = { fam->path };
        int nrig = 1;
        if (g_aliastest && !fam->network) av_rig[nrig++] = "aliastest";
        if (g_restoretest && !fam->network) av_rig[nrig++] = "restoretest";
        if (g_bartest && !fam->network && nrig < 4) av_rig[nrig++] = "bartest";
        if (g_failsetup && !fam->network && nrig < 4) av_rig[nrig++] = "failsetup";
        if (g_gtbroker && !fam->network && nrig < 6) av_rig[nrig++] = "gtbroker";
        if (g_d44dump && !fam->network && nrig < 6) av_rig[nrig++] = "d44dump";
        if (g_model_wlog && !fam->network && nrig < 6) av_rig[nrig++] = "wlog";
        if (g_model_hfail && !fam->network && nrig < 6) av_rig[nrig++] = "healthfail";
        char model_arg[24] = "model:";
        const char* usb_model = KldModel::UsbModel();
        if ((KldModel::IsModel(g_jobs[idx].bdf) ||
             (streq(fam->name, "usbnet") && usb_model[0])) && nrig < 6) {
            const char* v = KldModel::IsModel(g_jobs[idx].bdf) ? KldModel::Variant()
                                                               : usb_model;
            int k = 6;
            while (*v && k < 23) model_arg[k++] = *v++;
            model_arg[k] = 0;
            av_rig[nrig++] = model_arg;
        }
        // kurono.kld.replug=1: the FIRST launch of a disk family exits cleanly
        // after the kernel has read kld0, so the teardown/relaunch below is the
        // real hot-unplug cycle. the relaunched one is started without it and
        // serves. for a nic family the same flag passes "netexit": the container
        // waits for /tmp/netexit (the kernel writes it once traffic is in use),
        // exits, and is relaunched once so eth0 detaches and re-attaches.
        //
        bool net_replug = fam->network && TestNeedsNetRunner(fam->name);
        bool replay_exit = g_replug && restarts == 0 &&
                           (TestNeedsDiskRunner(fam->name) || net_replug);
        if (replay_exit && nrig < 6)
            av_rig[nrig++] = fam->network ? "netexit" : "diskexit";
        // the usbxhci container starts its usbhid keyboard bridge only when asked.
        // kurono.kld.hid=1 turns it on for a real boot, and the usbxhci boot test also
        // injects one synthetic report pair. With hwsimsvc, the hwsim container builds its
        // APs and starts the picker service instead of the step list.
        if (hwsim_arg[0] && nrig < 6)
            av_rig[nrig++] = hwsim_arg;
        else if (streq(fam->name, "hwsim") && g_test_family[0] &&
            streq(g_test_family, "hwsimsvc") && nrig < 6)
            av_rig[nrig++] = "svc";
        // the iwlwifi service attaches wlan0 to the KLD bridge only when the
        // kernel stood the wired driver down for it (g_wifi_bridge).
        if (is_wifi_family(fam->name) && g_wifi_bridge && !hwsim_arg[0] && nrig < 6)
            av_rig[nrig++] = "bridge";
        if (streq(fam->name, "usbxhci") && nrig < 6) {
            if (g_test_family[0] && streq(g_test_family, "usbxhci"))
                av_rig[nrig++] = g_input_tablet ? "usbtablettest" : "usbhidetest";
            else if (g_hid)
                av_rig[nrig++] = g_input_tablet ? "usbtablet" : "usbhid";
        }
        if (g_i2chid_serve && streq(fam->name, "i2chid") && nrig < 6)
            av_rig[nrig++] = serve_arg();
        if (streq(fam->name, "nouveau"))
            nrig = KldNvidia::AppendArgs(av_rig, nrig, 15);
        if (streq(fam->name, "uvc") && g_platform_arg && nrig < 6)
            av_rig[nrig++] = g_platform_arg;
        const char** argv = KldIommu::TestMode() ? av_test
                          : (nrig > 1) ? av_rig : av;
        uint64_t as = p->address_space;
        KldBroker::SetDmaBudgetForName(as, fam->path, (int)p->pid);
        // the pin is guaranteed or the container does not start: without a
        // broker record PCI_FIND would fall back to the first device with
        // these ids.
        if (g_jobs[idx].bdf != NO_PIN && !KldBroker::SetPreferredBdf(as, g_jobs[idx].bdf)) {
            SerialLogger::Log("[kld-auto] ");
            SerialLogger::Log(fam->name);
            SerialLogger::Log(" not started: no broker record to pin its device\r\n");
            KldBroker::ReleaseAddressSpace(as);
            Scheduler::DestroyProcess(p);
            if (trial) HwTrial::Failed(trial, "no broker device record");
            g_jobs[idx].off = true;
            job_set_reason(&g_jobs[idx], "no broker device record to pin its device");
            sleep_forever();
        }
        if (KldModel::IsModel(g_jobs[idx].bdf))
            KldModel::ResetForContainer();
        g_jobs[idx].pid = (uint32_t)p->pid;
        g_jobs[idx].starts = g_jobs[idx].starts + 1;
        g_jobs[idx].since_ms = Timer::GetRealMs64();
        g_jobs[idx].off = false;
        g_jobs[idx].stopped = false;
        g_jobs[idx].gave_up = false;
        job_set_reason(&g_jobs[idx], "running");
        if (streq(fam->name, "btusb")) {
            KldBt::ContainerStarted();
            __atomic_store_n(&g_bt_test_pid, p->pid, __ATOMIC_RELEASE);
            __atomic_store_n(&g_bt_test_as, as, __ATOMIC_RELEASE);
            __atomic_add_fetch(&g_bt_launch_seq, 1u, __ATOMIC_ACQ_REL);
        }
        KSwap::DriverStarted(fam->name, p->pid, as);
        uint64_t run_t0 = Timer::GetRealMs64();
        int rc = Userspace::RunProcessWithArgs(p, argv, envp);
        uint64_t ran_ms = Timer::GetRealMs64() - run_t0;
        g_jobs[idx].pid = 0;
        job_set_reason(&g_jobs[idx], rc == 0 ? "exited cleanly" : "crashed; restarting");
        SerialLogger::Log("[kld-auto] ");
        SerialLogger::Log(fam->name);
        SerialLogger::Log(" container exited rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
        KldBroker::ReleaseAddressSpace(as);
        if (KSwap::DriverExited(fam->name)) {   // stopped (or lost) by a swap: load the next image
            Scheduler::SleepMs(300);
            continue;
        }
        if (streq(fam->name, "btusb")) {
            __atomic_store_n(&g_bt_test_pid, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_bt_test_as, 0ull, __ATOMIC_RELEASE);
            __atomic_add_fetch(&g_bt_exit_seq, 1u, __ATOMIC_ACQ_REL);
        }
        if (streq(fam->name, "nouveau")) {
            // no restart: the gsp keeps its state until the card is reset, and
            // resetting the card is not ours to do by surprise
            KldNvidia::ContainerExited(rc);
            break;
        }
        if (trial && rc == 0) {
            HwTrial::St hs;
            if (HwTrial::GetState(trial, &hs) && hs.marked) HwTrial::Healthy(trial);
        }
        if (streq(fam->name, "btusb")) {
            KldBt::ContainerStopped();
            if (g_bt_killtest) {
                while (!__atomic_exchange_n(&g_bt_go, false, __ATOMIC_ACQ_REL))
                    Scheduler::SleepMs(2);
                continue;
            }
            if (!UsbBridge::HaveCandidate()) {
                bt_fast = 0;
                SerialLogger::Log("[kld-auto] btusb stopped; waiting for a dongle\r\n");
                while (!UsbBridge::HaveCandidate())
                    Scheduler::SleepMs(500);
                SerialLogger::Log("[kld-auto] btusb dongle back; restarting\r\n");
                Scheduler::SleepMs(200);
            } else {
                if (ran_ms >= 30000)
                    bt_fast = 0;
                bt_fast++;
                if (bt_fast >= 5) {
                    SerialLogger::Log("[kld-auto] btusb stopped 5 times; giving up\r\n");
                    KldBt::ContainerFailed("Bluetooth stopped 5 times. Restart to try again");
                    sleep_forever();
                }
                uint32_t delay = bt_fast == 1 ? 1000u : (bt_fast == 2 ? 5000u : 30000u);
                SerialLogger::Log("[kld-auto] btusb exited with a dongle; restart in ");
                SerialLogger::LogDec((int)(delay / 1000));
                SerialLogger::Log(" s\r\n");
                Scheduler::SleepMs(delay);
            }
            continue;
        }
        if (streq(fam->name, "iwlwifi")) {
            // the picker's radio has no driver any more: a pending connect
            // fails now instead of after the picker's 45 s, the passphrase
            // hand-off is wiped and the old scan list goes.
            KVFS::Unlink("/system/run/kld/wifi_scan");
            KVFS::Unlink("/system/run/kld/wifi_ctl");
            WifiStore::ClearHandoff();
            KVFS::Mkdirs("/system/run/kld");
            KVFS::WriteFile("/system/run/kld/wifi_state", "failed\tfw\n", 10);
            SerialLogger::Log("[kld-auto] wi-fi picker told: no radio (failed fw)\r\n");
        }
        // kurono.kld.replug=1: relaunch a disk or nic family ONCE after its
        // clean exit (same shape as the display restart below, but one attempt
        // and only under the flag). the relaunch re-probes and re-attaches.
        //
        if (g_replug && restarts == 0 &&
            (TestNeedsDiskRunner(fam->name) ||
             (fam->network && TestNeedsNetRunner(fam->name)))) {
            restarts++;
            SerialLogger::Log("[kld-auto] replug: relaunching ");
            SerialLogger::Log(fam->path);
            SerialLogger::Log(" (1s)\r\n");
            Scheduler::SleepMs(1000);
            continue;
        }
        // a display container is the desktop's only output in primary mode and
        // a live output otherwise: bring it back if it died.
        if (!fam->network && (KldDisplay::Wanted() || g_jobs[idx].late)) {
            restarts++;
            if (g_jobs[idx].stop) break;
            if (g_jobs[idx].late && rc == 77) {   // the driver found no working gpu, again would be the same
                SerialLogger::Log("[kld-auto] the driver reported no working device, not restarted\r\n");
                break;
            }
            if (restarts > 2 && !KldDisplay::RestartUnlimitedForTest()) {
                SerialLogger::Log("[kld-auto] giving up restarts after 2 attempts\r\n");
                break;
            }
            SerialLogger::Log("[kld-auto] restarting ");
            SerialLogger::Log(fam->path);
            SerialLogger::Log(restarts == 1 ? " (1s)\r\n" : " (4s)\r\n");
            Scheduler::SleepMs(restarts == 1 ? 1000 : 4000);
            if (g_jobs[idx].stop) break;
            continue;
        }
        if (__atomic_exchange_n(&g_jobs[idx].restart_req, false, __ATOMIC_ACQ_REL)) {
            g_jobs[idx].off = false;
            g_jobs[idx].stopped = false;
            g_jobs[idx].gave_up = false;
            job_set_reason(&g_jobs[idx], "restarting");
            restarts = 0;
            Scheduler::SleepMs(100);
            continue;
        }
        break;
    }
    g_jobs[idx].gave_up = true;
    job_set_reason(&g_jobs[idx], "stopped");
    for (;;) {
        Scheduler::SleepMs(100);
        if (__atomic_exchange_n(&g_jobs[idx].restart_req, false, __ATOMIC_ACQ_REL)) {
            g_jobs[idx].off = false;
            g_jobs[idx].stopped = false;
            g_jobs[idx].gave_up = false;
            job_set_reason(&g_jobs[idx], "starting again on request");
            Scheduler::SleepMs(100);
            goto load_again;
        }
        if (g_jobs[idx].stop) break;
    }
    for (;;) Scheduler::SleepMs(60000);
}

bool family_job_started(const char* name)
{
    for (int i = 0; i < g_job_count; i++)
        if (g_jobs[i].used && streq(g_jobs[i].fam->name, name))
            return true;
    return false;
}

}  // namespace

// says that this kernel knows the mark; the mark itself is in kld_table_mark.cpp
extern "C" __attribute__((used)) const char kld_table_known[] = "KURONO-DRIVER-TABLE:known";

bool ImageLacksTable(const uint8_t* img, uint64_t len)
{
    if (!table_present() || !img) return false;
    // put together here, or the search would find its own words in every image
    char n[24];
    for (int i = 0; i < 20; i++) n[i] = kld_table_known[i];
    bool known = false, yes = false;
    for (uint64_t i = 0; i + 32 < len && !yes; i++) {
        if (img[i] != 'K' || img[i + 7] != 'D') continue;
        int k = 0;
        while (k < 20 && img[i + k] == (uint8_t)n[k]) k++;
        if (k < 20) continue;
        if (img[i + 20] == 'k') known = true;
        if (img[i + 20] == 'y') yes = true;
    }
    return known && !yes;
}

char* TableSource(uint32_t* len)
{
    if (!table_present()) return nullptr;
    const uint32_t cap = 4096 + family_count() * 256 + ids_count() * 96;
    char* b = (char*)KernelHeap::Alloc(cap);
    if (!b) return nullptr;
    uint32_t p = 0;
    auto s = [&](const char* t) { while (*t && p < cap - 1) b[p++] = *t++; };
    auto x = [&](uint32_t v) {
        char t[12]; int k = 0;
        do { t[k++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
        s("0x"); while (k) if (p < cap - 1) b[p++] = t[--k]; else k--;
        s("u");
    };
    s("// AUTO-GENERATED by `kld table` from the running kernel - do not edit. (satoru)\n#include \"kld_auto.h\"\n\nnamespace {\nconst KldAuto::MatchFamily kld_auto_families[] = {\n");
    const MatchFamily* f = families();
    for (unsigned i = 0; i < family_count(); i++) {
        s("    {\""); s(f[i].name); s("\", "); x(f[i].flags); s(", "); x(f[i].first_id); s(", "); x(f[i].id_count); s(", ");
        if (f[i].bar_window) { s("\""); s(f[i].bar_window); s("\""); } else s("nullptr");
        s("},\n");
    }
    s("};\nconst KldAuto::MatchId kld_auto_ids[] = {\n");
    const MatchId* d = ids();
    for (unsigned i = 0; i < ids_count(); i++) {
        s("    {"); x(d[i].vendor); s(", "); x(d[i].device); s(", "); x(d[i].subvendor); s(", "); x(d[i].subdevice); s(", "); x(d[i].class_id); s(", "); x(d[i].class_mask); s("},\n");
    }
    s("};\n}  // namespace\n\nextern \"C\" {\nconst KldAuto::MatchFamily *kld_auto_families_get(void) { return kld_auto_families; }\nunsigned kld_auto_family_count_get(void) { return ");
    x(family_count()); s("; }\nconst KldAuto::MatchId *kld_auto_ids_get(void) { return kld_auto_ids; }\nunsigned kld_auto_id_count_get(void) { return ");
    x(ids_count()); s("; }\nunsigned kld_auto_layout_get(void) { return "); x(FLAG_LAYOUT_VERSION); s("; }\n}\n");
    b[p] = 0;
    if (p >= cap - 1) { KernelHeap::Free(b); return nullptr; }
    *len = p;
    return b;
}

// public
bool TablePresent()
{
    return table_present();
}

bool FamilyKnown(const char* family)
{
    return family && family[0] && table_present() && family_by_name(family) != nullptr;
}

const char* FamilyBarWindow(const char* family)
{
    if (!family || !table_present())
        return nullptr;
    const MatchFamily* f = family_by_name(family);
    return (f && f->bar_window && f->bar_window[0]) ? f->bar_window : nullptr;
}

uint32_t FamilyFlags(const char* family)
{
    if (!family || !table_present())
        return 0;
    const MatchFamily* f = family_by_name(family);
    return f ? f->flags : 0;
}

bool LegacyVgaForced()
{
    return g_legacy_vga_forced;
}

void SetTableAbsentForTest(bool on)
{
    g_table_absent_for_test = on;
}

static bool g_place_bars = false;
bool PlaceBars() { return g_place_bars; }
void SetPlaceBars(bool on) { g_place_bars = on; }

void ParseIommuFlags(const char* boot_cmdline)
{
    if (!boot_cmdline)
        return;
    g_setup_boot = token_find(boot_cmdline, "kurono.installer=1") != nullptr;
    // kurono.kld.iommu=0 drops the protection (rigs with no iommu), =report
    // only reads and logs what is there, iommutest=1 is the
    // test-only canary path, iommuaw=39|48 exercises both table widths.
    //
    if (token_find(boot_cmdline, "kurono.kld.iommu=0")) KldIommu::SetEnabled(false);
    if (token_find(boot_cmdline, "kurono.kld.iommu=report")) KldIommu::SetReportOnly(true);
    if (token_find(boot_cmdline, "kurono.kld.iommu=strict")) KldIommu::SetStrict(true);
    else if (token_find(boot_cmdline, "kurono.kld.iommu=on")) KldIommu::SetTurnOn(true);
    if (token_find(boot_cmdline, "kurono.kld.iommutest=1")) KldIommu::SetTestMode(true);
    if (token_find(boot_cmdline, "kurono.kld.iommu.native=1")) KldIommu::SetNativeTest(true);
    if (token_find(boot_cmdline, "kurono.kld.iommu.flushcheck=1")) KldIommu::SetFlushCheck(true);
    const char* aw = token_prefix(boot_cmdline, "kurono.kld.iommuaw=");
    if (aw) {
        const char* p = aw + slen("kurono.kld.iommuaw=");
        int bits = 0;
        for (int i = 0; i < 4 && p[i] >= '0' && p[i] <= '9'; i++)
            bits = bits * 10 + (p[i] - '0');
        KldIommu::SetForcedAw(bits);
    }
}

// decide per DEVICE, before Network::Init: the broker's one lazy scan is the
// only pci walk. sets the native-driver stand-down flags (only ever to true).
static void apply_standdown()
{
    DevView devs[MAX_SCAN_DEVS];
    int n = table_present() ? read_scan(devs, MAX_SCAN_DEVS) : 0;
    // no iommu, no container: the native drivers keep everything.
    if (n && !KldIommu::Usable()) {
        SerialLogger::Log("[kld-auto] no device goes to a container: ");
        SerialLogger::Log(KldIommu::Why());
        SerialLogger::Log("\r\n");
        n = 0;
    }
    StandDown s = evaluate_devices(devs, n, g_policy, real_match, real_embedded);

    if (s.wired && !g_policy.wifi_only) {
        KldNet::SetWanted(true);
        g_native_wired_deferred = true;
    }
    if (s.wifi) {
        WiFi::SetKldOwned(true);
        g_native_wifi_deferred = true;
        if (g_policy.wifi_only) {
            // native wired stays eth0 while its cable has link; wlan0 is standby
            // and takes over when the cable is out or no native wired nic exists.
            KldNet::SetStandby(true);
            if (g_policy.net_ok) g_wifi_bridge = true;
        } else if (s.native_wired && !s.wired && g_policy.net_ok) {
            KldNet::SetWanted(true);
            KldNet::SetStandby(true);
            g_wifi_bridge = true;
        } else if (!s.wired && g_policy.net_ok) {
            KldNet::SetWanted(true);
            g_native_wired_deferred = true;
            g_wifi_bridge = true;
        }
    }
    g_usb_kld_owned = s.usb;
    g_storage_kld_owned = s.storage;
    SerialLogger::Log("[kld-auto] native wired: ");
    if (g_policy.wifi_only && s.wifi)
        SerialLogger::Log("standby");
    else
        SerialLogger::Log(s.wired ? "deferred" : "kept");
    SerialLogger::Log(", native wifi: ");
    SerialLogger::Log(s.wifi ? "deferred" : "kept");
    if (g_wifi_bridge) {
        SerialLogger::Log(g_policy.wifi_only
                              ? " (wlan0 standby, wired first)"
                              : (s.native_wired && !s.wired)
                                    ? " (wlan0 takes over when the cable is out)"
                                    : " (wlan0 is the network interface)");
    }
    SerialLogger::Log(", native usb: ");
    SerialLogger::Log(s.usb ? "deferred" : "kept");
    SerialLogger::Log("\r\n");
}

void ParseModelRigs(const char* boot_cmdline)
{
    g_model_wlog = token_find(boot_cmdline, "kurono.kld.model.wlog=1") != nullptr;
    g_model_hfail = token_find(boot_cmdline, "kurono.igpu.test=healthfail") != nullptr;
}

void BootInit(const char* boot_cmdline)
{
    if (!boot_cmdline)
        return;
    parse_skip(boot_cmdline);
    KldSupervisor::BootInit(boot_cmdline);   // kurono.kld.sup / faultinject
    if (!KldModel::Enabled())
        KldModel::BootInit(boot_cmdline);    // before the first pci scan
    if (token_find(boot_cmdline, "kurono.kld.bar=ro")) KldBroker::SetBarPolicyMode(1);
    else if (token_find(boot_cmdline, "kurono.kld.bar=window")) KldBroker::SetBarPolicyMode(2);
    ParseIommuFlags(boot_cmdline);
    g_take_valid = parse_take(boot_cmdline);
    // the model device carries the real igpu's ids. with kurono.kld.model= on, a
    // take of those ids means the model's bdf only; a take naming another bdf for
    // them is dropped. without the model, a take without @bdf matches the first such device.
    if (g_take_valid && KldModel::Enabled()) {
        uint16_t mv, md, sv, sd;
        uint32_t cc;
        KldModel::Identity(&mv, &md, &sv, &sd, &cc);
        if (g_take_vendor == mv && g_take_device == md) {
            if (g_take_bdf_valid && g_take_bdf != KldModel::Bdf()) {
                SerialLogger::Log("[kld-auto] take of the model's ids at a real bdf refused while kurono.kld.model is on\r\n");
                g_take_valid = false;
            } else {
                g_take_bdf = KldModel::Bdf();
                g_take_bdf_valid = true;
            }
        }
    }
    // kurono.kld.nvidia=1 is a take of the laptop's dgpu
    if (KldNvidia::Wanted()) {
        TakeSpec nv = { KldNvidia::VENDOR, KldNvidia::DEVICE, false, 0 };
        if (!g_take_valid) {
            g_take_valid = true;
            g_take_vendor = nv.vendor;
            g_take_device = nv.device;
            g_take_bdf_valid = false;
            g_more_take_n = 0;
        } else if (g_more_take_n < MAX_MORE_TAKES) {
            g_more_takes[g_more_take_n++] = nv;
        }
    }
    g_policy.take_valid = g_take_valid;
    g_policy.take_vendor = g_take_vendor;
    g_policy.take_device = g_take_device;
    g_policy.take_bdf_valid = g_take_bdf_valid;
    g_policy.take_bdf = g_take_bdf;
    g_policy.more_take_n = g_take_valid ? g_more_take_n : 0;
    for (int k = 0; k < g_policy.more_take_n; k++) g_policy.more_takes[k] = g_more_takes[k];
    g_policy.wifi_native =
        token_find(boot_cmdline, "kurono.kld.wifi=native") != nullptr;
    g_policy.net_ok =
        token_find(boot_cmdline, "kurono.kld.net=0") == nullptr;
    g_imgtest = token_find(boot_cmdline, "kurono.kld.imgtest=1") != nullptr;
    if (token_find(boot_cmdline, "kurono.kld.disk=0")) g_disk_mode = DISK_OFF;
    else if (token_find(boot_cmdline, "kurono.kld.disk=only")) g_disk_mode = DISK_ONLY;
    g_aliastest = token_find(boot_cmdline, "kurono.kld.aliastest=1") != nullptr;
    g_restoretest = token_find(boot_cmdline, "kurono.kld.restoretest=1") != nullptr;
    g_bartest = token_find(boot_cmdline, "kurono.kld.bartest=1") != nullptr;
    g_failsetup = token_find(boot_cmdline, "kurono.kld.failsetup=1") != nullptr;
    g_gtbroker = token_find(boot_cmdline, "kurono.kld.gtbroker=1") != nullptr;
    g_d44dump = token_find(boot_cmdline, "kurono.kld.d44dump=1") != nullptr;
    ParseModelRigs(boot_cmdline);
    g_replug = token_find(boot_cmdline, "kurono.kld.replug=1") != nullptr;
    g_hid = token_find(boot_cmdline, "kurono.kld.hid=1") != nullptr;
    KldBroker::SetTlbSkipTest(token_find(boot_cmdline, "kurono.kld.tlbskip=1") != nullptr);
    g_legacy_vga_forced =
        token_find(boot_cmdline, "kurono.kld.display.legacyvga=1") != nullptr;
    KldBroker::SetLegacyVgaForced(g_legacy_vga_forced);

    apply_standdown();
}

bool BootInitTest(const char* family)
{
    // hwsim is a platform family with no pci device, so RunnerEntry starts its container directly.
    // hwsimsvc is the same container in service form with two simulated radios and the wifi_ctl
    // picker. the picker must see a KLD radio before WiFi::Init, so hand-off is set at cmdline time.
    if (streq(family, "hwsim") || streq(family, "hwsimsvc")) {
        for (int k = 0; k < (int)sizeof(g_test_family) - 1 && family[k]; k++)
            g_test_family[k] = family[k];
        g_test_family[(int)sizeof(g_test_family) - 1] = 0;
        BootInit("kurono.kld=auto");
        if (streq(family, "hwsimsvc"))
            WiFi::SetKldOwned(true);
        return true;
    }
    // the QEMU device id each family's driver binds on the rigs. only families
    // with an embedded container and a QEMU model are listed.
    const char* id = nullptr;
    if (streq(family, "e1000e"))       id = "8086:10d3";
    else if (streq(family, "rtl8139")) id = "10ec:8139";
    else if (streq(family, "e1000"))   id = "8086:100e";
    else if (streq(family, "igb"))     id = "8086:10c9";
    // r8169 model identity (10ec:8168) and its id table entry.
    else if (streq(family, "r8169"))   id = "10ec:8168";
    // igc model identity (8086:15f3 i225-v) and id table entry.
    else if (streq(family, "igc"))     id = "8086:15f3";
    // tg3 model identity (14e4:167b BCM5755) and the id table entry.
    else if (streq(family, "tg3"))     id = "14e4:167b";
    // atlantic model identity (1d6a:0001 AQC107 rev b0).
    else if (streq(family, "atlantic")) id = "1d6a:0001";
    // alx model identity (1969:1091 ar8161).
    else if (streq(family, "alx"))      id = "1969:1091";
    // QEMU's -device pcnet is the AMD 79c970 PCnet-PCI II (1022:2000).
    else if (streq(family, "pcnet32")) id = "1022:2000";
    // QEMU's -device ne2k_pci is the RTL8029 clone (10ec:8029).
    else if (streq(family, "ne2k_pci")) id = "10ec:8029";
    // QEMU's -device vmxnet3 (15ad:07b0).
    else if (streq(family, "vmxnet3")) id = "15ad:07b0";
    // QEMU's virtio-net-pci is the transitional 1af4:1000 (modern mode when the
    // kernel asks for it; virtio_pci's internal id is the subsystem 0x0001).
    else if (streq(family, "virtio_net")) id = "1af4:1000";
    // QEMU's virtio-blk-pci with disable-legacy=on (modern) presents the modern
    // pci id 1af4:1042 (verified against `info pci`); the block device is class
    // 01 (storage), which the policy only hands to a family on an explicit
    // take, so the take must carry the concrete id.
    else if (streq(family, "virtio_blk")) id = "1af4:1042";
    // QEMU's qemu-xhci: 1b36:000d, PCI class 0c:03:30. the driver's own id
    // table matches the class, so the family claims any xhci controller.
    else if (streq(family, "usbxhci")) id = "1b36:000d";
    // usb mass storage boots the SAME xhci controller (it owns the hcd and
    // binds usb-storage beneath it), so it takes the same id. two families
    // therefore declare the identical class row; the test pins its own family
    // by name below so kldtest=usbxhci still gets the usbxhci container when
    // both are embedded.
    else if (streq(family, "usb_storage")) id = "1b36:000d";
    // usb-net hangs its device off the same QEMU xhci controller: the family
    // owns the controller and binds rndis_host beneath it.
    else if (streq(family, "usbnet")) id = "1b36:000d";
    // QEMU's -device ich9-ahci is the ICH9 SATA AHCI controller (8086:2922).
    else if (streq(family, "ahci")) id = "8086:2922";
    // QEMU's intel-hda is the ich6 controller (PCI_DEVICE_ID_INTEL_HDA_ICH6).
    else if (streq(family, "sndhda"))  id = "8086:2668";
    // QEMU's virtio-gpu-pci with disable-legacy=on (modern) presents the modern
    // pci id 1af4:1050 (verified against `info pci`); the transitional id
    // 1af4:1010 is the same device without disable-legacy=on. The take carries
    // the concrete id so the family cannot claim virtio-net/blk.
    else if (streq(family, "virtio_gpu")) id = "1af4:1050";
    // usb audio claims the SAME qemu-xhci controller as usbxhci/usb_storage (the
    // class driver's usb_interface sits beneath the hcd). kldtest=sndusb pins
    // its own family by name above, so it gets the sndusb container.
    else if (streq(family, "sndusb")) id = "1b36:000d";
    // usb-serial binds an FTDI usb_interface beneath the SAME qemu-xhci
    // controller; like sndusb it takes the controller and the test pins its
    // own family by name.
    else if (streq(family, "usbserial")) id = "1b36:000d";
    if (!id)
        return false;
    // a test names its family: remember it so RunnerEntry hands the device to
    // THAT family even when another embedded family declares the same id (the
    // usbxhci/usb_storage xhci class row). test-only; kurono.kld=auto without
    // kldtest leaves this empty and keeps the first-match order.
    for (int k = 0; k < (int)sizeof(g_test_family) - 1 && family[k]; k++)
        g_test_family[k] = family[k];
    g_test_family[(int)sizeof(g_test_family) - 1] = 0;
    static char buf[48];
    const char* pre = "kurono.kld.take=";
    int i = 0;
    while (pre[i]) { buf[i] = pre[i]; i++; }
    for (int j = 0; id[j] && i < (int)sizeof(buf) - 1; j++) buf[i++] = id[j];
    buf[i] = 0;
    BootInit(buf);
    return true;
}

bool BootInitDefault(const char* boot_cmdline)
{
    // only worth anything with a table and a wi-fi card.
    if (!table_present())
        return false;
    parse_skip(boot_cmdline);
    // any explicit kurono.kld=<x> means the boot chose for itself
    for (const char* p = boot_cmdline; p && *p; p++) {
        const char* a = p;
        const char* b = "kurono.kld=";
        while (*b && *a == *b) { a++; b++; }
        if (!*b) return false;
    }
    if (token_find(boot_cmdline, "kurono.kld.auto=hwsim-nofw")) {
        g_auto_hwsim = 2;
        KldBroker::SetTestWifiCard(true);
        SerialLogger::Log("[kld-auto] test card: hwsim, simulated missing firmware\r\n");
    } else if (token_find(boot_cmdline, "kurono.kld.auto=hwsim")) {
        g_auto_hwsim = 1;
        KldBroker::SetTestWifiCard(true);
        SerialLogger::Log("[kld-auto] test card: hwsim\r\n");
    } else {
        g_auto_hwsim = 0;
    }
    g_hwsim_arp = token_find(boot_cmdline, "kurono.kld.hwsim.arp=1") != nullptr;
    int n = KldBroker::ScanDeviceCount();
    bool card = false;
    for (int i = 0; i < n && !card; i++) {
        uint32_t bdf, v, d, sv, sd, cc;
        if (KldBroker::ScanDeviceAt(i, &bdf, &v, &d, &sv, &sd, &cc))
            card = dev_kind(cc) == DEV_WIFI;
    }
    if (!card)
        return false;
    g_policy.wifi_only = true;
    g_policy.wifi_native =
        token_find(boot_cmdline, "kurono.kld.wifi=native") != nullptr;
    g_policy.net_ok = !token_find(boot_cmdline, "kurono.kld.net=0");
    if (token_find(boot_cmdline, "kurono.kld.disk=0")) g_disk_mode = DISK_OFF;
    else if (token_find(boot_cmdline, "kurono.kld.disk=only")) g_disk_mode = DISK_ONLY;
    KldSupervisor::BootInit(boot_cmdline);
    if (!token_find(boot_cmdline, "kurono.kld.sup=0"))
        KldSupervisor::SetEnabled(true);
    apply_standdown();
    return !g_policy.wifi_native;
}

void CancelForSafeBoot()
{
    KldNet::SetWanted(false);
    KldNet::SetStandby(false);
    WiFi::SetKldOwned(false);
    g_native_wired_deferred = false;
    g_native_wifi_deferred = false;
    g_wifi_bridge = false;
    g_policy.wifi_only = false;
    g_policy.wifi_native = false;
    g_auto_hwsim = 0;
    SerialLogger::Log("[kld-auto] safe boot: cancelled the pending KLD start\r\n");
}

void SetBtKillTest(bool on) { g_bt_killtest = on; }
uint32_t BtKillLaunchSeq() { return __atomic_load_n(&g_bt_launch_seq, __ATOMIC_ACQUIRE); }
uint32_t BtKillExitSeq() { return __atomic_load_n(&g_bt_exit_seq, __ATOMIC_ACQUIRE); }
uint32_t BtKillPid() { return __atomic_load_n(&g_bt_test_pid, __ATOMIC_ACQUIRE); }
uint64_t BtKillAs() { return __atomic_load_n(&g_bt_test_as, __ATOMIC_ACQUIRE); }
void BtKillGo() { __atomic_store_n(&g_bt_go, true, __ATOMIC_RELEASE); }
bool BtKillRequest() {
    uint32_t pid = BtKillPid();
    if (!pid) return false;
    return Scheduler::KillProcessGroupAsync(pid, nullptr, false);
}

void SetPowerWanted(bool touchpad, bool battery)
{
    g_touchpad_want = touchpad;
    g_battery_want = battery;
}

void SetI2chidServe(bool on, int deaf) { g_i2chid_serve = on; g_i2chid_deaf = deaf; }   // the swap test rig

void SetTouchpadFlag(bool on) { g_pad_flag = on ? 1 : 0; }

// kurono.kld.latetest=stop|crash|once|exit|fail|park: the simulated radio stands in for a late
// graphics driver. stop stops it for good, crash (kurono.faultinject=kld:hwsim:segv-always) says
// giving up, once (segv) refuses restart, exit (exit0) tells, fail fails load, park stops.
static void late_test()
{
    Scheduler::SleepMs(12000);
    const char* fam = g_latetest == 3 ? "nouveau" : "hwsim";   // once stands in for the card that may not restart
    const bool started = StartLate(fam, NO_PIN);
    int up = 0, runs = 0; bool was = false;
    auto look = [&](int ms, bool until_gone, bool until_up) {
        for (int i = 0; i < ms / 20; i++) {
            const bool now = KldSupervisor::Running(fam);
            if (now && !was) runs++;
            was = now; up += now;
            if (until_gone && !now && LateGaveUp(fam)) return;
            if (until_up && up > 50) return;
            Scheduler::SleepMs(20);
        }
    };
    const int wait_ms = g_latetest >= 4 ? 30000 : 60000;
    look(wait_ms, g_latetest != 1, g_latetest == 1);
    if (g_latetest == 1) { StopLate(fam); look(12000, true, false); }
    if (g_latetest == 6) { StopLate(fam); Scheduler::SleepMs(1500); }   // parked, then stopped for good
    const bool told = LateGaveUp(fam);
    const int before = runs;
    look(8000, false, false);
    const bool ok = started && (g_latetest == 5 || before) && told && !was && runs == before && (g_latetest != 3 || runs == 1);
    SerialLogger::Log(ok ? "[latetest] PASS" : "[latetest] FAIL");
    SerialLogger::Log(started ? " started" : " refused");
    SerialLogger::Log(" runs="); SerialLogger::LogDec(runs);
    SerialLogger::Log(told ? " told" : " never told");
    SerialLogger::Log(was ? " still running\r\n" : " gone\r\n");
    sleep_forever();
}
void LateTest(int kind)
{
    g_latetest = kind;
    Scheduler::SpawnKernelProcess("kld-latetest", late_test, PRIO_NORMAL, 64, 256);
}

bool TryAgain(const char* name)
{
    if (!name || !name[0]) return false;
    for (int i = 0; i < g_job_count; i++) {
        if (!g_jobs[i].used) continue;
        const char* fam = g_jobs[i].fam->name;
        const char* t = trial_for(fam);
        const bool pad = streq(name, "touchpad") && streq(fam, "i2chid");
        if (!pad && !streq(name, fam) && !(t && streq(name, t))) continue;
        if (pad && g_pad_refused) { g_pad_refused = false; return true; }   // want_now sees it
        if (KldSupervisor::Parked(fam)) return KldSupervisor::RequestReload(fam) == 0;
    }
    return false;
}

bool StartFamily(const char* name)
{
    const EmbedFamily* ef = embed_by_name(name);
    if (!ef || !image_available(name) || family_job_started(name) || g_job_count >= MAX_JOBS)
        return false;
    if (g_lose_pad_job && streq(name, "i2chid")) { g_lose_pad_job = false; return true; }
    // three tries, then off with a notification
    KldSupervisor::SetEnabled(true);
    if (job_add(ef, NO_PIN, false, true) < 0) return false;
    Scheduler::SpawnKernelProcess("kld-auto-run", job_entry, PRIO_NORMAL, 64, 64 * 1024);
    return true;
}

void RecheckStandDown()
{
    // BootInit runs before the disk drivers: a container that is only a pack
    // file on the KURONO partition was not visible to it. the disk is open now
    // and Network::Init has not run, so look again; stand-down can only be
    // added here, never undone.
    if (!table_present() || g_disk_mode == DISK_OFF) return;
    bool w = g_native_wired_deferred, f = g_native_wifi_deferred;
    apply_standdown();
    if (g_native_wired_deferred != w || g_native_wifi_deferred != f)
        SerialLogger::Log("[kld-auto] stand-down re-evaluated after the KURONO partition opened (pack file found)\r\n");
}

bool MatchDevice(uint32_t vendor, uint32_t device, uint32_t subvendor,
                 uint32_t subdevice, uint32_t class_code,
                 const char** family_out, bool* needs_table_page_out)
{
    if (family_out) *family_out = nullptr;
    if (needs_table_page_out) *needs_table_page_out = false;
    if (!table_present())
        return false;
    const MatchFamily* fams = families();
    const MatchId* tab = ids();
    unsigned nids = ids_count();
    for (unsigned f = 0; f < family_count(); f++) {
        const MatchFamily& fam = fams[f];
        uint32_t first = fam.first_id;
        uint32_t stop = first + fam.id_count;
        if (first > nids) continue;
        if (stop > nids) stop = nids;
        for (uint32_t i = first; i < stop; i++) {
            if (!id_matches(tab[i], vendor, device, subvendor,
                            subdevice, class_code))
                continue;
            if (family_out) *family_out = fam.name;
            if (needs_table_page_out)
                *needs_table_page_out = (fam.flags & FAMILY_NEEDS_MSIX_TABLE_PAGE) != 0;
            return true;
        }
    }
    return false;
}

bool FamilyMatchDeviceByName(const char* family, uint32_t vendor,
                             uint32_t device, uint32_t subvendor,
                             uint32_t subdevice, uint32_t class_code,
                             bool* needs_table_page_out)
{
    if (needs_table_page_out) *needs_table_page_out = false;
    const MatchFamily* fam = family_by_name(family);
    if (!fam)
        return false;
    const MatchId* tab = ids();
    unsigned nids = ids_count();
    uint32_t first = fam->first_id;
    uint32_t stop = first + fam->id_count;
    if (first > nids) return false;
    if (stop > nids) stop = nids;
    for (uint32_t i = first; i < stop; i++) {
        if (!id_matches(tab[i], vendor, device, subvendor,
                        subdevice, class_code))
            continue;
        if (needs_table_page_out)
            *needs_table_page_out = (fam->flags & FAMILY_NEEDS_MSIX_TABLE_PAGE) != 0;
        return true;
    }
    return false;
}

void MsixPolicySelfCheck()
{
    // the same broker decision op_pci_find applies: the CALLER's family must
    // have the device in its own table and declare the flag.
    bool t1 = KldBroker::MsixTableFlagForGrant("iwlwifi", 0x8086, 0x272b,
                                               0xFFFF, 0xFFFF, 0x028000);
    SerialLogger::Log("[kld-auto-check] flagged family + matching id -> table page allowed: ");
    SerialLogger::Log(t1 ? "PASS\r\n" : "FAIL\r\n");

    bool t2 = !KldBroker::MsixTableFlagForGrant("e1000e", 0x8086, 0x10d3,
                                                0xFFFF, 0xFFFF, 0x020000);
    SerialLogger::Log("[kld-auto-check] unflagged family -> table page refused: ");
    SerialLogger::Log(t2 ? "PASS\r\n" : "FAIL\r\n");

    bool t3 = !KldBroker::MsixTableFlagForGrant("iwlwifi", 0x8086, 0x10d3,
                                                0xFFFF, 0xFFFF, 0x020000);
    SerialLogger::Log("[kld-auto-check] flagged family + foreign id -> table page refused: ");
    SerialLogger::Log(t3 ? "PASS\r\n" : "FAIL\r\n");

    bool t4 = !KldBroker::MsixTableFlagForGrant("e1000e", 0x8086, 0x272b,
                                                0xFFFF, 0xFFFF, 0x028000);
    SerialLogger::Log("[kld-auto-check] unflagged caller asks for the flagged family's device -> refused: ");
    SerialLogger::Log(t4 ? "PASS\r\n" : "FAIL\r\n");

    SerialLogger::Log("[kld-auto-check] empty table -> refused: ");
    SetTableAbsentForTest(true);
    bool t5 = !KldBroker::MsixTableFlagForGrant("iwlwifi", 0x8086, 0x272b,
                                                0xFFFF, 0xFFFF, 0x028000);
    SetTableAbsentForTest(false);
    SerialLogger::Log(t5 ? "PASS\r\n" : "FAIL\r\n");

    SerialLogger::Log("[kld-auto-check] ");
    SerialLogger::LogDec((t1 ? 1 : 0) + (t2 ? 1 : 0) + (t3 ? 1 : 0) +
                         (t4 ? 1 : 0) + (t5 ? 1 : 0));
    SerialLogger::Log("/5 PASS\r\n");
}

namespace {

struct FakeId {
    uint32_t vendor;
    uint32_t device;
    const char* family;
};

const FakeId* g_fake_ids;
int g_fake_count;

bool fake_match(const DevView& d, const char** family, bool* need)
{
    if (need) *need = false;
    for (int i = 0; i < g_fake_count; i++) {
        if (g_fake_ids[i].vendor == d.vendor && g_fake_ids[i].device == d.device) {
            if (family) *family = g_fake_ids[i].family;
            return true;
        }
    }
    return false;
}

// the two families this kernel can launch; the synthetic mt7921e is a family
// that is in the table but not embedded here.
bool fake_embedded(const char* family)
{
    return streq(family, "e1000e") || streq(family, "iwlwifi");
}

void report_case(const char* what, bool ok, int* pass)
{
    if (ok) (*pass)++;
    SerialLogger::Log("[kld-auto-check] policy ");
    SerialLogger::Log(what);
    SerialLogger::Log(": ");
    SerialLogger::Log(ok ? "PASS\r\n" : "FAIL\r\n");
}

Decision decide_fake(const DevView& d, const Policy& p, const FakeId* ids, int nids)
{
    g_fake_ids = ids;
    g_fake_count = nids;
    return decide_device(d, p, fake_match, fake_embedded);
}

StandDown standdown_fake(const DevView* devs, int n, const Policy& p,
                         const FakeId* ids, int nids)
{
    g_fake_ids = ids;
    g_fake_count = nids;
    return evaluate_devices(devs, n, p, fake_match, fake_embedded);
}

}  // namespace

void PolicySelfCheck()
{
    Policy p = {};
    p.net_ok = true;
    int pass = 0;

    // a machine with a native igc and a BE200: igc stays native, the BE200 is
    // matched by iwlwifi, so wifi stands down and wired does not.
    {
        const DevView devs[] = {
            { 0x8086, 0x272B, 0xFFFF, 0xFFFF, 0x028000 },   // BE200
            { 0x8086, 0x125C, 0xFFFF, 0xFFFF, 0x020000 },   // native igc
        };
        const FakeId ids[] = { { 0x8086, 0x272B, "iwlwifi" } };
        StandDown s = standdown_fake(devs, 2, p, ids, 1);
        Decision be = decide_fake(devs[0], p, ids, 1);
        Decision ig = decide_fake(devs[1], p, ids, 1);
        bool ok = !s.wired && s.wifi &&
                  be.verdict == VERDICT_START && streq(be.family, "iwlwifi") &&
                  ig.verdict == VERDICT_NATIVE;
        report_case("{igc + BE200} -> wired kept, wifi deferred, iwlwifi chosen",
                    ok, &pass);
    }

    // an e1000e id is one the native wired driver binds: native keeps it and
    // nothing is deferred or started.
    {
        const DevView devs[] = {
            { 0x8086, 0x10D3, 0xFFFF, 0xFFFF, 0x020000 },
        };
        const FakeId ids[] = { { 0x8086, 0x10D3, "e1000e" } };
        StandDown s = standdown_fake(devs, 1, p, ids, 1);
        Decision d = decide_fake(devs[0], p, ids, 1);
        bool ok = !s.wired && !s.wifi && d.verdict == VERDICT_NATIVE;
        report_case("{e1000e} -> native keeps it, nothing started", ok, &pass);
    }

    // same device with take: the native rule is overridden, wired stands down
    // and e1000e is chosen.
    {
        const DevView devs[] = {
            { 0x8086, 0x10D3, 0xFFFF, 0xFFFF, 0x020000 },
        };
        const FakeId ids[] = { { 0x8086, 0x10D3, "e1000e" } };
        Policy pt = p;
        pt.take_valid = true;
        pt.take_vendor = 0x8086;
        pt.take_device = 0x10D3;
        StandDown s = standdown_fake(devs, 1, pt, ids, 1);
        Decision d = decide_fake(devs[0], pt, ids, 1);
        bool ok = s.wired && !s.wifi &&
                  d.verdict == VERDICT_TAKE && streq(d.family, "e1000e");
        report_case("{e1000e + take} -> wired deferred, e1000e chosen", ok, &pass);
    }

    // a NIC with no native id and no kld id: no driver, nothing stands down.
    //
    {
        const DevView devs[] = {
            { 0x10EC, 0x8168, 0xFFFF, 0xFFFF, 0x020000 },
        };
        StandDown s = standdown_fake(devs, 1, p, nullptr, 0);
        Decision d = decide_fake(devs[0], p, nullptr, 0);
        bool ok = !s.wired && !s.wifi && d.verdict == VERDICT_NO_DRIVER;
        report_case("{unknown NIC 10ec:8168} -> no driver, nothing deferred",
                    ok, &pass);
    }

    // a matched family that is not embedded in this kernel: the device is not
    // started, so wifi must NOT stand down and the native fallback keeps it.
    //
    {
        const DevView devs[] = {
            { 0x14C3, 0x7961, 0xFFFF, 0xFFFF, 0x028000 },
        };
        const FakeId ids[] = { { 0x14C3, 0x7961, "mt7921e" } };
        StandDown s = standdown_fake(devs, 1, p, ids, 1);
        Decision d = decide_fake(devs[0], p, ids, 1);
        bool ok = !s.wired && !s.wifi && d.verdict == VERDICT_NOT_EMBEDDED &&
                  streq(d.family, "mt7921e");
        report_case("{mt7921} -> (not embedded), wifi not deferred", ok, &pass);
    }

    SerialLogger::Log("[kld-auto-check] policy ");
    SerialLogger::LogDec((uint32_t)pass);
    SerialLogger::Log("/5 PASS\r\n");
}

void MsixCheckEntry()
{
    Scheduler::SleepMs(3000);
    MsixPolicySelfCheck();
    PolicySelfCheck();
    sleep_forever();
}

bool UsbKldOwned() { return g_usb_kld_owned; }

bool TestUsbOwned()
{
    if (!g_test_family[0])
        return false;
    return streq(g_test_family, "usbnet") || streq(g_test_family, "usbxhci") ||
           streq(g_test_family, "usb_storage") || streq(g_test_family, "sndusb") ||
           streq(g_test_family, "usbserial") || streq(g_test_family, "uvc");
}

bool StorageKldOwned() { return g_storage_kld_owned; }

bool TestNeedsDiskRunner(const char* family)
{
    // the two families whose boot test publishes a gendisk through the block
    // class bridge (lx_disk.c). any other family has no disk to read.
    return streq(family, "virtio_blk") || streq(family, "usb_storage") ||
           streq(family, "ahci");
}

bool TestNeedsInputRunner(const char* family)
{
    // only usbxhci hosts a usbhid, so only its boot test injects a key report
    // and has a key edge to find in InputManager.
    return streq(family, "usbxhci");
}

bool ReplugTest() { return g_replug; }
void SetReplugTest(bool on) { g_replug = on; }

// kurono.kld.hid=tablet makes the usbxhci boot test inject an absolute pointer
// sample instead of a keyboard report. The flag is read from the real kernel command
// line at the kldtest site, because the synthetic command line of BootInitTest drops
// it. Off by default, so the normal input path does not change.
bool InputTablet() { return g_input_tablet; }
void SetInputTablet(bool on) { g_input_tablet = on; }

bool TestNeedsNetRunner(const char* family)
{
    // kurono.kldtest=<family> starts the nic runner only for a family that
    // attaches eth0 through the net class bridge. a usb/display family has its
    // own marker (the container prints it) and would otherwise wait 60s for an
    // eth0 that is never coming.
    return streq(family, "e1000e") || streq(family, "rtl8139") ||
           streq(family, "e1000")  || streq(family, "igb") ||
           streq(family, "pcnet32") || streq(family, "ne2k_pci") ||
           streq(family, "vmxnet3") || streq(family, "virtio_net") ||
           streq(family, "usbnet");
}

bool TestNeedsAudioRunner(const char* family)
{
    // the sound families have no eth0, so their proof is the PCM stream the container
    // drives. kldtest_runner_entry polls the container's result file instead of fetching
    // over the nic.
    return streq(family, "sndhda") || streq(family, "sof") || streq(family, "sndusb");
}

bool TestNeedsResultRunner(const char* family)
{
    // families whose boot check is a verdict file in /system/tmp/<family>.result rather
    // than an eth0 fetch: nic families fall through to the curl path. hwsim and
    // hwsimsvc use it too.
    return TestNeedsAudioRunner(family) || streq(family, "usbserial") ||
           streq(family, "virtio_gpu") || streq(family, "hwsim") ||
           streq(family, "hwsimsvc") || streq(family, "r8169") ||
           streq(family, "igc") ||
           (streq(family, "usbnet") && KldModel::UsbModel()[0]);
}

bool ImageReady(const char* family)
{
    return embed_by_name(family) && image_available(family);
}

bool StartLate(const char* family, uint32_t bdf)
{
    const EmbedFamily* ef = embed_by_name(family);
    if (!ef) return false;
    uint64_t f; g_job_lock.LockIrqSave(&f);
    bool seen = false;
    for (int i = 0; i < g_job_count && !seen; i++)
        if (g_jobs[i].used && streq(g_jobs[i].fam->name, family)) seen = true;
    const bool room = !seen && g_job_count < MAX_JOBS;
    g_job_lock.UnlockIrqRestore(f);
    if (!room) return false;
    if (job_add(ef, bdf, true, true) < 0) return false;
    Scheduler::SpawnKernelProcess("kld-auto-run", job_entry, PRIO_NORMAL, 64, 64 * 1024);
    return true;
}

void StopLate(const char* family)
{
    uint64_t f; g_job_lock.LockIrqSave(&f);
    uint32_t pid = 0;
    for (int i = 0; i < g_job_count; i++) {
        if (!g_jobs[i].used || !g_jobs[i].late || !streq(g_jobs[i].fam->name, family)) continue;
        g_jobs[i].stop = true;
        if (g_jobs[i].pid) pid = g_jobs[i].pid;
    }
    g_job_lock.UnlockIrqRestore(f);
    if (pid) Scheduler::KillProcessGroupAsync(pid, nullptr);
}

bool LateGaveUp(const char* family)
{
    for (int i = 0; i < g_job_count; i++)
        if (g_jobs[i].used && g_jobs[i].late && streq(g_jobs[i].fam->name, family)) return g_jobs[i].gave_up;
    return false;
}

void RunnerEntry()
{
    Scheduler::SleepMs(3500);
    if (!table_present()) {
        SerialLogger::Log("[kld-auto] no match table embedded; nothing to do\r\n");
        sleep_forever();
    }

    // a platform family (hwsim: the simulated radio) owns no pci device, so
    // there is nothing to match in the scan below. start its one job directly
    // and let it run; the kldtest result-file runner reads its verdict. this
    // is the only path a no-device family takes.
    if (g_test_family[0] && (streq(g_test_family, "hwsim") ||
                             streq(g_test_family, "hwsimsvc"))) {
        if (is_skipped("hwsim")) {
            SerialLogger::Log("[kld-auto] hwsim skipped by kurono.kld.skip\r\n");
            sleep_forever();
        }
        const EmbedFamily* ef = embed_by_name("hwsim");
        if (!ef || !image_available("hwsim")) {
            SerialLogger::Log("[kld-auto] hwsim: no image, KLDSIM.ELF is not on the KURONO partition\r\n");
            sleep_forever();
        }
        if (job_add(ef, 0xffffffffu, false, true) < 0) {   // no device
            SerialLogger::Log("[kld-auto] hwsim: job table full\r\n");
            sleep_forever();
        }
        Scheduler::SpawnKernelProcess("kld-auto-run", job_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
        SerialLogger::Log("[kld-auto] hwsim started (platform family, no pci device)\r\n");
        sleep_forever();
    }

    KldNvidia::Prepare();   // no-op without kurono.kld.nvidia=1
    int n = KldBroker::ScanDeviceCount();
    SerialLogger::Log("[kld-auto] pci devices=");
    SerialLogger::LogDec(n);
    SerialLogger::Log(" (broker scan table) take=");
    SerialLogger::Log(g_policy.take_valid ? "1 " : "0 ");
    log_hex4(g_policy.take_vendor);
    SerialLogger::Log(":");
    log_hex4(g_policy.take_device);
    SerialLogger::Log("\r\n");

    for (int i = 0; i < n; i++) {
        uint32_t bdf;
        DevView d;
        if (!KldBroker::ScanDeviceAt(i, &bdf, &d.vendor, &d.device,
                                     &d.subvendor, &d.subdevice, &d.class_code))
            continue;
        d.bdf = bdf;
        if (g_policy.wifi_only && dev_kind(d.class_code) != DEV_WIFI)
            continue;

        SerialLogger::Log("[kld-auto] ");
        log_hex4(d.vendor);
        SerialLogger::Log(":");
        log_hex4(d.device);
        SerialLogger::Log(" at ");
        log_bdf(bdf);
        SerialLogger::Log(" -> ");

        Decision dec = decide_device(d, g_policy, real_match, real_embedded);
        // a kldtest that named a family pins it: the usbxhci/usb_storage
        // families share QEMU's xhci class row, and first-match order would
        // otherwise give whichever manifest sorts first. only when the named
        // family's OWN table matches this device and it is embedded.
        if (g_test_family[0] && dec.verdict != VERDICT_NATIVE &&
            dec.verdict != VERDICT_NO_DRIVER) {
            const char* want = g_test_family;
            bool need = false;
            if (FamilyMatchDeviceByName(want, d.vendor, d.device, d.subvendor,
                                        d.subdevice, d.class_code, &need) &&
                real_embedded(want)) {
                dec.family = want;
                dec.verdict = VERDICT_TAKE;
            }
        }
        switch (dec.verdict) {
        case VERDICT_NATIVE:
            SerialLogger::Log("(native driver keeps it)\r\n");
            break;
        case VERDICT_NO_DRIVER:
            SerialLogger::Log("(no driver)\r\n");
            break;
        case VERDICT_NOT_EMBEDDED:
            SerialLogger::Log(dec.family);
            SerialLogger::Log(" (not embedded)\r\n");
            break;
        case VERDICT_TAKE:
        case VERDICT_START: {
            SerialLogger::Log(dec.family);
            if (is_skipped(dec.family)) {
                SerialLogger::Log(" (skipped by kurono.kld.skip)\r\n");
                break;
            }
            if (family_job_started(dec.family)) {
                // one container per family drives exactly its pinned device;
                // the native driver of this kind already stood down (per kind),
                // so this device stays without a driver.
                SerialLogger::Log(" (family already started for another device: left unclaimed)\r\n");
                break;
            }
            const EmbedFamily* ef = embed_by_name(dec.family);
            if (!ef) {
                SerialLogger::Log(" (not embedded)\r\n");
                break;
            }
            if (!KldIommu::Usable() && !KldModel::IsModel(dec.bdf)) {
                SerialLogger::Log(" (left off: ");
                SerialLogger::Log(KldIommu::Why());
                SerialLogger::Log(")\r\n");
                iommu_missing(dec.family);
                break;
            }
            if (g_job_count >= MAX_JOBS) {
                SerialLogger::Log(" (job table full)\r\n");
                break;
            }
            if (streq(dec.family, "nouveau") && !KldNvidia::AllowStart(dec.bdf)) {
                SerialLogger::Log(" (not started)\r\n");
                break;
            }
            if (job_add(ef, dec.bdf, false, false) < 0) {
                SerialLogger::Log(" (job table full)\r\n");
                break;
            }
            SerialLogger::Log(dec.verdict == VERDICT_TAKE
                              ? " (taken: kurono.kld.take)\r\n"
                              : " (started)\r\n");
            break;
        }
        }
    }

    if (g_job_count == 0) {
        SerialLogger::Log("[kld-auto] no container started\r\n");
        sleep_forever();
    }

    const int jobs = __atomic_load_n(&g_job_count, __ATOMIC_ACQUIRE);
    for (int i = 0; i < jobs; i++) {
        bool need = false;
        uint64_t f; g_job_lock.LockIrqSave(&f);
        if (i < g_job_count && g_jobs[i].used && !g_jobs[i].spawned) {
            g_jobs[i].spawned = true;
            need = true;
        }
        g_job_lock.UnlockIrqRestore(f);
        if (need)
            Scheduler::SpawnKernelProcess("kld-auto-run", job_entry,
                                          PRIO_NORMAL, 64, 64 * 1024);
    }
    if (KldIommu::TestMode())
        Scheduler::SpawnKernelProcess("kld-iommu-test", KldIommu::TestCheckEntry,
                                      PRIO_LOW, 64, 16 * 1024);
    SerialLogger::Log("[kld-auto] ");
    SerialLogger::LogDec(g_job_count);
    SerialLogger::Log(" container(s) starting\r\n");
    sleep_forever();
}

// is this pci function the one kurono.kld.take= hands to a container? the
// native intel display paths ask before they touch the device, so taking the
// igpu for a kld family is itself the switch that keeps them off it. only set
// under kurono.kld=auto (BootInit parses the take there).
bool TakesDevice(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t vendor, uint16_t device)
{
    uint32_t bdf = ((uint32_t)bus << 16) | ((uint32_t)dev << 8) | fn;
    if (!g_take_valid) return false;
    if (vendor == g_take_vendor && device == g_take_device &&
        (!g_take_bdf_valid || g_take_bdf == bdf))
        return true;
    for (int k = 0; k < g_more_take_n; k++) {
        const TakeSpec& t = g_more_takes[k];
        if (vendor == t.vendor && device == t.device && (!t.bdf_valid || t.bdf == bdf))
            return true;
    }
    return false;
}

// `kos hwreport` helpers, read only.
bool FamilyEmbedded(const char* family)
{
    return family && real_embedded(family);
}

const char* RunningFamilyFor(uint32_t bdf)
{
    for (int i = 0; i < g_job_count; i++)
        if (g_jobs[i].used && g_jobs[i].bdf == bdf)
            return g_jobs[i].fam->name;
    return nullptr;
}

int PadJob()
{
    uint64_t f; g_job_lock.LockIrqSave(&f);
    const Job* j = job_family("i2chid");
    const int r = !j ? 0 : j->claimed ? 2 : 1;
    g_job_lock.UnlockIrqRestore(f);
    return r;
}
bool PadWanted()
{
    const bool pad = g_pad_flag >= 0 ? g_pad_flag == 1 : UIConfig::Bool("input.touchpad_driver", true);
    return pad && g_touchpad_want && !g_pad_refused && image_available("i2chid");
}
bool PadStartAnew()
{
    // the touchpad check uses the same restart as `kos driver restart touchpad`.
    char why[64];
    return RestartFamily("i2chid", false, 5000, why, (int)sizeof(why)) == 0;
}
void LosePadJob() { g_lose_pad_job = true; }

bool StartPlatformFamily(const char* family, const char* arg) {
    const EmbedFamily* ef = embed_by_name(family);
    if (!ef || !image_available(family)) return false;
    g_platform_arg = arg;
    if (job_add(ef, 0xffffffffu, false, true) < 0) return false;
    Scheduler::SpawnKernelProcess("kld-auto-run", job_entry, PRIO_NORMAL, 64, 64 * 1024);
    return true;
}

bool FamilyIsPlatform(const char* family)
{
    return family && (streq(family, "i2chid") || streq(family, "hwsim") ||
                      streq(family, "btusb") || streq(family, "uvc"));
}

namespace {
bool family_in_table(const char* name)
{
    if (!table_present()) return false;
    const MatchFamily* f = families();
    for (unsigned i = 0; i < family_count(); i++)
        if (streq(f[i].name, name)) return true;
    return false;
}
bool find_match_device(const char* family, uint32_t* bdf, uint16_t* ven, uint16_t* dev,
                       uint32_t* class_out = nullptr, uint32_t* subv_out = nullptr,
                       uint32_t* subd_out = nullptr)
{
    int n = KldBroker::ScanDeviceCount();
    for (int i = 0; i < n; i++) {
        uint32_t b;
        uint32_t v, d, sv, sd, cc;
        if (!KldBroker::ScanDeviceAt(i, &b, &v, &d, &sv, &sd, &cc)) continue;
        bool need = false;
        if (!FamilyMatchDeviceByName(family, v, d, sv, sd, cc, &need)) continue;
        if (bdf) *bdf = b;
        if (ven) *ven = (uint16_t)v;
        if (dev) *dev = (uint16_t)d;
        if (class_out) *class_out = cc;
        if (subv_out) *subv_out = sv;
        if (subd_out) *subd_out = sd;
        return true;
    }
    return false;
}
void why_copy(char* why, int cap, const char* s)
{
    if (!why || cap <= 0) return;
    int k = 0;
    while (s && s[k] && k < cap - 1) { why[k] = s[k]; k++; }
    why[k] = 0;
}
}  // namespace

int FamilyCount()
{
    int n = 0;
    for (int i = 0; i < EMBED_COUNT; i++) n++;
    if (table_present()) {
        const MatchFamily* f = families();
        for (unsigned i = 0; i < family_count(); i++)
            if (!embed_by_name(f[i].name)) n++;
    }
    return n;
}

const char* FamilyNameAt(int idx)
{
    if (idx < 0) return nullptr;
    if (idx < EMBED_COUNT) return kEmbed[idx].name;
    idx -= EMBED_COUNT;
    if (table_present()) {
        const MatchFamily* f = families();
        for (unsigned i = 0; i < family_count(); i++)
            if (!embed_by_name(f[i].name)) {
                if (idx == 0) return f[i].name;
                idx--;
            }
    }
    return nullptr;
}

bool FamilyStatusByName(const char* family, FamilyStatus* out)
{
    if (!family || !out) return false;
    const EmbedFamily* ef = embed_by_name(family);
    if (!ef && !family_in_table(family)) return false;
    for (unsigned k = 0; k < sizeof(*out); k++) ((uint8_t*)out)[k] = 0;
    out->family = family;
    out->in_table = family_in_table(family);
    out->platform = FamilyIsPlatform(family);
    out->has_image = image_available(family);

    bool has_job = false, claimed = false;
    uint32_t jbdf = NO_PIN, jstarts = 0, jpid = 0;
    uint64_t jsince = 0;
    bool jgave = false, joff = false, jstopped = false;
    char jreason[128]; jreason[0] = 0;
    {
        uint64_t f; g_job_lock.LockIrqSave(&f);
        const Job* j = job_family(family);
        if (j) {
            has_job = true;
            claimed = j->claimed;
            jbdf = j->bdf;
            jstarts = j->starts;
            jsince = j->since_ms;
            jpid = j->pid;
            jgave = j->gave_up;
            joff = j->off;
            jstopped = j->stopped;
            int n = 0; while (n < 127 && j->reason[n]) { jreason[n] = j->reason[n]; n++; }
            jreason[n] = 0;
        }
        g_job_lock.UnlockIrqRestore(f);
    }
    out->has_job = has_job;
    out->claimed = claimed;

    KldSupervisor::FamilyInfo si;
    const bool sup = KldSupervisor::Info(family, &si);
    bool has_dev = false;
    uint32_t mbdf = 0; uint16_t mv = 0, md = 0;
    uint32_t mcc = 0, msv = 0xffffffffu, msd = 0xffffffffu;
    bool matched = false;
    if (has_job && jbdf != NO_PIN && jbdf != 0xffffffffu) {
        has_dev = true;
        matched = true;
        mbdf = jbdf;
        int n = KldBroker::ScanDeviceCount();
        for (int i = 0; i < n; i++) {
            uint32_t b; uint32_t v, d, sv, sd, cc;
            if (KldBroker::ScanDeviceAt(i, &b, &v, &d, &sv, &sd, &cc) && b == jbdf) {
                mv = (uint16_t)v; md = (uint16_t)d; mcc = cc; msv = sv; msd = sd; break;
            }
        }
    } else if (!out->platform && find_match_device(family, &mbdf, &mv, &md, &mcc, &msv, &msd)) {
        has_dev = true;
        matched = true;
    }
    if (matched && !has_job) {
        DevView dv; dv.vendor = mv; dv.device = md; dv.subvendor = msv; dv.subdevice = msd; dv.class_code = mcc; dv.bdf = mbdf;
        if (!real_embedded(family)) out->native_owned = false;
        else {
            Decision dec = decide_device(dv, g_policy, real_match, real_embedded);
            out->native_owned = (dec.verdict == VERDICT_NATIVE);
        }
    }
    out->has_device = has_dev;
    out->bdf = has_dev ? mbdf : 0xffffffffu;
    out->vendor = mv;
    out->device = md;

    // supervisor state wins where it is known; job state fills the rest.
    bool running = sup ? si.running : (jpid != 0);
    bool hanging = sup ? si.hanging : false;
    bool gave_up = (sup && si.gave_up) || jgave;
    bool off = (sup && si.off) || joff;
    bool stopped = (sup && si.stopped) || jstopped;
    uint32_t starts = sup && si.starts > jstarts ? si.starts : jstarts;
    uint64_t since = sup && si.since_ms ? si.since_ms : jsince;
    const char* reason = sup && si.reason[0] ? si.reason : jreason;

    if (streq(family, "i2chid") && !running && !gave_up) {
        bool pad = g_pad_flag >= 0 ? g_pad_flag == 1 : UIConfig::Bool("input.touchpad_driver", true);
        if (!pad || !g_touchpad_want || g_pad_refused) {
            off = true;
            if (!reason[0]) reason = "off: the touchpad switch is off";
        }
    }
    if (!out->has_image && !running) {
        off = true;
        if (!reason[0]) reason = "off: no container image for this family";
    }
    if (!has_dev && !out->platform && !has_job) {
        out->no_device = true;
    }
    // a job row outside the supervisor that never got to run is "never started".
    if (!running && !hanging && !gave_up && !off && !stopped && starts == 0)
        out->never_started = true;
    if (out->no_device) out->never_started = false;
    out->running = running;
    out->hanging = hanging;
    out->gave_up = gave_up;
    out->off = off;
    out->stopped = stopped;
    out->starts = starts;
    out->since_ms = since;

    if (reason && reason[0]) why_copy(out->reason, (int)sizeof(out->reason), reason);
    else if (running) why_copy(out->reason, (int)sizeof(out->reason), "running");
    else if (hanging) why_copy(out->reason, (int)sizeof(out->reason), "hung: no heartbeat");
    else if (gave_up) why_copy(out->reason, (int)sizeof(out->reason), "gave up after repeated stops");
    else if (out->no_device) why_copy(out->reason, (int)sizeof(out->reason), "no matching device on this machine");
    else if (off) why_copy(out->reason, (int)sizeof(out->reason), "off");
    else if (out->never_started) why_copy(out->reason, (int)sizeof(out->reason), "no container was started this run");
    else if (stopped) why_copy(out->reason, (int)sizeof(out->reason), "stopped");
    else why_copy(out->reason, (int)sizeof(out->reason), "not running");
    return true;
}

int StartFamilyByName(const char* family, char* why, int cap)
{
    if (why && cap > 0) why[0] = 0;
    const EmbedFamily* ef = embed_by_name(family);
    if (!ef) { why_copy(why, cap, "no such driver family"); return -2; }
    if (!image_available(family)) { why_copy(why, cap, "no container image for this family"); return -3; }
    if (family_job_started(family)) return 0;
    if (streq(family, "i915") && !g_take_valid) {
        // start this driver only outside the render: it owns the screen and would switch it.
        const char* w = "";
        const int r = KldGpuAuto::StartNow(100000, &w);
        if (r != 0) why_copy(why, cap, w);
        return r == 0 ? 0 : -6;
    }
    if (g_job_count >= MAX_JOBS) { why_copy(why, cap, "the container job table is full"); return -7; }
    bool platform = FamilyIsPlatform(family);
    uint32_t bdf = NO_PIN;
    bool found = !platform && find_match_device(family, &bdf, nullptr, nullptr);
    if (!found && !platform) {
        why_copy(why, cap, "no matching device on this machine");
        return -4;
    }
    if (found) {
        const char* owner = RunningFamilyFor(bdf);
        if (owner && !streq(owner, family)) {
            why_copy(why, cap, "the device is held by another driver");
            return -6;
        }
        if (!KldModel::IsModel(bdf) && !KldIommu::Usable()) {
            why_copy(why, cap, KldIommu::Why());
            return -5;
        }
    }
    KldSupervisor::SetEnabled(true);
    if (job_add(ef, found ? bdf : NO_PIN, false, true) < 0) {
        why_copy(why, cap, "the container job table is full");
        return -7;
    }
    Scheduler::SpawnKernelProcess("kld-auto-run", job_entry, PRIO_NORMAL, 64, 64 * 1024);
    return 0;
}

int RestartFamily(const char* family, bool force, uint32_t wait_ms, char* why, int cap)
{
    if (why && cap > 0) why[0] = 0;
    if (!family || !family[0]) { why_copy(why, cap, "no driver name"); return -2; }
    FamilyStatus st;
    if (!FamilyStatusByName(family, &st)) { why_copy(why, cap, "no such driver"); return -2; }
    if (wait_ms == 0) wait_ms = 20000;
    KldSupervisor::FamilyInfo si;
    const bool sup = KldSupervisor::Info(family, &si);
    uint64_t t0 = Timer::GetRealMs64();

    if ((sup && (si.running || si.parked)) || st.running || st.hanging) {
        if (!KldSupervisor::Enabled() && KldSupervisor::DisabledByBoot()) {
            why_copy(why, cap, "the driver supervisor is off (kurono.kld.sup=0)");
            return -3;
        }
        uint32_t old_starts = si.known ? si.starts : st.starts;
        uint32_t old_done = KldSupervisor::ReloadCount(family);
        const bool old_gave = si.gave_up, old_off = si.off, old_stopped = si.stopped;
        int r = KldSupervisor::RequestReloadEx(family, force || st.hanging);
        if (r == -1) { why_copy(why, cap, "the driver supervisor is off (kurono.kld.sup=0)"); return -3; }
        if (r != 0) {
            // a container outside the supervisor: kill it and let its job loop load it again.
            uint64_t f; g_job_lock.LockIrqSave(&f);
            Job* j = job_family(family);
            uint32_t pid = j ? j->pid : 0;
            uint32_t old_jstarts = j ? j->starts : 0;
            if (j) {
                j->restart_req = true;
                if (force || st.hanging) j->reset_req = true;
                j->off = false; j->stopped = false;
                job_reason_locked(*j, "restarting");
            }
            g_job_lock.UnlockIrqRestore(f);
            if (!j) { why_copy(why, cap, st.reason[0] ? st.reason : "the driver cannot be restarted"); return -4; }
            (void)old_jstarts;
            if (pid) Scheduler::KillProcessGroupAsync(pid, nullptr);
            for (;;) {
                FamilyStatus cs;
                FamilyStatusByName(family, &cs);
                uint64_t f2; g_job_lock.LockIrqSave(&f2);
                Job* j2 = job_family(family);
                uint32_t now_starts = j2 ? j2->starts : 0;
                uint32_t now_pid = j2 ? j2->pid : 0;
                g_job_lock.UnlockIrqRestore(f2);
                if (now_pid && now_starts > old_jstarts) return 0;
                if (cs.off || cs.stopped || cs.gave_up) {
                    if (cs.reason[0]) why_copy(why, cap, cs.reason);
                    return -5;
                }
                if (Timer::GetRealMs64() - t0 >= wait_ms) {
                    why_copy(why, cap, cs.reason[0] ? cs.reason : "the driver did not come back in time");
                    return -6;
                }
                Scheduler::SleepMs(20);
            }
        } else {
            for (;;) {
                KldSupervisor::FamilyInfo now;
                bool k = KldSupervisor::Info(family, &now);
                FamilyStatus cs;
                FamilyStatusByName(family, &cs);
                if (k && cs.running && (now.starts > old_starts || KldSupervisor::ReloadCount(family) != old_done))
                    return 0;
                if (k && now.gave_up && !old_gave && !cs.running) {
                    why_copy(why, cap, now.reason[0] ? now.reason : "the driver stopped again");
                    return -5;
                }
                if (k && now.stopped && !old_stopped && !cs.running) {
                    why_copy(why, cap, now.reason[0] ? now.reason : "the driver stopped again");
                    return -5;
                }
                if (cs.off && !old_off && !cs.running) {
                    why_copy(why, cap, cs.reason[0] ? cs.reason : "the driver is switched off");
                    return -5;
                }
                if (Timer::GetRealMs64() - t0 >= wait_ms) {
                    why_copy(why, cap, cs.reason[0] ? cs.reason : "the driver did not come back in time");
                    return -6;
                }
                Scheduler::SleepMs(20);
            }
        }
    }
    if (st.has_job && st.claimed) {
        // a job row that never started or is held off without a supervisor slot: only a
        // family that has no row at all can be started as the boot would.
        why_copy(why, cap, st.reason[0] ? st.reason : "the driver has a job that is not running");
        return -4;
    }
    if (st.has_job && !st.claimed) {
        // a job row nobody took (the start process was lost): start that job process.
        Scheduler::SpawnKernelProcess("kld-auto-run", job_entry, PRIO_NORMAL, 64, 64 * 1024);
    } else {
        int r = StartFamilyByName(family, why, cap);
        if (r != 0) return r;
    }
    // wait for the job to be taken and its container to run.
    for (;;) {
        FamilyStatus cs;
        FamilyStatusByName(family, &cs);
        if (cs.running && cs.starts > 0) return 0;
        if (cs.reason[0] && (cs.off || cs.gave_up || cs.never_started && cs.has_job && !cs.claimed &&
                             Timer::GetRealMs64() - t0 > 5000)) {
            // job_entry names the step that stopped it (guard, iommu, image, ...).
            if (cs.off || cs.gave_up) { why_copy(why, cap, cs.reason); return -5; }
        }
        if (Timer::GetRealMs64() - t0 >= wait_ms) {
            why_copy(why, cap, cs.reason[0] ? cs.reason : "the container did not start in time");
            return -6;
        }
        Scheduler::SleepMs(20);
    }
}

}  // namespace KldAuto

// end of file.
