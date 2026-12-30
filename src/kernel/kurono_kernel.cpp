// kurono os enhanced kernel - full desktop edition
// complete bare-metal os with hybrid kernel, desktop environment and apps

#include "../hotswap/hotswap.h"
extern int g_guest_cpuid_test;   // virt/vmexit.cpp
#include "kld_touch.h"
#include "../ui/clipboard_ui.h"
#include "../ui/emoji_kernel.h"
#include "types.h"
#include "../store/store_native.h"
#include "../store/app_sandbox.h"
#include "../system/kasset.h"   // on-demand assets
#include "../system/kswap.h"   // kurono.swap.trace
#include "../hyper/hyper.h"
#include "../hyper/load.h"         // kurono.hyper=1
#include "../system/warmswitch.h"   // warm os switch: ramwin mailbox, tco wdt, jump-back
#include "multiboot.h"
#include "heap.h"
#include "time.h"
#include "tz.h"
#include "kvdso.h"
#include "memory_mgr.h"
#include "memcensus.h"   // kurono.memcensus=1 leak census
void UbTraceEnable();   // hal.cpp [ubchk]: allocates the trace table, then turns it on
#include "taskmem.h"     // kurono.taskmem=1 per-task kernel memory
#include "buddy.h"
#include "slab.h"
#include "hrtimer.h"
#include "panic.h"
#include "kimage.h"   // high-linked image: mb1 32-bit pointer fields need phys
#include "../drivers/serial.h"
#include "../drivers/display.h"
#include "../drivers/graphics.h"
#include "../drivers/outputs.h"   // multi-monitor outputs
#include "../drivers/bga.h"
#include "../drivers/timer.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../media/mediadecoder.h"
#include "../ui/gui.h"
#include "../ui/lockscreen.h"
#include "../system/user_mgmt.h"
#include "../system/setup_state.h"
#include "../system/claude_host.h"
#include "../system/opencode_host.h"
#include "../system/klkl_client.h"
#include "dbgwatch.h"   // kurono.dbgwatch
#include "../virt/pci_passthrough.h"   // kurono.vm.pt
#include "kld_nvidia.h"
#include "../system/setup_screen.h"
#include "../system/linux_get.h"   // the setup's linux and driver downloads
#include "../system/wifi_fw.h"     // the setup ISO's Wi-Fi firmware
#include "kld_gpu_auto.h"          // the intel gpu for programs, render only
#include "kld_fw.h"                // store fallback, kurono.kldfw.test
#include "../system/print_service.h"   // printing
#include "../system/kcast_service.h"   // screen-cast service
#include "../system/kbackup.h"    // back up / restore Kurono itself
#include "../system/grub_entry.h" // add a Kurono entry to an installed Linux's GRUB
#include "../system/installer_disk.h"
#include "../system/installer_gui.h"
#include "../system/installer_service.h"
#include "../ui/font.h"
#include "../ui/window_manager.h"
#include "../ui/workspaces.h"   // virtual desktops: boot self test
#include "../ui/desktop.h"
#include "../ui/gfx_bench.h"   // kurono.gfxstats / kurono.gfxbench
#include "../ui/gfx_trace.h"   // kurono.gfxtrace per-frame trace
#include "../ui/fluid_bench.h"   // kurono.fluid: scripted fluidity scenes
#include "../ui/frame_cost.h"   // frame-cost switches
#include "../proc/stallrec.h"   // kurono.holdlog
#include "../ui/gfx_oracle.h"   // kurono.gfx.oracle
#include "../ui/notification.h"
#include "../ui/magnifier.h"   // kurono.magtest=1|demo, kurono.mag.enable
#include "../system/osd.h"
#include "../system/alarm_service.h"   // clock service: alarms/timers, missed alarms (clock-ds)
#include "../apps/calculator.h"
#include "../kui/kui_kernel.h"   // kurono.r3apps
#include "../apps/terminal.h"
#include "../apps/file_manager.h"
#include "../apps/settings_display.h"   // re-apply the saved display arrangement
#include "../apps/text_editor.h"
#include "../apps/settings.h"
#include "../system/display_change.h"
#include "../apps/system_settings.h"   // SystemSettings::RestoreAtBoot
#include "../system/hw_trial.h"   // shared start guard for experimental drivers
#include "../system/freezerec.h"   // freeze recorder: detection, record, next-start notice
#include "../system/fault_screen.h"  // kurono.faultscreen
#include "kcrash.h"                // KPanicLog: kind=FREEZE records and the one notice
#include "../system/search_index.h"    // universal search: init + kurono.searchtest
#include "../apps/task_manager.h"
#include "../hal/hal.h"
#include "../fs/vfs.h"
#include "../fs/kvfs.h"
#include "../fs/persist.h"
#include "../fs/kfs.h"         // release the boot-restore metadata caches
#include "../fs/kfs_bench.h"   // headless storage benchmark (kurono.kfsbench)
#include "../fs/ext4_bench.h"  // ext4 throughput benchmark (kurono.ext4bench)
#include "../fs/datafs.h"      // the data volume: DATAFS.CFG decision + mount at boot
#include "kvfs_test.h"         // kurono.kvfstest=1
#include "datafs_runner.h"     // kurono.datafstest=1: the datafs self-test
#include "../fs/ext4_part.h"   // find an ext4 volume inside a gpt partition (nvme bench)
#include "../fs/fat32.h"       // FAT32 throughput benchmark (kurono.fat32bench)
#include "../fs/fat32_bench.h" // FAT32 leg of the ext4/KFS/FAT32 comparison
#include "../drivers/nvme.h"   // command-count stats for the kfstest speed proof
#include "../fs/fs_hooks.h"
#include "../drivers/blockdev.h" // generic block registry - sata/nvme behind one api
#include "../drivers/ahci.h"     // sata: the driver gap that made rescue-on-metal impossible
#include "../drivers/disklog.h"  // bare-metal write guard window + KURONO.LOG boot log
#include "../drivers/diskguard.h"   // the disk write guard switch
#include "../drivers/foreign_parts.h"   // kurono.foreignwrite=1
#include "../drivers/hwinfo.h"   // full hardware inventory into the boot log
#include "../drivers/usb.h"
#include "../drivers/usb_audio.h"
#include "../linux/ext4.h"
#include "../proc/scheduler.h"
#include "pci.h"   // PCI::BootTestEntry
#include "../proc/stress.h"        // the soak's flags
#include "../proc/lockcheck.h"     // lockdep-lite boot gate (kurono.lockcheck=1)
#include "../proc/spinlock.h"      // spinlock for the ext4test device
#include "../tests/test_suite.h"
#include "../system/input_manager.h"
#include "../system/vconsole.h"
#include "../system/logging.h"
#include "../system/kinit.h"          // service + init manager
#include "../system/power.h"           // one reboot/shutdown/sleep sequence + autosave
#include "oom_guard.h"
#include "../system/battery.h"         // the fake source (kurono.battfake)
#include "../system/battery_history.h" // 24 h history
#include "../system/power_saver.h"     // battery saver + low-battery warnings
#include "kdf.h"                       // kernel driver framework (hybrid-kernel ring-0+ sandbox)
#include "udf.h"                       // user driver framework (ring-3 drivers via SYS_UDF_CALL)
#include "kld_broker.h"
#include "kld_ioapic.h"
#include "kld_acpi_events.h"
#include "kld_input.h"                // kld: pci broker for ring-3 linux driver containers
#include "kld_broker.h"                  // kld: pci broker for ring-3 linux driver containers
bool UsbDma32Only();                     // drivers/usb.cpp
#include "../system/platform_test.h"   // kurono.platformtest
#include "kscreen.h"                    // stop codes for the restart notice
#include "../system/recovery.h"         // kurono.mode=recovery
#include "../system/bootcfg.h"          // boot watch + KBOOT.CFG
#include "../system/kos.h"              // kos: saved boot cmdline
#include "../system/backlight.h"        // panel backlight probe
#include "../system/screen_power.h"       // kurono.sleep=idle
#include "../system/suspend.h"
#include "kld_iommu.h"
#include "kld_fwcfg.h"                // kld: QEMU fw_cfg wifi.conf delivery
#include "kld_auto.h"                     // kld: driver matched by its own pci id table
#include "camera.h"
#include "kld_bt.h"                       // bluetooth container start
#include "kld_igpu_test.h"
namespace lsx { extern bool g_mm_protnone, g_mm_fixedsplit, g_mm_hintfall, g_mm_hintdrag; }   // ls_mm.cpp
#include "kld_supervisor.h"               // kurono.kld.sup=0 stays off for default starts
#include "kld_wifi_auto.h"                // kurono.wiauto: wi-fi auto-start proof
#include "kld_audio.h"                    // kld sound container PCM -> AudioServer backend
#include "kld_display.h"                  // kld display bridge: mode table, scanout, damage
#include "../linux/dri_dev.h"             // kurono.kld.dri
#include "../linux/gpu_env.h"             // kurono.gpu
#include "../system/gfx_pack.h"           // graphics pack boot flags and test
#include "../linux/gpu_test.h"            // kurono.gltest
#include "memboot.h"                   // kurono.memboot=1
#include "../linux/uaccess.h"          // uaccess reject counters for the uatest gate
#include "irp.h"                       // i/o request packet executive (stackable async i/o)
#include "kexec.h"                     // kernel executive (NT-style Mm/Ps/Io/Se/Cm facade)
#include "mkfs_runner.h"              // kurono.mkfstest=1 kernel mkfs test
#include "../system/kpkg_daemon.h"    // background package install daemon
#include "../system/kdaemons.h"       // kupdate + ksecurity service daemons
#include "../system/systemd_compat.h" // systemd compatibility shim (-> kinit)
#include "../system/kpaths.h"
#include "../system/installer.h"
#include "../system/ui_config.h"
#include "../linux/kls.h"          // the pc name into the kls config
#include "../ui/kss.h"
#include "../ui/theme.h"
#include "../ui/theme_tour.h"
#include "../ui/theme_wall.h"
#include "../system/gpu_driver_installer.h"
#include "../system/system_update.h"
#include "../shell/shell.h"
#include "../shell/clistyle.h"
#include "../ui/wallpaper.h"
#include "../shell/linux_cmds.h"
#include "../shell/windows_cmds.h"
#include "../kcl/kcl.h"
#include "../kcl/kcl_test.h"
#include "../net/ieee80211_test.h"  // 802.11i wpa2 crypto self-test (kurono.wifitest)
#include "kmemx.h"             // kmemx memory compression engine
#include "kmemx_test.h"        // kmemx memory-compression self-test (kurono.kmemxtest)
#include "../ui/blit_simd.h"   // SSE2 pixel primitive bit-exactness gate (kurono.blittest)
#include "../apps/kj.h"        // kj (kurono javascript) interpreter
#include "../apps/kj_test.h"   // kj (kurono javascript) self-test suite
#include "../security/ken.h"
#include "../security/ksa.h"
#include "../security/admin.h"
#include "../packages/pkgmgr.h"
#include "../packages/kpkg_repo.h"
#include "../system/sysupdate.h"
#include "../store/store_vm.h"      // the Store: guest install path + its boot test
#include "../store/store_catalog.h"
#include "../apps/python_interp.h"
#include "elf_loader.h"
#include "userspace.h"
#include "mmap_runner.h"   // datafs mmap test runner (kurono.mmaptest=1)
#include "../ui/live_wallpaper.h"
#include "../system/audio_devices.h"   // animated wallpapers
#include "../userprogs/embedded_userprogs.h"
#include "../linux/linux_syscall.h"
#include "../proc/kernel_processes.h"
namespace KernelProcesses { void KsaEndingTestEntry(); }
#include "../net/network.h"
#include "../net/wifi_store.h"   // ClearHandoff when the wi-fi container is gone
#include "../net/tcpip.h"
#include "../net/sntp.h"   // kurono.ntp=0
#include "../net/dhcp.h"
#include "../net/tuntap.h"
#include "../net/ipv6.h"
#include "../net/netfilter.h"
#include "../net/unix_socket.h"
#include "../proc/cgroup.h"
#include "../drivers/tpm.h"
#include "../drivers/pulse_server.h"
#include "../linux/mic_privacy.h"
#include "../linux/privacy.h"
#include "../drivers/audio_r3.h"      // kurono.r3audio=1 ring-3 audio daemon broker
#include "../hal/cpufreq.h"
#include "../system/runtime_layout.h"
#include "../system/dbus_server.h"
#include "../ui/wayland_server.h"
#include "../linux/ld_kurono.h"
#include "../drivers/audio.h"
#include "../drivers/audio_server.h"
#include "../drivers/audio_apps.h"
#include "../drivers/hda.h"
#include "../drivers/audio_mixer.h"
#include "../drivers/audio_dma.h"
#include "../drivers/e1000.h"
#include "../drivers/igc.h"
#include "../drivers/wifi_dev.h"   // kurono.setup.nettest=1: synthetic radio
#include "../system/ktools.h"      // kdrv + ksys driver control and diagnostics
#include "../system/devkit.h"   // HOMEIN.TAR import + toolchain pack
#include "../system/agent_tools.h" // busybox applets + ksh-run on the linux PATH
#include "../linux/dual_boot.h"
#include "../linux/linux_init.h"
#include "../linux/linux_netbridge.h"
#include "../linux/linux_drivers.h"
#include "../virt/vmm.h"
#include "../virt/vdevices.h"
#include "../virt/iommu.h"
#include "../virt/hypervisor.h"
#include "../drivers/nvidia_gpu.h"
#include "../drivers/amd_gpu.h"
#include "../drivers/intel_gpu.h"
#include "../drivers/display_mgr.h"
#include "../drivers/virtio_gpu.h"   // bring up the virtio gpu so DisplayManager can select the accelerated backend
#include "../drivers/ac97.h"
#include "../drivers/cpu_detect.h"
#include "../proc/smp.h"
#include "../ui/boot_anim.h"
#include "../drivers/gpu_probe.h"
#include "../drivers/intel_display_probe.h"   // stage 0 read-only intel display probe
#include "../drivers/intel_dp_aux.h"          // stage 1 dp aux dpcd/edid reads
#include "../drivers/intel_modeset.h"         // stage 2 external dp on pipe b
#include "../drivers/intel_accel.h"           // stage 3a hardware cursor, kurono.igpu.accel=1
#include "../drivers/intel_flip.h"            // the direct page flip, kurono.igpu.flip=1
#include "../drivers/intel_gt.h"              // gt bring-up and blitter, kurono.igpu.gt=1
#include "../ui/frame_pacer.h"   // panel rate + kurono.hz for the gui pacer
#include "../ui/ui_diag.h"   // kurono.uidiag=1 pointer/drag counters
#include "../../logo.h"
#include "../media/embedded_media.h"
#include "../system/workagent.h"
#include "../virt/work_chan.h"
#include "../virt/vm_host.h"   // background linux vm boot options
#include "../virt/ownlinux.h"  // my linux: the installed linux as a guest
#include "../virt/vaudio.h"   // kurono.vaudio.trace
#include "../virt/guestctl.h"   // kurono.xrunsync
#include "../virt/guest_mem.h"   // kurono.vm.splitmem
extern "C" {
    extern const uint8_t _binary_kcasttest_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kcasttest_elf_end[]   __attribute__((weak));
}

extern void KvfsLazyReadTest();   // fs/kvfs.cpp
extern void NetNoAddrTest();      // net/tcpip.cpp
// test rig globals, defined in hal/hal.cpp
extern volatile uint32_t g_ffcrash_secs;
extern volatile uint64_t g_ffcrash_as, g_ffcrash_at;
extern volatile int g_ffreopen_left;
// kurono.hz=N, parsed with the early flags, applied once the pacer has the
// panel rate. 0 = not given.
static uint32_t g_boot_hz = 0;
// kurono.panelhz=N: test-rig override of the detected panel/lit-output rate
// (qemu has no panel and always reports 60, so the pacer ladder could not be
// exercised there). 0 = not given.
static uint32_t g_boot_panel_hz = 0;

// embedded inter ui faces (Makefile objcopy of assets/fonts).
extern "C" {
    extern const uint8_t _binary_inter_regular_otf_start[]  __attribute__((weak));
    extern const uint8_t _binary_inter_regular_otf_end[]    __attribute__((weak));
    extern const uint8_t _binary_inter_semibold_otf_start[] __attribute__((weak));
    extern const uint8_t _binary_inter_semibold_otf_end[]   __attribute__((weak));
    extern const uint8_t _binary_dejavu_mono_ttf_start[]    __attribute__((weak));
    extern const uint8_t _binary_dejavu_mono_ttf_end[]      __attribute__((weak));
}

// helper: string comparison (no libc)
static bool streq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == 0 && *b == 0;
}

static bool stcontains(const char* haystack, const char* needle) {
    if (!haystack || !needle || !*needle) return false;
    for (const char* h = haystack; *h; h++) {
        const char* p = h;
        const char* n = needle;
        while (*p && *n && *p == *n) { p++; n++; }
        if (*n == 0) return true;
    }
    return false;
}

static int stlen(const char* s) {
    int n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static void stcopy(char* dst, const char* src, int max_len) {
    if (!dst || max_len < 1) return;
    int i = 0;
    if (src) {
        while (src[i] && i < max_len - 1) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = 0;
}

static void stappend(char* dst, const char* src, int max_len) {
    if (!dst || max_len < 1) return;
    int n = stlen(dst);
    int i = 0;
    if (src) {
        while (src[i] && n < max_len - 1) {
            dst[n++] = src[i++];
        }
    }
    dst[n] = 0;
}

static bool stspace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool ststarts_with(const char* text, const char* prefix) {
    if (!text || !prefix) return false;
    while (*prefix) {
        if (*text != *prefix) return false;
        text++;
        prefix++;
    }
    return true;
}

static bool boot_has_token(const char* cmdline, const char* token) {
    if (!cmdline || !token || !token[0]) return false;
    int token_len = stlen(token);
    for (const char* p = cmdline; *p; ) {
        while (*p && stspace(*p)) p++;
        if (!*p) break;
        if (ststarts_with(p, token) && (p == cmdline || stspace(*(p - 1))) &&
            (p[token_len] == 0 || stspace(p[token_len]))) {
            return true;
        }
        while (*p && !stspace(*p)) p++;
    }
    return false;
}

// value of a "prefix<digits>" boot token, or nullptr.
static const char* boot_value(const char* cmdline, const char* prefix) {
    if (!cmdline || !prefix) return nullptr;
    size_t pl = 0;
    while (prefix[pl]) pl++;
    for (const char* p = cmdline; *p; p++) {
        if (p != cmdline && p[-1] != ' ') continue;
        bool hit = true;
        for (size_t i = 0; i < pl; i++)
            if (!p[i] || p[i] != prefix[i]) { hit = false; break; }
        if (hit) return p + pl;
    }
    return nullptr;
}

// tiny builders for the bench env/commands (no snprintf in this TU).
static char* kld_append_str(char* d, const char* s) { while (*s) *d++ = *s++; return d; }
static char* kld_append_int(char* d, int v) {
    char t[12]; int n = 0;
    if (v == 0) t[n++] = '0';
    while (v > 0) { t[n++] = (char)('0' + v % 10); v /= 10; }
    while (n) *d++ = t[--n];
    return d;
}

static bool boot_get_value(const char* cmdline, const char* key, char* out, int max_out) {
    if (!out || max_out < 2) return false;
    out[0] = 0;
    if (!cmdline || !key || !key[0]) return false;

    int key_len = stlen(key);
    for (const char* p = cmdline; *p; p++) {
        // grub re-quotes a spaced argument around the WHOLE token
        // ("key=multi word value"), so the char before the key may be an
        // opening quote rather than a space - accept it and remember it as
        // the value terminator so the spaces inside survive.
        char lead_quote = 0;
        if (p != cmdline) {
            char prev = *(p - 1);
            if (prev == '"' || prev == '\'') lead_quote = prev;
            else if (!stspace(prev)) continue;
        }
        if (!ststarts_with(p, key) || p[key_len] != '=') continue;

        const char* value = p + key_len + 1;
        char quote = lead_quote;
        if (*value == '"' || *value == '\'') {
            quote = *value;
            value++;
        }

        int n = 0;
        while (*value && n < max_out - 1) {
            if (quote) {
                if (*value == quote) break;
            } else if (stspace(*value)) {
                break;
            }
            out[n++] = *value++;
        }
        out[n] = 0;
        return n > 0;
    }
    return false;
}

namespace lsx { extern bool g_wake_race; extern bool g_mmlk_test, g_mmlk_guard, g_mmlk_roots; }
// log the raw boot cmdline with the value of kurono.claude.env replaced by <redacted>: that
// value carries credentials and serial / KURONO.LOG (the disk log mirrors serial) must never
// see it. handles a value in quotes, and grub's quoting around the whole key=value token.
static void log_cmdline_redacted(const char* cmd) {
    static const char key[] = "kurono.claude.env=";
    const int klen = (int)sizeof(key) - 1;
    for (const char* p = cmd; *p; ) {
        bool at_start = (p == cmd) || stspace(*(p - 1)) || *(p - 1) == '"' || *(p - 1) == '\'';
        if (at_start && ststarts_with(p, key)) {
            char lead = (p != cmd && (*(p - 1) == '"' || *(p - 1) == '\'')) ? *(p - 1) : 0;
            SerialLogger::Log("kurono.claude.env=<redacted>");
            p += klen;
            char quote = lead;
            if (*p == '"' || *p == '\'') { quote = *p; p++; }
            while (*p) {
                if (quote) { if (*p == quote) break; }
                else if (stspace(*p)) break;
                p++;
            }
            continue;
        }
        char c[2] = { *p, 0 };
        SerialLogger::Log(c);
        p++;
    }
}

// works on all x86 hardware in text mode. used before graphics init.
static volatile uint16_t* const VGA_TEXT = (volatile uint16_t*)0xB8000;
static int vga_row = 0, vga_col = 0;
static const int VGA_COLS = 80, VGA_ROWS = 25;

static void vga_clear() {
    if (HotSwap::Warm()) return;   // on some cards this memory is a corner of the picture that has to stay
    for (int i = 0; i < VGA_COLS * VGA_ROWS; i++)
        VGA_TEXT[i] = 0x0F00 | ' '; // white on black
    vga_row = 0; vga_col = 0;
}

static void vga_puts(const char* s, uint8_t color = 0x0F) {
    if (HotSwap::Warm()) return;
    while (*s) {
        if (*s == '\n') {
            vga_col = 0; vga_row++;
        } else {
            if (vga_row < VGA_ROWS && vga_col < VGA_COLS)
                VGA_TEXT[vga_row * VGA_COLS + vga_col] = ((uint16_t)color << 8) | (uint8_t)*s;
            vga_col++;
        }
        if (vga_row >= VGA_ROWS) vga_row = VGA_ROWS - 1; // stop scrolling, stay on last line
        s++;
    }
}

static void vga_puthex(uint32_t val) {
    const char* hex = "0123456789ABCDEF";
    char buf[11] = "0x00000000";
    for (int i = 9; i >= 2; i--) { buf[i] = hex[val & 0xF]; val >>= 4; }
    vga_puts(buf);
}

static void vga_u32_to_dec(uint32_t val, char* out, int max_len) {
    if (!out || max_len < 2) return;
    if (val == 0) { out[0] = '0'; out[1] = 0; return; }
    char rev[16];
    int ri = 0;
    while (val && ri < 15) { rev[ri++] = (char)('0' + (val % 10)); val /= 10; }
    int oi = 0;
    while (ri > 0 && oi < max_len - 1) out[oi++] = rev[--ri];
    out[oi] = 0;
}

static void vga_write_line(int row, const char* s, uint8_t color = 0x0F) {
    if (row < 0 || row >= VGA_ROWS) return;
    int base = row * VGA_COLS;
    for (int i = 0; i < VGA_COLS; i++) VGA_TEXT[base + i] = ((uint16_t)color << 8) | ' ';
    if (!s) return;
    for (int i = 0; s[i] && i < VGA_COLS; i++) VGA_TEXT[base + i] = ((uint16_t)color << 8) | (uint8_t)s[i];
}

struct EmergencyLine {
    char text[VGA_COLS + 1];
    uint8_t color;
};

static EmergencyLine g_emergency_lines[18];
static int g_emergency_line_count = 0;

static void emergency_clear_lines() {
    g_emergency_line_count = 0;
    for (int i = 0; i < 18; i++) {
        g_emergency_lines[i].text[0] = 0;
        g_emergency_lines[i].color = 0x0F;
    }
}

static void emergency_push_line(const char* text, uint8_t color = 0x0F) {
    if (g_emergency_line_count >= 18) {
        for (int i = 1; i < 18; i++) g_emergency_lines[i - 1] = g_emergency_lines[i];
        g_emergency_line_count = 17;
    }
    stcopy(g_emergency_lines[g_emergency_line_count].text, text ? text : "", VGA_COLS + 1);
    g_emergency_lines[g_emergency_line_count].color = color;
    g_emergency_line_count++;
}

static void emergency_push_output(const char* text, uint8_t color = 0x0F) {
    char line[VGA_COLS + 1];
    int pos = 0;
    if (!text || !*text) {
        emergency_push_line("(ok)", 0x0A);
        return;
    }

    for (int i = 0; text[i]; i++) {
        char c = text[i];

        if (c == '\x1b') {
            i++;
            if (text[i] == '[') {
                while (text[i] && !((text[i] >= 'A' && text[i] <= 'Z') || (text[i] >= 'a' && text[i] <= 'z'))) i++;
            }
            continue;
        }
        if (c == '\r') continue;
        if (c == '\n') {
            line[pos] = 0;
            emergency_push_line(line, color);
            pos = 0;
            line[0] = 0;
            continue;
        }
        if (c == '\t') c = ' ';
        if ((unsigned char)c < 32 || (unsigned char)c > 126) c = '?';
        line[pos++] = c;
        if (pos >= VGA_COLS) {
            line[pos] = 0;
            emergency_push_line(line, color);
            pos = 0;
            line[0] = 0;
        }
    }
    if (pos > 0) {
        line[pos] = 0;
        emergency_push_line(line, color);
    }
}

static void emergency_render(const char* input) {
    vga_clear();
    vga_write_line(0, "Kurono Emergency Kernel", 0x0C);
    vga_write_line(1, "Minimal recovery shell | same kernel, emergency boot profile", 0x0F);
    vga_write_line(2, "Commands: help ls cat tail dmesg reboot | shortcuts: bootlog syslog", 0x0B);
    vga_write_line(3, "seriallog clear", 0x0B);
    for (int i = 0; i < 18; i++) {
        if (i < g_emergency_line_count) vga_write_line(4 + i, g_emergency_lines[i].text, g_emergency_lines[i].color);
        else vga_write_line(4 + i, "", 0x07);
    }
    char prompt[VGA_COLS + 1];
    stcopy(prompt, "emergency> ", sizeof(prompt));
    stappend(prompt, input ? input : "", sizeof(prompt));
    vga_write_line(22, prompt, 0x0F);
    vga_write_line(23, "Logs: /system/boot/boot.log | /system/logs/system.log | /system/logs/serial.log", 0x08);
    vga_write_line(24, "Enter=run  Backspace=edit  Reboot command exits recovery", 0x08);
}

static void emergency_run_shell() {
    char input[256];
    int input_len = 0;
    input[0] = 0;

    emergency_clear_lines();
    emergency_push_line("Recovery shell ready.", 0x0A);
    emergency_push_line("Use 'bootlog', 'syslog', or 'seriallog' to inspect logs.", 0x07);
    emergency_render(input);

    while (true) {
        uint32_t real_elapsed = Timer::ElapsedSinceLast();
        if (real_elapsed > 0) TimeManager::AdvanceByMs(real_elapsed);
        Scheduler::Tick();
        Keyboard::Poll();

        bool changed = false;
        while (Keyboard::HasChar()) {
            char c = Keyboard::GetChar();
            if (c == '\r' || c == '\n') {
                changed = true;
                if (input_len > 0) {
                    char cmd[512];
                    char out[SHELL_OUTPUT_BUF];
                    char cmdline[VGA_COLS + 1];
                    stcopy(cmd, input, sizeof(cmd));
                    stcopy(cmdline, "emergency> ", sizeof(cmdline));
                    stappend(cmdline, input, sizeof(cmdline));
                    emergency_push_line(cmdline, 0x0F);
                    if (streq(cmd, "clear")) {
                        emergency_clear_lines();
                    } else {
                        if (streq(cmd, "bootlog")) stcopy(cmd, "tail -n 40 /system/boot/boot.log", sizeof(cmd));
                        else if (streq(cmd, "syslog")) stcopy(cmd, "tail -n 40 /system/logs/system.log", sizeof(cmd));
                        else if (streq(cmd, "seriallog")) stcopy(cmd, "tail -n 40 /system/logs/serial.log", sizeof(cmd));
                        out[0] = 0;
                        KuronoShell::Execute(cmd, out, sizeof(out));
                        Cli::Plain(out);   // a text screen, colour codes would show
                        emergency_push_output(out, 0x07);
                    }
                }
                input_len = 0;
                input[0] = 0;
            } else if (c == 8 || c == 127) {
                if (input_len > 0) {
                    input[--input_len] = 0;
                    changed = true;
                }
            } else if ((unsigned char)c >= 32 && (unsigned char)c <= 126) {
                if (input_len < (int)sizeof(input) - 1) {
                    input[input_len++] = c;
                    input[input_len] = 0;
                    changed = true;
                }
            }
        }

        if (changed) emergency_render(input);
    }
}

static EmergencyLine g_cli_lines[18];
static int g_cli_line_count = 0;

static void cli_clear_lines() {
    g_cli_line_count = 0;
    for (int i = 0; i < 18; i++) {
        g_cli_lines[i].text[0] = 0;
        g_cli_lines[i].color = 0x0F;
    }
}

static void cli_push_line(const char* text, uint8_t color = 0x0F) {
    if (g_cli_line_count >= 18) {
        for (int i = 1; i < 18; i++) g_cli_lines[i - 1] = g_cli_lines[i];
        g_cli_line_count = 17;
    }
    stcopy(g_cli_lines[g_cli_line_count].text, text ? text : "", VGA_COLS + 1);
    g_cli_lines[g_cli_line_count].color = color;
    g_cli_line_count++;
}

static void cli_push_output(const char* text, uint8_t color = 0x0F) {
    char line[VGA_COLS + 1];
    int pos = 0;
    if (!text || !*text) {
        cli_push_line("(ok)", 0x0A);
        return;
    }

    for (int i = 0; text[i]; i++) {
        char c = text[i];
        if (c == '\x1b') {
            i++;
            if (text[i] == '[') {
                while (text[i] &&
                       !((text[i] >= 'A' && text[i] <= 'Z') || (text[i] >= 'a' && text[i] <= 'z'))) {
                    i++;
                }
            }
            continue;
        }
        if (c == '\r') continue;
        if (c == '\n') {
            line[pos] = 0;
            cli_push_line(line, color);
            pos = 0;
            line[0] = 0;
            continue;
        }
        if (c == '\t') c = ' ';
        if ((unsigned char)c < 32 || (unsigned char)c > 126) c = '?';
        line[pos++] = c;
        if (pos >= VGA_COLS) {
            line[pos] = 0;
            cli_push_line(line, color);
            pos = 0;
            line[0] = 0;
        }
    }
    if (pos > 0) {
        line[pos] = 0;
        cli_push_line(line, color);
    }
}

static void cli_render(const char* input) {
    vga_clear();
    vga_write_line(0, "Kurono CLI Boot Mode", 0x0A);
    vga_write_line(1, "Shared kernel init path, shell, package manager, and TCP/IP stack", 0x0F);
    vga_write_line(2, "Commands: help | ip | ping host | curl http://... | kpkg sync | reboot", 0x0B);
    vga_write_line(3, "Autorun results are mirrored to serial for headless QEMU testing", 0x08);
    for (int i = 0; i < 18; i++) {
        if (i < g_cli_line_count) vga_write_line(4 + i, g_cli_lines[i].text, g_cli_lines[i].color);
        else vga_write_line(4 + i, "", 0x07);
    }
    char prompt[VGA_COLS + 1];
    stcopy(prompt, "cli> ", sizeof(prompt));
    stappend(prompt, input ? input : "", sizeof(prompt));
    vga_write_line(22, prompt, 0x0F);
    vga_write_line(23, "Logs: serial + /system/boot/boot.log | Ctrl+Alt+F1..F6 still switch VTs", 0x08);
    vga_write_line(24, "Enter=run  Backspace=edit  'shutdown' halts  'reboot' resets", 0x08);
}

static void cli_log_output(const char* text) {
    if (!text || !text[0]) {
        SerialLogger::Log("(ok)\r\n");
        return;
    }
    SerialLogger::Log(text);
    int len = stlen(text);
    if (len < 1 || text[len - 1] != '\n') SerialLogger::Log("\r\n");
}

static void cli_decode_command(char* text) {
    if (!text) return;
    int w = 0;
    for (int r = 0; text[r]; r++) {
        if (text[r] == '+') {
            text[w++] = ' ';
        } else if (text[r] == '%' && text[r + 1] == '2' && text[r + 2] == '0') {
            text[w++] = ' ';
            r += 2;
        } else {
            text[w++] = text[r];
        }
    }
    text[w] = 0;
}

static void cli_run_command(const char* cmd) {
    if (!cmd || !cmd[0]) return;

    char prompt[VGA_COLS + 1];
    stcopy(prompt, "cli> ", sizeof(prompt));
    stappend(prompt, cmd, sizeof(prompt));
    cli_push_line(prompt, 0x0F);
    SerialLogger::Log(prompt);
    SerialLogger::Log("\r\n");

    if (streq(cmd, "clear")) {
        cli_clear_lines();
        cli_push_line("Screen cleared.", 0x0A);
        SerialLogger::Log("Screen cleared.\r\n");
        return;
    }

    char out[SHELL_OUTPUT_BUF];
    out[0] = 0;
    KuronoShell::Execute(cmd, out, sizeof(out));
    Cli::Plain(out);   // a text screen, colour codes would show
    cli_push_output(out, out[0] ? 0x07 : 0x0A);
    cli_log_output(out);
}

static void cli_run_shell(const char* autorun_cmd, bool halt_after_autorun) {
    char input[256];
    int input_len = 0;
    input[0] = 0;

    Keyboard::FlushBuffers();
    cli_clear_lines();
    cli_push_line("CLI shell ready.", 0x0A);
    cli_push_line("This mode skips the desktop but keeps the normal package/network stack.", 0x07);

    if (autorun_cmd && autorun_cmd[0]) {
        cli_push_line("Autorun command requested.", 0x0B);
        SerialLogger::Log("[CLI] Autorun requested\r\n");
        cli_run_command(autorun_cmd);
        if (halt_after_autorun) {
            cli_push_line("Autorun complete. Halting CPU.", 0x0E);
            cli_render("");
            SerialLogger::Log("[CLI] Autorun complete, halting\r\n");
            HAL::DisableInterrupts();
            HAL::Halt();
        }
    }

    cli_render(input);

    while (true) {
        uint32_t real_elapsed = Timer::ElapsedSinceLast();
        if (real_elapsed > 0) TimeManager::AdvanceByMs(real_elapsed);
        if (TCPStack::IsUp()) TCPStack::Tick();
        Dhcp::Tick();   // cli holds no network process; keep the lease alive
        Scheduler::Tick();
        Keyboard::Poll();

        bool changed = false;
        while (Keyboard::HasChar()) {
            char c = Keyboard::GetChar();
            if (c == '\r' || c == '\n') {
                changed = true;
                if (input_len > 0) cli_run_command(input);
                input_len = 0;
                input[0] = 0;
            } else if (c == 8 || c == 127) {
                if (input_len > 0) {
                    input[--input_len] = 0;
                    changed = true;
                }
            } else if ((unsigned char)c >= 32 && (unsigned char)c <= 126) {
                if (input_len < (int)sizeof(input) - 1) {
                    input[input_len++] = c;
                    input[input_len] = 0;
                    changed = true;
                }
            }
        }

        if (changed) cli_render(input);
    }
}

// early framebuffer pixel writer, usable before graphics::init.
// It handles 16, 24 and 32 bpp.
static void early_fb_fill(uint64_t fb_addr, uint32_t pitch, uint32_t w, uint32_t h, uint8_t bpp, uint32_t color) {
    if (!fb_addr || !w || !h || bpp < 15) return;
    uint8_t* fb = (uint8_t*)(uintptr_t)fb_addr;
    uint32_t bytes_pp = bpp / 8;
    uint8_t r = (uint8_t)(color >> 16);
    uint8_t g = (uint8_t)(color >> 8);
    uint8_t b = (uint8_t)(color);
    for (uint32_t y = 0; y < h && y < 32; y++) { // top 32 rows = color bar
        for (uint32_t x = 0; x < w; x++) {
            uint8_t* p = fb + y * pitch + x * bytes_pp;
            if (bytes_pp == 4) {
                p[0] = b; p[1] = g; p[2] = r; p[3] = 0xFF;
            } else if (bytes_pp == 3) {
                p[0] = b; p[1] = g; p[2] = r;
            } else if (bytes_pp == 2) {
                // rgb565: rrrrrggggggbbbbb
                uint16_t px = ((uint16_t)(r >> 3) << 11) | ((uint16_t)(g >> 2) << 5) | (b >> 3);
                *(uint16_t*)p = px;
            }
        }
    }
    // flush cpu caches so pixels reach gpu vram on real hardware
    __asm__ __volatile__("wbinvd" ::: "memory");
}

// 8x8 built-in font bitmap for boot diagnostics. It works before any subsystem is up, because
// it writes straight to the framebuffer. It is useful on bare metal when there is no serial
// port.
static uint64_t _efb_addr = 0;
static uint32_t _efb_pitch = 0, _efb_w = 0, _efb_h = 0;
static uint8_t  _efb_bpp = 0;
static int _efb_cx = 4, _efb_cy = 36; // cursor position (below the color bar)
// glyph scale + opaque cell background. on a 2560-wide laptop panel the 8x8
// font is unreadable in a photo, and without a background it mixes with the
// boot manager's leftover text.
static int _efb_scale = 1;

// tiny 8x8 font - covers printable ascii 0x20-0x7e only
// each char is 8 bytes (1 byte per row, msb-first)
static const uint8_t _efb_font[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' ' (0x20)
    {0x18,0x18,0x18,0x18,0x18,0x00,0x18,0x00}, // '!'
    {0x6C,0x6C,0x24,0x00,0x00,0x00,0x00,0x00}, // '"'
    {0x6C,0x6C,0xFE,0x6C,0xFE,0x6C,0x6C,0x00}, // '#'
    {0x18,0x7E,0xC0,0x7C,0x06,0xFC,0x18,0x00}, // '$'
    {0x00,0xC6,0xCC,0x18,0x30,0x66,0xC6,0x00}, // '%'
    {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00}, // '&'
    {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00}, // '''
    {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00}, // '('
    {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00}, // ')'
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, // '*'
    {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00}, // '+'
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30}, // ','
    {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00}, // '-'
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, // '.'
    {0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00}, // '/'
    {0x7C,0xC6,0xCE,0xDE,0xF6,0xE6,0x7C,0x00}, // '0'
    {0x18,0x38,0x78,0x18,0x18,0x18,0x7E,0x00}, // '1'
    {0x7C,0xC6,0x06,0x1C,0x30,0x60,0xFE,0x00}, // '2'
    {0x7C,0xC6,0x06,0x3C,0x06,0xC6,0x7C,0x00}, // '3'
    {0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x0C,0x00}, // '4'
    {0xFE,0xC0,0xFC,0x06,0x06,0xC6,0x7C,0x00}, // '5'
    {0x38,0x60,0xC0,0xFC,0xC6,0xC6,0x7C,0x00}, // '6'
    {0xFE,0xC6,0x0C,0x18,0x30,0x30,0x30,0x00}, // '7'
    {0x7C,0xC6,0xC6,0x7C,0xC6,0xC6,0x7C,0x00}, // '8'
    {0x7C,0xC6,0xC6,0x7E,0x06,0x0C,0x78,0x00}, // '9'
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00}, // ':'
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x30}, // ';'
    {0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x00}, // '<'
    {0x00,0x00,0x7E,0x00,0x7E,0x00,0x00,0x00}, // '='
    {0x60,0x30,0x18,0x0C,0x18,0x30,0x60,0x00}, // '>'
    {0x7C,0xC6,0x06,0x0C,0x18,0x00,0x18,0x00}, // '?'
    {0x7C,0xC6,0xDE,0xDE,0xDC,0xC0,0x7C,0x00}, // '@'
    {0x38,0x6C,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, // 'a'
    {0xFC,0xC6,0xC6,0xFC,0xC6,0xC6,0xFC,0x00}, // 'b'
    {0x7C,0xC6,0xC0,0xC0,0xC0,0xC6,0x7C,0x00}, // 'c'
    {0xF8,0xCC,0xC6,0xC6,0xC6,0xCC,0xF8,0x00}, // 'd'
    {0xFE,0xC0,0xC0,0xFC,0xC0,0xC0,0xFE,0x00}, // 'e'
    {0xFE,0xC0,0xC0,0xFC,0xC0,0xC0,0xC0,0x00}, // 'f'
    {0x7C,0xC6,0xC0,0xCE,0xC6,0xC6,0x7E,0x00}, // 'g'
    {0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, // 'h'
    {0x7E,0x18,0x18,0x18,0x18,0x18,0x7E,0x00}, // 'i'
    {0x1E,0x06,0x06,0x06,0xC6,0xC6,0x7C,0x00}, // 'j'
    {0xC6,0xCC,0xD8,0xF0,0xD8,0xCC,0xC6,0x00}, // 'k'
    {0xC0,0xC0,0xC0,0xC0,0xC0,0xC0,0xFE,0x00}, // 'l'
    {0xC6,0xEE,0xFE,0xD6,0xC6,0xC6,0xC6,0x00}, // 'm'
    {0xC6,0xE6,0xF6,0xDE,0xCE,0xC6,0xC6,0x00}, // 'n'
    {0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, // 'o'
    {0xFC,0xC6,0xC6,0xFC,0xC0,0xC0,0xC0,0x00}, // 'p'
    {0x7C,0xC6,0xC6,0xC6,0xD6,0xDE,0x7C,0x06}, // 'q'
    {0xFC,0xC6,0xC6,0xFC,0xD8,0xCC,0xC6,0x00}, // 'r'
    {0x7C,0xC6,0xC0,0x7C,0x06,0xC6,0x7C,0x00}, // 's'
    {0xFF,0x18,0x18,0x18,0x18,0x18,0x18,0x00}, // 't'
    {0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, // 'u'
    {0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x10,0x00}, // 'v'
    {0xC6,0xC6,0xC6,0xD6,0xFE,0xEE,0xC6,0x00}, // 'w'
    {0xC6,0xC6,0x6C,0x38,0x6C,0xC6,0xC6,0x00}, // 'x'
    {0xC3,0xC3,0x66,0x3C,0x18,0x18,0x18,0x00}, // 'y'
    {0xFE,0x06,0x0C,0x18,0x30,0x60,0xFE,0x00}, // 'z'
    {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00}, // '['
    {0xC0,0x60,0x30,0x18,0x0C,0x06,0x02,0x00}, // '\'
    {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00}, // ']'
    {0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00}, // '^'
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFE}, // '_'
    {0x18,0x18,0x0C,0x00,0x00,0x00,0x00,0x00}, // '`'
    {0x00,0x00,0x7C,0x06,0x7E,0xC6,0x7E,0x00}, // 'a'
    {0xC0,0xC0,0xFC,0xC6,0xC6,0xC6,0xFC,0x00}, // 'b'
    {0x00,0x00,0x7C,0xC6,0xC0,0xC6,0x7C,0x00}, // 'c'
    {0x06,0x06,0x7E,0xC6,0xC6,0xC6,0x7E,0x00}, // 'd'
    {0x00,0x00,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, // 'e'
    {0x1C,0x36,0x30,0x7C,0x30,0x30,0x30,0x00}, // 'f'
    {0x00,0x00,0x7E,0xC6,0xC6,0x7E,0x06,0x7C}, // 'g'
    {0xC0,0xC0,0xFC,0xC6,0xC6,0xC6,0xC6,0x00}, // 'h'
    {0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00}, // 'i'
    {0x06,0x00,0x0E,0x06,0x06,0xC6,0xC6,0x7C}, // 'j'
    {0xC0,0xC0,0xCC,0xD8,0xF0,0xD8,0xCC,0x00}, // 'k'
    {0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, // 'l'
    {0x00,0x00,0xCC,0xFE,0xD6,0xC6,0xC6,0x00}, // 'm'
    {0x00,0x00,0xFC,0xC6,0xC6,0xC6,0xC6,0x00}, // 'n'
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0x00}, // 'o'
    {0x00,0x00,0xFC,0xC6,0xC6,0xFC,0xC0,0xC0}, // 'p'
    {0x00,0x00,0x7E,0xC6,0xC6,0x7E,0x06,0x06}, // 'q'
    {0x00,0x00,0xDC,0xE6,0xC0,0xC0,0xC0,0x00}, // 'r'
    {0x00,0x00,0x7E,0xC0,0x7C,0x06,0xFC,0x00}, // 's'
    {0x30,0x30,0x7C,0x30,0x30,0x36,0x1C,0x00}, // 't'
    {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0x7E,0x00}, // 'u'
    {0x00,0x00,0xC6,0xC6,0xC6,0x6C,0x38,0x00}, // 'v'
    {0x00,0x00,0xC6,0xC6,0xD6,0xFE,0x6C,0x00}, // 'w'
    {0x00,0x00,0xC6,0x6C,0x38,0x6C,0xC6,0x00}, // 'x'
    {0x00,0x00,0xC6,0xC6,0xC6,0x7E,0x06,0x7C}, // 'y'
    {0x00,0x00,0xFE,0x0C,0x38,0x60,0xFE,0x00}, // 'z'
    {0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00}, // '{'
    {0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x00}, // '|'
    {0xE0,0x30,0x30,0x1C,0x30,0x30,0xE0,0x00}, // '}'
    {0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00}, // '~'
};

static void early_fb_putpx(int x, int y, uint32_t color) {
    if (!_efb_addr || x < 0 || y < 0 || (uint32_t)x >= _efb_w || (uint32_t)y >= _efb_h) return;
    uint8_t* fb = (uint8_t*)(uintptr_t)_efb_addr;
    uint32_t bpp = _efb_bpp / 8;
    uint8_t* p = fb + y * _efb_pitch + x * bpp;
    if (bpp == 4) { p[0]=(uint8_t)color; p[1]=(uint8_t)(color>>8); p[2]=(uint8_t)(color>>16); p[3]=0xFF; }
    else if (bpp == 3) { p[0]=(uint8_t)color; p[1]=(uint8_t)(color>>8); p[2]=(uint8_t)(color>>16); }
}

static void early_fb_putc(char c, uint32_t fg) {
    const int sc = _efb_scale;
    if (c == '\n') { _efb_cx = 4; _efb_cy += 10 * sc; return; }
    if (c < 0x20 || c > 0x7E) return;
    const uint8_t* glyph = _efb_font[c - 0x20];
    for (int row = 0; row < 10 * sc; row++) {
        int gr = row / sc;
        uint8_t bits = (gr < 8) ? glyph[gr] : 0;
        for (int col = 0; col < 8 * sc; col++) {
            bool on = (bits & (0x80 >> (col / sc))) != 0;
            early_fb_putpx(_efb_cx + col, _efb_cy + row, on ? fg : 0x000000);
        }
    }
    _efb_cx += 8 * sc;
    if ((uint32_t)_efb_cx >= _efb_w - 8 * sc) { _efb_cx = 4; _efb_cy += 10 * sc; }
}

static void early_fb_puts(const char* s, uint32_t fg = 0x00FF00) {
    while (*s) early_fb_putc(*s++, fg);
}

static void early_fb_puthex32(uint32_t val, uint32_t fg = 0x00FF00) {
    const char* hex = "0123456789ABCDEF";
    early_fb_putc('0', fg); early_fb_putc('x', fg);
    for (int i = 28; i >= 0; i -= 4)
        early_fb_putc(hex[(val >> i) & 0xF], fg);
}

// initialize the early fb text context after we know the fb parameters
static void early_fb_init_text(uint64_t addr, uint32_t pitch, uint32_t w, uint32_t h, uint8_t bpp) {
    _efb_addr = addr; _efb_pitch = pitch; _efb_w = w; _efb_h = h; _efb_bpp = bpp;
    _efb_cx = 4; _efb_cy = 36;
    _efb_scale = (w >= 2400) ? 3 : (w >= 1600) ? 2 : 1;
}

// kurono.bootdebug=1: every log line on the screen from the first one on, so a freeze before
// the disk can be written still shows where it was. wraps to the top; the row after the
// newest is blank.
static uint64_t g_scr_pos = 0;
static volatile uint32_t g_scr_busy = 0;
static int g_scr_row = 0, g_scr_col = 0;
static uint16_t g_scr_len[512] = {};
static void scr_cell(int col, int row, char c, uint32_t fg) {
    const int sc = _efb_w >= 2400 ? 2 : 1;
    const uint8_t* glyph = _efb_font[(c < 0x20 || c > 0x7E) ? 0 : c - 0x20];
    for (int y = 0; y < 10 * sc; y++) {
        const uint8_t bits = (y / sc < 8) ? glyph[y / sc] : 0;
        uint8_t* p = (uint8_t*)(uintptr_t)_efb_addr + (uint64_t)(row * 10 * sc + y) * _efb_pitch + (uint64_t)col * 8 * sc * (_efb_bpp / 8);
        for (int x = 0; x < 8 * sc; x++) {
            const uint32_t v = (bits & (0x80 >> (x / sc))) ? fg : 0;
            if (_efb_bpp == 32) ((volatile uint32_t*)p)[x] = v | 0xFF000000u;
            else for (int b = 0; b < (int)_efb_bpp / 8; b++) p[x * (_efb_bpp / 8) + b] = (uint8_t)(v >> (b * 8));
        }
    }
}
static void scr_wipe(int row) {
    for (int c = 0; c < g_scr_len[row]; c++) scr_cell(c, row, ' ', 0);
    g_scr_len[row] = 0;
}
// once the desktop draws, the log keeps the bottom four text rows, and under them every cpu
// writes its own clock from its own timer interrupt: a photo of a frozen screen shows which
// cpu stopped, when, and the last line, also when the disk is what stopped.
static volatile bool g_scr_strip = false;
static int g_scr_top = 0;
extern "C" void screen_cpu_tick(uint32_t cpu) {
    if (!g_scr_strip || !_efb_addr || cpu >= 32) return;
    static uint32_t last[32] = {};
    const uint32_t t = (uint32_t)(Timer::GetRealMs64() / 250u);
    if (t == last[cpu]) return;
    last[cpu] = t;
    const int sc = _efb_w >= 2400 ? 2 : 1;
    const int row = (int)_efb_h / (10 * sc) - 1, col = 1 + (int)cpu * 7;
    if ((col + 6) * 8 * sc > (int)_efb_w || row < 0 || row >= 512) return;
    uint32_t v = t * 25u;   // hundredths of a second
    char d[6] = { 0, 0, 0, '.', 0, 0 };
    d[5] = (char)('0' + v % 10); v /= 10; d[4] = (char)('0' + v % 10); v /= 10;
    d[2] = (char)('0' + v % 10); v /= 10; d[1] = (char)('0' + v % 10); v /= 10; d[0] = (char)('0' + v % 10);
    for (int i = 0; i < 6; i++) scr_cell(col + i, row, d[i], cpu & 1 ? 0x80FF80 : 0xFFFF60);
}
static void screen_log_hook() {
    if (!_efb_addr || __atomic_exchange_n(&g_scr_busy, 1u, __ATOMIC_ACQUIRE)) return;
    const int sc = _efb_w >= 2400 ? 2 : 1;
    const int cols = (int)_efb_w / (8 * sc);
    int rows = (int)_efb_h / (10 * sc); if (rows > 512) rows = 512;
    if (g_scr_strip) {
        if (!g_scr_top) { g_scr_top = rows - 5; g_scr_row = g_scr_top; g_scr_col = 0; }
        rows -= 1;   // the clocks have the last one
    }
    char b[192];
    for (;;) {
        const uint64_t total = SerialLogger::StreamTotal();
        if (g_scr_pos + 60000u < total) g_scr_pos = total - 4000u;
        const uint32_t n = SerialLogger::StreamRead(g_scr_pos, b, sizeof(b));
        if (!n) break;
        g_scr_pos += n;
        for (uint32_t i = 0; i < n; i++) {
            if (b[i] == '\n') {
                if (++g_scr_row >= rows) g_scr_row = g_scr_top;
                g_scr_col = 0;
                const int next = g_scr_row + 1 >= rows ? g_scr_top : g_scr_row + 1;
                if (g_scr_strip) g_scr_len[g_scr_row] = (uint16_t)cols;   // the desktop drew there meanwhile
                scr_wipe(g_scr_row); if (!g_scr_strip) scr_wipe(next);
            } else if (b[i] != '\r' && g_scr_col < cols) {
                scr_cell(g_scr_col++, g_scr_row, b[i], 0xE0E0E0);
                g_scr_len[g_scr_row] = (uint16_t)g_scr_col;
            }
        }
    }
    __asm__ __volatile__("sfence" ::: "memory");
    __atomic_store_n(&g_scr_busy, 0u, __ATOMIC_RELEASE);
}

// flush the early fb writes to the display - tries both wbinvd and sfence
static void early_fb_flush() {
    __asm__ __volatile__("wbinvd" ::: "memory");
}

// multiboot2 to multiboot1 compatibility shim.
// It converts the mb2 tagged info into a static multiboot_info_t, so the existing kernel code
// works unchanged with either boot protocol.
static multiboot_info_t mb2_compat_info;
static char mb2_cmdline_buf[512];   // owned copy of the mb2 cmdline tag
// buffer for converted mb1-format mmap entries (each 24 bytes, room for 170)
static uint8_t mb2_mmap_buf[4096];

// every gop handle the efi loader saw (mb2 tag 0x4B52). logged to KURONO.LOG and,
// for distinct extras, registered as additional display outputs.
struct GopSeen { uint64_t base, size; uint32_t w, h, pitch; uint8_t fmt, flags, idx; };
static GopSeen g_gop_seen[6];
static int     g_gop_seen_n = 0;

// the EFI setup loader passes the base kernel as an MB2 module (tag 3): the installer
// writes those bytes as \KURONO.ELF, so the ISO holds the base kernel once. physical,
// 0/0 when no module was passed, as on every normal boot.
extern "C" {
uint64_t g_kernel_module_phys = 0;
uint64_t g_kernel_module_len  = 0;
uint64_t g_wall_module_phys = 0, g_wall_module_len = 0;
}

static void convert_mb2_to_mb1(uint64_t mb_addr) {
    // mb2 boot info starts with: uint32_t total_size, uint32_t reserved
    // then tags follow, each 8-byte aligned
    uint8_t* base = (uint8_t*)(uintptr_t)mb_addr;
    uint32_t total_size = *(uint32_t*)base;
    uint8_t* tag = base + 8;
    uint8_t* end = base + total_size;

    for (int i = 0; i < (int)sizeof(mb2_compat_info); i++)
        ((uint8_t*)&mb2_compat_info)[i] = 0;

    while (tag < end) {
        uint32_t type = *(uint32_t*)tag;
        uint32_t size = *(uint32_t*)(tag + 4);
        if (type == 0 || size < 8) break; // end tag or malformed

        switch (type) {
            case 1: { // boot command line
                // copy it into kernel static memory like the mmap below. the mb1
                // cmdline field is 32-bit, and the efi loader (a 100 mb image) is
                // often loaded above 4 gb, so a raw pointer to its tag truncated
                // to garbage and every efi boot ran with an EMPTY cmdline.
                const char* cs = (const char*)(tag + 8);
                uint32_t cn = 0;
                while (cn + 1 < sizeof(mb2_cmdline_buf) && cn + 8 < size && cs[cn]) {
                    mb2_cmdline_buf[cn] = cs[cn]; cn++;
                }
                mb2_cmdline_buf[cn] = 0;
                mb2_compat_info.flags |= (1u << 2);
                mb2_compat_info.cmdline = (uint32_t)KernelPhysOf(mb2_cmdline_buf);
                break;
            }
            case WORK_TAG: // this kernel is a test guest (system/workagent.h)
                if (size >= 24) WorkAgent::SetTag(*(uint64_t*)(tag + 8), *(uint32_t*)(tag + 16), *(uint32_t*)(tag + 20));
                break;
            case 0x4B57: // setup wallpaper pack
                if (size == 16) {
                    uint32_t start = *(uint32_t*)(tag + 8), end = *(uint32_t*)(tag + 12);
                    if (start && end > start && end - start == 1440u * 900 * 3 * 12) {
                        g_wall_module_phys = start;
                        g_wall_module_len = end - start;
                    }
                }
                break;
            case 3: { // module: the setup loader's base kernel image
                // {u32 type, u32 size, u32 mod_start, u32 mod_end, char string[]}
                if (size >= 16) {
                    uint32_t ms = *(uint32_t*)(tag + 8);
                    uint32_t me = *(uint32_t*)(tag + 12);
                    if (me > ms) {
                        g_kernel_module_phys = ms;
                        g_kernel_module_len  = (uint64_t)me - ms;
                    }
                }
                break;
            }
            case 12: // efi64 system table pointer: this is a uefi boot
                BootAcpi::SetEfiBoot();
                if (size >= 16) BootAcpi::SetSystemTable(*(uint64_t*)(tag + 8));
                break;
            case 14:  // acpi 1.0 rsdp copy
            case 15:  // acpi 2.0+ rsdp copy
                BootAcpi::SetRsdp(tag + 8, size - 8);
                break;
            case 0x4B41:  // both acpi table sets: pre- and post-ExitBootServices
                BootAcpi::SetDualTag(tag, size);
                break;
            case 4: { // basic memory info
                mb2_compat_info.flags |= (1u << 0);
                mb2_compat_info.mem_lower = *(uint32_t*)(tag + 8);
                mb2_compat_info.mem_upper = *(uint32_t*)(tag + 12);
                break;
            }
            case 6: { // memory map
                // convert mb2 mmap entries to mb1 format in our static buffer
                // mb2 entry: {u64 base, u64 length, u32 type, u32 reserved} = variable size
                // mb1 entry: {u32 size=20, u64 base, u64 length, u32 type} = 24 bytes
                uint32_t entry_size = *(uint32_t*)(tag + 8);
                if (entry_size == 0) entry_size = 24; // sane default
                uint8_t* src = tag + 16;
                uint8_t* src_end = tag + size;
                uint8_t* dst = mb2_mmap_buf;
                uint8_t* dst_end = mb2_mmap_buf + sizeof(mb2_mmap_buf);
                while (src + entry_size <= src_end && dst + 24 <= dst_end) {
                    uint64_t mbase  = *(uint64_t*)(src + 0);
                    uint64_t mlen   = *(uint64_t*)(src + 8);
                    uint32_t mtype  = *(uint32_t*)(src + 16);
                    // write mb1-format entry: size(4) + base(8) + length(8) + type(4)
                    *(uint32_t*)(dst + 0)  = 20;    // size of rest
                    *(uint64_t*)(dst + 4)  = mbase;
                    *(uint64_t*)(dst + 12) = mlen;
                    *(uint32_t*)(dst + 20) = mtype;
                    src += entry_size;
                    dst += 24;
                }
                mb2_compat_info.flags |= (1u << 6);
                mb2_compat_info.mmap_addr = (uint32_t)KernelPhysOf(mb2_mmap_buf);
                mb2_compat_info.mmap_length = (uint32_t)(dst - mb2_mmap_buf);
                break;
            }
            case 8: { // framebuffer info
                mb2_compat_info.flags |= (1u << 12);
                mb2_compat_info.framebuffer_addr  = *(uint64_t*)(tag + 8);
                mb2_compat_info.framebuffer_pitch  = *(uint32_t*)(tag + 16);
                mb2_compat_info.framebuffer_width  = *(uint32_t*)(tag + 20);
                mb2_compat_info.framebuffer_height = *(uint32_t*)(tag + 24);
                mb2_compat_info.framebuffer_bpp    = *(uint8_t*)(tag + 28);
                mb2_compat_info.framebuffer_type   = *(uint8_t*)(tag + 29);
                break;
            }
            case 0x4B52: { // per-gop-handle record from the efi loader
                if (size >= 40 && g_gop_seen_n < 6) {
                    GopSeen& g = g_gop_seen[g_gop_seen_n++];
                    g.base  = *(uint64_t*)(tag + 8);
                    g.size  = *(uint64_t*)(tag + 16);
                    g.w     = *(uint32_t*)(tag + 24);
                    g.h     = *(uint32_t*)(tag + 28);
                    g.pitch = *(uint32_t*)(tag + 32);
                    g.fmt   = tag[36];
                    g.flags = tag[37];
                    g.idx   = tag[38];
                }
                break;
            }
            // module tags (type 3) have a variable format, so they are skipped.
            // The boot loader name (type 2) and the like are not needed.
        }

        // advance to next tag (8-byte aligned)
        uint32_t advance = (size + 7u) & ~7u;
        tag += advance;
    }

    // reserve the setup loader's base kernel module. it was EfiLoaderData, so the map calls
    // its pages available; split the covering mb1 entry into before, reserved and after. the pmm then
    // keeps those frames until the installer writes them.
    for (int walls = 0; walls < 2; ++walls) {
        uint64_t& len = walls ? g_wall_module_len : g_kernel_module_len;
        if (!len) continue;
        if (!(mb2_compat_info.flags & (1u << 6))) { len = 0; continue; }
        uint64_t mlo = walls ? g_wall_module_phys : g_kernel_module_phys;
        uint64_t mhi = mlo + len;
        static uint8_t split[4096];
        uint8_t* s = mb2_mmap_buf;
        uint8_t* send = mb2_mmap_buf + mb2_compat_info.mmap_length;
        uint8_t* d = split;
        uint8_t* dend = split + sizeof(split);
        bool truncated = false;
        while (s + 24 <= send) {
            uint64_t ebase = *(uint64_t*)(s + 4);
            uint64_t elen  = *(uint64_t*)(s + 12);
            uint32_t etype = *(uint32_t*)(s + 20);
            uint64_t eend  = ebase + elen;
            if (!(ebase < mhi && eend > mlo)) {          // no overlap: copy as is
                if (d + 24 > dend) { truncated = true; break; }
                for (int k = 0; k < 24; k++) d[k] = s[k];
                d += 24;
            } else {
                if (ebase < mlo) {                       // part before the module
                    if (d + 24 > dend) { truncated = true; break; }
                    *(uint32_t*)(d + 0)  = 20;
                    *(uint64_t*)(d + 4)  = ebase;
                    *(uint64_t*)(d + 12) = mlo - ebase;
                    *(uint32_t*)(d + 20) = etype;
                    d += 24;
                }
                uint64_t rlo = ebase > mlo ? ebase : mlo;
                uint64_t rhi = eend  < mhi ? eend  : mhi;
                if (d + 24 > dend) { truncated = true; break; }
                *(uint32_t*)(d + 0)  = 20;
                *(uint64_t*)(d + 4)  = rlo;
                *(uint64_t*)(d + 12) = rhi - rlo;
                *(uint32_t*)(d + 20) = 2;                // reserved
                d += 24;
                if (eend > mhi) {                        // part after the module
                    if (d + 24 > dend) { truncated = true; break; }
                    *(uint32_t*)(d + 0)  = 20;
                    *(uint64_t*)(d + 4)  = mhi;
                    *(uint64_t*)(d + 12) = eend - mhi;
                    *(uint32_t*)(d + 20) = etype;
                    d += 24;
                }
            }
            s += 24;
        }
        if (!truncated) {
            uint32_t n = (uint32_t)(d - split);
            for (uint32_t k = 0; k < n; k++) mb2_mmap_buf[k] = split[k];
            mb2_compat_info.mmap_length = n;
            SerialLogger::Log(walls ? "[module] reserved wallpapers 0x" : "[module] reserved base kernel 0x");
            SerialLogger::LogHex64(mlo);
            SerialLogger::Log("-0x");
            SerialLogger::LogHex64(mhi);
            SerialLogger::Log(" (");
            SerialLogger::LogDec((uint32_t)(len >> 20));
            SerialLogger::Log(" mb)\r\n");
        } else {
            len = 0;
            SerialLogger::Log("[module] WARNING: mmap split overflow, pages not reserved\r\n");
        }
    }
}

// kinit self-test runner kernel-process. spawned (when kurono.kinit.test is set)
// after the desktop is up; it runs the bounded scenarios off the gui loop, logs
// PASS/FAIL to serial, and optionally powers off for headless ci.
static volatile bool g_kinit_test_poweroff = false;
[[noreturn]] static void kinit_selftest_entry() {
    // let the desktop + the kinit boot scenarios settle a moment first.
    Scheduler::SleepMs(2500);
    KInit::RunSelfTests();
    if (g_kinit_test_poweroff) {
        SerialLogger::Log("[kinit-test] powering off (kurono.kinit.poweroff)\r\n");
        HAL::PowerOff();
    }
    for (;;) Scheduler::SleepMs(60000);
}

// the videos and music in the MEDIA folder of the KURONO partition.
extern bool g_media_music_first;
static bool g_media = true;

struct MediaCount { int music, video, other, failed; };

// MEDIA/<sub>/<name> becomes /home/user/Music or Videos/<sub>/<name>, by its ending
static void media_add(void* ctx, const char* rel, uint32_t first, uint32_t size) {
    MediaCount* n = (MediaCount*)ctx;
    static const char* const audio[] = { "mp3", "flac", "ogg", "oga", "m4a", "aac", "wav", "opus", "wma" };
    static const char* const video[] = { "mp4", "mkv", "webm", "mov", "avi", "m4v", "kvid", "kvd" };
    const char* dot = nullptr;
    for (const char* p = rel; *p; p++) if (*p == '.') dot = p + 1;
    int kind = 0;
    auto is = [&](const char* e) { const char* a = dot; while (*a && *e && (*a | 32) == *e) { a++; e++; } return !*a && !*e; };
    if (dot) {
        for (const char* e : audio) if (is(e)) kind = 1;
        for (const char* e : video) if (is(e)) kind = 2;
    }
    if (!kind) { n->other++; return; }
    static char path[1100];
    int k = 0;
    for (const char* p = kind == 1 ? "/home/user/Music/" : "/home/user/Videos/"; *p; p++) path[k++] = *p;
    for (const char* p = rel; *p && k < (int)sizeof(path) - 1; p++) path[k++] = *p;
    path[k] = 0;
    for (int i = k - 1; i > 0; i--) if (path[i] == '/') { path[i] = 0; KVFS::Mkdirs(path); path[i] = '/'; break; }
    if (KVFS::WriteMediaFile(path, first, size) != 0) { n->failed++; return; }
    if (kind == 1) n->music++; else n->video++;
}

static void seed_media() {
    MediaCount n = { 0, 0, 0, 0 };
    int r = DiskLog::MediaScan(media_add, &n);
    if (r == -2) { SerialLogger::Log("[media] no MEDIA folder on the KURONO partition\r\n"); return; }
    if (r < 0) SerialLogger::Log("[media] the MEDIA folder could not be read to the end\r\n");
    SerialLogger::Log("[media] MEDIA: "); SerialLogger::LogDec(n.music);
    SerialLogger::Log(" music, "); SerialLogger::LogDec(n.video);
    SerialLogger::Log(" video, "); SerialLogger::LogDec(n.other);
    SerialLogger::Log(" of another kind, "); SerialLogger::LogDec(n.failed);
    SerialLogger::Log(" not added (a file of that name exists)\r\n");
}

// live wallpaper supervisor: runs /usr/bin/kwallpaperd while an output has a live wallpaper and
// restarts it with back-off. it exits when nothing is left to play, so a static desktop has
// no daemon or ring memory. a crash only loses the animation.
[[noreturn]] static void livewp_runner_entry() {
    Scheduler::SleepMs(1500);   // the desktop paints its static wallpaper first
    int fails = 0;
    for (;;) {
        if (!LiveWP::AnyLive() && !LiveWP::ScanWanted()) { Scheduler::SleepMs(400); continue; }
        Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kwallpaperd", "kwallpaperd");
        if (!p) { SerialLogger::Log("[livewp] kwallpaperd load FAILED\r\n"); Scheduler::SleepMs(15000); continue; }
        LiveWP::SetOwner(p->address_space);
        const char* av[4] = { "kwallpaperd", nullptr, nullptr, nullptr };
        int ac = 1;   // the daemon cannot read the boot line itself
        if (boot_has_token(Kos::Cmdline(), "kurono.livewp.pool=0")) av[ac++] = "--nopool";
        if (boot_has_token(Kos::Cmdline(), "kurono.livewp.lazyscan=0")) av[ac++] = "--linger";
        const char* envp[] = { "PATH=/usr/bin:/bin", "HOME=/home/user", nullptr };
        uint64_t t0 = Timer::GetRealMs64();
        int rc;
        if (Userspace::CanSpawnDetached()) {
            DetachedHandle h;
            int sr = Userspace::SpawnDetached(p, av, envp, 0, 0, &h);
            SerialLogger::Log("[livewp] kwallpaperd spawned rc="); SerialLogger::LogDec(sr); SerialLogger::Log("\r\n");
            if (sr < 0) { LiveWP::OwnerGone(); Scheduler::SleepMs(5000); continue; }
            Scheduler::SleepMs(3000);
            // the daemon keeps its leader thread: process liveness alone, so the
            // syscall gate closes as soon as it is gone (no 3 s grace)
            while (Userspace::DetachedAlive(h)) Scheduler::SleepMs(400);
            rc = Userspace::ReapDetached(h);
        } else {
            rc = Userspace::RunProcessWithArgs(p, av, envp);
        }
        LiveWP::OwnerGone();
        SerialLogger::Log("[livewp] kwallpaperd exited rc="); SerialLogger::LogDec(rc);
        SerialLogger::Log(" after_ms="); SerialLogger::LogDec((int)(Timer::GetRealMs64() - t0)); SerialLogger::Log("\r\n");
        // a clean exit (nothing to play, or a source it cannot open) waits for a
        // config change; a crash backs off 1, 2, 4 .. 32 s.
        if (rc == 0 || rc == 3) { fails = 0; Scheduler::SleepMs(rc == 3 ? 5000 : 500); continue; }
        if (fails < 5) fails++;
        Scheduler::SleepMs(1000u << fails);
    }
}

// ring-3 audio daemon supervisor (kurono.r3audio=1). spawns /usr/bin/audiod and
// restarts it if it ever exits - a crash in the daemon costs the pulse clients
// their connection, never the kernel.
static bool g_r3audiotest = false;   // kurono.r3audiotest=1: audiod plays a tone through its own socket (pulsetest.c)
[[noreturn]] static void r3audio_runner_entry() {
    // started from a sleeping kernel proc, never at boot: a ring-3 process launched before the gui
    // starves kernel procs. with an ap online the daemon runs on the aps via SpawnDetached, so it
    // starts right away instead of after the proc wakes late.
    if (Userspace::CanSpawnDetached()) {
        for (int attempt = 0; attempt < 8; attempt++) {
            Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/audiod", "audiod");
            if (!p) { SerialLogger::Log("[r3audio] load FAILED\r\n"); break; }
            R3Audio::SetOwner(p->address_space);
            const char* av[] = { "audiod", g_r3audiotest ? "selftest" : nullptr, nullptr };
            const char* envp[] = { "PATH=/usr/bin", nullptr };
            DetachedHandle h;
            int sr = Userspace::SpawnDetached(p, av, envp, 0, 0, &h);
            SerialLogger::Log("[r3audio] spawned detached rc=");
            SerialLogger::LogDec(sr);
            SerialLogger::Log(" t=");
            SerialLogger::LogDec((int)Timer::GetRealMs64());
            SerialLogger::Log("\r\n");
            if (sr < 0) break;
            // the leader may end on its own thread while a worker serves: the daemon
            // counts as up while its heartbeat reaches the broker.
            Scheduler::SleepMs(3500);
            while (Userspace::DetachedAlive(h) || R3Audio::DaemonAlive()) Scheduler::SleepMs(2000);
            SerialLogger::Log("[r3audio] daemon stopped answering, restarting\r\n");
            int rc = Userspace::ReapDetached(h);
            SerialLogger::Log("[r3audio] audiod exited rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
            Scheduler::SleepMs(1000);
        }
        for (;;) Scheduler::SleepMs(60000);
    }
    Scheduler::SleepMs(1500);
    for (int attempt = 0; attempt < 8; attempt++) {
        SerialLogger::Log("[r3audio] launching /usr/bin/audiod\r\n");
        Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/audiod", "audiod");
        if (!p) { SerialLogger::Log("[r3audio] load FAILED\r\n"); break; }
        R3Audio::SetOwner(p->address_space);
        const char* av[] = { "audiod", g_r3audiotest ? "selftest" : nullptr, nullptr };
        const char* envp[] = { "PATH=/usr/bin", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[r3audio] audiod exited rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
        // RunProcessWithArgs frames are per-cpu: another ring-3 launcher (firefox) on the same
        // cpu can longjmp back here while the daemon is still running. only restart a dead one.
        Scheduler::SleepMs(3500);
        if (R3Audio::DaemonAlive()) {
            SerialLogger::Log("[r3audio] daemon still alive, supervising\r\n");
            while (R3Audio::DaemonAlive()) Scheduler::SleepMs(2000);
            SerialLogger::Log("[r3audio] daemon stopped answering, restarting\r\n");
        }
        Scheduler::SleepMs(1000);
    }
    for (;;) Scheduler::SleepMs(60000);
}

// ring-3 wake-latency probe (kurono.irqlat=1): an interrupt must wake a userspace
// thread with bounded latency. it runs in its own kernel proc after the desktop
// settles. kurono.irqlat.busy=N runs N busy threads while one blocks.
static int g_irqlat_busy = -1;   // -1 = the old single-thread probe
static int g_irqlat_secs = 8;
static int g_irqlat_mode = 0;
[[noreturn]] static void irqlat_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/irqlat", "irqlat");
    if (!p) {
        SerialLogger::Log("[irqlat] load FAILED\r\n");
    } else if (g_irqlat_busy >= 0) {
        char b1[8], b2[8], b3[8];
        int v = g_irqlat_busy, k = 0;
        if (!v) b1[k++] = '0';
        while (v) { b1[k++] = (char)('0' + v % 10); v /= 10; }
        char a1[8]; int n1 = 0; while (k) a1[n1++] = b1[--k]; a1[n1] = 0;
        v = g_irqlat_secs; k = 0; if (!v) b2[k++] = '0';
        while (v) { b2[k++] = (char)('0' + v % 10); v /= 10; }
        char a2[8]; int n2 = 0; while (k) a2[n2++] = b2[--k]; a2[n2] = 0;
        v = g_irqlat_mode; k = 0; if (!v) b3[k++] = '0';
        while (v) { b3[k++] = (char)('0' + v % 10); v /= 10; }
        char a3[8]; int n3 = 0; while (k) a3[n3++] = b3[--k]; a3[n3] = 0;
        const char* av[] = { "irqlat", a1, a2, a3, nullptr };
        const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[irqlat] contention runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    } else {
        const char* av[] = { "irqlat", nullptr };
        const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[irqlat] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// cpu scaling probe runner (kurono.smpscale=N, N = max threads, 1 = the cpu
// count the program is told). runs /usr/bin/smpscale once, a few seconds after
// boot so the desktop has settled; it prints SMPSCALE lines to com1.
static int g_smpscale_threads = 0;
[[noreturn]] static void straytest_entry() {   // kurono.straytest=1
    Scheduler::SleepMs(3000);
    HAL::StrayVectorSelfTest();
    for (;;) Scheduler::SleepMs(60000);
}

[[noreturn]] static void smpscale_runner_entry() {
    Scheduler::SleepMs(4000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/smpscale", "smpscale");
    if (!p) {
        SerialLogger::Log("[smpscale] load FAILED\r\n");
    } else {
        char nb[8]; int k = 0; int v = g_smpscale_threads;
        if (v > 1) { char t[8]; int m = 0; while (v && m < 7) { t[m++] = (char)('0' + v % 10); v /= 10; } while (m) nb[k++] = t[--m]; }
        nb[k] = 0;
        const char* av[] = { "smpscale", k ? nb : nullptr, nullptr };
        const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[smpscale] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// posix_spawn of a static elf64 runner (kurono.spawntest=1). runs the ring-3
// repro once in its own kernel process and logs its exit code; the repro itself
// prints the [spawntest] case/DONE lines to stderr.
[[noreturn]] static void spawntest_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/spawntest", "spawntest");
    if (!p) {
        SerialLogger::Log("[spawntest] load FAILED\r\n");
    } else {
        const char* av[] = { "spawntest", nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[spawntest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// open-items checks runner (kurono.opentest=1, kurono.opentest.secs=N for the poll cases).
// the ring-3 program prints [opentest] lines to stderr and DONE pass/fail.
static char g_opentest_secs[8] = {0};
// kurono.pollrestart=N[,kind]: what a PARKED poll costs while it waits. the
// parked poll re-runs its syscall from the timer backstop (page-faulting
// [ffcount] pollstat= entries that never reach user space), and this probe
// measures the ring-0 cpu that costs with getrusage while it parks.
// kind: pipe (default) | eventfd (covered, event-woken) | timerfd (never fires).
static int  g_pollrestart_secs = 10;
static char g_pollrestart_kind[16] = "pipe";
[[noreturn]] static void pollrestart_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/pollrestart", "pollrestart");
    if (!p) {
        SerialLogger::Log("[pollrestart] load FAILED\r\n");
    } else {
        char nb[8];
        int v = g_pollrestart_secs, k = 0;
        if (!v) nb[k++] = '0';
        while (v) { nb[k++] = (char)('0' + v % 10); v /= 10; }
        char a1[8]; int n1 = 0; while (k) a1[n1++] = nb[--k]; a1[n1] = 0;
        const char* av[] = { "pollrestart", a1, g_pollrestart_kind, nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        uint64_t r0 = LinuxSyscall::PollRestartCount();
        uint64_t u0 = LinuxSyscall::PollRestartUs();
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        uint64_t r1 = LinuxSyscall::PollRestartCount();
        uint64_t u1 = LinuxSyscall::PollRestartUs();
        SerialLogger::Log("[pollrestart] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log(" parked_restarts=");
        SerialLogger::LogDec((int)(r1 - r0));
        SerialLogger::Log(" restart_us=");
        SerialLogger::LogDec((int)(u1 - u0));
        SerialLogger::Log(" kind=");
        SerialLogger::Log(g_pollrestart_kind);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.sysbench=N: per-call cost of the syscall entry fast paths. it loops each hot
// syscall N times from a user program and prints ns/call to com1.
static long g_sysbench_n = 200000;
[[noreturn]] static void sysbench_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/sysbench", "sysbench");
    if (!p) {
        SerialLogger::Log("[sysbench] load FAILED\r\n");
    } else {
        char nb[16]; int k = 0; long v = g_sysbench_n > 0 ? g_sysbench_n : 1;
        while (v) { nb[k++] = (char)('0' + v % 10); v /= 10; }
        char a1[16]; int n1 = 0; while (k) a1[n1++] = nb[--k]; a1[n1] = 0;
        const char* av[] = { "sysbench", a1, nullptr };
        Hyper::LogCounts("before sysbench");
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        Hyper::LogCounts("after sysbench");
        SerialLogger::Log("[sysbench] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.lotest=1: af_inet loopback and server checks. kurono.lotest.net=1 then
// serves 0.0.0.0:8080 to the outside. [lotest] lines, DONE pass/fail.
static bool g_lotest_net = false;
[[noreturn]] static void lotest_runner_entry() {
    Scheduler::SleepMs(3000);
    for (int i = 0; g_lotest_net && i < 100 && !TCPStack::GetIP(); i++) Scheduler::SleepMs(200);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/lotest", "lotest");
    if (!p) {
        SerialLogger::Log("[lotest] load FAILED\r\n");
    } else {
        const char* av[] = { "lotest", g_lotest_net ? "net" : nullptr, nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[lotest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

static char g_mictest_mode[32] = {0};
static char g_ffproftest[64] = {0};
static bool g_privacytest = false;
static char g_ml_path[64];
static char g_ml_args[128];
static volatile int g_ml_done = 1;
static volatile int g_ml_rc = 0;

[[noreturn]] static void mictest_launcher_entry() {
    Process* p = ElfLoader::LoadELF64FromVFS(g_ml_path, "mictest");
    if (!p) {
        SerialLogger::Log("[mictest] load FAILED ");
        SerialLogger::Log(g_ml_path);
        SerialLogger::Log("\r\n");
        g_ml_rc = -1;
    } else {
        char ab[128];
        int n = 0;
        for (const char* q = g_ml_args; *q && n < (int)sizeof(ab) - 1; q++) ab[n++] = *q;
        ab[n] = 0;
        char* av[8]; int ac = 0;
        av[ac++] = (char*)"mictest";
        char* q = ab;
        while (*q && ac < 7) {
            while (*q == ' ') q++;
            if (!*q) break;
            av[ac++] = q;
            while (*q && *q != ' ') q++;
            if (*q) *q++ = 0;
        }
        av[ac] = nullptr;
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        g_ml_rc = Userspace::RunProcessWithArgs(p, (const char* const*)av, envp);
        SerialLogger::Log("[mictest] program rc=");
        SerialLogger::LogDec(g_ml_rc);
        SerialLogger::Log(" args=");
        SerialLogger::Log(g_ml_args);
        SerialLogger::Log("\r\n");
    }
    g_ml_done = 1;
    for (;;) Scheduler::SleepMs(60000);
}

static void mic_start(const char* path, const char* args) {
    int n = 0;
    for (; path[n] && n < (int)sizeof(g_ml_path) - 1; n++) g_ml_path[n] = path[n];
    g_ml_path[n] = 0;
    n = 0;
    for (; args[n] && n < (int)sizeof(g_ml_args) - 1; n++) g_ml_args[n] = args[n];
    g_ml_args[n] = 0;
    g_ml_done = 0;
    g_ml_rc = -99;
    Scheduler::SpawnKernelProcess("mictest-run", mictest_launcher_entry,
                                  PRIO_NORMAL, 64, 32 * 1024);
}

static bool mic_wait_done(int ms) {
    for (int i = 0; i < ms / 10; i++) {
        if (g_ml_done) return true;
        Scheduler::SleepMs(10);
    }
    return g_ml_done != 0;
}

static bool mic_wait_pending(int ms) {
    for (int i = 0; i < ms / 10; i++) {
        if (MicPrivacy::Answers().Asking()) return true;
        if (g_ml_done) return false;
        Scheduler::SleepMs(10);
    }
    return MicPrivacy::Answers().Asking();
}

static void mic_answer(int choice) {
    Privacy::Question q;
    if (MicPrivacy::Answers().Get(&q)) MicPrivacy::Answers().Answer(q.id, choice);
}

static bool meq(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static bool has_text(const char* s, const char* needle) {
    if (!s || !needle) return false;
    for (; *s; s++) {
        const char* a = s; const char* b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return true;
    }
    return false;
}

static bool mic_result(const char* path, char* out, int cap) {
    if (out && cap > 0) out[0] = 0;
    if (out && cap > 0) {
        int n = KVFS::ReadFile(path, out, (uint32_t)cap - 1);
        if (n <= 0) { out[0] = 0; return false; }
        if (n >= cap) n = cap - 1;
        out[n] = 0;
    }
    return true;
}

static bool mictest_run(const char* mode) {
    char res[256];
    bool pass = false;
    SerialLogger::Log("[mictest] start mode="); SerialLogger::Log(mode); SerialLogger::Log("\r\n");
    if (meq(mode, "basic")) {
        mic_start("/usr/bin/mictest", "rec 1200 /home/user/mr_basic");
        bool asked = mic_wait_pending(5000);
        if (asked) mic_answer(1);
        mic_wait_done(6000);
        bool ok = mic_result("/home/user/mr_basic", res, sizeof(res));
        pass = asked && g_ml_rc == 0;
        SerialLogger::Log("[mictest] basic asked="); SerialLogger::LogDec(asked ? 1 : 0);
        SerialLogger::Log(" rc="); SerialLogger::LogDec(g_ml_rc);
        SerialLogger::Log(" res="); SerialLogger::Log(ok ? res : "(none)");
        SerialLogger::Log("\r\n");
    } else if (meq(mode, "mouse")) {
        // the rig holds the left button down on "Allow once" before the question
        // comes up, lets go and clicks at once, and once more 3 s later: only that
        // last click counts
        int w = Graphics::GetWidth(), h = Graphics::GetHeight();
        SerialLogger::Log("[mictest] mouse at "); SerialLogger::LogDec(w / 2 - 81);
        SerialLogger::Log(" "); SerialLogger::LogDec(h / 2 + 56);
        SerialLogger::Log(" of "); SerialLogger::LogDec(w); SerialLogger::Log(" "); SerialLogger::LogDec(h);
        SerialLogger::Log("\r\n");
        Scheduler::SleepMs(2500);
        const bool down = Mouse::IsLeftDown();
        KVFS::WriteFile("/home/user/mic_mouse", EmbeddedUserprogs::MicTestData(), EmbeddedUserprogs::MicTestSize());
        KVFS::Chmod("/home/user/mic_mouse", 0755);
        mic_start("/home/user/mic_mouse", "rec 300 /home/user/mr_mouse");
        bool asked = mic_wait_pending(5000);
        Scheduler::SleepMs(2500);                    // the first click is over
        bool still = MicPrivacy::Answers().Asking();
        mic_wait_done(8000);
        mic_result("/home/user/mr_mouse", res, sizeof(res));
        pass = down && asked && still && has_text(res, "bytes=");
        SerialLogger::Log("[mictest] mouse down="); SerialLogger::LogDec(down ? 1 : 0);
        SerialLogger::Log(" asked="); SerialLogger::LogDec(asked ? 1 : 0);
        SerialLogger::Log(" still_open_after_first_click="); SerialLogger::LogDec(still ? 1 : 0);
        SerialLogger::Log(" then clicked: "); SerialLogger::Log(res); SerialLogger::Log("\r\n");
    } else if (meq(mode, "offrecord")) {
        mic_start("/usr/bin/mictest", "rec 2600 /home/user/mr_off");
        bool asked = mic_wait_pending(5000);
        if (asked) mic_answer(1);
        Scheduler::SleepMs(700);
        MicPrivacy::SetEnabled(false);
        Scheduler::SleepMs(1200);
        MicPrivacy::SetEnabled(true);
        mic_wait_done(6000);
        bool ok = mic_result("/home/user/mr_off", res, sizeof(res));
        pass = asked && ok && has_text(res, "killed=1") && has_text(res, "after_kill=0");
        SerialLogger::Log("[mictest] offrecord res="); SerialLogger::Log(ok ? res : "(none)");
        SerialLogger::Log("\r\n");
    } else if (meq(mode, "askA")) {
        mic_start("/usr/bin/mictest", "rec 2000 /home/user/mr_A");
        bool askedA = mic_wait_pending(5000);
        MicPrivacy::SetEnabled(false);   // off cancels A's pending request
        Scheduler::SleepMs(300);
        MicPrivacy::SetEnabled(true);
        mic_wait_done(5000);
        char ra[128]; bool oka = mic_result("/home/user/mr_A", ra, sizeof(ra));
        mic_start("/home/user/mictestB", "rec 1200 /home/user/mr_B");
        bool askedB = mic_wait_pending(5000);
        if (askedB) mic_answer(1);
        mic_wait_done(6000);
        char rb[128]; bool okb = mic_result("/home/user/mr_B", rb, sizeof(rb));
        pass = askedA && askedB && oka && okb && has_text(ra, "error=1") &&
               has_text(rb, "killed=0") && g_ml_rc == 0;
        SerialLogger::Log("[mictest] askA A="); SerialLogger::Log(oka ? ra : "(none)");
        SerialLogger::Log(" B="); SerialLogger::Log(okb ? rb : "(none)");
        SerialLogger::Log(" B_rc="); SerialLogger::LogDec(g_ml_rc);
        SerialLogger::Log("\r\n");
    } else if (meq(mode, "once")) {
        mic_start("/usr/bin/mictest", "rec 800 /home/user/mr_once1");
        bool asked1 = mic_wait_pending(5000);
        if (asked1) mic_answer(1);
        mic_wait_done(5000);
        char r1[128]; bool ok1 = mic_result("/home/user/mr_once1", r1, sizeof(r1));
        int rc1 = g_ml_rc;
        mic_start("/usr/bin/mictest", "rec 500 /home/user/mr_once2");
        bool asked2 = mic_wait_pending(2500);
        if (asked2) mic_answer(3);
        mic_wait_done(5000);
        char r2[128]; bool ok2 = mic_result("/home/user/mr_once2", r2, sizeof(r2));
        pass = asked1 && ok1 && rc1 == 0 && asked2 && ok2 && has_text(r2, "error=1");
        SerialLogger::Log("[mictest] once asked1="); SerialLogger::LogDec(asked1 ? 1 : 0);
        SerialLogger::Log(" asked2="); SerialLogger::LogDec(asked2 ? 1 : 0);
        SerialLogger::Log(" rc1="); SerialLogger::LogDec(rc1);
        SerialLogger::Log(" B="); SerialLogger::Log(ok2 ? r2 : "(none)");
        SerialLogger::Log("\r\n");
    } else if (meq(mode, "trick")) {
        mic_start("/usr/bin/mictest", "trick");
        mic_wait_done(8000);
        char r[256]; bool ok = mic_result("/home/user/mr_trick", r, sizeof(r));
        pass = ok && g_ml_rc == 0 && has_text(r, "child=1") && has_text(r, "error=1");
        SerialLogger::Log("[mictest] trick res="); SerialLogger::Log(ok ? r : "(none)");
        SerialLogger::Log(" rc="); SerialLogger::LogDec(g_ml_rc); SerialLogger::Log("\r\n");
    } else if (meq(mode, "closerounds")) {
        mic_start("/usr/bin/mictest", "close_rounds");
        mic_wait_done(15000);
        Scheduler::SleepMs(1000);
        bool pend = MicPrivacy::Answers().Asking();
        pass = g_ml_rc == 0 && !pend;
        SerialLogger::Log("[mictest] closerounds rc="); SerialLogger::LogDec(g_ml_rc);
        SerialLogger::Log(" pending="); SerialLogger::LogDec(pend ? 1 : 0); SerialLogger::Log("\r\n");
    } else if (meq(mode, "config")) {
        mic_start("/usr/bin/mictest", "config");
        mic_wait_done(6000);
        char r[64]; bool ok = mic_result("/home/user/mr_config", r, sizeof(r));
        pass = g_ml_rc == 0 && ok && has_text(r, "PASS");
        SerialLogger::Log("[mictest] config rc="); SerialLogger::LogDec(g_ml_rc);
        SerialLogger::Log(" res="); SerialLogger::Log(ok ? r : "(none)"); SerialLogger::Log("\r\n");
    } else if (meq(mode, "duplex")) {
        mic_start("/usr/bin/mictest", "duplex 3500 /home/user/mr_duplex");
        bool asked = mic_wait_pending(6000);
        if (asked) mic_answer(1);
        mic_wait_done(9000);
        char r[128]; bool ok = mic_result("/home/user/mr_duplex", r, sizeof(r));
        pass = asked && g_ml_rc == 0;
        SerialLogger::Log("[mictest] duplex rc="); SerialLogger::LogDec(g_ml_rc);
        SerialLogger::Log(" res="); SerialLogger::Log(ok ? r : "(none)"); SerialLogger::Log("\r\n");
    } else if (meq(mode, "rec15") || meq(mode, "rec15deny")) {
        bool deny = meq(mode, "rec15deny");
        mic_start("/usr/bin/mictest", deny ? "rec15 600 /home/user/mr_rec15d" : "rec15 1200 /home/user/mr_rec15");
        bool asked = mic_wait_pending(6000);
        if (asked) mic_answer(deny ? 3 : 1);
        mic_wait_done(8000);
        char r[160];
        bool ok = mic_result(deny ? "/home/user/mr_rec15d" : "/home/user/mr_rec15", r, sizeof(r));
        pass = asked && ok && (deny ? has_text(r, "error=1") : (g_ml_rc == 0 && has_text(r, "peak=")));
        SerialLogger::Log("[mictest] rec15 asked="); SerialLogger::LogDec(asked ? 1 : 0);
        SerialLogger::Log(" deny="); SerialLogger::LogDec(deny ? 1 : 0);
        SerialLogger::Log(" res="); SerialLogger::Log(ok ? r : "(none)"); SerialLogger::Log("\r\n");
    } else if (meq(mode, "deny_twice")) {
        mic_start("/usr/bin/mictest", "deny_twice /home/user/mr_denytwice");
        bool asked = mic_wait_pending(5000);
        if (asked) mic_answer(3);
        mic_wait_done(7000);
        char r[96]; bool ok = mic_result("/home/user/mr_denytwice", r, sizeof(r));
        bool second_asked = MicPrivacy::Answers().Asking();
        pass = asked && !second_asked && g_ml_rc == 0 && ok && has_text(r, "second=1");
        SerialLogger::Log("[mictest] deny_twice asked="); SerialLogger::LogDec(asked ? 1 : 0);
        SerialLogger::Log(" second_asked="); SerialLogger::LogDec(second_asked ? 1 : 0);
        SerialLogger::Log(" res="); SerialLogger::Log(ok ? r : "(none)"); SerialLogger::Log("\r\n");
    } else if (meq(mode, "stall")) {
        mic_start("/usr/bin/mictest", "stall 1000 /home/user/mr_stall");
        bool asked = mic_wait_pending(5000);
        if (asked) mic_answer(1);
        mic_wait_done(9000);
        char r[160]; bool ok = mic_result("/home/user/mr_stall", r, sizeof(r));
        pass = asked && g_ml_rc == 0 && ok && has_text(r, "killed=0");
        SerialLogger::Log("[mictest] stall asked="); SerialLogger::LogDec(asked ? 1 : 0);
        SerialLogger::Log(" rc="); SerialLogger::LogDec(g_ml_rc);
        SerialLogger::Log(" res="); SerialLogger::Log(ok ? r : "(none)"); SerialLogger::Log("\r\n");
    } else if (meq(mode, "once_exit")) {
        char r[128];
        mic_start("/usr/bin/mictest", "once_exit /home/user/mr_once_child");
        bool asked = mic_wait_pending(5000);
        if (asked) mic_answer(1);
        mic_wait_done(5000);
        bool ok = false;
        for (int i = 0; i < 50 && !ok; i++) {
            if (mic_result("/home/user/mr_once_child", r, sizeof(r))) {
                if (has_text(r, "killed=0") || has_text(r, "killed=1")) ok = true;
                else Scheduler::SleepMs(100);
            } else Scheduler::SleepMs(100);
        }
        pass = asked && g_ml_rc == 0 && ok && has_text(r, "killed=1");
        SerialLogger::Log("[mictest] once_exit asked="); SerialLogger::LogDec(asked ? 1 : 0);
        SerialLogger::Log(" res="); SerialLogger::Log(ok ? r : "(none)"); SerialLogger::Log("\r\n");
    } else if (meq(mode, "bind")) {
        // user-writable path: Always is not stored; the second run asks again.
        char r[160];
        mic_start("/home/user/mictestB", "rec 400 /home/user/mr_bind1");
        bool a1 = mic_wait_pending(5000);
        if (a1) mic_answer(2);
        mic_wait_done(5000);
        bool ok1 = a1 && g_ml_rc == 0;
        mic_start("/home/user/mictestB", "rec 400 /home/user/mr_bind3");
        bool a2 = mic_wait_pending(2500);
        if (a2) mic_answer(3);
        mic_wait_done(5000);
        bool ok3 = mic_result("/home/user/mr_bind3", r, sizeof(r));
        bool ok2 = a2 && ok3 && has_text(r, "error=1");
        pass = ok1 && ok2;
        SerialLogger::Log("[mictest] bind a1="); SerialLogger::LogDec(a1 ? 1 : 0);
        SerialLogger::Log(" a2="); SerialLogger::LogDec(a2 ? 1 : 0);
        SerialLogger::Log(" res3="); SerialLogger::Log(ok3 ? r : "(none)"); SerialLogger::Log("\r\n");
    } else if (meq(mode, "revoke50")) {
        mic_start("/usr/bin/mictest", "play 5500 /home/user/mr_play");
        for (int i = 0; i < 50; i++) {
            Scheduler::SleepMs(70);
            MicPrivacy::SetEnabled(false);
            Scheduler::SleepMs(15);
            MicPrivacy::SetEnabled(true);
        }
        mic_wait_done(9000);
        char r[128]; bool ok = mic_result("/home/user/mr_play", r, sizeof(r));
        pass = g_ml_rc == 0 && ok && has_text(r, "play_sent=");
        SerialLogger::Log("[mictest] revoke50 rc="); SerialLogger::LogDec(g_ml_rc);
        SerialLogger::Log(" res="); SerialLogger::Log(ok ? r : "(none)"); SerialLogger::Log("\r\n");
    } else if (meq(mode, "none")) {
        mic_start("/usr/bin/mictest", "expect_err 5 /home/user/mr_none");
        bool saw = false;
        for (int i = 0; i < 800 && !g_ml_done; i++) {
            if (MicPrivacy::Answers().Asking()) saw = true;
            Scheduler::SleepMs(10);
        }
        char r[64]; bool ok = mic_result("/home/user/mr_none", r, sizeof(r));
        pass = g_ml_rc == 0 && !saw && ok && has_text(r, "error=5");
        SerialLogger::Log("[mictest] none rc="); SerialLogger::LogDec(g_ml_rc);
        SerialLogger::Log(" prompt="); SerialLogger::LogDec(saw ? 1 : 0);
        SerialLogger::Log(" res="); SerialLogger::Log(ok ? r : "(none)"); SerialLogger::Log("\r\n");
    } else if (meq(mode, "keys")) {
        // external helper: Enter/Tab before 700 ms must do nothing; then Enter
        // on the focused button
        mic_start("/usr/bin/mictest", "rec 1200 /home/user/mr_keys");
        bool asked = mic_wait_pending(5000);
        SerialLogger::Log("[mictest] keys_prompt="); SerialLogger::LogDec(asked ? 1 : 0); SerialLogger::Log("\r\n");
        Scheduler::SleepMs(1000);
        bool still = MicPrivacy::Answers().Asking();
        bool resolved = false;
        if (still) {
            for (int i = 0; i < 400 && !g_ml_done; i++) {
                if (!MicPrivacy::Answers().Asking()) { resolved = true; break; }
                Scheduler::SleepMs(10);
            }
        }
        if (!resolved && MicPrivacy::Answers().Asking()) mic_answer(3);
        mic_wait_done(5000);
        char r[128]; bool ok = mic_result("/home/user/mr_keys", r, sizeof(r));
        pass = asked && still && resolved && ok && has_text(r, "error=1");
        SerialLogger::Log("[mictest] keys ignored="); SerialLogger::LogDec(still ? 1 : 0);
        SerialLogger::Log(" resolved="); SerialLogger::LogDec(resolved ? 1 : 0);
        SerialLogger::Log(" rc="); SerialLogger::LogDec(g_ml_rc);
        SerialLogger::Log(" res="); SerialLogger::Log(ok ? r : "(none)"); SerialLogger::Log("\r\n");
    }
    SerialLogger::Log(pass ? "[mictest] PASS mode=" : "[mictest] FAIL mode=");
    SerialLogger::Log(mode); SerialLogger::Log("\r\n");
    return pass;
}

[[noreturn]] static void mictest_runner_entry() {
    Scheduler::SleepMs(3000);
    bool pass;
    if (meq(g_mictest_mode, "all")) {
        static const char* modes[] = { "basic", "offrecord", "askA", "once", "trick",
                                       "closerounds", "config", "duplex" };
        pass = true;
        for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
            if (!mictest_run(modes[i])) pass = false;
        }
        SerialLogger::Log(pass ? "[mictest] PASS mode=all\r\n"
                               : "[mictest] FAIL mode=all\r\n");
    } else {
        pass = mictest_run(g_mictest_mode);
    }
    for (;;) Scheduler::SleepMs(60000);
}

[[noreturn]] static void nltest_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/nltest", "nltest");
    if (!p) {
        SerialLogger::Log("[nltest] load FAILED\r\n");
    } else {
        const char* av[] = { "nltest", nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[nltest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

[[noreturn]] static void opentest_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/opentest", "opentest");
    if (!p) {
        SerialLogger::Log("[opentest] load FAILED\r\n");
    } else {
        const char* av[] = { "opentest", g_opentest_secs[0] ? g_opentest_secs : nullptr, nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[opentest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

static char g_kcast_rounds[16] = {0};
static char g_kcast_mode[16] = {0};
static char g_kcast_frames[16] = {0};
[[noreturn]] static void kcasttest_runner_entry() {
    Scheduler::SleepMs(6000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kcasttest", "kcasttest");
    if (!p) {
        SerialLogger::Log("[kcasttest] load FAILED\r\n");
    } else {
        const char* av[6]; int ai = 0;
        av[ai++] = "kcasttest";
        if (g_kcast_rounds[0]) { av[ai++] = "rounds"; av[ai++] = g_kcast_rounds; }
        else if (g_kcast_mode[0]) { av[ai++] = g_kcast_mode; if (g_kcast_frames[0]) av[ai++] = g_kcast_frames; }
        else if (g_kcast_frames[0]) { av[ai++] = "frames"; av[ai++] = g_kcast_frames; }
        av[ai] = nullptr;
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[kcasttest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.limtest=1: open-file and path limits
[[noreturn]] static void limtest_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/limtest", "limtest");
    if (!p) {
        SerialLogger::Log("[limtest] load FAILED\r\n");
    } else {
        const char* av[] = { "limtest", nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[limtest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.pulsefuzz=1: hostile pulse protocol fuzz, then a normal stream
[[noreturn]] static void pulsefuzz_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/pulsefuzz", "pulsefuzz");
    if (!p) {
        SerialLogger::Log("[pulsefuzz] load FAILED\r\n");
    } else {
        const char* av[] = { "pulsefuzz", nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[pulsefuzz] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.dbusfuzz=1: hostile dbus session bus fuzz, then a normal client
[[noreturn]] static void dbusfuzz_runner_entry() {
    for (int i = 0; i < 120 && DBusServer::ListenSd() < 0; i++) Scheduler::SleepMs(500);
    Scheduler::SleepMs(3000);
    Process* p = DBusServer::ListenSd() >= 0
        ? ElfLoader::LoadELF64FromVFS("/usr/bin/dbusfuzz", "dbusfuzz") : nullptr;
    if (!p) {
        SerialLogger::Log("[dbusfuzz] load FAILED (or no session bus)\r\n");
    } else {
        const char* av[] = { "dbusfuzz", nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user",
                               "XDG_RUNTIME_DIR=/system/run/user/1000",
                               "DBUS_SESSION_BUS_ADDRESS=unix:path=/system/run/user/1000/bus", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[dbusfuzz] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.wlfuzz=1: hostile wayland protocol fuzz, then a normal client
[[noreturn]] static void wlfuzz_runner_entry() {
    for (int i = 0; i < 120 && WaylandServer::ListenSd() < 0; i++) Scheduler::SleepMs(500);
    Scheduler::SleepMs(3000);
    Process* p = WaylandServer::ListenSd() >= 0
        ? ElfLoader::LoadELF64FromVFS("/usr/bin/wlfuzz", "wlfuzz") : nullptr;
    if (!p) {
        SerialLogger::Log("[wlfuzz] load FAILED (or no compositor)\r\n");
    } else {
        const char* av[] = { "wlfuzz", nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user",
                               "XDG_RUNTIME_DIR=/system/run/user/1000",
                               "WAYLAND_DISPLAY=wayland-0", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[wlfuzz] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.dvtest=1: data volume standard test, uid 0 then uid 1000
[[noreturn]] static void dvtest_runner_entry() {
    Scheduler::SleepMs(3000);
    int r1 = -1, r2 = -1;
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/dvtest", "dvtest");
    if (!p) {
        SerialLogger::Log("[dvtest] load FAILED\r\n");
    } else {
        const char* av[] = { "dvtest", "root", nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        r1 = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[dvtest] root rc=");
        SerialLogger::LogDec(r1);
        SerialLogger::Log("\r\n");
    }
    Process* p2 = ElfLoader::LoadELF64FromVFS("/usr/bin/dvtest", "dvtest");
    if (!p2) {
        SerialLogger::Log("[dvtest] user load FAILED\r\n");
    } else {
        const char* av[] = { "dvtest", "user", nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        r2 = Userspace::RunProcessWithArgs(p2, av, envp, 1000, 1000);
        SerialLogger::Log("[dvtest] user rc=");
        SerialLogger::LogDec(r2);
        SerialLogger::Log("\r\n");
    }
    SerialLogger::Log((r1 == 0 && r2 == 0) ? "DVTEST: PASS\r\n" : "DVTEST: FAIL\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.ipctest=1: system v ipc, fifos, hard links and errno checks
[[noreturn]] static void ipctest_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/ipctest", "ipctest");
    if (!p) {
        SerialLogger::Log("[ipctest] load FAILED\r\n");
    } else {
        const char* av[] = { "ipctest", nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[ipctest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.proctest=1: process, signal and limit system calls, as uid 1000
// =wake: only the "sleepers keep a cpu while others compute" part, longer
static const char* g_proctest_arg = nullptr;
[[noreturn]] static void proctest_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/proctest", "proctest");
    if (!p) {
        SerialLogger::Log("[proctest] load FAILED\r\n");
    } else {
        const char* av[] = { "proctest", g_proctest_arg, nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp, 1000, 1000);
        SerialLogger::Log("[proctest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

static char g_shmtest_rounds[16] = {0};   // kurono.shmtest=N loop count
// kurono.shmtest=1: shared mappings across fork, shared file maps, inotify
[[noreturn]] static void shmtest_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/shmtest", "shmtest");
    if (!p) {
        SerialLogger::Log("[shmtest] load FAILED\r\n");
    } else {
        const char* av[] = { "shmtest", g_shmtest_rounds[0] ? g_shmtest_rounds : "1", nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[shmtest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.fpustress=1 (kurono.fpustress.secs=N): ring-3 xmm/mxcsr must survive
// timer preemption, demand-zero faults, syscalls and signal handlers. the
// program prints [fpustress] lines and DONE pass/fail.
extern bool g_sched_fx_eager;   // proc/scheduler.cpp, kurono.fxeager=0
static char g_fpustress_secs[8] = {0};
static char g_fpustress_cfg[8] = {0};   // kurono.fpustress.cfg=spl
[[noreturn]] static void fpustress_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/fpustress", "fpustress");
    if (!p) {
        SerialLogger::Log("[fpustress] load FAILED\r\n");
    } else {
        const char* av[] = { "fpustress", g_fpustress_secs[0] ? g_fpustress_secs : "60",
                             g_fpustress_cfg[0] ? g_fpustress_cfg : nullptr, nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[fpustress] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.wltxtest=1 (kurono.wltxtest.n=N): the compositor's send path under a
// full client ring. wl_shm_test slowread fires N syncs without reading, then
// checks every reply arrived whole and in order ([wltxtest] PASS/FAIL).
static char g_wltxtest_n[12] = {0};
[[noreturn]] static void wltxtest_runner_entry() {
    for (int i = 0; i < 120 && WaylandServer::ListenSd() < 0; i++) Scheduler::SleepMs(500);
    Scheduler::SleepMs(3000);
    Process* p = WaylandServer::ListenSd() >= 0
        ? ElfLoader::LoadELF64FromVFS("/usr/bin/wl_shm_test", "wltxtest") : nullptr;
    if (!p) {
        SerialLogger::Log("[wltxtest] load FAILED (or no compositor)\r\n");
    } else {
        const char* av[] = { "wl_shm_test", "slowread", g_wltxtest_n[0] ? g_wltxtest_n : nullptr, nullptr };
        const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user",
                               "XDG_RUNTIME_DIR=/system/run/user/1000",
                               "WAYLAND_DISPLAY=wayland-0", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[wltxtest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// statx(2) against stat(2), plus the statx user-pointer and raw-node checks
// (kurono.statxtest=1). the ring-3 program prints [statxtest] lines and DONE.
static char g_statxtest_secs[8] = {0};
[[noreturn]] static void statxtest_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/statxtest", "statxtest");
    if (!p) {
        SerialLogger::Log("[statxtest] load FAILED\r\n");
    } else {
        const char* av[] = { "statxtest", g_statxtest_secs[0] ? g_statxtest_secs : nullptr, nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[statxtest] runner finished rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.kld.yieldfair=1 passes the yield-fairness reproducer argument to the apitest
// container. kurono.kld.stats=1 passes KLD_STATS=1 so the shim dumps its wait table.
static bool g_kldyieldfair;
static bool g_kld_disk_off;   // kurono.kld.disk=0: linked container images only
static bool g_kldstats;

// the KLD driver-container runner (kurono.kld=1) runs the unmodified upstream linux
// e1000e driver, linked against the lx_emul shim, as a ring-3 Kurono process. its
// printk banner appears, then it stops on the first unimplemented symbol with rc=42.
[[noreturn]] static void kld_runner_entry() {
    Scheduler::SleepMs(3500);
    SerialLogger::Log("[kld] launching /usr/bin/kld-e1000e (unmodified upstream driver)\r\n");
    // the container image comes from the KURONO partition's KLDE1K.ELF when it is there,
    // otherwise from the copy linked into the kernel image (kurono.kld.disk=0 skips it).
    if (g_kld_disk_off || !KAsset::EnsureVfsFile("/usr/bin/kld-e1000e", "KLDE1K  ELF", nullptr, nullptr)) {
        KAsset::EnsureVfsFile("/usr/bin/kld-e1000e", "KLDE1K  ELF", _binary_kld_e1000e_elf_start, _binary_kld_e1000e_elf_end);
    } else {
        SerialLogger::Log("[kld] image: KLDE1K.ELF from the KURONO partition\r\n");
    }
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kld-e1000e", "kld-e1000e");
    if (!p) {
        SerialLogger::Log("[kld] load FAILED\r\n");
    } else {
        const char* av[] = { "kld-e1000e", nullptr };
        const char* envp_stats[] = { "PATH=/usr/bin", "KLD_STATS=1", nullptr };
        const char* envp[] = { "PATH=/usr/bin", nullptr };
        const char** env = g_kldstats ? envp_stats : envp;
        // the address space value is the broker's grant key; capture it now,
        // the process object is gone once the run returns.
        uint64_t kld_as = p->address_space;
        // named registration: 64 MiB for e1000e, 256 MiB for the iwlwifi container.
        KldBroker::SetDmaBudgetForName(kld_as, "/usr/bin/kld-e1000e", (int)p->pid);
        int rc = Userspace::RunProcessWithArgs(p, av, env);
        SerialLogger::Log("[kld] container exited rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log(" (42 = hit an unimplemented shim symbol)\r\n");
        // bus master off, msi off, frames back, grants dropped - a crashed
        // driver must not leave a device dma-ing into freed memory.
        KldBroker::ReleaseAddressSpace(kld_as);
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.kld.stats=1: print the line-irq/ioapic counters once, after boot, so
// the default-boot proof can assert the I/O APIC was never touched.
[[noreturn]] static void kld_stats_entry() {
    Scheduler::SleepMs(5000);
    SerialLogger::Log("[kld-ioapic] stats: accesses=");
    SerialLogger::LogDec((int)KldIoApic::Accesses());
    SerialLogger::Log(" reads=");
    SerialLogger::LogDec((int)KldIoApic::RegReads());
    SerialLogger::Log(" writes=");
    SerialLogger::LogDec((int)KldIoApic::RegWrites());
    SerialLogger::Log(" ioapics=");
    SerialLogger::LogDec((int)KldIoApic::IoApicCount());
    SerialLogger::Log(" (0 accesses = no container attached a line)\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// optional KURONO_KLD_FW=1 blob: unpack the ustar to /system/lib/firmware so
// request_firmware() finds it through the ordinary path. weak = default builds
// and command lines are unchanged.
static void kld_firmware_init_once() {
    extern const uint8_t _binary_kld_firmware_tar_start[] __attribute__((weak));
    extern const uint8_t _binary_kld_firmware_tar_end[]   __attribute__((weak));
    static bool done;
    if (done)
        return;
    done = true;
    if (!_binary_kld_firmware_tar_start || !_binary_kld_firmware_tar_end ||
        +_binary_kld_firmware_tar_end <= +_binary_kld_firmware_tar_start)
        return;
    KVFS::Mkdirs("/system/lib/firmware");
    bool ok = PackageManager::ExtractTar((const char *)_binary_kld_firmware_tar_start,
                                         (int)(_binary_kld_firmware_tar_end -
                                               _binary_kld_firmware_tar_start),
                                         "/system/lib/firmware");
    SerialLogger::Log(ok ? "[kld] firmware unpacked to /system/lib/firmware\r\n"
                         : "[kld] firmware unpack FAILED\r\n");
}

static char g_kld_family_override[16];   // test-only family tag for the apitest embed slot
static bool g_kld_i2chid_hostile;        // kurono.kld.i2chid.hostile=1: runs the hostile-device fault test
static char g_kld_acpi_run[8] = "0";        // kurono.kld.acpi.run=N: test only, the container exits after N seconds
static bool g_kld_acpi_events;           // kurono.kld.acpi.events=1: poll-only power/lid reports from the acpi container
static int g_kld_loop;                   // kurono.kld.loop=N: run the apitest-slot / i2chid container N times in a row

// one line per finished iteration of the loop: the frames in use after the
// release has settled, against the count before the first start. the point is
// a teardown that leaks nothing, so the delta must stay flat.
static void kld_loop_note(int it, int n, uint64_t used0) {
    Scheduler::SleepMs(500);   // frees land after a tlb flush round
    SerialLogger::Log("[kld-loop] ");
    SerialLogger::LogDec(it);
    SerialLogger::Log("/");
    SerialLogger::LogDec(n);
    SerialLogger::Log(" used frames now ");
    SerialLogger::LogDec((int)PMM::GetUsedFrames());
    SerialLogger::Log(" before the first start ");
    SerialLogger::LogDec((int)used0);
    SerialLogger::Log("\r\n");
}

// KLD shim self-test runner (kurono.kld=apitest): no device. the container
// runs [apitest] checks against the real shim primitives and prints one line
// per test plus the final N/N.
[[noreturn]] static void kld_apitest_runner_entry() {
    Scheduler::SleepMs(3500);
    SerialLogger::Log("[apitest] launching /usr/bin/kld-apitest\r\n");
    if (!EmbeddedUserprogs::HasKldApitest()) {
        SerialLogger::Log("[apitest] container not embedded\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    KVFS::Mkdirs("/usr/bin");
    KVFS::WriteFile("/usr/bin/kld-apitest", EmbeddedUserprogs::KldApitestData(),
                    EmbeddedUserprogs::KldApitestSize());
    KVFS::Chmod("/usr/bin/kld-apitest", 0755);
    int iters = g_kld_loop > 0 ? g_kld_loop : 1;
    uint64_t used0 = PMM::GetUsedFrames();
    for (int it = 0; it < iters; it++) {
        Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kld-apitest", "kld-apitest");
        if (!p) {
            SerialLogger::Log("[apitest] load FAILED\r\n");
        } else {
            const char* av_yf[] = { "kld-apitest", "yieldfair", nullptr };
            const char* av_pw[] = { "kld-apitest", "--power", g_kld_acpi_run, nullptr };
            const char* av[] = { "kld-apitest", nullptr };
            const char** argv = g_kldyieldfair ? av_yf : av;
            const char* envp_stats[] = { "PATH=/usr/bin", "KLD_STATS=1", nullptr };
            const char* envp[] = { "PATH=/usr/bin", nullptr };
            const char** env = g_kldstats ? envp_stats : envp;
            uint64_t as = p->address_space;
            if (g_kld_family_override[0]) {
                char path[32];
                int n = 0;
                const char* pre = "kld-";
                while (pre[n]) { path[n] = pre[n]; n++; }
                for (int i = 0; g_kld_family_override[i] && n < 30; i++)
                    path[n++] = g_kld_family_override[i];
                path[n] = 0;
                KldBroker::SetDmaBudgetForName(as, path, (int)p->pid);
            }
            int rc = Userspace::RunProcessWithArgs(p, g_kld_acpi_events ? av_pw : argv, env);
            SerialLogger::Log("[apitest] container exited rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
            KldBroker::ReleaseAddressSpace(as);
        }
        if (g_kld_loop > 0) kld_loop_note(it + 1, iters, used0);
    }
    for (;;) Scheduler::SleepMs(60000);
}

// real touchpad family runner (kurono.kld=i2chid): ACPICA inside the container
// over the kernel's real tables, then the upstream lpss/designware/pinctrl/
// i2c-hid stack. it lives by itself here (no net bench parent) so the broker
// records its family from the runner path.
[[noreturn]] static void kld_i2chid_runner_entry() {
    Scheduler::SleepMs(3500);
    SerialLogger::Log("[i2chid] launching /usr/bin/kld-i2chid\r\n");
    if (!EmbeddedUserprogs::HasKldI2chid()) {
        // not linked in: the pack file on the kurono partition
        if (KldAuto::StartFamily("i2chid")) for (;;) Scheduler::SleepMs(60000);
        SerialLogger::Log("[i2chid] container not embedded\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    KVFS::Mkdirs("/usr/bin");
    KVFS::WriteFile("/usr/bin/kld-i2chid", EmbeddedUserprogs::KldI2chidData(),
                    EmbeddedUserprogs::KldI2chidSize());
    KVFS::Chmod("/usr/bin/kld-i2chid", 0755);
    int iters = g_kld_loop > 0 ? g_kld_loop : 1;
    uint64_t used0 = PMM::GetUsedFrames();
    for (int it = 0; it < iters; it++) {
        Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kld-i2chid", "kld-i2chid");
        if (!p) {
            SerialLogger::Log("[i2chid] load FAILED\r\n");
        } else {
            const char* av_hostile[] = { "kld-i2chid", "--hostile", nullptr };
            const char* av_pw[] = { "kld-i2chid", "--power", g_kld_acpi_run, nullptr };
            const char* av[] = { "kld-i2chid", nullptr };
            const char* envp[] = { "PATH=/usr/bin", nullptr };
            bool hostile = g_kld_i2chid_hostile;   // kurono.kld.i2chid.hostile=1
            uint64_t as = p->address_space;
            KldBroker::SetDmaBudgetForName(as, "/usr/bin/kld-i2chid", (int)p->pid);
            int rc = Userspace::RunProcessWithArgs(p, hostile ? av_hostile : (g_kld_acpi_events ? av_pw : av), envp);
            SerialLogger::Log("[i2chid] container exited rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
            KldBroker::ReleaseAddressSpace(as);
        }
        if (g_kld_loop > 0) kld_loop_note(it + 1, iters, used0);
    }
    for (;;) Scheduler::SleepMs(60000);
}

static bool g_kldwifi_scan;      // kurono.kldwifi=scan passes "scan" to the container
static bool g_kldwifi_connect;   // kurono.kldwifi=connect reads fw_cfg and associates
static bool g_kldbench_tls;       // kurono.kldbench.tls=1: bench the same HTTPS range over e1000e
static int  g_kldbench_port = 8000;   // kurono.kldbench.port=N: kldbench/nettest host port
// kurono.kldtest=<family>: one-flag end-to-end test of a KLD nic family. the
// family name selects the QEMU device id to take, the auto matcher starts the
// container, and the runner fetches http://10.0.2.2:<port>/hello.txt through
// it and prints "[kldtest] <family> PASS/FAIL". requires kurono.sched=2 (a
// ring-3 container owns the bsp otherwise).
static char g_kldtest_family[16];
static bool g_kldwifi_band24;     // kurono.kldwifi.band=2.4 diagnostic override
static bool g_kldwifi_soak;       // kurono.kldwifi.soak=1 30-minute link soak
static bool g_kldwifi_reconnect;  // kurono.kldwifi.reconnect=1 disconnect/reconnect

// KLD iwlwifi container runner (kurono.kld=iwlwifi): the real BE200 through
// VFIO. the container runs unmodified iwlwifi/mac80211/cfg80211 and the runner
// only registers the 256 MiB DMA budget and tears the address space down.
[[noreturn]] static void kld_iwlwifi_runner_entry() {
    Scheduler::SleepMs(3500);
    SerialLogger::Log("[kld-iwlwifi] launching /usr/bin/kld-iwlwifi\r\n");
    if (!EmbeddedUserprogs::HasKldIwlwifi()) {
        SerialLogger::Log("[kld-iwlwifi] container not embedded\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    KVFS::Mkdirs("/usr/bin");
    KVFS::WriteFile("/usr/bin/kld-iwlwifi", EmbeddedUserprogs::KldIwlwifiData(),
                    EmbeddedUserprogs::KldIwlwifiSize());
    KVFS::Chmod("/usr/bin/kld-iwlwifi", 0755);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kld-iwlwifi", "kld-iwlwifi");
    if (!p) {
        SerialLogger::Log("[kld-iwlwifi] load FAILED\r\n");
    } else {
        if (g_kldwifi_connect)
            KldFwcfg::LoadWifiConf();
        const char* av_scan[] = { "kld-iwlwifi", "scan", nullptr };
        const char* av_connect[6];
        int ac = 0;
        av_connect[ac++] = "kld-iwlwifi";
        av_connect[ac++] = "connect";
        if (g_kldwifi_band24) av_connect[ac++] = "band24";
        if (g_kldwifi_soak) av_connect[ac++] = "soak";
        if (g_kldwifi_reconnect) av_connect[ac++] = "reconnect";
        av_connect[ac] = nullptr;
        // plain mode is the picker service; it bridges wlan0 when the wired
        // driver stood down for it (kurono.kld.net=0 keeps wired).
        const char* av_plain[] = { "kld-iwlwifi",
                                   KldNet::Wanted() ? "bridge" : nullptr, nullptr };
        const char** av = g_kldwifi_connect ? av_connect :
                          (g_kldwifi_scan ? av_scan : av_plain);
        const char* envp[] = { "PATH=/usr/bin", nullptr };
        const char* envp_stats[] = { "PATH=/usr/bin", "KLD_STATS=1", nullptr };
        uint64_t as = p->address_space;
        KldBroker::SetDmaBudgetForName(as, "/usr/bin/kld-iwlwifi", (int)p->pid);
        int rc = Userspace::RunProcessWithArgs(p, av, g_kldstats ? envp_stats : envp);
        SerialLogger::Log("[kld-iwlwifi] container exited rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
        if (g_kldwifi_connect)
            KldFwcfg::RemoveWifiConf();
        if (!g_kldwifi_connect && !g_kldwifi_scan) {
            // the picker's radio has no driver any more (no card, or the
            // container failed): a pending connect fails now instead of after
            // the picker's 45 s, the passphrase hand-off is wiped and the old
            // scan list goes.
            KVFS::Unlink("/system/run/kld/wifi_scan");
            KVFS::Unlink("/system/run/kld/wifi_ctl");
            WifiStore::ClearHandoff();
            KVFS::Mkdirs("/system/run/kld");
            KVFS::WriteFile("/system/run/kld/wifi_state", "failed\tfw\n", 10);
            SerialLogger::Log("[kld-iwlwifi] wi-fi picker told: no radio (failed fw)\r\n");
        }
        KldBroker::ReleaseAddressSpace(as);
    }
    for (;;) Scheduler::SleepMs(60000);
}

// the KLD ACPI container runner (kurono.kld.acpi=1): unmodified ACPICA in a privileged ring-3
// container reads real tables through broker acpi ops and prints its namespace walk. one
// run as the acpi-privileged container returns its exit code.
constexpr int KLDACPI_NOT_EMBEDDED = -1000;
constexpr int KLDACPI_LOAD_FAILED  = -1001;
static int kldacpi_run(const char* const* av) {
    if (!EmbeddedUserprogs::HasKldAcpi()) return KLDACPI_NOT_EMBEDDED;
    // linked (KURONO_PACK_KLDACPI=0): borrowed from the image; otherwise a lazy
    // node over KLDACPI.ELF on the KURONO partition, read by the elf loader.
    if (!KAsset::EnsureVfsFile("/usr/bin/kld-acpi", "KLDACPI ELF",
                               _binary_kld_acpi_elf_start, _binary_kld_acpi_elf_end))
        return KLDACPI_NOT_EMBEDDED;
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kld-acpi", "kld-acpi");
    if (!p) return KLDACPI_LOAD_FAILED;
    KldBroker::GrantAcpi(p->address_space);
    const char* envp[] = { "PATH=/usr/bin", nullptr };
    uint64_t as = p->address_space;

    int rc = Userspace::RunProcessWithArgs(p, av, envp);
    KldBroker::GrantAcpi(0);
    KldBroker::ReleaseAddressSpace(as);
    return rc;
}

// set before the scheduler starts when the kurono.vm.gpu=nvidia power-on runs;
// the kurono.kld.acpi=1 runner waits for it, so the two never hold the acpi
// privilege at once.
static volatile bool g_gpupower_busy = false;

[[noreturn]] static void kldacpi_runner_entry() {
    Scheduler::SleepMs(3000);
    while (__atomic_load_n(&g_gpupower_busy, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(100);
    const char* av[] = { "kld-acpi", "--broker", "--shadowtest", "--devices",
                         "--eval", "\\_SB.PCI0._HID", "--crs", "\\_SB.PCI0",
                         "--eval", "\\_SB.PCI0._PRT", "--crs", "\\_SB.LNKA",
                         "--eval", "\\_S5", "--eval", "\\_SB.PCI0.ISA._ADR", nullptr };
    int rc = kldacpi_run(av);
    if (rc == KLDACPI_NOT_EMBEDDED) {
        SerialLogger::Log("[kld-acpi] not linked and no KLDACPI.ELF on the KURONO partition\r\n");
    } else if (rc == KLDACPI_LOAD_FAILED) {
        SerialLogger::Log("[kld-acpi] load FAILED\r\n");
    } else {
        SerialLogger::Log("[kld-acpi] container exited rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.vm.gpu=nvidia power-on, skipped by kurono.vm.gpupower=0. the dgpu sits behind root
// port 00:06.0 and firmware can leave it in d3cold with the link down. the kernel clears link
// disable, waits for the link, rescans bus 02 and reserves it after kld-acpi powers the port.
static void gpupower_run(bool for_guest) {
    SerialLogger::Log(for_guest ? "[gpupower] kurono.vm.gpu=nvidia: dgpu power-on (kurono.vm.gpupower=0 skips it)\r\n"
                                : "[gpupower] kurono.kld.nvidia=1: dgpu power-on (kurono.kld.nvidia.power=0 skips it)\r\n");
    int st = PCIPassthrough::GpuPortCheck("before");
    if (st == 1) {
        SerialLogger::Log("[gpupower] the dgpu already answers: no power-on needed (reserved at boot)\r\n");
        PCIPassthrough::SetGpuPowerNote("not needed: the dgpu was already on at boot");
    } else if (st < 0) {
        PCIPassthrough::SetGpuPowerNote("skipped: 00:06.0 is not a pcie root port");
    } else {
        const char* av[] = { "kld-acpi", "--broker", "--gpupower", "\\_SB.PC00.RP01", nullptr };
        int rc = kldacpi_run(av);
        if (rc == KLDACPI_NOT_EMBEDDED) {
            SerialLogger::Log("[gpupower] kld-acpi is not linked and KLDACPI.ELF is not on the KURONO partition: no acpi power-on, nothing touched\r\n");
            PCIPassthrough::SetGpuPowerNote("failed: kld-acpi missing (no KLDACPI.ELF on the KURONO partition)");
        } else if (rc == KLDACPI_LOAD_FAILED) {
            SerialLogger::Log("[gpupower] kld-acpi load FAILED: no acpi power-on, nothing touched\r\n");
            PCIPassthrough::SetGpuPowerNote("failed: kld-acpi did not load");
        } else {
            SerialLogger::Log("[gpupower] kld-acpi exited rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
            if (rc == 0 || rc == 13) {
                // 13: the firmware's own wait for the card hit ACPICA's 30 s
                // loop limit; a set link disable would explain that, so the
                // pci half still runs
                if (rc == 13) SerialLogger::Log("[gpupower] the firmware's wait for the card timed out: checking the link anyway\r\n");
                PCIPassthrough::GpuPortBringUp(for_guest);
            } else {
                SerialLogger::Log(rc == 10 ? "[gpupower] no such ACPI object: the pci side is left untouched\r\n" :
                                  rc == 11 ? "[gpupower] the acpi root port is not 00:06.0: the pci side is left untouched\r\n" :
                                  rc == 12 ? "[gpupower] PXP_._ON failed: the pci side is left untouched\r\n" :
                                             "[gpupower] kld-acpi failed: the pci side is left untouched\r\n");
                PCIPassthrough::SetGpuPowerNote(rc == 10 ? "failed: no such ACPI object (\\_SB.PC00.RP01.PXP_)" :
                                                rc == 11 ? "failed: \\_SB.PC00.RP01 is not 00:06.0" :
                                                rc == 12 ? "failed: PXP_._ON returned an error" :
                                                           "failed: kld-acpi did not finish");
            }
        }
    }
}

[[noreturn]] static void gpupower_runner_entry() {
    gpupower_run(true);
    __atomic_store_n(&g_gpupower_busy, false, __ATOMIC_RELEASE);
    for (;;) Scheduler::SleepMs(60000);
}

// the same power-on for the native driver container
static bool gpupower_for_kld() {
    gpupower_run(false);
    return PCIPassthrough::GpuPortCheck("for the native driver") == 1;
}

// the KLD network a/b bench (kurono.kld.bench=1) runs in ring 3. with kurono.kld=1 it spawns the
// driver container as a child, otherwise it measures the native driver. after exit, the runner
// gets the bsp back for the shell's kernel ping.
[[noreturn]] static void kldbench_runner_entry() {
    Scheduler::SleepMs(3500);
    bool kld = KldNet::Wanted() && !g_kldwifi_connect;
    // linux processes see guest /usr/bin/X as kvfs /system/bin/X (ResolvePath), so the
    // bench's execve("/usr/bin/kld-e1000e") needs the container THERE.
    if (kld && EmbeddedUserprogs::HasKldE1000e()) {
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/kld-e1000e", EmbeddedUserprogs::KldE1000eData(), EmbeddedUserprogs::KldE1000eSize());
        KVFS::Chmod("/system/bin/kld-e1000e", 0755);
    }
    SerialLogger::Log(kld ? "[kldbench] runner: KLD mode\r\n" : "[kldbench] runner: native mode\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kldnetbench", "kldnetbench");
    if (!p) {
        SerialLogger::Log("[kldbench] load FAILED\r\n");
    } else {
        const char* av_kld[] = { "kldnetbench", "--spawn", "/usr/bin/kld-e1000e", nullptr };
        const char* av_nat[] = { "kldnetbench", nullptr };
        const char* envp_nat[] = { "PATH=/usr/bin:/system/bin", "HOME=/root",
                                    "KLD_BENCH_LINK=eth0", nullptr };
        const char* envp_wifi[] = {
            "PATH=/usr/bin:/system/bin", "HOME=/root",
            "KLD_BENCH_TLS=1",
            "KLD_BENCH_HOST=kurono.satorut.com",
            "KLD_BENCH_PATH=/",
            "KLD_BENCH_BIG=/packages/firefox/firefox-140.11.0esr-full2.tar",
            "KLD_BENCH_LINK=wlan0",
            nullptr
        };
        const char* envp_wifi_eth[] = {
            "PATH=/usr/bin:/system/bin", "HOME=/root",
            "KLD_BENCH_TLS=1",
            "KLD_BENCH_HOST=kurono.satorut.com",
            "KLD_BENCH_PATH=/",
            "KLD_BENCH_BIG=/packages/firefox/firefox-140.11.0esr-full2.tar",
            "KLD_BENCH_LINK=eth0",
            nullptr
        };
        const char* envp_wifi_reconnect[] = {
            "PATH=/usr/bin:/system/bin", "HOME=/root",
            "KLD_BENCH_TLS=1",
            "KLD_BENCH_RECONNECT=1",
            "KLD_BENCH_HOST=kurono.satorut.com",
            "KLD_BENCH_PATH=/",
            "KLD_BENCH_LINK=wlan0",
            nullptr
        };
        const char* envp_stats[] = { "PATH=/usr/bin:/system/bin", "HOME=/root",
                                     "KLD_STATS=1", nullptr };
        const char* envp_wifi_soak[] = {
            "PATH=/usr/bin:/system/bin", "HOME=/root",
            "KLD_BENCH_TLS=1",
            "KLD_BENCH_SOAK=1",
            "KLD_BENCH_HOST=kurono.satorut.com",
            "KLD_BENCH_PATH=/",
            "KLD_BENCH_BIG=/packages/firefox/firefox-140.11.0esr-full2.tar",
            "KLD_BENCH_LINK=wlan0",
            nullptr
        };
        const char** envp = g_kldwifi_soak ? envp_wifi_soak :
                            (g_kldwifi_reconnect ? envp_wifi_reconnect :
                             (g_kldwifi_connect ? envp_wifi :
                              (g_kldbench_tls ? envp_wifi_eth : envp_nat)));
        // the host http port is a boot parameter (KLD_HTTP_PORT in the rigs).
        static char bench_port_env[32];
        {
            char* q = kld_append_str(bench_port_env, "KLD_BENCH_PORT=");
            q = kld_append_int(q, g_kldbench_port);
            *q = 0;
        }
        const char* envp_final[20];
        int ne = 0;
        while (envp[ne] && ne < 18) { envp_final[ne] = envp[ne]; ne++; }
        envp_final[ne++] = bench_port_env;
        envp_final[ne] = nullptr;
        int rc = Userspace::RunProcessWithArgs(p, kld ? av_kld : av_nat, envp_final);
        SerialLogger::Log("[kldbench] bench exited rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    static char buf[4096];
    for (int i = 0; i < 3; i++) {
        int n = KuronoShell::Execute("ping 10.0.2.2", buf, (int)sizeof(buf) - 1);
        if (n < 0) n = 0;
        buf[n] = 0;
        SerialLogger::Log("[kldbench] $ ping 10.0.2.2\r\n");
        SerialLogger::Log(buf);
        SerialLogger::Log("\r\n");
        Scheduler::SleepMs(500);
    }
    SerialLogger::Log("[kldbench] runner DONE\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// privilege-gate regression runner (kurono.kentest=1). creates a root-owned
// linux process record (no task, so signal 0 is enough) as the "foreign"
// kill target, then runs /usr/bin/kentest as uid 1000.
[[noreturn]] static void kentest_runner_entry() {
    Scheduler::SleepMs(4000);
    int dummy = LinuxSyscall::CreateProcess("kendummy", 0, 0);
    LinuxProcess* dl = dummy >= 0 ? LinuxSyscall::GetProcess(dummy) : nullptr;
    char pidbuf[16]; pidbuf[0] = 0;
    if (dl) {
        int n = 0, v = (int)dl->pid;
        char t[16]; int k = 0;
        if (v == 0) t[k++] = '0';
        while (v > 0) { t[k++] = (char)('0' + v % 10); v /= 10; }
        while (k) pidbuf[n++] = t[--k];
        pidbuf[n] = 0;
    }
    SerialLogger::Log("[kentest] launching /usr/bin/kentest as uid 1000\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kentest", "kentest");
    if (!p) {
        SerialLogger::Log("[kentest] load FAILED\r\n");
    } else {
        const char* av[] = { "kentest", "foreign", pidbuf, nullptr };
        const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp, 1000, 1000);
        SerialLogger::Log("[kentest] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    if (dummy >= 0) LinuxSyscall::DestroyProcess(dummy);
    SerialLogger::Log("[kentest] DONE\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// bluetooth key store access test (kurono.btkeytest=1): runs as uid 1000.
static bool g_btkeytest_auth = false;
[[noreturn]] static void btkeytest_runner_entry() {
    Scheduler::SleepMs(g_btkeytest_auth ? 6000 : 4000);
    SerialLogger::Log("[btkeytest] launching /usr/bin/btkeytest as uid 1000\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/btkeytest", "btkeytest");
    if (!p) {
        SerialLogger::Log("[btkeytest] load FAILED\r\n");
    } else {
        const char* av[] = { "btkeytest", g_btkeytest_auth ? "auth" : nullptr, nullptr };
        const char* envp[] = { "PATH=/usr/bin", "HOME=/home/user", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp, 1000, 1000);
        SerialLogger::Log("[btkeytest] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    SerialLogger::Log("[btkeytest] DONE\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// user-pointer validation regression runner (kurono.uatest=1). It checks that uaccess rejects a
// kernel address passed as a user pointer. It logs [uatest] lines and OVERALL PASS/FAIL, then
// dumps the reject counters.
[[noreturn]] static void uatest_runner_entry() {
    Scheduler::SleepMs(3000);
    SerialLogger::Log("[uatest] launching /usr/bin/uatest\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/uatest", "uatest");
    if (!p) {
        SerialLogger::Log("[uatest] load FAILED\r\n");
    } else {
        const char* av[] = { "uatest", nullptr };
        const char* envp[] = { "PATH=/usr/bin", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[uatest] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
        UAccess::LogStats();
    }
    for (;;) Scheduler::SleepMs(60000);
}

// magnifier self-test runner (kurono.magtest=1). the test is a pure scratch
// buffer transform, so it needs no gui; it logs [magtest] PASS/FAIL and idles.
[[noreturn]] static void magtest_runner_entry() {
    Scheduler::SleepMs(1500);
    Magnifier::SelfTest();
    for (;;) Scheduler::SleepMs(60000);
}

// parallel tree-walk runner (kurono.findtest=1). runs /usr/bin/findtest as a
// normal ring-3 user: several processes walk /system /usr /home with
// getdents64 + fstatat + readlinkat + openat while cache files are created and
// removed, the way claude's skill and Glob/Grep searches exercise the vfs. the
// runner prints FINDTEST_PASS/FAIL so a headless boot can classify it.
[[noreturn]] static void findtest_runner_entry() {
    Scheduler::SleepMs(3000);
    SerialLogger::Log("[findtest] launching /usr/bin/findtest\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/findtest", "findtest");
    if (!p) {
        SerialLogger::Log("[findtest] load FAILED\r\n");
    } else {
        const char* av[] = { "findtest", "4", "3", "1", "1", "2000", "3", "3", nullptr };
        const char* envp[] = { "PATH=/usr/bin:/system/bin", "HOME=/home/user", "TMPDIR=/tmp", nullptr };
        LinuxSyscall::ClearConsoleOutput();
        int rc = Userspace::RunProcessWithArgs(p, av, envp, 1000, 1000);
        SerialLogger::Log("\r\n[findtest] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log(rc == 0 ? " FINDTEST_PASS\r\n" : " FINDTEST_FAIL\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// ring-3 memory fill + verify runner (kurono.memtest=1). the user-space proof
// for the pmm managing ram above the old 16 gb cap: /usr/bin/memtest maps and
// pattern-checks ~75% of free ram, and the pmm's own counter reports how many
// frames above 16 gb were handed out at the peak.
extern "C" const uint8_t _binary_churn_elf_start[] __attribute__((weak));
extern "C" const uint8_t _binary_churn_elf_end[]   __attribute__((weak));
static char g_churn_rounds[24] = {0};   // kurono.churn.rounds=N (default 200, 0 = forever)
static int  g_mmapchurn_delay_s = -1;   // kurono.mmapchurn=<s>: run churn pairs after s
static int  g_kldperm_delay_s = -1;     // kurono.kldperm=<s>: run churn kldop after s
// leak census workload runner (kurono.churn=1): /usr/bin/churn forks, execs,
// maps and spawns threads in a loop; a census report brackets it.
[[noreturn]] static void churn_runner_entry() {
    Scheduler::SleepMs(3000);
    MemCensus::Report("churn-start");
    SerialLogger::Log("[churn] launching /usr/bin/churn\r\n");
    TaskMem::LogTop("churn-start");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/churn", "churn");
    if (!p) {
        SerialLogger::Log("[churn] load FAILED\r\n");
    } else {
        const char* av[] = { "churn", g_churn_rounds[0] ? g_churn_rounds : nullptr, nullptr };
        const char* envp[] = { "PATH=/usr/bin:/system/bin", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[churn] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
        Scheduler::SleepMs(2000);
        MemCensus::Report("churn-end");
        TaskMem::LogTop("churn-end");   // kurono.taskmem=1: who still holds kernel heap
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.termrace=1 runs the teardown-race test: an ap holds the pick to load window for
// the test address space and a second kernel process group-kills the process.
// [termrace] PASS means no cpu kept a ring-3 frame with current==NULL.
static int g_termrace_kill_pid = 0;
static void termrace_killer_entry() {
    int pid = 0;
    for (int i = 0; i < 5000; i++) {
        pid = __atomic_load_n(&g_termrace_kill_pid, __ATOMIC_ACQUIRE);
        if (pid && Scheduler::TermRaceInWindow() > 0) break;
        Scheduler::SleepMs(1);
    }
    if (pid) {
        SerialLogger::Log("[termrace] kill pid="); SerialLogger::LogDec(pid);
        SerialLogger::Log(" window="); SerialLogger::LogDec(Scheduler::TermRaceInWindow());
        SerialLogger::Log(" windows="); SerialLogger::LogDec(Scheduler::TermRaceWindows());
        SerialLogger::Log("\r\n");
        Scheduler::KillProcessGroupAsync(pid, nullptr);
    } else {
        SerialLogger::Log("[termrace] killer: no pid\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}
[[noreturn]] static void termrace_runner_entry() {
    Scheduler::SleepMs(3000);   // desktop up, APs running user threads
    int fails = 0;
    for (int round = 1; round <= 3; round++) {
        if (!KVFS::Exists("/usr/bin/pthread_test")) {
            SerialLogger::Log("[termrace] no /usr/bin/pthread_test\r\n");
            fails++;
            break;
        }
        Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/pthread_test", "termrace");
        if (!p) {
            SerialLogger::Log("[termrace] load FAILED\r\n");
            fails++;
            break;
        }
        Scheduler::TermRaceArm(p->address_space, 250);
        __atomic_store_n(&g_termrace_kill_pid, (int)p->pid, __ATOMIC_RELEASE);
        Scheduler::SpawnKernelProcess("termrace-kill", termrace_killer_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
        const char* av[] = { "pthread_test", nullptr };
        const char* envp[] = { "PATH=/usr/bin", nullptr };
        DetachedHandle h;
        int rc = -1;
        if (Userspace::SpawnDetached(p, av, envp, 0, 0, &h) == 0) {
            uint64_t tw = Timer::GetRealMs64();
            while (Userspace::DetachedAlive(h) && Timer::GetRealMs64() - tw < 10000)
                Scheduler::SleepMs(5);
            rc = Userspace::ReapDetached(h);
        }
        __atomic_store_n(&g_termrace_kill_pid, 0, __ATOMIC_RELEASE);
        Scheduler::TermRaceDisarm();
        Scheduler::SleepMs(500);   // let the next tick / ipi report a stuck cpu
        int nc = Scheduler::TermRaceNullCurrent();
        int wins = Scheduler::TermRaceWindows();
        SerialLogger::Log("[termrace] round "); SerialLogger::LogDec(round);
        SerialLogger::Log(" rc="); SerialLogger::LogDec(rc);
        SerialLogger::Log(" windows="); SerialLogger::LogDec(wins);
        SerialLogger::Log(" nullcur="); SerialLogger::LogDec(nc);
        SerialLogger::Log("\r\n");
        if (nc || wins == 0) fails++;
    }
    SerialLogger::Log(fails ? "[termrace] FAIL\r\n" : "[termrace] PASS\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.echildtest=1 runs wait4/exit and vfork publish-order stress. the test prints
// its own `ECHILDTEST: PASS|FAIL` verdict; the runner only adds the exit code.
static char g_echildtest_secs[16] = {0};   // kurono.echildtest.secs=N (default 60)
static char g_echildtest_modes[16] = {0};  // kurono.echildtest.modes=hex (dev: run only those modes)
extern "C" const uint8_t _binary_echildtest_elf_start[] __attribute__((weak));
extern "C" const uint8_t _binary_echildtest_elf_end[]   __attribute__((weak));
[[noreturn]] static void echildtest_runner_entry() {
    Scheduler::SleepMs(3000);
    SerialLogger::Log("[echild] launching /usr/bin/echildtest\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/echildtest", "echildtest");
    if (!p) {
        SerialLogger::Log("[echild] load FAILED\r\n");
    } else {
        const char* av[] = { "echildtest", g_echildtest_secs[0] ? g_echildtest_secs : nullptr,
                             g_echildtest_modes[0] ? g_echildtest_modes : nullptr, nullptr };
        const char* envp[] = { "PATH=/usr/bin:/system/bin", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[echild] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.vforkexectest=1: exec of a 32-bit static ELF from a vfork/posix_spawn child.
// the test prints its own `VFORKEXEC: PASS|FAIL` verdict.
extern "C" const uint8_t _binary_vforkexectest_elf_start[] __attribute__((weak));
extern "C" const uint8_t _binary_vforkexectest_elf_end[]   __attribute__((weak));
[[noreturn]] static void vforkexectest_runner_entry() {
    Scheduler::SleepMs(3000);
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/vforkexectest", "vforkexectest");
    if (!p) {
        SerialLogger::Log("VFORKEXEC: FAIL load\r\n");
    } else {
        const char* av[] = { "vforkexectest", nullptr };
        const char* envp[] = { "PATH=/usr/bin:/system/bin", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[vfx] runner rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.ext4test=1 runs concurrent ext4 stress. it finds an ext4 volume on a block
// device the boot did not mount, mounts it and runs /usr/bin/ext4test. device i/o uses
// one spinlock because the ahci port is not reentrant.
static char g_ext4test_secs[16] = {0};   // kurono.ext4test.secs=N (default 60)
static bool g_limtest_with_ext4 = false;   // run limtest after ext4test mounts the volume
extern "C" const uint8_t _binary_ext4test_elf_start[] __attribute__((weak));
extern "C" const uint8_t _binary_ext4test_elf_end[]   __attribute__((weak));
static Spinlock g_e4t_dev_lock;
static int g_e4t_bd = -1;
static inline uint64_t e4t_tsc() { uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
// every device call is counted in Ext4Bench, so device time can be told apart from ext4 time in
// each phase.
static int e4t_read(uint64_t off, uint32_t len, void* buf, void*) {
    SpinLockCpuGuard g(g_e4t_dev_lock);
    uint64_t t0 = e4t_tsc();
    bool ok = BlockDev::ReadBytes(g_e4t_bd, off, len, buf);
    Ext4Bench::DevAccount(false, len, (off % 512) != 0 || (len % 512) != 0, e4t_tsc() - t0);
    return ok ? 0 : -1;
}
static int e4t_write(uint64_t off, uint32_t len, const void* buf, void*) {
    SpinLockCpuGuard g(g_e4t_dev_lock);
    uint64_t t0 = e4t_tsc();
    bool ok = BlockDev::WriteBytes(g_e4t_bd, off, len, buf);
    Ext4Bench::DevAccount(true, len, (off % 512) != 0 || (len % 512) != 0, e4t_tsc() - t0);
    return ok ? 0 : -1;
}
// flushes the test volume's own cache (its AHCI port or its NVMe controller), so the journal's
// commit barrier reaches the device that holds the volume.
static bool e4t_flush(void*) { return BlockDev::Flush(g_e4t_bd); }
static bool g_foreign_scanned = false;   // DiskLog::ProtectForeignPartitions was tried

// kurono.kexittest=1: kernel processes end themselves with Scheduler::Exit(), which must
// never come back, while others keep sleeping and counting.
static volatile uint32_t g_kx_entered, g_kx_returned, g_kx_beats;
static void kexit_child_entry() {
    __atomic_add_fetch(&g_kx_entered, 1u, __ATOMIC_SEQ_CST);
    Scheduler::SleepMs(20);
    Scheduler::Exit();
    __atomic_add_fetch(&g_kx_returned, 1u, __ATOMIC_SEQ_CST);
    for (;;) Scheduler::SleepMs(50);
}
static void kexit_beat_entry() {
    for (;;) { __atomic_add_fetch(&g_kx_beats, 1u, __ATOMIC_SEQ_CST); Scheduler::SleepMs(10); }
}
static void kexittest_entry() {
    Scheduler::SleepMs(8000);
    Scheduler::SpawnKernelProcess("kx-beat", kexit_beat_entry, PRIO_NORMAL, 16, 64);
    Scheduler::SleepMs(100);
    uint32_t a0 = g_kx_beats;
    Scheduler::SleepMs(3000);
    uint32_t before = g_kx_beats - a0;
    for (int i = 0; i < 12; i++) {
        Scheduler::SpawnKernelProcess("kx-child", kexit_child_entry, PRIO_NORMAL, 16, 64);
        Scheduler::SleepMs(60);
    }
    uint32_t b0 = g_kx_beats;
    Scheduler::SleepMs(3000);
    bool ok = g_kx_entered == 12 && !g_kx_returned && g_kx_beats - b0 > before / 3;
    SerialLogger::Log(ok ? "[kexittest] PASS" : "[kexittest] FAIL");
    SerialLogger::Log(" entered="); SerialLogger::LogDec((int)g_kx_entered);
    SerialLogger::Log(" returned="); SerialLogger::LogDec((int)g_kx_returned);
    SerialLogger::Log(" beats="); SerialLogger::LogDec((int)(g_kx_beats - b0));
    SerialLogger::Log(" before="); SerialLogger::LogDec((int)before);
    SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.kexittest=many: 400 short workers from two cpus onto two cpus, then as many at once as the
// table takes, then 50 more. every one that Spawn hands out has to run, a full table has to
// say no, and the slots and memory they took stay bounded.
static volatile uint32_t g_km_ran, g_km_bad, g_km_out, g_km_hold, g_km_done;
static volatile uint32_t g_km_given;
static void km_child() {
    volatile uint64_t mine[32];                       // its own words, watched over a sleep
    const uint64_t me = Scheduler::GetCurrentProcess()->pid;
    for (int i = 0; i < 32; i++) mine[i] = me * 1000 + i;
    Scheduler::SleepMs(2);
    for (int i = 0; i < 32; i++) if (mine[i] != me * 1000 + i) __atomic_add_fetch(&g_km_bad, 1u, __ATOMIC_SEQ_CST);
    if (Scheduler::GetCurrentProcess()->pid != me) __atomic_add_fetch(&g_km_bad, 1u, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_km_ran, 1u, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&g_km_hold, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(50);
    __atomic_add_fetch(&g_km_out, 1u, __ATOMIC_SEQ_CST);
    if (me % 3) Scheduler::Exit();                    // the others just return
}
static bool km_spawn(int i) {   // "wall-load" lives on cpu 0, the rest on the desktop's cpu
    const bool ok = Scheduler::SpawnKernelProcess((i & 1) ? "wall-load" : "kx-many", km_child, PRIO_NORMAL, 16, (i & 2) ? 64 : 256) != nullptr;
    if (ok) __atomic_add_fetch(&g_km_given, 1u, __ATOMIC_SEQ_CST);
    return ok;
}
static void km_200() {
    for (int i = 0; i < 200; i++) { km_spawn(i); Scheduler::SleepMs(4); }
    __atomic_add_fetch(&g_km_done, 1u, __ATOMIC_SEQ_CST);
    Scheduler::Exit();
}
static void km_settle() { for (int i = 0; i < 100 && g_km_out < g_km_given; i++) Scheduler::SleepMs(50); }
static void kexitmany_entry() {
    Scheduler::SleepMs(8000);
    // the start's own allocations come first: measure only when the free memory is quiet
    uint64_t prev = PMM::GetFreeMemory();
    int quiet = 0;
    for (int i = 0; i < 60 && quiet < 3; i++) {
        Scheduler::SleepMs(250);
        const uint64_t now = PMM::GetFreeMemory();
        const uint64_t d = now > prev ? now - prev : prev - now;
        quiet = d < 128 * 1024 ? quiet + 1 : 0;
        prev = now;
    }
    const uint64_t free0 = prev >> 10;
    const uint64_t heap0 = KernelHeap::GetUsed();
    const int kp0 = Scheduler::KernelProcCount();
    Scheduler::SpawnKernelProcess("fw-load", km_200, PRIO_NORMAL, 16, 64);
    Scheduler::SpawnKernelProcess("kx-200", km_200, PRIO_NORMAL, 16, 64);
    for (int i = 0; i < 600 && g_km_done < 2; i++) Scheduler::SleepMs(50);
    km_settle();
    const uint32_t given1 = g_km_given, ran1 = g_km_ran;
    const int kp1 = Scheduler::KernelProcCount();
    const uint64_t heap1 = KernelHeap::GetUsed();
    const int64_t lost = (int64_t)free0 - (int64_t)(PMM::GetFreeMemory() >> 10);
    const uint64_t heap_delta = heap1 > heap0 ? heap1 - heap0 : 0;
    g_km_hold = 1;
    int refused = 0;
    for (int i = 0; i < 200; i++) if (!km_spawn(i)) refused++;
    for (int i = 0; i < 60 && g_km_ran < g_km_given; i++) Scheduler::SleepMs(50);
    const uint32_t given2 = g_km_given - given1, ran2 = g_km_ran - ran1;
    g_km_hold = 0;
    km_settle();
    Scheduler::SleepMs(200);
    const uint32_t g3 = g_km_given, r3 = g_km_ran;
    for (int i = 0; i < 50; i++) { km_spawn(i); Scheduler::SleepMs(4); }
    km_settle();
    const uint32_t given3 = g_km_given - g3, ran3 = g_km_ran - r3;
    const bool ok = given1 == 400 && ran1 == 400 && refused > 0 && given2 == ran2 && given3 == 50 && ran3 == 50 && !g_km_bad
                    && kp1 - kp0 <= 64 && heap_delta <= (uint64_t)(kp1 - kp0) * 220 * 1024 + 2048 * 1024;
    char l[256]; int n = 0;
    auto s = [&](const char* t) { while (*t && n < 250) l[n++] = *t++; };
    auto d = [&](int64_t v) { char t[24]; int k = 0; if (v < 0) { s("-"); v = -v; } do t[k++] = (char)('0' + v % 10); while (v /= 10); while (k && n < 250) l[n++] = t[--k]; };
    s(ok ? "[kexitmany] PASS" : "[kexitmany] FAIL"); s(" one after another "); d(ran1); s("/"); d(given1); s(" at once "); d(ran2); s("/"); d(given2);
    s(" refused "); d(refused); s(" after "); d(ran3); s("/"); d(given3); s(" bad "); d(g_km_bad); s(" lost_kb "); d(lost);
    s(" slots "); d(kp1 - kp0); s("/"); d(kp1); s(" heap_kb "); d((int64_t)(heap_delta >> 10)); s("\r\n");
    l[n] = 0; SerialLogger::Log(l);
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.tcprace=PORT: kernel processes use TCPStack the way kpkg and the resolver do
// (their own calls, no g_net_lock) against a test server on 10.0.2.2, while programs use
// sockets. every downloaded byte is checked.
static uint16_t g_tcprace_port = 0;
static volatile uint32_t g_tr_ok, g_tr_bad, g_tr_fail;
static void tcprace_get_entry() {
    Scheduler::SleepMs(12000);
    static uint8_t b[4096];
    const uint32_t ip = TCPStack::MakeIP(10, 0, 2, 2);
    const char* q = "GET /p/262144 HTTP/1.0\r\n\r\n";
    int ql = 0; while (q[ql]) ql++;
    uint32_t last = 0;
    for (;;) {
        int sk = TCPStack::Socket(SOCK_STREAM);
        bool ok = sk >= 0 && TCPStack::Connect(sk, ip, g_tcprace_port) && TCPStack::Send(sk, q, ql) == ql;
        long body = -1; int state = 0; bool bad = false;
        uint32_t t0 = Timer::GetTicks();
        while (ok && (uint32_t)(Timer::GetTicks() - t0) < 10000u && body < 262144) {
            TCPStack::Tick();
            int got = TCPStack::Recv(sk, b, sizeof(b));
            if (got < 0) break;
            if (!got) { if (TCPStack::IsPeerClosed(sk)) break; Scheduler::SleepMs(1); continue; }
            for (int i = 0; i < got; i++) {
                if (body < 0) { state = (b[i] == (uint8_t)"\r\n\r\n"[state]) ? state + 1 : (b[i] == '\r'); if (state == 4) body = 0; }
                else { if (b[i] != (uint8_t)(body * 7 + (body >> 11))) bad = true; body++; }
            }
        }
        if (sk >= 0) TCPStack::Close(sk);
        if (bad) g_tr_bad++; else if (body == 262144) g_tr_ok++; else g_tr_fail++;
        if ((uint32_t)(Timer::GetTicks() - last) > 10000u) {
            last = Timer::GetTicks();
            SerialLogger::Log("[tcprace] kernel ok="); SerialLogger::LogDec((int)g_tr_ok);
            SerialLogger::Log(" bad="); SerialLogger::LogDec((int)g_tr_bad);
            SerialLogger::Log(" fail="); SerialLogger::LogDec((int)g_tr_fail);
            SerialLogger::Log("\r\n");
        }
        Scheduler::SleepMs(5);
    }
}

// kurono.foreigntest=1 is a qemu-only test of the other-systems table: for each partition it
// one-sector zero write through the real driver, and every write must be refused. never run on a
// real disk.
static bool ft_bd_read(void* ctx, uint64_t lba, uint32_t count, void* buf) {
    return BlockDev::Read((int)(intptr_t)ctx, lba, count, buf);
}
[[noreturn]] static void foreigntest_entry() {
    Scheduler::SleepMs(20000);
    static ForeignParts::Table t;
    uint8_t* z = (uint8_t*)PMM::AllocBytes(4096);
    int tried = 0, refused = 0;
    for (int d = 0; z && d < BlockDev::Count(); d++) {
        BlockDevice* bd = BlockDev::Get(d);
        if (!bd || !bd->present) continue;
        if (bd->model[0] != 'Q' || bd->model[1] != 'E' || bd->model[2] != 'M' || bd->model[3] != 'U') {
            SerialLogger::Log("[foreigntest] skipping a non-qemu disk\r\n");
            continue;
        }
        for (int i = 0; i < 4096; i++) z[i] = 0;
        ForeignParts::Reset(&t);
        int n = ForeignParts::Scan(&t, ft_bd_read, (void*)(intptr_t)d, bd->sector_size ? bd->sector_size : 512,
                                   bd->capacity_lba, 0, 0, bd->name);
        if (n < 0) {
            tried++;
            bool ok = BlockDev::Write(d, 2048, 1, z);
            if (!ok) refused++;
            SerialLogger::Log("[foreigntest] "); SerialLogger::Log(bd->name);
            SerialLogger::Log(" table not readable, lba 2048");
            SerialLogger::Log(ok ? ": WRITTEN (FAIL)\r\n" : ": refused\r\n");
            continue;
        }
        for (int k = 0; k < n; k++) {
            tried++;
            bool ok = BlockDev::Write(d, t.lo[k], 1, z);
            if (!ok) refused++;
            SerialLogger::Log("[foreigntest] "); SerialLogger::Log(bd->name);
            SerialLogger::Log(" lba "); SerialLogger::LogHex64(t.lo[k]);
            SerialLogger::Log(ok ? ": WRITTEN (FAIL)\r\n" : ": refused\r\n");
        }
    }
    SerialLogger::Log(tried && refused == tried ? "[foreigntest] PASS " : "[foreigntest] FAIL ");
    SerialLogger::LogDec(refused); SerialLogger::Log("/"); SerialLogger::LogDec(tried); SerialLogger::Log(" refused\r\n");
    for (;;) Scheduler::SleepMs(600000);
}

// kurono.espuninst=1: qemu-only self test of the Recovery action that removes the
// shared ESP boot files. a few seconds after boot it removes \EFI\KURONO and its
// Boot#### entries (the same call Recovery uses), logs the result, then idles so the
// host can hash the disk. never on a real disk: it writes an EFI partition.
[[noreturn]] static void espuninst_entry() {
    Scheduler::SleepMs(5000);
    bool qemu = false;
    for (int i = 0; i < BlockDev::Count(); i++) {
        BlockDevice* bd = BlockDev::Get(i);
        if (bd && bd->present && bd->model[0] == 'Q' && bd->model[1] == 'E' &&
            bd->model[2] == 'M' && bd->model[3] == 'U') qemu = true;
    }
    if (!qemu) {
        SerialLogger::Log("[espuninst] skipping: no qemu disk\r\n");
        for (;;) Scheduler::SleepMs(600000);
    }
    char why[96];
    why[0] = 0;
    int n = InstallerDisk::RemoveSharedBoot(why, sizeof(why));
    SerialLogger::Log("[espuninst] ");
    if (n < 0) { SerialLogger::Log("FAIL "); SerialLogger::Log(why[0] ? why : "?"); }
    else {
        SerialLogger::Log(n ? "removed " : "none ");
        SerialLogger::LogDec(n);
        SerialLogger::Log(" partition(s); ");
        SerialLogger::Log(why);
    }
    SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(600000);
}

[[noreturn]] static void ext4test_runner_entry() {
    Scheduler::SleepMs(3000);
    int bd = -1;
    uint64_t part_off = 0;   // a gpt partition's byte offset, 0 = a whole-disk volume
    for (int i = 0; i < BlockDev::Count() && bd < 0; i++) {
        uint16_t magic = 0;   // s_magic of an ext4 superblock at byte 1024 + 56
        if (BlockDev::ReadBytes(i, 1024 + 56, 2, &magic) && magic == 0xEF53) bd = i;
    }
    if (bd < 0) {
        // no whole-disk ext4: a real nvme disk holds its guest's ext4 in a gpt
        // partition named KURONO-LINUX (the installer's own name, which
        // ForeignParts never protects). find it on any registered disk; the qemu
        // refusal below still applies, so a real disk is never written.
        Ext4PartLoc loc;
        if (Ext4Part::FindNamed("KURONO-LINUX", &loc) == 0) {
            bd = loc.bd;
            part_off = loc.byte_offset();
        }
    }
    if (bd < 0) {
        SerialLogger::Log("EXT4TEST: FAIL no ext4 volume (attach the image as a sata disk, "
                          "or a gpt partition named KURONO-LINUX)\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    g_e4t_bd = bd;
    {   // it formats nothing but writes the volume hard: a qemu disk only
        BlockDevice* d = BlockDev::Get(bd);
        if (!d || d->model[0] != 'Q' || d->model[1] != 'E' || d->model[2] != 'M' || d->model[3] != 'U') {
            SerialLogger::Log("EXT4TEST: FAIL refused: the ext4 disk is not a qemu disk\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
    }
    if (NVMe::WriteGuardOn()) {   // the guard would refuse ahci writes; this is a qemu-only test
        NVMe::SetWriteGuard(false);
        SerialLogger::Log("[ext4t] write guard off for the test volume\r\n");
    }
    bool replay_only = boot_has_token(Kos::Cmdline(), "kurono.ext4replay=1");
    if (part_off) {
        SerialLogger::Log("[ext4t] volume: gpt partition at byte offset ");
        SerialLogger::LogDec((int)(part_off >> 20));
        SerialLogger::Log(" MiB\r\n");
    }
    if (Ext4::Mount(e4t_read, e4t_write, nullptr, part_off, e4t_flush, nullptr) != 0 ||
        (Ext4::IsReadOnlyForced() && !replay_only)) {
        SerialLogger::Log("EXT4TEST: FAIL ext4 mount (unclean or bad superblock)\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    SerialLogger::Log("[ext4t] mounted the test volume, launching /usr/bin/ext4test\r\n");
    // kurono.ext4replay=1: stop here and idle, so a host script can e2fsck the
    // image copy and see exactly what mount-time journal replay left behind.
    // (the runner still prints the [ext4] replay lines from Ext4::Mount.)
    if (replay_only) {
        SerialLogger::Log("EXT4REPLAY: PASS mounted ");
        SerialLogger::Log(Ext4::IsReadOnlyForced() ? "read-only" : "read-write");
        SerialLogger::Log("\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    // kurono.ext4bench=1: throughput benchmark on the test volume, then idle on
    // its verdict (a host script scrapes the serial log). The mount above is the
    // real driver path, so the numbers include the driver as the kernel uses it.
    if (boot_has_token(Kos::Cmdline(), "kurono.ext4bench=1")) {
        bool ok = Ext4Bench::Run();
        SerialLogger::Log(ok ? "EXT4BENCH: PASS\r\n" : "EXT4BENCH: FAIL\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    // kurono.ext4test.bench=1: run the syscall-path throughput bench (argv "bench") instead
    // of the stress mix. same mounted volume, so read()/write() go through the real driver;
    // the block-call counters are printed once around it, since a user process cannot see them.
    const bool ubench = boot_has_token(Kos::Cmdline(), "kurono.ext4test.bench=1");
    int rc = -1;
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/ext4test", "ext4test");
    if (!p) {
        SerialLogger::Log("EXT4TEST: FAIL load of /usr/bin/ext4test\r\n");
    } else {
        const char* av[3];
        if (ubench) { av[0] = "ext4test"; av[1] = "bench"; av[2] = nullptr; }
        else        { av[0] = "ext4test"; av[1] = g_ext4test_secs[0] ? g_ext4test_secs : nullptr; av[2] = nullptr; }
        const char* envp[] = { "PATH=/usr/bin:/system/bin", nullptr };
        if (ubench) Ext4Bench::DevMark();
        rc = Userspace::RunProcessWithArgs(p, av, envp);
        if (ubench) Ext4Bench::DevReport("user bench");
        SerialLogger::Log("[ext4t] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    if (g_limtest_with_ext4 && EmbeddedUserprogs::HasLimeTest()) {
        Process* lp = ElfLoader::LoadELF64FromVFS("/usr/bin/limtest", "limtest");
        if (!lp) SerialLogger::Log("[limtest] load FAILED\r\n");
        else {
            const char* lav[] = { "limtest", nullptr };
            const char* lenv[] = { "PATH=/system/bin", "HOME=/home/user", "LIMTEST_EXT4=1", nullptr };
            int lrc = Userspace::RunProcessWithArgs(lp, lav, lenv);
            SerialLogger::Log("[limtest] runner finished rc=");
            SerialLogger::LogDec(lrc);
            SerialLogger::Log("\r\n");
        }
    }
    // t1.sh keeps only the last 400 KB of the serial log, which the churn spam fills in a
    // minute: repeat the verdict so the tail still carries it (the test printed the real
    // EXT4TEST line once, when it finished).
    for (;;) {
        SerialLogger::Log(rc == 0 ? "[ext4t] recap: runner rc=0 (EXT4TEST: PASS)\r\n"
                                  : "[ext4t] recap: runner rc!=0 (EXT4TEST: FAIL)\r\n");
        uint64_t rs[4];
        Ext4::RdStats(rs);
        SerialLogger::Log("[ext4t] driver reads="); SerialLogger::LogDec((int)rs[0]);
        SerialLogger::Log(" gen_changed="); SerialLogger::LogDec((int)rs[1]);
        SerialLogger::Log(" pool_waits="); SerialLogger::LogDec((int)rs[2]);
        SerialLogger::Log(" eio="); SerialLogger::LogDec((int)rs[3]);
        uint64_t ms[3];
        Ext4::MetaStats(ms);
        SerialLogger::Log(" meta_retry="); SerialLogger::LogDec((int)ms[0]);
        SerialLogger::Log(" meta_busy="); SerialLogger::LogDec((int)ms[1]);
        SerialLogger::Log(" meta_walks="); SerialLogger::LogDec((int)ms[2]);
        uint64_t ts[3], ws[2];   // writer token and lock-free write counters
        Ext4::TokStats(ts);
        Ext4::WrStats(ws);
        SerialLogger::Log(" tok_acq="); SerialLogger::LogDec((int)ts[0]);
        SerialLogger::Log(" tok_contended="); SerialLogger::LogDec((int)ts[1]);
        SerialLogger::Log(" tok_spin_k="); SerialLogger::LogDec((int)ts[2]);
        SerialLogger::Log(" wr_calls="); SerialLogger::LogDec((int)ws[0]);
        SerialLogger::Log(" wr_short="); SerialLogger::LogDec((int)ws[1]);
        uint64_t holes = 0;
        Ext4::HoleStats(&holes);
        SerialLogger::Log(" holes="); SerialLogger::LogDec((int)holes);
        SerialLogger::Log("\r\n");
        Scheduler::SleepMs(10000);
    }
}

// kurono.ext4wintest=1: a QEMU-only check of the append preallocation window (an unwritten
// extent, see src/linux/ext4.cpp e4_ext_root_*). On the mounted volume it checks:
//   - a read past EOF inside the window returns 0 bytes;
//   - a write past the written part (what a truncate-up would leave) makes the gap read zeros,
//     never whatever the disk blocks held;
//   - a read spanning written, unwritten and written returns exactly those three parts;
//   - unlink gives the whole window back (free-block counter rises by the mapped blocks);
// then it leaves /e4win-crash.bin with a live window and idles, so the host kills the VM and
// runs e2fsck -fn and debugfs stat on the image (the crash leg). Never on a real disk: it
// refuses a volume whose disk model is not QEMU, like the ext4test runner.
static uint8_t g_ew_pat[4096], g_ew_rd[8192];
[[noreturn]] static void ext4win_runner_entry() {
    Scheduler::SleepMs(3000);
    int bd = -1;
    uint64_t part_off = 0;
    for (int i = 0; i < BlockDev::Count() && bd < 0; i++) {
        uint16_t magic = 0;   // s_magic of an ext4 superblock at byte 1024 + 56
        if (BlockDev::ReadBytes(i, 1024 + 56, 2, &magic) && magic == 0xEF53) bd = i;
    }
    if (bd < 0) {
        Ext4PartLoc loc;
        if (Ext4Part::FindNamed("KURONO-LINUX", &loc) == 0) { bd = loc.bd; part_off = loc.byte_offset(); }
    }
    if (bd < 0) {
        SerialLogger::Log("EXT4WINTEST: FAIL no ext4 volume\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    g_e4t_bd = bd;
    {
        BlockDevice* d = BlockDev::Get(bd);
        if (!d || d->model[0] != 'Q' || d->model[1] != 'E' || d->model[2] != 'M' || d->model[3] != 'U') {
            SerialLogger::Log("EXT4WINTEST: FAIL refused: the ext4 disk is not a qemu disk\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
    }
    if (NVMe::WriteGuardOn()) {
        NVMe::SetWriteGuard(false);
        SerialLogger::Log("[e4win] write guard off for the test volume\r\n");
    }
    if (Ext4::Mount(e4t_read, e4t_write, nullptr, part_off, e4t_flush, nullptr) != 0) {
        SerialLogger::Log("EXT4WINTEST: FAIL ext4 mount\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    int fails = 0;
    auto ck = [&](bool ok, const char* what) {
        SerialLogger::Log("[e4win] ");
        SerialLogger::Log(ok ? "ok   " : "FAIL ");
        SerialLogger::Log(what);
        SerialLogger::Log("\r\n");
        if (!ok) fails++;
    };
    auto zeros = [](const uint8_t* b, int n) {
        for (int i = 0; i < n; i++) if (b[i]) return false;
        return true;
    };
    auto num = [&](const char* what, int v) {
        SerialLogger::Log("[e4win] "); SerialLogger::Log(what); SerialLogger::Log("=");
        SerialLogger::LogDec(v); SerialLogger::Log("\r\n");
    };
    for (int i = 0; i < 4096; i++) g_ew_pat[i] = (uint8_t)((i * 7 + 3) & 0xFF);

    const char* p = "/e4win.bin";
    Ext4::Unlink(p);
    ck(Ext4::CreateFile(p, 0644) == 0, "create /e4win.bin");
    int fd = Ext4::Open(p, 3);
    ck(fd >= 0, "open rw");
    // E4_PREALLOC_MIN: no window below 4 blocks, so writes 0..3 are plain and
    // the 5th block (fsz = 4 blocks) opens min(4, 64) = 4: block 4 written + blocks 5,6,7 unwritten.
    ck(Ext4::Write(fd, g_ew_pat, 4096) == 4096, "write block 0 (no window yet)");
    ck(Ext4::Write(fd, g_ew_pat, 4096) == 4096, "write block 1 (no window yet)");
    ck(Ext4::Write(fd, g_ew_pat, 4096) == 4096, "write block 2 (no window yet)");
    Ext4Inode in;
    ck(Ext4::Stat(p, &in) == 0, "stat");
    ck((in.i_blocks_lo / 8) == 3, "3 blocks mapped for 3 written (no window below 4 blocks)");
    ck(Ext4::Write(fd, g_ew_pat, 4096) == 4096, "write block 3 (still no window)");
    ck(Ext4::Stat(p, &in) == 0, "stat");
    ck((in.i_blocks_lo / 8) == 4, "4 blocks mapped for 4 written");
    ck(Ext4::Write(fd, g_ew_pat, 4096) == 4096, "append block 4 (opens a 4-block window: 5,6,7)");
    ck(Ext4::Stat(p, &in) == 0, "stat");
    if (in.i_blocks_lo / 8 != 8) num("i_blocks/8", (int)(in.i_blocks_lo / 8));
    ck((in.i_blocks_lo / 8) == 8, "8 blocks mapped for 5 written (window 5,6,7 live)");

    // a write inside the live window: 4 bytes at block 6 -> block 6 written, block 5 stays
    // unwritten; i_size spans written block 4, unwritten block 5 and the 4 bytes at block 6.
    int n = Ext4::WriteFd(fd, 0, false, 24576, g_ew_pat, 4);
    num("writefdat(24576,4)", n);
    ck(n == 4, "pwrite 4 bytes at 24576 (window block 6)");
    Ext4::Seek(fd, 0, 0);
    memset(g_ew_rd, 0xFF, sizeof(g_ew_rd));
    n = Ext4::PReadFd(fd, 20480, g_ew_rd, 4096, 0);
    ck(n == 4096 && zeros(g_ew_rd, 4096), "the unwritten gap [20480,24576) reads ZEROS");
    n = Ext4::PReadFd(fd, 16384, g_ew_rd, 8192, 0);
    bool span_ok = (n == 8192) &&
                   memcmp(g_ew_rd, g_ew_pat, 4096) == 0 &&
                   zeros(g_ew_rd + 4096, 4096);
    ck(span_ok, "spanning read: written block 4, zeros at block 5");
    n = Ext4::PReadFd(fd, 24576, g_ew_rd, 4, 0);
    ck(n == 4 && memcmp(g_ew_rd, g_ew_pat, 4) == 0, "the 4 window-write bytes read back");
    n = Ext4::PReadFd(fd, 0, g_ew_rd, 4096, 0);
    ck(n == 4096 && memcmp(g_ew_rd, g_ew_pat, 4096) == 0, "block 0 intact");

    // the last close gives the leftover window blocks back. The inode image is written first, and
    // the blocks are freed after. Blocks 5 and 7 are released, and the 6 written blocks stay. Giving
    // blocks back is an allocation change, so i_mtime must be identical before and after that close.
    Ext4Inode pre;
    ck(Ext4::Stat(p, &pre) == 0, "stat before the give-back close");
    uint64_t fb0 = Ext4::FreeBlocks();
    Ext4::Close(fd);
    uint64_t fb1 = Ext4::FreeBlocks();
    num("free blocks + after close", (int)(fb1 - fb0));
    ck(fb1 - fb0 == 2, "close gives the unused window blocks back");
    ck(Ext4::Stat(p, &in) == 0, "stat after close");
    ck((in.i_blocks_lo / 8) == 6, "6 blocks mapped after close (window given back)");
    num("mtime before", (int)pre.i_mtime); num("mtime after", (int)in.i_mtime);
    ck(in.i_mtime == pre.i_mtime, "the give-back close leaves i_mtime untouched");

    // the released gap reads as a HOLE now (still zeros), and the written parts stay
    fd = Ext4::Open(p, 1);
    ck(fd >= 0, "open ro after close");
    // gen = 0: the data path's gen is the FILE SLOT generation (f->gen), which the fd owns;
    // InodeGen() is the inode-cache entry's gen (bumped by every write) - passing that here is
    // an EBADF by design. 0 = do not check it (the fd paths used by the shell pass their own).
    n = Ext4::PReadFd(fd, 20480, g_ew_rd, 4096, 0);
    num("pread(20480,4096)", n);
    ck(n == 4096 && zeros(g_ew_rd, 4096), "the given-back gap reads ZEROS (a hole)");
    n = Ext4::PReadFd(fd, 4096, g_ew_rd, 4096, 0);
    ck(n == 4096 && memcmp(g_ew_rd, g_ew_pat, 4096) == 0, "written block 1 reads back");
    n = Ext4::PReadFd(fd, 24580, g_ew_rd, 4096, 0);
    ck(n == 0, "pread past EOF returns 0 bytes");
    Ext4::Seek(fd, 0, 2);
    n = Ext4::Read(fd, g_ew_rd, 4096);
    ck(n == 0, "read at seek(END), past the written part, returns 0");
    Ext4::Close(fd);

    uint64_t f0 = Ext4::FreeBlocks();
    ck(Ext4::Unlink(p) == 0, "unlink");
    uint64_t f1 = Ext4::FreeBlocks();
    num("free blocks + on unlink", (int)(f1 - f0));
    ck(f1 > f0 && f1 - f0 >= 6, "unlink frees the data blocks");

    // crash leg: leave a LIVE window, then idle so the host kills the VM (the fd stays open, so
    // nothing gives it back; a killed session keeps it on disk - legal preallocation).
    Ext4::Unlink("/e4win-crash.bin");
    bool okc = Ext4::CreateFile("/e4win-crash.bin", 0644) == 0;
    int cfd = okc ? Ext4::Open("/e4win-crash.bin", 3) : -1;
    if (cfd >= 0) {
        okc = true;
        for (int k = 0; k < 5 && okc; k++)
            okc = Ext4::Write(cfd, g_ew_pat, 4096) == 4096;   // the 5th opens 5,6,7 unwritten
    }
    ck(okc, "crash leg: /e4win-crash.bin left OPEN with a live window");
    SerialLogger::Log(fails ? "EXT4WINTEST: FAIL " : "EXT4WINTEST: PASS ");
    SerialLogger::LogDec(fails);
    SerialLogger::Log(" failure(s)\r\n");
    // kurono.ext4wintest.clean=1: unmounts instead of leaving the dirty crash image, so the host can
    // compare a live window with a clean unmount against a live window with a kill. The window is
    // kept in both cases. Only unlink or truncate frees it.
    if (boot_has_token(Kos::Cmdline(), "kurono.ext4wintest.clean=1")) {
        Ext4::Unmount();
        SerialLogger::Log("EXT4WINTEST: UNMOUNTED clean (windows of open files given back)\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.fat32bench=1 finds a raw FAT32 volume, mounts it through the real driver, runs the same
// workload as the ext4 benchmark. the volume is a throwaway qemu sata image because the benchmark
// writes hard and FAT32 has no unlink.
static Spinlock g_f32_dev_lock;
static int g_f32_bd = -1;
static int f32_read(uint64_t off, uint32_t len, void* buf, void*) {
    SpinLockCpuGuard g(g_f32_dev_lock);
    return BlockDev::ReadBytes(g_f32_bd, off, len, buf) ? 0 : -1;
}
static int f32_write(uint64_t off, uint32_t len, const void* buf, void*) {
    SpinLockCpuGuard g(g_f32_dev_lock);
    return BlockDev::WriteBytes(g_f32_bd, off, len, buf) ? 0 : -1;
}
[[noreturn]] static void fat32bench_runner_entry() {
    Scheduler::SleepMs(3000);
    int bd = -1;
    uint8_t bs[512];
    for (int i = 0; i < BlockDev::Count() && bd < 0; i++) {
        if (!BlockDev::ReadBytes(i, 0, sizeof(bs), bs)) continue;
        // BPB fs_type is at offset 82 ("FAT32   "); the 0x55AA signature keeps a
        // random boot sector from matching.
        if (bs[82] == 'F' && bs[83] == 'A' && bs[84] == 'T' && bs[85] == '3' &&
            bs[86] == '2' && bs[510] == 0x55 && bs[511] == 0xAA) bd = i;
    }
    if (bd < 0) {
        SerialLogger::Log("FAT32BENCH: FAIL no FAT32 block device (attach the image as a sata disk)\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    g_f32_bd = bd;
    {
        BlockDevice* d = BlockDev::Get(bd);
        if (!d || d->model[0] != 'Q' || d->model[1] != 'E' || d->model[2] != 'M' || d->model[3] != 'U') {
            SerialLogger::Log("FAT32BENCH: FAIL refused: the FAT32 disk is not a qemu disk\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
    }
    if (NVMe::WriteGuardOn()) {   // the guard would refuse ahci writes; qemu-only test
        NVMe::SetWriteGuard(false);
        SerialLogger::Log("[fat32b] write guard off for the test volume\r\n");
    }
    int mr = FAT32::Mount(f32_read, f32_write, nullptr, 0);
    SerialLogger::Log("[fat32b] mount rc="); SerialLogger::LogDec(mr);
    SerialLogger::Log("\r\n");
    if (mr != 0) {
        SerialLogger::Log("FAT32BENCH: FAIL mount (bad BPB or no FAT32 boot sector)\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    bool ok = Fat32Bench::Run();
    SerialLogger::Log(ok ? "FAT32BENCH: PASS\r\n" : "FAT32BENCH: FAIL\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.ext4mounttest=1 exercises the shell's mount/umsount/els/ecat commands on a GPT image
// with one ext4 partition named KURONO-LINUX. it mounts by name, reads a file, writes a marker
// through the driver and unmounts; the host runs e2fsck afterwards.
[[noreturn]] static void ext4mounttest_runner_entry() {
    Scheduler::SleepMs(3000);
    auto has = [](const char* hay, const char* needle) {
        for (int i = 0; hay[i]; i++) {
            int j = 0;
            while (needle[j] && hay[i + j] == needle[j]) j++;
            if (!needle[j]) return true;
        }
        return false;
    };
    char out[768];
    Installer::Rescan();
    int pi = Installer::FindFirstExt4Partition();
    if (pi < 0) {
        SerialLogger::Log("EXT4MOUNT: FAIL no ext4 partition (attach the GPT ext4 image)\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    InstallerPartitionInfo* pt = Installer::GetPartition(pi);
    char cmd[64]; int cp = 0;
    const char* pre = "mount -t ext4 ";
    for (int i = 0; pre[i] && cp < 60; i++) cmd[cp++] = pre[i];
    for (int i = 0; pt->name[i] && cp < 60; i++) cmd[cp++] = pt->name[i];
    cmd[cp] = 0;

    SerialLogger::Log("[e4mnt] "); SerialLogger::Log(cmd); SerialLogger::Log("\n");
    KuronoShell::Execute(cmd, out, (int)sizeof(out) - 1);
    SerialLogger::Log("[e4mnt] "); SerialLogger::Log(out);
    bool mounted = Ext4::IsMounted();
    bool rw = mounted && !Ext4::IsReadOnlyForced();

    bool listed = false, read_ok = false, wrote = false;
    if (mounted) {
        KuronoShell::Execute("els /", out, (int)sizeof(out) - 1);
        SerialLogger::Log("[e4mnt] "); SerialLogger::Log(out);
        listed = has(out, "hello.txt");
        KuronoShell::Execute("ecat /hello.txt", out, (int)sizeof(out) - 1);
        SerialLogger::Log("[e4mnt] ecat: "); SerialLogger::Log(out); SerialLogger::Log("\n");
        read_ok = has(out, "mounted by the shell test");
        if (rw) {
            const char msg[] = "written through mount -t ext4\n";
            wrote = Ext4::WriteFile("/mounttest.txt", msg, (uint32_t)sizeof(msg) - 1) == (int)sizeof(msg) - 1;
        }
    }
    KuronoShell::Execute("umount", out, (int)sizeof(out) - 1);
    SerialLogger::Log("[e4mnt] "); SerialLogger::Log(out);
    bool unmounted = !Ext4::IsMounted();

    bool ok = mounted && rw && listed && read_ok && wrote && unmounted;
    SerialLogger::Log("[e4mnt] mounted="); SerialLogger::Log(mounted ? "1" : "0");
    SerialLogger::Log(" rw="); SerialLogger::Log(rw ? "1" : "0");
    SerialLogger::Log(" els="); SerialLogger::Log(listed ? "1" : "0");
    SerialLogger::Log(" ecat="); SerialLogger::Log(read_ok ? "1" : "0");
    SerialLogger::Log(" write="); SerialLogger::Log(wrote ? "1" : "0");
    SerialLogger::Log(" umount="); SerialLogger::Log(unmounted ? "1" : "0");
    SerialLogger::Log(ok ? "\r\nEXT4MOUNT: PASS\r\n" : "\r\nEXT4MOUNT: FAIL\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.mmapchurn=<s>: run the churn program's 10000 mmap/munmap pairs as an ordinary
// process after s seconds, to check broker records do not outlive their address space
// and poison a later process's munmap.
[[noreturn]] static void mmapchurn_runner_entry() {
    if (g_mmapchurn_delay_s > 0)
        Scheduler::SleepMs((uint32_t)g_mmapchurn_delay_s * 1000);
    SerialLogger::Log("[mmapchurn] launching /usr/bin/churn pairs\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/churn", "mmapchurn");
    if (!p) {
        SerialLogger::Log("[mmapchurn] load FAILED\r\n");
    } else {
        const char* av[] = { "churn", "pairs", nullptr };
        const char* envp[] = { "PATH=/usr/bin:/system/bin", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[mmapchurn] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.kldperm=<s>: after s seconds run one kld broker op as an ordinary
// process, 60 times, 1 s apart (each run is a new address space, so with
// kurono.directmap=1 and a display kill loop some land on a dead container's
// freed PML4 frame). every run must get EPERM; the broker logs the runs that
// hit a dead container's address space.
[[noreturn]] static void kldperm_runner_entry() {
    if (g_kldperm_delay_s > 0)
        Scheduler::SleepMs((uint32_t)g_kldperm_delay_s * 1000);
    int ok = 0, bad = 0;
    for (int i = 0; i < 60; i++) {
        Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/churn", "kldperm");
        if (!p) {
            SerialLogger::Log("[kldperm] load FAILED\r\n");
            break;
        }
        SerialLogger::Log("[kldperm] run as=0x");
        SerialLogger::LogHex64(p->address_space);
        SerialLogger::Log("\r\n");
        const char* av[] = { "churn", "kldop", nullptr };
        const char* envp[] = { "PATH=/usr/bin:/system/bin", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        if (rc == 0) ok++; else bad++;
        Scheduler::SleepMs(1000);
    }
    SerialLogger::Log("[kldperm] done eperm=");
    SerialLogger::LogDec(ok);
    SerialLogger::Log(" other=");
    SerialLogger::LogDec(bad);
    SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.elfreloadtest=1 kills the first process with an unmapped entry rip and reloads the same
// binary: the kill must free its low-va frames so the second load succeeds. in demand mode a
// identity group owns 0x400000 and the reload fails.
[[noreturn]] static void elfreload_runner_entry() {
    Scheduler::SleepMs(2500);
    const uint8_t* img = EmbeddedUserprogs::MuslHelloData();
    uint32_t sz = EmbeddedUserprogs::MuslHelloSize();
    int pass = 0, fail = 0;
    for (int round = 1; round <= 3; round++) {
        SerialLogger::Log("[elfreload] round ");
        SerialLogger::LogDec(round);
        SerialLogger::Log("\r\n");
        Process* p = ElfLoader::LoadELF64(img, sz, "elfreload");
        if (!p) { SerialLogger::Log("[elfreload] initial load FAILED\r\n"); fail++; break; }
        p->rip = 0xDEAD0000ULL;
        p->user_frame.rip = 0xDEAD0000ULL;
        const char* av[] = { "elfreload", nullptr };
        const char* ev[] = { "PATH=/system/bin", nullptr };
        DetachedHandle h;
        if (Userspace::SpawnDetached(p, av, ev, 0, 0, &h) != 0) {
            SerialLogger::Log("[elfreload] spawn FAILED\r\n");
            Scheduler::DestroyProcess(p);
            fail++;
            continue;
        }
        for (int i = 0; i < 200 && Userspace::DetachedAlive(h); i++) Scheduler::SleepMs(25);
        Userspace::ReapDetached(h);
        Scheduler::SleepMs(800);   // let the deferred group reap free the space
        Process* q = ElfLoader::LoadELF64(img, sz, "elfreload2");
        if (q) {
            SerialLogger::Log("[elfreload] round ");
            SerialLogger::LogDec(round);
            SerialLogger::Log(" reload OK\r\n");
            Scheduler::DestroyProcess(q);
            pass++;
        } else {
            SerialLogger::Log("[elfreload] round ");
            SerialLogger::LogDec(round);
            SerialLogger::Log(" reload FAILED (low image frames still owned)\r\n");
            fail++;
        }
    }
    SerialLogger::Log("[elfreload] RESULT pass=");
    SerialLogger::LogDec(pass);
    SerialLogger::Log(" fail=");
    SerialLogger::LogDec(fail);
    SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

extern "C" const uint8_t _binary_memtest_elf_start[] __attribute__((weak));
extern "C" const uint8_t _binary_memtest_elf_end[]   __attribute__((weak));
static char g_memtest_pct[8] = {0};   // kurono.memtest.pct=N: share of free ram to fill (default 75)
[[noreturn]] static void memtest_runner_entry() {
    Scheduler::SleepMs(3000);
    SerialLogger::Log("[memtest] launching /usr/bin/memtest\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/memtest", "memtest");
    if (!p) {
        SerialLogger::Log("[memtest] load FAILED\r\n");
    } else {
        const char* av[] = { "memtest", g_memtest_pct[0] ? g_memtest_pct : nullptr, nullptr };
        const char* envp[] = { "PATH=/usr/bin", nullptr };
        uint64_t hi_before = PMM::HighFramesInUse();
        PMM::ResetHighPeak();
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        uint64_t hi_peak = PMM::HighFramesPeak();
        hi_peak = hi_peak > hi_before ? hi_peak - hi_before : 0;
        SerialLogger::Log("[memtest] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log(" peak_frames_above_16g=");
        SerialLogger::LogDec((uint32_t)hi_peak);
        SerialLogger::Log(" (");
        SerialLogger::LogDec((uint32_t)(hi_peak >> 8));
        SerialLogger::Log(" MB above the 16 gb boot-time level) in_use_after=");
        SerialLogger::LogDec((uint32_t)PMM::HighFramesInUse());
        SerialLogger::Log(" phys_top_mb=");
        SerialLogger::LogDec((uint32_t)(PMM::GetPhysTop() >> 20));
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.kmemalloc=1 runs /usr/bin/kmemalloc, which maps and fills more anonymous memory than the
// machine has, yielding between chunks so the compressor can move pages into the pool, then
// reads every byte back. without kurono.kmemx=0 it measures the compressor; with it off is OOM.
extern "C" const uint8_t _binary_kmemalloc_elf_start[] __attribute__((weak));
extern "C" const uint8_t _binary_kmemalloc_elf_end[]   __attribute__((weak));
static char g_kmemalloc_mb[12] = {0};      // kurono.kmemalloc.mb=N (default 120% of RAM)
static char g_kmemalloc_chunk[12] = {0};   // kurono.kmemalloc.chunk=N mb (default 16)
static char g_kmemalloc_settle[12] = {0};  // kurono.kmemalloc.settle=N ms between chunks (default 100)
[[noreturn]] static void kmemalloc_runner_entry() {
    Scheduler::SleepMs(3000);
    SerialLogger::Log("[kmemalloc] launching /usr/bin/kmemalloc\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kmemalloc", "kmemalloc");
    if (!p) {
        SerialLogger::Log("[kmemalloc] load FAILED\r\n");
    } else {
        const char* av[] = { "kmemalloc",
            g_kmemalloc_mb[0] ? g_kmemalloc_mb : nullptr,
            g_kmemalloc_chunk[0] ? g_kmemalloc_chunk : nullptr,
            g_kmemalloc_settle[0] ? g_kmemalloc_settle : nullptr, nullptr };
        const char* envp[] = { "PATH=/usr/bin", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[kmemalloc] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// /dev/kshell gate runner (kurono.kshtest=1). The rescue agent's whole tool loop runs on this
// device, so it gets a headless regression of its own, including the kernel-side refusal of
// destructive commands.
[[noreturn]] static void kshtest_runner_entry() {
    Scheduler::SleepMs(3000);
    SerialLogger::Log("[kshtest] launching /usr/bin/kshtest\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kshtest", "kshtest");
    if (!p) {
        SerialLogger::Log("[kshtest] load FAILED\r\n");
    } else {
        const char* av[] = { "kshtest", nullptr };
        const char* envp[] = { "PATH=/usr/bin", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[kshtest] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// ai recovery client runner (kurono.dsai=1). the end-to-end gate for the
// rescue use case: dns -> tcp -> tls -> deepseek -> /dev/kshell tool loop,
// all from ring 3. waits longer than the other gates because the network
// stack and dhcp need to settle first.
[[noreturn]] static void dsai_runner_entry() {
    Scheduler::SleepMs(12000);
    SerialLogger::Log("[dsai] launching /usr/bin/dsai\r\n");
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/dsai", "dsai");
    if (!p) {
        SerialLogger::Log("[dsai] load FAILED\r\n");
    } else {
        const char* av[] = { "dsai",
            "Identify the storage on this machine using your tools, then say "
            "in one sentence whether it looks healthy.", nullptr };
        const char* envp[] = { "PATH=/usr/bin", "HOME=/root",
                               "DSAI_MODEL=deepseek-v4-flash", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[dsai] runner rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

// the third-party linux binary gate (kurono.bbtest=1) runs prebuilt glibc-static busybox, not
// against our musl, to exercise the kls syscall surface. kurono.rtest=1 drives recovery shell
// commands headlessly and logs to com1.
[[noreturn]] static void rtest_runner_entry() {
    Scheduler::SleepMs(8000);
    static const char* const CMDS[] = {
        "recovery", "ntfsfix /dev/sda1", "ntfsinfo -f -m /dev/sda1",
        "ntfsls -f /dev/sda1", "busybox ls -l /dev", "e2fsck -n /dev/sda2", "fsck.fat -n /dev/sda3",
        "testdisk /list", "testdisk /log /cmd /dev/sda analyze,list",
        "photorec /d /tmp/rec /cmd /dev/sda partition_none,fileopt,everything,enable,search",
        "busybox ls -lR /tmp", "busybox tail -n 25 testdisk.log", nullptr
    };
    static char buf[16384];
    for (int i = 0; CMDS[i]; i++) {
        SerialLogger::Log("[rtest] $ ");
        SerialLogger::Log(CMDS[i]);
        SerialLogger::Log("\r\n");
        int n = KuronoShell::Execute(CMDS[i], buf, (int)sizeof(buf) - 1);
        if (n < 0) n = 0;
        if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
        buf[n] = 0;
        SerialLogger::Log(buf);
        SerialLogger::Log("\r\n[rtest] ---\r\n");
    }
    SerialLogger::Log("[rtest] DONE\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// hd audio gate (kurono.audiotest=1): status, a 440 Hz tone, a driver restart and an 880 Hz tone,
// then power off. the tone is paced because PlayTone does not wait for mixer ring space.
static void audiotest_tone(int hz, int ms) {
    AudioMixer::StreamID id = AudioServer::OpenStream("audiotest", AudioFormat::FMT_S16_LE, 48000, 1);
    if (id == AudioMixer::INVALID_STREAM) { SerialLogger::Log("[audiotest] open failed\r\n"); return; }
    AudioMixer::SetVolume(id, 100);
    SerialLogger::Log("[audiotest] stream open\r\n");
    static int16_t chunk[512];
    uint32_t total = (uint32_t)(48 * ms), done = 0, phase = 0;
    uint32_t inc = (uint32_t)(((uint64_t)hz << 16) / 48000);
    while (done < total) {
        uint32_t n = total - done;
        if (n > 512) n = 512;
        for (uint32_t i = 0; i < n; i++) {
            int32_t x = (int32_t)(phase & 0x7FFF);
            int32_t y = (x * (32768 - x)) >> 13;          // 0..32768
            if (phase & 0x8000) y = -y;
            chunk[i] = (int16_t)(y * 3 / 4);               // ~-2.5 dBfs peak
            phase = (phase + inc) & 0xFFFF;
        }
        uint32_t off = 0;
        long spins = 0;
        while (off < n && spins < 40000000L) {
            uint32_t w = AudioServer::WriteStream(id, chunk + off, n - off);
            off += w;
            // pump the mixer from here too: in this headless vm the audio process
            // is scheduled far too rarely to keep a real-time tone fed
            AudioServer::LockedTick(); USB::PollHID();   // the input process is starved in this loop; drain usb events
            if (w == 0) { __asm__ __volatile__("pause"); spins++; }   // no sleep: sleeps stretch to seconds here
        }
        if (off < n) break;                               // gave up, ring never drained
        done += n;
        if ((done & 0x3FFF) < 512) { SerialLogger::Log("[audiotest] frames "); SerialLogger::LogDec((int)done); SerialLogger::Log("\r\n"); }
    }
    SerialLogger::Log("[audiotest] tone written\r\n");
    AudioServer::DrainStream(id);
    {
        // drain tail: keep pumping ~1.5 s (clock bounded and iteration capped)
        uint32_t t0 = Timer::GetRealMs();
        for (long i = 0; i < 100000000L && (Timer::GetRealMs() - t0) < 1500u; i++) {
            AudioServer::LockedTick(); USB::PollHID();
            __asm__ __volatile__("pause");
        }
    }
    AudioServer::CloseStream(id);
}

// per-app mixer gate (kurono.mixtest=1): backend independent, so it runs with
// no audio device. Two synthetic 48 kHz mono streams; app A to 50%, app B
// muted; render periods and check the mixed samples; then check the persisted
// ui.conf key. (mixer)
static int mixtest_log(const char* what, bool ok) {
    SerialLogger::Log(ok ? "[mixtest] PASS " : "[mixtest] FAIL ");
    SerialLogger::Log(what);
    SerialLogger::Log("\r\n");
    return ok ? 1 : 0;
}

[[noreturn]] static void mixtest_runner_entry() {
    Scheduler::SleepMs(3000);
    SerialLogger::Log("[mixtest] BEGIN\r\n");
    int pass = 0, checks = 0;
    static int16_t fill[AudioMixer::STREAM_RING_FRAMES];
    static int16_t out[AudioMixer::PERIOD_FRAMES * AudioMixer::INTERNAL_CHANNELS];
    {
        SpinLockCpuGuard guard(AudioServer::PumpLock());
        AudioMixer::StopAll();
        AudioMixer::SetMasterVolume(100);
        AudioMixer::SetMasterMute(false);
        AudioMixer::SetLimiterEnabled(false);
        AudioMixer::SetEqGains(4096, 4096, 4096);
        AudioMixer::SetAppMixEnabled(true);
        AudioMixer::SetAppVolume("Test A", 100);
        AudioMixer::SetAppMute("Test A", false);
        AudioMixer::SetAppVolume("Test B", 100);
        AudioMixer::SetAppMute("Test B", false);
        AudioMixer::StreamID a = AudioMixer::OpenEx("Test A", "test a",
                                      AudioFormat::FMT_S16_LE, 48000, 1);
        AudioMixer::StreamID b = AudioMixer::OpenEx("Test B", "test b",
                                      AudioFormat::FMT_S16_LE, 48000, 1);
        checks++; pass += mixtest_log("open two streams",
                        a != AudioMixer::INVALID_STREAM && b != AudioMixer::INVALID_STREAM);
        for (uint32_t i = 0; i < AudioMixer::STREAM_RING_FRAMES; i++) fill[i] = 8000;
        uint32_t wa = AudioMixer::Write(a, fill, AudioMixer::STREAM_RING_FRAMES);
        for (uint32_t i = 0; i < AudioMixer::STREAM_RING_FRAMES; i++) fill[i] = 4000;
        uint32_t wb = AudioMixer::Write(b, fill, AudioMixer::STREAM_RING_FRAMES);
        checks++; pass += mixtest_log("ring fill",
                        wa == AudioMixer::STREAM_RING_FRAMES &&
                        wb == AudioMixer::STREAM_RING_FRAMES);
        // one ring is 32 periods: enough for the glide to settle.
        AudioMixer::SetAppVolume("Test A", 50);
        AudioMixer::SetAppMute("Test B", true);
        for (int p = 0; p < 32; p++) AudioMixer::RenderPeriodForTest(out);
        int got = out[0];
        SerialLogger::Log("[mixtest] mixed sample "); SerialLogger::LogDec(got);
        SerialLogger::Log(" (want ~4000)\r\n");
        checks++; pass += mixtest_log("app 50% + other app muted",
                        got > 3600 && got < 4600 && out[1] > 3600 && out[1] < 4600);
        // refill, unmute B and restore A: the two streams should sum again.
        for (uint32_t i = 0; i < AudioMixer::STREAM_RING_FRAMES; i++) fill[i] = 8000;
        AudioMixer::Write(a, fill, AudioMixer::STREAM_RING_FRAMES);
        for (uint32_t i = 0; i < AudioMixer::STREAM_RING_FRAMES; i++) fill[i] = 4000;
        AudioMixer::Write(b, fill, AudioMixer::STREAM_RING_FRAMES);
        AudioMixer::SetAppVolume("Test A", 100);
        AudioMixer::SetAppMute("Test B", false);
        for (int p = 0; p < 32; p++) AudioMixer::RenderPeriodForTest(out);
        got = out[0];
        SerialLogger::Log("[mixtest] mixed sample "); SerialLogger::LogDec(got);
        SerialLogger::Log(" (want ~12000)\r\n");
        checks++; pass += mixtest_log("unmute + restore sums",
                        got > 11000 && got < 12600);
        AudioMixer::Close(a);
        AudioMixer::Close(b);
        AudioMixer::StopAll();
    }
    // persistence writes a file, so run it outside the pump lock
    AudioApps::SetVolume("Test A", 50, true);
    char key[52];
    AudioMixer::AppConfigKey("Test A", "volume", key, (int)sizeof(key));
    int saved = UIConfig::Int(key, -1);
    checks++; pass += mixtest_log("persist audio.app volume", saved == 50);
    AudioApps::SetVolume("Test A", 100, true);   // leave the default behind
    if (pass == checks) SerialLogger::Log("[mixtest] PASS\r\n");
    else {
        SerialLogger::Log("[mixtest] FAIL ");
        SerialLogger::LogDec(checks - pass);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(1000);
}

// kurono.mixtest=demo: three named streams (Firefox, Media Player, System
// sounds) playing quiet tones for the Settings > Sound rows and moving meters.
// Stays up so a screenshot can be taken. (mixer)
struct MixDemoStream { const char* app; const char* name; uint32_t hz; uint32_t phase; int32_t level; };
[[noreturn]] static void mixdemo_entry() {
    Scheduler::SleepMs(1500);
    SerialLogger::Log("[mixtest] demo begin\r\n");
    static MixDemoStream d[3] = {
        { "Firefox",       "demo firefox", 220, 0, 21000 },
        { "Media Player",  "demo media",   330, 0, 17000 },
        { "System sounds", "demo system",  440, 0, 13000 },
    };
    static int16_t tone[1024];
    static int16_t out[AudioMixer::PERIOD_FRAMES * AudioMixer::INTERNAL_CHANNELS];
    AudioMixer::StreamID ids[3] = { AudioMixer::INVALID_STREAM, AudioMixer::INVALID_STREAM,
                                    AudioMixer::INVALID_STREAM };
    for (int i = 0; i < 3; i++)
        ids[i] = AudioServer::OpenStreamEx(d[i].app, d[i].name,
                                           AudioFormat::FMT_S16_LE, 48000, 1);
    AudioApps::SetVolume("Firefox", 70, false);
    AudioApps::SetVolume("Media Player", 50, false);
    AudioApps::SetVolume("System sounds", 40, false);
    AudioMixer::SetMasterVolume(80);
    for (int i = 0; i < 3; i++) {
        SerialLogger::Log("[mixtest] demo open ");
        SerialLogger::Log(d[i].app);
        SerialLogger::Log(" id=");
        SerialLogger::LogDec((int)ids[i]);
        SerialLogger::Log("\r\n");
    }
    // one period per iteration, written and mixed under the pump lock, so the
    // meters move even on the pcspk fallback (which would drain the rings). (mixer)
    int demo_iter = 0;
    for (;;) {
        {
            SpinLockCpuGuard guard(AudioServer::PumpLock());
            for (int i = 0; i < 3; i++) {
                if (ids[i] == AudioMixer::INVALID_STREAM) continue;
                uint32_t inc = (uint32_t)(((uint64_t)d[i].hz << 16) / 48000u);
                int32_t lvl = d[i].level;
                for (int k = 0; k < 1024; k++) {
                    int32_t x = (int32_t)(d[i].phase & 0x7FFF);
                    int32_t y = (x * (32768 - x)) >> 15;   // 0..~32768
                    if (d[i].phase & 0x8000) y = -y;
                    tone[k] = (int16_t)((y * lvl) >> 15);
                    d[i].phase = (d[i].phase + inc) & 0xFFFF;
                }
                AudioMixer::Write(ids[i], tone, 1024);
            }
            AudioMixer::RenderPeriodForTest(out);
        }
        demo_iter++;
        if (demo_iter == 5) {
            int c = AudioApps::Count();
            char nm[40]; int vol = 0, pk = 0; bool mu = false, pl = false;
            bool ok = AudioApps::Info(0, nm, (int)sizeof(nm), &vol, &mu, &pk, &pl);
            SerialLogger::Log("[mixtest] demo rows=");
            SerialLogger::LogDec(c);
            SerialLogger::Log(" row0=");
            SerialLogger::Log(ok ? nm : "?");
            SerialLogger::Log(" vol=");
            SerialLogger::LogDec(vol);
            SerialLogger::Log(" peak=");
            SerialLogger::LogDec(pk);
            SerialLogger::Log("\r\n");
        }
        Scheduler::SleepMs(21);
    }
}

[[noreturn]] static void audiotest_runner_entry() {
    static char buf[4096];
    Scheduler::SleepMs(6000);
    SerialLogger::Log("[audiotest] begin\r\n");
    KuronoShell::Execute("audio status", buf, (int)sizeof(buf) - 1);
    SerialLogger::Log(buf); SerialLogger::Log("\r\n");
    audiotest_tone(440, 3000);
    SerialLogger::Log("[audiotest] tone1 done lpib=");
    SerialLogger::LogDec((int)HDAudio::GetPosition());
    SerialLogger::Log("\r\n");
    Scheduler::SleepMs(1000);
    KuronoShell::Execute("audio restart", buf, (int)sizeof(buf) - 1);
    SerialLogger::Log(buf); SerialLogger::Log("\r\n");
    audiotest_tone(880, 2000);
    SerialLogger::Log("[audiotest] tone2 done\r\n");
    Scheduler::SleepMs(1000);
    SerialLogger::Log("[audiotest] end\r\n");
    HAL::PowerOff();
    while (true) Scheduler::SleepMs(1000);
}

namespace AudioServer { void PumpStats(uint32_t* calls, uint32_t* max_gap_ms); }

// streaming-client gate (kurono.audiotest=2): writes a 44.1 kHz stereo s16 tone at playback pace
// with 10 ms sleeps and without pumping the mixer. it logs accepted bytes, backlog, underruns and
// wake latency, and restarts audio at 5 s.
[[noreturn]] static void audiotest2_entry() {
    static char buf[4096];
    static int16_t chunk[2 * 2048];
    Scheduler::SleepMs(6000);
    SerialLogger::Log("[audio2] begin\r\n");
    AudioMixer::StreamID id = AudioServer::OpenStream("audio2", AudioFormat::FMT_S16_LE, 44100, 2);
    if (id == AudioMixer::INVALID_STREAM) { SerialLogger::Log("[audio2] open failed\r\n"); HAL::PowerOff(); for (;;) Scheduler::SleepMs(1000); }
    AudioMixer::SetVolume(id, 100);
    uint32_t t0 = Timer::GetRealMs(), last_log = t0, written = 0, phase = 0, backlog_max = 0;
    uint32_t wake_max = 0, wake_sum = 0, wake_n = 0, sec = 0;
    bool restarted = false;
    const uint32_t inc = (uint32_t)(((uint64_t)440 << 16) / 44100);
    for (;;) {
        uint32_t tb = Timer::GetRealMs();
        Scheduler::SleepMs(10);
        uint32_t lat = Timer::GetRealMs() - tb;
        lat = lat > 10 ? lat - 10 : 0;
        if (lat > wake_max) wake_max = lat;
        wake_sum += lat; wake_n++;
        uint32_t now = Timer::GetRealMs();
        uint32_t el = now - t0;
        if (el >= 10000) break;
        // stay ~100 ms ahead of the playback clock, like a pulse client holding its tlength fill
        uint32_t due = (uint32_t)(((uint64_t)el * 44100) / 1000) + 4410;
        uint32_t guard = 0;
        while (written < due && guard++ < 8) {
            uint32_t n = due - written;
            if (n > 2048) n = 2048;
            for (uint32_t i = 0; i < n; i++) {
                int32_t x = (int32_t)(phase & 0x7FFF);
                int32_t y = (x * (32768 - x)) >> 13;
                if (phase & 0x8000) y = -y;
                chunk[2 * i] = chunk[2 * i + 1] = (int16_t)(y * 3 / 4);
                phase = (phase + inc) & 0xFFFF;
            }
            uint32_t w = AudioServer::WriteStream(id, chunk, n);
            // a partial accept: the unaccepted tail is dropped so the phase stays continuous
            // with what was taken (a real client would hold it and retry next REQUEST)
            written += w;
            if (w < n) { break; }
        }
        uint32_t backlog = due > written ? due - written : 0;
        if (backlog > backlog_max) backlog_max = backlog;
        if (!restarted && el >= 5000) {
            restarted = true;
            KuronoShell::Execute("audio restart", buf, (int)sizeof(buf) - 1);
            SerialLogger::Log("[audio2] audio restart issued mid-stream\r\n");
        }
        if (now - last_log >= 1000) {
            last_log = now; sec++;
            AudioMixer::StreamStats st = AudioMixer::GetStats(id);
            uint32_t calls = 0, gap = 0;
            AudioServer::PumpStats(&calls, &gap);
            SerialLogger::Log("[audio2] t="); SerialLogger::LogDec((int)el);
            SerialLogger::Log("ms accepted_bytes="); SerialLogger::LogDec((int)(written * 4));
            SerialLogger::Log(" backlog_frames="); SerialLogger::LogDec((int)backlog);
            SerialLogger::Log(" backlog_max="); SerialLogger::LogDec((int)backlog_max);
            SerialLogger::Log(" underruns="); SerialLogger::LogDec((int)st.underruns);
            SerialLogger::Log(" overflows="); SerialLogger::LogDec((int)st.overflows);
            SerialLogger::Log(" pumps/s="); SerialLogger::LogDec((int)calls);
            SerialLogger::Log(" pump_gap_max="); SerialLogger::LogDec((int)gap);
            SerialLogger::Log("ms wake_max="); SerialLogger::LogDec((int)wake_max);
            SerialLogger::Log("ms wake_mean="); SerialLogger::LogDec((int)(wake_n ? wake_sum / wake_n : 0));
            SerialLogger::Log("ms\r\n");
            wake_max = 0; wake_sum = 0; wake_n = 0;
        }
    }
    uint32_t el = Timer::GetRealMs() - t0;
    AudioMixer::StreamStats st = AudioMixer::GetStats(id);
    SerialLogger::Log("[audio2] RESULT elapsed_ms="); SerialLogger::LogDec((int)el);
    SerialLogger::Log(" accepted_bytes="); SerialLogger::LogDec((int)(written * 4));
    SerialLogger::Log(" bytes_per_s="); SerialLogger::LogDec((int)((uint64_t)written * 4 * 1000 / (el ? el : 1)));
    SerialLogger::Log(" expected=176400 underruns="); SerialLogger::LogDec((int)st.underruns);
    SerialLogger::Log(" consumed_frames="); SerialLogger::LogDec((int)st.frames_consumed);
    SerialLogger::Log(" backlog_max="); SerialLogger::LogDec((int)backlog_max);
    SerialLogger::Log("\r\n");
    AudioServer::DrainStream(id);
    Scheduler::SleepMs(2000);
    AudioServer::CloseStream(id);
    SerialLogger::Log("[audio2] end\r\n");
    HAL::PowerOff();
    for (;;) Scheduler::SleepMs(1000);
}

// test only: kurono.pulseclient=drain|flush runs the pulseaudio test client (audiod
// client) against the running server after 12 s and copies what it printed to the
// serial log
static char g_pulseclient_mode[8];
static int run_kaudio_tool(const char* sub, char* out, int mx);
[[noreturn]] static void pulseclient_entry() {
    static char out[2048];
    Scheduler::SleepMs(12000);
    if (!Userspace::IsReady()) Userspace::Init();
    Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/audiod", "audiod");
    if (proc) {
        const char* av[] = { "audiod", "client", "48000", "6", "440", g_pulseclient_mode, nullptr };
        const char* envp[] = { "PATH=/usr/bin", nullptr };
        LinuxSyscall::ClearConsoleOutput();
        int rc = Userspace::RunProcessWithArgs(proc, av, envp);
        int n = LinuxSyscall::ReadConsoleOutput(out, (int)sizeof(out) - 1);
        out[n < 0 ? 0 : n] = 0;
        SerialLogger::Log(out);
        SerialLogger::Log("[pulsetest] client exit="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
        Scheduler::DestroyProcess(proc);
    } else SerialLogger::Log("[pulsetest] no audiod\r\n");
    for (;;) Scheduler::SleepMs(1000);
}

// usb audio soak gate (kurono.usbaudiotest=1): minutes of tone through the usb backend, with
// and stops from the shell and from /system/bin/kaudio. the 30 s [usbaudio] stats lines are the
// health record.
static int run_kaudio_tool(const char* sub, char* out, int mx) {
    if (!Userspace::IsReady()) Userspace::Init();
    if (!KVFS::Exists("/system/bin/kaudio")) { out[0] = 0; return -2; }
    Process* proc = ElfLoader::LoadELF64FromVFS("/system/bin/kaudio", "kaudio");
    if (!proc) { out[0] = 0; return -3; }
    const char* av[] = { "kaudio", sub, nullptr };
    const char* envp[] = { "PATH=/system/bin:/usr/bin", "HOME=/root", "TMPDIR=/tmp", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    int rc = Userspace::RunProcessWithArgs(proc, av, envp, 1000, 1000);
    int n = LinuxSyscall::ReadConsoleOutput(out, mx - 1);
    if (n < 0) n = 0;
    out[n] = 0;
    Scheduler::DestroyProcess(proc);
    return rc;
}

static bool usbaudiotest_tone(int hz, int ms, int action_ms, const char* action, bool via_tool) {
    AudioMixer::StreamID id = AudioServer::OpenStream("usbaudio-soak", AudioFormat::FMT_S16_LE, 48000, 2);
    if (id == AudioMixer::INVALID_STREAM) {
        SerialLogger::Log("[usbaudio-soak] open failed\r\n");
        return false;
    }
    AudioMixer::SetVolume(id, 100);
    static int16_t chunk[1024 * 2];
    uint32_t total = (uint32_t)(48 * ms), done = 0, phase = 0;
    uint32_t inc = (uint32_t)(((uint64_t)hz << 16) / 48000);
    uint32_t t0 = Timer::GetRealMs();
    bool acted = false, ended = false;
    while (done < total) {
        if (!acted && (int)(Timer::GetRealMs() - t0) >= action_ms) {
            acted = true;
            static char sbuf[4096];
            if (via_tool) {
                int rc = run_kaudio_tool(action, sbuf, (int)sizeof(sbuf));
                SerialLogger::Log("[usbaudio-soak] kaudio "); SerialLogger::Log(action);
                SerialLogger::Log(" rc="); SerialLogger::LogDec(rc);
                SerialLogger::Log(": "); SerialLogger::Log(sbuf);
                SerialLogger::Log("\r\n");
            } else {
                int n = KuronoShell::Execute(action, sbuf, (int)sizeof(sbuf) - 1);
                if (n > 0) { sbuf[n] = 0; SerialLogger::Log("[usbaudio-soak] $ "); SerialLogger::Log(action);
                             SerialLogger::Log("\r\n"); SerialLogger::Log(sbuf); SerialLogger::Log("\r\n"); }
            }
        }
        uint32_t n = total - done;
        if (n > 1024) n = 1024;
        for (uint32_t i = 0; i < n; i++) {
            int32_t x = (int32_t)(phase & 0x7FFF);
            int32_t y = (x * (32768 - x)) >> 13;
            if (phase & 0x8000) y = -y;
            chunk[2 * i] = chunk[2 * i + 1] = (int16_t)(y * 3 / 4);
            phase = (phase + inc) & 0xFFFF;
        }
        uint32_t off = 0;
        long spins = 0;
        while (off < n && spins < 400000L) {
            uint32_t w = AudioServer::WriteStream(id, chunk + off * 2, n - off);
            off += w;
            AudioServer::LockedTick(); USB::PollHID();
            if (w == 0) { __asm__ __volatile__("pause"); spins++; }
        }
        if (off < n) {
            // the stream was force-freed by `audio stop`, or the backend is gone.
            ended = true;
            break;
        }
        done += n;
    }
    SerialLogger::Log("[usbaudio-soak] tone "); SerialLogger::LogDec(hz);
    SerialLogger::Log(" ms="); SerialLogger::LogDec(ms);
    SerialLogger::Log(" wrote="); SerialLogger::LogDec((int)done);
    SerialLogger::Log(ended ? " (ended by action)\r\n" : " (complete)\r\n");
    AudioServer::DrainStream(id);
    for (long i = 0; i < 20000; i++) { AudioServer::LockedTick(); USB::PollHID(); __asm__ __volatile__("pause"); }
    AudioServer::CloseStream(id);
    return true;
}

[[noreturn]] static void usbaudiotest_runner_entry() {
    static char buf[8192];
    Scheduler::SleepMs(8000);
    SerialLogger::Log("[usbaudio-soak] begin\r\n");
    int n = KuronoShell::Execute("audio status", buf, (int)sizeof(buf) - 1);
    if (n > 0) { buf[n] = 0; SerialLogger::Log(buf); SerialLogger::Log("\r\n"); }
    // 120 s with a shell restart at 30 s (the stream must keep going)
    usbaudiotest_tone(440, 120000, 30000, "audio restart", false);
    // 60 s with a shell stop at 20 s (the stream must end)
    usbaudiotest_tone(660, 60000, 20000, "audio stop", false);
    // the ring-3 tool: status, then a restart, then 90 s stopped mid-way by it
    if (run_kaudio_tool("status", buf, (int)sizeof(buf)) >= 0) {
        SerialLogger::Log("[usbaudio-soak] kaudio status: "); SerialLogger::Log(buf); SerialLogger::Log("\r\n");
    } else {
        SerialLogger::Log("[usbaudio-soak] kaudio tool missing\r\n");
    }
    if (run_kaudio_tool("restart", buf, (int)sizeof(buf)) >= 0) {
        SerialLogger::Log("[usbaudio-soak] kaudio restart: "); SerialLogger::Log(buf); SerialLogger::Log("\r\n");
    }
    usbaudiotest_tone(880, 90000, 30000, "stop", true);
    run_kaudio_tool("status", buf, (int)sizeof(buf));
    SerialLogger::Log("[usbaudio-soak] final status: "); SerialLogger::Log(buf); SerialLogger::Log("\r\n");
    SerialLogger::Log("[usbaudio-soak] DONE\r\n");
    HAL::PowerOff();
    for (;;) Scheduler::SleepMs(1000);
}

// kurono.kldtest=<family> proves one KLD nic family: the container brings its driver up,
// DHCP runs, and this runner fetches /hello.txt from the qemu host over eth0. kurono.sched=2 is
// required so the container does not own the bsp.
static bool kld_has(const char* hay, const char* needle)
{
    if (!hay || !needle) return false;
    for (const char* p = hay; *p; p++) {
        const char* a = p;
        const char* b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return true;
    }
    return false;
}

// kurono.kld.replug=1 with a nic kldtest: the net bridge's hot-unplug half.
// the container is started with "netexit" and waits for /tmp/netexit. once DHCP
// has carried frames through the bridge both ways we create that file; the
// container exits, the auto-loop's REAL teardown runs (KldNet::Detach, the ring
// frames freed) and relaunches it ONCE, and the second container re-probes and
// re-attaches eth0. a TX while detached must be refused (no ring, no hang), and
// TX must work again after the re-plug.
static bool kldtest_net_hotplug()
{
    bool up = false;
    for (int i = 0; i < 120 && !up; i++) {
        Scheduler::SleepMs(250);
        up = KldNet::Attached() && KldNet::LinkUp() &&
             KldNet::TxCount() > 0 && KldNet::RxCount() > 0;
    }
    if (!up) {
        SerialLogger::Log("[kldtest] kldnethotplug FAIL (link never carried traffic)\r\n");
        return false;
    }
    uint32_t tx0 = KldNet::TxCount();
    SerialLogger::Log("[kldtest] kldnethotplug: in use (tx=");
    SerialLogger::LogDec((int)KldNet::TxCount());
    SerialLogger::Log(" rx=");
    SerialLogger::LogDec((int)KldNet::RxCount());
    SerialLogger::Log("), unloading the container\r\n");
    if (KVFS::WriteFile("/system/tmp/netexit", "1", 1) < 0) {
        SerialLogger::Log("[kldtest] kldnethotplug FAIL (cannot request the unload)\r\n");
        return false;
    }
    uint8_t frame[60];
    for (int i = 0; i < (int)sizeof(frame); i++) frame[i] = (uint8_t)i;
    bool saw_down = false, refused = false, saw_up = false;
    for (int i = 0; i < 400; i++) {
        Scheduler::SleepMs(100);
        if (!KldNet::Attached()) {
            if (!saw_down)
                SerialLogger::Log("[kldtest] kldnethotplug: backend detached (container exited)\r\n");
            saw_down = true;
            if (!refused) refused = !KldNet::Send(frame, sizeof(frame));
            continue;
        }
        if (saw_down && KldNet::LinkUp()) { saw_up = true; break; }
    }
    bool sent = KldNet::Send(frame, sizeof(frame));
    bool grew = KldNet::TxCount() > tx0;
    bool pass = saw_down && refused && saw_up && sent && grew;
    SerialLogger::Log("[kldtest] kldnethotplug ");
    SerialLogger::Log(pass ? "PASS" : "FAIL");
    SerialLogger::Log(" (detached=");
    SerialLogger::Log(saw_down ? "1" : "0");
    SerialLogger::Log(" tx_refused=");
    SerialLogger::Log(refused ? "1" : "0");
    SerialLogger::Log(" reattached=");
    SerialLogger::Log(saw_up ? "1" : "0");
    SerialLogger::Log(" tx_ok=");
    SerialLogger::Log(sent && grew ? "1" : "0");
    SerialLogger::Log(")\r\n");
    return pass;
}

// kurono.kldtest=hwsimsvc drives the desktop's wi-fi picker against hwsim: scan, wrong
// passphrase, connect over wpa2, disconnect and an open network. the verdict goes to
// /system/tmp/hwsimsvc.result.
static bool kld_streq(const char* a, const char* b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static bool hwsimsvc_state_is(const char* word)
{
    char st[96];
    int n = KVFS::ReadFile("/system/run/kld/wifi_state", st, sizeof(st) - 1);
    if (n <= 0) return false;
    st[n] = 0;
    return kld_has(st, word);
}

static bool hwsimsvc_wait(WiFiState want, const char* state_word, int secs)
{
    for (int i = 0; i < secs * 4; i++) {
        WiFi::Tick();
        if (WiFi::GetState() == want && (!state_word || hwsimsvc_state_is(state_word)))
            return true;
        Scheduler::SleepMs(250);
    }
    return false;
}

static const char* hwsimsvc_run()
{
    static const char* kOpen = "kurono-hwsim";
    static const char* kWpa  = "kurono-hwsim-wpa2";
    static const char* kPsk  = "kurono-hwsim-psk";
    // no auto-join in between the steps: each connect is the test's own.
    WiFi::SetAutoReconnect(false);
    bool up = false;
    for (int i = 0; i < 240 && !up; i++) {
        up = KVFS::Exists("/system/run/kld/wifi_state");
        if (!up) Scheduler::SleepMs(500);
    }
    if (!up) return "FAIL the service never wrote wifi_state";
    SerialLogger::Log("[hwsimsvc] service up, link=");
    SerialLogger::Log(WiFi::LinkKindString());
    SerialLogger::Log(" chip=");
    SerialLogger::Log(WiFi::WirelessChipName());
    SerialLogger::Log("\r\n");

    // 1. scan: both networks, open and wpa2
    int open_sec = -1, wpa_sec = -1, seen = 0;
    for (int round = 0; round < 3 && (open_sec < 0 || wpa_sec < 0); round++) {
        WiFi::Scan();
        for (int i = 0; i < 100 && (open_sec < 0 || wpa_sec < 0); i++) {
            Scheduler::SleepMs(250);
            WiFi::Tick();
            WiFiNetwork* nets = WiFi::GetNetworks();
            seen = WiFi::GetNetworkCount();
            for (int k = 0; k < seen; k++) {
                if (kld_streq(nets[k].ssid, kOpen)) open_sec = (int)nets[k].security;
                if (kld_streq(nets[k].ssid, kWpa))  wpa_sec  = (int)nets[k].security;
            }
        }
    }
    SerialLogger::Log("[hwsimsvc] scan: networks=");
    SerialLogger::LogDec(seen);
    SerialLogger::Log(" open_sec=");
    SerialLogger::LogDec(open_sec);
    SerialLogger::Log(" wpa2_sec=");
    SerialLogger::LogDec(wpa_sec);
    SerialLogger::Log("\r\n");
    if (open_sec != (int)WIFI_OPEN || wpa_sec != (int)WIFI_WPA2)
        return "FAIL scan did not list both networks with their security";

    // 2. a wrong passphrase must be refused, not half-connected
    WiFi::Connect(kWpa, "not-the-passphrase");
    bool refused = hwsimsvc_wait(WIFI_DISCONNECTED, "failed\tauth", 60);
    SerialLogger::Log("[hwsimsvc] wrong passphrase: ");
    SerialLogger::Log(refused ? "refused (failed auth)\r\n" : "NOT refused\r\n");
    if (!refused) return "FAIL a wrong passphrase was not refused";

    // 3. the right passphrase: associated + 4-way handshake
    WiFi::Connect(kWpa, kPsk);
    bool joined = hwsimsvc_wait(WIFI_CONNECTED, "connected", 60);
    WiFiNetwork* cur = WiFi::GetConnectedNetwork();
    SerialLogger::Log("[hwsimsvc] wpa2 connect: ");
    SerialLogger::Log(joined ? "connected to " : "FAILED");
    if (joined && cur) SerialLogger::Log(cur->ssid);
    SerialLogger::Log("\r\n");
    if (!joined || !cur || !kld_streq(cur->ssid, kWpa))
        return "FAIL the wpa2 network did not connect";

    // 4. disconnect is reported back
    WiFi::Disconnect();
    bool left = hwsimsvc_wait(WIFI_DISCONNECTED, "disconnected", 30);
    SerialLogger::Log("[hwsimsvc] disconnect: ");
    SerialLogger::Log(left ? "ok\r\n" : "FAILED\r\n");
    if (!left) return "FAIL the disconnect was not reported";

    // 5. the open network
    WiFi::Connect(kOpen, "");
    bool open_ok = hwsimsvc_wait(WIFI_CONNECTED, "connected", 60);
    SerialLogger::Log("[hwsimsvc] open connect: ");
    SerialLogger::Log(open_ok ? "connected\r\n" : "FAILED\r\n");
    if (!open_ok) return "FAIL the open network did not connect";
    WiFi::Disconnect();
    hwsimsvc_wait(WIFI_DISCONNECTED, "disconnected", 30);
    return "PASS picker: scan, wrong-psk refused, wpa2 connect, disconnect, open connect";
}

[[noreturn]] static void kldtest_runner_entry()
{
    static char out[8192];
    static char cmd[96];
    // the audio families have no eth0 to fetch through. their proof is the pcm
    // stream the container drives: the container writes the outcome to
    // /system/tmp/<family>.result (a linux process's /tmp is kvfs /system/tmp)
    // after the driver probed and a tone went through the ALSA pcm (sndhda) or
    // the ASoC/SOF registration came up (sof, a build+census family). the wav
    // itself is host-side (qemu -audiodev wav), checked by the regression
    // script, because the guest cannot see it.
    if (kld_has(g_kldtest_family, "sndhda") ||
        kld_has(g_kldtest_family, "sndusb")) {
        // kurono.kld.audio=1: the container's ALSA PCM is the backend of Kurono's AudioServer, so the tone
        // is played through the mixer here. In bridge mode the container writes nothing itself. Wait for
        // the container to attach the ring, play, then read its counters (submitted, played, drained) to
        // check that the periods crossed the boundary and reached the real PCM.
        if (KldAudio::Wanted()) {
            for (int i = 0; i < 40 && !KldAudio::Attached(); i++)
                Scheduler::SleepMs(500);
            SerialLogger::Log("[kldtest] ");
            SerialLogger::Log(g_kldtest_family);
            SerialLogger::Log(" audio bridge ");
            SerialLogger::Log(KldAudio::Attached() ? "attached, playing through AudioServer\r\n"
                                                   : "never attached\r\n");
            if (KldAudio::Attached()) {
                // the follow process switches the mixer once the ring exists;
                // do it here too so the tone cannot race the switch.
                bool kld_active = AudioServer::UseBackend("kld");
                if (!kld_active) {
                    SerialLogger::Log("[kldtest] audio bridge: the mixer could not switch to kld\r\n");
                }
                audiotest_tone(440, 3000);
                SerialLogger::Log("[kldtest] submitted=");
                SerialLogger::LogDec((int)KldAudio::SubmittedPeriods());
                SerialLogger::Log(" drained=");
                SerialLogger::LogDec((int)KldAudio::DrainedPeriods());
                SerialLogger::Log(" dropped=");
                SerialLogger::LogDec((int)KldAudio::DroppedPeriods());
                SerialLogger::Log("\r\n");
            }
        }
    }
    // a family whose proof is a verdict file (not an eth0 fetch) writes /system/tmp/<family>.result,
    // and the runner polls it. The nic families skip this block and fall through to the curl path
    // below. Only the families that write a result file get here, so a nic boot does not wait for a
    // file that never comes.
    if (kld_streq(g_kldtest_family, "hwsimsvc")) {
        const char* v = hwsimsvc_run();
        int n = 0; while (v[n]) n++;
        KVFS::Mkdirs("/system/tmp");
        KVFS::WriteFile("/system/tmp/hwsimsvc.result", v, (uint32_t)n);
    }
    if (KldAuto::TestNeedsResultRunner(g_kldtest_family)) {
        static char res[256];
        bool pass = false;
        const char* why = "container wrote no result";
        static char res_path[64];
        char* p = kld_append_str(res_path, "/system/tmp/");
        p = kld_append_str(p, g_kldtest_family);
        p = kld_append_str(p, ".result");
        *p = 0;
        for (int i = 0; i < 60 && !pass; i++) {
            Scheduler::SleepMs(1500);
            if (!KVFS::Exists(res_path)) {
                why = "container wrote no result (probe or pcm failed)";
                continue;
            }
            int n = KVFS::ReadFile(res_path, res, (uint32_t)sizeof(res) - 1);
            if (n < 0) n = 0;
            if (n > (int)sizeof(res) - 1) n = (int)sizeof(res) - 1;
            res[n] = 0;
            if (kld_has(res, "PASS")) { pass = true; break; }
            why = res[0] ? res : "FAIL without a reason";
        }
        SerialLogger::Log("[kldtest] ");
        SerialLogger::Log(g_kldtest_family);
        SerialLogger::Log(" ");
        // the container's verdict string already starts with PASS or FAIL
        // (sndhda "PASS BRIDGE", virtio_gpu "PASS connectors=..."), so prefixing
        // another one printed "PASS PASS ...". print the string as written and
        // only add FAIL when no result file ever arrived.
        if (pass || kld_has(why, "FAIL"))
            SerialLogger::Log(pass ? res : why);
        else {
            SerialLogger::Log("FAIL ");
            SerialLogger::Log(why);
        }
        SerialLogger::Log("\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    // kurono.kld.replug=1 with a nic family: unplug/re-plug the net bridge
    // before the http proof, so the fetch below also checks the re-attached
    // backend.
    if (KldAuto::ReplugTest() && KldAuto::TestNeedsNetRunner(g_kldtest_family))
        kldtest_net_hotplug();
    {
        char* q = kld_append_str(cmd, "curl http://10.0.2.2:");
        q = kld_append_int(q, g_kldbench_port);
        q = kld_append_str(q, "/hello.txt");
        *q = 0;
    }
    bool pass = false;
    const char* why = "no attempt";
    // dhcp + link normally settle in a few seconds; allow a slow TCG-ish boot.
    for (int i = 0; i < 40 && !pass; i++) {
        Scheduler::SleepMs(1500);
        if (!KldNet::Attached()) { why = "container did not attach eth0"; continue; }
        if (!KldNet::LinkUp())   { why = "link never came up"; continue; }
        int n = KuronoShell::Execute(cmd, out, (int)sizeof(out) - 1);
        if (n < 0) n = 0;
        if (n > (int)sizeof(out) - 1) n = (int)sizeof(out) - 1;
        out[n] = 0;
        if (kld_has(out, "hello from kurono")) { pass = true; break; }
        why = "no http body through the kld nic";
    }
    SerialLogger::Log("[kldtest] ");
    SerialLogger::Log(g_kldtest_family[0] ? g_kldtest_family : "?");
    SerialLogger::Log(pass ? " PASS" : " FAIL ");
    if (!pass) SerialLogger::Log(why);
    SerialLogger::Log(" (attached=");
    SerialLogger::Log(KldNet::Attached() ? "1" : "0");
    SerialLogger::Log(" up=");
    SerialLogger::Log(KldNet::LinkUp() ? "1" : "0");
    SerialLogger::Log(" tx=");
    SerialLogger::LogDec((int)KldNet::TxCount());
    SerialLogger::Log(" rx=");
    SerialLogger::LogDec((int)KldNet::RxCount());
    SerialLogger::Log(")\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// headless nic gate (kurono.nettest=1): drives real traffic through eth0 (ping,
// dns, an http fetch from the qemu host at 10.0.2.2:8000), restarts the nic
// driver with `nic restart`, then repeats the traffic to prove the data path
// survived. output goes to com1.
[[noreturn]] static void nettest_runner_entry() {
    SerialLogger::Log("[r3audiotest] runner up\r\n");
    Scheduler::SleepMs(7000);
    static char curl_cmd[96];
    {
        char* q = kld_append_str(curl_cmd, "curl http://10.0.2.2:");
        q = kld_append_int(q, g_kldbench_port);
        q = kld_append_str(q, "/hello.txt");
        *q = 0;
    }
    const char* const CMDS[] = {
        "nic", "ping 10.0.2.2", "ping example.com", curl_cmd,
        "nic restart", "ping 10.0.2.2", curl_cmd, "nic", nullptr
    };
    static char buf[8192];
    for (int i = 0; CMDS[i]; i++) {
        SerialLogger::Log("[nettest] $ ");
        SerialLogger::Log(CMDS[i]);
        SerialLogger::Log("\r\n");
        int n = KuronoShell::Execute(CMDS[i], buf, (int)sizeof(buf) - 1);
        if (n < 0) n = 0;
        if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
        buf[n] = 0;
        SerialLogger::Log(buf);
        SerialLogger::Log("\r\n[nettest] ---\r\n");
        Scheduler::SleepMs(1500);
    }
    SerialLogger::Log("[nettest] DONE\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// kurono.netsoak=1: 100 pings to the qemu host, then /big.bin (30 MB) from the
// http server on kurono.kldbench.port and its md5, over whatever carries eth0.
//
[[noreturn]] static void netsoak_runner_entry() {
    Scheduler::SleepMs(7000);
    static char wget_cmd[128];
    {
        char* q = kld_append_str(wget_cmd, "busybox wget -T 20 -O /tmp/big.bin http://10.0.2.2:");
        q = kld_append_int(q, g_kldbench_port);
        q = kld_append_str(q, "/big.bin");
        *q = 0;
    }
    const char* const CMDS[] = { "nic", "ping -c 100 10.0.2.2", wget_cmd, "busybox md5sum /tmp/big.bin", "nic", nullptr };
    static char buf[16384];
    for (int i = 0; CMDS[i]; i++) {
        SerialLogger::Log("[netsoak] $ ");
        SerialLogger::Log(CMDS[i]);
        SerialLogger::Log("\r\n");
        int n = KuronoShell::Execute(CMDS[i], buf, (int)sizeof(buf) - 1);
        if (n < 0) n = 0;
        if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
        buf[n] = 0;
        // the end holds the statistics
        SerialLogger::Log(n > 600 ? buf + n - 600 : buf);
        SerialLogger::Log("\r\n[netsoak] ---\r\n");
    }
    SerialLogger::Log("[netsoak] DONE\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

[[noreturn]] static void bbtest_runner_entry() {
    Scheduler::SleepMs(6000);
    // one argument per run. swap the blob at src/userprogs/busybox.elf to
    // test any prebuilt binary; these args suit busybox and ntfsprogs both.
    //
    static const char* const TRIES[] = { "/dev/sda1", "-n /dev/sda1",
                                         "/dev/sda", nullptr };
    for (int i = 0; TRIES[i]; i++) {
        SerialLogger::Log("[bbtest] --- busybox ");
        SerialLogger::Log(TRIES[i][0] ? TRIES[i] : "(bare)");
        SerialLogger::Log(" ---\r\n");
        Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/busybox", "busybox");
        if (!p) { SerialLogger::Log("[bbtest] LOAD FAILED\r\n"); continue; }
        const char* av0[] = { "prog", nullptr };
        const char* av1[] = { "prog", TRIES[i], nullptr };
        const char** av = TRIES[i][0] ? av1 : av0;
        const char* envp[] = { "PATH=/usr/bin", "HOME=/root", nullptr };
        int rc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("[bbtest] rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
    }
    SerialLogger::Log("[bbtest] DONE\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// headless hypervisor gate (kurono.vmtest=1): creates a minimal VM with defaults and exercises
// VMCS, EPT and SetupDevices, where PCIPassthrough and IOMMU init live. this is the go/no-go for
// the KLD passthrough fallback.
[[noreturn]] static void vmtest_runner_entry() {
    Scheduler::SleepMs(3000);
    SerialLogger::Log("[vmtest] hypervisor available=");
    SerialLogger::Log(Hypervisor::IsAvailable() ? "yes" : "NO");
    SerialLogger::Log("\r\n");
    VMConfig cfg;
    cfg.SetDefaults();
    bool ok = Hypervisor::CreateVM(cfg);
    SerialLogger::Log(ok ? "[vmtest] CreateVM OK (vmcs+ept+devices up)\r\n"
                         : "[vmtest] CreateVM FAILED\r\n");
    if (ok) Hypervisor::DestroyVM();
    SerialLogger::Log("[vmtest] DONE\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

// kdf crash-recovery self-test runner kernel-process (kurono.kdf.test). spawned
// after the desktop is up; deliberately faults a kdf driver + verifies the
// kernel survives + the driver restarts, logs PASS/FAIL, optionally powers off.
//
[[noreturn]] static void kdf_selftest_entry() {
    // let the desktop + kinit settle so the crash monitor is ticking.
    Scheduler::SleepMs(3000);
    KDF::RunCrashRecoveryTest();
    for (;;) Scheduler::SleepMs(60000);
}

bool g_envwatch = false;     // kurono.envwatch=1, shell.cpp
bool g_pflooptest = false;   // kurono.pflooptest=1: [pfloop] self-test, linux_syscall.cpp

// unpack a ustar file from the KURONO root into base_dir without loading it into ram: only each
// member's 512-byte header is read, and the member becomes a lazy KVFS node over its slice of the
// archive. one node per member instead of heap copies at every boot.
static bool extract_tar_root_lazy(const char* name83, const char* base_dir) {
    uint64_t arc_sz = 0;
    if (DiskLog::StatRootFile(name83, &arc_sz) != 0 || arc_sz == 0) return false;
    bool any = false;
    char hdr[512];
    for (uint64_t pos = 0; pos + 512 <= arc_sz; ) {
        int64_t got = DiskLog::ReadRootFileAt(name83, pos, hdr, 512);
        if (got != 512) break;
        bool empty = true;
        for (int i = 0; i < 512; i++) if (hdr[i]) { empty = false; break; }
        if (empty) break;   // two zero blocks end an archive; one is enough to stop
        char name[200];
        int nl = 0;
        while (nl < 100 && hdr[nl]) { name[nl] = hdr[nl]; nl++; }
        name[nl] = 0;
        // octal size field (12 bytes, may be space/NUL terminated)
        uint32_t fsize = 0;
        for (int i = 124; i < 136 && hdr[i] >= '0' && hdr[i] <= '7'; i++) fsize = (fsize << 3) | (uint32_t)(hdr[i] - '0');
        char typeflag = hdr[156];
        uint64_t data_off = pos + 512;
        pos = data_off + (((uint64_t)fsize + 511u) & ~511ull);
        if (data_off + fsize > arc_sz) break;
        const char* nstart = name;
        if (nstart[0] == '.' && nstart[1] == '/') nstart += 2;
        if (!nstart[0]) continue;
        char full[256];
        int fp = 0;
        for (const char* q = base_dir; *q && fp < 254; q++) full[fp++] = *q;
        if (fp == 0 || full[fp - 1] != '/') full[fp++] = '/';
        for (const char* q = nstart; *q && fp < 254; q++) full[fp++] = *q;
        full[fp] = 0;
        if (typeflag == '5') {                       // directory
            if (fp > 1 && full[fp - 1] == '/') full[fp - 1] = 0;
            KVFS::Mkdirs(full);
            continue;
        }
        if (typeflag != '0' && typeflag != 0 && typeflag != '7') continue;   // files only
        // ensure the parent directories exist
        char dir[256];
        int last = -1;
        for (int i = 0; full[i]; i++) if (full[i] == '/') last = i;
        if (last > 0) {
            for (int i = 0; i < last; i++) dir[i] = full[i];
            dir[last] = 0;
            KVFS::Mkdirs(dir);
        }
        if (KVFS::WriteRootTarSliceFile(full, name83, (uint32_t)data_off, fsize) == KVFS_OK) {
            any = true;
        }
    }
    return any;
}

// kurono.tztest=1 checks the embedded zone table and engine at boot: dst edges for America/Denver
// and odd offsets such as Kathmandu +05:45 and Chatham +13:45. it also logs the RTC in the
// current zone.
static bool tz_same(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void tztest_run() {
    int pass = 0, fail = 0;
    struct Case { const char* zone; int64_t utc; int32_t off; bool dst; const char* abbr; };
    static const Case cases[] = {
        { "America/Denver",      1772960340, -25200, false, "MST"  },   // 2026-03-08 08:59Z
        { "America/Denver",      1772960400, -21600, true,  "MDT"  },   // 09:00Z: spring forward
        { "America/Denver",      1793519940, -21600, true,  "MDT"  },   // 2026-11-01 07:59Z
        { "America/Denver",      1793520000, -25200, false, "MST"  },   // 08:00Z: fall back
        { "Asia/Kathmandu",      1767225600,  20700, false, "+0545" },
        { "Asia/Dhaka",          1767225600,  21600, false, "+06"   },
        { "Australia/Lord_Howe", 1767225600,  39600, true,  "+11"   },   // 30 minute dst
        { "Pacific/Chatham",     1767225600,  49500, true,  "+1345" },
    };
    SerialLogger::Log("[tztest] zones="); SerialLogger::LogDec(TzDb::ZoneCount());
    SerialLogger::Log(" zone="); SerialLogger::Log(TimeManager::Zone());
    SerialLogger::Log("\r\n");
    if (TzDb::ZoneCount() > 400) pass++;
    else { fail++; SerialLogger::Log("[tztest] FAIL the table did not load\r\n"); }
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const Case& c = cases[i];
        const int z = TzDb::FindZone(c.zone);
        TzResult r;
        const bool ok = z >= 0 && TzDb::LocalFromUtc(z, c.utc, &r) &&
                        r.offset == c.off && r.dst == c.dst && tz_same(r.abbr, c.abbr);
        if (ok) pass++;
        else {
            fail++;
            SerialLogger::Log("[tztest] FAIL "); SerialLogger::Log(c.zone);
            SerialLogger::Log(" utc="); SerialLogger::LogDec((int)c.utc);
            SerialLogger::Log(" want "); SerialLogger::LogDec(c.off);
            SerialLogger::Log(" got "); SerialLogger::LogDec(z >= 0 ? r.offset : 0);
            SerialLogger::Log("\r\n");
        }
    }
    {   // what the RTC reads in the zone in force (the boot test's own output)
        DateTime u = TimeManager::NowUTCDateTime();
        DateTime l = TimeManager::NowLocalDateTime();
        int32_t off = 0; bool dst = false; const char* ab = "UTC";
        TimeManager::LocalAtUTC(TimeManager::NowUTC(), &off, &dst, &ab);
        SerialLogger::Log("[tztest] rtc utc=");
        SerialLogger::LogDec(u.year); SerialLogger::Log("-"); SerialLogger::LogDec(u.mon);
        SerialLogger::Log("-"); SerialLogger::LogDec(u.dom); SerialLogger::Log(" ");
        SerialLogger::LogDec(u.h); SerialLogger::Log(":"); SerialLogger::LogDec(u.m);
        SerialLogger::Log(" local=");
        SerialLogger::LogDec(l.year); SerialLogger::Log("-"); SerialLogger::LogDec(l.mon);
        SerialLogger::Log("-"); SerialLogger::LogDec(l.dom); SerialLogger::Log(" ");
        SerialLogger::LogDec(l.h); SerialLogger::Log(":"); SerialLogger::LogDec(l.m);
        SerialLogger::Log(" off="); SerialLogger::LogDec(off);
        SerialLogger::Log(" dst="); SerialLogger::LogDec(dst ? 1 : 0);
        SerialLogger::Log(" abbr="); SerialLogger::Log(ab); SerialLogger::Log("\r\n");
    }
    if (TimeManager::Zone()[0]) {   // the files KLS reads (time.cpp SyncKlsZone)
        uint8_t hdr[4] = { 0, 0, 0, 0 };
        const int sz = KVFS::GetFileSize("/system/etc/localtime");
        const bool tzif = sz > 44 && KVFS::ReadFile("/system/etc/localtime", hdr, 4) == 4 &&
                          hdr[0] == 'T' && hdr[1] == 'Z' && hdr[2] == 'i' && hdr[3] == 'f';
        char name[64]; name[0] = 0;
        const int n = KVFS::ReadFile("/system/etc/timezone", name, (uint32_t)sizeof(name) - 1);
        if (n > 0) name[n] = 0;
        if (tzif && tz_same(name, TimeManager::Zone())) pass++;
        else {
            fail++;
            SerialLogger::Log("[tztest] FAIL /etc/localtime or /etc/timezone\r\n");
        }
    }
    SerialLogger::Log(fail == 0 ? "[tztest] PASS " : "[tztest] FAIL ");
    SerialLogger::LogDec(pass); SerialLogger::Log("/");
    SerialLogger::LogDec(pass + fail); SerialLogger::Log("\r\n");
}

extern "C" void kernel_main(uint64_t magic, uint64_t mb_addr) {
    Hyper::Early(magic, mb_addr);   // before anything changes the image
    HotSwap::Early(magic, mb_addr);   // started by the kernel before this one? then the disk is held back from here on
    SerialLogger::Init();
    SerialLogger::Log("Kurono OS Starting...\r\n");
    RuntimeLog::LogBoot("kernel_main entered");

    // if booted via mb2, convert the tagged info to mb1 format so all
    // existing kernel code works unchanged.
    if (magic == 0x36d76289) {
        SerialLogger::Log("Multiboot2 detected - converting to MB1 compat\r\n");
        RuntimeLog::LogBoot("multiboot2 detected");
        convert_mb2_to_mb1(mb_addr);
        mb_addr = (uint64_t)(uintptr_t)&mb2_compat_info;
        magic = 0x2BADB002;     // pretend it's mb1 from here on
    }

    vga_clear();
    vga_puts("Kurono OS booting...\n", 0x0A);
    if (HotSwap::Break("panic0")) KernelPanic::KeBugCheckEx(0xE2, 0, 0, 0, 0, "a test: this kernel crashes at once", __FILE__, __LINE__);

    // this gives immediate visual feedback even before any subsystem init
    multiboot_info_t* mbi_early = (multiboot_info_t*)(uintptr_t)mb_addr;
    if (magic == 0x2BADB002) {
        KernelPanic::Initialize(mbi_early);
    }
    // kurono.bootdebug=1: the early green bar + debug text below and the dark
    // blue test fill after Graphics::Init. default off, so the first thing on
    // screen after the firmware is the boot animation.
    const bool boot_debug = magic == 0x2BADB002 && (mbi_early->flags & (1u << 2)) && mbi_early->cmdline != 0 &&
                            !HotSwap::Warm() &&   // the picture of the kernel before stays
                            boot_has_token((const char*)(uintptr_t)mbi_early->cmdline, "kurono.bootdebug=1");
    if (!boot_debug) SerialLogger::Log("Early FB: debug screen off (kurono.bootdebug=1 shows it)\r\n");
    bool has_early_fb = false;
    if (boot_debug && magic == 0x2BADB002 && (mbi_early->flags & (1u << 12)) && mbi_early->framebuffer_addr != 0
        && mbi_early->framebuffer_width > 0 && mbi_early->framebuffer_height > 0
        && mbi_early->framebuffer_type != 2) {
        uint64_t fb = mbi_early->framebuffer_addr;
        uint32_t pitch = mbi_early->framebuffer_pitch;
        uint32_t fw = mbi_early->framebuffer_width;
        uint32_t fh = mbi_early->framebuffer_height;
        uint8_t  fbpp = mbi_early->framebuffer_bpp;

        // draw a bright green bar at top of screen (32px) - proves we're alive
        uint8_t* fbp = (uint8_t*)(uintptr_t)fb;
        uint32_t bpp = fbpp / 8;
        for (uint32_t y = 0; y < 32 && y < fh; y++) {
            for (uint32_t x = 0; x < fw; x++) {
                uint8_t* p = fbp + y * pitch + x * bpp;
                if (bpp == 4) { p[0]=0x00; p[1]=0xFF; p[2]=0x00; p[3]=0xFF; }
                else if (bpp == 3) { p[0]=0x00; p[1]=0xFF; p[2]=0x00; }
            }
        }
        __asm__ __volatile__("wbinvd" ::: "memory");

        // init early text renderer and show diagnostic info on the fb
        early_fb_init_text(fb, pitch, fw, fh, fbpp);
        for (int r = 0; r < 512; r++) g_scr_len[r] = (uint16_t)(fw / (fw >= 2400 ? 16 : 8));   // wipe what the loader left
        SerialLogger::SetScreenHook(screen_log_hook);
        early_fb_puts("Kurono OS booting...\n", 0xFFFFFF);
        early_fb_puts("FB: ", 0x00FF00);
        early_fb_puthex32((uint32_t)(fb >> 32), 0x00FF00);
        early_fb_puthex32((uint32_t)(fb & 0xFFFFFFFF), 0x00FF00);
        early_fb_puts(" ", 0x00FF00);
        early_fb_puthex32(fw, 0x00FF00);
        early_fb_putc('x', 0x00FF00);
        early_fb_puthex32(fh, 0x00FF00);
        early_fb_putc('\n', 0);
        early_fb_flush();

        has_early_fb = true;
        SerialLogger::Log("Early FB: drew green bar + text\r\n");
    } else {
        SerialLogger::Log("Early FB: SKIPPED (flags=0x");
        if (magic == 0x2BADB002) {
            SerialLogger::LogHex(mbi_early->flags);
            SerialLogger::Log(" addr=0x");
            SerialLogger::LogHex((uint32_t)(mbi_early->framebuffer_addr & 0xFFFFFFFF));
            SerialLogger::Log(" type=");
            SerialLogger::LogDec((int)mbi_early->framebuffer_type);
        } else {
            SerialLogger::Log("BAD_MAGIC");
        }
        SerialLogger::Log(")\r\n");
    }

    if (magic != 0x2BADB002) {
        vga_puts("FATAL: Bad multiboot magic!\n", 0x0C);
        if (has_early_fb) { early_fb_puts("FATAL: Bad multiboot magic!\n", 0xFF0000); early_fb_flush(); }
        SerialLogger::Log("FATAL: Invalid Multiboot Magic!\r\n");
        while (true) { __asm__ __volatile__("cli; hlt"); }
    }

    bool boot_text_only = false;
    bool boot_console_realtime = false;
    bool boot_emergency = false;
    bool boot_cli = false;
    // kurono.mode=recovery (the EFI loader decides, see system/bootcfg.h):
    // the cli boot path, then Kurono Recovery instead of the cli prompt.
    bool boot_recovery = false;
    int  boot_recovery_reason = 0;
    // kurono.safe=1 or recovery: no KLD linux drivers this boot.
    bool boot_safe = false;
    static char boot_slot[32];
    boot_slot[0] = 0;
    bool boot_cli_poweroff = false;
    // autologin: skip the lockscreen/first-boot wizard and drop straight to
    // the desktop with a default user. used by the bootable iso "straight to
    // desktop" entry so a fresh vm boots to a usable desktop with no typing.
    bool boot_autologin = false;
    bool boot_autologin_always = false;
    bool boot_power_steps = false;   // kurono.powertest
    bool boot_setup_entry = false;   // kurono.installer=1: the setup's own boot never signs in
    bool boot_media_seed = false;   // kurono.media.seed=1: copy the on-demand demo clips into /home/user/Videos
    // ffmpeg on-device smoke test, parsed early into a bool: the grub cmdline
    // string lives in low memory that the (now large) kernel image/heap can
    // clobber before the test runs deep in boot, so we must latch it now.
    bool boot_ffmpeg_test = false;
    bool boot_dyntest_test = false;   // run the dynamic-pie ld-kurono smoke test
    bool boot_logcheck = false;       // dump /kurono/var/log contents to verify logging
    // headless two-boot kfs persistence test (kurono.kfstest): boot 1 writes user
    // data + times SaveTree then powers off; boot 2 verifies it restored from the
    // KFS volume + times LoadTree, logs PASS/FAIL, then powers off.
    bool boot_kfstest = false;
    // headless storage benchmark (kurono.kfsbench): formats the nvme DATA disk to
    // a fresh KFS volume + measures seq/rand throughput, snapshot save/restore,
    // and per-op nvme command counts; logs everything to serial, then powers off.
    // destructive to the data disk, so gate it behind the explicit token.
    bool boot_kfsbench = false;
    // ksa isolation self-test: spawn the isolated context, prove the main os has
    // no page-table mapping into it, exercise the read-only verdict channel, then
    // tear down. latched early like the other smoke-test flags.
    bool boot_ksa_test = false;
    // interactive ksa prompt demo: once the desktop is up, draw the REAL
    // on-screen ksa modal and let keyboard/mouse (or synthetic input) drive the
    // verdict. for headless screendump + verdict-flow verification of the
    // prompt. gated by kurono.ksa.prompt[=cred|nocred].
    bool boot_ksa_prompt = false;
    bool boot_ksa_prompt_cred = true;   // default: collect a credential
    // kcl language self-test: run the kcl interpreter test suite headless at
    // boot and log PASS/FAIL per test to serial. gated by kurono.kcltest.
    bool boot_kcl_test = false;
    // 802.11i wpa2 crypto self-test: assert the wifi security core (pbkdf2/prf/
    // ccmp/...) against published vectors headless at boot. gated by
    // kurono.wifitest. proves the security core even with no radio.
    bool boot_wifi_test = false;
    // platform self-test (kurono.platformtest=1): crypto vectors, password
    // hashing and the other platform modules' offline checks.
    bool boot_platform_test = false;
    // kj language self-test: run the kj (kurono javascript) suite + kss-binding
    // checks headless at boot. gated by kurono.kjtest.
    bool boot_kj_test = false;
    // kj-scripted animation demo: once the desktop is up, run the shipped
    // accent-animation .kj script so a real on-screen animation is driven through
    // the kj host bindings. gated by kurono.kjdemo.
    bool boot_kj_demo = false;
    // kurono.kinit.test gates the kinit self-tests. It registers the bounded test services (memory-limit
    // hog, watchdog, socket-activated, parallel, cycle). Once the desktop is up, it runs the
    // self-tests and logs PASS or FAIL and the numbers to serial. kurono.kinit.poweroff=1 powers off
    // after they finish, for headless ci runs.
    bool boot_kinit_test = false;
    bool boot_kinit_poweroff = false;
    // kdf crash-recovery self-test gate (kurono.kdf.test) + poweroff-after.
    bool boot_kdf_test = false;
    bool boot_kdf_poweroff = false;
    // linux syscall-abi self-test gate (kurono.klstest): drive a representative
    // syscall from each tier through LinuxSyscall::Dispatch and log PASS/FAIL per
    // check headless at boot. proves the tier 1-11 build-out is wired + sane
    // without a GUI run. kurono.klstest.poweroff=1 powers off after.
    bool boot_kls_test = false;
    bool boot_kls_poweroff = false;
    // kmemx (memory compression engine) self-test gate (kurono.kmemxtest):
    // run the lz4 + pool + dedup self-tests headless at boot, log PASS/FAIL to
    // serial, optionally power off. proves the engine without the gui.
    bool boot_kmemx_test = false;
    bool boot_kmemx_poweroff = false;
    // SSE2 pixel primitive bit-exactness gate (kurono.blittest): compares every
    // ui/blit_simd kernel against its scalar reference on random data incl.
    // unaligned edges. kurono.blittest.poweroff=1 powers off after.
    bool boot_blit_test = false;
    bool boot_blit_poweroff = false;
    // raw 1:1 mouse (no accel) - accessibility + deterministic synthetic input.
    bool boot_mouse_raw = false;
    // setup mode: run the graphical installer / first-setup wizard instead of
    // dropping straight to the desktop. gated by the "Kurono Setup" grub entry
    // (kurono.setup=1). the main entry stays autologin -> desktop.
    bool boot_setup = false;
    bool boot_kmemx_on = false;   // kurono.kmemx=1 (or kmxidle=1): the engine is off without it
    bool boot_kmemx_off = false;  // kurono.kmemx=0: kmemx kill switch for a/b runs
    bool boot_kmx_idle_off = false; // kurono.kmxidle=0 disables the kinit-driven idle scan
    bool boot_kmx_active_on = false; // kurono.kmxactive=1 also scans spaces with a running task
    bool boot_kmx_zero = false;      // kurono.kmxzero=1 only compresses all-zero pages (old mode)
    bool boot_fftrace = false;    // kurono.fftrace=1 turns the firefox debug probes back on
    bool boot_usocklog = false;   // kurono.usocklog=1 log every unix slot alloc/close (firefox2 diag)
    bool boot_pincpu_off = false; // kurono.pincpu=0 turns off the default cpu pinning
    bool boot_madvlazy = false;   // kurono.madvlazy=1: lazy madvise and thread spread, for a/b runs
    bool boot_fastrun = true;     // short autorun grace is DEFAULT; kurono.fastrun=0 restores the old 4s/2s
    int  boot_fpsbench = 0;       // kurono.fpsbench=1 uncapped / =2 capped-but-forced
    uint32_t boot_pacetest = 0;   // kurono.pacetest=SECS synthetic slow frames, qemu rig
    bool boot_vgsync = false;     // kurono.vgsync=1 restores the BLOCKING virtio present (a/b)
    bool boot_irqlat = false;     // kurono.irqlat=1 runs the userspace wake-latency probe
    bool boot_pollrestart = false;   // kurono.pollrestart=N runs the parked-poll cost probe
    bool boot_sysbench = false;      // kurono.sysbench=N runs the per-syscall cost probe
    bool boot_shmtest = false;    // kurono.shmtest=1
    bool boot_ipctest = false;    // kurono.ipctest=1
    bool boot_pulsefuzz = false;  // kurono.pulsefuzz=1
    bool boot_wlfuzz = false;     // kurono.wlfuzz=1: hostile wayland protocol fuzz
    bool boot_dbusfuzz = false;   // kurono.dbusfuzz=1: hostile dbus session bus fuzz
    bool boot_limtest = false;    // kurono.limtest=1
    bool boot_dvtest = false;     // kurono.dvtest=1 data volume standard test
    bool boot_proctest = false;   // kurono.proctest=1
    bool boot_opentest = false;   // kurono.opentest=1: cloexec / unix socket cap / poll(-1) checks
    bool boot_kcasttest = false;  // kurono.kcasttest=1: screen sharing kernel test
    bool boot_lotest = false;     // kurono.lotest=1: af_inet loopback and server checks
    bool boot_nltest = false;     // kurono.nltest=1: hostile netlink and SIOCGIF checks
    bool boot_statxtest = false;  // kurono.statxtest=1: statx vs stat, user pointer, raw-node churn
    bool boot_fpustress = false;  // kurono.fpustress=1: ring-3 vector state stress
    bool boot_wltxtest = false;   // kurono.wltxtest=1: compositor send path under a full client ring
    bool boot_spawntest = false;  // kurono.spawntest=1 runs the posix_spawn static-elf64 repro
    bool boot_vmtest = false;     // kurono.vmtest=1 headless hypervisor vmcs/ept gate
    bool boot_kld = false;
    bool boot_kldapitest = false;   // kurono.kld=apitest shim self-test
    bool boot_kldi2chid = false;    // kurono.kld=i2chid real touchpad family
    bool boot_fingertest = false;   // kurono.tp.fingertest=1
    bool boot_kldtaptest = false;   // kurono.kld.taptest=1 live tap-to-click check
    bool boot_kldiwlwifi = false;   // kurono.kld=iwlwifi real BE200
    bool boot_kldbench = false;   // kurono.kld.bench=1 network a/b instrument
    bool boot_gpupower = false;   // kurono.vm.gpu=nvidia dgpu power-on, kurono.vm.gpupower=0 skips it
    bool boot_kldacpi = false;    // kurono.kld.acpi=1 acpica container        // kurono.kld=1 runs the KLD driver container
    bool boot_kldauto = false;    // kurono.kld=auto match pci devices to driver id tables
    bool boot_kldmsixcheck = false; // kurono.kld.msixcheck=1 kernel msi-x table page self check
    bool boot_kldstats = false;   // kurono.kld.stats=1 print ioapic access counters once after boot
    bool boot_uatest = false;     // kurono.uatest=1 user-pointer validation gate
    bool boot_magtest = false;    // kurono.magtest=1 magnifier self-test
    bool boot_findtest = false;   // kurono.findtest=1 parallel find/Glob/Grep tree walk
    bool boot_kentest = false;   // kurono.kentest=1 privilege-gate regression
    bool boot_btkeytest = false; // kurono.btkeytest=1 bluetooth key store access test
    bool boot_btauthtest = false; // kurono.btauthtest=1 settings socket auth test
    bool boot_kshtest = false;    // kurono.kshtest=1 /dev/kshell rescue-channel gate
    bool boot_memtest = false;    // kurono.memtest=1 ring-3 fill + verify of most of free ram
    bool boot_kmemalloc = false;  // kurono.kmemalloc=1 anon fill beyond RAM + verify (KMemX gate)
    bool boot_churn = false;      // kurono.churn=1 fork/exec/mmap churn for the leak census
    bool boot_termrace = false;   // kurono.termrace=1 pick->load group-kill regression test
    bool boot_vforkexec = false;  // kurono.vforkexectest=1
    bool boot_echildtest = false; // kurono.echildtest=1: wait4, exit and vfork stress
    bool boot_ext4test = false;   // kurono.ext4test=1: concurrent ext4 stress
    bool boot_ext4win = false;    // kurono.ext4wintest=1: QEMU-only prealloc window check
    bool boot_ext4bench = false;  // kurono.ext4bench=1 ext4 throughput benchmark
    bool boot_fat32bench = false; // kurono.fat32bench=1 FAT32 leg of the comparison
    bool boot_ext4mounttest = false; // kurono.ext4mounttest=1 shell mount -t ext4 path
    bool boot_mmapchurn = false;  // kurono.mmapchurn=<s>: 10000 mmap/munmap pairs after s
    bool boot_kldperm = false;    // kurono.kldperm=<s>: one broker op from an ordinary process
    bool boot_elfreload = false;  // kurono.elfreloadtest=1 fault-kill then reload a static image
    uint32_t boot_census_s = 0;   // kurono.memcensus=1: report period (kurono.memcensus.s=N, default 30)
    uint32_t boot_taskmem_log_s = 0;   // kurono.taskmem.log=N: [taskmem] report every N s
    bool boot_dsai = false;       // kurono.dsai=1 ai recovery client end-to-end gate
    bool boot_rtest = false;      // kurono.rtest=1 recovery toolbox gate
    bool boot_claude = false;     // kurono.claude=1 claude code headless gate
    bool boot_audiotest = false;  // kurono.audiotest=1 hd audio tone + restart gate
    bool boot_uactest = false;    // kurono.uactest=1 usb audio descriptor parser self test
    bool boot_usbtest = false;    // kurono.usbtest=1 usb hid report parser self test
    bool boot_usbtest2 = false;   // kurono.usbtest2=1 two-task controller lock test
    bool boot_usbmsdtest = false; // kurono.usbmsdtest=1 usb mass storage end to end self test
    bool boot_audiotest2 = false; // kurono.audiotest=2 streaming-client pump gate
    bool boot_mixtest = false;    // kurono.mixtest=1 per-app mixer self-test (mixer)
    bool boot_mixdemo = false;    // kurono.mixtest=demo named streams for the UI (mixer)
    bool boot_usbaudiotest = false; // kurono.usbaudiotest=1 usb audio soak + recovery gate
    bool boot_nettest = false;    // kurono.nettest=1 nic traffic + `nic restart` gate
    bool boot_netsoak = false;    // kurono.netsoak=1
    bool boot_kldtest = false;    // kurono.kldtest=<family> one-flag KLD nic end-to-end gate
    bool boot_bbtest = false;     // kurono.bbtest=1 third-party linux binary gate
    bool boot_wififw_test = false; // kurono.wififw.test=1 ISO Wi-Fi firmware self test
    // kurono.kldfw.test=<name>: load one firmware file through the KURONO store
    // (kld_fw.cpp, the installed system's path) and log its KVFS size. This is
    // how the first-boot native driver gets the setup's copy; it needs no radio,
    // so a base kernel boot proves the store chain on real bytes.
    char boot_kldfw_test[96]; boot_kldfw_test[0] = 0;
    int  boot_setup_screen = 0;   // optional start screen for the setup wizard
    char boot_cli_run[160];
    boot_cli_run[0] = 0;
    static char boot_gui_run[256];
    boot_gui_run[0] = 0;
    const char* boot_cmdline = nullptr;
    // sanitize IA32_TSC_ADJUST on the bsp before any tsc base exists. firmware left a different value
    // per cpu; rdtsc disagreed by 0.6 to 0.9 s across cpus, writing 0 everywhere makes them agree.
    // kurono.tscadjust=0 keeps firmware values, and kurono.tscadjust.test=1 injects the laptop value.
    {
        const char* tc = (mbi_early && (mbi_early->flags & (1u << 2)) && mbi_early->cmdline != 0)
                             ? (const char*)(uintptr_t)mbi_early->cmdline : nullptr;
        SMP::TscAdjustBoot(!boot_has_token(tc, "kurono.tscadjust=0"),
                           boot_has_token(tc, "kurono.tscadjust.test=1"));
    }
    if (mbi_early && (mbi_early->flags & (1u << 2)) && mbi_early->cmdline != 0) {
        boot_cmdline = (const char*)(uintptr_t)mbi_early->cmdline;
        Kos::SaveCmdline(boot_cmdline);   // for `kos boot cmdline`
        if (boot_has_token(boot_cmdline, "kurono_mode=text") || boot_has_token(boot_cmdline, "kurono.text=1")) {
            boot_text_only = true;
        }
        if (boot_has_token(boot_cmdline, "kurono_mode=console") || boot_has_token(boot_cmdline, "kurono.console=1")) {
            boot_console_realtime = true;
        }
        if (boot_has_token(boot_cmdline, "kurono_mode=emergency") || boot_has_token(boot_cmdline, "kurono.emergency=1")) {
            boot_emergency = true;
        }
        if (boot_has_token(boot_cmdline, "-cli") || boot_has_token(boot_cmdline, "kurono_mode=cli") ||
            boot_has_token(boot_cmdline, "kurono.cli=1")) {
            boot_cli = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.mode=recovery")) {
            boot_recovery = true;
            boot_cli = true;
            boot_safe = true;
            for (int r = 1; r <= 6; r++) {   // bootcfg.h Reason: 4 repeat panic, 5 recovery failed, 6 kernel decision
                char tok[32] = "kurono.recovery.reason=0";
                tok[23] = (char)('0' + r);
                if (boot_has_token(boot_cmdline, tok)) boot_recovery_reason = r;
            }
        }
        if (boot_has_token(boot_cmdline, "kurono.safe=1")) boot_safe = true;
        {   // kurono.panic.window=N: minutes after boot a second panic counts as early (bootcfg.h)
            char pw[12];
            if (boot_get_value(boot_cmdline, "kurono.panic.window", pw, (int)sizeof(pw))) {
                uint32_t n = 0;
                for (int i = 0; pw[i] >= '0' && pw[i] <= '9' && i < 6; i++) n = n * 10 + (uint32_t)(pw[i] - '0');
                if (n) BootCfg::SetPanicWindowMin(n);
            }
        }
        boot_get_value(boot_cmdline, "kurono.boot.slot", boot_slot, (int)sizeof(boot_slot));
        SysUpdate::SetBootSlot(boot_slot);   // before any KURONO root file is read
        {   // test rig of system updates (system/sysupdate.h)
            char uv[16];
            if (boot_get_value(boot_cmdline, "kurono.sysupdate.run", uv, sizeof(uv))) SysUpdate::SetTestRun(uv);
            if (boot_get_value(boot_cmdline, "kurono.sysupdate.pause", uv, sizeof(uv))) SysUpdate::SetTestPause(uv[0] - '0');
            if (boot_has_token(boot_cmdline, "kurono.sysupdate.broken=1")) SysUpdate::SetTestBroken();
        }
        KldAuto::SetPlaceBars(boot_has_token(boot_cmdline, "kurono.kld.bars=1"));   // before the pci scan
        HwTrial::ParseBoot(boot_cmdline);   // kurono.hwtrial, kurono.hw.<name>, test flag
        HotSwap::ParseBoot(boot_cmdline);
        FreezeRec::ParseBoot(boot_cmdline);   // kurono.freezerec / .freeze.restart / .freezetest
        KldSupervisor::BootInit(boot_cmdline);   // sup=0 must be known before default drivers
        if (boot_has_token(boot_cmdline, "kurono.cli.poweroff=1")) {
            boot_cli_poweroff = true;
        }
        // autologin: bypass lockscreen + first-boot wizard, land on desktop.
        if (boot_has_token(boot_cmdline, "kurono.autologin=1") || boot_has_token(boot_cmdline, "kurono.autologin")) {
            boot_autologin = true;
        }
        // kurono.autologin.always=1: log in as "user" even on a system the
        // setup made an account for (the old rule)
        if (boot_has_token(boot_cmdline, "kurono.autologin.always=1")) boot_autologin_always = true;
        if (boot_has_token(boot_cmdline, "kurono.media.seed=1")) boot_media_seed = true;
        // full-session serial capture only on request (4 mb instead of 256 kb).
        if (boot_has_token(boot_cmdline, "kurono.serlog=big")) SerialLogger::SetBigCapture(true);
        // kmemx a/b kill switch, parsed here with the other early flags. The multiboot cmdline string can
        // be reclaimed or clobbered by the allocator init, so a late boot_has_token on it silently fails.
        if (boot_has_token(boot_cmdline, "kurono.kmemx=0")) {
            boot_kmemx_off = true;
        }
        // off unless asked for
        if (boot_has_token(boot_cmdline, "kurono.kmemx=1") || boot_has_token(boot_cmdline, "kurono.kmxidle=1"))
            boot_kmemx_on = true;
        // kurono.kmxidle=0: keep the engine but turn off kinit's background
        // scan pass (a/b for the idle-compression path).
        if (boot_has_token(boot_cmdline, "kurono.kmxidle=0")) {
            boot_kmx_idle_off = true;
        }
        // the idle compressor scan is off by default; kurono.kmxidle=1 turns it back on. with
        // it on, threads found small integers where pointers belonged and segfaulted, and the
        // machine wrote to a not-present heap page. the cause inside KMemX is unknown.
        if (!boot_has_token(boot_cmdline, "kurono.kmxidle=1")) boot_kmx_idle_off = true;
        if (boot_has_token(boot_cmdline, "kurono.kmxactive=1")) {
            boot_kmx_active_on = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.kmxzero=1") || boot_has_token(boot_cmdline, "kurono.kmxzero")) {
            boot_kmx_zero = true;
        }
        // the autorun grace is short because longer waits are dead time on boot-to-paint.
        // kurono.fastrun=0 keeps the longer timings.
        if (boot_has_token(boot_cmdline, "kurono.fastrun=0")) {
            boot_fastrun = false;
        }
        // kurono.donate=1 enables slice donation from a user task to kernel procs. it is off by
        // default because it added another path without changing paint or stalls; the stall
        // fix is the trigger correction.
        if (boot_has_token(boot_cmdline, "kurono.donate=1")) {
            Scheduler::SetDonateEnabled(true);
        }
        // kurono.fpsbench=1: forced-render framerate benchmark (see
        // KernelProcesses::SetFpsBench). measures the pipeline, not the
        // damage gate.
        if (boot_has_token(boot_cmdline, "kurono.fpsbench=1")) {
            boot_fpsbench = 1;
        }
        if (boot_has_token(boot_cmdline, "kurono.fpsbench=2")) {
            boot_fpsbench = 2;
        }
        // =3: like =2 but every present transfers the whole screen, i.e. the
        // full-screen-content case the damage-aware path otherwise hides.
        if (boot_has_token(boot_cmdline, "kurono.fpsbench=3")) {
            boot_fpsbench = 3;
        }
        // async present is the DEFAULT (24% lower kernel scheduling latency,
        // see virtio_gpu.cpp). kurono.vgsync=1 restores the blocking one.
        if (boot_has_token(boot_cmdline, "kurono.vgsync=1")) {
            boot_vgsync = true;
        }
        // kurono.smpscale=N: run the cpu scaling probe at boot (N max threads, 1 = auto).
        {
            char v[8] = {0};
            if (boot_get_value(boot_cmdline, "kurono.smpscale", v, (int)sizeof(v))) {
                int n = 0;
                for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) n = n * 10 + (v[i] - '0');
                g_smpscale_threads = n > 0 ? n : 1;
            }
        }
        // kurono.irqlat=1: run the ring-3 wake-latency probe at boot.
        if (boot_has_token(boot_cmdline, "kurono.irqlat=1")) {
            boot_irqlat = true;
        }
        // kurono.pollrestart=N[.kind=pipe|eventfd|timerfd]: parked-poll cost probe.
        {
            char v[16] = {0};
            if (boot_get_value(boot_cmdline, "kurono.pollrestart", v, (int)sizeof(v))) {
                int n = 0;
                for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) n = n * 10 + (v[i] - '0');
                if (n > 0 && n < 600) g_pollrestart_secs = n;
                boot_pollrestart = true;
            }
            char k[16] = {0};
            if (boot_get_value(boot_cmdline, "kurono.pollrestart.kind", k, (int)sizeof(k))) {
                int j = 0;
                for (; k[j] && j < (int)sizeof(g_pollrestart_kind) - 1; j++) {
                    char ch = k[j];
                    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') break;
                    g_pollrestart_kind[j] = ch;
                }
                g_pollrestart_kind[j] = 0;
            }
        }
        // kurono.sysbench=N: per-syscall entry cost probe.
        {
            char v[16] = {0};
            if (boot_get_value(boot_cmdline, "kurono.sysbench", v, (int)sizeof(v))) {
                long n = 0;
                for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) n = n * 10 + (v[i] - '0');
                if (n > 0 && n < 100000000L) g_sysbench_n = n;
                boot_sysbench = true;
            }
        }
        // kurono.irqlat.busy=N [.secs=S] [.mode=M]: the contention reproducer.
        {
            char v[8] = {0};
            if (boot_get_value(boot_cmdline, "kurono.irqlat.busy", v, (int)sizeof(v))) {
                int n = 0;
                for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) n = n * 10 + (v[i] - '0');
                g_irqlat_busy = n;
                boot_irqlat = true;
            }
            if (boot_get_value(boot_cmdline, "kurono.irqlat.secs", v, (int)sizeof(v))) {
                int n = 0;
                for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) n = n * 10 + (v[i] - '0');
                if (n > 0) g_irqlat_secs = n;
            }
            if (boot_get_value(boot_cmdline, "kurono.irqlat.mode", v, (int)sizeof(v))) {
                int n = 0;
                for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) n = n * 10 + (v[i] - '0');
                g_irqlat_mode = n;
            }
        }
        // kurono.wakelat=1: permanent wake-to-run accounting (stage f0b).
        if (boot_has_token(boot_cmdline, "kurono.wakelat=1")) {
            Scheduler::SetWakeLat(true);
        }
        // kurono.vrblock=1: charge the real stint, including a block (default off).
        if (boot_has_token(boot_cmdline, "kurono.vrblock=1")) {
            Scheduler::SetVrBlock(true);
        }
        if (boot_has_token(boot_cmdline, "kurono.lockpark=0")) { extern bool g_lock_park; g_lock_park = false; }
        if (boot_has_token(boot_cmdline, "kurono.ptypark=0"))  { extern bool g_pty_park;  g_pty_park  = false; }
        // these two stay gated off
        if (boot_has_token(boot_cmdline, "kurono.jobpark=1"))  { extern bool g_job_park;  g_job_park  = true; }
        if (boot_has_token(boot_cmdline, "kurono.sigsus=1"))   { extern bool g_sigsus_park; g_sigsus_park = true; }
        if (boot_has_token(boot_cmdline, "kurono.pollsig=0"))  { extern bool g_poll_sig_pre; g_poll_sig_pre = false; }
        // kurono.claimage=1: the claim picker's ready_since override (default off).
        if (boot_has_token(boot_cmdline, "kurono.claimage=1")) {
            Scheduler::SetClaimAge(true);
        }
        // kurono.spawntest=1: run the posix_spawn static-elf64 repro at boot.
        if (boot_has_token(boot_cmdline, "kurono.spawntest=1")) {
            boot_spawntest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.ipctest=1")) boot_ipctest = true;
        if (boot_has_token(boot_cmdline, "kurono.pulsefuzz=1")) boot_pulsefuzz = true;
        if (boot_has_token(boot_cmdline, "kurono.wlfuzz=1")) boot_wlfuzz = true;
        if (boot_has_token(boot_cmdline, "kurono.dbusfuzz=1")) boot_dbusfuzz = true;
        if (boot_has_token(boot_cmdline, "kurono.limtest=1")) boot_limtest = true;
        if (boot_has_token(boot_cmdline, "kurono.dvtest=1")) boot_dvtest = true;
        if (boot_has_token(boot_cmdline, "kurono.lotest=1")) boot_lotest = true;
        if (boot_has_token(boot_cmdline, "kurono.nltest=1")) boot_nltest = true;
        boot_get_value(boot_cmdline, "kurono.mictest", g_mictest_mode, (int)sizeof(g_mictest_mode));
        boot_get_value(boot_cmdline, "kurono.ffproftest", g_ffproftest, (int)sizeof(g_ffproftest));
        g_privacytest = boot_has_token(boot_cmdline, "kurono.privacytest=1");
        if (boot_has_token(boot_cmdline, "kurono.lotest.net=1")) g_lotest_net = true;
        if (boot_has_token(boot_cmdline, "kurono.oomtest=1")) {   // one program eats all memory
            boot_opentest = true;
            g_opentest_secs[0] = 'o'; g_opentest_secs[1] = 'o'; g_opentest_secs[2] = 'm'; g_opentest_secs[3] = 0;
        }
        if (boot_get_value(boot_cmdline, "kurono.shmtest", g_shmtest_rounds, (int)sizeof(g_shmtest_rounds))) {
            if (g_shmtest_rounds[0] && g_shmtest_rounds[0] != '0') boot_shmtest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.proctest=1")) boot_proctest = true;
        if (boot_has_token(boot_cmdline, "kurono.proctest=wake")) { boot_proctest = true; g_proctest_arg = "wake"; }
        if (boot_has_token(boot_cmdline, "kurono.proctest=mic_app")) { boot_proctest = true; g_proctest_arg = "mic_app"; }
        if (boot_has_token(boot_cmdline, "kurono.proctest=mic_set")) { boot_proctest = true; g_proctest_arg = "mic_set"; }
        if (boot_has_token(boot_cmdline, "kurono.opentest=1")) {
            boot_opentest = true;
            boot_get_value(boot_cmdline, "kurono.opentest.secs", g_opentest_secs, (int)sizeof(g_opentest_secs));
        }
        if (boot_has_token(boot_cmdline, "kurono.kcasttest=1")) boot_kcasttest = true;
        if (boot_kcasttest) boot_get_value(boot_cmdline, "kurono.kcasttest.rounds", g_kcast_rounds, (int)sizeof(g_kcast_rounds));
        if (boot_kcasttest) boot_get_value(boot_cmdline, "kurono.kcasttest.mode", g_kcast_mode, (int)sizeof(g_kcast_mode));
        if (boot_kcasttest) boot_get_value(boot_cmdline, "kurono.kcasttest.frames", g_kcast_frames, (int)sizeof(g_kcast_frames));
        // kurono.fxeager=0: the old vector-state scheme (restore at the switch or
        // from the syscall stub's stack copy) instead of saving at every ring-3
        // entry and restoring at every return (proc/scheduler.cpp).
        if (boot_has_token(boot_cmdline, "kurono.fxeager=0")) g_sched_fx_eager = false;
        if (boot_has_token(boot_cmdline, "kurono.fpustress=1")) {
            boot_fpustress = true;
            boot_get_value(boot_cmdline, "kurono.fpustress.secs", g_fpustress_secs, (int)sizeof(g_fpustress_secs));
            boot_get_value(boot_cmdline, "kurono.fpustress.cfg", g_fpustress_cfg, (int)sizeof(g_fpustress_cfg));
        }
        if (boot_has_token(boot_cmdline, "kurono.wltxtest=1")) {
            boot_wltxtest = true;
            boot_get_value(boot_cmdline, "kurono.wltxtest.n", g_wltxtest_n, (int)sizeof(g_wltxtest_n));
        }
        if (boot_has_token(boot_cmdline, "kurono.statxtest=1")) {
            boot_statxtest = true;
            boot_get_value(boot_cmdline, "kurono.statxtest.secs", g_statxtest_secs, (int)sizeof(g_statxtest_secs));
        }
        // kurono.vmtest=1: headless hypervisor gate.
        if (boot_has_token(boot_cmdline, "kurono.vmtest=1")) {
            boot_vmtest = true;
        }
        // kurono.kld=1: run the KLD linux-driver container.
        if (boot_has_token(boot_cmdline, "kurono.kld=apitest")) {
            boot_kldapitest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.kld.yieldfair=1")) g_kldyieldfair = true;
        if (boot_has_token(boot_cmdline, "kurono.kld.disk=0")) g_kld_disk_off = true;
        {
            char vf[8] = { 0 };
            boot_get_value(boot_cmdline, "kurono.kld.vecfill", vf, (int)sizeof(vf));
            uint32_t n = 0;
            for (int i = 0; vf[i] >= '0' && vf[i] <= '9'; i++) n = n * 10 + (uint32_t)(vf[i] - '0');
            KldBroker::SetVecFill(n);   // rig only, 0 = off
        }
        if (boot_has_token(boot_cmdline, "kurono.kld.stats=1")) g_kldstats = true;
        KldBroker::SetStats(g_kldstats);
        if (boot_has_token(boot_cmdline, "kurono.kld=i2chid")) {
            boot_kldi2chid = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.kld.acpi.events=1")) {
            g_kld_acpi_events = true;
            KldAcpiEvents::SetEnabled(true);
            char rb[8] = { 0 };
            boot_get_value(boot_cmdline, "kurono.kld.acpi.run", rb, (int)sizeof(rb));
            if (rb[0]) for (int i = 0; i < 8; i++) g_kld_acpi_run[i] = rb[i];
        }
        if (boot_has_token(boot_cmdline, "kurono.swap.trace=1")) KSwap::SetTrace(true);
        if (boot_has_token(boot_cmdline, "kurono.kld.i2chid.serve=1")) KldAuto::SetI2chidServe(true);   // swap test rig
        if (boot_has_token(boot_cmdline, "kurono.kld.i2chid.serve=deaf")) KldAuto::SetI2chidServe(true, 1);
        if (boot_has_token(boot_cmdline, "kurono.kld.i2chid.serve=dead")) KldAuto::SetI2chidServe(true, 2);
        if (boot_has_token(boot_cmdline, "kurono.tp.starttest=job")) KldAuto::LosePadJob();
        if (boot_has_token(boot_cmdline, "kurono.kld.i2chid.hostile=1"))
            g_kld_i2chid_hostile = true;
        boot_get_value(boot_cmdline, "kurono.kld.family",
                       g_kld_family_override, (int)sizeof(g_kld_family_override));
        {
            char lp[8] = { 0 };
            boot_get_value(boot_cmdline, "kurono.kld.loop", lp, (int)sizeof(lp));
            int n = 0;
            for (int i = 0; lp[i] >= '0' && lp[i] <= '9'; i++) n = n * 10 + (lp[i] - '0');
            g_kld_loop = n > 100 ? 100 : n;   // test only, off by default
        }
        KldInput::SetVerbose(boot_has_token(boot_cmdline, "kurono.kld.inputlog=1"));
        if (boot_has_token(boot_cmdline, "kurono.kld.taptest=1")) boot_kldtaptest = true;
        if (boot_has_token(boot_cmdline, "kurono.tp.fingertest=1")) boot_fingertest = true;
        WifiAuto::BootInit(boot_cmdline);   // kurono.wiauto=<mode>
        if (boot_has_token(boot_cmdline, "kurono.wifi.recover=0")) WiFi::SetRecover(false);
        // kurono.kld.audio=1: a taken sound container's ALSA PCM becomes the
        // backend of Kurono's AudioServer (the audio mirror of the eth0 bridge).
        // off by default. parsed here, before AudioServer::Init probes backends,
        // so the "kld" backend registers only on a boot that asked for it.
        //
        if (boot_has_token(boot_cmdline, "kurono.kld.audio=1"))
            KldAudio::SetWanted(true);
        if (boot_has_token(boot_cmdline, "kurono.kld=iwlwifi")) {
            boot_kldiwlwifi = true;
            WiFi::SetKldOwned(true);
            if (boot_has_token(boot_cmdline, "kurono.kldwifi=scan")) g_kldwifi_scan = true;
            if (boot_has_token(boot_cmdline, "kurono.kldbench.tls=1"))
                g_kldbench_tls = true;
            if (boot_has_token(boot_cmdline, "kurono.kldwifi.band=2.4"))
                g_kldwifi_band24 = true;
            if (boot_has_token(boot_cmdline, "kurono.kldwifi.soak=1"))
                g_kldwifi_soak = true;
            if (boot_has_token(boot_cmdline, "kurono.kldwifi.reconnect=1"))
                g_kldwifi_reconnect = true;
            if (boot_has_token(boot_cmdline, "kurono.kldwifi=connect")) {
                g_kldwifi_connect = true;
                KldNet::SetWanted(true);   // wlan0 via the same KLD bridge as eth0
            } else if (!g_kldwifi_scan &&
                       !boot_has_token(boot_cmdline, "kurono.kld.net=0")) {
                // plain mode serves the wi-fi picker: wlan0 is the network
                // interface, the native wired driver stands down.
                KldNet::SetWanted(true);
            }
        }
        if (boot_has_token(boot_cmdline, "kurono.kld=1") ||
            boot_has_token(boot_cmdline, "kurono.kld=e1000e")) {
            boot_kld = true;
            if (boot_has_token(boot_cmdline, "kurono.kldbench.tls=1"))
                g_kldbench_tls = true;
            // eth0 is served by the container's linux driver unless
            // kurono.kld.net=0 keeps the native driver.
            if (!boot_has_token(boot_cmdline, "kurono.kld.net=0")) KldNet::SetWanted(true);
            if (boot_has_token(boot_cmdline, "kurono.kld.irqwake=0")) KldBroker::SetIrqWake(false);
        }
        // kurono.r3audio=1: the pulse server + mixing run in the ring-3 audiod;
        // the in-kernel PulseServer stays off. default off.
        for (const char* p = boot_cmdline; p && *p; p++) {
            const char* k = "kurono.printtest=";
            int i = 0;
            while (k[i] && p[i] == k[i]) i++;
            if (!k[i]) { PrintService::SetTest(p + i); break; }
        }
        if (boot_has_token(boot_cmdline, "kurono.print=0")) PrintService::SetEnabled(false);   // no printing
        if (boot_has_token(boot_cmdline, "kurono.r3audio=1")) {
            R3Audio::SetEnabled(true);
        }
        if (boot_has_token(boot_cmdline, "kurono.r3audiotest=1")) g_r3audiotest = true;
        if (boot_has_token(boot_cmdline, "kurono.kld.bench=1")) boot_kldbench = true;
        if (boot_has_token(boot_cmdline, "kurono.kldbench.tls=1")) g_kldbench_tls = true; // native TLS A0
        {
            const char* bp = boot_value(boot_cmdline, "kurono.kldbench.port=");
            if (bp && bp[0] >= '1' && bp[0] <= '9') {
                int v = 0;
                for (int i = 0; i < 5 && bp[i] >= '0' && bp[i] <= '9'; i++)
                    v = v * 10 + (bp[i] - '0');
                if (v > 0 && v < 65536) g_kldbench_port = v;
            }
        }
        // the model device must be known before the first pci scan.
        KldGpuAuto::BootInit(boot_cmdline);   // kurono.igpu.render=0
        if (boot_has_token(boot_cmdline, "kurono.kld.acpi=1")) boot_kldacpi = true;
        // iommu flags apply to every kld boot, and the native drivers' stand-down
        // below already asks whether containers can run at all.
        KldAuto::ParseIommuFlags(boot_cmdline);
        // kurono.kldtest=<family>: shorthand for auto + take=<the family's QEMU
        // device id> + the http check. BootInitTest builds the synthetic take
        // and runs the same stand-down BootInit does, before Network::Init.
        //
        if (!boot_safe) {
            boot_get_value(boot_cmdline, "kurono.kldtest", g_kldtest_family,
                           (int)sizeof(g_kldtest_family));
            if (g_kldtest_family[0]) {
                if (KldAuto::BootInitTest(g_kldtest_family)) {
                    boot_kldauto = true;
                    boot_kldtest = true;
                    // kurono.kld.replug=1: BootInitTest builds a synthetic
                    // cmdline (only take=), so this flag is parsed from the REAL
                    // one here. the disk self-test then watches the container
                    // exit and relaunch instead of killing it.
                    if (boot_has_token(boot_cmdline, "kurono.kld.replug=1"))
                        KldAuto::SetReplugTest(true);
                    // kurono.kld.hid=tablet: the usbxhci boot test drives the
                    // usb-tablet (absolute pointer) half. same reason it is
                    // parsed from the REAL cmdline.
                    if (boot_has_token(boot_cmdline, "kurono.kld.hid=tablet"))
                        KldAuto::SetInputTablet(true);
                } else {
                    SerialLogger::Log("[kldtest] unknown family '");
                    SerialLogger::Log(g_kldtest_family);
                    SerialLogger::Log("' (known: e1000e rtl8139 hwsim)\r\n");
                    g_kldtest_family[0] = 0;
                }
            }
        }
        // kurono.kld=auto: pick the container from the driver's own pci id table.
        // parsed here so the native nic drivers can stand down before
        // Network::Init runs.
        KldNvidia::BootParse(boot_cmdline, boot_safe);   // kurono.kld.nvidia=0|1
        KldNvidia::SetPowerHook(gpupower_for_kld);
        if ((boot_has_token(boot_cmdline, "kurono.kld=auto") || KldNvidia::Wanted()) && !boot_safe) {   // safe start: no kld
            boot_kldauto = true;
            KldAuto::BootInit(boot_cmdline);
        }
        // out of the box: a wi-fi card starts its container with no flag, every
        // other device stays native. kurono.kld.auto=0 turns it off.
        else if (!boot_kldauto && !boot_safe && !boot_has_token(boot_cmdline, "kurono.kld.auto=0") &&
                 KldAuto::BootInitDefault(boot_cmdline)) {
            boot_kldauto = true;
        }
        // kurono.kld.display=pattern|mirror|extend|primary: the display bridge.
        // off by default; BootInit leaves MODE_OFF without the flag.
        KldDisplay::BootInit(boot_cmdline);
        DriDev::BootInit(boot_cmdline);   // kurono.kld.dri=1
        GpuEnv::BootInit(boot_cmdline);   // kurono.gpu=0
        GfxPack::BootInit(boot_cmdline);  // kurono.gfxpci=
        GpuTest::BootInit(boot_cmdline);  // kurono.gltest=1
        // kurono.kld.msixcheck=1: kernel self check of the msi-x table rule.
        if (boot_has_token(boot_cmdline, "kurono.kld.msixcheck=1")) boot_kldmsixcheck = true;
        KldBt::ParseFlags(boot_cmdline);
        // kurono.wl.childalpha=1: per-pixel alpha for wayland child subsurfaces (libdecor)
        if (boot_has_token(boot_cmdline, "kurono.wl.childalpha=1")) WaylandServer::SetChildAlpha(true);
        if (boot_has_token(boot_cmdline, "kurono.wl.scdirect=1")) WaylandServer::SetScissorDirectBlit(true);
        if (boot_has_token(boot_cmdline, "kurono.wl.subdamage=0")) WaylandServer::SetSubsurfaceDamage(false);
        if (boot_has_token(boot_cmdline, "kurono.wallpaper.bench=1")) LiveWP::SetBench(true);
        if (boot_has_token(boot_cmdline, "kurono.wl.rate=1")) WaylandServer::SetRate(true);
        if (boot_has_token(boot_cmdline, "kurono.wl.commitdirty=0")) WaylandServer::SetCommitDirty(false);
        if (boot_has_token(boot_cmdline, "kurono.wl.locks=0")) WaylandServer::SetSendLocks(false);
        if (boot_has_token(boot_cmdline, "kurono.kbd.moment=0")) Keyboard::SetMomentOn(false);
        {
            char hv[8] = {0};   // test: route keys only N ms after the first one
            if (boot_get_value(boot_cmdline, "kurono.kbd.hold", hv, (int)sizeof(hv))) {
                uint32_t ms = 0;
                for (int i = 0; hv[i] >= '0' && hv[i] <= '9'; i++) ms = ms * 10 + (uint32_t)(hv[i] - '0');
                InputManager::SetTestHold(ms);
            }
        }
        if (boot_has_token(boot_cmdline, "kurono.wl.scenepass=0")) WaylandServer::SetScenePass(false);
        // kurono.wl.damageblit=1 clips the wayland surface blit once and uses SSE2 spans; it is
        // on by default, and kurono.wl.damageblit=0 turns it off.
        if (!boot_has_token(boot_cmdline, "kurono.wl.damageblit=0")) WaylandServer::SetDamageBlit(true);
        // kurono.wl.shadowreuse=1: grow-only size-classed surface shadows (b6, off by default)
        if (boot_has_token(boot_cmdline, "kurono.wl.shadowreuse=1")) WaylandServer::SetShadowReuse(true);
        if (boot_has_token(boot_cmdline, "kurono.wl.shadowstat=1")) WaylandServer::SetShadowStat(true);
        if (boot_has_token(boot_cmdline, "kurono.gfx.dirtymerge=0")) Graphics::SetDirtyMerge(false);   // old full-screen collapse
        if (boot_has_token(boot_cmdline, "kurono.flip.emptyskip=0")) Graphics::SetFlipEmptySkip(false);   // undamaged frames flip again
        if (boot_has_token(boot_cmdline, "kurono.gfx.selfcarry=0")) Graphics::SetScissorSelfCarry(false);
        if (boot_has_token(boot_cmdline, "kurono.wl.deco=0")) WaylandServer::SetDecoration(false);
        if (boot_has_token(boot_cmdline, "kurono.wl.fullsize=1")) WaylandServer::SetFullsize(true);
        if (boot_has_token(boot_cmdline, "kurono.wl.axislog=1")) WaylandServer::SetAxisLog(true);
        // wl shm pools are unpinned when their client goes, default on now: with it off
        // every app run left ~1.8 mb of memfd pinned for good (memcensus: 23 slots,
        // 41 mb after 24 app runs; 0 with it on). kurono.wl.poolfree=0 = old pinning.
        { bool pf = !boot_has_token(boot_cmdline, "kurono.wl.poolfree=0");
          WaylandServer::SetPoolFree(pf); LinuxSyscall::SetPoolFree(pf); }
        // kurono.vmatrace=1: L1 page-table growth trace (map origin + census).
        if (boot_has_token(boot_cmdline, "kurono.vmatrace=1")) {
            KernelVMM::SetVmTrace(true);
            LinuxSyscall::SetMapTrace(true);
        }
        // kurono.mmap.reuse=1: L2 freed-VA hole reuse for auto mmap.
        if (boot_has_token(boot_cmdline, "kurono.mmap.reuse=1")) LinuxSyscall::SetMmapReuse(true);
        // TEST-ONLY: cache the hole AND skip the munmap shootdown; T2 must fail.
        if (boot_has_token(boot_cmdline, "kurono.mmap.reuse.noflush=1")) {
            LinuxSyscall::SetMmapNoFlush(true);
            LinuxSyscall::SetMmapReuse(true);
        }
        // one bump pointer per address space (default on); =0 turns it off.
        if (boot_has_token(boot_cmdline, "kurono.mmap.groupbump=0")) LinuxSyscall::SetGroupBump(false);
        if (boot_has_token(boot_cmdline, "kurono.mmap.ctidbelt=0")) LinuxSyscall::SetCtidBelt(false);
        if (boot_has_token(boot_cmdline, "kurono.mmap.audit=1")) LinuxSyscall::SetMmapAudit(true);
        // TEST-ONLY: reuse without the clear_child_tid belt; T4 must fail.
        if (boot_has_token(boot_cmdline, "kurono.mmap.reuse.noctid=1")) {
            LinuxSyscall::SetMmapNoCtid(true);
            LinuxSyscall::SetMmapReuse(true);
        }
        if (boot_has_token(boot_cmdline, "kurono.kld.stats=1")) boot_kldstats = true;
        if (boot_has_token(boot_cmdline, "kurono.kld.nomsi=1")) KldBroker::SetNoMsi(true);
        if (boot_has_token(boot_cmdline, "kurono.kld.intxsweep=0")) KldBroker::SetIntxSweep(false);
        KldIoApic::SetAudit(boot_has_token(boot_cmdline, "kurono.kld.ioapic.audit=1"));
        if (boot_has_token(boot_cmdline, "kurono.kld.plat.nobarcheck=1")) KldBroker::SetPlatNoBarCheck(true);
        {
            char la[24] = { 0 };
            boot_get_value(boot_cmdline, "kurono.kld.line.allow", la, (int)sizeof(la));
            if (la[0]) KldBroker::SetLineAllow(la);
        }
        // kurono.kld.acpi.allow=...: a list of acpi registers that may be written. The kernel's allowlist
        // starts empty.
        {
            char acpi_allow[192];
            boot_get_value(boot_cmdline, "kurono.kld.acpi.allow",
                           acpi_allow, (int)sizeof(acpi_allow));
            if (acpi_allow[0]) KldBroker::SetAcpiAllow(acpi_allow);
        }
        // kurono.sctrace=1: log first use + first failure of every syscall
        if (boot_has_token(boot_cmdline, "kurono.sctrace=1")) {
            extern bool g_sctrace;
            g_sctrace = true;
        }
        // kurono.strace=NAME: a line for every system call of that program
        for (const char* sv = boot_cmdline; sv && *sv; sv++) {
            static const char k[] = "kurono.strace=";
            int i = 0;
            while (k[i] && sv[i] == k[i]) i++;
            if (k[i] || (sv != boot_cmdline && sv[-1] != ' ')) continue;
            extern char g_strace_name[16];
            for (int j = 0; j < 15 && sv[i + j] && sv[i + j] != ' '; j++) g_strace_name[j] = sv[i + j];
            break;
        }
        if (boot_has_token(boot_cmdline, "kurono.tmkill=1")) { extern bool g_tmkill_test; g_tmkill_test = true; }   // task manager kill rehearsal
        if (boot_has_token(boot_cmdline, "kurono.kbtest=1")) { extern bool g_kbtest; g_kbtest = true; }   // terminal [kbt] serial mirror for kbrun.sh
        if (boot_has_token(boot_cmdline, "kurono.ntp=0")) Sntp::g_enabled = false;   // no network time sync
        if (boot_has_token(boot_cmdline, "kurono.cowflush=0")) { extern bool g_cow_flush; g_cow_flush = false; }   // a cow copy is flushed on the writer's cpu only (old)
        if (boot_has_token(boot_cmdline, "kurono.wakerace=1")) { lsx::g_wake_race = true; }   // test only
        { extern int g_mm_flushtest; if (boot_has_token(boot_cmdline, "kurono.mmflush=broken")) g_mm_flushtest = 1; if (boot_has_token(boot_cmdline, "kurono.mmflush=slowswitch")) g_mm_flushtest = 2; if (boot_has_token(boot_cmdline, "kurono.mmflush=slowround")) g_mm_flushtest = 3; if (boot_has_token(boot_cmdline, "kurono.mmflush=slowfirst")) g_mm_flushtest = 4; extern bool g_pf_stale; if (boot_has_token(boot_cmdline, "kurono.pfstale=0")) g_pf_stale = false; }   // test only
        if (boot_has_token(boot_cmdline, "kurono.ftxdue=0")) { extern bool g_ftx_by_due; g_ftx_by_due = false; }
        if (boot_has_token(boot_cmdline, "kurono.runbits=lose")) { extern bool g_run_bits_lose; g_run_bits_lose = true; }   // test only
        if (boot_has_token(boot_cmdline, "kurono.runbits=slow")) { extern bool g_run_bits_slow; g_run_bits_slow = true; }   // test only
        if (boot_has_token(boot_cmdline, "kurono.runbits=0")) { extern bool g_run_bits; g_run_bits = false; }
        if (boot_has_token(boot_cmdline, "kurono.ptrun=0")) { extern bool g_pt_run; g_pt_run = false; }
        if (boot_has_token(boot_cmdline, "kurono.kfsdirect=0")) { extern bool g_kfs_direct; g_kfs_direct = false; }
        if (boot_has_token(boot_cmdline, "kurono.mmflush=all")) { extern bool g_mm_flushas; g_mm_flushas = false; }
        if (boot_has_token(boot_cmdline, "kurono.reapbusy=0")) { extern bool g_reap_busy; g_reap_busy = false; }
        if (boot_has_token(boot_cmdline, "kurono.killrace=1")) { extern bool g_kill_race; g_kill_race = true; }   // test only
        if (boot_has_token(boot_cmdline, "kurono.keepdead=0")) { extern bool g_keep_dead, g_dead_guard; g_keep_dead = false; g_dead_guard = false; }   // a killed thread may be marked runnable again, no net (old)
        if (boot_has_token(boot_cmdline, "kurono.keepdead=net")) { extern bool g_keep_dead; g_keep_dead = false; }
        if (boot_has_token(boot_cmdline, "kurono.exitfds=0")) { extern bool g_exit_fds; g_exit_fds = false; }   // epoll, eventfd, timerfd slots stay taken after a process death (old)
        if (boot_has_token(boot_cmdline, "kurono.nocloexec=1")) { extern bool g_nocloexec; g_nocloexec = true; }   // escape hatch: exec keeps every fd
        // kurono.connpark=0: the old ring-0 blocking-connect busy-wait (a/b arm).
        if (boot_has_token(boot_cmdline, "kurono.connpark=0")) { extern bool g_conn_park; g_conn_park = false; }
        if (boot_has_token(boot_cmdline, "kurono.ffnolocal=1")) { extern bool g_ff_nolocal; g_ff_nolocal = true; }   // skip FIREFOX.TAR on the partition
        if (boot_has_token(boot_cmdline, "kurono.mixramp=0")) { extern bool g_mix_ramps; g_mix_ramps = false; }
        if (boot_has_token(boot_cmdline, "kurono.volcurve=linear")) { extern bool g_mix_curve; g_mix_curve = false; }
        if (boot_has_token(boot_cmdline, "kurono.mixrs=0")) { extern bool g_mix_stateful_rs; g_mix_stateful_rs = false; }   // mixer: old per-chunk resampler
        if (boot_has_token(boot_cmdline, "kurono.pulsepace=0")) { extern bool g_pulse_pace_ring; g_pulse_pace_ring = false; }   // pulse: old consumed estimate
        if (boot_has_token(boot_cmdline, "kurono.pulse.trace=1")) { extern bool g_pulse_trace; g_pulse_trace = true; }   // pulse server: log every client command
        if (!boot_get_value(boot_cmdline, "kurono.pulseclient", g_pulseclient_mode, (int)sizeof(g_pulseclient_mode))) g_pulseclient_mode[0] = 0;
        if (boot_has_token(boot_cmdline, "kurono.pulse.drain=0")) { extern bool g_pulse_drain; g_pulse_drain = false; }
        if (boot_has_token(boot_cmdline, "kurono.pulse.prebuf=0")) { extern bool g_pulse_prebuf; g_pulse_prebuf = false; }
        for (const char* p = boot_cmdline; p && *p; p++) {
            static const char kPre[] = "kurono.audiotest.pacelate=";
            int k = 0;
            while (kPre[k] && p[k] == kPre[k]) k++;
            if (kPre[k]) continue;
            uint32_t v = 0;
            for (const char* q = p + k; *q >= '0' && *q <= '9'; q++) v = v * 10 + (uint32_t)(*q - '0');
            KernelProcesses::SetPaceLateTest(v);
            break;
        }
        if (boot_has_token(boot_cmdline, "kurono.pulse.prebuf=half")) { extern bool g_pulse_prebuf_full; g_pulse_prebuf_full = false; }
        if (boot_has_token(boot_cmdline, "kurono.pulse.trim=all")) { extern bool g_pulse_trim_asked; g_pulse_trim_asked = false; }
        if (boot_has_token(boot_cmdline, "kurono.pulse.trim=0")) { extern bool g_pulse_trim; g_pulse_trim = false; }
        if (boot_has_token(boot_cmdline, "kurono.pulse.lat=ring")) { extern bool g_pulse_lat_card; g_pulse_lat_card = false; }
        if (boot_has_token(boot_cmdline, "kurono.pulse.wrfree=0")) { extern bool g_pulse_wrfree; g_pulse_wrfree = false; }
        if (boot_has_token(boot_cmdline, "kurono.rt=0")) Scheduler::SetRealtime(false);
        if (boot_has_token(boot_cmdline, "kurono.pulse.recdue=0")) { extern bool g_pulse_rec_due; g_pulse_rec_due = false; }
        if (boot_has_token(boot_cmdline, "kurono.pulse.fastpace=0")) PulseServer::SetFastPace(false);
        if (boot_has_token(boot_cmdline, "kurono.hda.track=0")) { extern bool g_hda_track; g_hda_track = false; }
        if (boot_has_token(boot_cmdline, "kurono.audio.lowlat=0")) AudioServer::SetLowLatency(false);
        if (boot_has_token(boot_cmdline, "kurono.pulse.recpace=0")) { extern bool g_pulse_rec_exact; g_pulse_rec_exact = false; }
        if (boot_has_token(boot_cmdline, "kurono.pulse.mintl=0")) { extern uint32_t g_pulse_min_tlength_ms; g_pulse_min_tlength_ms = 0; }   // client's own buffer size
        if (boot_has_token(boot_cmdline, "kurono.pulse.v15=0")) { extern bool g_pulse_v15; g_pulse_v15 = false; }   // pulse server: old v12 replies
        if (boot_has_token(boot_cmdline, "kurono.ffrunowner=0")) { extern bool g_ff_run_owner; g_ff_run_owner = false; }   // firefox: runtime dir stays root-owned
        if (boot_has_token(boot_cmdline, "kurono.ask.keys=0")) { extern bool g_ask_grabs_keys; g_ask_grabs_keys = false; }
        if (boot_has_token(boot_cmdline, "kurono.mcloop=0")) { extern bool g_udp_mcloop; g_udp_mcloop = false; }
        if (boot_has_token(boot_cmdline, "kurono.mm.hintfall=0")) { lsx::g_mm_hintfall = false; }
        if (boot_has_token(boot_cmdline, "kurono.mm.hintdrag=1")) { lsx::g_mm_hintdrag = true; }
        if (boot_has_token(boot_cmdline, "kurono.mm.protnone=0")) { lsx::g_mm_protnone = false; }
        if (boot_has_token(boot_cmdline, "kurono.mm.fixedsplit=0")) { lsx::g_mm_fixedsplit = false; }
        { extern int g_ff_channel;   // the second firefox package
          if (boot_has_token(boot_cmdline, "kurono.firefox=next")) g_ff_channel = 1;
          if (boot_has_token(boot_cmdline, "kurono.firefox=esr")) g_ff_channel = 0; }
        if (boot_has_token(boot_cmdline, "kurono.ffreinstall=1")) { extern bool g_ff_reinstall; g_ff_reinstall = true; }
        if (boot_has_token(boot_cmdline, "kurono.ffunload=0")) { extern bool g_ff_unload_keep; g_ff_unload_keep = false; }   // firefox exit: the old tree drop
        if (boot_has_token(boot_cmdline, "kurono.fftarcheck=0")) { extern bool g_ff_tarcheck; g_ff_tarcheck = false; }   // use FIREFOX.TAR without walking it first
        if (boot_has_token(boot_cmdline, "kurono.fftarreaderr=1")) { static const char n83[11] = { 'F','F','N','E','X','T',' ',' ','T','A','R' }; DiskLog::SetReadErrorTest(n83, -1); }   // test: one failed read of FFNEXT.TAR
        if (boot_has_token(boot_cmdline, "kurono.ffautoreinstall=0")) { extern bool g_ff_auto_reinstall; g_ff_auto_reinstall = false; }   // firefox: never replace the saved install by itself   // firefox: reinstall over the saved install
        if (boot_has_token(boot_cmdline, "kurono.ffaudioipc=1")) { extern bool g_ff_audioipc; g_ff_audioipc = true; }   // firefox: content audio via the parent (audioipc)
        if (boot_has_token(boot_cmdline, "kurono.ffcodecs=0")) { extern bool g_ff_codecs; g_ff_codecs = false; }   // firefox without h.264 / aac
        if (boot_has_token(boot_cmdline, "kurono.ffinprocdec=0")) { extern bool g_ff_inproc_dec; g_ff_inproc_dec = false; }   // firefox: no in-process media decoders (the old cfg)
        if (boot_has_token(boot_cmdline, "kurono.asflush=0")) { extern bool g_as_flush; g_as_flush = false; }   // local tlb flush by process identity, the old test
        if (boot_has_token(boot_cmdline, "kurono.pfretry=0")) { extern bool g_pf_retry_window; g_pf_retry_window = false; }   // lifetime stale-tlb retry count
        {   // kurono.hz=N: fixed compositor refresh cap (60..360), overrides the
            // Settings > Display choice. software pacing only.
            char hv[12];
            if (boot_get_value(boot_cmdline, "kurono.hz", hv, sizeof(hv))) {
                uint32_t n = 0;
                for (int k = 0; hv[k] >= '0' && hv[k] <= '9' && k < 6; k++) n = n * 10 + (uint32_t)(hv[k] - '0');
                g_boot_hz = n;
            }
        }
        {   // kurono.panelhz=N: qemu/test override of the lit output's rate, so
            // the pacer ceiling and ladder can be exercised without a real
            // panel. no hardware is touched.
            char pv[12];
            if (boot_get_value(boot_cmdline, "kurono.panelhz", pv, sizeof(pv))) {
                uint32_t n = 0;
                for (int k = 0; pv[k] >= '0' && pv[k] <= '9' && k < 6; k++) n = n * 10 + (uint32_t)(pv[k] - '0');
                g_boot_panel_hz = n;
            }
            if (boot_get_value(boot_cmdline, "kurono.pacetest", pv, sizeof(pv))) {
                uint32_t n = 0;
                for (int k = 0; pv[k] >= '0' && pv[k] <= '9' && k < 5; k++) n = n * 10 + (uint32_t)(pv[k] - '0');
                boot_pacetest = n;
            }
        }
        {   // test rig: kurono.ffcrash=S and kurono.ffreopen=N
            char tv[12]; int n;
            if (boot_get_value(boot_cmdline, "kurono.ffcrash", tv, sizeof(tv))) {
                n = 0; for (int k = 0; tv[k] >= '0' && tv[k] <= '9'; k++) n = n * 10 + (tv[k] - '0');
                g_ffcrash_secs = (uint32_t)n;
            }
            if (boot_get_value(boot_cmdline, "kurono.usnap", tv, sizeof(tv))) {   // all-thread snapshots from the disklog worker
                extern volatile uint32_t g_usnap_secs;
                n = 0; for (int k = 0; tv[k] >= '0' && tv[k] <= '9'; k++) n = n * 10 + (tv[k] - '0');
                g_usnap_secs = (uint32_t)n;
            }
            if (boot_get_value(boot_cmdline, "kurono.ffsnap", tv, sizeof(tv))) {   // census snapshots
                extern volatile uint32_t g_ffsnap_secs;
                n = 0; for (int k = 0; tv[k] >= '0' && tv[k] <= '9'; k++) n = n * 10 + (tv[k] - '0');
                g_ffsnap_secs = (uint32_t)n;
            }
            if (boot_get_value(boot_cmdline, "kurono.ffreopen", tv, sizeof(tv))) {
                n = 0; for (int k = 0; tv[k] >= '0' && tv[k] <= '9'; k++) n = n * 10 + (tv[k] - '0');
                g_ffreopen_left = n;
            }
        }
        {   // kurono.ffmirror=a.b.c.d: firefox download origin override for test mirrors
            char fm[24];
            if (boot_get_value(boot_cmdline, "kurono.ffmirror", fm, sizeof(fm))) {
                uint32_t ip = 0, cur = 0; int parts = 0;
                for (int i = 0; ; i++) {
                    if (fm[i] >= '0' && fm[i] <= '9') cur = cur * 10 + (uint32_t)(fm[i] - '0');
                    else { ip = (ip << 8) | (cur & 255); parts++; cur = 0; if (!fm[i]) break; }
                }
                if (parts == 4) { extern uint32_t g_ff_origin_override; g_ff_origin_override = ip; }
            }
        }
        {   // kurono.kpkg.repo=a.b.c.d:port points kpkg at a plain http mirror (test rig), kurono.kpkg.key=<64 hex>
            // trusts one more ed25519 key for this boot, kurono.kpkg.killafter=N aborts the next install after
            // N chunks (resume test), kurono.kpkg.legacy=1 re-enables the old unsigned installer,
            // kurono.kpkgtest=NAME runs the repository self test
            char rv[40];
            if (boot_get_value(boot_cmdline, "kurono.kpkg.repo", rv, sizeof(rv))) KpkgRepo::SetMirrorText(rv);
            char kv[80];
            if (boot_get_value(boot_cmdline, "kurono.kpkg.key", kv, sizeof(kv))) KpkgRepo::AddTrustedKey(kv);
            char ka[8];
            if (boot_get_value(boot_cmdline, "kurono.kpkg.killafter", ka, sizeof(ka))) {
                int n = 0; for (int i = 0; ka[i] >= '0' && ka[i] <= '9'; i++) n = n * 10 + (ka[i] - '0');
                KpkgRepo::SetKillAfterChunks(n);
            }
            if (boot_has_token(boot_cmdline, "kurono.kpkg.legacy=1")) { extern bool g_kpkg_allow_legacy; g_kpkg_allow_legacy = true; }
            char kt[40];
            if (boot_get_value(boot_cmdline, "kurono.kpkgtest", kt, sizeof(kt))) KpkgRepo::BootTest(kt);
        }
        {   // kurono.store.mirror=http://10.0.2.2:PORT points the Store catalog at a test mirror (tools/store/test),
            // kurono.storetest=catalog|catreal runs the catalog self test
            char sm[128];
            if (boot_get_value(boot_cmdline, "kurono.store.mirror", sm, sizeof(sm))) StoreCatalog::SetMirror(sm);
            char sb[16];
            if (boot_get_value(boot_cmdline, "kurono.store.alpine", sb, sizeof(sb))) StoreCatalog::SetAlpineBranch(sb);
            char stn[24];
            if (boot_get_value(boot_cmdline, "kurono.storetest", stn, sizeof(stn))) StoreCatalog::BootTest(stn);
        }
        if (boot_has_token(boot_cmdline, "kurono.ffpin=1")) { extern bool g_ff_pin_force; g_ff_pin_force = true; }
        if (boot_has_token(boot_cmdline, "kurono.cc.noasfree=1")) { extern bool g_cc_noasfree; g_cc_noasfree = true; }
        if (boot_has_token(boot_cmdline, "kurono.cc.nokvfs=1")) { extern bool g_cc_nokvfs_destroy; g_cc_nokvfs_destroy = true; }
        if (boot_has_token(boot_cmdline, "kurono.cc.nopidfd=1")) { extern bool g_cc_nopidfd; g_cc_nopidfd = true; }
        if (boot_has_token(boot_cmdline, "kurono.sctrace.fail=1")) {   // failing-return trace
            extern bool g_sctrace_fail; g_sctrace_fail = true;
            extern uint64_t g_sctrace_after_ms; extern int g_sctrace_minpid;
            char mv[16];
            if (boot_get_value(boot_cmdline, "kurono.sctrace.ms", mv, sizeof(mv))) { uint64_t v = 0; for (int i = 0; mv[i] >= '0' && mv[i] <= '9'; i++) v = v * 10 + (mv[i] - '0'); g_sctrace_after_ms = v; }
            if (boot_get_value(boot_cmdline, "kurono.sctrace.pid", mv, sizeof(mv))) { int v = 0; for (int i = 0; mv[i] >= '0' && mv[i] <= '9'; i++) v = v * 10 + (mv[i] - '0'); g_sctrace_minpid = v; }
        }
        if (boot_has_token(boot_cmdline, "kurono.sctrace=2")) {
            extern bool g_sctrace, g_sctrace_all;
            g_sctrace = true; g_sctrace_all = true;
            extern int g_sctrace_minpid;
            char mp[16];
            if (boot_get_value(boot_cmdline, "kurono.sctrace.pid", mp, sizeof(mp))) {
                int v = 0; for (int i = 0; mp[i] >= '0' && mp[i] <= '9'; i++) v = v * 10 + (mp[i] - '0');
                g_sctrace_minpid = v;
            }
            extern uint64_t g_sctrace_after_ms;
            if (boot_get_value(boot_cmdline, "kurono.sctrace.ms", mp, sizeof(mp))) {
                uint64_t v = 0; for (int i = 0; mp[i] >= '0' && mp[i] <= '9'; i++) v = v * 10 + (uint64_t)(mp[i] - '0');
                g_sctrace_after_ms = v;
            }
        }
        // kurono.ksectest=1: the full policy + ksa self-tests, 10 s in.
        if (boot_has_token(boot_cmdline, "kurono.ksectest=1")) KSecurity::SetFullTest(true);
        // kurono.uatest=1: user-pointer validation regression gate.
        if (boot_has_token(boot_cmdline, "kurono.uatest=1")) {
            boot_uatest = true;
            KSecurity::SetFullTest(true);   // the policy + ksa self-tests run with it
        }
        // kurono.magtest=1: the magnifier self-test; =demo turns it on at 2.5x
        // for screenshots; kurono.mag.enable=1 forces it on for rigs.
        if (boot_has_token(boot_cmdline, "kurono.magtest=1")) boot_magtest = true;
        Magnifier::ConfigureBoot(boot_cmdline);
        // kurono.findtest=1: parallel getdents/stat/openat/readlink walk.
        if (boot_has_token(boot_cmdline, "kurono.findtest=1") || boot_has_token(boot_cmdline, "kurono.findtest")) {
            boot_findtest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.kentest=1")) {
            boot_kentest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.btkeytest=1")) {
            boot_btkeytest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.btauthtest=1")) {
            boot_btauthtest = true;
            g_btkeytest_auth = true;
        }
        // kurono.churn=1 / kurono.memcensus=1: leak census workload + reports.
        if (boot_has_token(boot_cmdline, "kurono.churn=1")) {
            boot_churn = true;
            boot_get_value(boot_cmdline, "kurono.churn.rounds", g_churn_rounds, (int)sizeof(g_churn_rounds));
        }
        if (boot_has_token(boot_cmdline, "kurono.vforkexectest=1")) boot_vforkexec = true;
        if (boot_has_token(boot_cmdline, "kurono.termrace=1")) boot_termrace = true;
        // kurono.echildtest=1: wait4/exit handshake + vfork publish-order stress.
        if (boot_has_token(boot_cmdline, "kurono.echildtest=1")) {
            boot_echildtest = true;
            boot_get_value(boot_cmdline, "kurono.echildtest.secs", g_echildtest_secs, (int)sizeof(g_echildtest_secs));
            boot_get_value(boot_cmdline, "kurono.echildtest.modes", g_echildtest_modes, (int)sizeof(g_echildtest_modes));
        }
        // kurono.ext4test=1: concurrent ext4 read/write stress on an attached ext4 volume.
        if (boot_has_token(boot_cmdline, "kurono.ext4test=1")) {
            boot_ext4test = true;
            boot_get_value(boot_cmdline, "kurono.ext4test.secs", g_ext4test_secs, (int)sizeof(g_ext4test_secs));
        }
        // kurono.ext4bench=1: throughput benchmark on the same attached volume.
        if (boot_has_token(boot_cmdline, "kurono.ext4bench=1")) boot_ext4bench = true;
        // kurono.ext4wintest=1: QEMU-only check of the append preallocation window.
        if (boot_has_token(boot_cmdline, "kurono.ext4wintest=1")) boot_ext4win = true;
        // kurono.fat32bench=1: the same workload through the FAT32 driver.
        if (boot_has_token(boot_cmdline, "kurono.fat32bench=1")) boot_fat32bench = true;
        // kurono.ext4mounttest=1: headless shell `mount -t ext4`/els/ecat/umount.
        if (boot_has_token(boot_cmdline, "kurono.ext4mounttest=1")) boot_ext4mounttest = true;
        {
            char mb[12] = {0};
            if (boot_get_value(boot_cmdline, "kurono.mmapchurn", mb, (int)sizeof(mb))) {
                int v = 0;
                for (int i = 0; mb[i] >= '0' && mb[i] <= '9'; i++) v = v * 10 + (mb[i] - '0');
                if (v >= 0) { g_mmapchurn_delay_s = v; boot_mmapchurn = true; }
            }
        }
        {
            char kb[12] = {0};
            if (boot_get_value(boot_cmdline, "kurono.kldperm", kb, (int)sizeof(kb))) {
                int v = 0;
                for (int i = 0; kb[i] >= '0' && kb[i] <= '9'; i++) v = v * 10 + (kb[i] - '0');
                if (v >= 0) { g_kldperm_delay_s = v; boot_kldperm = true; }
            }
        }
        if (boot_has_token(boot_cmdline, "kurono.elfreloadtest=1")) boot_elfreload = true;
        // kurono.r3apps=calculator (or 1 / all): kui apps run as ring-3 programs;
        // kurono.kui.open=<name>: the test harness opens that kui app once the desktop is up
        {
            char r3[96] = {0};
            if (boot_get_value(boot_cmdline, "kurono.r3apps", r3, (int)sizeof(r3))) KuiKernel::SetRing3Apps(r3);
            KuiKernel::SetVideoLegacy(boot_has_token(boot_cmdline, "kurono.vplay=0"));
            {   // ring-3 terminal and text flags, one bit each (kui/kui_flags.h)
                static const char* const off[] = { "kurono.term.stats=1", "kurono.term.keyframe=1", "kurono.term.drain=0",
                    "kurono.term.rows=0", "kurono.term.follow=0", "kurono.kui.textfast=0", "kurono.kui.bufage=0", "kurono.kui.poolkeep=0", "kurono.kui.feel=0", "kurono.kui.diff=0", "kurono.kui.reccheck=1" };
                uint32_t m = 0;
                for (unsigned i = 0; i < sizeof(off) / sizeof(off[0]); i++) if (boot_has_token(boot_cmdline, off[i])) m |= 1u << i;
                KuiKernel::SetRing3Flags(m);
            }
            char ko[128] = {0};
            if (boot_get_value(boot_cmdline, "kurono.kui.open", ko, (int)sizeof(ko))) KuiKernel::SetTestOpen(ko);
            // kurono.kuitest=store: the store toolkit test card (apps/kui_storetest.cpp), ring 3
            if (boot_has_token(boot_cmdline, "kurono.kuitest=store")) KuiKernel::SetTestOpen("kuitest");
        }
        // the installer app: kurono.installer=1 opens it once the desktop is up; kurono.installer.auto=1
        // drives its screens for a headless test. by default it opens the full-screen setup;
        // kurono.setup.classic=1 keeps the old kui window.
        {
            SetupScreen::SetClassic(boot_has_token(boot_cmdline, "kurono.setup.classic=1"));
            if (boot_has_token(boot_cmdline, "kurono.setup.mirror=0")) SetupScreen::SetMirror(0);
            else if (boot_has_token(boot_cmdline, "kurono.setup.mirror=scale")) SetupScreen::SetMirror(1);
            // kurono.setup.look=v1: the setup before the redesign; kurono.setup.account=0|test
            if (boot_has_token(boot_cmdline, "kurono.setup.look=v1")) SetupScreen::SetLookV1(true);
            if (boot_has_token(boot_cmdline, "kurono.setup.firstboot=0") || boot_has_token(boot_cmdline, "kurono.setup.account=0"))
                SetupScreen::SetAccountMode(0);
            else if (boot_has_token(boot_cmdline, "kurono.setup.firstboot=test") || boot_has_token(boot_cmdline, "kurono.setup.account=test"))
                SetupScreen::SetAccountMode(2);
            char sv[128] = {0};
            if (boot_get_value(boot_cmdline, "kurono.setup.video", sv, (int)sizeof(sv))) SetupScreen::SetVideoOverride(sv);
            // kurono.setup.hold=PAGE: with kurono.installer.auto=1, hold the driver
            // on that page so a headless run can look at it.
            char hp[32] = {0};
            if (boot_get_value(boot_cmdline, "kurono.setup.hold", hp, (int)sizeof(hp))) SetupScreen::SetHoldPage(hp);
        }
        if (boot_has_token(boot_cmdline, "kurono.installer=1")) {
            boot_setup_entry = true;
            InstallerService::SetSetupBoot(true);
            if (SetupScreen::Classic()) KuiKernel::SetTestOpen("installer");
            else SetupScreen::OpenAtBoot();
        }
        else if (boot_has_token(boot_cmdline, "kurono.livewelcome=1") && boot_has_token(boot_cmdline, "kurono.liveusb=1") && !boot_safe)
            SetupScreen::OpenLiveWelcome();   // the stick's first page, try or install
        if (boot_has_token(boot_cmdline, "kurono.setup.go=1")) SetupScreen::SkipWelcome();
        if (boot_has_token(boot_cmdline, "kurono.setup.live=1")) SetupScreen::SetBesideLive();
        if (boot_has_token(boot_cmdline, "kurono.installer.bg=0")) InstallerDisk::SetBackground(false);
        if (boot_has_token(boot_cmdline, "kurono.gptrepair=0")) {
            InstallerDisk::SetGptRepair(false);
            SerialLogger::Log("[gptrepair] turned off by kurono.gptrepair=0\r\n");
        }
        ForeignParts::SetNotifyRepair(!boot_setup_entry && !boot_recovery && !boot_cli);
        // the linux and driver downloads (system/linux_get.cpp): kurono.setup.download=0
        // is today's setup without them; kurono.lg.* point the job elsewhere (test rig);
        // kurono.setup.linux=alpine|debian|none picks for kurono.installer.auto=1;
        // kurono.lgtest=alpine|debian[+fw] runs one job at boot and boots the result
        {
            if (boot_has_token(boot_cmdline, "kurono.setup.download=0")) LinuxGet::SetEnabled(false);
            // kurono.setup.nettest=1|2: qemu has no wi-fi nic, so the install
            // half's network page could never be booted here.
            // 1 = synthetic BE200 + cable unplugged (the laptop case: the page
            // must open), 2 = synthetic BE200 + live cable (the page must NOT
            // open: the download already works). never on by default.
            char nt[8] = {0};
            if (boot_get_value(boot_cmdline, "kurono.setup.nettest", nt, (int)sizeof(nt)) && nt[0]) {
                WifiDev::SetSynthetic(true);
                if (nt[0] == '1') { E1000::SetLinkDownTest(true); SerialLogger::Log("[setup] nettest: synthetic radio, cable unplugged\r\n"); }
                else              SerialLogger::Log("[setup] nettest: synthetic radio, cable live\r\n");
            }
            static const char* const lgk[] = { "mirror", "debmirror", "fwbase", "ram", "fwtest" };
            for (unsigned i = 0; i < sizeof(lgk) / sizeof(lgk[0]); i++) {
                char key[32] = "kurono.lg."; int kn = 10;
                for (int j = 0; lgk[i][j] && kn < 31; j++) key[kn++] = lgk[i][j];
                key[kn] = 0;
                char v[160] = {0};
                if (boot_get_value(boot_cmdline, key, v, (int)sizeof(v))) LinuxGet::SetOption(lgk[i], v);
            }
            char sl[16] = {0};
            if (boot_get_value(boot_cmdline, "kurono.setup.linux", sl, (int)sizeof(sl))) SetupScreen::SetAutoLinux(sl);
            // kurono.setup.lxdisk=part[:GB] puts it on its own partition for the auto driver;
            // kurono.lxpart=0 takes the "Its own partition" choice away
            char sd[24] = {0};
            if (boot_get_value(boot_cmdline, "kurono.setup.lxdisk", sd, (int)sizeof(sd))) SetupScreen::SetAutoLinuxDisk(sd);
            if (boot_has_token(boot_cmdline, "kurono.setup.reinstall=1")) SetupScreen::SetAutoReinstall(true);
            if (boot_has_token(boot_cmdline, "kurono.setup.gptfix=1")) SetupScreen::SetAutoGptFix(true);
            if (boot_has_token(boot_cmdline, "kurono.disklog.staletest=1")) InstallerDisk::SetStaleTest(true);
            if (boot_has_token(boot_cmdline, "kurono.lxpart=0")) SetupScreen::SetLinuxPartAllowed(false);
            // test: act as a firmware that refuses the boot entry, to see the done page
            if (boot_has_token(boot_cmdline, "kurono.setup.nobootentry=1")) InstallerDisk::RefuseBootEntry();
            // kurono.setup.boot=shared|own preselects where the boot files go for the
            // auto driver; a person picks it on the layout page
            char sbt[12] = {0};
            if (boot_get_value(boot_cmdline, "kurono.setup.boot", sbt, (int)sizeof(sbt))) SetupScreen::SetAutoBoot(sbt);
            char lt[32] = {0};
            if (boot_get_value(boot_cmdline, "kurono.lgtest", lt, (int)sizeof(lt))) LinuxGet::BootTest(lt);
            {   // the store: kurono.storetest=native[:pkg], kurono.store.sandbox=0
                char stt[64] = {0};
                if (boot_get_value(boot_cmdline, "kurono.storetest", stt, (int)sizeof(stt))) StoreNative::SetBootTest(stt);
                if (boot_has_token(boot_cmdline, "kurono.store.sandbox=0")) AppSandbox::SetOverlay(false);
            }
            {
                char gt[64] = {0};
                if (boot_get_value(boot_cmdline, "kurono.gfxtest", gt, (int)sizeof(gt))) GfxPack::SetBootTest(gt);
            }
            // kurono.wififw.test=1: the ISO's carried Wi-Fi firmware set, checked
            // against the pinned size + sha256. recorded here, run
            // right after KVFS::Init() below: the check unpacks into KVFS.
            if (boot_has_token(boot_cmdline, "kurono.wififw.test=1")) boot_wififw_test = true;
            // kurono.kldfw.test=<driver name>: prove the KURONO store loader on
            // real bytes without a radio.
            boot_get_value(boot_cmdline, "kurono.kldfw.test", boot_kldfw_test, (int)sizeof(boot_kldfw_test));
            // kurono.backup=0 hides the backup feature; kurono.backuptest=STEP+STEP is the test rig
            // (system/kbackup_test.cpp)
            if (boot_has_token(boot_cmdline, "kurono.backup=0")) KBackup::SetEnabled(false);
            char bt[400] = {0};
            if (boot_get_value(boot_cmdline, "kurono.backuptest", bt, (int)sizeof(bt))) KBackup::BootTest(bt);
            // kurono.grubentry=1 shows "Add Kurono to the Linux boot menu" until the entry has been tested.
            // DEV/PART (or auto) is the test hook.
            char ge[64] = {0};
            if (boot_get_value(boot_cmdline, "kurono.grubentry", ge, (int)sizeof(ge))) {
                GrubEntry::SetEnabled(true);
                bool test = ge[0] == 'a' && ge[1] == 'u' && ge[2] == 't' && ge[3] == 'o' && !ge[4];
                for (int k = 0; ge[k] && !test; k++) if (ge[k] == '/') test = true;
                if (test) GrubEntry::BootTest(ge);
            }
        }
        if (boot_has_token(boot_cmdline, "kurono.setup.fullrate=1")) SetupScreen::SetFullRate(true);
        if (boot_has_token(boot_cmdline, "kurono.setup.kls=1")) SetupScreen::SetRenderKls(true);
        if (boot_has_token(boot_cmdline, "kurono.installer.auto=1")) {
            InstallerService::SetAuto(true);
            SetupScreen::SetAuto(true);
        }
        // kurono.taskmem=1: per-task kernel heap accounting, off by default
        if (boot_has_token(boot_cmdline, "kurono.taskmem=1")) {
            TaskMem::Request();
            if (boot_has_token(boot_cmdline, "kurono.taskmem.bench=1")) TaskMem::RequestBench();
            char ts[8] = {0};
            if (boot_get_value(boot_cmdline, "kurono.taskmem.log", ts, (int)sizeof(ts))) {
                uint32_t v = 0; for (int i = 0; ts[i] >= '0' && ts[i] <= '9'; i++) v = v * 10 + (uint32_t)(ts[i] - '0');
                boot_taskmem_log_s = v;
            }
        }
        if (boot_has_token(boot_cmdline, "kurono.memcensus=1")) {
            char cs[8] = {0};
            boot_census_s = 30;
            if (boot_get_value(boot_cmdline, "kurono.memcensus.s", cs, (int)sizeof(cs))) {
                uint32_t v = 0; for (int i = 0; cs[i] >= '0' && cs[i] <= '9'; i++) v = v * 10 + (uint32_t)(cs[i] - '0');
                if (v >= 1) boot_census_s = v;
            }
            char lm[8] = {0};   // kurono.memcensus.lowmb=N: one extra report below N mb free (0 = off)
            if (boot_get_value(boot_cmdline, "kurono.memcensus.lowmb", lm, (int)sizeof(lm))) {
                uint32_t v = 0; for (int i = 0; lm[i] >= '0' && lm[i] <= '9'; i++) v = v * 10 + (uint32_t)(lm[i] - '0');
                MemCensus::SetLowMemFloor(v);
            }
        }
        // kurono.memtest=1: ring-3 memory fill + verify gate.
        if (boot_has_token(boot_cmdline, "kurono.memtest=1")) {
            boot_memtest = true;
            boot_get_value(boot_cmdline, "kurono.memtest.pct", g_memtest_pct, (int)sizeof(g_memtest_pct));
        }
        // kurono.kmemalloc=1: KMemX over-RAM anonymous fill + verify gate.
        if (boot_has_token(boot_cmdline, "kurono.kmemalloc=1")) {
            boot_kmemalloc = true;
            boot_get_value(boot_cmdline, "kurono.kmemalloc.mb", g_kmemalloc_mb, (int)sizeof(g_kmemalloc_mb));
            boot_get_value(boot_cmdline, "kurono.kmemalloc.chunk", g_kmemalloc_chunk, (int)sizeof(g_kmemalloc_chunk));
            boot_get_value(boot_cmdline, "kurono.kmemalloc.settle", g_kmemalloc_settle, (int)sizeof(g_kmemalloc_settle));
        }
        // kurono.kshtest=1: /dev/kshell rescue-channel gate.
        if (boot_has_token(boot_cmdline, "kurono.kshtest=1")) {
            boot_kshtest = true;
        }
        // kurono.dsai=1: ai recovery client end-to-end gate.
        if (boot_has_token(boot_cmdline, "kurono.dsai=1")) {
            boot_dsai = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.rtest=1")) {
            boot_rtest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.mmlk.test=1")) lsx::g_mmlk_test = true;
        if (boot_has_token(boot_cmdline, "kurono.mmlk.guard=0")) lsx::g_mmlk_guard = false;
        if (boot_has_token(boot_cmdline, "kurono.mmlk.roots=1")) lsx::g_mmlk_roots = true;
        if (boot_has_token(boot_cmdline, "kurono.claude.release=1")) ClaudeHost::g_release = true;
        // kurono.claude=1 [kurono.claude.args="--version"] [kurono.claude.env="A=b C=d"]:
        // run the real claude code binary from the KURONO partition headless.
        {
            static char cl_args[512], cl_env[512];
            boot_get_value(boot_cmdline, "kurono.claude.args", cl_args, sizeof(cl_args));
            boot_get_value(boot_cmdline, "kurono.claude.env", cl_env, sizeof(cl_env));
            // the env also feeds the `claude` shell command when no variables are exported
            if (cl_args[0] || cl_env[0]) ClaudeHost::SetBootArgs(cl_args, cl_env);
            if (boot_has_token(boot_cmdline, "kurono.claude=1")) boot_claude = true;
            if (boot_has_token(boot_cmdline, "kurono.window.test=1")) ClaudeHost::SetWindowTest(true);
            {   // kurono.claude.par=N / .iter=K / .oc=1: several fixed images at once
                char pv[8] = {0}, iv[8] = {0};
                int pn = 1, in = 1;
                if (boot_get_value(boot_cmdline, "kurono.claude.par", pv, (int)sizeof(pv))) { pn = 0; for (char* c = pv; *c >= '0' && *c <= '9'; c++) pn = pn * 10 + (*c - '0'); }
                if (boot_get_value(boot_cmdline, "kurono.claude.iter", iv, (int)sizeof(iv))) { in = 0; for (char* c = iv; *c >= '0' && *c <= '9'; c++) in = in * 10 + (*c - '0'); }
                bool oc = boot_has_token(boot_cmdline, "kurono.claude.oc=1");
                if (pn > 1 || in > 1 || oc) ClaudeHost::SetParallelTest(pn, in, oc);
            }
        }
        if (boot_has_token(boot_cmdline, "kurono.audiotest=1")) {
            boot_audiotest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.uactest=1")) {
            boot_uactest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.usbtest=1")) {
            boot_usbtest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.usbtest2=1")) {
            boot_usbtest2 = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.usbmsdtest=1")) {
            boot_usbmsdtest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.audiotest=2")) {
            boot_audiotest2 = true;
        }
        // per-app mixer gate + demo, and the app-gain revert flag. (mixer)
        if (boot_has_token(boot_cmdline, "kurono.mixtest=1")) {
            boot_mixtest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.mixtest=demo")) {
            boot_mixdemo = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.appmix=0")) {
            AudioMixer::SetAppMixEnabled(false);
        }
        if (boot_has_token(boot_cmdline, "kurono.usbaudiotest=1")) {
            boot_usbaudiotest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.nettest=1")) {
            boot_nettest = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.netsoak=1")) {
            boot_netsoak = true;
        }
        // disk write guard, off by default: efi boots and all writers are safe without it.
        // kurono.diskguard=1 turns it on before storage and locks Settings on; =0 locks it off; with
        // neither, Settings decides.
        if (boot_has_token(boot_cmdline, "kurono.diskguard=1") && !boot_has_token(boot_cmdline, "kurono.diskguard=0")) {
            NVMe::SetGuardPolicy(1);
            NVMe::SetWriteGuard(true);
            SerialLogger::Log("[diskguard] ON (kurono.diskguard=1): disks are read-only outside the KURONO partition\r\n");
        } else if (boot_has_token(boot_cmdline, "kurono.diskguard=0")) {
            NVMe::SetGuardPolicy(0);
        }
        // kurono.foreignwrite=1: the other systems' partitions are not made
        // never-write (a power user's own dd to them).
        if (boot_has_token(boot_cmdline, "kurono.foreignwrite=1")) {
            ForeignParts::SetOff(true);
            SerialLogger::Log("[diskguard] kurono.foreignwrite=1: other systems' partitions are writable\r\n");
        }
        // kurono.bbtest=1: prebuilt third-party linux binary gate.
        if (boot_has_token(boot_cmdline, "kurono.bbtest=1")) {
            boot_bbtest = true;
        }
        // hard cpu pinning is on by default to avoid the migrating-thread wedge;
        // kurono.pincpu=0 allows migration for debugging.
        if (boot_has_token(boot_cmdline, "kurono.pincpu=0")) {
            boot_pincpu_off = true;
        }
        // kurono.fftrace=1 enables the firefox debug probes. they are off by default because
        // the uart busy-waits ~23.6 us per byte, so ~70 KB of output costs ~1.5 s of every boot.
        if (boot_has_token(boot_cmdline, "kurono.wltrace=1")) { extern volatile bool g_wltrace; g_wltrace = true; }
        // background linux vm: kurono.vmlog=1 mirrors the guest console into this
        // log, kurono.vmram=N is the default guest ram in mb
        if (boot_has_token(boot_cmdline, "kurono.vmlog=1")) VMHost::SetLogMirror(true);
        if (boot_has_token(boot_cmdline, "kurono.vmdebug=1")) VMHost::SetDebug(true);
        if (boot_has_token(boot_cmdline, "kurono.vaudio.trace=1")) VAudio::SetTrace(true);
        if (boot_has_token(boot_cmdline, "kurono.vaudio.lowlat=0")) VAudio::SetLowLat(false);
        if (boot_has_token(boot_cmdline, "kurono.vaudio.silclose=0")) VAudio::SetSilenceClose(false);
        if (boot_has_token(boot_cmdline, "kurono.vm.cpuidtest=1")) g_guest_cpuid_test = 1;
        if (boot_has_token(boot_cmdline, "kurono.vm.cpuidtest=2")) g_guest_cpuid_test = 2;
        if (boot_has_token(boot_cmdline, "kurono.vm.par=1")) VMHost::SetPar(true);   // parallel vcpus
        if (boot_has_token(boot_cmdline, "kurono.xrunsync=1")) GuestCtl::SetSyncXrun(true);   // the old blocking kguest channel
        {   // kurono.vm.smp=N: N vcpus for the alpine guest
            char sv[8];
            if (boot_get_value(boot_cmdline, "kurono.vm.smp", sv, (int)sizeof(sv))) { int n = 0; for (int i = 0; sv[i] >= '0' && sv[i] <= '9'; i++) n = n * 10 + (sv[i] - '0'); VMHost::SetSmp(n); }
        }
        {   // kurono.vmdisk=N: virtual guest disk size in gb, 0 = just the image
            char dv[8];
            if (boot_get_value(boot_cmdline, "kurono.vmdisk", dv, (int)sizeof(dv))) {
                int gb = 0; for (int i = 0; dv[i] >= '0' && dv[i] <= '9'; i++) gb = gb * 10 + (dv[i] - '0');
                VMHost::SetDiskGb(gb);
            }
        }
        if (boot_has_token(boot_cmdline, "kurono.vm.fixed=1")) VMHost::SetFixedMode(true);   // old fixed mode, for a/b
        {   // test: back lazy guest chunks with 4 kb pages (1 = all, 2 = odd chunks)
            char sv[8];
            if (boot_get_value(boot_cmdline, "kurono.vm.splitmem", sv, (int)sizeof(sv))) GuestMemoryManager::SetForceSplit(sv[0] - '0');
        }
        if (boot_has_token(boot_cmdline, "kurono.vmboot=1")) VMHost::SetForceAutostart(true);   // test rig
        {   // kurono.storetest=inst|vm|installed: the Store installed-list / guest install test
            char sv[16], pv[64];
            if (boot_get_value(boot_cmdline, "kurono.storetest", sv, (int)sizeof(sv))) {
                StoreVm::BootTest(sv);
                if (boot_get_value(boot_cmdline, "kurono.storetest.pkg", pv, (int)sizeof(pv))) StoreVm::SetTestPackage(pv);
            }
        }
        {   // my linux (virt/ownlinux.h): =0 off; .part= which install; .kernel= which kernel;
            // .writetest=1 the risky write-through mode for a test boot
            if (boot_has_token(boot_cmdline, "kurono.ownlinux=0")) OwnLinux::SetEnabled(false);
            if (boot_has_token(boot_cmdline, "kurono.ownlinux.writetest=1")) OwnLinux::SetWriteTest(true);
            char ov[64];
            if (boot_get_value(boot_cmdline, "kurono.ownlinux.part", ov, (int)sizeof(ov))) OwnLinux::SetPartOverride(ov);
            if (boot_get_value(boot_cmdline, "kurono.ownlinux.kernel", ov, (int)sizeof(ov))) OwnLinux::SetKernelOverride(ov);
        }
        {   // kurono.vmdistro=debian: this boot's guest distro, over settings
            char dv[16];
            if (boot_get_value(boot_cmdline, "kurono.vmdistro", dv, (int)sizeof(dv))) VMHost::SetDistroOverride(dv);
        }
        if (boot_has_token(boot_cmdline, "kurono.vm.autoswitch=0")) VMHost::SetAutoSwitch(false);
        if (boot_has_token(boot_cmdline, "kurono.vm.svm=1")) VMM::AllowSVM(true);   // unfinished amd-v guests
        if (boot_has_token(boot_cmdline, "kurono.vmdistro.sticky=1")) VMHost::SetDistroSticky(true);
        if (boot_has_token(boot_cmdline, "kurono.vm.stopwait=0")) VMHost::SetStopLegacy(true);
        {   // kurono.vmswitchtest=1|2: [vmswitch] start/switch/restart/stop run on both distros (2 powers off after)
            char sv[8];
            if (boot_get_value(boot_cmdline, "kurono.vmswitchtest", sv, (int)sizeof(sv))) VMHost::SetSwitchTest(sv[0] == '2' ? 2 : (sv[0] == '0' ? 0 : 1));
        }
        {
            static char tc[900];
            if (boot_get_value(boot_cmdline, "kurono.vmtest", tc, (int)sizeof(tc))) VMHost::SetTestCmds(tc);   // test rig
        }
        {
            char v[16];
            if (boot_get_value(boot_cmdline, "kurono.vmram", v, (int)sizeof(v))) {
                uint32_t mb = 0;
                for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) mb = mb * 10 + (uint32_t)(v[i] - '0');
                VMHost::SetDefaultRam(mb);
            }
        }
        if (boot_has_token(boot_cmdline, "kurono.fftrace=1")) {
            boot_fftrace = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.usocklog=1")) {
            boot_usocklog = true;
        }
        // lazy madvise and thread spread, for a/b runs.
        if (boot_has_token(boot_cmdline, "kurono.madvlazy=1")) {
            boot_madvlazy = true;
        }
        // latch the ffmpeg smoke-test flag early (see decl).
        if (boot_has_token(boot_cmdline, "kurono.ffmpeg.test=1") || boot_has_token(boot_cmdline, "kurono.ffmpeg.test")) {
            boot_ffmpeg_test = true;
        }
        // latch the dynamic-pie smoke-test flag (kurono.dyntest).
        if (boot_has_token(boot_cmdline, "kurono.dyntest=1") || boot_has_token(boot_cmdline, "kurono.dyntest")) {
            boot_dyntest_test = true;
        }
        // latch the logging self-check flag (kurono.logcheck).
        if (boot_has_token(boot_cmdline, "kurono.logcheck=1") || boot_has_token(boot_cmdline, "kurono.logcheck")) {
            boot_logcheck = true;
        }
        // latch the headless two-boot kfs persistence test flag (see decl).
        if (boot_has_token(boot_cmdline, "kurono.kfstest=1") || boot_has_token(boot_cmdline, "kurono.kfstest")) {
            boot_kfstest = true;
        }
        // latch the headless storage benchmark flag (see decl).
        if (boot_has_token(boot_cmdline, "kurono.kfsbench=1") || boot_has_token(boot_cmdline, "kurono.kfsbench")) {
            boot_kfsbench = true;
        }
        // latch the kcl self-test flag (see decl).
        if (boot_has_token(boot_cmdline, "kurono.kcltest=1") || boot_has_token(boot_cmdline, "kurono.kcltest")) {
            boot_kcl_test = true;
        }
        // latch the 802.11i wifi crypto self-test flag (see decl).
        if (boot_has_token(boot_cmdline, "kurono.wifitest=1") || boot_has_token(boot_cmdline, "kurono.wifitest")) {
            boot_wifi_test = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.platformtest=1")) boot_platform_test = true;
        if (boot_has_token(boot_cmdline, "kurono.panic.classic=1")) KernelPanic::SetClassicScreen(true);
        // skip panic reset methods to watch the fallbacks (qemu emulates all).
        HAL::SetPanicResetSkip((boot_has_token(boot_cmdline, "kurono.panic.noacpi=1") ? 1u : 0u) |
                               (boot_has_token(boot_cmdline, "kurono.panic.nocf9=1") ? 2u : 0u) |
                               (boot_has_token(boot_cmdline, "kurono.panic.nokbd=1") ? 4u : 0u));
        if (boot_has_token(boot_cmdline, "kurono.backlight=1")) Backlight::SetWritesAllowed(true);   // 4a
        if (boot_has_token(boot_cmdline, "kurono.sleep=idle")) ScreenPower::SetPauseApps(true);   // 4d
        if (boot_has_token(boot_cmdline, "kurono.sleep=s3")) PowerManager::SetFirmwareS3(true);   // system/suspend.h
        {   // the clock wakes it after n seconds, for tests
            char sw[12] = { 0 };
            uint32_t n = 0;
            if (boot_get_value(boot_cmdline, "kurono.s3.wake", sw, (int)sizeof(sw)))
                for (const char* q = sw; *q >= '0' && *q <= '9' && n < 86400; q++) n = n * 10 + (uint32_t)(*q - '0');
            if (n) Suspend::SetTestWake(n);
            Suspend::SetAcpiRunner(kldacpi_run);
        }
        if (boot_has_token(boot_cmdline, "kurono.idleoff=0")) ScreenPower::SetIdleAllowed(false);
        {
            char pt[200] = { 0 };
            if (boot_get_value(boot_cmdline, "kurono.powertest", pt, (int)sizeof(pt)) && pt[0]) {
                ScreenPower::SetTest(pt);
                boot_power_steps = true;
            }
        }
        // latch the kj self-test flag.
        if (boot_has_token(boot_cmdline, "kurono.kjtest=1") || boot_has_token(boot_cmdline, "kurono.kjtest")) {
            boot_kj_test = true;
        }
        // latch the kj-scripted animation demo flag.
        if (boot_has_token(boot_cmdline, "kurono.kjdemo=1") || boot_has_token(boot_cmdline, "kurono.kjdemo")) {
            boot_kj_demo = true;
        }
        // latch the kinit self-test gate + optional poweroff-after.
        if (boot_has_token(boot_cmdline, "kurono.kinit.test=1") || boot_has_token(boot_cmdline, "kurono.kinit.test")) {
            boot_kinit_test = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.kinit.poweroff=1") || boot_has_token(boot_cmdline, "kurono.kinit.poweroff")) {
            boot_kinit_poweroff = true;
        }
        // latch the kdf crash-recovery self-test gate + optional poweroff-after.
        if (boot_has_token(boot_cmdline, "kurono.kdf.test=1") || boot_has_token(boot_cmdline, "kurono.kdf.test")) {
            boot_kdf_test = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.kdf.poweroff=1") || boot_has_token(boot_cmdline, "kurono.kdf.poweroff")) {
            boot_kdf_poweroff = true;
        }
        // latch the linux syscall-abi self-test gate + optional poweroff-after.
        if (boot_has_token(boot_cmdline, "kurono.klstest=1") || boot_has_token(boot_cmdline, "kurono.klstest")) {
            boot_kls_test = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.klstest.poweroff=1") || boot_has_token(boot_cmdline, "kurono.klstest.poweroff")) {
            boot_kls_poweroff = true;
        }
        // latch the kmemx (memory compression) self-test gate + optional poweroff.
        if (boot_has_token(boot_cmdline, "kurono.kmemxtest=1") || boot_has_token(boot_cmdline, "kurono.kmemxtest")) {
            boot_kmemx_test = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.kmemx.poweroff=1") || boot_has_token(boot_cmdline, "kurono.kmemx.poweroff")) {
            boot_kmemx_poweroff = true;
        }
        // latch the SSE2 primitive self-test gate + optional poweroff-after.
        if (boot_has_token(boot_cmdline, "kurono.blittest=1") || boot_has_token(boot_cmdline, "kurono.blittest")) {
            boot_blit_test = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.blittest.poweroff=1") || boot_has_token(boot_cmdline, "kurono.blittest.poweroff")) {
            boot_blit_poweroff = true;
        }
        if (boot_has_token(boot_cmdline, "kurono.mouse.raw=1") || boot_has_token(boot_cmdline, "kurono.mouse.raw")) {
            boot_mouse_raw = true;
        }
        // setup/installer wizard gate (the "Kurono Setup" grub entry).
        if (boot_has_token(boot_cmdline, "kurono.setup=1") || boot_has_token(boot_cmdline, "kurono.setup")) {
            boot_setup = true;
        }
        // optional: open the setup wizard on a specific screen index. used for
        // headless screendump verification of individual screens.
        {
            char sv[8]; sv[0] = 0;
            if (boot_get_value(boot_cmdline, "kurono.setup.screen", sv, (int)sizeof(sv)) && sv[0]) {
                int v = 0; for (int i = 0; sv[i] >= '0' && sv[i] <= '9'; i++) v = v * 10 + (sv[i] - '0');
                boot_setup_screen = v;
                boot_setup = true;
            }
        }
        // ksa isolation self-test gate.
        if (boot_has_token(boot_cmdline, "kurono.ksa.test=1") || boot_has_token(boot_cmdline, "kurono.ksa.test")) {
            boot_ksa_test = true;
        }
        // interactive ksa prompt demo gate. bare token => credential variant;
        // kurono.ksa.prompt=nocred => approve/deny-only (no password field).
        {
            char pv[16]; pv[0] = 0;
            if (boot_get_value(boot_cmdline, "kurono.ksa.prompt", pv, (int)sizeof(pv))) {
                boot_ksa_prompt = true;
                if (pv[0] == 'n' || pv[0] == '0') boot_ksa_prompt_cred = false;  // nocred / 0
                else boot_ksa_prompt_cred = true;
            } else if (boot_has_token(boot_cmdline, "kurono.ksa.prompt")) {
                boot_ksa_prompt = true;
                boot_ksa_prompt_cred = true;
            }
        }
        // admin gate: enforcement is ON by default. kurono.ken.enforce=0 is
        // the safety switch that restores the old unrestricted behaviour.
        {
            char ev[16]; ev[0] = 0;
            if (boot_get_value(boot_cmdline, "kurono.ken.enforce", ev, (int)sizeof(ev))) {
                bool on = !(ev[0] == '0' && ev[1] == 0);
                AdminGate::SetEnforce(on);
                SerialLogger::Log(on ? "[admin] enforcement ON\r\n"
                                     : "[admin] enforcement OFF (kurono.ken.enforce=0)\r\n");
            }
        }
        // test/tuning: kurono.ksa.timeout=<seconds> shortens the modal timeout.
        {
            char tv[16]; tv[0] = 0;
            bool set = false;
            if (boot_get_value(boot_cmdline, "kurono.ksa.timeout", tv, (int)sizeof(tv))) {
                uint32_t secs = 0;
                for (int i = 0; tv[i] >= '0' && tv[i] <= '9'; i++) secs = secs * 10 + (uint32_t)(tv[i] - '0');
                if (secs) { KSA::SetPromptTimeoutMs(secs * 1000u); set = true; }
            }
            if (boot_dvtest && !set) KSA::SetPromptTimeoutMs(1000u);   // denied paths do not stall the test
        }
        // smp 3d: run user processes on the application processors (opt-in). set the
        // gate BEFORE StartAPs so each ap dispatches from the moment it comes up;
        // without the token the APs park (hlt) exactly as before.
        if (boot_has_token(boot_cmdline, "kurono.apsched=1") || boot_has_token(boot_cmdline, "kurono.apsched")) {
            SMP::SetApUserSched(true);
        }
        // smp thread dispatch: aps also resume ready sibling threads of a multi-threaded process. real
        // hardware boots default this on; kurono.apthreads=0 turns it off.
        if (boot_has_token(boot_cmdline, "kurono.apthreads=1") || boot_has_token(boot_cmdline, "kurono.apthreads") ||
            (boot_has_token(boot_cmdline, "efi") && !boot_has_token(boot_cmdline, "kurono.apthreads=0"))) {
            SMP::SetApThreadSched(true);
        }
        // firefox jit tier experiment gate: kurono.ffjit=1 (blinterp) or =2
        // (+baseline+native_regexp), 3 (+ion), 4 (+wasm). default 4 (see shell.cpp);
        // kurono.ffjit=0 = interpreter-only.
        {
            char jv[8]; jv[0] = 0;
            if (boot_get_value(boot_cmdline, "kurono.ffjit", jv, (int)sizeof(jv)) && jv[0]) {
                int lvl = jv[0] - '0';
                if (lvl >= 0 && lvl <= 4) KuronoShell::SetFirefoxJit(lvl);
            }
        }
        {   // kurono.ffbrake=N: put groups of the old slow firefox prefs back, see shell.cpp
            extern int g_ff_brake; char bv[8]; bv[0] = 0;
            if (boot_get_value(boot_cmdline, "kurono.ffbrake", bv, (int)sizeof(bv))) {
                int v = 0; for (int k = 0; bv[k] >= '0' && bv[k] <= '9'; k++) v = v * 10 + (bv[k] - '0');
                g_ff_brake = v;
            }
        }
        {   // kurono.ffhttplog=SUBSTR: firefox logs every http request whose url has SUBSTR
            extern char g_ff_httplog[48];
            boot_get_value(boot_cmdline, "kurono.ffhttplog", g_ff_httplog, (int)sizeof(g_ff_httplog));
            extern char g_ff_prefs[200];
            boot_get_value(boot_cmdline, "kurono.ffpref", g_ff_prefs, (int)sizeof(g_ff_prefs));   // lockPref experiments
            extern char g_ff_log[64];
            boot_get_value(boot_cmdline, "kurono.fflog", g_ff_log, (int)sizeof(g_ff_log));   // MOZ_LOG spec
        }
        { extern bool g_ff_e10s; g_ff_e10s = boot_has_token(boot_cmdline, "kurono.ffe10s=1"); }
        boot_get_value(boot_cmdline, "kurono.cli.run", boot_cli_run, (int)sizeof(boot_cli_run));
        // optional GUI autorun: open Terminal and queue a command. Used purely
        // for headless QEMU debug runs where we cannot type interactively.
        boot_get_value(boot_cmdline, "kurono.gui.run", boot_gui_run, (int)sizeof(boot_gui_run));
        // kurono.devtest=1: run the development self-test (bash, toolchain, guest
        // channel, screenshot, kos) once the desktop is up; KSELFTEST lines land
        // in the serial log through /dev/kmsg.
        if (!boot_gui_run[0] && boot_has_token(boot_cmdline, "kurono.devtest=1")) {
            const char* t = "busybox+sh+/system/bin/kurono-selftest";   // the kernel shell runs linux binaries through `busybox`
            int k = 0; while (t[k] && k < (int)sizeof(boot_gui_run) - 1) { boot_gui_run[k] = t[k]; k++; }
            boot_gui_run[k] = 0;
        }
        // kurono.gui.script=URL (test hook): fetch a shell script over http and run
        // it in the autorun terminal. gui.run cannot carry it: grub re-escapes
        // quotes and the kernel shell expands every $, so a multi-command line
        // never reached busybox intact. URL must not contain '+' or spaces.
        if (!boot_gui_run[0]) {
            char url[160]; url[0] = 0;
            if (boot_get_value(boot_cmdline, "kurono.gui.script", url, (int)sizeof(url)) && url[0]) {
                const char* parts[] = { "busybox+sh+-c+\"busybox+wget+-q+-O+/tmp/gui.sh+", url,
                                        "+&&+busybox+sh+/tmp/gui.sh\"", nullptr };
                int k = 0;
                for (int pi = 0; parts[pi]; pi++)
                    for (int ci = 0; parts[pi][ci] && k < (int)sizeof(boot_gui_run) - 1; ci++)
                        boot_gui_run[k++] = parts[pi][ci];
                boot_gui_run[k] = 0;
            }
        }
        {   // power test hook: kurono.power.test=restart|shutdown|sleep|cc-restart|
            // cc-shutdown|button|autosave, with kurono.power.test.delay=MS.
            char pt[48] = {0}, pd[16] = {0};
            if (boot_get_value(boot_cmdline, "kurono.power.test", pt, (int)sizeof(pt)) && pt[0]) {
                uint32_t delay = 15000;
                if (boot_get_value(boot_cmdline, "kurono.power.test.delay", pd, (int)sizeof(pd))) {
                    uint32_t v = 0;
                    for (int ci = 0; pd[ci] >= '0' && pd[ci] <= '9'; ci++) v = v * 10 + (uint32_t)(pd[ci] - '0');
                    if (v) delay = v;
                }
                PowerManager::SetTest(pt, delay);
            }
        }
        {   // test hook: extra terminal windows after the autorun one
            char gt[8] = {0};
            boot_get_value(boot_cmdline, "kurono.guiterms", gt, (int)sizeof(gt));
            extern int g_gui_extra_terms;
            g_gui_extra_terms = (gt[0] >= '0' && gt[0] <= '9') ? gt[0] - '0' : 0;
        }
        {   // test hook: kurono.ffafter=N launches firefox N s after the autorun
            // command, so a qemu run can have claude (or anything) going first,
            // like the laptop session where firefox never started.
            char fa[8] = {0};
            boot_get_value(boot_cmdline, "kurono.ffafter", fa, (int)sizeof(fa));
            extern uint32_t g_gui_ff_after_s;
            uint32_t v = 0;
            for (int i = 0; fa[i] >= '0' && fa[i] <= '9'; i++) v = v * 10 + (uint32_t)(fa[i] - '0');
            g_gui_ff_after_s = v;
        }
    }
    bool force_text_mode = boot_text_only || boot_console_realtime || boot_emergency || boot_cli;

    vga_puts("Multiboot OK\n");
    if (has_early_fb) { early_fb_puts("[OK] Multiboot\n", 0x00FF00); early_fb_flush(); }
    SerialLogger::Log("Multiboot OK\r\n");
    RuntimeLog::LogBoot("multiboot handshake complete");
    if (boot_cmdline) {
        SerialLogger::Log("Boot cmdline: ");
        log_cmdline_redacted(boot_cmdline);
        SerialLogger::Log("\r\n");
        // honour `quiet` token: silences COM1 spew (RuntimeLog still mirrors).
        if (stcontains(boot_cmdline, "quiet")) {
            SerialLogger::Log("Quiet boot requested - serial output suppressed.\r\n");
            SerialLogger::SetQuiet(true);
        }
    }
    if (boot_cli) {
        SerialLogger::Log("Boot mode: CLI SHELL\r\n");
        vga_puts("Mode: CLI SHELL\n", 0x0A);
    } else if (boot_text_only) {
        SerialLogger::Log("Boot mode: PURE TEXT (GRUB console path)\r\n");
        vga_puts("Mode: PURE TEXT\n", 0x0B);
    } else if (boot_emergency) {
        SerialLogger::Log("Boot mode: EMERGENCY RECOVERY\r\n");
        vga_puts("Mode: EMERGENCY RECOVERY\n", 0x0C);
    } else if (boot_console_realtime) {
        SerialLogger::Log("Boot mode: REALTIME CONSOLE\r\n");
        vga_puts("Mode: REALTIME CONSOLE\n", 0x0B);
    }

    // initialize core subsystems
    vga_puts("HAL init...\n");
    if (has_early_fb) { early_fb_puts("[..] HAL ", 0xFFFF00); early_fb_flush(); }
    SerialLogger::Log("[1] HAL::Init\r\n");
    HAL::Init();
    if (has_early_fb) { early_fb_puts("OK\n", 0x00FF00); early_fb_flush(); }

    // Enable CPU security features as soon as HAL is up: SMEP (bit 20),
    // SMAP (bit 21), UMIP (bit 11), OSXSAVE (bit 18) - gated by CPUID
    // capability bits to avoid #UD on older hardware.
    {
        // bound leaf 7 by the maximum basic leaf: an old part returns the
        // highest basic leaf's data for an out-of-range request, which could
        // report smep/umip bits this cpu does not have.
        uint32_t a = 0, b = 0, c = 0, d = 0;
        uint32_t ebx7 = 0, ecx7 = 0;
        __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
        if (a >= 7)
            __asm__ __volatile__("cpuid" : "=a"(a), "=b"(ebx7), "=c"(ecx7), "=d"(d) : "a"(7), "c"(0));
        uint64_t cr4;
        __asm__ __volatile__("mov %%cr4, %0" : "=r"(cr4));
        uint64_t set = 0;
        if (ebx7 & (1u << 7)) set |= (1ULL << 20);  // SMEP
        // SMAP is on by default now that user accesses go through UAccess or an AC window. a stray ring-0
        // touch of a user page outside those windows faults instead of reading or writing it.
        // kurono.smap=0 keeps it off.
        bool smap_supported = (ebx7 & (1u << 20)) != 0;   // CPUID.7.0:EBX.SMAP
        bool smap_on = smap_supported && !boot_has_token(boot_cmdline, "kurono.smap=0");
        if (smap_on) set |= (1ULL << 21);
        UAccess::SmapInit(smap_supported, smap_on);
        if (boot_has_token(boot_cmdline, "kurono.smapaudit=1")) UAccess::SetSmapAudit(true);
        SerialLogger::Log(smap_on ? "[smap] enabled (kurono.smap=0 disables)\r\n"
                                  : (smap_supported ? "[smap] off (kurono.smap=0)\r\n"
                                                    : "[smap] cpu has no smap\r\n"));
        if (ecx7 & (1u << 2)) set |= (1ULL << 11);  // UMIP
        { extern bool g_vfork_copyfix; if (boot_has_token(boot_cmdline, "kurono.vfcopyfix=0")) g_vfork_copyfix = false; }
        { extern bool g_vfdbg; if (boot_has_token(boot_cmdline, "kurono.vfdbg=1")) g_vfdbg = true; }
        { extern bool g_sig_exec_reset; if (boot_has_token(boot_cmdline, "kurono.sigexecreset=0")) g_sig_exec_reset = false; }
        { extern bool g_vfsig_own; if (boot_has_token(boot_cmdline, "kurono.vfsigown=0")) g_vfsig_own = false; }
        { extern bool g_kpanic_disk; if (boot_has_token(boot_cmdline, "kurono.kpanic=0")) g_kpanic_disk = false; }   // KPANIC.LOG off
        { extern bool g_fault_wait; if (boot_has_token(boot_cmdline, "kurono.faultwait=0")) g_fault_wait = false; }
        { extern bool g_wait_claim; if (boot_has_token(boot_cmdline, "kurono.waitclaim=0")) g_wait_claim = false; }
        { extern bool g_kvfs_trunc; if (boot_has_token(boot_cmdline, "kurono.kvfstrunc=0")) g_kvfs_trunc = false; }
        { extern bool g_unlink_open_keep; if (boot_has_token(boot_cmdline, "kurono.unlinkkeep=0")) g_unlink_open_keep = false; }
        { g_envwatch = boot_has_token(boot_cmdline, "kurono.envwatch=1"); }
        { g_pflooptest = boot_has_token(boot_cmdline, "kurono.pflooptest=1"); }   // [pfloop] self-test
        // cr0.wp is on for the bsp and every ap copies that policy in ap_entry. without it,
        // forked children's syscall copy-outs can write frames the parent still shares (the
        // laptop died in free() 50 ms after fork). kurono.wp=0 keeps each cpu's booted WP bit.
        { extern int g_wpcopy_test; if (boot_has_token(boot_cmdline, "kurono.wpcopy=nomem")) g_wpcopy_test = 1; if (boot_has_token(boot_cmdline, "kurono.wpcopy=nospare")) g_wpcopy_test = 2; }   // test only
        if (boot_has_token(boot_cmdline, "kurono.wpcopy=0")) { extern bool g_wp_copy; g_wp_copy = false; }
        SMP::CrPolicyBsp(!boot_has_token(boot_cmdline, "kurono.wp=0"), set);
        if (set) {
            cr4 |= set;
            __asm__ __volatile__("mov %0, %%cr4" : : "r"(cr4));
            SerialLogger::Log("[1.5] CR4 security bits enabled\r\n");
        }
    }

    vga_puts("Memory init...\n");
    if (has_early_fb) { early_fb_puts("[..] Memory ", 0xFFFF00); early_fb_flush(); }
    SerialLogger::Log("[2] MemoryManager::Init\r\n");
    MemoryManager::Init(mb_addr);
    // [ubchk] trace table from the pmm, so only once it exists.
    if (boot_has_token(boot_cmdline, "kurono.ubtrace=1")) UbTraceEnable();
    // warm os switch (kurono.ramwin / kurono.wdt / kurono.ws.*): set up the ram
    // mailbox in the first ramwin page now that the pmm reserved it. no-op on a
    // normal boot. the watchdog is armed and the heartbeat started later, once
    // the scheduler runs (see below).
    WarmSwitch::Init(boot_cmdline);
    // the boot stub built its page tables inside the low boot segment, which a
    // fixed-address image may shadow later. deep-copy the live kernel address
    // space into pmm frames now (outside the still-reserved image window) and
    // switch cr3, so every table the vmm walks afterwards lives in ordinary ram.
    // this must happen before smp and before the window is released.
    if (!boot_has_token(boot_cmdline, "kurono.root.keep=1")) KernelVMM::RelocateKernelRoot();
    Hyper::Start(boot_cmdline);   // the hypervisor slides under this cpu, see src/hyper/DESIGN.md
    MemCensus::Init();   // no-op unless kurono.memcensus=1 turned the pmm tags on
    TaskMem::Init();     // no-op unless kurono.taskmem=1
    if (has_early_fb) { early_fb_puts("OK\n", 0x00FF00); early_fb_flush(); }
    if (boot_has_token(boot_cmdline, "kurono.buddy.pool=1")) Buddy::SetPool(true);   // the old 8 mb pool
    // buddy and slab run side by side on top of the existing PMM. Buddy borrows ~256 MB contiguous
    // from the PMM and gives power-of-2 page allocations. Slab gives kmalloc and kfree, and named
    // caches for kernel structures. RuntimeLayout::Init() writes their /proc files once KVFS is up.
    SerialLogger::Log("[2a] Buddy::Init\r\n");
    Buddy::Init();
    SerialLogger::Log("[2b] Slab::Init\r\n");
    Slab::Init();
    // kmemx (memory compression): reserve the pool and metadata table while contiguous memory is
    // plentiful; enabling the engine and its worker is decided later. a never-compress list for dma,
    // framebuffer and ept is registered by the owning subsystems. kurono.kmemx=0 hard-disables it.
    if (boot_kmemx_off) {
        KMemX::ForceDisable();   // survives the later ApplyConfig
        SerialLogger::Log("[2c] KMemX DISABLED by cmdline (kurono.kmemx=0), nothing reserved\r\n");
    } else if (boot_kmemx_on) {
        SerialLogger::Log("[2c] KMemX::Init (kurono.kmemx=1)\r\n");
        KMemX::ForceEnable();
        KMemX::Init(20);
    } else {
        // kmemx is off by default and nothing is reserved for it. It loses a program's writes in two
        // ways nobody has closed: a page restored from the pool while its frame is still being written,
        // and a page freed because its table entry had moved. A boot measured with it on compressed
        // nothing. Settings > System or kurono.kmemx=1 turn it on.
        SerialLogger::Log("[2c] KMemX off, nothing reserved (kurono.kmemx=1 turns it on)\r\n");
    }
    if (boot_kmx_idle_off) {
        KMemX::SetIdleScan(false);
        SerialLogger::Log("[2c] KMemX idle scan OFF (kurono.kmxidle=0)\r\n");
    }
    if (boot_kmx_active_on) {
        KMemX::SetActiveScan(true);
        SerialLogger::Log("[2c] KMemX active-space scan ON (kurono.kmxactive=1)\r\n");
    }
    if (boot_kmx_zero) {
        KMemX::SetZeroOnly(true);
        SerialLogger::Log("[2c] KMemX zero-page-only scan ON (kurono.kmxzero=1)\r\n");
    }
    // the firefox debug probes are off by default. The uart busy-waits about 23.6 us per byte, so
    // their ~70 KB would cost about 1.5 s of every boot.
    if (boot_has_token(boot_cmdline, "kurono.lktrace=1")) {
        extern bool g_lktrace;   // linux_syscall.cpp
        g_lktrace = true;
    }
    if (boot_fftrace) {
        extern bool g_fftrace;   // linux_syscall.cpp
        g_fftrace = true;
        SerialLogger::Log("[2c] firefox debug probes ON (kurono.fftrace=1)\r\n");
    }
    if (boot_usocklog) {
        UnixSocket::SetVerboseLog(true);
        SerialLogger::Log("[2c] unix socket alloc/close log ON (kurono.usocklog=1)\r\n");
    }
    if (boot_pincpu_off) {
        Scheduler::SetPinCpu(false);
        SerialLogger::Log("[2c] cpu pinning DISABLED by cmdline (kurono.pincpu=0)\r\n");
    }
    if (boot_madvlazy) {
        extern bool g_madv_lazy;
        g_madv_lazy = true;
        SerialLogger::Log("[2c] madvlazy + thread-spread ENABLED (kurono.madvlazy=1)\r\n");
    }
    vga_puts("Scheduler init...\n");
    SerialLogger::Log("[3] Scheduler::Init\r\n");
    Scheduler::Init();
    SerialLogger::Log("[3a] HRTimer::Init\r\n");
    HRTimer::Init();
    vga_puts("VFS init...\n");
    SerialLogger::Log("[4] VFS::Init\r\n");
    VFS::Init();
    if (has_early_fb) { early_fb_puts("[OK] Scheduler + VFS\n", 0x00FF00); early_fb_flush(); }
    vga_puts("Running tests...\n");
    SerialLogger::Log("[5] TestSuite::Run\r\n");
    // run diagnostics (after core init, before display)
    TestSuite::Run();
    vga_puts("Tests passed\n", 0x0A);
    if (has_early_fb) { early_fb_puts("[OK] Tests PASSED\n", 0x00FF00); early_fb_flush(); }
    SerialLogger::Log("[6] Post-TestSuite\r\n");

    multiboot_info_t* mbi = (multiboot_info_t*)mb_addr;
    // kld: keep a copy of the firmware memory map so the acpi container can
    // never be handed usable ram.
    KldBroker::SnapshotMemoryMap(mbi);

    // 1000 Hz PIT: a fine tick is needed so SleepMs-based process wakeups
    // (input/cursor at ~8ms) are timely -> smooth 60fps. The ~2000 timer
    // VM-exits/sec this costs is ~0.4% cpu (negligible; the big VM-exit
    // sources - input double-poll, idle non-HLT, audio polling - are fixed
    // separately). The ms clock is TSC-based regardless of tick rate.
    Timer::Init(1000);
    TimeManager::SelectPIT(1000);
    TimeManager::Init();

    // calibrate the TSC right after the PIT, not late in boot: the boot splash and early delays call
    // WaitMs, and without a TSC WaitMs falls back to the polled PIT clock, which loses periods under
    // WHPX and VMware. CPUDetect calibrates via the PIT ch2 one-shot.
    CPUDetect::Init();

    // allocate the userspace vdso time page now that the tsc clock is calibrated;
    // OnTimerTick refreshes it each ms and ld-kurono maps it read-only into every
    // process so clock_gettime/gettimeofday are served in userspace (the boot-
    // speed fix - see kvdso.h).
    KernelVdso::Init();

    // enables the local apic and enumerates the cpus. No AP is started yet, so this is harmless on
    // the single-core path.
    SerialLogger::Log("[SMP] Init...\r\n");
    // kurono.acpi.early=1 keeps the rsdp the loader copied before ExitBootServices, instead of the
    // firmware's final post-EBS table set.
    BootAcpi::SetEarly(boot_has_token(boot_cmdline, "kurono.acpi.early=1"));
    {   // kurono.maxcpus=N: cap on online cpus (default 8 on efi boots)
        char mcv[16];
        if (boot_get_value(boot_cmdline, "kurono.maxcpus", mcv, sizeof(mcv))) {
            uint32_t mv = 0;
            for (int ci = 0; mcv[ci] >= '0' && mcv[ci] <= '9'; ci++) mv = mv * 10 + (uint32_t)(mcv[ci] - '0');
            SMP::SetMaxCpus(mv);
        }
    }
    // kurono.sched=2: It must come before SMP::Init and StartAPs. kurono.schedrel=0 keeps sched=2 but
    // restores the early on_cpu release, for a one-binary a/b of the stack hand-off.
    if (boot_has_token(boot_cmdline, "kurono.schedswitch=0")) LinuxSyscall::SetSwitchStrict(false);
    if (boot_has_token(boot_cmdline, "kurono.schedswitch=1")) LinuxSyscall::SetSwitchStrict(true);   // the stranding fix in the old mode
    if (boot_has_token(boot_cmdline, "kurono.irqkillself=0")) LinuxSyscall::SetIrqKillSelf(false);
    if (boot_has_token(boot_cmdline, "kurono.ptytrace=1")) LinuxSyscall::SetPtyTrace(true);
    if (boot_has_token(boot_cmdline, "kurono.termsh=1")) TerminalApp::SetShellMode(true);   // a real shell on every terminal pty
    if (boot_has_token(boot_cmdline, "kurono.pty=0")) LinuxSyscall::SetPtyLegacy(true);   // old single-session console, a/b
    if (boot_has_token(boot_cmdline, "kurono.kls=global")) LinuxSyscall::SetKlsGlobal(true);   // keep the old single syscall lock, both sched modes
    if (boot_has_token(boot_cmdline, "kurono.serdefer=0")) SerialLogger::SetDeferEnabled(false);   // kls stage 3: uart bytes on the wire under kls again
    if (boot_has_token(boot_cmdline, "kurono.freelater=512")) Scheduler::SetFreeLaterSmall(true);   // kls stage 3: the old reap ring
    if (boot_has_token(boot_cmdline, "kurono.forkskip=0")) KernelVMM::SetForkSkipEmpty(false);   // kls stage 3: fork copies empty page tables again
    if (boot_has_token(boot_cmdline, "kurono.kmxheapcache=0")) KMemX::SetHeapFreeCache(false);   // kls stage 3: kmemx walks the heap on every pressure check again
    if (boot_has_token(boot_cmdline, "kurono.powertrace=1")) Scheduler::SetPickTrace(true);
    // sched=2 is the default. Every core runs programs, and the desktop and the services have cores of
    // their own. kurono.sched=1 (or =0) boots the old scheduler: kernel procs and the programs'
    // leaders on cpu 0, threads pinned, 8 cpus on efi.
    bool sched_old = boot_has_token(boot_cmdline, "kurono.sched=1") ||
                     boot_has_token(boot_cmdline, "kurono.sched=0");
    if (sched_old) SerialLogger::Log("[sched] old scheduler (kurono.sched=1)\r\n");
    if (!sched_old) {
        Scheduler::SetSchedMode(2);
        // the aps run every user task in sched=2, so their dispatch loops must
        // claim (the old apthreads gate).
        SMP::SetApThreadSched(true);
        if (boot_has_token(boot_cmdline, "kurono.schedrel=0")) Scheduler::SetDeferredRelease(false);
        if (boot_has_token(boot_cmdline, "kurono.schedlaunch=0")) Scheduler::SetDetachedLaunch(false);
        if (boot_has_token(boot_cmdline, "kurono.schedcpus=0")) Scheduler::SetReportAllCpus(false);
        if (boot_has_token(boot_cmdline, "kurono.klsprof=1")) LinuxSyscall::SetKlsProf(true);   // per-syscall kls profile
        if (boot_has_token(boot_cmdline, "kurono.wrprefetch=0")) LinuxSyscall::SetWritePrefetch(false);   // write-path lazy materialize under kls
        if (boot_has_token(boot_cmdline, "kurono.heapreserve=0")) KernelHeap::SetReserve(false);   // background heap growth
        if (boot_has_token(boot_cmdline, "kurono.heap.counters=0")) KernelHeap::SetCounters(false);
        if (boot_has_token(boot_cmdline, "kurono.heap.lazyfree=0")) KernelHeap::SetLazyFree(false);
        if (boot_has_token(boot_cmdline, "kurono.heap.realloclock=1")) KernelHeap::SetReallocLocked(true);
        if (boot_has_token(boot_cmdline, "kurono.heap.verify=1")) KernelHeap::SetVerify(true);
        if (boot_has_token(boot_cmdline, "kurono.heap.lean=0")) KernelHeap::SetLean(false);   // old heap growth sizing
        if (boot_has_token(boot_cmdline, "kurono.heap.trim=0") ||
            boot_has_token(boot_cmdline, "kurono.heap.shrink=0")) KernelHeap::SetTrim(false);   // heap keeps every region for good
        { extern bool g_heap_direct; if (boot_has_token(boot_cmdline, "kurono.heapdirect=0")) g_heap_direct = false; }   // big blocks stay in the regions
        if (boot_has_token(boot_cmdline, "kurono.rdunlock=0")) LinuxSyscall::SetReadUnlock(false);   // lazy file reads with kls released
        if (boot_has_token(boot_cmdline, "kurono.memboot=1")) MemBoot::SetBootReport(true);   // boot memory report on serial
        if (boot_has_token(boot_cmdline, "kurono.mmapprefetch=0")) LinuxSyscall::SetMmapPrefetch(false);
        if (boot_has_token(boot_cmdline, "kurono.kfsrun=0")) KFS::SetRunReads(false);
        if (boot_has_token(boot_cmdline, "kurono.kfs.cow=0")) PersistStore::SetCowSave(false);
        if (boot_has_token(boot_cmdline, "kurono.save.inc=0")) PersistStore::SetIncSave(false);
        {
            char v[8] = {0};
            if (NVMe::IsQemu() && boot_get_value(boot_cmdline, "kurono.kfs.losetest", v, sizeof(v))) PersistStore::SetLoseTest(v[0] >= '0' && v[0] <= '9' ? v[0] - '0' : 0);
        }
        if (boot_has_token(boot_cmdline, "kurono.mmappfverify=1")) { KFS::SetRunVerify(true); LinuxSyscall::SetMmapPrefetchVerify(true); }   // test only
        if (boot_has_token(boot_cmdline, "kurono.schedpoll=0")) LinuxSyscall::SetPollLongWait(false);
        if (boot_has_token(boot_cmdline, "kurono.polltd=0")) LinuxSyscall::SetTimerfdPollWake(false);   // a/b revert
        if (boot_has_token(boot_cmdline, "kurono.pollinet=0")) LinuxSyscall::SetInetPollOut(false);   // a/b revert
        if (boot_has_token(boot_cmdline, "kurono.pollpty=0")) LinuxSyscall::SetPtyPollOut(false);   // a/b revert
        if (boot_has_token(boot_cmdline, "kurono.schedtrace=1")) LinuxSyscall::SetSchedTrace(true);
        if (boot_has_token(boot_cmdline, "kurono.audiosplit=0")) KernelProcesses::SetAudioKlsPump(true);   // the old single audio process
        if (boot_has_token(boot_cmdline, "kurono.usb.hotplugthread=0")) KernelProcesses::SetHotplugThread(false);
        if (boot_has_token(boot_cmdline, "kurono.usb.evring=64")) USB::SetEventRingTrbs(64);   // old event ring size
        if (boot_has_token(boot_cmdline, "kurono.theme.preload=0")) ThemeWall::SetPreload(false);
        if (boot_has_token(boot_cmdline, "kurono.shot.async=0")) Kos::SetShotAsync(false);
        if (boot_has_token(boot_cmdline, "kurono.livewp.lazyscan=0")) LiveWP::SetLazyScan(false);
        {   // usb audio flags
            char v[8] = {0};
            if (boot_get_value(boot_cmdline, "kurono.usbaudio.lead", v, (int)sizeof(v))) {
                int ms = 0;
                for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) ms = ms * 10 + (v[i] - '0');
                UsbAudio::SetLeadMs(ms);
            }
            char pv[8] = {0};
            if (boot_get_value(boot_cmdline, "kurono.usbaudio.periods", pv, (int)sizeof(pv))) UsbAudio::SetPeriods(pv[0] - '0');
            if (boot_has_token(boot_cmdline, "kurono.usbaudio.resync=old")) UsbAudio::SetOldResync();
            if (boot_has_token(boot_cmdline, "kurono.usbaudio.devvol=1")) UsbAudio::SetDeviceVolume(true);
            if (boot_has_token(boot_cmdline, "kurono.usbaudio.ctl=direct")) UsbAudio::SetDirectControl();
        }
        {   // test flags for the audio work
            char v[24] = {0};
            if (boot_get_value(boot_cmdline, "kurono.kls.holdtest", v, (int)sizeof(v))) {
                int lo = 0, hi = 0, i = 0;
                while (v[i] >= '0' && v[i] <= '9') lo = lo * 10 + (v[i++] - '0');
                if (v[i] == '-') for (i++; v[i] >= '0' && v[i] <= '9'; i++) hi = hi * 10 + (v[i] - '0');
                KernelProcesses::SetKlsHoldTest(lo, hi);
            }
            char t[8] = {0}, a[8] = {0};
            if (boot_get_value(boot_cmdline, "kurono.tonetest", t, (int)sizeof(t))) {
                int ahead = 0;
                if (boot_get_value(boot_cmdline, "kurono.tonetest.ahead", a, (int)sizeof(a)))
                    for (int i = 0; a[i] >= '0' && a[i] <= '9'; i++) ahead = ahead * 10 + (a[i] - '0');
                KernelProcesses::SetToneTest(t[0] - '0', ahead);
            }
        }
        if (boot_has_token(boot_cmdline, "kurono.inputkls=1")) KernelProcesses::SetInputKlsWhole(true);   // kls stage 3 a/b
        if (boot_has_token(boot_cmdline, "kurono.schedterm=0")) KernelProcesses::SetTermWorkers(false);   // lost in the 6-8 merge
        if (!boot_has_token(boot_cmdline, "kurono.kstackguard=0")) Scheduler::SetKstackGuard(true);
        SerialLogger::Log(boot_has_token(boot_cmdline, "kurono.schedrel=0")
            ? "[sched2] mode 2 on, deferred release OFF (a/b arm)\r\n"
            : "[sched2] mode 2 on: deferred on_cpu release, unpinned (kurono.sched=1 = old scheduler)\r\n");
    }
    // kurono.lockcheck=1: lockdep-lite on (lock order / blocking / mismatch checks,
    // [lockchk] lines). off by default; ranks were registered in Scheduler::Init.
    if (boot_has_token(boot_cmdline, "kurono.lockcheck=1")) {
        LockCheck::Enable(true);
        SerialLogger::Log("[lockchk] enabled\r\n");
    }
    if (boot_has_token(boot_cmdline, "kurono.termtest=1")) KernelProcesses::SetTermTest(true);   // test rig, lost in the 6-8 merge
    {   // kurono.appexit=SECS: test rig, close firefox + census afterwards
        char ae[8] = {0};
        if (boot_get_value(boot_cmdline, "kurono.appexit", ae, (int)sizeof(ae))) {
            int s = 0;
            for (int i = 0; ae[i] >= '0' && ae[i] <= '9'; i++) s = s * 10 + (ae[i] - '0');
            if (s > 0) KernelProcesses::SetAppExitTest((uint32_t)s);
        }
    }
    if (boot_has_token(boot_cmdline, "kurono.kstacktest=1")) KernelProcesses::SetKstackTest(true);   // test rig
    if (boot_has_token(boot_cmdline, "kurono.kstackguard=1")) Scheduler::SetKstackGuard(true);   // also outside sched=2
    if (boot_has_token(boot_cmdline, "kurono.kplat=1")) Scheduler::SetKprocLatProbe(true);   // kernel-proc latency probe
    if (boot_has_token(boot_cmdline, "kurono.madttest=1")) SMP::SelfTestMadt();
    if (boot_has_token(boot_cmdline, "kurono.x2apictest=1")) SMP::SetX2apicTest(1);
    if (boot_has_token(boot_cmdline, "kurono.x2apictest=2")) SMP::SetX2apicTest(2);
    // kurono.forcex2apic=1: qemu stand-in for the laptop's firmware-locked x2apic: the
    // bsp is forced into x2apic and treated as locked, the aps enable x2apic themselves.
    if (boot_has_token(boot_cmdline, "kurono.forcex2apic=1")) SMP::SetX2apicTest(2);
    Stress::EarlyInit(boot_cmdline);
    SMP::Init();
    SMP::EnableFastCpuIndex();   // sched=2 only: CpuIndex via tsc_aux
    // brings up the application processors with INIT-SIPI-SIPI. Each ap reaches ap_entry, marks itself
    // online and idles until the scheduler hands it work. A failed ap is not fatal, the bsp carries on.
    SMP::StartAPs();
    Hyper::Finish();
    if (boot_has_token(boot_cmdline, "kurono.hypertest=1")) Hyper::SelfTest();
    // bsp tick from its lapic timer once other cpus exist (see StartBspLapicTick).
    // kurono.bsptick=pit keeps the 8259 pit tick, =lapic forces it on one cpu.
    SMP::StartBspLapicTick(boot_has_token(boot_cmdline, "kurono.bsptick=pit") ? -1 :
                           boot_has_token(boot_cmdline, "kurono.bsptick=lapic") ? 1 : 0);
    // kurono.svccpu (sched=2, default on): the desktop, the media/network services
    // and the vm host get aps of their own. decided here, before any kernel proc
    // is spawned and before the boot animation can claim an ap. kurono.svccpu=0
    // keeps every kernel proc on cpu 0; kurono.svc.ui / .io / .vm=N move one by
    // hand (0 = keep it on cpu 0).
    {
        if (boot_has_token(boot_cmdline, "kurono.svccpu=0")) Scheduler::SetServiceCpus(false);
        auto svc_num = [&](const char* key) -> int {
            char v[8] = {0};
            if (!boot_get_value(boot_cmdline, key, v, (int)sizeof(v))) return -1;
            int n = 0, k = 0;
            for (; v[k] >= '0' && v[k] <= '9'; k++) n = n * 10 + (v[k] - '0');
            return k ? n : -1;
        };
        { int km = svc_num("kurono.kp.max"); if (km > 0) Scheduler::SetKernelProcMax(km); }
        VMHost::AutoSmp((int)SMP::OnlineCount());
        { int nv = VMHost::ParCpus(); if (nv > 1) Scheduler::SetVcpuCpus(nv - 1); }   // kurono.vm.par
        Scheduler::SetServiceCpuRequest(svc_num("kurono.svc.ui"), svc_num("kurono.svc.io"), svc_num("kurono.svc.vm"));
        Scheduler::PlanServiceCpus();
        Stress::Init(boot_cmdline);   // qemu only, off without its flags
        // the cpu that draws the desktop puts no log bytes on the serial port: the idle
        // cpus do. without a cpu of its own the desktop is on cpu 0: only during a frame.
        SerialLogger::SetDesktopHook([]() -> bool {
            const uint32_t ui = Scheduler::UiCpu(), me = SMP::CpuIndex();
            return ui ? me == ui : me == 0 && Graphics::InGuiFrame();
        }, boot_has_token(boot_cmdline, "kurono.gui.logwire=1"));
        if (boot_has_token(boot_cmdline, "kurono.sertest=panic")) KernelProcesses::SetSerTest(1);
        if (boot_has_token(boot_cmdline, "kurono.sertest=hang")) KernelProcesses::SetSerTest(2);
        if (boot_has_token(boot_cmdline, "kurono.sertest=alone")) KernelProcesses::SetSerTest(3);
        int cl = svc_num("kurono.cpuload");
        if (cl >= 0) KernelProcesses::SetCpuLoadSecs((uint32_t)cl);
    }
    FaultScreen::Parse(boot_cmdline);
    HotSwap::Reserve();
    FreezeRec::Init();   // freeze recorder: bsp pmu NMI arming + boot line

    // note: interrupts stay disabled. the kernel is fully polling-based
    // (pit counter read, keyboard/mouse i/o ports). this avoids whpx
    // compatibility issues with hardware interrupt delivery.

    SerialLogger::Log("Initializing display...\r\n");
    vga_puts("Display init...\n");
    // early storage + boot log. bare metal has no serial port, so the log has
    // to reach disk BEFORE the steps that tend to hang (display, gpu probe).
    // kdf/irp/kexec only need pmm+vmm. nvme init guards a real controller on
    // its own, then disklog finds the KURONO partition and goes EAGER: every
    // line is written as it is printed until the 1 s worker takes over.
    SerialLogger::Log("[KDF] Init...\r\n");
    KDF::Init();
    IRP::Init();
    KExec::Init();
    {
        bool nv = NVMe::Init();
        {   // kurono.logname=NAME: a test boot writes NAME.LOG instead of KURONO.LOG
            char ln[16];
            if (boot_get_value(boot_cmdline, "kurono.logname", ln, sizeof(ln))) DiskLog::SetLogName(ln);
            DiskLog::SetTrial(boot_slot, HotSwap::OnTrial());
        }
        // the KURONO partition is used whenever there is one, guard on or off.
        bool liveusb = boot_has_token(boot_cmdline, "kurono.liveusb=1") && !boot_has_token(boot_cmdline, "kurono.liveusb=0");
        if (liveusb) {
            DiskLog::SetLiveUsb(true);
            SerialLogger::Log("[disklog] live usb stick boot: bringing usb up before storage\r\n");
            USB::Init();
        }
        bool win = DiskLog::FindKuronoWindow();
        // every other system's partition on this disk becomes never-write before
        // anything else can write (drivers/foreign_parts.h); KURONO itself,
        // KURONO-LINUX and KRECOVERY stay writable.
        if (nv) { g_foreign_scanned = true; DiskLog::ProtectForeignPartitions(); }
        if (win && DiskLog::Init()) {
            DiskLog::SetEager(true);
            if (has_early_fb) { early_fb_puts("[OK] Boot log -> KURONO.LOG\n", 0x00FF00); early_fb_flush(); }
        } else if (nv && !win && !NVMe::WriteGuardOn() && !boot_has_token(boot_cmdline, "efi")) {
            // no KURONO partition on a qemu or bios boot is the normal raw-store test disk, not a failure. Do
            // not stop on the photo screen here: the wait burns minutes, because the scheduler ms clock has not
            // started ticking yet.
            SerialLogger::Log("[disklog] no KURONO partition: boot log stays serial-only\r\n");
        } else if (has_early_fb) {
            // say exactly which step failed, on screen, and HOLD it for 20 s:
            // there is no log to read and the lines otherwise scroll past
            // before anyone can photograph them.
            early_fb_puts("[!!] NO BOOT LOG: ", 0xFF4444);
            early_fb_puts(nv ? DiskLog::Status() : "nvme init failed", 0xFF4444);
            early_fb_puts("\n", 0);
            if (nv) {
                char num[24];
                early_fb_puts("     nvme: ", 0xFFFFFF);
                early_fb_puts(NVMe::GetInfo().model, 0xFFFFFF);
                early_fb_puts("\n     lba size ", 0xFFFFFF);
                int ln = 0; uint64_t v = NVMe::GetLBASize();
                char t[24]; int tk = 0; if (!v) t[tk++] = '0';
                while (v) { t[tk++] = (char)('0' + v % 10); v /= 10; }
                while (tk) num[ln++] = t[--tk];
                num[ln] = 0;
                early_fb_puts(num, 0xFFFFFF);
                early_fb_puts("  capacity lbas ", 0xFFFFFF);
                early_fb_puthex32((uint32_t)(NVMe::GetCapacityLBA() >> 32), 0xFFFFFF);
                early_fb_puthex32((uint32_t)NVMe::GetCapacityLBA(), 0xFFFFFF);
                early_fb_puts("\n", 0);
            }
            // the last log lines (the failing driver's own messages), since
            // they never reach a disk.
            early_fb_puts("     last log lines:\n", 0xFFFF00);
            {
                const char* cap = SerialLogger::CaptureData();
                uint32_t len = SerialLogger::CaptureLen();
                uint32_t pos = len; int lines = 0;
                while (pos > 0 && lines < 16) { pos--; if (cap[pos] == '\n') lines++; }
                if (pos < len && cap[pos] == '\n') pos++;
                char ln[104]; int n = 0;
                for (uint32_t i = pos; i < len; i++) {
                    char c = cap[i];
                    if (c == '\n') { ln[n] = 0; early_fb_puts("     ", 0); early_fb_puts(ln, 0xC0C0C0); early_fb_puts("\n", 0); n = 0; continue; }
                    if (c >= 0x20 && c < 0x7F && n < 100) ln[n++] = c;
                }
            }
            early_fb_puts("     (holding this screen for 20 seconds - take a photo)\n", 0xFFFF00);
            early_fb_flush();
            // the scheduler ms clock only advances once the timer irq runs, and this point is before
            // the scheduler starts with interrupts off, so NowMs never moves. use the tsc clock and
            // keep a hard cap.
            uint64_t t0 = Timer::GetRealMs64();
            for (uint64_t spin = 0; spin < 1000000000ull; spin++) {
                if (Timer::GetRealMs64() - t0 >= 20000) break;
                __asm__ __volatile__("pause");
            }
        }
    }
    if (has_early_fb) { early_fb_puts("[..] Display init...\n", 0xFFFF00); early_fb_flush(); }

    if (!force_text_mode) {
        SerialLogger::Log("[GpuProbe] Starting early GPU probe...\r\n");
        GpuProbe::ScanAll();
        GpuProbe::LogAll();
        if (has_early_fb) {
            const GpuProbeResult& gpr = GpuProbe::GetResult();
            early_fb_puts("[OK] GPUs found: ", 0x00FF00);
            char cnt = '0' + (char)(gpr.count < 10 ? gpr.count : 9);
            early_fb_putc(cnt, 0x00FF00);
            early_fb_puts("\n", 0);
            if (GpuProbe::IsOptimus()) {
                early_fb_puts("[!!] OPTIMUS detected\n", 0xFFFF00);
            } else if (GpuProbe::IsPowerXpress()) {
                early_fb_puts("[!!] PowerXpress detected\n", 0xFFFF00);
            }
            if (gpr.primary_idx >= 0) {
                early_fb_puts("Primary: ", 0xFFFFFF);
                early_fb_puts(gpr.gpus[gpr.primary_idx].desc, 0x00FF00);
                early_fb_puts("\n", 0);
            }
            early_fb_flush();
        }
    } else {
        SerialLogger::Log("Display: forced text mode from boot option\r\n");
        vga_puts("Display: forced text mode\n", 0x0E);
        if (has_early_fb) { early_fb_puts("[OK] Text mode (console)\n", 0x00FF00); early_fb_flush(); }
    }

    // stage 0 intel display probe: read-only dump of what the firmware lit,
    // as [igpu] lines in the serial log. one line and back when there is no
    // intel gpu. runs before any intel driver touches the device.
    IntelDisplayProbe::Run(nullptr, 0);
    // stage 1: dpcd + edid over dp aux on ports the firmware already powers
    // and owns, as [igpu-aux] lines. default on, kurono.igpu.aux=0 skips it.
    // without a usable intel display engine it logs one line.
    if (boot_has_token(boot_cmdline, "kurono.igpu.aux=0"))
        SerialLogger::Log("[igpu-aux] skipped (kurono.igpu.aux=0)\r\n");
    else {
        IntelDpAux::SetTcLegacyProbe(boot_has_token(boot_cmdline, "kurono.igpu.tclegacy=1"));   // fix 6
        // legacy type-c connect + modeset of its dp sink (default off)
        IntelDpAux::SetLegacyTc(boot_has_token(boot_cmdline, "kurono.igpu.legacytc=1"));
        IntelDpAux::Run(nullptr, 0);
    }
    // stage 2: light the external dp sink stage 1 found on a type-c port,
    // on pipe b. runs only with such a sink; kurono.igpu.modeset=0 or a
    // KUROMODE.OFF file in the KURONO partition root skips it. without an
    // intel engine it logs one line.
    IntelModeset::Boot(boot_has_token(boot_cmdline, "kurono.igpu.modeset=0"));

    bool has_display = false;

    // dump all multiboot framebuffer fields to serial for debugging
    SerialLogger::Log("  MB flags=0x");
    SerialLogger::LogHex(mbi->flags);
    SerialLogger::Log("\r\n");
    SerialLogger::Log("  fb_addr=0x");
    SerialLogger::LogHex((uint32_t)((mbi->framebuffer_addr >> 32) & 0xFFFFFFFF));
    SerialLogger::LogHex((uint32_t)(mbi->framebuffer_addr & 0xFFFFFFFF));
    SerialLogger::Log("\r\n");
    SerialLogger::Log("  fb_w=");
    SerialLogger::LogDec((int)mbi->framebuffer_width);
    SerialLogger::Log(" fb_h=");
    SerialLogger::LogDec((int)mbi->framebuffer_height);
    SerialLogger::Log(" bpp=");
    SerialLogger::LogDec((int)mbi->framebuffer_bpp);
    SerialLogger::Log(" type=");
    SerialLogger::LogDec((int)mbi->framebuffer_type);
    SerialLogger::Log(" pitch=");
    SerialLogger::LogDec((int)mbi->framebuffer_pitch);
    SerialLogger::Log("\r\n");

    // also dump vbe info if available (bit 11)
    if (mbi->flags & (1u << 11)) {
        SerialLogger::Log("  VBE: ctrl=0x");
        SerialLogger::LogHex(mbi->vbe_control_info);
        SerialLogger::Log(" mode_info=0x");
        SerialLogger::LogHex(mbi->vbe_mode_info);
        SerialLogger::Log(" mode=0x");
        SerialLogger::LogHex(mbi->vbe_mode);
        SerialLogger::Log("\r\n");
    }

    // 1. multiboot-provided framebuffer (grub on real hardware via efi gop)
    //    check bit 12 for framebuffer info. accept any type with valid dimensions.
    if (!force_text_mode && !has_display && (mbi->flags & (1u << 12)) && mbi->framebuffer_addr != 0
        && mbi->framebuffer_width > 0 && mbi->framebuffer_height > 0) {

        if (mbi->framebuffer_type == 2) {
            // type 2 = ega text mode framebuffer. don't use for graphics.
            SerialLogger::Log("Display: MB FB is text mode (type 2), skipping\r\n");
            vga_puts("Display: text mode FB (type 2)\n", 0x0E);
            if (has_early_fb) { early_fb_puts("[!!] FB type=2 (text mode)\n", 0xFF0000); early_fb_flush(); }
        } else {
            // type 0=indexed, 1=rgb, other=unknown but try anyway
            uintptr_t fb_phys = (uintptr_t)mbi->framebuffer_addr;
            KldNvidia::NoteBootFramebuffer(fb_phys);
            SerialLogger::Log("Display: Using MB FB at 0x");
            SerialLogger::LogHex((uint32_t)(fb_phys >> 32));
            SerialLogger::LogHex((uint32_t)(fb_phys & 0xFFFFFFFF));
            SerialLogger::Log("\r\n");

            // on hybrid gpu laptops (optimus/powerxpress), the multiboot fb
            // address might not point to the gpu that drives the display.
            // gpuprobe reads the intel igpu's dspsurf register to cross-check.
            uintptr_t validated_fb = GpuProbe::ValidateFramebuffer(
                fb_phys, mbi->framebuffer_width, mbi->framebuffer_height,
                mbi->framebuffer_pitch, mbi->framebuffer_bpp);

            // on an efi boot the gop address is the surface firmware scans out, so it is authoritative. the
            // probe's correction assumes an Intel igpu; on an optimus laptop with the panel on nvidia it
            // redirected draws into the igpu and froze the screen. log it, never apply it.
            if (validated_fb != fb_phys && boot_has_token(boot_cmdline, "efi")) {
                SerialLogger::Log("Display: GpuProbe FB correction IGNORED on efi boot (gop is authoritative)\r\n");
                if (has_early_fb) {
                    early_fb_puts("[!!] FB correction IGNORED (efi gop): ", 0xFFFF00);
                    early_fb_puthex32((uint32_t)(validated_fb >> 32), 0xFFFF00);
                    early_fb_puthex32((uint32_t)(validated_fb & 0xFFFFFFFF), 0xFFFF00);
                    early_fb_puts("\n", 0);
                    early_fb_flush();
                }
                validated_fb = fb_phys;
            }
            if (validated_fb != fb_phys) {
                SerialLogger::Log("Display: FB ADDRESS CORRECTED by GpuProbe!\r\n");
                SerialLogger::Log("Display:   Was: 0x");
                SerialLogger::LogHex((uint32_t)(fb_phys >> 32));
                SerialLogger::LogHex((uint32_t)(fb_phys & 0xFFFFFFFF));
                SerialLogger::Log("\r\n");
                SerialLogger::Log("Display:   Now: 0x");
                SerialLogger::LogHex((uint32_t)(validated_fb >> 32));
                SerialLogger::LogHex((uint32_t)(validated_fb & 0xFFFFFFFF));
                SerialLogger::Log("\r\n");
                fb_phys = validated_fb;

                if (has_early_fb) {
                    early_fb_puts("[!!] FB CORRECTED: ", 0xFFFF00);
                    early_fb_puthex32((uint32_t)(fb_phys >> 32), 0xFFFF00);
                    early_fb_puthex32((uint32_t)(fb_phys & 0xFFFFFFFF), 0xFFFF00);
                    early_fb_puts("\n", 0);
                    early_fb_flush();
                }
            }

            if (has_early_fb) {
                early_fb_puts("[OK] FB type=", 0x00FF00);
                early_fb_puthex32(mbi->framebuffer_type, 0x00FF00);
                early_fb_puts(" at ", 0x00FF00);
                early_fb_puthex32((uint32_t)(fb_phys >> 32), 0x00FF00);
                early_fb_puthex32((uint32_t)(fb_phys & 0xFFFFFFFF), 0x00FF00);
                early_fb_puts("\n", 0);
                early_fb_puts("[..] Graphics::Init (wc remap)\n", 0xFFFF00);
                early_fb_flush();
            }

            // init graphics first - this remaps fb pages to write-combining,
            // so the subsequent test fill doesn't need wbinvd.
            Graphics::Init(fb_phys, mbi->framebuffer_width,
                          mbi->framebuffer_height, mbi->framebuffer_pitch, mbi->framebuffer_bpp);
            has_display = true;

            if (has_early_fb) {
                early_fb_puts("[OK] Graphics::Init  WC=", 0x00FF00);
                early_fb_puts(Graphics::IsFramebufferWC() ? "YES" : "NO", 
                    Graphics::IsFramebufferWC() ? 0x00FF00 : 0xFF4444);
                early_fb_puts("\n", 0);
                early_fb_flush();
            }

            // immediate visual test: fill entire screen dark blue using
            // non-temporal stores to guarantee pixels reach gpu vram.
            // this replaces the old byte-by-byte loop that could be cached.
            uint8_t* fb = (uint8_t*)fb_phys;
            uint32_t fb_total = mbi->framebuffer_pitch * mbi->framebuffer_height;
            // fill a scanline with dark blue, then nt-copy each row.
            if (boot_debug)   // kurono.bootdebug=1 only
            {
                uint32_t bytes_pp = mbi->framebuffer_bpp / 8;
                uint32_t row_bytes = mbi->framebuffer_width * bytes_pp;
                // use a stack buffer for one scanline (max ~8kb for 1920x4)
                uint8_t scanline[8192];
                uint32_t fill_w = mbi->framebuffer_width;
                if (row_bytes > sizeof(scanline)) fill_w = sizeof(scanline) / bytes_pp;
                row_bytes = fill_w * bytes_pp;
                for (uint32_t x = 0; x < fill_w; x++) {
                    uint8_t* p = scanline + x * bytes_pp;
                    if (bytes_pp == 4) { p[0]=0x80; p[1]=0x00; p[2]=0x00; p[3]=0xFF; } // dark blue bgra
                    else if (bytes_pp == 3) { p[0]=0x80; p[1]=0x00; p[2]=0x00; }
                }
                // use nt copy to blit each scanline to the fb
                for (uint32_t y = 0; y < mbi->framebuffer_height; y++) {
                    // use inline nt stores for each row
                    uint8_t* dst = fb + y * mbi->framebuffer_pitch;
                    uint8_t* src = scanline;
                    uint32_t sz = row_bytes;
                    // 16-byte aligned nt copy
                    while (sz >= 16 && ((uintptr_t)dst & 15)) { *dst++ = *src++; sz--; }
                    while (sz >= 16) {
                        __asm__ __volatile__(
                            "movdqu (%0), %%xmm0; movntdq %%xmm0, (%1);"
                            :: "r"(src), "r"(dst) : "xmm0", "memory"
                        );
                        dst += 16; src += 16; sz -= 16;
                    }
                    while (sz > 0) { *dst++ = *src++; sz--; }
                }
                __asm__ __volatile__("sfence" ::: "memory");
            }
            (void)fb_total;

            if (has_early_fb) {
                // redraw text on the blue screen so user sees progress
                early_fb_init_text(fb_phys, mbi->framebuffer_pitch,
                    mbi->framebuffer_width, mbi->framebuffer_height, mbi->framebuffer_bpp);
                early_fb_puts("Kurono OS - Display OK\n", 0x00FF00);
                early_fb_puts("WC remap: ", 0xFFFFFF);
                early_fb_puts(Graphics::IsFramebufferWC() ? "SUCCESS" : "FAILED", 
                    Graphics::IsFramebufferWC() ? 0x00FF00 : 0xFF4444);
                early_fb_puts("\n", 0);
                early_fb_puts("Loading desktop...\n", 0xFFFF00);
                early_fb_flush();
            }

            SerialLogger::Log("Display: Multiboot framebuffer OK\r\n");
        }
    }

    // 2. vbe mode info fallback: if bit 11 is set (vbe info available) but
    //    bit 12 is not set, try reading vbe mode info structure directly
    if (!force_text_mode && !has_display && (mbi->flags & (1u << 11)) && mbi->vbe_mode_info != 0) {
        vbe_mode_info_t* vmi = (vbe_mode_info_t*)(uintptr_t)mbi->vbe_mode_info;
        if (vmi->physbase != 0 && vmi->Xres > 0 && vmi->Yres > 0 && vmi->bpp >= 15) {
            uint32_t pitch = vmi->pitch ? vmi->pitch : (vmi->Xres * (vmi->bpp / 8));
            Graphics::Init((uintptr_t)vmi->physbase, vmi->Xres, vmi->Yres, pitch, vmi->bpp);
            has_display = true;
            SerialLogger::Log("Display: VBE mode info fallback OK\r\n");
        }
    }

    // 3. bga (qemu/bochs only - not present on real hardware)
    //    try 24bpp first (bochs rfb safe), then 32bpp (qemu preferred)
    if (!force_text_mode && !has_display) {
        bool bga_ok = false;
        // check if bga hardware exists before attempting mode set
        if (BGA::IsAvailable()) {
            SerialLogger::Log("Display: BGA detected, trying modes...\r\n");
            if (BGA::Init(1024, 768, 32)) {
                bga_ok = true;
            }
            if (!bga_ok && BGA::Init(1024, 768, 24)) {
                bga_ok = true;
            }
            if (bga_ok) {
                Graphics::Init(BGA_FRAMEBUFFER_ADDR, BGA::width, BGA::height, BGA::pitch, (uint8_t)BGA::bpp);
                has_display = true;
                SerialLogger::Log("Display: BGA ");
                SerialLogger::LogDec(BGA::width);
                SerialLogger::Log("x");
                SerialLogger::LogDec(BGA::height);
                SerialLogger::Log("x");
                SerialLogger::LogDec(BGA::bpp);
                SerialLogger::Log(" OK\r\n");
            }
        } else {
            SerialLogger::Log("Display: BGA not available (real hardware?)\r\n");
        }
    }

    if (!has_display) {
        if (force_text_mode) {
            SerialLogger::Log("Display: Text console mode active (framebuffer intentionally skipped)\r\n");
            vga_puts("Display: text console mode active\n", 0x0A);
        } else {
            SerialLogger::Log("Display: No framebuffer! Showing diagnostics on VGA text.\r\n");
            // when no graphics framebuffer is available, use vga text mode
            // (0xb8000) to show diagnostic info so the user isn't staring
            // at pure black.
            vga_clear();
            vga_puts("=== Kurono OS - No Graphics Framebuffer ===", 0x0C);
            vga_puts("\n", 0x0C);
            vga_puts("\nMultiboot flags: ", 0x0E);
            vga_puthex(mbi->flags);
            vga_puts("\nFB addr:  0x", 0x0E);
            vga_puthex((uint32_t)(mbi->framebuffer_addr >> 32));
            vga_puthex((uint32_t)(mbi->framebuffer_addr & 0xFFFFFFFF));
            vga_puts("\nFB size:  ", 0x0E);
            vga_puthex(mbi->framebuffer_width);
            vga_puts(" x ", 0x0E);
            vga_puthex(mbi->framebuffer_height);
            vga_puts("\nFB bpp:   ", 0x0E);
            vga_puthex(mbi->framebuffer_bpp);
            vga_puts("\nFB type:  ", 0x0E);
            vga_puthex(mbi->framebuffer_type);
            vga_puts("\nFB pitch: ", 0x0E);
            vga_puthex(mbi->framebuffer_pitch);
            vga_puts("\n", 0x07);
            vga_puts("\n", 0x07);
            vga_puts("GRUB did not deliver a graphics framebuffer.", 0x0F);
            vga_puts("\nTry 'Kurono (keep the screen mode)' in the boot menu.", 0x0B);
            vga_puts("\nOr check BIOS: enable CSM/Legacy or EFI GOP.", 0x0B);
            vga_puts("\n\nBit 12 (FB info): ", 0x0E);
            vga_puts((mbi->flags & (1u << 12)) ? "SET" : "NOT SET", 0x0F);
            vga_puts("\nBit 11 (VBE info): ", 0x0E);
            vga_puts((mbi->flags & (1u << 11)) ? "SET" : "NOT SET", 0x0F);
            if (mbi->flags & (1u << 11)) {
                vga_puts("\nVBE mode_info: 0x", 0x0E);
                vga_puthex(mbi->vbe_mode_info);
                vga_puts("\nVBE mode:      0x", 0x0E);
                vga_puthex(mbi->vbe_mode);
            }
            vga_puts("\n\nSystem halted - reboot and try a different GRUB entry.", 0x0C);
            // don't halt - let kernel continue so serial diag still works
        }
    }

    // hardware cursor on the intel display engine, default off. with kurono.igpu.accel=1 it validates
    // the scanout ptes and cursor slot and leaves the cursor hidden until the pointer moves. it runs
    // before multi-monitor setup.
    if (has_display) {
        IntelAccel::SetWmCalc(boot_has_token(boot_cmdline, "kurono.igpu.accel.wmcalc=1"));
        IntelAccel::Boot(boot_has_token(boot_cmdline, "kurono.igpu.accel=1"),
                         !boot_has_token(boot_cmdline, "kurono.igpu.accel.noptefb=1"),
                         (uint64_t)(uintptr_t)Graphics::GetBuffer(),
                         Graphics::GetWidth(), Graphics::GetHeight(), Graphics::GetPitch());
    }

    // multi-monitor: log every gop handle the firmware exposed, then register the
    // primary plus each distinct extra framebuffer as display outputs and switch
    // the compositor to a virtual desktop when there are two or more. with one gop
    // (or kurono.multimon=0) none of this runs and the single-fb path is untouched.
    // must happen before the render mode / desktop layout below.
    if (has_display) {
        for (int gi = 0; gi < g_gop_seen_n; gi++) {
            const GopSeen& g = g_gop_seen[gi];
            KldNvidia::NoteBootFramebuffer(g.base);   // a second screen may hang on the nvidia card
            SerialLogger::Log("[gop] #"); SerialLogger::LogDec(g.idx);
            SerialLogger::Log(" base=");
            SerialLogger::LogHex((uint32_t)(g.base >> 32)); SerialLogger::LogHex((uint32_t)g.base);
            SerialLogger::Log(" "); SerialLogger::LogDec((int)g.w);
            SerialLogger::Log("x"); SerialLogger::LogDec((int)g.h);
            SerialLogger::Log(" pitch="); SerialLogger::LogDec((int)g.pitch);
            SerialLogger::Log(" fmt="); SerialLogger::LogDec(g.fmt);
            SerialLogger::Log(" devpath="); SerialLogger::LogDec(g.flags & 1);
            SerialLogger::Log((g.flags & 2) ? " role=PRIMARY" : (g.flags & 4) ? " role=EXTRA" : " role=ignored");
            SerialLogger::Log("\r\n");
        }
        SerialLogger::Log("[gop] handles seen="); SerialLogger::LogDec(g_gop_seen_n);
        SerialLogger::Log("\r\n");
        if (g_gop_seen_n >= 2 && (mbi->flags & (1u << 12)) &&
            !boot_has_token(boot_cmdline, "kurono.multimon=0")) {
            Outputs::Reset();
            Outputs::Add(mbi->framebuffer_addr, (int)mbi->framebuffer_width,
                         (int)mbi->framebuffer_height, mbi->framebuffer_pitch,
                         mbi->framebuffer_bpp, false, "Display 1");
            for (int gi = 0; gi < g_gop_seen_n; gi++) {
                const GopSeen& g = g_gop_seen[gi];
                if (!(g.flags & 4)) continue;
                static const char* nm[] = { "Display 2", "Display 3", "Display 4" };
                int ix = Outputs::Total();
                if (ix >= 4) break;
                Outputs::Add(g.base, (int)g.w, (int)g.h, g.pitch, 32, g.fmt == 0, nm[ix - 1]);
            }
            if (Outputs::Multi() && Graphics::EnableMultiOutput()) {
                SerialLogger::Log("[outputs] multi-monitor ACTIVE: ");
                SerialLogger::LogDec(Outputs::Connected());
                SerialLogger::Log(" outputs\r\n");
                for (int oi = 0; oi < Outputs::Total(); oi++) {
                    const Output* o = Outputs::Get(oi);
                    SerialLogger::Log("[outputs]  #"); SerialLogger::LogDec(oi);
                    SerialLogger::Log(" "); SerialLogger::Log(o->name);
                    SerialLogger::Log(" at ("); SerialLogger::LogDec(o->x);
                    SerialLogger::Log(","); SerialLogger::LogDec(o->y);
                    SerialLogger::Log(") "); SerialLogger::LogDec(o->w);
                    SerialLogger::Log("x"); SerialLogger::LogDec(o->h);
                    SerialLogger::Log("\r\n");
                }
            } else {
                Outputs::Reset();
                SerialLogger::Log("[outputs] single output (extras not usable)\r\n");
            }
        } else if (g_gop_seen_n >= 2) {
            SerialLogger::Log("[outputs] multi-monitor disabled by cmdline\r\n");
        } else {
            SerialLogger::Log("[outputs] single output\r\n");
        }
        // the external screen stage 2 lit on pipe b becomes a second output
        // (its framebuffer is ram kurono owns, 2 mb aligned for the wc
        // remap) unless the gop already gave us several.
        uint64_t im_phys = 0; int im_w = 0, im_h = 0; uint32_t im_pitch = 0;
        if (!Outputs::Multi() && (mbi->flags & (1u << 12)) &&
            !boot_has_token(boot_cmdline, "kurono.multimon=0") &&
            IntelModeset::GetOutput(&im_phys, &im_w, &im_h, &im_pitch)) {
            Outputs::Reset();
            Outputs::Add(mbi->framebuffer_addr, (int)mbi->framebuffer_width,
                         (int)mbi->framebuffer_height, mbi->framebuffer_pitch,
                         mbi->framebuffer_bpp, false, "Display 1");
            Outputs::Add(im_phys, im_w, im_h, im_pitch, 32, false, "Display 2");
            if (Outputs::Multi() && Graphics::EnableMultiOutput()) {
                SerialLogger::Log("[outputs] multi-monitor ACTIVE with the intel pipe b screen: ");
                SerialLogger::LogDec(im_w); SerialLogger::Log("x"); SerialLogger::LogDec(im_h);
                SerialLogger::Log("\r\n");
                // with a locked legacy type-c screen (kurono.igpu.legacytc=1), that screen takes the menu bar and
                // dock, and the laptop panel becomes the second screen. The change is queued like the settings
                // page's "make primary" and applied by the compositor. kurono.igpu.tcprimary=0 keeps the laptop
                // panel primary.
                if (IntelModeset::LegacyTcLit() && !boot_has_token(boot_cmdline, "kurono.igpu.tcprimary=0")) {
                    Graphics::RequestOutputOp(3, 1, 0);
                    SerialLogger::Log("[igpu-tc] external screen made the primary output (menu bar + dock)\r\n");
                }
            } else {
                Outputs::Reset();
                SerialLogger::Log("[outputs] intel pipe b screen lit but not usable as an output, test pattern stays\r\n");
            }
        }
    }

    // enable double buffering if we have a display
    if (has_display) {
        // detect actual display refresh rate via vga vsync timing.
        // on bare metal this gives the real panel hz; on qemu it returns ~60.
        uint32_t detected_hz = Graphics::DetectRefreshRate();
        SerialLogger::Log("Display: Detected refresh rate: ");
        SerialLogger::LogDec((int)detected_hz);
        SerialLogger::Log(" Hz\r\n");

        // the panel's real rate for the frame pacer, read only: the intel probe's pipe timings first (the
        // panel gop left lit), then a measured vga vsync, else 60. There is no modeset or register write
        // either way. kurono.hz=N then caps it. With auto and nothing better detected, it stays 60.
        {
            uint32_t igpu_mhz = IntelDisplayProbe::RefreshMilliHz((uint32_t)Graphics::GetWidth(),
                                                                  (uint32_t)Graphics::GetHeight());
            if (g_boot_panel_hz) FramePacer::SetPanelMilliHz(g_boot_panel_hz * 1000u, "cmdline");
            else if (igpu_mhz >= 24000 && igpu_mhz <= 400000) FramePacer::SetPanelMilliHz(igpu_mhz, "igpu");
            else if (Graphics::RefreshWasMeasured()) FramePacer::SetPanelMilliHz(detected_hz * 1000u, "vga");
            else FramePacer::SetPanelMilliHz(60000u, "default");
            if (g_boot_hz) FramePacer::SetCmdlineHz(g_boot_hz);
        }
        Graphics::SetRenderMode(Graphics::DOUBLE_BUFFER);

        // tells the pacer which rate each lit output really scans out. The primary inherits the detected
        // panel rate, the intel pipe b output uses its lit edid timing, and anything else gets the measured
        // vga rate. The pacer never caps above the highest of them.
        {
            uint64_t dp_phys = 0; int dp_w = 0, dp_h = 0; uint32_t dp_pitch = 0;
            bool have_dp = IntelModeset::GetOutput(&dp_phys, &dp_w, &dp_h, &dp_pitch);
            uint32_t panel_mhz = FramePacer::PanelHz() * 1000u;
            for (int i = 0; i < Outputs::Total(); i++) {
                const Output* o = Outputs::Get(i);
                if (!o) continue;
                uint32_t r = (i == 0) ? panel_mhz
                            : (have_dp && o->phys == dp_phys) ? IntelModeset::CurrentMilliHz()
                            : detected_hz * 1000u;
                Outputs::SetRefreshMilliHz(i, r);
            }
            FramePacer::OutputsChanged();
        }

        // damage-only rendering is the default: the compositor repaints only
        // damaged regions (scissor passes) and the wallpaper only under them.
        // kurono.gfx.damage=0 reverts both to the old full-scene/full-present
        // path; the legacy opt-in forms (kurono.gfx.scissor=1, kurono.wpdamage=1)
        // and their =0 forms still work.
        bool dmg_default = !boot_has_token(boot_cmdline, "kurono.gfx.damage=0");
        bool scissor_on = dmg_default, wp_on = dmg_default;
        if (boot_has_token(boot_cmdline, "kurono.gfx.scissor=1")) scissor_on = true;
        else if (boot_has_token(boot_cmdline, "kurono.gfx.scissor=0")) scissor_on = false;
        if (boot_has_token(boot_cmdline, "kurono.wpdamage=1")) wp_on = true;
        else if (boot_has_token(boot_cmdline, "kurono.wpdamage=0")) wp_on = false;
        // kurono.gfx.damage2=1 (default on): a mark made inside a pass damages
        // only what the pass did not paint, and window content marks are not
        // carried to the next frame.
        bool dmg2 = !boot_has_token(boot_cmdline, "kurono.gfx.damage2=0");
        Graphics::SetDamage2(dmg2);
        // kurono.anim.dmgfix=0: old full-repaint decision for a frame whose
        // clustered damage box covers most of the screen (window + dock tile).
        if (boot_has_token(boot_cmdline, "kurono.anim.dmgfix=0")) DesktopEnvironment::SetAnimDmgLegacy(true);
        // live (video) wallpapers: kurono.wallpaper.anim=0 keeps the wallpaper
        // static (no daemon). slots = ring depth, workers = decode threads,
        // live=PATH plays PATH on output 0 (tests).
        {
            LiveWP::SetEnabled(!boot_has_token(boot_cmdline, "kurono.wallpaper.anim=0"));
            g_media_music_first = !boot_has_token(boot_cmdline, "kurono.media.library=0");
            g_media = !boot_has_token(boot_cmdline, "kurono.media=0");
            AudioDevices::SetSideTest(!boot_has_token(boot_cmdline, "kurono.audio.sidetest=0"));
            char v[256];
            if (boot_get_value(boot_cmdline, "kurono.wallpaper.slots", v, sizeof(v))) LiveWP::SetRingSlots(v[0] - '0');
            if (boot_get_value(boot_cmdline, "kurono.wallpaper.workers", v, sizeof(v))) LiveWP::SetWorkers(v[0] - '0');
            if (boot_get_value(boot_cmdline, "kurono.wallpaper.live", v, sizeof(v))) LiveWP::SetBootSource(v);
        }
        if (wp_on) {
            Graphics::SetWallpaperDamageOnly(true);
            SerialLogger::Log("[wpdamage] wallpaper damage-only enabled (default, kurono.gfx.damage=0 turns it off)\r\n");
        }
        // damage scissor: the compositor repaints only damaged regions, every
        // draw confined to them. kurono.gfx.scissorcheck=N compares the scanned
        // and the back buffer on N presents (default 0, no check) and turns the
        // scissor off on a mismatch. frame stats and the bench
        // (kurono.gfxstats=1, kurono.gfxbench=1) only log.
        if (scissor_on) {
            int chk = 0;
            char cv[8];
            if (boot_get_value(boot_cmdline, "kurono.gfx.scissorcheck", cv, sizeof(cv))) {
                chk = 0;
                for (int k = 0; cv[k] >= '0' && cv[k] <= '9'; k++) chk = chk * 10 + (cv[k] - '0');
            }
            Graphics::SetScissorEnabled(true);
            Graphics::SetScissorCheckFrames(chk);
            Graphics::SetScissorDebug(boot_has_token(boot_cmdline, "kurono.gfx.scissordebug=1"));
            DesktopEnvironment::SetScissorGuard(boot_has_token(boot_cmdline, "kurono.gfx.scissorguard=1"));
            if (boot_get_value(boot_cmdline, "kurono.gfx.scissorverify", cv, sizeof(cv))) {
                int ve = 0;
                for (int k = 0; cv[k] >= '0' && cv[k] <= '9'; k++) ve = ve * 10 + (cv[k] - '0');
                Graphics::SetScissorVerifyEvery(ve);
            }
            SerialLogger::Log("[scissor] damage scissor rendering enabled (default, kurono.gfx.damage=0 turns it off), damage2 ");
            SerialLogger::LogDec(dmg2 ? 1 : 0);
            SerialLogger::Log(", check frames ");
            SerialLogger::LogDec(chk);
            SerialLogger::Log("\r\n");
        }
        // clipped text skips its hidden glyphs and blends inline (identical
        // pixels): with the scissor, or alone with kurono.gfx.fasttext=1.
        if (scissor_on || boot_has_token(boot_cmdline, "kurono.gfx.fasttext=1")) {
            Graphics::RegisterFontTarget();
            SerialLogger::Log("[scissor] fast clipped text on\r\n");
        }
        {
            int soak = 0; char sv[12];
            if (boot_get_value(boot_cmdline, "kurono.gfx.oracle.soak", sv, sizeof(sv)))
                for (int k = 0; sv[k] >= '0' && sv[k] <= '9'; k++) soak = soak * 10 + (sv[k] - '0');
            GfxOracle::Configure(boot_has_token(boot_cmdline, "kurono.gfx.oracle=1"), boot_has_token(boot_cmdline, "kurono.gfx.oracle.shots=1"), soak,
                                 boot_has_token(boot_cmdline, "kurono.gfx.oracle.quick=1"),
                                 boot_has_token(boot_cmdline, "kurono.gfx.oracle.firefox=1"));
            GfxOracle::SetKillTest(boot_has_token(boot_cmdline, "kurono.gfx.oracle.killtest=1"));
            GfxOracle::SetToneTest(boot_has_token(boot_cmdline, "kurono.gfx.oracle.tone=1"));
            GfxOracle::SetDrawTest(boot_has_token(boot_cmdline, "kurono.gfx.oracle.draw=1"));
            GfxOracle::SetWlTest(boot_has_token(boot_cmdline, "kurono.gfx.oracle.wl=1"));
        }
        GfxBench::Configure(boot_has_token(boot_cmdline, "kurono.gfxstats=1"),
                            boot_has_token(boot_cmdline, "kurono.gfxbench=1") &&
                            !KldDisplay::DisplayBenchRequested());
        // kurono.gfxtrace=N: per-frame compositor records in a lock-free ring,
        // dumped from the logging kproc (N=2 also logs every frame).
        {
            char tv[8]; int tl = 0;
            if (boot_get_value(boot_cmdline, "kurono.gfxtrace", tv, sizeof(tv)))
                for (int k = 0; tv[k] >= '0' && tv[k] <= '9'; k++) tl = tl * 10 + (tv[k] - '0');
            GfxTrace::Configure(tl);
        }
        FluidBench::Configure(boot_cmdline);   // kurono.fluid=...: the fluidity scene driver
        FrameCost::Configure(boot_cmdline);    // kurono.wm.tabdamage=0 etc: frame-cost reverts
        // kurono.wm.offscreen=0: windows stay wholly on screen, as before
        for (const char* p = boot_cmdline; p && *p; p++) {
            const char* k = "kurono.wm.offscreen=0";
            int i = 0;
            while (k[i] && p[i] == k[i]) i++;
            if (!k[i]) { WindowManager::SetOffscreen(false); break; }
        }
        // kurono.gfx.fastblit=1: SSE2 pixel primitives (ui/blit_simd.*) on the
        // hot fill/blend/present/wayland paths. off by default while it is
        // verified; kurono.blittest=1 runs the bit-exactness gate.
        // default ON since opt-240 batch 1; kurono.gfx.fastblit=0 reverts.
        if (!boot_has_token(boot_cmdline, "kurono.gfx.fastblit=0")) {
            Graphics::SetFastBlit(true);
            SerialLogger::Log("[fastblit] SSE2 pixel primitives enabled (kurono.gfx.fastblit=1)\r\n");
        }

        // verify display works - write directly to framebuffer
        SerialLogger::Log("Display: RenderMode=");
        SerialLogger::LogDec((int)Graphics::GetRenderMode());
        SerialLogger::Log(" backbuf=");
        SerialLogger::LogHex((uint32_t)(uintptr_t)Graphics::GetBackBuffer());
        SerialLogger::Log(" activebuf=");
        SerialLogger::LogHex((uint32_t)(uintptr_t)Graphics::GetBuffer());
        SerialLogger::Log("\r\n");
    }

    // some laptops share a fragile 8042/ec path between keyboard and
    // touchpad. bring the keyboard up, initialize the auxiliary device, then
    // re-arm keyboard scanning so the mouse path does not leave the keyboard
    // port wedged.
    if (boot_has_token(boot_cmdline, "kurono.acpimode=1")) HAL::AcpiTakeOver();   // the laptop stopped at 9 s with it, not understood yet
    Keyboard::Init();
    Keyboard::InitUSB();
    if (has_display && !force_text_mode) {
    if (boot_has_token(boot_cmdline, "kurono.ps2mouse=0")) Mouse::SetNoPs2(true);
        Mouse::Init();
        Mouse::SetDPIScaling(800, 800);
        if (boot_mouse_raw) {
            Mouse::SetRawMode(true);
            SerialLogger::Log("Mouse: raw 1:1 mode enabled (no acceleration)\r\n");
        }
    } else {
        SerialLogger::Log("Mouse: Skipped in text-only boot mode\r\n");
    }
    InputManager::Init();
    VConsole::Init((has_display && !force_text_mode) ? VConsole::VC_GUI : 0);

    // animated boot (ui/boot_anim): drawn by an ap while the bsp keeps going, so
    // it costs the boot nothing. kurono.bootanim=0 or kurono.splash=slow keep the
    // old logo + bar below, kurono.bootanim=fast plays a quicker tail.
    bool boot_anim_on = false;
    if (has_display && !boot_debug && !HotSwap::Warm()) {   // the log stays readable on the screen
        int bam = 1;
        if (boot_has_token(boot_cmdline, "kurono.bootanim=0") || boot_has_token(boot_cmdline, "kurono.splash=slow"))
            bam = 0;
        else if (boot_has_token(boot_cmdline, "kurono.bootanim=fast"))
            bam = 2;
        {   // test hooks: kurono.bootanim.hold=MS (slow boot), kurono.bootanim.early=MS (fast boot)
            char tv[12];
            int th = 0, te = 0;
            if (boot_get_value(boot_cmdline, "kurono.bootanim.hold", tv, sizeof(tv)))
                for (int k = 0; tv[k] >= '0' && tv[k] <= '9'; k++) th = th * 10 + (tv[k] - '0');
            if (boot_get_value(boot_cmdline, "kurono.bootanim.early", tv, sizeof(tv)))
                for (int k = 0; tv[k] >= '0' && tv[k] <= '9'; k++) te = te * 10 + (tv[k] - '0');
            BootAnim::SetTest(th, te);
        }
        if (boot_has_token(boot_cmdline, "kurono.bootbar=live")) BootAnim::SetLiveBar(true);
        boot_anim_on = BootAnim::Start(bam);
    }
    if (has_display && !boot_anim_on && !boot_debug && !HotSwap::Warm()) {
        int sw = Graphics::GetWidth();
        int sh = Graphics::GetHeight();

        Graphics::Clear(0xFF000000);

        // draw embedded logo centered (scaled to 200x200)
        int logo_sw = 200, logo_sh = 200;
        int logo_lx = (sw - logo_sw) / 2;
        int logo_ly = (sh / 3) - (logo_sh / 2);
        for (int dy = 0; dy < logo_sh; dy++) {
            int src_y = (dy * LOGO_HEIGHT) / logo_sh;
            for (int dx = 0; dx < logo_sw; dx++) {
                int src_x = (dx * LOGO_WIDTH) / logo_sw;
                uint32_t pixel = logo_data[src_y * LOGO_WIDTH + src_x];
                uint8_t alpha = (pixel >> 24) & 0xFF;
                if (alpha > 64) {
                    Graphics::DrawPixel(logo_lx + dx, logo_ly + dy, pixel | 0xFF000000);
                }
            }
        }

        // minimal monochrome brand treatment
        const char* brand = "K U R O N O";
        int brand_w = 11 * 8; // approximate width
        Graphics::DrawString((sw - brand_w) / 2, logo_ly + logo_sh + 24, brand, 0xFFDADADA, 0xFF000000);

        // loading bar dimensions
        int bar_w = 180, bar_h = 3;
        int bar_x = (sw - bar_w) / 2;
        int bar_y = logo_ly + logo_sh + 56;
        Graphics::FillRect(bar_x, bar_y, bar_w, bar_h, 0xFF222222);
        Graphics::SwapBuffers();
        SerialLogger::Log("Boot splash: logo displayed\r\n");

        // the loading bar animates over ~1 second in 24 steps of 40 ms. WaitMs is TSC-accurate now, so
        // this is a real ~1s. kurono.splash=slow restores the old ~1.1 s animation.
        const bool splash_slow = boot_has_token(boot_cmdline, "kurono.splash=slow");
        for (int step = 1; step <= 24; step++) {
            int fill_w = (step * bar_w) / 24;
            for (int px = 0; px < fill_w; px++) {
                uint32_t c = 0xFFD8D8D8;
                for (int py = 0; py < bar_h; py++)
                    Graphics::DrawPixel(bar_x + px, bar_y + py, c);
            }
            Graphics::SwapBuffers();
            Timer::WaitMs(splash_slow ? 40u : 8u);
        }

        // brief pause then smooth clear
        Timer::WaitMs(splash_slow ? 80u : 16u);
        Graphics::Clear(0xFF000000);
        Graphics::SwapBuffers();
        Timer::WaitMs(splash_slow ? 60u : 12u);
        SerialLogger::Log("Boot splash complete\r\n");
    }

    if (boot_has_token(boot_cmdline, "kurono.wptest=1")) KernelProcesses::SetWpTest(1);
    BootAnim::Progress(12);   // loading bar: core system up

    // embedded inter ui faces; a "font" boot module, if present, replaces the
    // regular face below.
    if (_binary_inter_regular_otf_start && _binary_inter_regular_otf_end)
        FontTTF::Init(_binary_inter_regular_otf_start,
                      (int)(_binary_inter_regular_otf_end - _binary_inter_regular_otf_start));
    if (_binary_inter_semibold_otf_start && _binary_inter_semibold_otf_end)
        FontTTF::InitBold(_binary_inter_semibold_otf_start,
                          (int)(_binary_inter_semibold_otf_end - _binary_inter_semibold_otf_start));
    if (_binary_dejavu_mono_ttf_start && _binary_dejavu_mono_ttf_end)
        // colour emoji and fallback fonts, read from the KURONO partition when first drawn
        EmojiKernel::Init(!(boot_cmdline && boot_has_token(boot_cmdline, "kurono.emoji=0")));
        FontTTF::InitMono(_binary_dejavu_mono_ttf_start,
                          (int)(_binary_dejavu_mono_ttf_end - _binary_dejavu_mono_ttf_start));

    if (boot_has_token(boot_cmdline, "kurono.fonttest=1")) FontTTF::SelfTest();

    MediaDecoder::Image wallpaper = {0, 0, 0, false, 0, false};
    if (has_display && (mbi->flags & (1u << 3)) && mbi->mods_count > 0) {
        multiboot_module_t* mods = (multiboot_module_t*)mbi->mods_addr;

        // try named wallpaper
        for (uint32_t i = 0; i < mbi->mods_count; i++) {
            const char* name = (const char*)mods[i].string;
            if (name && streq(name, "wallpaper")) {
                MediaDecoder::Image candidate = MediaDecoder::DecodeModule(mods[i].mod_start, mods[i].mod_end);
                if (candidate.valid) { wallpaper = candidate; break; }
            }
        }

        // load font module
        for (uint32_t i = 0; i < mbi->mods_count; i++) {
            const char* name = (const char*)mods[i].string;
            SerialLogger::Log("Module: ");
            if (name) SerialLogger::Log(name); else SerialLogger::Log("(null)");
            SerialLogger::Log("\r\n");

            if (name && streq(name, "font")) {
                const uint8_t* fptr = (const uint8_t*)mods[i].mod_start;
                int fsize = (int)(mods[i].mod_end - mods[i].mod_start);
                FontTTF::Init(fptr, fsize);
                if (FontTTF::ok) SerialLogger::Log("Font OK\r\n");
                else SerialLogger::Log("Font FAIL\r\n");
                break;
            }
        }

        // fallback wallpaper: try any remaining image
        if (!wallpaper.valid) {
            for (uint32_t i = 0; i < mbi->mods_count; i++) {
                uint32_t start = mods[i].mod_start;
                uint32_t end = mods[i].mod_end;
                const uint8_t* d = (const uint8_t*)start;
                size_t n = (size_t)(end - start);
                MediaDecoder::Image candidate;
                if (MediaDecoder::IsPNG(d, n) || MediaDecoder::IsJPEG(d, n)) {
                    candidate = MediaDecoder::DecodeModule(start, end);
                } else {
                    candidate = MediaDecoder::DecodeRaw(start);
                }
                if (candidate.valid) { wallpaper = candidate; break; }
            }
        }
    }

    // fallback: use the embedded wallpaper if no module wallpaper loaded. it is
    // stored as pre-decoded raw rgba (decoded on the host) so we skip the
    // freestanding image decoder, which corrupts a band of rows on large
    // images. just point the Image at the rodata.
    if (has_display && !wallpaper.valid) {
        SerialLogger::Log("Loading embedded wallpaper (raw rgba)...\r\n");
        wallpaper.width  = (int)wallpaper_rgba_w;
        wallpaper.height = (int)wallpaper_rgba_h;
        wallpaper.data   = (uint8_t*)wallpaper_rgba_data;
        wallpaper.valid  = true;
        wallpaper.order  = 0;   // rgba
        wallpaper.owns   = false;
        SerialLogger::Log("Embedded wallpaper ready\r\n");
    }

    if (has_display) {
        GUI::SetWallpaper(wallpaper);
        if (wallpaper.valid) {
            Desktop::SetWallpaperImage(wallpaper);
            SerialLogger::Log("Desktop wallpaper image set\r\n");
        }
    }

    TimeManager::SetTimezoneMinutes(0);
    TimeManager::EnableDST(false);

    // this brings up the kernel driver framework before any driver, needing only pmm and vmm.

    // this brings the block registry up before any driver, then probes ahci.
    BlockDev::Init();
    USB::ReRegisterBlockDevs();   // early live-stick usb disks stay in the registry
    Ahci::Init();
    // scan partition tables at boot rather than waiting for the installer gui to
    // open. a rescue environment needs to know what disks and partitions exist
    // the moment it comes up - that is the whole job - and Rescan() is cheap
    // (one 4-sector read per disk plus one per partition probe).
    Installer::Rescan();

    SerialLogger::Log("[KVFS] Init...\r\n");
    KVFS::Init();
    // kurono.wififw.test=1: unpack the carried set and check every file against
    // the pin. after KVFS::Init because it writes into KVFS
    if (boot_wififw_test) WiFiFw::BootSelfTest();
    // kvfs is up now: let kdf mirror its driver log to /kurono/var/log/drivers.log.
    KDF::EnableFileLog();
    // this mounts a persistent ext4 data disk before restoring, so kvfs.img survives
    // a normal reboot too. if early nvme init failed, it brings it up here.
    if (!g_foreign_scanned) {
        if (!NVMe::IsDetected()) NVMe::Init();
        if (NVMe::IsDetected()) { g_foreign_scanned = true; DiskLog::ProtectForeignPartitions(); }
    }
    Installer::MountDataDisk();
    BootAnim::Progress(30);   // loading bar: data disk mounted
    // find the KURONO partition (guard on or off) and start mirroring the boot
    // log into its KURONO.LOG.
    if (!DiskLog::Ready() && DiskLog::FindKuronoWindow()) DiskLog::Init();

    // my linux: every linux partition on this disk becomes write-protected now,
    // whatever the guard says (virt/ownlinux.h)
    OwnLinux::BootScan();
    // a restore that was cut short (power, a crash) put some file aside under a temporary name:
    // roll it back before anything reads the files. always on, kurono.backup=0 or not
    KBackup::RecoverInterrupted();
    // a kernel started without the EFI loader (grub: no kurono.boot.slot) makes
    // the loader's KBOOT.CFG decision itself: Recovery once, two failed boots,
    // a second early panic, or a recovery boot that never reached its home
    // screen. kurono.boot.nodecide=1 skips it.
    if (DiskLog::Ready() && !boot_setup_entry && !boot_slot[0] && !boot_recovery && !boot_has_token(boot_cmdline, "kurono.boot.nodecide=1")) {
        bool once_safe = false;
        int r = BootCfg::KernelDecide(&once_safe);
        if (r) {
            boot_recovery = true; boot_cli = true; boot_safe = true; boot_recovery_reason = r;
            SerialLogger::Log("[boot] KBOOT.CFG asks for Recovery: this boot runs Kurono Recovery\r\n");
        } else if (once_safe) boot_safe = true;
    }
    // datafs: decide KFS vs ext4 and, when ext4 is chosen and routed, mount the data
    // volume BEFORE anything reads /home or /etc (LoadTree, login, desktop, kinit).
    // A recovery boot never mounts it: the backup worker runs e2fsck there.
    if (boot_has_token(boot_cmdline, "kurono.datafs=kfs")) DataFs::SetBootMode(DataFs::KFS);
    else if (boot_has_token(boot_cmdline, "kurono.datafs=ext4")) DataFs::SetBootMode(DataFs::EXT4);
    DataFs::SetRecoveryBoot(boot_recovery);
    DataFs::SetFormatAllowed(boot_has_token(boot_cmdline, "kurono.datafs.format=1"));
    DataFs::SetMkpartAllowed(boot_has_token(boot_cmdline, "kurono.datafs.mkpart=1"));
    // the setup's boot reads no store and saves to none: the disk may be the one it formats
    DataFs::SetSetupBoot(boot_setup_entry);
    if (boot_setup_entry) PersistStore::BlockSavesThisBoot();
    else DataFs::RestoreKfsGoingBack();   // kurono.datafs=kfs + KURONO.OLD, no KURONO.KFS
    DataFs::MountAtBoot();
    {   // say where (or why not) the KFS store lives, before LoadTree
        char pd[160];
        PersistStore::Describe(pd, sizeof(pd));
        SerialLogger::Log("[persist] "); SerialLogger::Log(pd); SerialLogger::Log("\r\n");
    }
    // restore persistent kvfs state from the on-disk KFS volume if one is present;
    // otherwise the default tree from init() stays. the /usr/bin binary re-seeding
    // below re-fills the large entries KFS deliberately doesn't carry.
    if (!boot_setup_entry && PersistStore::Available()) {
        uint64_t t0 = Timer::GetRealMs64();
        bool ok = PersistStore::LoadTree();
        uint64_t t1 = Timer::GetRealMs64();
        if (ok) {
            SerialLogger::Log("[KVFS] restored persistent state from KFS in ");
            SerialLogger::LogDec((int)(t1 - t0)); SerialLogger::Log(" ms\r\n");
        } else {
            SerialLogger::Log("[KVFS] no KFS volume to restore (fresh disk)\r\n");
        }
        // a restore replays user-data subtrees (/home, /etc, /root) into the live
        // tree; re-assert the canonical /kurono dirs + compat symlinks afterward
        // so the overlay is intact regardless of what the on-disk image carried.
        KVFS::InstallCanonicalLayout();
        // seed the persisted-firefox probe here on the single-threaded init
        // path (the volume is already mounted from LoadTree), so the desktop's
        // firefox-icon sync can read the cached answer without ever touching
        // KFS/nvme from the gui process.
        if (ok && PersistStore::HasPersistedFirefox())
            SerialLogger::Log("[persist] firefox install present on data disk\r\n");
        // there is deliberately no KFS::Unmount here, because freeing 36 mb of heap during
        // smp bringup hurt reliability. RestoreApps and SaveTree release it later.
    }
    // the datafs upgrade runs after the KFS restore, because its copy source is the restored
    // KVFS tree. It does nothing unless MountAtBoot found a usable empty KURONO-DATA with no
    // ready DATAFS.CFG.
    DataFs::MigrateIfPending();
    // HOMEIN.TAR (kw/devkit/push_session.sh) into /home/user once, then the
    // /mnt path aliases a moved claude session needs. after the restore so
    // the import lands on top of the persisted tree.
    DevKit::BootImport();
    if (boot_has_token(boot_cmdline, "kurono.devkit=1")) {
        static char dkmsg[256];
        DevKit::Install(dkmsg, sizeof(dkmsg));
    }

    // decide the window policy once, with the desktop up and the disk readable.
    // a big machine with a CLAUDE image keeps the old reservation (claude must
    // always start there even after firefox grew the heap); otherwise the
    // window is released and its pages are claimed on demand.
    // opencode is the same kind of fixed-address image and needs the same window
    bool have_claude = ClaudeHost::Installed() || OpenCodeHost::Installed();
    if (!have_claude && !DiskLog::Ready()) {
        // a plain bios boot has no guard, so DiskLog was never opened. the
        // partition lookup itself is read only: use it, without Init (which
        // would blank KURONO.LOG), so an installed CLAUDE still selects the
        // reserved window on such a boot.
        if (DiskLog::FindKuronoWindow()) have_claude = ClaudeHost::ProbeInstalled() || OpenCodeHost::ProbeInstalled();
    }
    PMM::FinalizeImageWindow(have_claude);
    KlklClient::WriteDriveList();   // what the file manager can offer to mount
    // kurono.imgwin.guard=1 (test): unmap the identity view of the released
    // window frames so a raw identity access to one faults.
    if (boot_has_token(boot_cmdline, "kurono.imgwin.guard=1")) KernelVMM::GuardImageWindowIdentity();

    // kurono.wctest=1: prove the live-table write-combining helper on addresses
    // a high GOP framebuffer would use. qemu's display devices hand out their
    // legacy aperture below 4 gb, so >4 gb and >2 tb (the old extra_pd range)
    // are forced here and only the page-table entry is inspected.
    if (boot_has_token(boot_cmdline, "kurono.wctest=1")) {
        const uint64_t hi4g = 0x100000000ULL;          // ram above 4 gb
        const uint64_t hi3t = 0x30040000000ULL;        // beyond the 2 tb boot map
        uint64_t c1 = KernelVMM::SetIdentityWriteCombining(hi4g, 2ULL << 20);
        bool h1 = false;
        uint64_t e1 = KernelVMM::QueryRawEntry(hi4g, &h1);
        SerialLogger::Log("[wctest] 4gb chunks=");
        SerialLogger::LogDec((uint32_t)c1);
        SerialLogger::Log(" entry=0x");
        SerialLogger::LogHex((uint32_t)(e1 >> 32));
        SerialLogger::LogHex((uint32_t)e1);
        SerialLogger::Log(" ps=");
        SerialLogger::LogDec(h1 ? 1 : 0);
        SerialLogger::Log(" pwt=");
        SerialLogger::LogDec((int)((e1 >> 3) & 1));
        SerialLogger::Log(" pcd=");
        SerialLogger::LogDec((int)((e1 >> 4) & 1));
        SerialLogger::Log(" pat12=");
        SerialLogger::LogDec((int)((e1 >> 12) & 1));
        SerialLogger::Log("\r\n");
        uint64_t c2 = KernelVMM::SetIdentityWriteCombining(hi3t, 2ULL << 20);
        bool h2 = false;
        uint64_t e2 = KernelVMM::QueryRawEntry(hi3t, &h2);
        SerialLogger::Log("[wctest] 3tb chunks=");
        SerialLogger::LogDec((uint32_t)c2);
        SerialLogger::Log(" entry=0x");
        SerialLogger::LogHex((uint32_t)(e2 >> 32));
        SerialLogger::LogHex((uint32_t)e2);
        SerialLogger::Log(" ps=");
        SerialLogger::LogDec(h2 ? 1 : 0);
        SerialLogger::Log(" pwt=");
        SerialLogger::LogDec((int)((e2 >> 3) & 1));
        SerialLogger::Log(" pcd=");
        SerialLogger::LogDec((int)((e2 >> 4) & 1));
        SerialLogger::Log(" pat12=");
        SerialLogger::LogDec((int)((e2 >> 12) & 1));
        SerialLogger::Log("\r\n");
    }
    // kurono.kfstest is a two-boot test: boot 1 writes a tree and times SaveTree,
    // boot 2 restores and checks it. kurono.kfsbench runs the destructive kfs and nvme benchmark.
    if (boot_kfsbench) {
        KfsBench::Run();
        SerialLogger::Log("[KFSBENCH] powering off\r\n");
        HAL::PowerOff();
    }
    // kurono.kmemxtest runs the lz4, pool and metadata self-tests inline and logs to
    // serial. kurono.kmemx.poweroff then powers off.
    if (boot_kmemx_test) {
        SerialLogger::Log("[KMEMX-TEST] begin (inline headless)\r\n");
        KMemXTest::RunAll();
        if (boot_kmemx_poweroff) {
            SerialLogger::Log("[KMEMX-TEST] powering off (kurono.kmemx.poweroff)\r\n");
            HAL::PowerOff();
        }
    }
    // headless SSE2 primitive self-test (gated by cmdline kurono.blittest): the
    // compositor's fast paths must stay bit-identical to the scalar reference.
    // no gui needed, so this runs inline like the kmemx gate.
    if (boot_blit_test) {
        int f = BlitSIMD::RunBootSelfTest();
        if (boot_blit_poweroff) {
            SerialLogger::Log(f ? "[blittest] powering off after FAIL\r\n"
                                : "[blittest] powering off after PASS\r\n");
            HAL::PowerOff();
        }
    }
    if (boot_kfstest) {
        SerialLogger::Log("[KFSTEST] begin\r\n");
        const char* marker = "/home/user/.kfstest/marker";
        const char* big    = "/home/user/.kfstest/big.bin";
        const char* deep   = "/etc/kfstest/deep/nested/file.txt";
        const char* MVAL   = "kurono-kfs-twoboot-v1";
        const char* DVAL   = "deep-nested-payload";
        if (KVFS::Exists(marker)) {
            // boot 2: the restore should have rebuilt these from the KFS volume.
            bool pass = true;
            char buf[64]; buf[0] = 0;
            KVFS::ReadString(marker, buf, (int)sizeof(buf));
            if (!streq(buf, MVAL)) { pass = false; SerialLogger::Log("[KFSTEST] marker content mismatch\r\n"); }
            char dbuf[64]; dbuf[0] = 0;
            if (!KVFS::Exists(deep)) { pass = false; SerialLogger::Log("[KFSTEST] deep path missing\r\n"); }
            else { KVFS::ReadString(deep, dbuf, (int)sizeof(dbuf)); if (!streq(dbuf, DVAL)) { pass = false; SerialLogger::Log("[KFSTEST] deep content mismatch\r\n"); } }
            // the big file is a 256 KB pattern (1 + (i&0xff)); verify a few bytes.
            int bsz = KVFS::GetFileSize(big);
            if (bsz != 256 * 1024) { pass = false; SerialLogger::Log("[KFSTEST] big size wrong: "); SerialLogger::LogDec(bsz); SerialLogger::Log("\r\n"); }
            else {
                uint8_t* vbuf = (uint8_t*)PMM::AllocBytes(256 * 1024);
                int got = vbuf ? KVFS::ReadFile(big, vbuf, 256 * 1024) : -1;
                bool content_ok = vbuf && (got == 256 * 1024);
                if (content_ok) for (int i = 0; i < 256 * 1024; i++) if (vbuf[i] != (uint8_t)(1 + (i & 0xff))) { content_ok = false; SerialLogger::Log("[KFSTEST] big content mismatch at "); SerialLogger::LogDec(i); SerialLogger::Log("\r\n"); break; }
                if (!content_ok) pass = false;
                if (vbuf) PMM::FreeBytes(vbuf, 256 * 1024);
            }
            if (KVFS::GetFileSize("/home/user/.kfstest/keep") != 599) {
                pass = false; SerialLogger::Log("[KFSTEST] a file the save could not open was dropped from the snapshot\r\n");
            }
            SerialLogger::Log(pass ? "[KFSTEST] PASS: user data restored from KFS volume across reboot\r\n"
                                   : "[KFSTEST] FAIL: restored data did not match\r\n");
        } else {
            // boot 1: write the user-data tree, then time the KFS save.
            KVFS::Mkdirs("/home/user/.kfstest");
            KVFS::Mkdirs("/etc/kfstest/deep/nested");
            KVFS::WriteString(marker, MVAL);
            KVFS::WriteString(deep, DVAL);
            uint8_t* pat = (uint8_t*)PMM::AllocBytes(256 * 1024);
            if (pat) {
                for (int i = 0; i < 256 * 1024; i++) pat[i] = (uint8_t)(1 + (i & 0xff));
                KVFS::WriteFile(big, pat, 256 * 1024);
                PMM::FreeBytes(pat, 256 * 1024);
            }
            SerialLogger::Log("[KFSTEST] boot1 wrote marker + deep + 256KB big.bin\r\n");
            if (PersistStore::Available()) {
                // snapshot the nvme write counters around SaveTree so we can show the
                // multi-page-dma payoff: how many real commands moved the bytes vs how
                // many the old 4kb/command (single-prp1) path would have needed.
                uint64_t wc0 = NVMe::GetWriteCount(); uint64_t wb0 = NVMe::GetBytesWritten();
                uint64_t s0 = Timer::GetRealMs64();
                bool ok = PersistStore::SaveTree();
                uint64_t s1 = Timer::GetRealMs64();
                uint64_t cmds = NVMe::GetWriteCount() - wc0;
                uint64_t bytes = NVMe::GetBytesWritten() - wb0;
                uint64_t old_cmds = (bytes + 4095) / 4096;   // one page per command on this path
                SerialLogger::Log(ok ? "[KFSTEST] boot1 SaveTree OK in " : "[KFSTEST] boot1 SaveTree FAILED in ");
                SerialLogger::LogDec((int)(s1 - s0)); SerialLogger::Log(" ms\r\n");
                SerialLogger::Log("[KFSTEST] boot1 nvme write: "); SerialLogger::LogDec((int)bytes);
                SerialLogger::Log(" bytes in "); SerialLogger::LogDec((int)cmds);
                SerialLogger::Log(" multi-page cmds (old 4kb/cmd path: ");
                SerialLogger::LogDec((int)old_cmds); SerialLogger::Log(" cmds)\r\n");
                // layer 6: a SECOND save with no changes must be near-instant (the
                // incremental fingerprint matches -> skip the full reformat+rewrite).
                uint64_t iw0 = NVMe::GetWriteCount();
                uint64_t i0 = Timer::GetRealMs64();
                bool iok = PersistStore::SaveTree();
                uint64_t i1 = Timer::GetRealMs64();
                uint64_t icmds = NVMe::GetWriteCount() - iw0;
                SerialLogger::Log(iok ? "[KFSTEST] boot1 incremental re-save (no change) in " : "[KFSTEST] boot1 incremental re-save FAILED in ");
                SerialLogger::LogDec((int)(i1 - i0)); SerialLogger::Log(" ms, ");
                SerialLogger::LogDec((int)icmds); SerialLogger::Log(" nvme write cmds\r\n");
                // a file whose saved bytes cannot be read refuses a write, and one the save cannot
                // open keeps its last saved version
                const char* ghost = "/home/user/.kfstest/ghost";
                KVFS::WriteLazyFile(ghost, 5000);
                int gw = KVFS::AppendFile(ghost, "x", 1);
                SerialLogger::Log(gw < 0 ? "[KFSTEST] PASS: write to an unreadable file refused\r\n"
                                         : "[KFSTEST] FAIL: write to an unreadable file replaced it with zeros\r\n");
                KVFS::Unlink(ghost);
                const char* keep = "/home/user/.kfstest/keep";
                static char ktext[600];
                for (int i = 0; i < 599; i++) ktext[i] = 'a';
                KVFS::WriteString(keep, ktext);
                PersistStore::SaveTree();
                ktext[0] = 'b';
                KVFS::WriteString(keep, ktext);
                static int held[KVFS_MAX_FDS];
                int nh = 0;
                while (nh < KVFS_MAX_FDS && (held[nh] = KVFS::Open(marker, 1)) >= 0) nh++;
                PersistStore::SaveTree();
                while (nh > 0) KVFS::Close(held[--nh]);
                SerialLogger::Log("[KFSTEST] boot1 done; reboot with the same disk to verify\r\n");
            } else {
                SerialLogger::Log("[KFSTEST] FAIL: no nvme data disk -> cannot persist\r\n");
            }
        }
        SerialLogger::Log("[KFSTEST] end; powering off\r\n");
        HAL::PowerOff();
    }
    // bring up the usb host controller + hid interrupt polling (no-op if no xhci).
    UsbAudio::EarlyInit();   // usb audio hooks must exist before the first device enumerates
    SerialLogger::Log("[USB] Init...\r\n");
    USB::SetIntrWatchdog(!boot_has_token(boot_cmdline, "kurono.usbwd=0"), boot_has_token(boot_cmdline, "kurono.usbwdtest=1"));
    USB::Init();
    if (boot_usbtest) USB::SelfTest();
    if (boot_usbmsdtest) USB::MsdSelfTest();
    if (boot_has_token(boot_cmdline, "kurono.devself=1")) {
        bool ds_ok = true;
        if (!KldBt::SelfTest()) ds_ok = false;
        if (!Keyboard::DevSelfTest()) ds_ok = false;
        if (!Mouse::DevSelfTest()) ds_ok = false;
        if (!GpuProbe::DevSelfTest()) ds_ok = false;
        if (!IntelAccel::DevSelfTest()) ds_ok = false;
        if (!AmdGPU::DevSelfTest()) ds_ok = false;
        SerialLogger::Log(ds_ok ? "[devself] done ok\r\n" : "[devself] done FAIL\r\n");
    }
    RuntimeLog::SetHoldGuardAcrossKvfs(boot_has_token(boot_cmdline, "kurono.rtlogleaf=0"));
    RuntimeLog::InitFilesystem();
    RuntimeLog::LogBoot("kvfs online");
    RuntimeLog::LogSystem("kernel", "runtime filesystem layout created");

    // recover a persisted crash minidump now that kvfs is up, log it to the crash
    // log, and surface a toast if the previous boot ended in a panic.
    KVFS::Mkdirs("/home/user");
    if (DiskLog::Ready()) KPanicLog::BootInit();   // KPANIC.LOG before the cli path too
    if (DiskLog::Ready()) {
        static char frec[KPanicLog::SLOT_BYTES];
        if (KPanicLog::TakeFreezeNotice(frec, sizeof(frec))) {
            SerialLogger::Log("[freeze] the last start froze; see kos crash\r\n");
            if (FaultScreen::On() && !boot_recovery && !boot_cli) FaultScreen::NoteStop(Recovery::Describe(frec, true));
            else NotificationManager::Post("Kurono froze last time",
                                      "Run kos crash to see what stopped. Details: Settings > System > Recovery.",
                                      NotificationManager::ICON_WARNING, 12000);
        }
    }
    if (FaultScreen::On() && !boot_recovery && !boot_cli && DiskLog::Ready()) {
        // the note in KBOOT.CFG is on the disk: it also tells after the power was off
        static char prec[KPanicLog::SLOT_BYTES]; BootCfg::State bs;
        // without a KBOOT.CFG the record alone has to do, it is shown once
        if ((!BootCfg::Read(&bs) || (bs.flags & BootCfg::F_PANIC_LAST)) && KPanicLog::TakePanicNotice(prec, sizeof(prec))) FaultScreen::NoteStop(Recovery::Describe(prec, false));
    }
    if (KernelPanic::ScanCrashDumpAtBoot()) {
        RuntimeLog::LogCrash("recovered minidump from previous boot panic",
                             "see " KP_LOG_CRASH_DIR);
        // name the stop code; Recovery's "Fix last issue" has the rest.
        static char rec_msg[96];
        {
            char code[16];
            KScreen::PanicStopCode(KernelPanic::LastRecoveredStopCode(), code);
            int p = 0;
            const char* a = "Stop code ";
            while (*a) rec_msg[p++] = *a++;
            for (int i = 0; code[i]; i++) rec_msg[p++] = code[i];
            a = ". Details: Settings > System > Recovery.";
            while (*a && p < 94) rec_msg[p++] = *a++;
            rec_msg[p] = 0;
        }
        if (FaultScreen::On() && !boot_recovery && !boot_cli) {
            if (!FaultScreen::Noted()) FaultScreen::NoteStop(Recovery::Describe(nullptr, false));
        } else NotificationManager::Post("Kurono restarted after a problem", rec_msg,
                                  NotificationManager::ICON_WARNING, 8000);
    }

    // uiconfig must be initialized before any ui subsystem reads colors/sizes.
    // it writes /etc/kurono/ui.conf with defaults on first boot.
    SerialLogger::Log("[UIConfig] Init...\r\n");
    UIConfig::Init();
    // do not disturb, quiet hours and history settings (ui.dnd*) are loaded here, so the
    // control center's Focus tile and every post see the same state.
    NotificationManager::LoadSettings();
    // universal search: config keys, builtin apps, recents, the "searchidx"
    // worker. KVFS and ui.conf are up here; the worker itself only runs after
    // the scheduler starts.
    SearchIndex::Init();
    Osd::LoadSettings();
    // battery: the persisted 24 h history (after KVFS) and the saver's ui.conf
    // settings. kurono.battfake=PCT[,drain_pct_per_min[,charging]] installs a
    // fake source for QEMU/tests; without the flag the KLD file source stays.
    //
    BatteryHistory::Init();
    PowerSaver::LoadSettings();
    {   // kurono.battcrit=N: this boot's critical action only (screenshot aid).
        char bc[16];
        if (boot_get_value(boot_cmdline, "kurono.battcrit", bc, (int)sizeof(bc))) {
            int v = 0;
            // "shutdown" and "sleep" both start with 's': look at the second letter.
            if (bc[0] == 'd' || bc[0] == 'D' || (bc[0] == 's' && bc[1] == 'h') || (bc[0] == 'S' && bc[1] == 'H'))
                v = 2;                                         // shut down
            else if (bc[0] == 's' || bc[0] == 'S') v = 1;      // sleep
            else { int i = 0; while (bc[i] >= '0' && bc[i] <= '9') { v = v * 10 + (bc[i] - '0'); i++; } }
            PowerSaver::SetCriticalActionBoot(v <= 0 ? PowerSaver::CRIT_NONE
                                            : v == 1 ? PowerSaver::CRIT_SLEEP
                                                     : PowerSaver::CRIT_SHUTDOWN);
        }
    }
    {
        char bf[48];
        if (boot_get_value(boot_cmdline, "kurono.battfake", bf, (int)sizeof(bf))) {
            int pct = 0, drain = 0, i = 0;
            while (bf[i] >= '0' && bf[i] <= '9') { pct = pct * 10 + (bf[i] - '0'); i++; }
            bool chg = false;
            if (bf[i] == ',') {
                i++;
                while (bf[i] >= '0' && bf[i] <= '9') { drain = drain * 10 + (bf[i] - '0'); i++; }
                if (bf[i] == ',') { i++; chg = (bf[i] == '1' || bf[i] == 'c' || bf[i] == 't'); }
            }
            Battery::SetFake(pct, drain, chg);
            SerialLogger::Log("[batt] fake source (kurono.battfake)\r\n");
        }
    }
    // the first-boot setup's answers that live in ui.conf and are applied at
    // boot: the pc's name, and the time zone. `clock.tz` names a real IANA
    // zone ("America/Denver"); a ui.conf from before real zones only has
    // `clock.tz_minutes` + `clock.dst`, which keep working as a manual offset.
    TimeManager::SetTimezoneMinutes(UIConfig::Int("clock.tz_minutes", 0));
    TimeManager::EnableDST(UIConfig::Bool("clock.dst", false));
    {
        const char* tz = UIConfig::Str("clock.tz", "");
        // kurono.tz=ZONE overrides ui.conf for a test boot (the dst edge rig);
        // it is not saved, so the next boot is the user's zone again.
        char tzflag[48];
        if (boot_get_value(boot_cmdline, "kurono.tz", tzflag, (int)sizeof(tzflag))) {
            if (!TimeManager::SetZone(tzflag))
                SerialLogger::Log("[tz] kurono.tz names an unknown zone, keeping the saved one\r\n");
        } else if (tz && tz[0] && !TimeManager::SetZone(tz))
            SerialLogger::Log("[tz] ui.conf names an unknown zone, keeping the offset\r\n");
        else if (!tz || !tz[0])
            TimeManager::SyncKlsZone();   // manual offset: publish it for Linux too
    }
    if (boot_has_token(boot_cmdline, "kurono.tztest=1") || boot_has_token(boot_cmdline, "kurono.tztest"))
        tztest_run();
    // clock service: load persisted alarms/timers/world clock and report the
    // alarms that fell in the powered-off window. (clock-ds)
    AlarmService::Init();
    // Settings > Storage: the disk write guard switch (ui.conf disk.guard); a
    // kurono.diskguard= boot option wins (drivers/diskguard.h)
    DiskGuard::ApplySaved();
    AdminGate::LoadSaved();   // Settings: ask before changes to the system
    // Settings > System > Date & time: the internet clock switch; kurono.ntp=0 still wins
    if (!UIConfig::Bool("clock.ntp", true)) Sntp::g_enabled = false;
    {
        const char* hn = UIConfig::Str("system.hostname", "kurono");
        KLSConfig* kc = KLS::GetConfig();
        if (kc && hn && hn[0]) {
            int i = 0;
            for (; hn[i] && i < (int)sizeof(kc->hostname) - 1; i++) kc->hostname[i] = hn[i];
            kc->hostname[i] = 0;
        }
    }
    // the saved external panel timing lives in ui.conf, which is only readable
    // after KVFS + the data disk are up; relight pipe b now (still before the
    // desktop starts). IntelModeset::Boot lit the default 60 hz.
    if (IntelModeset::ApplySavedRate()) FramePacer::OutputsChanged();
    // themes before the kss tokens read them. kurono.theme= / kurono.appearance= are
    // this boot only
    {
        char tv[24];
        if (boot_get_value(boot_cmdline, "kurono.theme", tv, (int)sizeof(tv)))
            UIConfig::Set("ui.theme", tv, false);
        if (boot_get_value(boot_cmdline, "kurono.appearance", tv, (int)sizeof(tv)))
            UIConfig::Set("ui.appearance", tv, false);
        if (boot_get_value(boot_cmdline, "kurono.themetest", tv, (int)sizeof(tv))) {
            int n = 0;
            for (int i = 0; tv[i] >= '0' && tv[i] <= '9'; i++) n = n * 10 + (tv[i] - '0');
            Theme::StartTest(n);
        }
    }
    Theme::Init();
    {
        char list[64], only[64], ms[8];
        boot_get_value(boot_cmdline, "kurono.themetour", list, (int)sizeof(list));
        boot_get_value(boot_cmdline, "kurono.themetour.scenes", only, (int)sizeof(only));
        boot_get_value(boot_cmdline, "kurono.themetour.ms", ms, (int)sizeof(ms));
        int hold = 0;
        for (const char* p = ms; *p >= '0' && *p <= '9'; ++p) hold = hold * 10 + *p - '0';
        ThemeTour::Configure(list, only, hold);
    }
    // seed the kss theme tokens from ui.conf (defaults to the black/grey palette).
    KSS::Init();
    // build the kss stylesheet layer (named rules + transitions + keyframes) from
    // the theme; this is what the kj interpreter binds to for scripted styling.
    KSS::Sheet::Init();

    // apply persisted accessibility settings to the runtime layers
    Graphics::SetColorFilter(UIConfig::Int("a11y.color_filter", 0));
    Graphics::SetHighContrast(UIConfig::Int("a11y.high_contrast", 0) != 0);
    Keyboard::SetStickyKeys(UIConfig::Int("a11y.sticky_keys", 0) != 0);
    Keyboard::SetSlowKeys(UIConfig::Int("a11y.slow_keys", 0) ? 250 : 0);
    Keyboard::SetBounceKeys(UIConfig::Int("a11y.bounce_keys", 0) ? 200 : 0);
    Keyboard::SetScreenReader(UIConfig::Int("a11y.screen_reader", 0) != 0);

    SerialLogger::Log("[Shell] Init...\r\n");
    KuronoShell::Init();
    KuronoShell shell_instance;   // trivial object - all methods are static

    SerialLogger::Log("[LinuxCmds] Register...\r\n");
    LinuxCmds::RegisterAll(&shell_instance);

    if (!boot_emergency) {
        SerialLogger::Log("[WindowsCmds] Register...\r\n");
        WindowsCmds::RegisterAll(&shell_instance);
    }

    if (boot_emergency) {
        KVFS::Mkdirs("/home/user/Documents");
        KVFS::Mkdirs("/home/user/Desktop");
        KVFS::Mkdirs("/usr/bin");
        KVFS::Mkdirs("/etc");
        KVFS::Mkdirs("/tmp");
        KVFS::Mkdirs("/var/log");
        KVFS::WriteString("/etc/hostname", "kurono-emergency");
        KVFS::WriteString("/etc/os-release", "Kurono Emergency Kernel\nMODE=emergency\n");
        KVFS::Mkdirs(KP_LOG_DIR);
        KVFS::WriteString(KP_LOG_DIR "/emergency.txt",
            "Kurono emergency mode\n"
            "Commands:\n"
            "  help\n"
            "  ls /system\n"
            "  cat /system/boot/boot.log\n"
            "  tail -n 40 /system/logs/system.log\n"
            "  dmesg\n"
            "  reboot\n");
        SerialLogger::Log("[Emergency] Initializing keyboard/input\r\n");
        Keyboard::Init();
        Keyboard::InitUSB();
        InputManager::Init();
        RuntimeLog::LogBoot("emergency recovery shell ready");
        RuntimeLog::LogSystem("kernel", "entered emergency recovery mode");
        emergency_run_shell();
    }

    SerialLogger::Log("[KEN] Init...\r\n");
    KEN::Init();

    // ksa isolation self-test (kurono.ksa.test): prove the main os has no
    // page-table mapping into the isolated prompt region and that the verdict
    // only crosses via the read-only channel. logs KSA-SELFTEST lines to
    // serial. headless-verifiable; does not gate normal boot.
    if (boot_ksa_test) {
        SerialLogger::Log("[KSA] running boot self-test...\r\n");
        bool ksa_ok = KSA::SelfTest();
        SerialLogger::Log(ksa_ok ? "[KSA] self-test PASS\r\n" : "[KSA] self-test FAIL\r\n");
        bool pol_ok = KEN::PolicySelfTest();
        SerialLogger::Log(pol_ok ? "[KSA] policy self-test PASS\r\n" : "[KSA] policy self-test FAIL\r\n");
    }

    SerialLogger::Log("[PackageManager] Init...\r\n");
    PackageManager::Init();
    PackageManager::RegisterCommands(&shell_instance);
    // `wifi` and `kls` were written but never registered
    WiFi::RegisterCommands(&shell_instance);
    KLS::RegisterShellCommands(&shell_instance);

    SerialLogger::Log("[GpuDriverInstaller] Init...\r\n");
    GpuDriverInstaller::Init();

    SerialLogger::Log("[Python] Init mini interpreter...\r\n");
    PythonInterp::Init();
    PythonInterp::RegisterShellCommands(&shell_instance);

    // kj (kurono javascript): register the `kj`/`node` shell commands.
    SerialLogger::Log("[KJ] Init interpreter...\r\n");
    KJ::Init();
    KJ::RegisterShellCommands(&shell_instance);

    SerialLogger::Log("[Userspace] Init ring-3 runtime...\r\n");
    LinuxSyscall::Init();
    Userspace::Init();
    // udf: the ring-3 user driver framework. brought up after the syscall path so
    // SYS_UDF_CALL can route into the kernel UDFProxy.
    UDF::Init();
    // the native drivers have their buffers: the rest goes above 4 gb from here on. not with a
    // usb controller that takes 32 bit addresses only, its buffers come from the heap.
    if (!UsbDma32Only()) PMM::PreferHigh();
    KldBroker::Init();
    {   // tests: kurono.kld.dma32=1 keeps every device buffer below 4 gb, kurono.kld.dmarefuse=N
        // refuses every Nth 256 kb piece
        char v[12]; uint32_t nth = 0;
        if (boot_get_value(boot_cmdline, "kurono.kld.dmarefuse", v, sizeof(v)))
            for (int i = 0; v[i] >= '0' && v[i] <= '9' && nth < 100000; i++) nth = nth * 10 + (uint32_t)(v[i] - '0');
        KldBroker::SetDmaTest(boot_has_token(boot_cmdline, "kurono.kld.dma32=1"), nth);
        nth = 0;
        if (boot_get_value(boot_cmdline, "kurono.kld.linerate", v, sizeof(v)))
            for (int i = 0; v[i] >= '0' && v[i] <= '9' && nth < 100000; i++) nth = nth * 10 + (uint32_t)(v[i] - '0');
        KldBroker::SetLineRate(nth);
    }
    // kurono.kld.lowtest=1 fills the memory first, then asks for low buffers like a driver
    if (boot_has_token(boot_cmdline, "kurono.kld.lowtest=1")) KldBroker::LowMemSelfTest();
    // kurono.kld.asgonetest=1: dead-container address space refusal self-test.
    if (boot_has_token(boot_cmdline, "kurono.kld.asgonetest=1")) KldBroker::AsGoneSelfTest();
    // kurono.kld.scaletest=1: the H2 vector pool and grown tables self-test.
    if (boot_has_token(boot_cmdline, "kurono.kld.scaletest=1")) KldBroker::ScaleSelfTest();
    {
        char v[8]; uint32_t n = 0;
        if (boot_get_value(boot_cmdline, "kurono.kld.linebudget", v, sizeof(v)))
            for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) n = n * 10 + (uint32_t)(v[i] - '0');
        KldBroker::SetLineBudget(n);
    }
    if (EmbeddedUserprogs::HasHello()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/hello",
                        EmbeddedUserprogs::HelloData(),
                        EmbeddedUserprogs::HelloSize());
        SerialLogger::Log("[Userspace] /usr/bin/hello registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::HelloSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    if (EmbeddedUserprogs::HasHelloX64()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/hello_x64",
                        EmbeddedUserprogs::HelloX64Data(),
                        EmbeddedUserprogs::HelloX64Size());
        SerialLogger::Log("[Userspace] /usr/bin/hello_x64 registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::HelloX64Size());
        SerialLogger::Log(" bytes)\r\n");
    }
    if (EmbeddedUserprogs::HasMuslHello()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/mhello",
                        EmbeddedUserprogs::MuslHelloData(),
                        EmbeddedUserprogs::MuslHelloSize());
        SerialLogger::Log("[Userspace] /usr/bin/mhello registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::MuslHelloSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // register the embedded musl-static ffmpeg so it is runnable from the
    // shell ("ffmpeg ...") and the boot smoke test.
    if (EmbeddedUserprogs::FfmpegLinked()) {   // on-demand copies register on first use
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFileStatic("/usr/bin/ffmpeg",
                        EmbeddedUserprogs::FfmpegData(),
                        EmbeddedUserprogs::FfmpegSize());
        SerialLogger::Log("[Userspace] /usr/bin/ffmpeg registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::FfmpegSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // register the raw-protocol wl_shm wayland client so `wltest` can prove the
    // compositor's shared-memory render path end to end.
    if (EmbeddedUserprogs::HasWlShmTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/wl_shm_test",
                        EmbeddedUserprogs::WlShmTestData(),
                        EmbeddedUserprogs::WlShmTestSize());
        SerialLogger::Log("[Userspace] /usr/bin/wl_shm_test registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::WlShmTestSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // register the pthreads smoke test so `pthtest` can prove CLONE_THREAD +
    // futex (mutex serialisation + pthread_join).
    if (EmbeddedUserprogs::HasPthreadTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/pthread_test",
                        EmbeddedUserprogs::PthreadTestData(),
                        EmbeddedUserprogs::PthreadTestSize());
        SerialLogger::Log("[Userspace] /usr/bin/pthread_test registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::PthreadTestSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // L2 mmap hole reuse test: `mmapreuse [t1|t2|t3|all]` from the shell.
    if (EmbeddedUserprogs::HasMmapReuseTest()) {
        KVFS::Mkdirs("/usr/bin");
        // registered silently: the dev test must not add a line to the default
        // boot log (the L2 gate compares it byte for byte with main).
        KVFS::WriteFile("/usr/bin/mmap_reuse_test",
                        EmbeddedUserprogs::MmapReuseTestData(),
                        EmbeddedUserprogs::MmapReuseTestSize());
    }
    // register the signal-delivery self-test so it can prove real syscall-boundary
    // signal delivery (rt_sigaction/procmask/sigreturn + kill). runs from the shell
    // or an [aptest]-style launch; prints "SIGTEST PASS" to com1 on success.
    if (EmbeddedUserprogs::HasSignalTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/signal_test",
                        EmbeddedUserprogs::SignalTestData(),
                        EmbeddedUserprogs::SignalTestSize());
        SerialLogger::Log("[Userspace] /usr/bin/signal_test registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::SignalTestSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // interruptible-sleep self-test (nanosleep/usleep/clock_nanosleep timing,
    // SIGALRM EINTR + rem, ignored alarm, EINVAL, and 3 concurrent threads).
    if (EmbeddedUserprogs::HasSleepTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/sleeptest",
                        EmbeddedUserprogs::SleepTestData(),
                        EmbeddedUserprogs::SleepTestSize());
        SerialLogger::Log("[Userspace] /usr/bin/sleeptest registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::SleepTestSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // xdg-open for linux programs
    if (_binary_xdgopen_elf_start) {
        uint32_t n = (uint32_t)(_binary_xdgopen_elf_end - _binary_xdgopen_elf_start);
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/xdg-open", _binary_xdgopen_elf_start, n);
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/xdg-open", _binary_xdgopen_elf_start, n);
    }
    // close-on-exec + unix socket table self-test, run by `fdtest`.
    if (EmbeddedUserprogs::HasFdTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/fdtest", EmbeddedUserprogs::FdTestData(), EmbeddedUserprogs::FdTestSize());
        // a linux execve of /usr/bin/x resolves to the kvfs /system/bin/x.
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/fdtest", EmbeddedUserprogs::FdTestData(), EmbeddedUserprogs::FdTestSize());
    }
    // register the KLD driver container. this is an UNMODIFIED upstream linux
    // e1000e driver linked against the lx_emul shim, running as an ordinary
    // Kurono userspace process. the kernel links none of it.
    if (EmbeddedUserprogs::KldE1000eLinked()) {   // on-demand copies register on first use
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/kld-e1000e",
                        EmbeddedUserprogs::KldE1000eData(),
                        EmbeddedUserprogs::KldE1000eSize());
        SerialLogger::Log("[Userspace] /usr/bin/kld-e1000e registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::KldE1000eSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // the embedded tools below live in the kernel image for the whole session:
    // borrow them instead of copying each into the kernel heap (busybox alone
    // was two 2 mb copies). kurono.kvfs.copybins=1 copies them like before.
    const bool copybins = boot_has_token(boot_cmdline, "kurono.kvfs.copybins=1");
    // user programs and assets not linked into this kernel (git, bash, curl, musl
    // libc, the kui apps, icu ...) become lazy nodes over their KURONO root files;
    // kurono.kasset.lazy=0 loads each whole file at registration like before.
    if (boot_has_token(boot_cmdline, "kurono.kasset.lazy=0")) KAsset::SetLazy(false);
    SetupScreen::RegisterClips();   // the installer kernel's setup clips, no copy
    if (boot_has_token(boot_cmdline, "kurono.cliphist=0")) ClipboardUI::Disable();
    if (boot_has_token(boot_cmdline, "kurono.emojibench=1")) EmojiKernel::Bench();
    auto reg_bin = [copybins](const char* path, const void* data, uint32_t len) -> int {
        return copybins ? KVFS::WriteFile(path, data, len) : KVFS::WriteFileStatic(path, data, len);
    };
    // live wallpaper daemon (run on demand by the livewp supervisor).
    if (EmbeddedUserprogs::HasKwallpaperd()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/kwallpaperd", EmbeddedUserprogs::KwallpaperdData(), EmbeddedUserprogs::KwallpaperdSize());
    }
    // the threads a linux guest's cpus run on (virt/vcpu_run.cpp).
    if (EmbeddedUserprogs::HasKvcpud()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/kvcpud", EmbeddedUserprogs::KvcpudData(), EmbeddedUserprogs::KvcpudSize());
    }
    PrintService::Install();   // kprintd, lp and friends
    KCastService::Install();   // kcastd and its runtime pack
    // ring-3 audio daemon binary (only run with kurono.r3audio=1).
    if (EmbeddedUserprogs::HasAudiod()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/audiod",
                        EmbeddedUserprogs::AudiodData(),
                        EmbeddedUserprogs::AudiodSize());
        SerialLogger::Log("[Userspace] /usr/bin/audiod registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::AudiodSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // audio control tool: kaudio restart|stop|status writes the command to
    // /dev/kaudio, the audio-named kshell channel. /system/bin is the PATH
    // entry a ring-3 shell and claude's bash already have.
    if (EmbeddedUserprogs::HasKaudio()) {
        KVFS::Mkdirs("/system/bin");
        reg_bin("/system/bin/kaudio",
                        EmbeddedUserprogs::KaudioData(),
                        EmbeddedUserprogs::KaudioSize());
        KVFS::Chmod("/system/bin/kaudio", 0755);
        SerialLogger::Log("[Userspace] /system/bin/kaudio registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::KaudioSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // register the user-pointer validation regression test. kurono.uatest=1 runs
    // it headless; it passes kernel addresses into syscalls and PASSes only if
    // they are rejected with -EFAULT.
    if (EmbeddedUserprogs::HasUaTest()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/uatest",
                        EmbeddedUserprogs::UaTestData(),
                        EmbeddedUserprogs::UaTestSize());
        SerialLogger::Log("[Userspace] /usr/bin/uatest registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::UaTestSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    if (EmbeddedUserprogs::HasKenTest()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/kentest",
                        EmbeddedUserprogs::KenTestData(),
                        EmbeddedUserprogs::KenTestSize());
        SerialLogger::Log("[Userspace] /usr/bin/kentest registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::KenTestSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    if (EmbeddedUserprogs::HasBtKeyTest()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/btkeytest",
                        EmbeddedUserprogs::BtKeyTestData(),
                        EmbeddedUserprogs::BtKeyTestSize());
    }
    // register the parallel tree-walk regression (kurono.findtest=1) at both the
    // vfs and the linux-visible path, so the runner and a ring-3 shell can run it.
    if (EmbeddedUserprogs::HasFindtest()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/findtest",
                        EmbeddedUserprogs::FindtestData(),
                        EmbeddedUserprogs::FindtestSize());
        KVFS::Mkdirs("/system/bin");
        reg_bin("/system/bin/findtest",
                        EmbeddedUserprogs::FindtestData(),
                        EmbeddedUserprogs::FindtestSize());
        SerialLogger::Log("[Userspace] /usr/bin/findtest registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::FindtestSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // register the census churn workload (kurono.churn=1).
    if (_binary_churn_elf_start && _binary_churn_elf_end &&
        +_binary_churn_elf_end > +_binary_churn_elf_start) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/churn", _binary_churn_elf_start,
                        (uint32_t)(_binary_churn_elf_end - _binary_churn_elf_start));
        // the linux layer resolves /usr/bin/X to /system/bin/X, so the workload's
        // own execs look there.
        KVFS::Mkdirs("/system/bin");
        reg_bin("/system/bin/churn", _binary_churn_elf_start,
                        (uint32_t)(_binary_churn_elf_end - _binary_churn_elf_start));
        if (EmbeddedUserprogs::HasDyntest())
            reg_bin("/system/bin/dyntest", EmbeddedUserprogs::DyntestData(),
                            EmbeddedUserprogs::DyntestSize());
    }
    // register the ring-3 memory fill test (kurono.memtest=1).
    if (_binary_memtest_elf_start && _binary_memtest_elf_end &&
        +_binary_memtest_elf_end > +_binary_memtest_elf_start) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/memtest", _binary_memtest_elf_start,
                        (uint32_t)(_binary_memtest_elf_end - _binary_memtest_elf_start));
    }
    // register the over-RAM anon fill gate (kurono.kmemalloc=1).
    if (_binary_kmemalloc_elf_start && _binary_kmemalloc_elf_end &&
        +_binary_kmemalloc_elf_end > +_binary_kmemalloc_elf_start) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/kmemalloc", _binary_kmemalloc_elf_start,
                        (uint32_t)(_binary_kmemalloc_elf_end - _binary_kmemalloc_elf_start));
    }
    // register the wait4/exit stress (kurono.echildtest=1) at both paths: the
    // test execs itself, and the linux layer resolves /usr/bin/X to /system/bin.
    if (_binary_echildtest_elf_start && _binary_echildtest_elf_end &&
        +_binary_echildtest_elf_end > +_binary_echildtest_elf_start) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/echildtest", _binary_echildtest_elf_start,
                        (uint32_t)(_binary_echildtest_elf_end - _binary_echildtest_elf_start));
        KVFS::Mkdirs("/system/bin");
        reg_bin("/system/bin/echildtest", _binary_echildtest_elf_start,
                        (uint32_t)(_binary_echildtest_elf_end - _binary_echildtest_elf_start));
    }
    if (_binary_vforkexectest_elf_start && _binary_vforkexectest_elf_end &&
        +_binary_vforkexectest_elf_end > +_binary_vforkexectest_elf_start) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/vforkexectest", _binary_vforkexectest_elf_start,
                        (uint32_t)(_binary_vforkexectest_elf_end - _binary_vforkexectest_elf_start));
    }
    // register the concurrent ext4 stress (kurono.ext4test=1).
    if (_binary_ext4test_elf_start && _binary_ext4test_elf_end &&
        +_binary_ext4test_elf_end > +_binary_ext4test_elf_start) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/ext4test", _binary_ext4test_elf_start,
                        (uint32_t)(_binary_ext4test_elf_end - _binary_ext4test_elf_start));
        KVFS::Mkdirs("/system/bin");
        reg_bin("/system/bin/ext4test", _binary_ext4test_elf_start,
                        (uint32_t)(_binary_ext4test_elf_end - _binary_ext4test_elf_start));
    }
    // registers the /dev/kshell gate. kurono.kshtest=1 runs it headless. It is the regression
    // test for the rescue command channel, mainly for the kernel-side whitelist that must refuse
    // destructive commands.
    if (EmbeddedUserprogs::HasKshTest()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/kshtest",
                        EmbeddedUserprogs::KshTestData(),
                        EmbeddedUserprogs::KshTestSize());
        SerialLogger::Log("[Userspace] /usr/bin/kshtest registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::KshTestSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // register the ai recovery client + its optional baked api key.
    // kurono.dsai=1 runs it headless against a fixed prompt. the key is only
    // present when the image was built with DSAI_KEY_FILE pointing at a real
    // file; NEVER log its contents, only its length.
    if (EmbeddedUserprogs::HasBusybox()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/busybox",
                        EmbeddedUserprogs::BusyboxData(),
                        EmbeddedUserprogs::BusyboxSize());
        KVFS::Chmod("/usr/bin/busybox", 0755);
        SerialLogger::Log("[Userspace] /usr/bin/busybox registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::BusyboxSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    if (EmbeddedUserprogs::HasDsai()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/dsai",
                        EmbeddedUserprogs::DsaiData(),
                        EmbeddedUserprogs::DsaiSize());
        SerialLogger::Log("[Userspace] /usr/bin/dsai registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::DsaiSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // kpkg's https downloader (kpkg install claude).
    if (EmbeddedUserprogs::HasKfetch()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/kfetch",
                        EmbeddedUserprogs::KfetchData(),
                        EmbeddedUserprogs::KfetchSize());
        SerialLogger::Log("[Userspace] /usr/bin/kfetch registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::KfetchSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // the linux setup's package checker (system/linux_get.cpp)
    if (EmbeddedUserprogs::HasKapk()) {
        KVFS::Mkdirs("/usr/bin");
        reg_bin("/usr/bin/kapk", EmbeddedUserprogs::KapkData(), EmbeddedUserprogs::KapkSize());
        SerialLogger::Log("[Userspace] /usr/bin/kapk registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::KapkSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    if (EmbeddedUserprogs::HasDsaiKey()) {
        // guest /etc/X translates to kvfs /system/etc/X (see the path table in
        // linux_syscall.cpp), so writing plain /etc leaves it invisible to ring 3.
        KVFS::Mkdirs("/system/etc");
        KVFS::WriteFile("/system/etc/deepseek.key",
                        EmbeddedUserprogs::DsaiKeyData(),
                        EmbeddedUserprogs::DsaiKeySize());
        SerialLogger::Log("[Userspace] /etc/deepseek.key installed (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::DsaiKeySize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // unpack the recovery toolbox (ntfsprogs, e2fsprogs, dosfstools, testdisk,
    // photorec, chntpw, busybox) into /system/bin, which is what a linux
    // program sees as /usr/bin and /bin.
    if (EmbeddedUserprogs::HasRecoveryTools()) {
        KVFS::Mkdirs("/system/bin");
        // when the tar is a file on the KURONO partition, unpack it lazily: read
        // only each member's header and back the member by its slice of the
        // on-disk archive, instead of loading 10.5 mb and copying ~12.7 mb of
        // members into the heap. kurono.rtools.lazy=0 reverts to the copy path.
        bool lazy_tools = !EmbeddedUserprogs::RecoveryToolsEmbedded() &&
                          !boot_has_token(boot_cmdline, "kurono.rtools.lazy=0");
        bool ok;
        if (lazy_tools) {
            ok = extract_tar_root_lazy("RTOOLS  TAR", "/system/bin");
        } else {
            ok = PackageManager::ExtractTar(
                (const char*)EmbeddedUserprogs::RecoveryToolsData(),
                (int)EmbeddedUserprogs::RecoveryToolsSize(), "/system/bin");
        }
        KAsset::Release("RTOOLS  TAR");   // unpacked: drop the 10 mb tar (no-op if linked in)
        // the toolbox's busybox is byte-identical to the built-in one: point the
        // unpacked copy back at the kernel image and free its 2 mb heap copy.
        if (ok && !copybins && EmbeddedUserprogs::HasBusybox()) {
            KVFSNode* bn = KVFS::Resolve("/system/bin/busybox");
            uint32_t bsz = (uint32_t)EmbeddedUserprogs::BusyboxSize();
            if (bn && bn->content && bn->content_capacity && bn->size == bsz &&
                __builtin_memcmp(bn->content, EmbeddedUserprogs::BusyboxData(), bsz) == 0)
                KVFS::WriteFileStatic("/system/bin/busybox", EmbeddedUserprogs::BusyboxData(), bsz);
        }
        SerialLogger::Log("[Userspace] recovery toolbox ");
        SerialLogger::Log(ok ? "unpacked (" : "UNPACK FAILED (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::RecoveryToolsSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // the recovery toolbox is on-demand now, so /system/bin/busybox falls back to the
    // built-in one. only install it if the blob really is busybox.
    auto blob_is_busybox = [](const uint8_t* d, uint32_t n) -> bool {
        static const char tag[] = "BusyBox v";
        const uint32_t tl = sizeof(tag) - 1;
        for (uint32_t i = 0; d && i + tl <= n; i++) {
            uint32_t k = 0;
            while (k < tl && d[i + k] == (uint8_t)tag[k]) k++;
            if (k == tl) return true;
        }
        return false;
    };
    if (!KVFS::Exists("/system/bin/busybox") && EmbeddedUserprogs::HasBusybox() &&
        !blob_is_busybox(EmbeddedUserprogs::BusyboxData(), EmbeddedUserprogs::BusyboxSize())) {
        SerialLogger::Log("[Userspace] built-in busybox.elf is not busybox (no \"BusyBox v\" tag): not installed as /system/bin/busybox\r\n");
    } else if (!KVFS::Exists("/system/bin/busybox") && EmbeddedUserprogs::HasBusybox()) {
        KVFS::Mkdirs("/system/bin");
        reg_bin("/system/bin/busybox", EmbeddedUserprogs::BusyboxData(), EmbeddedUserprogs::BusyboxSize());
        KVFS::Chmod("/system/bin/busybox", 0755);
        SerialLogger::Log("[Userspace] no recovery toolbox: built-in busybox at /system/bin/busybox\r\n");
    }
    // every busybox applet plus the kurono built-ins (ksys/kdrv/kinit/audio...)
    // become names in /system/bin, which linux sees as /bin and /usr/bin.
    AgentTools::Install();
    ClaudeHost::CacheEnvFile();   // CLAUDE.ENV for claude started from any terminal
    OpenCodeHost::CacheEnvFile();   // OPENCODE.ENV provider keys
    { extern bool g_vfork_fix; if (boot_has_token(boot_cmdline, "kurono.vforkfix=0")) g_vfork_fix = false; }
    { extern bool g_exit_wait; if (boot_has_token(boot_cmdline, "kurono.exitwait=0")) g_exit_wait = false; }
    { extern bool g_futex_sig; if (boot_has_token(boot_cmdline, "kurono.futexsig=0")) g_futex_sig = false; }
    { extern bool g_zcopy_einval; if (boot_has_token(boot_cmdline, "kurono.zcopy=old")) g_zcopy_einval = false; }
    { extern bool g_symlink_old; if (boot_has_token(boot_cmdline, "kurono.symlinks=old")) g_symlink_old = true; }
    { extern bool g_getdents_nodots; if (boot_has_token(boot_cmdline, "kurono.getdents=nodots")) g_getdents_nodots = true; }
    { extern bool g_sigchld; if (boot_has_token(boot_cmdline, "kurono.sigchld=0")) g_sigchld = false; }
    { extern bool g_sigsus_yield; if (boot_has_token(boot_cmdline, "kurono.sigsusyield=0")) g_sigsus_yield = false; }
    { extern bool g_pipe_block; if (boot_has_token(boot_cmdline, "kurono.pipeblock=0")) g_pipe_block = false; }
    { extern bool g_pgrp_zombies; if (boot_has_token(boot_cmdline, "kurono.pgrpzombie=0")) g_pgrp_zombies = false; }
    { extern bool g_pid_mono; if (boot_has_token(boot_cmdline, "kurono.pidmono=0")) g_pid_mono = false; }
    { extern bool g_umask_on; if (boot_has_token(boot_cmdline, "kurono.umask=0")) g_umask_on = false; }
    { extern bool g_exit_pending_sig; if (boot_has_token(boot_cmdline, "kurono.exitsig=0")) g_exit_pending_sig = false; }
    {   // kurono.vm.pt=BB:DD.F[,...]: pci functions kept for vm kurono guests
        // kurono.vm.gpu=nvidia: the nvidia dgpu goes to the debian guest (it implies
        // kurono.vm.ptgpu=1, the opt-in that lets an nvidia function be reserved);
        // kurono.vm.ptflr=0: no function level reset when the guest lets go
        char pt[64], gv[16];
        bool gpu = boot_get_value(boot_cmdline, "kurono.vm.gpu", gv, sizeof(gv)) && gv[0] == 'n';
        if (gpu || boot_has_token(boot_cmdline, "kurono.vm.ptgpu=1")) PCIPassthrough::SetGpuOptIn(true);
        if (boot_has_token(boot_cmdline, "kurono.vm.ptflr=0")) PCIPassthrough::SetResetOnDetach(false);
        if (boot_get_value(boot_cmdline, "kurono.vm.pt", pt, sizeof(pt))) PCIPassthrough::ParseReserveList(pt);
        if (gpu) PCIPassthrough::ReserveNvidiaGpu();
        // the acpi power-on of the dgpu's root port runs once the scheduler is
        // up (it needs the kld-acpi container); safe start skips it
        if (gpu && !boot_safe && !boot_has_token(boot_cmdline, "kurono.vm.gpupower=0")) boot_gpupower = true;
    }
    {   // kurono.dbgwatch=<hex va>[,<hex va>]: hardware write watchpoints
        char dw[48];
        if (boot_get_value(boot_cmdline, "kurono.dbgwatch", dw, sizeof(dw))) {
            uint64_t v[2] = { 0, 0 }; int k = 0;
            for (int i = 0; dw[i] && k < 2; i++) {
                char c = dw[i];
                if (c == ',') { k++; continue; }
                if (c == 'x' || c == 'X') { v[k] = 0; continue; }
                int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
                if (d >= 0) v[k] = v[k] * 16 + (uint64_t)d;
            }
            DbgWatch::Arm(v[0], v[1]);
        }
    }
    // (see irqlat_runner_entry above for the launcher.)
    // register the kld network a/b bench (kurono.kld.bench=1).
    if (EmbeddedUserprogs::HasKldBench()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/kldnetbench", EmbeddedUserprogs::KldBenchData(), EmbeddedUserprogs::KldBenchSize());
    }
    // register the cpu scaling probe (kurono.smpscale).
    if (EmbeddedUserprogs::HasSmpScale()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/smpscale", EmbeddedUserprogs::SmpScaleData(), EmbeddedUserprogs::SmpScaleSize());
    }
    // ring-3 busy load for the freeze test
    if (EmbeddedUserprogs::HasFreezeBusy()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/freezebusy", EmbeddedUserprogs::FreezeBusyData(), EmbeddedUserprogs::FreezeBusySize());
    }
    // registers the userspace wake-latency probe. kurono.irqlat runs it headless, and it prints
    // [irqlat] lines to com1.
    if (EmbeddedUserprogs::HasIrqLat()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/irqlat",
                        EmbeddedUserprogs::IrqLatData(),
                        EmbeddedUserprogs::IrqLatSize());
        SerialLogger::Log("[Userspace] /usr/bin/irqlat registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::IrqLatSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // register the parked-poll cost probe. kurono.pollrestart=N runs it headless
    // and it prints [pollrestart] lines to com1.
    if (EmbeddedUserprogs::HasPollRestart()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/pollrestart",
                        EmbeddedUserprogs::PollRestartData(),
                        EmbeddedUserprogs::PollRestartSize());
        SerialLogger::Log("[Userspace] /usr/bin/pollrestart registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::PollRestartSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // per-syscall cost probe (kurono.sysbench=N); prints [sysbench] lines.
    if (EmbeddedUserprogs::HasSysBench()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/sysbench",
                        EmbeddedUserprogs::SysBenchData(),
                        EmbeddedUserprogs::SysBenchSize());
        SerialLogger::Log("[Userspace] /usr/bin/sysbench registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::SysBenchSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // register the posix_spawn static-elf64 repro. kurono.spawntest=1 runs it
    // headless; it prints [spawntest] lines to com1.
    if (EmbeddedUserprogs::HasSpawnTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/spawntest",
                        EmbeddedUserprogs::SpawnTestData(),
                        EmbeddedUserprogs::SpawnTestSize());
        SerialLogger::Log("[Userspace] /usr/bin/spawntest registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::SpawnTestSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    if (EmbeddedUserprogs::HasFpuStress()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/fpustress", EmbeddedUserprogs::FpuStressData(), EmbeddedUserprogs::FpuStressSize());
    }
    if (EmbeddedUserprogs::HasLoTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/lotest", EmbeddedUserprogs::LoTestData(), EmbeddedUserprogs::LoTestSize());
    }
    if (EmbeddedUserprogs::HasNlTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/nltest", EmbeddedUserprogs::NlTestData(), EmbeddedUserprogs::NlTestSize());
        KVFS::Mkdirs("/home/user");
        KVFS::WriteFile("/home/user/nltestB", EmbeddedUserprogs::NlTestData(), EmbeddedUserprogs::NlTestSize());
    }
    if (EmbeddedUserprogs::HasMicTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/mictest", EmbeddedUserprogs::MicTestData(), EmbeddedUserprogs::MicTestSize());
        KVFS::Mkdirs("/home/user");
        KVFS::WriteFile("/home/user/mictestB", EmbeddedUserprogs::MicTestData(), EmbeddedUserprogs::MicTestSize());
        KVFS::Chmod("/home/user/mictestB", 0755);
    }
        if (EmbeddedUserprogs::HasProcTest()) {
            KVFS::WriteFile("/usr/bin/proctest", EmbeddedUserprogs::ProcTestData(), EmbeddedUserprogs::ProcTestSize());
            KVFS::WriteFile("/system/bin/proctest", EmbeddedUserprogs::ProcTestData(), EmbeddedUserprogs::ProcTestSize());
        }
    if (EmbeddedUserprogs::HasOpenTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/opentest", EmbeddedUserprogs::OpenTestData(), EmbeddedUserprogs::OpenTestSize());
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/opentest", EmbeddedUserprogs::OpenTestData(), EmbeddedUserprogs::OpenTestSize());   // execve resolves here
    }
    if (_binary_kcasttest_elf_start && _binary_kcasttest_elf_end > _binary_kcasttest_elf_start) {
        uint32_t ksz = (uint32_t)(_binary_kcasttest_elf_end - _binary_kcasttest_elf_start);
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/kcasttest", _binary_kcasttest_elf_start, ksz);
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/kcasttest", _binary_kcasttest_elf_start, ksz);
    }
    if (EmbeddedUserprogs::HasShmTest()) {
        KVFS::WriteFile("/usr/bin/shmtest", EmbeddedUserprogs::ShmTestData(), EmbeddedUserprogs::ShmTestSize());
        KVFS::WriteFile("/system/bin/shmtest", EmbeddedUserprogs::ShmTestData(), EmbeddedUserprogs::ShmTestSize());
    }
    if (EmbeddedUserprogs::HasIpcTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/ipctest", EmbeddedUserprogs::IpcTestData(), EmbeddedUserprogs::IpcTestSize());
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/ipctest", EmbeddedUserprogs::IpcTestData(), EmbeddedUserprogs::IpcTestSize());
    }
    if (EmbeddedUserprogs::HasPulseFuzz()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/pulsefuzz", EmbeddedUserprogs::PulseFuzzData(), EmbeddedUserprogs::PulseFuzzSize());
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/pulsefuzz", EmbeddedUserprogs::PulseFuzzData(), EmbeddedUserprogs::PulseFuzzSize());
    }
    if (EmbeddedUserprogs::HasWlFuzz()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/wlfuzz", EmbeddedUserprogs::WlFuzzData(), EmbeddedUserprogs::WlFuzzSize());
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/wlfuzz", EmbeddedUserprogs::WlFuzzData(), EmbeddedUserprogs::WlFuzzSize());
    }
    if (EmbeddedUserprogs::HasDBusFuzz()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/dbusfuzz", EmbeddedUserprogs::DBusFuzzData(), EmbeddedUserprogs::DBusFuzzSize());
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/dbusfuzz", EmbeddedUserprogs::DBusFuzzData(), EmbeddedUserprogs::DBusFuzzSize());
    }
    if (EmbeddedUserprogs::HasLimeTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/limtest", EmbeddedUserprogs::LimeTestData(), EmbeddedUserprogs::LimeTestSize());
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/limtest", EmbeddedUserprogs::LimeTestData(), EmbeddedUserprogs::LimeTestSize());
    }
    if (EmbeddedUserprogs::HasStatxTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/statxtest", EmbeddedUserprogs::StatxTestData(), EmbeddedUserprogs::StatxTestSize());
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/statxtest", EmbeddedUserprogs::StatxTestData(), EmbeddedUserprogs::StatxTestSize());   // execve resolves here
    }
    if (EmbeddedUserprogs::HasDvTest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/dvtest", EmbeddedUserprogs::DvTestData(), EmbeddedUserprogs::DvTestSize());
        KVFS::Mkdirs("/system/bin");
        KVFS::WriteFile("/system/bin/dvtest", EmbeddedUserprogs::DvTestData(), EmbeddedUserprogs::DvTestSize());
    }
    // register the dynamic musl pie + its libc.so. this is the first real
    // exercise of ld-kurono's dynamic-load path (load a pie at the 64tb aslr
    // base, recurse into DT_NEEDED, relocate, run). the .so lands in a default
    // ld-kurono search path so the pie's DT_NEEDED (libc.musl-x86_64.so.1)
    // resolves. `dyntest` runs it from the shell.
    if (EmbeddedUserprogs::HasMuslLibc()) {
        KAsset::Deliver("MUSLLIBCSO ", _binary_musl_libc_so_start, _binary_musl_libc_so_end);
        // linked: borrowed from the image; pack build: a lazy MUSLLIBC.SO node
        KAsset::EnsureVfsFile("/system/lib/libc.musl-x86_64.so.1", "MUSLLIBCSO ",
                              _binary_musl_libc_so_start, _binary_musl_libc_so_end);
        // also seed it at the PT_INTERP path so ld-kurono resolves the exe's
        // program interpreter (/lib/ld-musl-x86_64.so.1) verbatim - musl's libc
        // IS the dynamic linker.
        KAsset::EnsureVfsFile("/lib/ld-musl-x86_64.so.1", "MUSLLIBCSO ",
                              _binary_musl_libc_so_start, _binary_musl_libc_so_end);
        {   // klkl, the linux filesystem drivers as a program (tools/lkl)
            extern const uint8_t _binary_klkl_elf_start[] __attribute__((weak));
            extern const uint8_t _binary_klkl_elf_end[] __attribute__((weak));
            KAsset::EnsureVfsFile("/usr/bin/klkl", "KLKL    ELF", _binary_klkl_elf_start, _binary_klkl_elf_end);
        }
        SerialLogger::Log("[Userspace] musl libc.so registered at /system/lib + /lib (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::MuslLibcSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    // the musl c++ runtime (alpine's libstdc++ + libgcc_s, the same files the
    // firefox package ships) for musl programs that link it dynamically, e.g.
    // opencode. root files LIBSTDC.SO and LIBGCCS.SO on the KURONO partition;
    // absent files are a no-op.
    {
        bool a = KAsset::EnsureVfsFile("/system/lib/libstdc++.so.6", "LIBSTDC SO ", nullptr, nullptr);
        bool b = KAsset::EnsureVfsFile("/system/lib/libgcc_s.so.1", "LIBGCCS SO ", nullptr, nullptr);
        if (a || b) {
            SerialLogger::Log("[Userspace] musl c++ runtime: libstdc++=");
            SerialLogger::LogDec(a ? 1 : 0);
            SerialLogger::Log(" libgcc_s=");
            SerialLogger::LogDec(b ? 1 : 0);
            SerialLogger::Log("\r\n");
        }
    }
    if (EmbeddedUserprogs::HasLibfoo()) {
        // dyntest's extra dependency. seeded in a default musl search dir
        // (LD_LIBRARY_PATH=/system/lib, set in the env ExecPIE passes) so musl's
        // linker resolves + file-backed-mmaps it.
        KVFS::Mkdirs("/system/lib");
        KVFS::WriteFile("/system/lib/libfoo.so",
                        EmbeddedUserprogs::LibfooData(),
                        EmbeddedUserprogs::LibfooSize());
        SerialLogger::Log("[Userspace] /system/lib/libfoo.so registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::LibfooSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    if (EmbeddedUserprogs::HasDyntest()) {
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFile("/usr/bin/dyntest",
                        EmbeddedUserprogs::DyntestData(),
                        EmbeddedUserprogs::DyntestSize());
        SerialLogger::Log("[Userspace] /usr/bin/dyntest registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::DyntestSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    if (EmbeddedUserprogs::KpythonLinked()) {   // on-demand copies register on first use
        KVFS::Mkdirs("/usr/bin");
        KVFS::Mkdirs("/usr/share");
        KVFS::WriteFile("/usr/bin/kpython",
                        EmbeddedUserprogs::KpythonData(),
                        EmbeddedUserprogs::KpythonSize());
        // a small python smoke test, installed ahead of time:
        //   print('hello from kurono')
        //   import sys; print(sys.version)
        //   print(2**100)
        const char* hello_py =
            "print('hello from kurono')\n"
            "import sys; print(sys.version)\n"
            "print(2**100)\n";
        // Compute length manually (no strlen in scope here).
        uint32_t len = 0;
        while (hello_py[len]) ++len;
        KVFS::WriteFile("/usr/share/hello.py", (const uint8_t*)hello_py, len);
        SerialLogger::Log("[Userspace] /usr/bin/kpython registered (");
        SerialLogger::LogDec((int)EmbeddedUserprogs::KpythonSize());
        SerialLogger::Log(" bytes)\r\n");
    }
    {
        // ship a kj-scripted animation example: a script that eases the desktop
        // accent via the kss host bindings, then toasts. runnable from the shell
        // (`kj /kurono/scripts/accent_anim.kj`) and by the kurono.kjdemo boot hook.
        // the "window" rule's accent feeds the live window borders/titlebar, so
        // running this animates the real on-screen accent.
        KVFS::Mkdirs("/kurono/scripts");
        const char* accent_kj =
            "// accent_anim.kj - drive a real on-screen animation from kj. (satoru)\n"
            "// ease the live desktop accent (window borders + titlebar) to a warm\n"
            "// red over 600ms, then post a toast. re-run to ease it back.\n"
            "kss.transition('window', 'accent', 600, 'outcubic');\n"
            "kss.set('window', 'accent', 4292032130);   // 0xFFE74C42\n"
            "ui.notify('KJ animation', 'accent eased by a kj script');\n"
            "console.log('accent_anim: transition fired');\n";
        uint32_t akj_len = 0; while (accent_kj[akj_len]) ++akj_len;
        KVFS::WriteFile("/kurono/scripts/accent_anim.kj", (const uint8_t*)accent_kj, akj_len);
        SerialLogger::Log("[KJ] /kurono/scripts/accent_anim.kj shipped\r\n");
    }
    {
        auto cmd_runelf = +[](KuronoShell* sh, int argc, const char** argv,
                              char* out, int maxo) -> int {
            (void)sh;
            int p = 0;
            auto sappend = [&](const char* s) {
                while (*s && p < maxo - 1) out[p++] = *s++;
            };
            auto sappend_int = [&](int v) {
                char b[16]; int n = 0;
                if (v == 0) { b[n++] = '0'; }
                else {
                    bool neg = v < 0; uint32_t u = neg ? (uint32_t)(-v) : (uint32_t)v;
                    char tmp[16]; int t = 0;
                    while (u && t < 15) { tmp[t++] = '0' + (u % 10); u /= 10; }
                    if (neg && n < 15) b[n++] = '-';
                    while (t-- > 0 && n < 15) b[n++] = tmp[t];
                }
                b[n] = 0;
                for (int i = 0; b[i] && p < maxo - 1; i++) out[p++] = b[i];
            };
            if (argc < 2) {
                sappend("usage: runelf <path-to-elf>\n");
                return p;
            }
            const char* path = argv[1];
            Process* proc = ElfLoader::LoadELF64FromVFS(path, "userelf");
            if (!proc) {
                sappend("runelf: failed to load ");
                sappend(path);
                sappend("\n");
                return p;
            }
            int rc = Userspace::RunProcessWithArgs(proc, nullptr, nullptr, 1000, 1000);
            int waited = rc;
            if (Scheduler::WaitForProcess(proc, &waited)) {
                rc = waited;
                Scheduler::ReapProcess(proc);
            } else {
                Scheduler::DestroyProcess(proc);
            }
            sappend("runelf: ");
            sappend(path);
            sappend(" exited with code ");
            sappend_int(rc);
            sappend("\n");
            return p;
        };
        shell_instance.RegisterCommand("runelf", "Run a static ELF64 user binary",
                                       ENV_KURONO, "system",
                                       (ShellCmdHandler)cmd_runelf);

        // kpy <script.py | -c "<source>">
        // Loads /usr/bin/kpython and runs it via the new RunProcessWithArgs
        // path so argc/argv/envp/auxv are populated on the user stack.
        auto cmd_kpy = +[](KuronoShell* sh, int argc, const char** argv,
                           char* out, int maxo) -> int {
            (void)sh;
            int p = 0;
            auto sappend = [&](const char* s) {
                while (*s && p < maxo - 1) out[p++] = *s++;
            };
            auto sappend_int = [&](int v) {
                char b[16]; int n = 0;
                if (v == 0) { b[n++] = '0'; }
                else {
                    bool neg = v < 0; uint32_t u = neg ? (uint32_t)(-v) : (uint32_t)v;
                    char tmp[16]; int t = 0;
                    while (u && t < 15) { tmp[t++] = '0' + (u % 10); u /= 10; }
                    if (neg && n < 15) b[n++] = '-';
                    while (t-- > 0 && n < 15) b[n++] = tmp[t];
                }
                b[n] = 0;
                for (int i = 0; b[i] && p < maxo - 1; i++) out[p++] = b[i];
            };
            if (!EmbeddedUserprogs::HasKpython()) {
                sappend("kpy: kpython not embedded\n");
                return p;
            }
            if (argc < 2) {
                sappend("usage: kpy <script.py>     run a script from KVFS\n");
                sappend("       kpy -c \"<source>\"   run inline source\n");
                sappend("Try:   kpy /usr/share/hello.py\n");
                return p;
            }
            // Build argv array passed to user: argv[0]="kpython", then user args.
            const char* uargv[6] = { "kpython", nullptr, nullptr, nullptr, nullptr, nullptr };
            int n = 1;
            for (int i = 1; i < argc && n < 5; i++) uargv[n++] = argv[i];
            uargv[n] = nullptr;

            KAsset::EnsureVfsFile("/usr/bin/kpython", "KPYTHON ELF", _binary_kpython_elf_bin_start, _binary_kpython_elf_bin_end);
            Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/kpython", "kpython");
            if (!proc) { sappend("kpy: load failed\n"); return p; }
            int rc = Userspace::RunProcessWithArgs(proc, uargv, nullptr, 1000, 1000);
            int waited = rc;
            if (Scheduler::WaitForProcess(proc, &waited)) {
                rc = waited;
                Scheduler::ReapProcess(proc);
            } else {
                Scheduler::DestroyProcess(proc);
            }
            sappend("kpy: exit=");
            sappend_int(rc);
            sappend("\n");
            return p;
        };
        shell_instance.RegisterCommand("kpy",
            "Run a Python-subset script via the embedded kpython interpreter",
            ENV_KURONO, "system", (ShellCmdHandler)cmd_kpy);
    }

    // boot-time smoke test: runs the embedded /usr/bin/hello ELF once and logs the result over
    // the serial port. It checks the ELF64 loader and the ring-3 transition on every boot.
    // It stays off, because the post-exit userspace cleanup can block the kernel before it reaches
    // the interactive main loop. /usr/bin/hello and /usr/bin/hello_x64 still run from the shell.
    if (false && EmbeddedUserprogs::HasHello()) {
        SerialLogger::Log("[Userspace] Smoke test: running /usr/bin/hello ...\r\n");
        Process* hp = ElfLoader::LoadELF64FromVFS("/usr/bin/hello", "hello");
        if (!hp) {
            SerialLogger::Log("[Userspace] SMOKE TEST: load failed\r\n");
        } else {
            int rc = Userspace::RunProcess(hp);
            int waited = rc;
            if (Scheduler::WaitForProcess(hp, &waited)) {
                rc = waited;
                Scheduler::ReapProcess(hp);
            } else {
                Scheduler::DestroyProcess(hp);
            }
            SerialLogger::Log("[Userspace] SMOKE TEST: hello exit=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
        }
    }

    // second smoke test, for the x86_64 SYSCALL fast path. It checks the STAR/LSTAR wiring, the
    // syscall_entry_x64 stub and the x64 to i386 syscall number translator. musl and CPython
    // will use this path natively.
    if (false && EmbeddedUserprogs::HasHelloX64()) {
        SerialLogger::Log("[Userspace] Smoke test: running /usr/bin/hello_x64 ...\r\n");
        Process* hp = ElfLoader::LoadELF64FromVFS("/usr/bin/hello_x64", "hello_x64");
        if (!hp) {
            SerialLogger::Log("[Userspace] SMOKE TEST: hello_x64 load failed\r\n");
        } else {
            int rc = Userspace::RunProcess(hp);
            int waited = rc;
            if (Scheduler::WaitForProcess(hp, &waited)) {
                rc = waited;
                Scheduler::ReapProcess(hp);
            } else {
                Scheduler::DestroyProcess(hp);
            }
            SerialLogger::Log("[Userspace] SMOKE TEST: hello_x64 exit=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
        }
    }

    // Third smoke test: kpython runs /usr/share/hello.py end to end.
    // Validates argv/auxv stack, file open/read, brk/mmap heap, and the
    // full x86_64 SYSCALL loop that CPython would otherwise need.
    // NOTE: temporarily disabled in boot path - kpython works on UEFI but
    // crashes here on BIOS Multiboot2 due to a memory-layout collision
    // (kpython uses an address that overlaps kernel .rodata under MB2).
    // Users can still launch kpy interactively from the shell.
    if (false && EmbeddedUserprogs::HasKpython()) {
        SerialLogger::Log("[Userspace] Smoke test: running kpython /usr/share/hello.py ...\r\n");
        KAsset::EnsureVfsFile("/usr/bin/kpython", "KPYTHON ELF", _binary_kpython_elf_bin_start, _binary_kpython_elf_bin_end);
        Process* kp = ElfLoader::LoadELF64FromVFS("/usr/bin/kpython", "kpython");
        if (!kp) {
            SerialLogger::Log("[Userspace] SMOKE TEST: kpython load failed\r\n");
        } else {
            const char* kargv[] = { "kpython", "/usr/share/hello.py", nullptr };
            int rc = Userspace::RunProcessWithArgs(kp, kargv, nullptr, 1000, 1000);
            int waited = rc;
            if (Scheduler::WaitForProcess(kp, &waited)) {
                rc = waited;
                Scheduler::ReapProcess(kp);
            } else {
                Scheduler::DestroyProcess(kp);
            }
            SerialLogger::Log("[Userspace] SMOKE TEST: kpython exit=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
        }
    }

    // musl static smoke test: loads /usr/bin/mhello through the real ELF loader and runs it with
    // RunProcessWithArgs. It prints "hello from static elf" and returns rc=0. A ring-3 process
    // during boot is for diagnostics only, so it is gated off and a normal boot reaches the desktop.
    // Set kRunMuslSmokeTest to true to run it again.
    static const bool kRunMuslSmokeTest = false;
    if (kRunMuslSmokeTest && EmbeddedUserprogs::HasMuslHello()) {
        SerialLogger::Log("MUSL_HELLO_BEGIN\r\n");
        Process* mp = ElfLoader::LoadELF64FromVFS("/usr/bin/mhello", "mhello");
        if (!mp) {
            SerialLogger::Log("MUSL_HELLO_END rc=load_failed\r\n");
        } else {
            LinuxSyscall::ClearConsoleOutput();
            const char* margv[] = { "mhello", nullptr };
            const char* menvp[] = { nullptr };
            int rc = Userspace::RunProcessWithArgs(mp, margv, menvp);
            // drain the console ring into serial so printf output is visible
            char mbuf[512];
            int n;
            while ((n = LinuxSyscall::ReadConsoleOutput(mbuf, (int)sizeof(mbuf) - 1)) > 0) {
                mbuf[n] = 0;
                SerialLogger::Log(mbuf);
            }
            SerialLogger::Log("\r\nMUSL_HELLO_END rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
        }
    }

    // ffmpeg smoke test (gated by cmdline kurono.ffmpeg.test=1): proves the
    // embedded musl-static ffmpeg runs in ring-3 via the real loader + the
    // widened syscall surface. logs FFMPEG_* markers to serial so a headless
    // qemu boot can verify version output + a real pcm->wav transcode.
    if (boot_ffmpeg_test && EmbeddedUserprogs::HasFfmpeg()) {
        SerialLogger::Log("[ffmpeg-test] PMM free MB=");
        SerialLogger::LogDec((int)(PMM::GetFreeMemory() / (1024 * 1024)));
        SerialLogger::Log("\r\n");
        // 1) ffmpeg -version (no file i/o; exercises elf load + musl init +
        //    tls/auxv + futex locks + write to stdout + exit_group).
        SerialLogger::Log("FFMPEG_VERSION_BEGIN\r\n");
        KAsset::EnsureVfsFile("/usr/bin/ffmpeg", "FFMPEG  ELF", _binary_ffmpeg_elf_start, _binary_ffmpeg_elf_end);
        Process* fp = ElfLoader::LoadELF64FromVFS("/usr/bin/ffmpeg", "ffmpeg");
        if (!fp) {
            SerialLogger::Log("FFMPEG_VERSION_END rc=load_failed\r\n");
        } else {
            LinuxSyscall::ClearConsoleOutput();
            const char* av[] = { "ffmpeg", "-version", nullptr };
            const char* ev[] = { "PATH=/usr/bin", nullptr };
            int rc = Userspace::RunProcessWithArgs(fp, av, ev);
            char buf[512]; int n;
            while ((n = LinuxSyscall::ReadConsoleOutput(buf, (int)sizeof(buf) - 1)) > 0) {
                buf[n] = 0; SerialLogger::Log(buf);
            }
            SerialLogger::Log("\r\nFFMPEG_VERSION_END rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
        }
        // 2) real transcode: synthesize ~0.25s of 8 khz mono s16le square wave
        //    into kvfs, then transcode raw pcm -> wav. exercises open/read/write
        //    through kvfs + the pcm decoder/encoder + wav muxer.
        static int16_t pcm[2000];
        for (int i = 0; i < 2000; i++)
            pcm[i] = (int16_t)(((i / 50) & 1) ? 8000 : -8000);
        // a linux process's "/tmp" resolves to kvfs "/system/tmp" via
        // LinuxSyscall::ResolvePath, so seed the input at the resolved path
        // and read the output back from there.
        KVFS::Mkdirs("/system/tmp");
        KVFS::WriteFile("/system/tmp/in.pcm", (const uint8_t*)pcm, (uint32_t)sizeof(pcm));
        SerialLogger::Log("FFMPEG_XCODE_BEGIN\r\n");
        KAsset::EnsureVfsFile("/usr/bin/ffmpeg", "FFMPEG  ELF", _binary_ffmpeg_elf_start, _binary_ffmpeg_elf_end);
        Process* tp = ElfLoader::LoadELF64FromVFS("/usr/bin/ffmpeg", "ffmpeg");
        if (!tp) {
            SerialLogger::Log("FFMPEG_XCODE_END rc=load_failed\r\n");
        } else {
            LinuxSyscall::ClearConsoleOutput();
            const char* tv[] = { "ffmpeg", "-hide_banner", "-nostdin",
                "-f", "s16le", "-ar", "8000", "-ac", "1", "-i", "/tmp/in.pcm",
                "-y", "/tmp/out.wav", nullptr };
            const char* ev2[] = { "PATH=/usr/bin", nullptr };
            int rc2 = Userspace::RunProcessWithArgs(tp, tv, ev2);
            char buf2[512]; int n2;
            while ((n2 = LinuxSyscall::ReadConsoleOutput(buf2, (int)sizeof(buf2) - 1)) > 0) {
                buf2[n2] = 0; SerialLogger::Log(buf2);
            }
            int outsz = KVFS::GetFileSize("/system/tmp/out.wav");
            SerialLogger::Log("\r\nFFMPEG_XCODE_END rc=");
            SerialLogger::LogDec(rc2);
            SerialLogger::Log(" out_wav_bytes=");
            SerialLogger::LogDec(outsz);
            SerialLogger::Log("\r\n");
        }
        // on-device h264 transcode works, but software decode of 934x720 under qemu-tcg is
        // too slow for a boot smoke test. the kvid player handles real video.
    }

    // kurono.dyntest is the first real test of ld-kurono's dynamic path: it maps the
    // pie, resolves libraries, relocates and sets up tls, then prints DYNOK.
    if (boot_dyntest_test && EmbeddedUserprogs::HasDyntest()) {
        SerialLogger::Log("[dyntest] PMM free MB=");
        SerialLogger::LogDec((int)(PMM::GetFreeMemory() / (1024 * 1024)));
        SerialLogger::Log("\r\nDYNTEST_BEGIN\r\n");
        Process* dp = ElfLoader::LoadELF64FromVFS("/usr/bin/dyntest", "dyntest");
        if (!dp) {
            SerialLogger::Log("DYNTEST_END rc=load_failed\r\n");
        } else {
            LinuxSyscall::ClearConsoleOutput();
            const char* av[] = { "dyntest", nullptr };
            const char* ev[] = { nullptr };
            int rc = Userspace::RunProcessWithArgs(dp, av, ev);
            char buf[512]; int n;
            while ((n = LinuxSyscall::ReadConsoleOutput(buf, (int)sizeof(buf) - 1)) > 0) {
                buf[n] = 0; SerialLogger::Log(buf);
            }
            SerialLogger::Log("\r\nDYNTEST_END rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
        }
    }

    SerialLogger::Log("[Installer] Init...\r\n");
    Installer::Init();
    Installer::RegisterShellCommands(&shell_instance);
    InstallerService::RegisterShellCommands(&shell_instance);

    if (boot_safe) {
        boot_kldauto = false;
        KldAuto::CancelForSafeBoot();
    } else {
        if (boot_kldauto) KldAuto::RecheckStandDown();   // pack-file containers: the disk is open now
        Camera::Start(boot_cmdline);                    // safe start: no camera
    }
    SerialLogger::Log("[Network] Init...\r\n");
    Network::Init();
    RuntimeLog::LogSystem("network", "network interfaces initialized");
    SerialLogger::Log("[TCPIP] Init...\r\n");
    if (TCPStack::Init()) {
        SerialLogger::Log("[TCPIP] Real TCP/IP stack ready\r\n");
        RuntimeLog::LogSystem("network", "real TCP/IP stack ready");
    } else {
        SerialLogger::Log("[TCPIP] Disabled (no E1000 NIC)\r\n");
        RuntimeLog::LogSystem("network", "real TCP/IP stack unavailable");
    }
    SerialLogger::Log("[TunTap] Init...\r\n");
    TunTap::Init();
    SerialLogger::Log("[IPv6] Init...\r\n");
    IPv6::Init();
    SerialLogger::Log("[Cgroup] Init...\r\n");
    Cgroup::Init();
    Cgroup::PublishToKVFS();
    SerialLogger::Log("[TPM] Init...\r\n");
    TPM::Init();
    SerialLogger::Log("[Netfilter] Init...\r\n");
    Netfilter::Init();
    SerialLogger::Log("[CPUFreq] Init...\r\n");
    CPUFreq::Init();
    WiFi::Init();

    // Userspace runtime layout + IPC servers (Wayland/Pulse/DBus)
    SerialLogger::Log("[RuntimeLayout] Seeding /system tree...\r\n");
    RuntimeLayout::Init();
    PersistStore::RestoreSystemEtc();   // over the files just written

    // demo periodic timer so /proc/timer_list has a visible entry
    static auto hrt_proc_refresh = +[](uint32_t, void*){
        RuntimeLayout::RefreshProc();
    };
    HRTimer::AddPeriodic("proc_refresh", 1000, hrt_proc_refresh, nullptr);
    SerialLogger::Log("[UnixSocket] Init...\r\n");
    UnixSocket::Init();
    SerialLogger::Log("[DBusServer] Starting session bus...\r\n");
    DBusServer::Init();
    SerialLogger::Log("[PulseServer] Starting audio daemon...\r\n");
    PulseServer::Init();
    SerialLogger::Log("[WaylandServer] Starting compositor...\r\n");
    WaylandServer::Init();
    SerialLogger::Log("[ld-kurono] Initialising dynamic linker...\r\n");
    LdKurono::Init();

    // turn on timer-driven preemption so concurrent user threads time-share.
    SerialLogger::Log("[Sched] Enabling user-thread preemption...\r\n");
    LinuxSyscall::EnableTimerPreemption();

    SerialLogger::Log("[KCL] Init...\r\n");
    KCL::Init(&shell_instance);

    SerialLogger::Log("[DualBoot] Init...\r\n");
    DualBootManager::Init();

    SerialLogger::Log("[DualBoot] Starting integrated boot...\r\n");
    DualBootManager::BootIntegrated();

    SerialLogger::Log("[LinuxNet] Init...\r\n");
    LinuxNetBridge::Init();

    // register linux subsystem shell commands
    LinuxInit::RegisterShellCommands(&shell_instance);
    DualBootManager::RegisterShellCommands(&shell_instance);
    LinuxNetBridge::RegisterShellCommands(&shell_instance);

    SerialLogger::Log("[LinuxDrivers] Init...\r\n");
    LinuxDriverFramework::Init();
    LinuxDriverFramework::RegisterShellCommands(&shell_instance);

    SerialLogger::Log("[Linux] Subsystem fully integrated\r\n");
    RuntimeLog::LogSystem("linux", "subsystem integrated");

    // kinit: service + init manager
    // register the service model + shell commands now (registration only; no
    // kernel-processes are spawned until KInit::Boot(), which runs after the
    // canonical processes are up so its supervisors/monitor join the scheduler).
    //
    SerialLogger::Log("[kinit] Init...\r\n");
    // arm the bounded kinit self-test services before Init registers them.
    if (boot_kinit_test) KInit::EnableTestServices(KInit::KTEST_ALL);
    KInit::Init();
    // wire the kdf -> kinit crash-restart bridge now that kinit's service model
    // exists: a kdf guard-page fault calls ReportCrash -> this notifier -> kinit
    // looks up the matching kdf-driver service and runs its restart/backoff
    // policy (which re-inits the driver via kdf).
    KDF::SetCrashNotifier(KInit::NotifyDriverCrash);
    // adopt the kdf-migrated drivers as supervised kinit units so a guard-page
    // crash drives a restart. nvme was already inited during the data-disk mount,
    // so it is adopted as already-running (kinit won't re-init it; only a crash
    // restarts it). it sits at the kernel target (storage is foundational).
    KInit::RegisterKdfDriver("nvme", &NVMe::KdfInit, KInit::KTGT_KERNEL,
                             /*critical=*/false, /*already_running=*/NVMe::IsDetected());
    // register the kdf crash-recovery test driver (kurono.kdf.test) as a kinit
    // unit BEFORE KInit::Boot so it is started at its target; the runner spawned
    // after Boot faults it and verifies recovery.
    if (boot_kdf_test) KDF::RegisterCrashTestDriver();
    KDF::RegisterShellCommands(&shell_instance);   // `hwfw` status command
    Igc::RegisterShellCommands();                  // `nic` status/restart
    KTools::RegisterShellCommands(&shell_instance);  // `kdrv` + `ksys`
    DevKit::RegisterShellCommands(&shell_instance);  // `devkit status|install`
    KInit::RegisterShellCommands(&shell_instance);
    KMemX::RegisterShellCommands(&shell_instance);  // `kmemx` engine control
    KpkgDaemon::RegisterShellCommands(&shell_instance);
    KUpdate::RegisterShellCommands(&shell_instance);
    KSecurity::RegisterShellCommands(&shell_instance);

    // systemd compatibility shim
    // create the /run/systemd presence tree (so linux apps' sd_booted() probes
    // pass) and register the systemctl/journalctl/loginctl shims, which translate
    // onto kinit. the org.freedesktop.systemd1 d-bus bridge lives in
    // dbus_server.cpp and is already wired.
    SerialLogger::Log("[systemd-compat] Init...\r\n");
    SystemdCompat::InitRuntime();
    SystemdCompat::RegisterShellCommands(&shell_instance);

    KVFS::Mkdirs("/home/user/Documents");
    KVFS::Mkdirs("/home/user/Downloads");
    KVFS::Mkdirs("/home/user/Desktop");
    KVFS::Mkdirs("/home/user/Music");
    KVFS::Mkdirs("/home/user/Videos");
    KVFS::Mkdirs("/usr/bin");
    KVFS::Mkdirs("/etc");
    KVFS::Mkdirs("/tmp");
    KVFS::Mkdirs("/var/log");
    KVFS::WriteString("/etc/hostname", UIConfig::Str("system.hostname", "kurono"));   // the first-boot setup names it
    // the welcome files are written once. they came back at every boot over whatever the
    // user had done to them: an edited .bashrc or notes.txt was lost each time.
    const bool seed_home = !KVFS::Exists("/etc/kurono/home-seeded");
    auto seed = [seed_home](const char* path, const char* text) { if (seed_home && !KVFS::Exists(path)) KVFS::WriteString(path, text); };
    KVFS::Mkdirs("/etc/kurono");
    if (!KVFS::Exists("/etc/kurono/home-seeded")) KVFS::WriteString("/etc/kurono/home-seeded", "1\n");
    {   // text files that posed as media: remove them where they are still exactly that
        static const char* const fake[][2] = {
            { "/home/user/Documents/denji.mp4",     "[MP4 stub - asset not embedded]" },
            { "/home/user/Music/startup.wav",       "[WAV PCM 22050Hz 16-bit stereo 0:05]" },
            { "/home/user/Music/notification.wav",  "[WAV PCM 22050Hz 16-bit mono 0:02]" },
            { "/home/user/Pictures/screenshot.bmp", "[BMP 1024x768 24-bit placeholder]" } };
        for (auto& f : fake) {
            int want = (int)__builtin_strlen(f[1]);
            char b[64];
            if (KVFS::GetFileSize(f[0]) != want || KVFS::ReadFile(f[0], b, (uint32_t)want) != want) continue;
            if (__builtin_memcmp(b, f[1], (size_t)want) == 0) KVFS::Unlink(f[0]);
        }
    }
    seed("/home/user/Documents/welcome.txt",
         "Welcome to Kurono OS!\n\nType 'help' in the terminal to get started.\n"
         "Use Ctrl+T to open a terminal.\nUse the taskbar to launch apps.\n");
    seed("/home/user/readme.txt", "Welcome to Kurono OS!\n\nThis is a bare-metal operating system.\nType 'help' in the terminal for available commands.\n");
    if (EmbeddedMedia::VideosLinked() && EmbeddedMedia::HasDenjiMP4()) {
        KVFS::WriteFileStatic("/home/user/Documents/denji.mp4",
                        EmbeddedMedia::DenjiMP4Data(),
                        EmbeddedMedia::DenjiMP4Size());
        SerialLogger::Log("[KVFS] Embedded denji.mp4: ");
        SerialLogger::LogDec(EmbeddedMedia::DenjiMP4Size());
        SerialLogger::Log(" bytes\r\n");
    }
    if (EmbeddedMedia::VideosLinked() && EmbeddedMedia::HasDenjiKVID()) {
        KVFS::WriteFileStatic("/home/user/Videos/denji.kvid",
                        EmbeddedMedia::DenjiKVIDData(),
                        EmbeddedMedia::DenjiKVIDSize());
        SerialLogger::Log("[KVFS] Embedded denji.kvid: ");
        SerialLogger::LogDec(EmbeddedMedia::DenjiKVIDSize());
        SerialLogger::Log(" bytes\r\n");
    }
    // test hook (kurono.media.seed=1): the ring-3 media player only sees /home, so copy the
    // on-demand demo clips from the KURONO partition into /home/user/Videos.
    if (boot_media_seed && !EmbeddedMedia::VideosLinked()) {
        if (EmbeddedMedia::HasDenjiKVID())
            KVFS::WriteFileStatic("/home/user/Videos/denji.kvid", EmbeddedMedia::DenjiKVIDData(), EmbeddedMedia::DenjiKVIDSize());
        if (EmbeddedMedia::HasSsstikKVID())
            KVFS::WriteFileStatic("/home/user/Videos/ssstik.kvid", EmbeddedMedia::SsstikKVIDData(), EmbeddedMedia::SsstikKVIDSize());
        SerialLogger::Log("[KVFS] media seed: demo clips copied into /home/user/Videos\r\n");
    }
    // user-imported video: original mp4 + playable kvid
    if (EmbeddedMedia::VideosLinked() && EmbeddedMedia::HasSsstikMP4()) {
        KVFS::WriteFileStatic("/home/user/Videos/ssstik.mp4",
                        EmbeddedMedia::SsstikMP4Data(),
                        EmbeddedMedia::SsstikMP4Size());
        SerialLogger::Log("[KVFS] Imported ssstik.mp4: ");
        SerialLogger::LogDec(EmbeddedMedia::SsstikMP4Size());
        SerialLogger::Log(" bytes\r\n");
    }
    if (EmbeddedMedia::VideosLinked() && EmbeddedMedia::HasSsstikKVID()) {
        KVFS::WriteFileStatic("/home/user/Videos/ssstik.kvid",
                        EmbeddedMedia::SsstikKVIDData(),
                        EmbeddedMedia::SsstikKVIDSize());
        SerialLogger::Log("[KVFS] Imported ssstik.kvid: ");
        SerialLogger::LogDec(EmbeddedMedia::SsstikKVIDSize());
        SerialLogger::Log(" bytes\r\n");
    }
    // kcl sample scripts - kcl v2 syntax (set x = expr, for i in a..b).
    seed("/home/user/hello.kcl", "# kcl script\nprint(\"Hello from Kurono!\")\nset x = 42\nprint(\"x =\", x)\n");
    seed("/home/user/math.kcl", "# math demo\nset a = 16\nprint(\"sqrt(16) =\", sqrt(a))\nprint(\"random =\", rand(100))\n");
    seed("/home/user/loop.kcl", "# loop demo\nset sum = 0\nfor i in 1..10 do\n  set sum = sum + i\nend\nprint(\"Sum 1..10 =\", sum)\n");
    seed("/home/user/fib.kcl", "# fibonacci\nfunc fib(n)\n  if n < 2 then\n    return n\n  end\n  return fib(n-1) + fib(n-2)\nend\nfor i in 0..10 do\n  print(fib(i))\nend\n");
    // Pre-populate more visible directories and files for the File Manager
    KVFS::Mkdirs("/home/user/Desktop");
    KVFS::Mkdirs("/home/user/Pictures");
    KVFS::Mkdirs("/home/user/Downloads");
    KVFS::Mkdirs("/home/user/Videos");
    KVFS::Mkdirs("/home/user/Projects");
    KVFS::Mkdirs("/home/user/Projects/kurono");
    seed("/home/user/Desktop/README.txt", "Your Kurono desktop.\n\nApps can be launched from the Start Menu (bottom-left).\nRight-click the desktop for wallpaper & display settings.\n");
    seed("/home/user/Projects/kurono/main.kcl", "# kurono project\nset project_name = \"MyApp\"\nprint(\"Building\", project_name, \"...\")\nprint(\"Done!\")\n");
    // the banner only for an interactive shell: claude code sources ~/.bashrc
    // for its tool shells, and the line ended up in every command's output.
    if (seed_home) {   // the account sync writes a plainer one first
        char b[40]; const char* plain = "# ~/.bashrc - Kurono Linux user";
        if (KVFS::ReadFile("/home/user/.bashrc", b, 31) == 31 && __builtin_memcmp(b, plain, 31) == 0) KVFS::Unlink("/home/user/.bashrc");
    }
    seed("/home/user/.bashrc", "alias ls='ls -l'\nalias ll='ls -la'\nalias cls='clear'\ncase $- in *i*) echo \"Welcome back to Kurono!\";; esac\n");
    seed("/home/user/.profile", "export PATH=/usr/bin:/usr/local/bin:/home/user/bin\nexport HOME=/home/user\nexport USER=user\n");
    seed("/home/user/notes.txt", "Kurono OS Notes\n==============\n\nThings to try:\n- Open Terminal and type 'help'\n- Run 'kurono log' to see system logs\n- Open Task Manager to see processes\n- Browse files in File Manager\n- Try the Calculator app\n- Run 'neofetch' for system info\n");
    seed("/home/user/welcome.html", "<html><body><h1>Welcome to Kurono</h1><p>A bare-metal operating system.</p><p>Try the browser app to view this.</p></body></html>");
    SerialLogger::Log("[KVFS] Filesystem populated\r\n");
    RuntimeLog::LogSystem("kernel", "default filesystem populated");
    RuntimeLog::LogBoot("default files populated");

    // kcl language self-test (gated by cmdline kurono.kcltest): kcl + kvfs are
    // both ready here, so run the interpreter test suite and log PASS/FAIL per
    // test to serial for headless verification.
    if (boot_kcl_test) {
        SerialLogger::Log("[KCL] running self-test suite\r\n");
        KCLTest::RunAll();
    }

    // 802.11i wpa2 crypto self-test (gated by kurono.wifitest): assert the wifi
    // security core against published test vectors. needs no radio/hardware - it
    // proves the pmk/ptk/mic/ccmp math the supplicant relies on is byte-correct.
    //
    if (boot_wifi_test) {
        SerialLogger::Log("[80211] running wpa2 security self-test\r\n");
        Ieee80211Test::RunAll();
    }

    if (boot_platform_test) PlatformTest::Run();

    // kj language self-test (gated by cmdline kurono.kjtest): kss sheet layer is
    // initialized above, so the kss host-binding checks have a live sheet.
    if (boot_kj_test) {
        SerialLogger::Log("[KJ] running self-test suite\r\n");
        KJTest::RunAll();
    }

    // linux syscall-abi self-test (gated by kurono.klstest): exercise a
    // representative syscall from each tier through Dispatch and log PASS/FAIL.
    // LinuxSyscall::Init() ran earlier so the process table + fd machinery are
    // live. powers off afterwards if kurono.klstest.poweroff=1 (headless ci).
    if (boot_kls_test) {
        SerialLogger::Log("[KLS] running syscall-abi self-test\r\n");
        int kls_fails = LinuxSyscall::SelfTest();
        SerialLogger::Log(kls_fails == 0 ? "[KLS] self-test: ALL PASS\r\n"
                                         : "[KLS] self-test: FAILURES\r\n");
        if (boot_kls_poweroff) {
            SerialLogger::Log("[KLS] poweroff requested\r\n");
            HAL::PowerOff();
        }
    }

    // initialize the unified audio stack.
    //
    // AudioServer probes every registered backend (HDA, AC97, SB16,
    // PC speaker) in priority order and picks the first one that
    // initialises successfully.  After this call:
    //   * AudioMixer::Open()/Write()/Close() works for app streams
    //   * AudioServer::Beep() / PlayTone() / PlayPCM() route through
    //     the software mixer to the active backend
    //   * The legacy Audio::Init() below remains for the SB16-direct
    //     callers that haven't been migrated yet (they all eventually
    //     forward to AudioServer)
    // run c++ global constructors (.init_array) now, before the audio server
    // probes its registry. the audio backends (sb16/ac97/hda/pcspk) register
    // via static-init ctors; the kernel never ran them, so the registry was
    // empty and audio reported "no usable backend". these are the only ctors
    // in the image (4 of them, all audio backends).
    {
        extern void (*__init_array_start[])();
        extern void (*__init_array_end[])();
        for (void (**ctor)() = __init_array_start; ctor != __init_array_end; ++ctor) {
            if (*ctor) (*ctor)();
        }
    }
    // logging self-check (gated by cmdline kurono.logcheck): read back the core
    // log files from /kurono/var/log and dump their sizes + a sample to serial so
    // a headless boot can confirm the logging subsystem actually captured boot /
    // system / network / security events to disk.
    if (boot_logcheck) {
        SerialLogger::Log("LOGCHECK_BEGIN\r\n");
        static const char* logpaths[] = {
            "/kurono/var/log/boot.log",
            "/kurono/var/log/system.log",
            "/kurono/var/log/network.log",
            "/kurono/var/log/security.log",
            "/kurono/var/log/crash/crash.log",
            nullptr
        };
        static char lbuf[4096];
        for (int i = 0; logpaths[i]; i++) {
            int n = KVFS::ReadFile(logpaths[i], lbuf, (uint32_t)sizeof(lbuf) - 1);
            SerialLogger::Log("  ");
            SerialLogger::Log(logpaths[i]);
            SerialLogger::Log(" bytes=");
            SerialLogger::LogDec(n > 0 ? n : 0);
            SerialLogger::Log("\r\n");
            if (n > 0) {
                lbuf[n] = 0;
                int lines = 0, p = 0;
                while (lbuf[p] && lines < 3) {     // sample the first 3 lines
                    int s = p;
                    while (lbuf[p] && lbuf[p] != '\n') p++;
                    char save = lbuf[p]; lbuf[p] = 0;
                    SerialLogger::Log("    | ");
                    SerialLogger::Log(lbuf + s);
                    SerialLogger::Log("\r\n");
                    lbuf[p] = save;
                    if (lbuf[p]) p++;
                    lines++;
                }
            }
        }
        SerialLogger::Log("LOGCHECK_END\r\n");
    }

    AudioDMA::Init();
    AudioServer::Init();
    if (boot_uactest) UsbAudio::SelfTest();

    // initialize audio driver (sb16) early so apps can use it immediately
    Audio::Init();

    // the desktop layout below may resize the back buffer (ui scale): keep the
    // boot animation's ap away from it until the display manager is up.
    BootAnim::Pause();
    // the crash store (KBOOT.CFG, KDRIVERS.CFG and KCRASH.LOG with kurono.kcrash=1) opens
    // in the boot watch process before it reads KBOOT.CFG, because its writes may sleep and
    // need a kernel process.
    BootCfg::SetCrashStoreDisk(boot_has_token(boot_cmdline, "kurono.kcrash=1"));
    BootCfg::SetMayCreate(boot_has_token(boot_cmdline, "efi") && !boot_setup_entry && !boot_has_token(boot_cmdline, "kurono.kboot.create=0"));
    // 3a: confirm or roll back this boot. recovery boots are never counted
    // (the loader already reset the streak); a cli boot counts as started.
    if (!boot_recovery) BootCfg::StartWatch(boot_slot);
    if (!boot_recovery) SysUpdate::StartTestRun();
    // kurono.panictest=1: a deliberate kernel exception (ud2) in a kernel
    // process 8 s after boot, so `kos crash` / `kos crash guest` and the crash
    // record path can be checked end to end (a ktest guest: ktest ELF 60
    // kurono.autologin=1 kurono.panictest=1). never on by default.
    if (boot_has_token(boot_cmdline, "kurono.dndtest=1"))
        Scheduler::SpawnKernelProcess("dndtest", NotificationManager::BootTestEntry, PRIO_NORMAL, 32, 128);
    if (boot_has_token(boot_cmdline, "kurono.clocktest=1"))
        Scheduler::SpawnKernelProcess("clocktest", AlarmService::BootTestEntry, PRIO_NORMAL, 64, 256);
    if (boot_has_token(boot_cmdline, "kurono.clocktest=seed"))
        Scheduler::SpawnKernelProcess("clockseed", AlarmService::BootSeedEntry, PRIO_NORMAL, 16, 64);
    if (boot_has_token(boot_cmdline, "kurono.dndtest=seed"))
        Scheduler::SpawnKernelProcess("dndseed", NotificationManager::BootSeedEntry, PRIO_NORMAL, 16, 64);
    if (boot_has_token(boot_cmdline, "kurono.dndtest=fill"))
        Scheduler::SpawnKernelProcess("dndfill", NotificationManager::BootFillEntry, PRIO_NORMAL, 16, 64);
    // kurono.osdtest=1 | demo | show:<kind>[:<value>]
    {
        const char* om = boot_value(boot_cmdline, "kurono.osdtest=");
        if (om && om[0]) {
            if (om[0] == '1' && (om[1] == 0 || stspace(om[1])))
                Scheduler::SpawnKernelProcess("osdtest", Osd::BootTestEntry, PRIO_NORMAL, 32, 128);
            else if (ststarts_with(om, "demo"))
                Scheduler::SpawnKernelProcess("osddemo", Osd::BootDemoEntry, PRIO_NORMAL, 16, 64);
            else if (ststarts_with(om, "show:"))
                Scheduler::SpawnKernelProcess("osdshow", Osd::BootShowEntry, PRIO_NORMAL, 16, 64);
        }
    }
    if (boot_has_token(boot_cmdline, "kurono.batttest=1"))
        Scheduler::SpawnKernelProcess("batttest", PowerSaver::BootTestEntry, PRIO_NORMAL, 32, 128);
    if (boot_has_token(boot_cmdline, "kurono.batttest=seed"))
        Scheduler::SpawnKernelProcess("battseed", PowerSaver::BootSeedEntry, PRIO_NORMAL, 16, 64);
    if (boot_has_token(boot_cmdline, "kurono.batttest=notify"))
        Scheduler::SpawnKernelProcess("battnotify", PowerSaver::BootNotifyEntry, PRIO_NORMAL, 16, 64);
    if (boot_has_token(boot_cmdline, "kurono.kexittest=many"))
        Scheduler::SpawnKernelProcess("kexitmany", kexitmany_entry, PRIO_NORMAL, 64, 256);
    if (boot_has_token(boot_cmdline, "kurono.kexittest=1"))
        Scheduler::SpawnKernelProcess("kexittest", (KernelProcessEntry)kexittest_entry, PRIO_NORMAL, 16, 64);
    {
        char tv[8] = {0};
        boot_get_value(boot_cmdline, "kurono.tcprace", tv, (int)sizeof(tv));
        for (int i = 0; tv[i] >= '0' && tv[i] <= '9'; i++) g_tcprace_port = (uint16_t)(g_tcprace_port * 10 + (tv[i] - '0'));
        if (g_tcprace_port) Scheduler::SpawnKernelProcess("tcprace", (KernelProcessEntry)tcprace_get_entry, PRIO_NORMAL, 64, 256);
    }
    if (boot_has_token(boot_cmdline, "kurono.racedelay=1")) g_race_delay = true;
    if (boot_has_token(boot_cmdline, "kurono.foreigntest=1"))
        Scheduler::SpawnKernelProcess("foreigntest", foreigntest_entry, PRIO_NORMAL, 16, 64);
    if (boot_has_token(boot_cmdline, "kurono.pcitest=1"))
        Scheduler::SpawnKernelProcess("pcitest-run", PCI::BootTestEntry, PRIO_NORMAL, 64, 32 * 1024);
    if (boot_usbtest2)
        Scheduler::SpawnKernelProcess("usbtest2", USB::SelfTestThreadsEntry, PRIO_NORMAL, 64, 32 * 1024);
    if (boot_has_token(boot_cmdline, "kurono.gptadmintest=1"))
        Scheduler::SpawnKernelProcess("gptadmintest", InstallerService::AdminSelfTestEntry, PRIO_NORMAL, 256, 256);
    if (boot_has_token(boot_cmdline, "kurono.espuninst=1"))
        Scheduler::SpawnKernelProcess("espuninst", espuninst_entry, PRIO_NORMAL, 16, 64);
    if (boot_has_token(boot_cmdline, "kurono.panictest=1")) {
        Scheduler::SpawnKernelProcess("panictest", []() {
            Scheduler::SleepMs(8000);
            SerialLogger::Log("[panictest] kurono.panictest=1: ud2 in a kernel process now\r\n");
            __asm__ __volatile__("ud2");
            for (;;) Scheduler::SleepMs(600000);
        }, PRIO_NORMAL, 16, 64);
    }
    if (has_display && !boot_cli) {
        SerialLogger::Log("[Desktop] Init...\r\n");
        RuntimeLog::LogBoot("desktop initialization started");
        // settings > displays: the saved arrangement / primary / on-off, when the
        // same outputs are present. before the scale and the desktop layout.
        DisplaySettings::RestoreAtBoot();
        // ui scale: persisted display.ui_scale (percent), overridable with
        // kurono.uiscale=NNN. applied before the desktop is laid out so it sees the
        // logical size. 100 (the default) touches nothing.
        {
            int ui_pct = UIConfig::Int("display.ui_scale", 100);
            char sv[12];
            if (boot_get_value(boot_cmdline, "kurono.uiscale", sv, sizeof(sv))) {
                int v = 0;
                for (int k = 0; sv[k] >= '0' && sv[k] <= '9'; k++) v = v * 10 + (sv[k] - '0');
                if (v >= 100 && v <= 300) ui_pct = v;
            }
            if (ui_pct != 100) Graphics::SetUIScale(ui_pct);
        }
        // kurono.uistyle=classic|modern: force the style for a test boot. not
        // persisted, like kurono.uiscale; DesktopEnvironment::Init applies it.
        {
            char sv[12];
            if (boot_get_value(boot_cmdline, "kurono.uistyle", sv, sizeof(sv)))
                UIConfig::Set("ui.style", sv[0] == 'c' ? "classic" : "modern", false);
        }
        DesktopEnvironment::Init(Graphics::GetWidth(), Graphics::GetHeight());
        // virtual desktops: the boot override, then the workspace self test /
        // screenshot seed. runs here (before the gui process starts) so it never
        // races the render loop; windows it makes are drawn once the desktop is
        // up.
        if (boot_has_token(boot_cmdline, "kurono.ws.anim=0")) Workspaces::SetAnimationEnabled(false);
        Workspaces::BootInit(boot_has_token(boot_cmdline, "kurono.wstest=1"),
                             boot_has_token(boot_cmdline, "kurono.wstest=seed"),
                             boot_has_token(boot_cmdline, "kurono.wstest=overview"));

        // stage 2: zero-copy present (kurono.igpu.zerocopy=1). it must run after
        // the saved output arrangement and ui scale are applied, because any
        // relayout suspends zero-copy and the layout above is the final one.
        // silent and inert when the flag is absent.
        UiDiag::Enable(boot_has_token(boot_cmdline, "kurono.uidiag=1"));
        IntelAccel::ZeroCopyBoot(boot_has_token(boot_cmdline, "kurono.igpu.zerocopy=1"));
        // stage 2b page flip is kurono.igpu.flip=1, and kurono.igpu.fliptest=1 tests it in
        // qemu. the gt stages are off: kurono.igpu.gt=1, kurono.igpu.blt=1 and
        // kurono.igpu.gttest=1.
        {
            bool gt_sim = boot_has_token(boot_cmdline, "kurono.igpu.gttest=1");
            int st_n = 0;
            {
                char sv[12];
                if (boot_get_value(boot_cmdline, "kurono.igpu.selftest", sv, sizeof(sv))) {
                    for (int k = 0; sv[k] >= '0' && sv[k] <= '9'; k++) st_n = st_n * 10 + (sv[k] - '0');
                    if (st_n == 1) st_n = 10240;          // =1 means the default run
                }
            }
            int st_ops = 0;
            {
                char ov[8];
                if (boot_get_value(boot_cmdline, "kurono.igpu.selftest.jobops", ov, sizeof(ov)))
                    for (int k = 0; ov[k] >= '0' && ov[k] <= '9'; k++) st_ops = st_ops * 10 + (ov[k] - '0');
            }
            int st_mode = 0, st_flush = 1;
            {
                char mv[8];
                if (boot_get_value(boot_cmdline, "kurono.igpu.selftest.mode", mv, sizeof(mv))) st_mode = mv[0] - '0';
                if (boot_get_value(boot_cmdline, "kurono.igpu.gt.flush", mv, sizeof(mv))) st_flush = mv[0] - '0';
            }
            IntelGt::SetSelftest(st_n, st_ops, st_mode, st_flush);
            bool gt_blt = boot_has_token(boot_cmdline, "kurono.igpu.blt=1") || st_n > 0;
            bool gt_on = boot_has_token(boot_cmdline, "kurono.igpu.gt=1") || gt_blt;
            IntelGt::Boot(gt_on, gt_blt, gt_sim);
        }
        // test rig: kurono.testdim=N sets every output's software dim to N%
        // right here, like a saved display.brightness restored by the control
        // center before the flip starts (the laptop's flip refusal).
        {
            char dv[8];
            if (boot_get_value(boot_cmdline, "kurono.testdim", dv, sizeof(dv))) {
                int pct = 0;
                for (int k = 0; dv[k] >= '0' && dv[k] <= '9'; k++) pct = pct * 10 + (dv[k] - '0');
                for (int o = 0; o < OUTPUT_MAX; o++) Graphics::SetOutputBrightness(o, pct);
                SerialLogger::Log("[testdim] software dim of every output set to ");
                SerialLogger::LogDec(pct);
                SerialLogger::Log("%\r\n");
            }
        }
        {
            char fv[8]; int fo = 0;
            if (boot_get_value(boot_cmdline, "kurono.igpu.fliptest.fanout", fv, sizeof(fv)))
                for (int k = 0; fv[k] >= '0' && fv[k] <= '9'; k++) fo = fo * 10 + (fv[k] - '0');
            if (fo > 1) IntelAccel::SetFlipFanout(fo);
        }
        // kurono.igpu.flip=1 draws straight into the buffers the display shows
        // (intel_flip.h). kurono.igpu.flip.copy=1 with it is the older flip that
        // copies the damage into two buffers and needs kurono.igpu.accel=1.
        if (boot_has_token(boot_cmdline, "kurono.igpu.flip.copy=1"))
            IntelAccel::FlipBoot(boot_has_token(boot_cmdline, "kurono.igpu.flip=1"),
                                 boot_has_token(boot_cmdline, "kurono.igpu.fliptest=1"));
        else IntelFlip::Boot(boot_cmdline);

        // qemu test hook: run the zero-copy present machinery without an intel
        // display. 1 = write-back ram scanout with a cpu damage copy; wc =
        // render into the wc framebuffer to reproduce the old slowdown.
        {
            char zv[8];
            int zm = 0;
            if (boot_get_value(boot_cmdline, "kurono.igpu.zctest", zv, sizeof(zv))) {
                if (zv[0] == 'w' && zv[1] == 'c') zm = 2;
                else if (zv[0] == '1') zm = 1;
            }
            if (zm) {
                char why[64];
                if (Graphics::ZeroCopyTestStart(zm, why, sizeof(why))) {
                    SerialLogger::Log("[igpu-zc] test mode ");
                    SerialLogger::LogDec(zm);
                    SerialLogger::Log(" active\r\n");
                } else {
                    SerialLogger::Log("[igpu-zc] test mode refused: ");
                    SerialLogger::Log(why);
                    SerialLogger::Log("\r\n");
                }
            }
        }

        // Apply user-configured display refresh rate + compositor
        // shadow/animation settings.  This overrides the auto-detected
        // monitor Hz from earlier boot if the user explicitly set one.
        WindowManager::ReloadFromConfig();
        if (wallpaper.valid) {
            Desktop::SetWallpaperImage(wallpaper);
        }
        // honour a persisted builtin-wallpaper choice (boot default is index 0 =
        // the primary embedded wallpaper). config + desktop are both up here, so
        // switching to the secondary is safe.
        if (UIConfig::Int("desktop.wallpaper_index", 0) == 1) {
            Desktop::ApplyBuiltinWallpaper(1);
        }
        // settings that only the settings app wrote so far: solid wallpaper,
        // volume + mute, power mode.
        SystemSettings::RestoreAtBoot();
        LiveWP::LoadConfig();   // the live wallpaper choice, /etc/kurono/livewp.conf

        // this installs only if the system was never installed, otherwise it falls through
        // to the lockscreen. the installer waits for the desktop shortcut, because
        // auto-launch gave a black screen, and the Setup entry sets kurono.setup=1.
        if (boot_setup) {
            RuntimeLog::LogBoot("setup wizard");
            SerialLogger::Log("[setup] kurono.setup=1 -> launching installer/first-setup wizard\r\n");
            InstallerGUI::Run(boot_setup_screen);
            SerialLogger::Log("[setup] wizard returned, continuing to desktop\r\n");
        }

        // Pending system update (e.g. `kpkg install debian` queued one).
        // Runs full-screen progress UI, then continues to lockscreen.
        if (SystemUpdate::HasPendingUpdate()) {
            RuntimeLog::LogBoot("system update screen");
            SystemUpdate::RunPendingUpdate();
        }

        /* Headless GUI debug autorun: bypass lockscreen entirely by
           pre-creating + logging in a default user. */
        // SETUP.CFG pending means the installed system's first boot and finishes setup
        // with no sign-in; done signs in. the efi loader passes kurono.autologin=1, and
        // kurono.installer=1 keeps the old rule.
        int setup_st = (boot_setup_entry || boot_gui_run[0]) ? SetupState::NONE : SetupState::AtBoot();
        bool setup_first = setup_st == SetupState::PENDING;
        HwTrial::SetBootContext(boot_safe, boot_recovery, boot_setup_entry || setup_first);
        bool setup_signin = setup_st == SetupState::DONE && !boot_autologin_always;
        if (setup_signin && boot_autologin)
            SerialLogger::Log("[setupstate] the sign-in screen, not the autologin\r\n");
        if (setup_first && !SetupScreen::CanOpen()) {
            // no full screen setup here (classic, no font, not 32 bpp): the lock
            // screen's own first-account wizard, never a desktop nobody signed in to
            SerialLogger::Log("[setupstate] first boot, but the setup cannot draw: the first-account screen\r\n");
            BootCfg::NoteDesktop();
            LockScreen::Show();
        } else if (setup_first) {
            SerialLogger::Log("[setupstate] first boot: the setup opens, nobody is signed in\r\n");
            SetupScreen::OpenFirstBoot();
        } else
        if (HotSwap::SignedIn() && (UserManager::GetUserCount() || (UserManager::Init(), true)) && UserManager::ResumeUser(HotSwap::SignedIn())) {
            // the kernel before this one was used by somebody who had signed in, and nobody was asked to leave
            SerialLogger::Log("[hot] still signed in\r\n");
            ScreenPower::SetAutoSignedIn(boot_autologin && !setup_signin);
        } else
        if (boot_gui_run[0] != 0 || (boot_autologin && !setup_signin)) {
            // the accounts on the disk first: making "user" writes the file, and the ones
            // that were in it were gone
            if (UserManager::GetUserCount() == 0) UserManager::Init();
            if (UserManager::GetUserCount() == 0) {
                UserManager::AddUser("user", "user");
                SerialLogger::Log("[gui-autorun] auto-created default user\r\n");
            }
            if (UserManager::Login("user", "user") || boot_gui_run[0]) {
                SerialLogger::Log("[gui-autorun] auto-logged in, skipping lockscreen\r\n");
                ScreenPower::SetAutoSignedIn(true);
                if (boot_gui_run[0]) ScreenPower::SetIdleAllowed(false);   // a test run keeps its picture
            } else {
                // the machine has accounts and none is "user" (an install from
                // the setup without its done marker): sign in, as everywhere
                SerialLogger::Log("[gui-autorun] no \"user\" account here: the sign-in screen\r\n");
                BootCfg::NoteDesktop();
                LockScreen::Show();
            }
        } else {
            // the sign-in screen is up: the system started. a slow sign-in must
            // not count as a failed boot (or end a trial).
            BootCfg::NoteDesktop();
            LockScreen::Show();
        }
        if (HotSwap::WasLocked()) ScreenPower::RequestLock();      // it was locked, so it stays locked, however it signed in
        RuntimeLog::LogBoot("desktop ready");
        BootCfg::NoteDesktop();   // the boot watch confirms this boot 60 s later
    }

    // the calculator is started from the start menu through the window manager, so init does not
    // start it.

    const uint32_t TARGET_FPS = Graphics::GetMonitorHz() > 0 ? Graphics::GetMonitorHz() : 60;
    const uint32_t TARGET_FRAME_MS = 1000 / TARGET_FPS;

    uint32_t frame_counter = 0;
    uint32_t fps_counter = 0;
    uint32_t last_fps_ms = Timer::GetRealMs();
    uint32_t displayed_fps = 0;

    // virtualization is manual-only during normal boot.
    // this avoids risky msr/vmx/svm bring-up on bare-metal laptops until the
    // user explicitly requests vm features from the shell.
    SerialLogger::Log("[VMM] Deferred - virtualization initializes on demand only\r\n");
    VirtualDevices::Init();
    RuntimeLog::LogBoot("boot sequence complete");

    // seeds the kernel subsystem Process objects, so the Task Manager Processes tab lists them with
    // their real PIDs and names. Each entry sits in the scheduler ready_queue.
    Scheduler::CreateProcess("kernel",       nullptr, 0);
    Scheduler::CreateProcess("scheduler",    nullptr, 0);
    Scheduler::CreateProcess("window_mgr",   nullptr, 0);
    Scheduler::CreateProcess("graphics",     nullptr, 0);
    Scheduler::CreateProcess("kvfs",         nullptr, 0);
    Scheduler::CreateProcess("network",      nullptr, 0);
    Scheduler::CreateProcess("shell",        nullptr, 0);
    Scheduler::CreateProcess("desktop",      nullptr, 0);
    Scheduler::CreateProcess("pkgmgr",       nullptr, 0);
    Scheduler::CreateProcess("input_mgr",    nullptr, 0);
    Scheduler::CreateProcess("audio_srv",    nullptr, 0);
    Scheduler::CreateProcess("ken_engine",  nullptr, 0);
    RuntimeLog::LogBoot("kernel subsystem processes registered");

    const GpuProbeResult& gpr = GpuProbe::GetResult();
    int igpu_count = 0;
    int dgpu_count = 0;
    int vgpu_count = 0;
    for (int i = 0; i < gpr.count; i++) {
        if (!gpr.gpus[i].present) continue;
        if (gpr.gpus[i].role == GPU_ROLE_VIRTUAL) vgpu_count++;
        else if (gpr.gpus[i].is_igpu) igpu_count++;
        else dgpu_count++;
    }

    SerialLogger::Log("[GPU] Inventory: total=");
    SerialLogger::LogDec(gpr.count);
    SerialLogger::Log(" iGPU=");
    SerialLogger::LogDec(igpu_count);
    SerialLogger::Log(" dGPU=");
    SerialLogger::LogDec(dgpu_count);
    SerialLogger::Log(" virtual=");
    SerialLogger::LogDec(vgpu_count);
    SerialLogger::Log("\r\n");

    if (igpu_count > 0 && dgpu_count > 0) {
        SerialLogger::Log("[GPU] Hybrid graphics detected during kernel load\r\n");
    } else if (igpu_count > 0) {
        SerialLogger::Log("[GPU] Integrated graphics configuration detected\r\n");
    } else if (dgpu_count > 0) {
        SerialLogger::Log("[GPU] Discrete graphics configuration detected\r\n");
    }

    if (gpr.primary_idx >= 0 && gpr.primary_idx < gpr.count) {
        SerialLogger::Log("[GPU] Primary display adapter: ");
        SerialLogger::Log(gpr.gpus[gpr.primary_idx].desc);
        SerialLogger::Log("\r\n");
    }

    // initialize nvidia gpu driver
    if (GpuProbe::HasNvidiaGPU() && !KldNvidia::Wanted()) {   // the container owns the card
        SerialLogger::Log("[GPU] Initializing NVIDIA driver...\r\n");
        NvidiaGPU::Init();
        if (NvidiaGPU::IsDetected()) {
            const NvidiaGPUInfo& gi = NvidiaGPU::GetInfo();
            SerialLogger::Log("[GPU] ");
            SerialLogger::Log(gi.name);
            SerialLogger::Log(" detected\r\n");
        }
    } else {
        SerialLogger::Log("[GPU] NVIDIA driver skipped (no NVIDIA dGPU present)\r\n");
    }

    // initialize iommu (vt-d / amd-vi) for device passthrough
    SerialLogger::Log("[IOMMU] Detecting IOMMU...\r\n");
    IOMMU::Init();
    if (IOMMU::IsSupported() && NvidiaGPU::IsDetected()) {
        SerialLogger::Log("[IOMMU] VT-d available - GPU passthrough possible\r\n");
    }

    // initialize amd gpu driver
    if (GpuProbe::HasAmdGPU()) {
        SerialLogger::Log("[GPU] Initializing AMD driver...\r\n");
        AmdGPU::Init();
        if (AmdGPU::IsAvailable()) {
            const AmdGPUInfo& ag = AmdGPU::GetInfo();
            SerialLogger::Log("[GPU] AMD: ");
            SerialLogger::Log(ag.name);
            SerialLogger::Log(" detected\r\n");
        }
    } else {
        SerialLogger::Log("[GPU] AMD driver skipped (no AMD GPU present)\r\n");
    }

    // initialize intel igpu driver
    if (GpuProbe::HasIntelIGPU()) {
        SerialLogger::Log("[GPU] Initializing Intel iGPU driver...\r\n");
        IntelGPU::Init();
        if (IntelGPU::IsDetected()) {
            const IntelGPUInfo& ig = IntelGPU::GetInfo();
            SerialLogger::Log("[GPU] Intel: ");
            SerialLogger::Log(ig.name);
            SerialLogger::Log(" (");
            SerialLogger::Log(IntelGPU::GetGenName());
            SerialLogger::Log(")\r\n");
            Backlight::Probe();   // read only
        }
    } else {
        SerialLogger::Log("[GPU] Intel iGPU driver skipped (no Intel iGPU present)\r\n");
    }

    // bring up the virtio gpu driver first: it probes pci, sets up the
    // virtqueues, and sets IsDetected() so the display manager can select the
    // accelerated backend below. no-op (returns false) when no virtio gpu is
    // present (e.g. -vga std), so the default path is unchanged.
    SerialLogger::Log("[VirtIOGPU] Init...\r\n");
    if (VirtIOGPU::Init()) {
        SerialLogger::Log("[VirtIOGPU] device ready -- accelerated backend available\r\n");
        if (boot_vgsync) {
            VirtIOGPU::SetSyncPresent(true);
            SerialLogger::Log("[VirtIOGPU] blocking present forced (kurono.vgsync=1)\r\n");
        }
    }

    // initialize unified display manager
    // detects the active backend and enables runtime resolution switching.
    SerialLogger::Log("[DisplayMgr] Init...\r\n");
    if (DisplayManager::Init()) {
        {   // kurono.res=WxH: ask the display backend for a mode at boot. no-op where it can't.
            char rv[16];
            if (!boot_get_value(boot_cmdline, "kurono.res", rv, sizeof(rv))) DisplayChange::RestoreModeAtBoot();   // what was kept in Settings
            else {
                uint32_t rw = 0, rh = 0; int ri = 0;
                while (rv[ri] >= '0' && rv[ri] <= '9') rw = rw * 10 + (uint32_t)(rv[ri++] - '0');
                if (rv[ri] == 'x') { ri++; while (rv[ri] >= '0' && rv[ri] <= '9') rh = rh * 10 + (uint32_t)(rv[ri++] - '0'); }
                if (rw && rh) DisplayManager::SetResolution(rw, rh, 32);
            }
        }
        SerialLogger::Log("[DisplayMgr] Backend: ");
        SerialLogger::Log(DisplayManager::GetBackendName());
        SerialLogger::Log("  ");
        SerialLogger::LogDec(DisplayManager::GetWidth());
        SerialLogger::Log("x");
        SerialLogger::LogDec(DisplayManager::GetHeight());
        SerialLogger::Log("@");
        SerialLogger::LogDec(DisplayManager::GetBpp());
        SerialLogger::Log("bpp\r\n");
    } else {
        SerialLogger::Log("[DisplayMgr] Init failed (no backend)\r\n");
    }
    BootAnim::Resume();   // display config is final from here to the gui process

    // initialize ac97 audio controller
    // Init is now handled by AudioServer (which probes HDA -> AC97 ->
    // SB16 -> PC speaker), but we still call AC97::Init() here as a
    // no-op fallback for anything that queries AC97::IsAvailable()
    // directly.
    SerialLogger::Log("[AC97] Init...\r\n");
    AC97::Init();
    if (AC97::IsAvailable()) {
        SerialLogger::Log("[AC97] AC97 audio controller ready\r\n");
    }

    SerialLogger::Log("[CPU] Detecting CPU features...\r\n");
    // CPUDetect::Init() already ran right after Timer::Init (for the TSC clock);
    // just print the detected info here.
    CPUDetect::PrintInfo();

    if (boot_recovery) {
        RuntimeLog::LogBoot("recovery");
        BootAnim::Pause();   // the boot film's ap must not paint over the recovery pages
        Recovery::Run(boot_recovery_reason);   // never returns
    }
    // chosen below already, on the hypervisor's own screen
    const uint64_t below = Hyper::Active() && Hyper::Call(HV_CALL_COUNT, HV_COUNT_BACK) ? Hyper::Call(HV_CALL_COUNT, HV_COUNT_CHOICE) : 0;
    FaultScreen::HandToHypervisor();
    if (below == FaultScreen::REBUILD && !boot_cli) { BootAnim::Pause(); Recovery::Run(7); }
    // not during a kernel swap: it would wait half a minute for a key, and the swap tells its own story
    if (FaultScreen::Wanted() && !boot_cli && !below && !HotSwap::Warm()) {
        // the last start stopped: the designed screen, then the desktop. with no key for
        // half a minute it goes on by itself, a machine nobody sits at has to come up.
        BootAnim::Pause();
        FaultScreen::Choice c = FaultScreen::Show(FaultScreen::Details(), 30000);
        if (c == FaultScreen::REBUILD) Recovery::Run(7);
        if (c == FaultScreen::TOOLS) Recovery::Run(1);
        FaultScreen::Close();
    }
    if (boot_cli) {
        cli_decode_command(boot_cli_run);
        SerialLogger::Log("[CLI] Entering CLI boot shell\r\n");
        RuntimeLog::LogBoot("cli shell ready");
        RuntimeLog::LogSystem("kernel", "entered cli boot mode");
        // a cli boot that reached its prompt started fine. confirmed here and
        // now: kernel processes may not run before the cli loop does.
        BootCfg::NoteDesktop();
        BootCfg::ConfirmDesktop(boot_slot);
        cli_run_shell(boot_cli_run[0] ? boot_cli_run : nullptr, boot_cli_poweroff);
    }

    // the smp demo (kurono.apsched) pins mhello to the aps and launches it in ring 3 next to the bsp.
    // It runs after the noisy init.
    if (SMP::ApUserSched() && SMP::CpuCount() > 1 && EmbeddedUserprogs::HasPthreadTest()) {
        SerialLogger::Log("[aptest] queueing /usr/bin/pthread_test (multithreaded) for AP execution...\r\n");
        Process* ap_hp = ElfLoader::LoadELF64FromVFS("/usr/bin/pthread_test", "ap_pthtest");
        if (!ap_hp) {
            SerialLogger::Log("[aptest] load failed\r\n");
        } else {
            ap_hp->cpu_affinity = 0xFE;   // cpus 1..7 only, never the bsp
            LinuxSyscall::ClearConsoleOutput();
            SerialLogger::Log("[aptest] queued; an AP should run it (preemptively) in ring-3\r\n");
        }
    }

    // kurono.irqlat=1: run the ring-3 wake-latency probe. spawned as its own
    // kernel-process so the (deliberately sleepy) probe never blocks the gui
    // loop, and so it is scheduled like any other task. it prints [irqlat]
    // lines to com1 and exits.
    if (g_smpscale_threads > 0 && EmbeddedUserprogs::HasSmpScale()) {
        SerialLogger::Log("[smpscale] launching /usr/bin/smpscale\r\n");
        Scheduler::SpawnKernelProcess("smpscale-run", smpscale_runner_entry, PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_irqlat && EmbeddedUserprogs::HasIrqLat()) {
        SerialLogger::Log("[irqlat] launching /usr/bin/irqlat (ring-3 wake latency)\r\n");
        Scheduler::SpawnKernelProcess("irqlat-run", irqlat_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_pollrestart && EmbeddedUserprogs::HasPollRestart()) {
        SerialLogger::Log("[pollrestart] launching /usr/bin/pollrestart (parked poll cost)\r\n");
        Scheduler::SpawnKernelProcess("pollrestart-run", pollrestart_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_sysbench && EmbeddedUserprogs::HasSysBench()) {
        SerialLogger::Log("[sysbench] launching /usr/bin/sysbench\r\n");
        Scheduler::SpawnKernelProcess("sysbench-run", sysbench_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    // kurono.limtest=1: open-file and path limits
    if (boot_limtest && boot_ext4test) g_limtest_with_ext4 = true;
    if (boot_limtest && !g_limtest_with_ext4 && EmbeddedUserprogs::HasLimeTest()) {
        SerialLogger::Log("[limtest] launching /usr/bin/limtest\r\n");
        Scheduler::SpawnKernelProcess("limtest-run", limtest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    // kurono.dvtest=1: data volume standard test
    if (boot_dvtest && EmbeddedUserprogs::HasDvTest()) {
        SerialLogger::Log("[dvtest] launching /usr/bin/dvtest\r\n");
        Scheduler::SpawnKernelProcess("dvtest-run", dvtest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    // kurono.spawntest=1: run the posix_spawn static-elf64 repro once at boot.
    if (boot_ipctest && EmbeddedUserprogs::HasIpcTest()) {
        SerialLogger::Log("[ipctest] launching /usr/bin/ipctest\r\n");
        Scheduler::SpawnKernelProcess("ipctest-run", ipctest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_pulsefuzz && EmbeddedUserprogs::HasPulseFuzz()) {
        SerialLogger::Log("[pulsefuzz] launching /usr/bin/pulsefuzz\r\n");
        Scheduler::SpawnKernelProcess("pulsefuzz-run", pulsefuzz_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_wlfuzz && EmbeddedUserprogs::HasWlFuzz()) {
        SerialLogger::Log("[wlfuzz] launching /usr/bin/wlfuzz\r\n");
        Scheduler::SpawnKernelProcess("wlfuzz-run", wlfuzz_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_dbusfuzz && EmbeddedUserprogs::HasDBusFuzz()) {
        SerialLogger::Log("[dbusfuzz] launching /usr/bin/dbusfuzz\r\n");
        Scheduler::SpawnKernelProcess("dbusfuzz-run", dbusfuzz_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_shmtest && EmbeddedUserprogs::HasShmTest()) {
        SerialLogger::Log("[shmtest] launching /usr/bin/shmtest\r\n");
        Scheduler::SpawnKernelProcess("shmtest-run", shmtest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_lotest && EmbeddedUserprogs::HasLoTest()) {
        SerialLogger::Log("[lotest] launching /usr/bin/lotest\r\n");
        Scheduler::SpawnKernelProcess("lotest-run", lotest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_proctest && EmbeddedUserprogs::HasProcTest()) {
        SerialLogger::Log("[proctest] launching /usr/bin/proctest\r\n");
        Scheduler::SpawnKernelProcess("proctest-run", proctest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_nltest && EmbeddedUserprogs::HasNlTest()) {
        SerialLogger::Log("[nltest] launching /usr/bin/nltest\r\n");
        Scheduler::SpawnKernelProcess("nltest-run", nltest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (g_mictest_mode[0] && EmbeddedUserprogs::HasMicTest()) {
        SerialLogger::Log("[mictest] launching /usr/bin/mictest\r\n");
        Scheduler::SpawnKernelProcess("mictest-runner", mictest_runner_entry,
                                      PRIO_NORMAL, 64, 48 * 1024);
    }
    if (g_privacytest) Privacy::TestStart();
    if (g_ffproftest[0]) ShellBuiltins::FfProfileTestStart(g_ffproftest);
    if (boot_opentest && EmbeddedUserprogs::HasOpenTest()) {
        SerialLogger::Log("[opentest] launching /usr/bin/opentest\r\n");
        Scheduler::SpawnKernelProcess("opentest-run", opentest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_kcasttest && _binary_kcasttest_elf_start) {
        SerialLogger::Log("[kcasttest] launching /usr/bin/kcasttest\r\n");
        Scheduler::SpawnKernelProcess("kcasttest-run", kcasttest_runner_entry,
                                      PRIO_NORMAL, 64, 48 * 1024);
    }
    if (boot_fpustress && EmbeddedUserprogs::HasFpuStress()) {
        SerialLogger::Log("[fpustress] launching /usr/bin/fpustress\r\n");
        Scheduler::SpawnKernelProcess("fpustress-run", fpustress_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_wltxtest && EmbeddedUserprogs::HasWlShmTest()) {
        SerialLogger::Log("[wltxtest] launching /usr/bin/wl_shm_test slowread\r\n");
        Scheduler::SpawnKernelProcess("wltxtest-run", wltxtest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_statxtest && EmbeddedUserprogs::HasStatxTest()) {
        SerialLogger::Log("[statxtest] launching /usr/bin/statxtest\r\n");
        Scheduler::SpawnKernelProcess("statxtest-run", statxtest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_spawntest && EmbeddedUserprogs::HasSpawnTest()) {
        SerialLogger::Log("[spawntest] launching /usr/bin/spawntest (posix_spawn static elf)\r\n");
        Scheduler::SpawnKernelProcess("spawntest-run", spawntest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }

    if (boot_has_token(boot_cmdline, "kurono.straytest=1")) {   // stray-vector self test
        Scheduler::SpawnKernelProcess("straytest", straytest_entry, PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_vmtest) {
        Scheduler::SpawnKernelProcess("vmtest", vmtest_runner_entry,
                                      PRIO_LOW, 64, 32 * 1024);
    }
    if (boot_has_token(boot_cmdline, "kurono.net.noaddrtest=1"))
        Scheduler::SpawnKernelProcess("noaddr", NetNoAddrTest, PRIO_NORMAL, 64, 256);
    {
        char v[8] = {0}; int mb = 0;
        if (NVMe::IsQemu() && boot_get_value(boot_cmdline, "kurono.savestorm", v, sizeof(v))) for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) mb = mb * 10 + v[i] - '0';
        if (mb) PowerManager::SetStorm(mb > 256 ? 256 : mb);
    }
    if (NVMe::IsQemu() && (boot_has_token(boot_cmdline, "kurono.wifikeeptest=put") || boot_has_token(boot_cmdline, "kurono.wifikeeptest=get"))) {
        static bool put; put = boot_has_token(boot_cmdline, "kurono.wifikeeptest=put");
        Scheduler::SpawnKernelProcess("wifikeep", []() { Scheduler::SleepMs(20000); WifiStore::KeepTest(put); }, PRIO_NORMAL, 64, 256);
    }
    if (boot_has_token(boot_cmdline, "kurono.vfsreadtest=1")) {   // lazy read lock hold test
        Scheduler::SpawnKernelProcess("vfsread", KvfsLazyReadTest, PRIO_NORMAL, 64, 256);
    }
    if (boot_has_token(boot_cmdline, "kurono.heaptest=1"))   // heap churn self test
        Scheduler::SpawnKernelProcess("heaptest", KernelHeap::SelfTest, PRIO_NORMAL, 64, 256);
    if (KpkgRepo::BootTestPending())   // kurono.kpkgtest=: the package repository self test
        Scheduler::SpawnKernelProcess("kpkgtest", KpkgRepo::BootTestEntry, PRIO_NORMAL, 64, 256);
    if (StoreVm::BootTestPending())    // kurono.storetest=: the Store installed list / guest install test
        Scheduler::SpawnKernelProcess("storetest", StoreVm::BootTestEntry, PRIO_NORMAL, 64, 512);
    if (StoreCatalog::BootTestPending())   // kurono.storetest=catalog: the Store catalog self test
        Scheduler::SpawnKernelProcess("storetest-cat", StoreCatalog::BootTestEntry, PRIO_NORMAL, 64, 512);
    if (KBackup::BootTestPending())    // kurono.backuptest=: the backup test rig
        Scheduler::SpawnKernelProcess("kbtest", KBackup::BootTestEntry, PRIO_NORMAL, 64, 512);
    if (GrubEntry::BootTestPending())  // kurono.grubentry=DEV/PART: the GRUB entry test
        Scheduler::SpawnKernelProcess("grubentry", GrubEntry::BootTestEntry, PRIO_NORMAL, 64, 256);
    if (StoreNative::BootTestPending())   // kurono.storetest=native: the store native path
        Scheduler::SpawnKernelProcess("storetest", StoreNative::BootTestEntry, PRIO_NORMAL, 64, 256);
    if (GfxPack::BootTestPending())       // kurono.gfxtest=: the graphics pack rig
        Scheduler::SpawnKernelProcess("gfxtest", GfxPack::BootTestEntry, PRIO_NORMAL, 64, 256);
    if (GpuTest::Pending())               // kurono.gltest=1: the gpu rigs' command list
        Scheduler::SpawnKernelProcess("gltest", GpuTest::Entry, PRIO_NORMAL, 64, 256);
    if (boot_has_token(boot_cmdline, "kurono.igpu.domaintest=1"))
        Scheduler::SpawnKernelProcess("igpu-domain", KldIgpuTest::Entry, PRIO_NORMAL, 64, 64 * 1024);
    if (LinuxGet::BootTestPending())   // kurono.lgtest=: the linux download test rig
        Scheduler::SpawnKernelProcess("lgtest", LinuxGet::BootTestEntry, PRIO_NORMAL, 64, 256);
    PrintService::Start();
    KCastService::Start();     // screen-cast service
    if (g_media) seed_media();
    // the player decodes with ffmpeg: publish it (a lazy root file, no ram until used). linux
    // programs see /system/bin as /usr/bin
    KAsset::EnsureVfsFile("/system/bin/ffmpeg", "FFMPEG  ELF", _binary_ffmpeg_elf_start, _binary_ffmpeg_elf_end);
    if (LiveWP::Enabled() && EmbeddedUserprogs::HasKwallpaperd()) {
        Scheduler::SpawnKernelProcess("livewp", livewp_runner_entry, PRIO_NORMAL, 64, 64 * 1024);
    }
    if (R3Audio::Enabled() && EmbeddedUserprogs::HasAudiod()) {
        Scheduler::SpawnKernelProcess("r3audio", r3audio_runner_entry,
                                      PRIO_HIGH  , 64, 64 * 1024);
    }
    if (boot_uatest && EmbeddedUserprogs::HasUaTest()) {
        Scheduler::SpawnKernelProcess("uatest", uatest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_magtest) {
        Scheduler::SpawnKernelProcess("magtest", magtest_runner_entry,
                                      PRIO_NORMAL, 64, 16 * 1024);
    }
    if (boot_findtest && EmbeddedUserprogs::HasFindtest()) {
        Scheduler::SpawnKernelProcess("findtest", findtest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_kentest && EmbeddedUserprogs::HasKenTest()) {
        Scheduler::SpawnKernelProcess("kentest", kentest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if ((boot_btkeytest || boot_btauthtest) && EmbeddedUserprogs::HasBtKeyTest()) {
        Scheduler::SpawnKernelProcess("btkeytest", btkeytest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    // kurono.searchtest=1|seed: the universal search self-test / screenshot seed.
    if (boot_cmdline) {
        char st[16]; st[0] = 0;
        if (boot_get_value(boot_cmdline, "kurono.searchtest", st, (int)sizeof(st)) && st[0]) {
            SearchIndex::ArmBootTest(st);
            Scheduler::SpawnKernelProcess("searchtest", SearchIndex::BootTestEntry,
                                          PRIO_NORMAL, 64, 64 * 1024);
        }
    }
    if (boot_census_s) {
        MemCensus::Report("boot");
        MemCensus::StartPeriodic(boot_census_s);
    }
    if (boot_taskmem_log_s) TaskMem::StartPeriodicLog(boot_taskmem_log_s);   // kurono.taskmem.log=N
    if (boot_churn && _binary_churn_elf_start) {
        Scheduler::SpawnKernelProcess("churn", churn_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_termrace) {
        Scheduler::SpawnKernelProcess("termrace", termrace_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_echildtest && _binary_echildtest_elf_start) {
        Scheduler::SpawnKernelProcess("echildtest", echildtest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_vforkexec && _binary_vforkexectest_elf_start) {
        Scheduler::SpawnKernelProcess("vforkexectest", vforkexectest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_ext4test && _binary_ext4test_elf_start) {
        Scheduler::SpawnKernelProcess("ext4test", ext4test_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    } else if (boot_ext4bench) {
        // the benchmark shares the runner (mount, guard, device scan) but does
        // not need /usr/bin/ext4test linked in.
        Scheduler::SpawnKernelProcess("ext4bench", ext4test_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (mmap_runner_wanted()) {   // datafs mmap/exec test runner, own file
        Scheduler::SpawnKernelProcess("mmaptest", mmap_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    MountTestMaybeSpawn(Kos::Cmdline());   // kurono.mounttest=1 two-volume mount test (mount worker)
    MkfsRunnerMaybeSpawn();   // kurono.mkfstest=1: format+EXT4TEST+bench
    if (boot_ext4win) {
        Scheduler::SpawnKernelProcess("ext4wintest", ext4win_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    // the datafs self-test (its own file, QEMU disks only): one call line.
    if (boot_has_token(boot_cmdline, "kurono.datafstest=1"))
        Scheduler::SpawnKernelProcess("datafstest", DataFsRunnerEntry, PRIO_NORMAL, 64, 32 * 1024);
    if (boot_has_token(boot_cmdline, "kurono.kvfstest=1"))
        Scheduler::SpawnKernelProcess("kvfstest", KvfsTestEntry, PRIO_NORMAL, 64, 32 * 1024);
    if (boot_fat32bench) {
        Scheduler::SpawnKernelProcess("fat32bench", fat32bench_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_ext4mounttest) {
        Scheduler::SpawnKernelProcess("ext4mounttest", ext4mounttest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_has_token(Kos::Cmdline(), "kurono.installertest=mkdata")) Scheduler::SpawnKernelProcess("insttest", InstallerDisk::SelfTestMkDataEntry, PRIO_NORMAL, 64, 32 * 1024);
    if (boot_mmapchurn && _binary_churn_elf_start) {
        Scheduler::SpawnKernelProcess("mmapchurn", mmapchurn_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_kldperm && _binary_churn_elf_start) {
        Scheduler::SpawnKernelProcess("kldperm", kldperm_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_elfreload && EmbeddedUserprogs::HasMuslHello()) {
        Scheduler::SpawnKernelProcess("elfreload", elfreload_runner_entry,
                                      PRIO_NORMAL, 64, 48 * 1024);
    }
    if (boot_memtest && _binary_memtest_elf_start) {
        Scheduler::SpawnKernelProcess("memtest", memtest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_kmemalloc && _binary_kmemalloc_elf_start) {
        Scheduler::SpawnKernelProcess("kmemalloc", kmemalloc_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_kshtest && EmbeddedUserprogs::HasKshTest()) {
        Scheduler::SpawnKernelProcess("kshtest", kshtest_runner_entry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_dsai && EmbeddedUserprogs::HasDsai()) {
        Scheduler::SpawnKernelProcess("dsai", dsai_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    // one complete picture of the machine in the log: every pci function,
    // usb, display, disks, ps/2, network. read-only.
    HwInfo::DumpAll();
    if (boot_has_token(boot_cmdline, "kurono.logstrip=1")) g_scr_strip = true;
    else SerialLogger::SetScreenHook(nullptr);   // the desktop draws from here on
    if (DiskLog::Ready()) {
        DiskLog::SetEager(false);   // the 1 s worker takes over from here
        Scheduler::SpawnKernelProcess("disklog", DiskLog::WorkerEntry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_has_token(boot_cmdline, "kurono.kprocret=1"))   // test: a kernel process whose entry returns must just end
        Scheduler::SpawnKernelProcess("kprocret", []() { SerialLogger::Log("[kprocret] returning\r\n"); }, PRIO_NORMAL, 16, 32);
    if (!boot_has_token(boot_cmdline, "kurono.oomguard=0")) OomGuard::Start();
    PowerManager::Start();   // one worker for power actions + the autosave cadence
    if (boot_power_steps)    // kurono.powertest
        Scheduler::SpawnKernelProcess("powertest", ScreenPower::BootTestEntry, PRIO_NORMAL, 32, 128);
    PowerSaver::Start();     // one worker sampling the battery once a second
    if (boot_claude) {
        Scheduler::SpawnKernelProcess("claude", ClaudeHost::BootRunnerEntry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_rtest) {
        Scheduler::SpawnKernelProcess("rtest", rtest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_audiotest) {
        Scheduler::SpawnKernelProcess("audiotest", audiotest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (g_pulseclient_mode[0])
        Scheduler::SpawnKernelProcess("pulseclient", pulseclient_entry, PRIO_NORMAL, 64, 16 * 1024);
    if (boot_audiotest2) {
        Scheduler::SpawnKernelProcess("audiotest2", audiotest2_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_mixtest) {
        Scheduler::SpawnKernelProcess("mixtest", mixtest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_mixdemo) {
        Scheduler::SpawnKernelProcess("mixdemo", mixdemo_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_usbaudiotest) {
        Scheduler::SpawnKernelProcess("usbaudiotest", usbaudiotest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_nettest) {
        Scheduler::SpawnKernelProcess("nettest", nettest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_netsoak) {
        Scheduler::SpawnKernelProcess("netsoak", netsoak_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_bbtest && EmbeddedUserprogs::HasBusybox()) {
        Scheduler::SpawnKernelProcess("bbtest", bbtest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    kld_firmware_init_once();
    WiFiFw::UnpackOnce();   // the setup ISO's Wi-Fi firmware
    // kurono.kldfw.test=<name>: ask the KURONO store for one firmware file, the
    // same call the native driver makes on a KVFS miss at first boot.
    if (boot_kldfw_test[0]) {
        char p[128]; int n = 0;
        const char* d = "/system/lib/firmware/";
        for (int i = 0; d[i] && n < 120; i++) p[n++] = d[i];
        for (int i = 0; boot_kldfw_test[i] && n < 127; i++) p[n++] = boot_kldfw_test[i];
        p[n] = 0;
        const char* fam = (boot_kldfw_test[0] == 'm' && boot_kldfw_test[1] == 'e') ? "mt7921e"
                        : (boot_kldfw_test[0] == 'r' && boot_kldfw_test[1] == 't') ? "rtw89"
                        : "iwlwifi";
        SerialLogger::Log("[kldfw-test] ensure ");
        SerialLogger::Log(p);
        SerialLogger::Log(" family ");
        SerialLogger::Log(fam);
        SerialLogger::Log("\r\n");
        KldFw::EnsureFileFamily(p, fam);
        int sz = KVFS::GetFileSize(p);
        SerialLogger::Log("[kldfw-test] KVFS size ");
        SerialLogger::LogDec(sz);
        SerialLogger::Log("\r\n");
    }
    if (boot_gpupower) {
        __atomic_store_n(&g_gpupower_busy, true, __ATOMIC_RELEASE);
        Scheduler::SpawnKernelProcess("gpupower", gpupower_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_kldacpi) {
        Scheduler::SpawnKernelProcess("kld-acpi", kldacpi_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_kldapitest) {
        Scheduler::SpawnKernelProcess("kld-apitest", kld_apitest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    // the touchpad driver is on by default, through the shared start guard:
    // Settings > Accessibility > Touchpad, or kurono.touchpad=0 / hw.touchpad=0
    // the same container reads the battery, the charger and the lid (kurono.battery=0: not).
    bool want_pad = !boot_has_token(boot_cmdline, "kurono.touchpad=0") &&
        (boot_has_token(boot_cmdline, "kurono.touchpad=1") || UIConfig::Int("input.touchpad_driver", 1));
    bool want_batt = !boot_has_token(boot_cmdline, "kurono.battery=0");
    if (!boot_kldi2chid && !boot_safe && (want_pad || want_batt)) {
        if (boot_has_token(boot_cmdline, "kurono.touchpad=0") || boot_has_token(boot_cmdline, "kurono.touchpad=1")) KldAuto::SetTouchpadFlag(want_pad);
        KldAuto::SetPowerWanted(want_pad, want_batt);
        if (!KldAuto::StartFamily("i2chid"))
            SerialLogger::Log("[touchpad] i2chid container not available\r\n");
        if (want_pad && !boot_has_token(boot_cmdline, "kurono.tp.check=0")) KldTouch::StartCheck();
    }
    if (boot_kldi2chid) {
        Scheduler::SpawnKernelProcess("kld-i2chid", kld_i2chid_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_kldiwlwifi) {
        Scheduler::SpawnKernelProcess("kld-iwlwifi", kld_iwlwifi_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_kldbench && EmbeddedUserprogs::HasKldBench()) {
        // the bench spawns the container itself in kld mode.
        Scheduler::SpawnKernelProcess("kld-bench", kldbench_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    } else if (boot_kld && EmbeddedUserprogs::HasKldE1000e()) {
        Scheduler::SpawnKernelProcess("kld-run", kld_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (!boot_safe && KldBt::Enabled()) {
        Scheduler::SpawnKernelProcess("kld-bt", KldBt::RunnerEntry,
                                      PRIO_LOW, 64, 16 * 1024);
    }
    if (boot_kldauto) {
        Scheduler::SpawnKernelProcess("kld-auto", KldAuto::RunnerEntry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_has_token(boot_cmdline, "kurono.kld.latetest=stop")) KldAuto::LateTest(1);
    if (boot_has_token(boot_cmdline, "kurono.kld.latetest=crash")) KldAuto::LateTest(2);
    if (boot_has_token(boot_cmdline, "kurono.kld.latetest=once")) KldAuto::LateTest(3);
    if (boot_has_token(boot_cmdline, "kurono.kld.latetest=exit")) KldAuto::LateTest(4);
    if (boot_has_token(boot_cmdline, "kurono.kld.latetest=fail")) KldAuto::LateTest(5);
    if (boot_has_token(boot_cmdline, "kurono.kld.latetest=park")) KldAuto::LateTest(6);
    if (boot_has_token(boot_cmdline, "kurono.ksa.endtest=1"))
        Scheduler::SpawnKernelProcess("ksa-endtest", KernelProcesses::KsaEndingTestEntry, PRIO_NORMAL, 64, 32 * 1024);
    Scheduler::SpawnKernelProcess("igpu-start", KldGpuAuto::Entry, PRIO_NORMAL, 64, 64 * 1024);
    Scheduler::SpawnKernelProcess("nvidia-start", KldNvidia::Entry, PRIO_NORMAL, 64, 64 * 1024);   // kurono.kld.nvidia=0
    if (WifiAuto::Wanted()) {
        Scheduler::SpawnKernelProcess("wiauto", WifiAuto::Entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_fingertest) Scheduler::SpawnKernelProcess("fingertest", KldInput::FingerTestEntry, PRIO_NORMAL, 64, 64 * 1024);
    if (boot_kldtaptest) {
        Scheduler::SpawnKernelProcess("kldtaptest", KldInput::TapTestEntry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (KldAudio::Wanted()) {
        // the kld backend is Ready only while its container holds the ring, so
        // the mixer has to follow the attach/detach (and fall back to a native
        // backend when the container goes away).
        Scheduler::SpawnKernelProcess("kld-audio-follow", KldAudio::FollowEntry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    // TestNeedsResultRunner covers the audio families and virtio_gpu, so the check has to ask it as
    // well. Without that, a kldtest that proves itself with a result file never gets its runner.
    if (boot_kldtest && (KldAuto::TestNeedsNetRunner(g_kldtest_family) ||
                         KldAuto::TestNeedsResultRunner(g_kldtest_family))) {
        Scheduler::SpawnKernelProcess("kldtest", kldtest_runner_entry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_kldtest && KldAuto::TestNeedsDiskRunner(g_kldtest_family)) {
        Scheduler::SpawnKernelProcess("klddisk", KldDisk::SelfTestEntry,
                                      PRIO_NORMAL, 64, 32 * 1024);
    }
    if (boot_kldtest && KldAuto::TestNeedsInputRunner(g_kldtest_family)) {
        // kld_usb item 4: the usbxhci container's usbhid forwards a keyboard
        // report; this runner proves it reached InputManager.
        Scheduler::SpawnKernelProcess("kldhid", KldInput::SelfTestEntry,
                                      PRIO_NORMAL, 64, 16 * 1024);
    }
    if (g_kld_acpi_events) {
        Scheduler::SpawnKernelProcess("kld-power-watch", KldAcpiEvents::WatchEntry,
                                      PRIO_LOW, 64, 8 * 1024);
    }
    if (boot_kldstats) {
        Scheduler::SpawnKernelProcess("kld-stats", kld_stats_entry,
                                      PRIO_LOW, 64, 8 * 1024);
    }
    if (KldDisplay::Wanted() && KldDisplay::GetMode() == KldDisplay::MODE_PATTERN) {
        Scheduler::SpawnKernelProcess("kld-display-pattern", KldDisplay::PatternEntry,
                                      PRIO_NORMAL, 64, 64 * 1024);
    }
    if (boot_kldmsixcheck) {
        Scheduler::SpawnKernelProcess("kld-msixcheck", KldAuto::MsixCheckEntry,
                                      PRIO_NORMAL, 64, 16 * 1024);
    }

    SerialLogger::Log("Entering main loop\r\n");

    // completion markers emitted to com1 so a headless qemu serial log shows the boot
    // reaching each stage, with one line as each lands.
    SerialLogger::Log("KURONO_PHASE_9_COMPLETE\r\n");
    SerialLogger::Log("KURONO_PHASE_1_COMPLETE\r\n");
    SerialLogger::Log("KURONO_PHASE_2_COMPLETE\r\n");
    SerialLogger::Log("KURONO_PHASE_3_COMPLETE\r\n");
    SerialLogger::Log("KURONO_PHASE_4_COMPLETE\r\n");
    SerialLogger::Log("KURONO_PHASE_5_COMPLETE\r\n");
    SerialLogger::Log("KURONO_PHASE_6_COMPLETE\r\n");
    SerialLogger::Log("KURONO_PHASE_7_COMPLETE\r\n");
    SerialLogger::Log("KURONO_PHASE_8_COMPLETE\r\n");

    Mouse::SetAutoDraw(false);
    // test hook: start with the cursor hidden to exercise the show-on-input
    // path a usb-only laptop takes when the ps/2 port never answered.
    if (boot_has_token(boot_cmdline, "kurono.mouse.hide=1")) Mouse::Hide();

    /* GUI autorun: after a short warmup, open the Terminal app and queue a single command
              (via cmdline `kurono.gui.run=...`). Headless QEMU runs use it to debug interactive flows.
              Plumbed into GUIProcess via KernelProcesses::SetGuiAutorun(). */
    cli_decode_command(boot_gui_run);
    KernelProcesses::SetGuiAutorun(boot_gui_run);
    bool gui_autorun_armed = (boot_gui_run[0] != 0);
    (void)gui_autorun_armed;
    uint32_t gui_autorun_ms_target = Timer::GetTicks() + (boot_fastrun ? 250u : 4000u);
    (void)gui_autorun_ms_target;

    // arm the interactive ksa prompt demo so the gui process fires the real
    // on-screen modal once the desktop is up (kurono.ksa.prompt).
    if (boot_ksa_prompt) {
        SerialLogger::Log("[KSA] interactive prompt demo armed (kurono.ksa.prompt)\r\n");
        KernelProcesses::ArmKsaPromptDemo(boot_ksa_prompt_cred);
        extern bool g_ksa_prompt_demo_lock;
        extern uint64_t g_ksa_prompt_demo_at_ms;
        g_ksa_prompt_demo_lock = boot_has_token(boot_cmdline, "kurono.ksa.prompt.lock=1");
        {
            char pd[16] = {0};
            if (boot_get_value(boot_cmdline, "kurono.ksa.prompt.delay", pd, (int)sizeof(pd))) {
                uint64_t sec = 0;
                for (int i = 0; pd[i] >= '0' && pd[i] <= '9'; i++) sec = sec * 10 + (uint64_t)(pd[i] - '0');
                if (sec) g_ksa_prompt_demo_at_ms = Timer::GetRealMs64() + sec * 1000ull;
            }
        }
    }

    // arm the kj-scripted animation demo so the gui process runs the shipped
    // accent-animation .kj once the desktop is up (kurono.kjdemo).
    if (boot_kj_demo) {
        SerialLogger::Log("[KJ] scripted animation demo armed (kurono.kjdemo)\r\n");
        KernelProcesses::ArmKjDemo();
    }

    // Preemptive multitasking switch-over
    // For graphical / headless boots we hand control to the new scheduler.
    // Spawn the seven canonical kernel processes (Network/Input/Audio/GUI/
    // Shell/Logging/Scheduler), then call Scheduler::Start() - this enables
    // IRQs and never returns.  The text-only and console-realtime fallbacks
    // below still use the polling loop so emergency boot keeps working
    // even if the preemptive path is later disabled at compile time.
    if (has_display) {
        // must precede SpawnAll: the gui process samples the grace at entry.
        if (boot_fastrun) KernelProcesses::SetAutorunDelayMs(250u);
        if (boot_fpsbench) KernelProcesses::SetFpsBench(boot_fpsbench);
        if (boot_has_token(boot_cmdline, "kurono.pacesleep=1")) KernelProcesses::SetPaceSleep(true);   // 4e
        // the b3-pacer pacing experiments: off by default.
        // latepoll + hold default ON since opt-240 batch 1; =0 reverts each. spin/vsync/lazytm stay opt-in until laptop proof.
        if (!boot_has_token(boot_cmdline, "kurono.input.latepoll=0")) KernelProcesses::SetInputLatePoll(true);
        if (!boot_has_token(boot_cmdline, "kurono.pace.hold=0")) FramePacer::SetHold(true);
        if (boot_has_token(boot_cmdline, "kurono.pace.even=0")) FramePacer::SetEven(false);
        if (boot_has_token(boot_cmdline, "kurono.holdlog=0")) StallRec::SetHoldLog(false);
        if (boot_has_token(boot_cmdline, "kurono.pointer.smooth=0")) Mouse::SetSmooth(false);
        KernelProcesses::SetFrameTiming(!boot_has_token(boot_cmdline, "kurono.wl.commitpoke=0"), !boot_has_token(boot_cmdline, "kurono.wl.earlycb=0"),
                                        !boot_has_token(boot_cmdline, "kurono.pace.keepgrid=0"));
        if (boot_has_token(boot_cmdline, "kurono.theme.easeout=0")) Theme::SetSwitchEaseOut(false);
        if (boot_has_token(boot_cmdline, "kurono.wl.dmgparts=0")) WaylandServer::SetDamageParts(false);
        if (boot_has_token(boot_cmdline, "kurono.tp.fine=0")) KldInput::SetFineScroll(false);   // whole notches from the pad
        if (boot_has_token(boot_cmdline, "kurono.input.wake=0")) KernelProcesses::SetInputWake(false);
        if (boot_has_token(boot_cmdline, "kurono.input.trylock=0")) KernelProcesses::SetInputTryLock(false);
        if (boot_has_token(boot_cmdline, "kurono.svc.yield=0")) KernelProcesses::SetSvcYield(false);
        if (boot_has_token(boot_cmdline, "kurono.pace.spin=1")) {
            KernelProcesses::SetPaceSpin(true);
            FramePacer::SetSpin(true);
        }
        if (boot_has_token(boot_cmdline, "kurono.pace.vsync=1")) FramePacer::SetVsyncLock(true);
        if (boot_has_token(boot_cmdline, "kurono.pacetrace=1")) FramePacer::SetPaceTrace(true);
        if (boot_has_token(boot_cmdline, "kurono.gui.lazytm=1")) KernelProcesses::SetGuiLazyTaskMgr(true);
        if (boot_fpsbench == 3) Graphics::SetForceFullPresent(true);
        if (boot_pacetest) KernelProcesses::SetPaceTest(boot_pacetest);
        Scheduler::SpawnKernelProcess("hwtrial", HwTrial::BootEntry, PRIO_NORMAL, 64, 64 * 1024);
        if (KldIommu::ReportWanted())
            Scheduler::SpawnKernelProcess("iommu-report", KldIommu::ReportEntry, PRIO_LOW, 64, 32 * 1024);
        WorkAgent::Start();   // only in a test guest
        int spawned = KernelProcesses::SpawnAll();
        SerialLogger::Log("[Kernel] Kernel processes spawned: ");
        SerialLogger::LogDec(spawned);
        SerialLogger::Log("\r\n");
        FreezeRec::SpawnTest();   // kurono.freezetest=N runner, never in a normal boot
        RuntimeLog::LogBoot("preemptive scheduler engaged");
        // kmemx: apply the persisted config (kmemx.enabled/pool_pct/threshold)
        // and, if enabled, start the compression worker so it joins the scheduler
        // with the canonical processes. logs the boot banner.
        KMemX::ApplyConfig();
        // bring up kinit AFTER the canonical kernel processes: it adopts the
        // already-running in-kernel services (klog/knet/kdbus/kwayland/kaudio)
        // as supervised units, sequences the boot targets (which start the
        // kpkg-daemon / kupdate / ksecurity workers via their start hooks), and
        // spawns its crash monitor - all joining the scheduler.
        KernelHeap::LogMemReport("pre-kinit");
        KInit::Boot();
        // headless kinit self-tests: run off the gui loop so the bounded waits
        // never stall rendering.
        if (boot_kinit_test) {
            g_kinit_test_poweroff = boot_kinit_poweroff;
            Scheduler::SpawnKernelProcess("kinit-selftest", kinit_selftest_entry, PRIO_LOW, 64, 16 * 1024);
        }
        // warm os switch: now that the scheduler and desktop are up, arm the pch
        // tco watchdog (kurono.wdt=SECS) and start the wsd heartbeat that only
        // pets it while the system is alive. then run the ws self-test if asked.
        // all no-ops unless a warm-switch flag was set.
        HotSwap::StartWorker();
        if (WarmSwitch::Active()) {
            if (WarmSwitch::WdtOnBoot()) {
                WarmSwitch::WdtArm(WarmSwitch::WdtSecs());
                WarmSwitch::StartHeartbeat();
            }
            if (WarmSwitch::WsTestRequested()) WarmSwitch::RunSelfTest();
            WarmSwitch::StartAutoBack();   // kurono.ws.autoback / paniktest
        }
        // headless kdf crash-recovery self-test: spawn the runner off the gui loop.
        // the test driver was registered before KInit::Boot (so it is a known unit
        // started at the user target); the runner faults it + checks recovery. a
        // bigger kernel stack since RunGuarded + the fault unwind run on it.
        if (boot_kdf_test) {
            KDF::SetCrashTestPoweroff(boot_kdf_poweroff);
            Scheduler::SpawnKernelProcess("kdf-selftest", kdf_selftest_entry, PRIO_LOW, 64, 32 * 1024);
        }
        // (the kmemx self-test runs inline earlier in kernel_main - see the
        //  boot_kmemx_test block near kfsbench - so it is mode-independent and
        //  needs no gui-path kproc here.)
        Scheduler::Start();
        // Unreachable.
    }

    // Fallback polling loop for text-only / console-realtime boots.
    while (true) {
        // advance system time by real elapsed ms (pit-polled)
        uint32_t real_elapsed = Timer::ElapsedSinceLast();
        if (real_elapsed > 0) {
            TimeManager::AdvanceByMs(real_elapsed);
        }

        // check for deferred resolution change (between frames, before rendering)
        if (frame_counter % 8 == 0) {
            SettingsApp::PollDeferredActions();
        }

        // tick audio drivers (poll-based buffer management)
        Audio::Tick();
        AC97::Tick();
        // pump the unified audio mixer -> backend pipeline.  Pulls one
        // PERIOD_FRAMES (1024 frames @ 48 kHz = 21 ms) from every
        // active stream, mixes, applies master gain + EQ + limiter,
        // and submits to the active backend.
        AudioServer::Tick();

        if (TCPStack::IsUp()) {
            TCPStack::Tick();
        } else if (E1000::IsDetected() && (frame_counter & 3) == 0) {
            E1000::Poll();
        }
        Dhcp::Tick();   // no network process in this fallback loop

        InputManager::Poll();
        Scheduler::Tick();

        if (has_display) {
            // drain all mouse events from the ring buffer
            int scroll_delta = 0;
            while (Mouse::HasEvent()) {
                Mouse::Event mevt = Mouse::GetEvent();
                if (mevt.type == 3) {
                    scroll_delta += mevt.dz;
                    continue;
                }
                if (mevt.type == 1 || mevt.type == 2) {
                    WindowManager::HandlePointerButton(mevt.x, mevt.y,
                        (int)mevt.button, mevt.type == 1);
                }
            }

            // forward input to desktop environment
            bool mouse_clicked = Mouse::LeftClicked();
            bool mouse_down = Mouse::IsLeftDown(); // true while button held - enables dragging

            // drain all keyboard chars per frame to eliminate input lag
            // first call includes mouse state, subsequent calls are keyboard-only
            char kb_char = 0;
            if (Keyboard::HasChar()) kb_char = Keyboard::GetChar();
            DesktopEnvironment::HandleInput(Mouse::mx, Mouse::my, mouse_down, mouse_clicked, kb_char);
            while (Keyboard::HasChar()) {
                kb_char = Keyboard::GetChar();
                // real held state, not false: a hardcoded false here spuriously
                // toggled the wl_pointer button edge mid-hold = double clicks.
                DesktopEnvironment::HandleInput(Mouse::mx, Mouse::my, Mouse::IsLeftDown(), false, kb_char);
            }

            {
        int notches = WaylandServer::PumpFinger(Mouse::mx, Mouse::my);   // two fingers on the pad
        Window* fw = notches ? WindowManager::GetFocusedWindow() : nullptr;
        if (fw && fw->input && !WaylandServer::IsWaylandWindow(fw->id)) { TaskMem::WindowScope _tms(fw->id); fw->input(fw, 3, notches, 0); }
    }
            // forward scroll to the surface under the pointer (matches PumpUI).
            if (scroll_delta != 0) {
                WaylandServer::ForwardWheelSteps(Mouse::mx, Mouse::my, scroll_delta);   // flips to the wl axis sign
                Window* fw = WindowManager::GetFocusedWindow();
                if (fw && fw->input && !WaylandServer::IsWaylandWindow(fw->id)) {
                    { TaskMem::WindowScope _tms(fw->id); fw->input(fw, 3, scroll_delta, 0); } // event 3 = scroll
                }
            }

            if (gui_autorun_armed && (int32_t)(Timer::GetTicks() - gui_autorun_ms_target) >= 0) {
                gui_autorun_armed = false;
                SerialLogger::Log("[gui-autorun] launching terminal + queuing: ");
                SerialLogger::Log(boot_gui_run);
                SerialLogger::Log("\r\n");
                TerminalApp::Open();
                TerminalApp::EnqueueCommand(boot_gui_run);
            }

            DesktopEnvironment::Update();

            // sign-out: tear down windows and re-show the lock screen
            if (DesktopEnvironment::ConsumeLogoutRequest()) {
                SerialLogger::Log("[Session] Logout requested\r\n");
                WindowManager::CloseAll();
                UserManager::Logout();
                LockScreen::Show();
                Keyboard::FlushBuffers();
                Mouse::SetAutoDraw(false);
                // the lock ui owned the scanned buffer: repaint everything.
                Graphics::MarkDirty(0, 0, Graphics::GetWidth(), Graphics::GetHeight());
                Graphics::MarkUIDirty();
                continue;  // skip render this frame, restart loop fresh
            }

            // refresh task manager periodically - every 300 frames (~2s)
            if (frame_counter % 300 == 0) {
                TaskManagerApp::RefreshProcesses();
            }

            // Frame pacing (display.vsync) + adaptive half-rate
            // Graphics::ShouldRender() returns true when at least
            // target_frame_time_us microseconds have elapsed since the
            // previous Present.  When we miss the budget for several
            // consecutive frames we automatically halve the rate so
            // the user sees consistent (if lower) frame delivery.
            static int  s_overrun_streak = 0;
            static int  s_undershoot_streak = 0;
            static bool s_at_half_rate = false;
            static uint32_t s_frame_start_us = 0;
            static const uint32_t OVERRUN_TOLERANCE_US = 2000; // 2ms slack
            uint32_t now_us = TimeManager::NowUTC().us;
            if (!Graphics::ShouldRender()) {
                __asm__ __volatile__("pause");
                continue;
            }
            // measure previous frame duration
            uint32_t frame_dur_us = (s_frame_start_us == 0) ? 0
                                       : (now_us - s_frame_start_us);
            s_frame_start_us = now_us;
            if (UIConfig::Bool("display.adaptive_sync", true) &&
                UIConfig::Bool("display.vsync", true)) {
                uint32_t budget = 1000000u / Graphics::GetTargetFPS();
                if (frame_dur_us > budget + OVERRUN_TOLERANCE_US) {
                    s_overrun_streak++;
                    s_undershoot_streak = 0;
                    if (!s_at_half_rate && s_overrun_streak >= 8) {
                        // halve the target FPS, but never below 30
                        uint32_t cur = Graphics::GetTargetFPS();
                        uint32_t halved = cur / 2;
                        if (halved < 30) halved = 30;
                        Graphics::SetTargetFPS(halved);
                        s_at_half_rate = true;
                        s_overrun_streak = 0;
                    }
                } else {
                    s_undershoot_streak++;
                    s_overrun_streak = 0;
                    if (s_at_half_rate && s_undershoot_streak >= 120) {
                        // sustained head-room - try original rate again
                        int cfg_hz = UIConfig::Int("display.refresh_hz", 60);
                        if (cfg_hz < 24)  cfg_hz = 24;
                        if (cfg_hz > 360) cfg_hz = 360;
                        Graphics::SetTargetFPS((uint32_t)cfg_hz);
                        s_at_half_rate = false;
                        s_undershoot_streak = 0;
                    }
                }
            }

            // During window drag/resize, clear the back buffer to eliminate
            // frame tearing from stale content at the window's old position.
            // the damage list already repaints the old and new window
            // footprints; the full-screen fill cost a complete frame copy per
            // drag and, with zero-copy, wrote the buffer the panel scans.

            // redraw every frame for full smoothness
            DesktopEnvironment::Render();

            // fps counter update - using real pit-polled time
            frame_counter++;
            fps_counter++;
            uint32_t now_ms = Timer::GetRealMs();
            if (now_ms - last_fps_ms >= 1000) {
                displayed_fps = fps_counter;
                fps_counter = 0;
                last_fps_ms = now_ms;
            }

            // fps pill, off unless ui.fps=on (f12 hud shows it too)
            if (UIConfig::Bool("ui.fps", false)) {
                char fps_str[16] = "FPS ";
                char num_buf[8];
                int val = (int)displayed_fps;
                if (val == 0) { num_buf[0] = '0'; num_buf[1] = 0; }
                else {
                    char tmp[8]; int n = 0;
                    while (val > 0 && n < 7) { tmp[n++] = '0' + (val % 10); val /= 10; }
                    for (int i = 0; i < n; i++) num_buf[i] = tmp[n - 1 - i];
                    num_buf[n] = 0;
                }
                int si = 4;
                for (int i = 0; num_buf[i] && si < 14; i++) fps_str[si++] = num_buf[i];
                fps_str[si] = 0;
                int sw = Graphics::GetWidth();
                int pill_w = si * 8 + 16;
                int tx = sw - pill_w - 6;
                // semi-transparent dark pill with accent border
                Graphics::FillRoundedRect(tx, 6, pill_w, 22, 11, 0xB0101020);
                Graphics::DrawString(tx + 8, 10, fps_str, 0xFF00E676, 0xFF000000);
            }

            Mouse::DrawAt(Mouse::mx, Mouse::my);
            Graphics::SwapBuffers();
        } else if (boot_console_realtime || boot_text_only) {
            static uint32_t last_console_ms = 0;
            uint32_t now_ms = Timer::GetRealMs();
            if (now_ms - last_console_ms >= 1000) {
                last_console_ms = now_ms;

                char up[16];
                char proc[16];
                vga_u32_to_dec(now_ms / 1000, up, sizeof(up));
                vga_u32_to_dec((uint32_t)Scheduler::GetProcessCount(), proc, sizeof(proc));

                char line0[81] = "Kurono Console Mode | realtime status";
                char line1[81] = "Uptime: ";
                int p = 8;
                for (int i = 0; up[i] && p < 78; i++) line1[p++] = up[i];
                line1[p++] = 's'; line1[p] = 0;

                char line2[81] = "Processes: ";
                p = 11;
                for (int i = 0; proc[i] && p < 78; i++) line2[p++] = proc[i];
                line2[p] = 0;

                char line3[81] = "Mouse: x=";
                char mx[16], my[16];
                vga_u32_to_dec((uint32_t)(Mouse::mx < 0 ? 0 : Mouse::mx), mx, sizeof(mx));
                vga_u32_to_dec((uint32_t)(Mouse::my < 0 ? 0 : Mouse::my), my, sizeof(my));
                p = 9;
                for (int i = 0; mx[i] && p < 78; i++) line3[p++] = mx[i];
                if (p < 78) line3[p++] = ' ';
                if (p < 78) line3[p++] = 'y';
                if (p < 78) line3[p++] = '=';
                for (int i = 0; my[i] && p < 78; i++) line3[p++] = my[i];
                line3[p] = 0;

                vga_write_line(20, line0, 0x0B);
                vga_write_line(21, line1, 0x0F);
                vga_write_line(22, line2, 0x0F);
                vga_write_line(23, line3, 0x0F);
                vga_write_line(24, "Press reboot if needed. Running poll-only kernel loop.", 0x07);
            }
        }

        // tight pit-polling pacing loops can throttle whpx heavily.
        // keep rendering loop effectively uncapped for high-refresh smoothness.
        (void)TARGET_FRAME_MS;
    }
}
