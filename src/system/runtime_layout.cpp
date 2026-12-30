#include "runtime_layout.h"
#include "../kernel/memacct.h"   // real meminfo
#include "../fs/kvfs.h"
#include "../drivers/serial.h"
#include "../drivers/cpu_detect.h"   // real /system/proc/cpuinfo
#include "../kernel/buddy.h"
#include "../kernel/slab.h"
#include "../kernel/hrtimer.h"
#include "../net/network.h"
#include "../proc/scheduler.h"
#include "../kernel/time.h"      // the clock's zone files
#include "../system/ui_config.h"
#include "../drivers/timer.h"
#include "../proc/smp.h"
#include "../linux/linux_syscall.h"   // GetRandomBytes
#include "claude_host.h"              // the CA bundle

namespace {

const char* g_lib_search[] = {
    "/system/lib",
    "/system/lib/kurono",
    "/system/lib/x86_64-linux-gnu",
    "/apps/lib",
    "/system/local/lib",
    nullptr
};

void mk(const char* path, uint16_t mode) {
    KVFS::Mkdirs(path);
    KVFS::Chmod(path, mode);
}

void wr(const char* path, const char* contents) {
    KVFS::WriteString(path, contents);
}

// one random id per install, made on the first boot and kept in the saved /etc.
// programs use it to tell machines apart.
char g_machine_id[33] = "";
bool id_ok(const char* s) {
    for (int i = 0; i < 32; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    return true;
}
void load_machine_id() {
    if (KVFS::ReadFile("/etc/machine-id", g_machine_id, 32) == 32 && id_ok(g_machine_id)) return;
    uint8_t r[16] = {0};
    LinuxSyscall::GetRandomBytes(r, sizeof(r));
    r[6] = (uint8_t)((r[6] & 0x0F) | 0x40); r[8] = (uint8_t)((r[8] & 0x3F) | 0x80);   // a v4 id, as systemd makes them
    for (int i = 0; i < 16; i++) {
        g_machine_id[i * 2]     = "0123456789abcdef"[r[i] >> 4];
        g_machine_id[i * 2 + 1] = "0123456789abcdef"[r[i] & 15];
    }
    char line[34];
    for (int i = 0; i < 32; i++) line[i] = g_machine_id[i];
    line[32] = '\n'; line[33] = 0;
    KVFS::Mkdirs("/etc");
    KVFS::WriteString("/etc/machine-id", line);
}

int rl_put(char* b, int p, int mx, const char* s) {
    while (*s && p < mx - 1) b[p++] = *s++;
    b[p] = 0;
    return p;
}
int rl_dec(char* b, int p, int mx, int v) {
    char t[12]; int n = 0;
    if (v == 0) t[n++] = '0';
    while (v > 0) { t[n++] = (char)('0' + v % 10); v /= 10; }
    while (n && p < mx - 1) b[p++] = t[--n];
    b[p] = 0;
    return p;
}

// render the detected cpu, so an app reading /system/proc/cpuinfo does not see a
// hardcoded modern-intel snapshot on a core2.
int format_cpuinfo(char* b, int mx) {
    CpuInfo cpu = CPUDetect::GetInfo();
    const char* vendor = cpu.vendor_string[0] ? cpu.vendor_string : "unknown";
    const char* brand = cpu.brand_string[0] ? cpu.brand_string : vendor;
    int mhz = cpu.frequency.base_mhz > 0 ? cpu.frequency.base_mhz : 1000;
    int cache_kb = 0;
    for (int i = 0; i < cpu.num_caches; i++)
        if (cpu.cache[i].size_kb > cache_kb) cache_kb = cpu.cache[i].size_kb;
    int p = 0;
    p = rl_put(b, p, mx, "processor\t: 0\nvendor_id\t: "); p = rl_put(b, p, mx, vendor);
    p = rl_put(b, p, mx, "\ncpu family\t: "); p = rl_dec(b, p, mx, cpu.family);
    p = rl_put(b, p, mx, "\nmodel\t\t: "); p = rl_dec(b, p, mx, cpu.model);
    p = rl_put(b, p, mx, "\nmodel name\t: "); p = rl_put(b, p, mx, brand);
    p = rl_put(b, p, mx, "\nstepping\t: "); p = rl_dec(b, p, mx, cpu.stepping);
    p = rl_put(b, p, mx, "\ncpu MHz\t\t: "); p = rl_dec(b, p, mx, mhz);
    p = rl_put(b, p, mx, ".000\ncache size\t: "); p = rl_dec(b, p, mx, cache_kb);
    p = rl_put(b, p, mx, " KB\nphysical id\t: 0\nsiblings\t: ");
    p = rl_dec(b, p, mx, cpu.topology.logical_cores > 0 ? cpu.topology.logical_cores : 1);
    p = rl_put(b, p, mx, "\ncpu cores\t: ");
    p = rl_dec(b, p, mx, cpu.topology.physical_cores > 0 ? cpu.topology.physical_cores : 1);
    p = rl_put(b, p, mx, "\nfpu\t\t: yes\nfpu_exception\t: yes\ncpuid level\t: ");
    p = rl_dec(b, p, mx, (int)cpu.max_cpuid);
    p = rl_put(b, p, mx, "\nwp\t\t: yes\nflags\t\t:");
    p += CPUDetect::FormatFeatureFlags(b + p, mx - 1 - p);
    p = rl_put(b, p, mx, "\nbugs\t\t:\nbogomips\t: ");
    p = rl_dec(b, p, mx, mhz * 2);
    p = rl_put(b, p, mx, ".00\naddress sizes\t: 39 bits physical, 48 bits virtual\n\n");
    return p;
}

// "0" or "0-19": the cpus that came up. a fixed "0" told every program that sizes its
// thread pool from it that the machine has one cpu.
bool link_up() {
    NetworkInterface* ni = Network::GetInterfaces();
    for (int i = 0; i < Network::GetInterfaceCount(); i++)
        if (ni[i].name[0] == 'e' && ni[i].state == NIC_UP) return true;
    return false;
}
void write_cpu_lists() {
    int n = (int)SMP::CpuCount();
    char b[24]; int p = rl_put(b, 0, sizeof(b), "0");
    if (n > 1) { p = rl_put(b, p, sizeof(b), "-"); p = rl_dec(b, p, sizeof(b), n - 1); }
    rl_put(b, p, sizeof(b), "\n");
    wr("/system/sys/devices/system/cpu/online", b);
    wr("/system/sys/devices/system/cpu/possible", b);
    wr("/system/sys/devices/system/cpu/present", b);
}

}  // namespace

namespace RuntimeLayout {

const char* MachineId() { return g_machine_id; }

void Init() {
    SerialLogger::Log("[RuntimeLayout] Seeding kurono fs layout...\r\n");

    // Top-level system tree
    static const char* dirs[] = {
        "/system",
        "/system/bin",
        "/system/lib",
        "/system/lib/kurono",
        "/system/lib/x86_64-linux-gnu",
        "/system/libexec",
        "/system/etc",
        "/system/etc/ld.so.conf.d",
        "/system/etc/security",
        "/system/etc/dbus-1",
        "/system/etc/dbus-1/session.d",
        "/system/etc/dbus-1/system.d",
        "/system/etc/pulse",
        "/system/etc/pulse/daemon.conf.d",
        "/system/etc/wayland",
        "/system/etc/X11",
        "/system/etc/gtk-3.0",
        "/system/etc/fonts",
        "/system/etc/fonts/conf.d",
        "/system/share",
        "/system/share/applications",
        "/system/share/icons",
        "/system/share/fonts",
        "/system/share/mime",
        "/system/share/locale",
        "/system/include",
        "/system/local",
        "/system/local/bin",
        "/system/local/lib",
        "/system/fonts",
        "/system/fonts/truetype",
        "/system/ssl",
        "/system/ssl/certs",
        "/system/ssl/private",
        "/system/run",
        "/system/run/user",
        "/system/run/user/1000",
        "/system/run/user/1000/pulse",
        "/system/run/user/1000/wayland",
        "/system/run/user/1000/dbus-1",
        "/system/run/user/1000/dbus-1/services",
        "/system/run/lock",
        "/system/run/dbus",
        "/system/log",
        "/system/log/journal",
        "/system/tmp",
        "/system/var",
        "/system/var/cache",
        "/system/var/lib",
        "/system/var/lib/dbus",
        "/system/var/spool",
        "/system/dev",
        "/system/dev/snd",
        "/system/dev/dri",
        "/system/dev/input",
        "/system/dev/shm",
        "/system/dev/pts",
        "/system/dev/disk",
        "/system/dev/disk/by-label",
        "/system/dev/disk/by-uuid",
        "/system/proc",
        "/system/proc/self",
        "/system/proc/sys",
        "/system/proc/sys/kernel",
        "/system/proc/sys/vm",
        "/system/proc/sys/net",
        "/system/proc/sys/net/core",
        "/system/proc/sys/net/ipv4",
        "/system/proc/sys/fs",
        "/system/proc/net",
        "/system/proc/bus",
        "/system/proc/bus/input",
        "/system/sys",
        "/system/sys/class",
        "/system/sys/class/net",
        "/system/sys/class/drm",
        "/system/sys/class/sound",
        "/system/sys/devices",
        "/system/sys/devices/system",
        "/system/sys/devices/system/cpu",
        "/system/sys/fs",
        "/apps",
        "/apps/lib",
        "/apps/bin",
        "/home",
        "/home/user",
        "/home/user/.config",
        "/home/user/.config/dconf",
        "/home/user/.config/gtk-3.0",
        "/home/user/.config/pulse",
        "/home/user/.local",
        "/home/user/.local/share",
        "/home/user/.local/share/applications",
        "/home/user/.local/share/fonts",
        "/home/user/.local/share/mime",
        "/home/user/.cache",
        "/home/user/.cache/mesa_shader_cache",
        "/home/user/.cache/fontconfig",
        "/home/user/.mozilla",
        "/home/user/.mozilla/firefox",
        "/home/user/Desktop",
        "/home/user/Documents",
        "/home/user/Downloads",
        "/home/user/Pictures",
        "/home/user/Music",
        "/home/user/Videos",
        nullptr
    };
    for (int i = 0; dirs[i]; i++) KVFS::Mkdirs(dirs[i]);

    // Sticky bit on /tmp + /system/tmp (mode 1777).  KVFS's mode field
    // holds the low 12 bits, so we OR sticky 01000 in.
    KVFS::Chmod("/system/tmp", 01777);
    KVFS::Chmod("/system/run/user/1000", 0700);
    KVFS::Chown("/system/run/user/1000", 1000, 1000);
    KVFS::Chown("/home/user", 1000, 1000);

    // /system/etc
    char host[80]; int hn = rl_put(host, 0, 78, UIConfig::Str("system.hostname", "kurono"));
    rl_put(host, hn, 80, "\n");
    wr("/system/etc/hostname", host);
    wr("/system/etc/hosts",
       "127.0.0.1   localhost kurono\n"
       "::1         localhost ip6-localhost ip6-loopback\n"
       "fe00::0     ip6-localnet\n"
       "ff00::0     ip6-mcastprefix\n"
       "ff02::1     ip6-allnodes\n"
       "ff02::2     ip6-allrouters\n");
    // single nameserver: musl's resolver fires its queries at EVERY listed
    // server in parallel on one socket - three servers would triple the udp
    // datagrams through the 16-slot stack for no gain. 8.8.8.8 routes out the
    // tap0 masquerade with zero host-side services.
    wr("/system/etc/resolv.conf",
       "# Populated by Kurono NetworkManager\n"
       "nameserver 8.8.8.8\n");
    wr("/system/etc/nsswitch.conf",
       "passwd:     files\n"
       "group:      files\n"
       "shadow:     files\n"
       "hosts:      files dns\n"
       "networks:   files\n"
       "protocols:  files\n"
       "services:   files\n"
       "ethers:     files\n"
       "rpc:        files\n");
    load_machine_id();
    char idline[34]; rl_put(idline, rl_put(idline, 0, 34, g_machine_id), 34, "\n");
    wr("/system/etc/machine-id", idline);
    wr("/run/machine-id", idline);
    // the clock's zone files (/etc/localtime as a TZif, /etc/timezone, and
    // /usr/share/zoneinfo/<zone>) belong to TimeManager; a hardcoded UTC here would
    // clobber the zone set at boot.
    TimeManager::SyncKlsZone();
    static const char os_release[] =
       "PRETTY_NAME=\"Kurono OS\"\n"
       "NAME=\"Kurono\"\n"
       "VERSION_ID=\"0.7.9\"\n"
       "VERSION=\"0.7.9\"\n"
       "ID=kurono\n"
       "ID_LIKE=linux\n"
       "HOME_URL=\"https://kurono.satorut.com\"\n";
    wr("/system/etc/os-release", os_release);
    wr("/etc/os-release", os_release);
    wr("/system/etc/shells",
       "/system/bin/sh\n/system/bin/bash\n/system/bin/ksh\n");

    // Dynamic loader search list - consumed by ld.so / dlopen wrappers.
    wr("/system/etc/ld.so.conf",
       "/system/lib\n"
       "/system/lib/kurono\n"
       "/system/lib/x86_64-linux-gnu\n"
       "/apps/lib\n"
       "/system/local/lib\n");
    wr("/system/etc/ld.so.conf.d/kurono.conf",
       "/system/lib\n/system/lib/kurono\n/apps/lib\n");
    wr("/system/etc/ld.so.cache", "kurono-cache-v1\n");

    // Fontconfig
    wr("/system/fonts/fonts.conf",
       "<?xml version=\"1.0\"?>\n"
       "<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">\n"
       "<fontconfig>\n"
       "  <dir>/system/fonts</dir>\n"
       "  <dir>/system/share/fonts</dir>\n"
       // the firefox bundle ships real DejaVu TTFs under /apps/firefox/fonts;
       // without an actual text font here fontconfig enumerates zero usable
       // families and gecko's gfxPlatformFontList::GetDefaultFontLocked MOZ_CRASHes
       // at startup. search the bundle dir so the DejaVu Sans/Serif/Mono aliases
       // below resolve.
       "  <dir>/apps/firefox/fonts</dir>\n"
       "  <dir prefix=\"xdg\">fonts</dir>\n"
       "  <dir>~/.fonts</dir>\n"
       "  <cachedir>/home/user/.cache/fontconfig</cachedir>\n"
       "  <cachedir prefix=\"xdg\">fontconfig</cachedir>\n"
       "  <config><rescan><int>30</int></rescan></config>\n"
       "  <alias><family>serif</family>"
       "<prefer><family>DejaVu Serif</family></prefer></alias>\n"
       "  <alias><family>sans-serif</family>"
       "<prefer><family>DejaVu Sans</family></prefer></alias>\n"
       "  <alias><family>monospace</family>"
       "<prefer><family>DejaVu Sans Mono</family></prefer></alias>\n"
       "  <alias><family>emoji</family>"
       "<prefer><family>Noto Color Emoji</family></prefer></alias>\n"
       "</fontconfig>\n");
    wr("/system/etc/fonts/fonts.conf",
       "<?xml version=\"1.0\"?><fontconfig>"
       "<include>/system/fonts/fonts.conf</include></fontconfig>\n");

    // SSL_CERT_FILE points programs here: this must be a certificate bundle, because
    // a comment or missing file makes every tls client that honours the variable refuse every site.
    ClaudeHost::EnsureCaBundle();
    KVFS::Mkdirs("/system/ssl/certs/source");

    // /system/proc skeleton
    wr("/system/proc/sys/kernel/hostname", host);
    wr("/system/proc/sys/kernel/ostype", "Linux\n");          // Firefox
    wr("/system/proc/sys/kernel/osrelease", "5.15.0-kurono\n"); // sniffs both
    wr("/system/proc/sys/kernel/version", "#1 SMP Kurono\n");
    wr("/system/proc/sys/kernel/random/uuid", "");      // generated on read (linux_syscall.cpp)
    wr("/system/proc/sys/kernel/random/boot_id", "");
    wr("/system/proc/sys/kernel/pid_max", "32768\n");
    wr("/system/proc/sys/kernel/threads-max", "16384\n");
    wr("/system/proc/sys/kernel/yama/ptrace_scope", "1\n");
    wr("/system/proc/sys/vm/overcommit_memory", "1\n");
    wr("/system/proc/sys/vm/overcommit_ratio", "50\n");
    wr("/system/proc/sys/vm/max_map_count", "262144\n");
    wr("/system/proc/sys/vm/swappiness", "60\n");
    wr("/system/proc/sys/vm/min_free_kbytes", "65536\n");
    wr("/system/proc/sys/vm/dirty_ratio", "20\n");
    wr("/system/proc/sys/vm/dirty_background_ratio", "10\n");
    wr("/system/proc/sys/fs/file-max", "65536\n");
    wr("/system/proc/sys/fs/file-nr", "0\t0\t65536\n");
    wr("/system/proc/sys/fs/inotify/max_user_watches", "65536\n");
    wr("/system/proc/sys/fs/inotify/max_user_instances", "1024\n");
    wr("/system/proc/sys/fs/pipe-max-size", "1048576\n");
    wr("/system/proc/sys/fs/protected_hardlinks", "1\n");
    wr("/system/proc/sys/fs/protected_symlinks", "1\n");
    wr("/system/proc/sys/net/core/somaxconn", "4096\n");
    wr("/system/proc/sys/net/core/wmem_default", "212992\n");
    wr("/system/proc/sys/net/core/rmem_default", "212992\n");
    wr("/system/proc/sys/net/ipv4/ip_local_port_range", "32768\t60999\n");
    wr("/system/proc/sys/net/ipv4/tcp_fin_timeout", "60\n");
    wr("/system/proc/cmdline",
       "BOOT_IMAGE=/boot/kurono.elf root=/dev/sda1 quiet splash\n");
    wr("/system/proc/version",
       "Linux version 5.15.0-kurono (build@kurono) "
       "(gcc (Kurono) 13.2.0) #1 SMP Kurono\n");
    wr("/system/proc/uptime", "0.00 0.00\n");
    wr("/system/proc/loadavg", "0.00 0.00 0.00 1/64 1\n");
    wr("/system/proc/stat",
       "cpu  0 0 0 0 0 0 0 0 0 0\n"
       "cpu0 0 0 0 0 0 0 0 0 0 0\n"
       "intr 0\n"
       "ctxt 0\n"
       "btime 0\n"
       "processes 1\n"
       "procs_running 1\n"
       "procs_blocked 0\n"
       "softirq 0\n");
    {   // boot-time snapshot of pmm numbers. /proc/meminfo is built live.
        static char mi[512];
        MemAcct::FormatMeminfo(mi, (int)sizeof(mi));
        wr("/system/proc/meminfo", mi);
    }
    {
        static char ci[2048];
        format_cpuinfo(ci, (int)sizeof(ci));
        wr("/system/proc/cpuinfo", ci);
    }
    wr("/system/proc/mounts",
       "kvfs /system kvfs rw,relatime 0 0\n"
       "proc /system/proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
       "sysfs /system/sys sysfs rw,nosuid,nodev,noexec,relatime 0 0\n"
       "devtmpfs /system/dev devtmpfs rw,nosuid,relatime 0 0\n"
       "tmpfs /system/tmp tmpfs rw,nosuid,nodev 0 0\n"
       "tmpfs /system/run tmpfs rw,nosuid,nodev,mode=755 0 0\n"
       "tmpfs /system/run/user/1000 tmpfs rw,nosuid,nodev,relatime,size=200000k,mode=700,uid=1000,gid=1000 0 0\n");
    wr("/system/proc/filesystems",
       "nodev\tproc\n"
       "nodev\tsysfs\n"
       "nodev\tdevtmpfs\n"
       "nodev\ttmpfs\n"
       "\text4\n"
       "\tfat32\n"
       "\tkvfs\n");
    wr("/system/proc/modules", "");
    wr("/system/proc/devices",
       "Character devices:\n"
       "  1 mem\n  4 /dev/vc/0\n  5 /dev/tty\n 13 input\n"
       "Block devices:\n"
       "  8 sd\n");
    wr("/system/proc/partitions", "major minor  #blocks  name\n");   // generated on read
    wr("/system/proc/net/dev",
       "Inter-|   Receive                                                |  Transmit\n"
       " face |bytes    packets errs drop fifo frame compressed multicast|"
       "bytes    packets errs drop fifo colls carrier compressed\n"
       "    lo:    0       0    0    0    0     0          0         0    "
       "0       0    0    0    0     0       0          0\n"
       "  eth0:    0       0    0    0    0     0          0         0    "
       "0       0    0    0    0     0       0          0\n");
    wr("/system/proc/net/tcp",
       "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
    wr("/system/proc/net/udp",
       "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
    wr("/system/proc/net/unix",
       "Num       RefCount Protocol Flags    Type St Inode Path\n");
    wr("/system/proc/net/route",
       "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
       "");
    wr("/system/proc/net/arp",
       "IP address       HW type     Flags       HW address            Mask     Device\n");
    wr("/system/proc/self/exe", "/system/bin/init");
    wr("/system/proc/self/cwd", "/home/user");
    wr("/system/proc/self/cmdline", "init\0");
    wr("/system/proc/self/comm", "init\n");
    wr("/system/proc/self/maps",
       "00400000-00500000 r-xp 00000000 08:01 1 /system/bin/init\n"
       "00500000-00510000 r--p 00100000 08:01 1 /system/bin/init\n"
       "00510000-00520000 rw-p 00110000 08:01 1 /system/bin/init\n"
       "00520000-00540000 rw-p 00000000 00:00 0 [heap]\n"
       // the [stack] line must cover kurono's real user stack so musl's
       // pthread_getattr_np finds its SP. all processes share USER_STACK_TOP 0x40200000,
       // so the line is 0x3fa00000 to 0x40200000.
       "3fa00000-40200000 rw-p 00000000 00:00 0 [stack]\n");

    // the /system/sys files programs read, such as the eth0 link state.
    wr("/system/sys/class/net/eth0/operstate", link_up() ? "up\n" : "down\n");
    wr("/system/sys/class/net/lo/operstate", "unknown\n");
    write_cpu_lists();

    // Library deps manifest
    wr("/system/lib/firefox-deps.manifest",
       "# Shared libraries Firefox ESR resolves at startup.\n"
       "# Lines are <soname>\\t<expected install path>.\n"
       "# kpkg install firefox-deps will populate every entry.\n"
       "libc.so.6\t/system/lib/libc.so.6\n"
       "libpthread.so.0\t/system/lib/libpthread.so.0\n"
       "libdl.so.2\t/system/lib/libdl.so.2\n"
       "libm.so.6\t/system/lib/libm.so.6\n"
       "librt.so.1\t/system/lib/librt.so.1\n"
       "libresolv.so.2\t/system/lib/libresolv.so.2\n"
       "ld-linux-x86-64.so.2\t/system/lib/ld-linux-x86-64.so.2\n"
       "libstdc++.so.6\t/system/lib/libstdc++.so.6\n"
       "libgcc_s.so.1\t/system/lib/libgcc_s.so.1\n"
       "libX11.so.6\t/system/lib/libX11.so.6\n"
       "libXext.so.6\t/system/lib/libXext.so.6\n"
       "libXcomposite.so.1\t/system/lib/libXcomposite.so.1\n"
       "libXdamage.so.1\t/system/lib/libXdamage.so.1\n"
       "libXfixes.so.3\t/system/lib/libXfixes.so.3\n"
       "libXrender.so.1\t/system/lib/libXrender.so.1\n"
       "libXrandr.so.2\t/system/lib/libXrandr.so.2\n"
       "libXi.so.6\t/system/lib/libXi.so.6\n"
       "libXcursor.so.1\t/system/lib/libXcursor.so.1\n"
       "libXt.so.6\t/system/lib/libXt.so.6\n"
       "libXft.so.2\t/system/lib/libXft.so.2\n"
       "libwayland-client.so.0\t/system/lib/libwayland-client.so.0\n"
       "libwayland-egl.so.1\t/system/lib/libwayland-egl.so.1\n"
       "libwayland-cursor.so.0\t/system/lib/libwayland-cursor.so.0\n"
       "libGL.so.1\t/system/lib/libGL.so.1\n"
       "libEGL.so.1\t/system/lib/libEGL.so.1\n"
       "libGLESv2.so.2\t/system/lib/libGLESv2.so.2\n"
       "libgbm.so.1\t/system/lib/libgbm.so.1\n"
       "libdrm.so.2\t/system/lib/libdrm.so.2\n"
       "libpulse.so.0\t/system/lib/libpulse.so.0\n"
       "libpulse-simple.so.0\t/system/lib/libpulse-simple.so.0\n"
       "libdbus-1.so.3\t/system/lib/libdbus-1.so.3\n"
       "libgio-2.0.so.0\t/system/lib/libgio-2.0.so.0\n"
       "libglib-2.0.so.0\t/system/lib/libglib-2.0.so.0\n"
       "libgobject-2.0.so.0\t/system/lib/libgobject-2.0.so.0\n"
       "libgmodule-2.0.so.0\t/system/lib/libgmodule-2.0.so.0\n"
       "libgthread-2.0.so.0\t/system/lib/libgthread-2.0.so.0\n"
       "libgtk-3.so.0\t/system/lib/libgtk-3.so.0\n"
       "libgdk-3.so.0\t/system/lib/libgdk-3.so.0\n"
       "libgdk_pixbuf-2.0.so.0\t/system/lib/libgdk_pixbuf-2.0.so.0\n"
       "libcairo.so.2\t/system/lib/libcairo.so.2\n"
       "libcairo-gobject.so.2\t/system/lib/libcairo-gobject.so.2\n"
       "libpango-1.0.so.0\t/system/lib/libpango-1.0.so.0\n"
       "libpangocairo-1.0.so.0\t/system/lib/libpangocairo-1.0.so.0\n"
       "libpangoft2-1.0.so.0\t/system/lib/libpangoft2-1.0.so.0\n"
       "libharfbuzz.so.0\t/system/lib/libharfbuzz.so.0\n"
       "libfontconfig.so.1\t/system/lib/libfontconfig.so.1\n"
       "libfreetype.so.6\t/system/lib/libfreetype.so.6\n"
       "libjpeg.so.62\t/system/lib/libjpeg.so.62\n"
       "libpng16.so.16\t/system/lib/libpng16.so.16\n"
       "libwebp.so.7\t/system/lib/libwebp.so.7\n"
       "libz.so.1\t/system/lib/libz.so.1\n"
       "libbz2.so.1.0\t/system/lib/libbz2.so.1.0\n"
       "liblzma.so.5\t/system/lib/liblzma.so.5\n"
       "libssl.so.3\t/system/lib/libssl.so.3\n"
       "libcrypto.so.3\t/system/lib/libcrypto.so.3\n"
       "libsqlite3.so.0\t/system/lib/libsqlite3.so.0\n"
       "libavcodec.so.59\t/system/lib/libavcodec.so.59\n"
       "libavformat.so.59\t/system/lib/libavformat.so.59\n"
       "libavutil.so.57\t/system/lib/libavutil.so.57\n"
       "libnss3.so\t/system/lib/libnss3.so\n"
       "libnspr4.so\t/system/lib/libnspr4.so\n"
       "libsmime3.so\t/system/lib/libsmime3.so\n"
       "libnssutil3.so\t/system/lib/libnssutil3.so\n"
       "libplc4.so\t/system/lib/libplc4.so\n"
       "libplds4.so\t/system/lib/libplds4.so\n"
       "libffi.so.8\t/system/lib/libffi.so.8\n"
       "libudev.so.1\t/system/lib/libudev.so.1\n"
       "libsecret-1.so.0\t/system/lib/libsecret-1.so.0\n"
       "libnotify.so.4\t/system/lib/libnotify.so.4\n"
       "libatspi.so.0\t/system/lib/libatspi.so.0\n"
       "libatk-1.0.so.0\t/system/lib/libatk-1.0.so.0\n"
       "libatk-bridge-2.0.so.0\t/system/lib/libatk-bridge-2.0.so.0\n"
       "libvpx.so.7\t/system/lib/libvpx.so.7\n"
       "libogg.so.0\t/system/lib/libogg.so.0\n"
       "libvorbis.so.0\t/system/lib/libvorbis.so.0\n"
       "libvorbisenc.so.2\t/system/lib/libvorbisenc.so.2\n"
       "libopus.so.0\t/system/lib/libopus.so.0\n"
       "libtheora.so.0\t/system/lib/libtheora.so.0\n"
       "libicuuc.so.72\t/system/lib/libicuuc.so.72\n"
       "libicui18n.so.72\t/system/lib/libicui18n.so.72\n"
       "libicudata.so.72\t/system/lib/libicudata.so.72\n");

    // Default user environment file
    wr("/home/user/.config/kurono/firefox.env",
       "MOZ_ENABLE_WAYLAND=1\n"
       "MOZ_DISABLE_RDD_SANDBOX=1\n"
       "LIBGL_ALWAYS_SOFTWARE=1\n"
       // kurono's compositor blits wl_shm only (no dmabuf/egl). firefox 140 is
       // webrender-only, so force its SOFTWARE backend (cpu rasterizer, no GL) which
       // commits plain shm buffers; MOZ_WEBRENDER=1 force-enables WR past the gfxInfo
       // blocklist (=0 would leave no compositor -> #PF).
       "MOZ_WEBRENDER=1\n"
       "WEBRENDER_SOFTWARE=1\n"
       "MOZ_ACCELERATED=0\n"
       "MOZ_X11_EGL=0\n"
       "MOZ_DISABLE_GPU_SANDBOX=1\n"
       "MOZ_DISABLE_CONTENT_SANDBOX=1\n"
       // force the socket(network) process off - the one child proc firefox
       // still spawns at startup; its launch parks the ipc i/o thread + wedges the
       // chrome main at AsyncLaunch (kurono can't cleanly fork+exec a child). honoured
       // before the cached pref check in nsIOService::UseSocketProcess.
       "MOZ_DISABLE_SOCKET_PROCESS=1\n"
       // gecko runs as the system uid (0) with $HOME owned by uid 1000; this is
       // its official override for the "running as root" startup refusal.
       "MOZ_ALLOW_ROOT=1\n"
       "GALLIUM_DRIVER=llvmpipe\n"
       "WAYLAND_DISPLAY=wayland-0\n"
       "DBUS_SESSION_BUS_ADDRESS=unix:path=/system/run/user/1000/bus\n"
       "HOME=/home/user\n"
       "USER=user\n"
       "DISPLAY=:0\n"
       "LD_LIBRARY_PATH=/apps/firefox/lib:/system/lib:/system/lib/kurono:/apps/lib\n"
       "FONTCONFIG_PATH=/system/fonts\n"
       "SSL_CERT_FILE=/system/ssl/certs/ca-certificates.crt\n"
       "XDG_RUNTIME_DIR=/system/run/user/1000\n"
       "XDG_CONFIG_HOME=/home/user/.config\n"
       "XDG_DATA_HOME=/home/user/.local/share\n"
       "XDG_CACHE_HOME=/home/user/.cache\n"
       "XDG_DATA_DIRS=/system/share:/system/local/share\n"
       "XDG_CONFIG_DIRS=/system/etc/xdg\n"
       "GTK_THEME=Adwaita:dark\n"
       "GDK_BACKEND=wayland,x11\n"
       "QT_QPA_PLATFORM=wayland;xcb\n"
       "PULSE_SERVER=unix:/system/run/user/1000/pulse/native\n");

    // DBus machine-id (matches /system/etc/machine-id)
    wr("/system/var/lib/dbus/machine-id", idline);

    // the real buddy and slab snapshots.
    {
        char buf[4096];
        if (Buddy::IsReady()) {
            Buddy::DumpProcInfo(buf, sizeof(buf));
            wr("/system/proc/buddyinfo", buf);
        } else {
            wr("/system/proc/buddyinfo",
               "Node 0, zone   Normal  0 0 0 0 0 0 0 0 0 0 0 0\n");
        }
        if (Slab::IsReady()) {
            Slab::DumpProcInfo(buf, sizeof(buf));
            wr("/system/proc/slabinfo", buf);
        } else {
            wr("/system/proc/slabinfo",
               "slabinfo - version: 2.1\n");
        }
        // live loadavg snapshot (will stay close to 0 right after boot;
        // syscalls / userland reads can refresh it as needed).
        char lbuf[64];
        Scheduler::GetLoadAverageStr(lbuf, sizeof(lbuf));
        wr("/system/proc/loadavg", lbuf);

        // hrtimer snapshot - refreshed by RefreshProc()
        HRTimer::DumpProcInfo(buf, sizeof(buf));
        wr("/system/proc/timer_list", buf);
    }

    SerialLogger::Log("[RuntimeLayout] Done.\r\n");
}

void EnsureUserRuntime(const char* user, uint32_t uid) {
    char path[128];
    int n = 0;
    const char* base = "/system/run/user/";
    while (base[n]) { path[n] = base[n]; n++; }
    // print uid
    char num[16]; int ni = 0;
    uint32_t v = uid;
    if (v == 0) num[ni++] = '0';
    else { char tmp[16]; int ti = 0; while (v) { tmp[ti++] = '0' + (v % 10); v /= 10; }
           while (ti) num[ni++] = tmp[--ti]; }
    num[ni] = 0;
    for (int i = 0; num[i]; i++) path[n++] = num[i];
    path[n] = 0;
    KVFS::Mkdirs(path);
    KVFS::Chmod(path, 0700);
    KVFS::Chown(path, (uint16_t)uid, (uint16_t)uid);
    (void)user;
}

void RefreshProc() {
    // Refresh time-sensitive nodes.  uptime/loadavg are the cheap ones.
    // The scheduler should call us once a second from low-prio context.
    const uint64_t s_uptime_secs = Timer::GetRealMs64() / 1000;
    static uint32_t s_cpus = 0, s_link = 2;
    if (SMP::CpuCount() != s_cpus) { s_cpus = SMP::CpuCount(); write_cpu_lists(); }
    if ((link_up() ? 1u : 0u) != s_link) {
        s_link = link_up() ? 1u : 0u;
        wr("/system/sys/class/net/eth0/operstate", s_link ? "up\n" : "down\n");
    }
    char buf[64];
    int  i = 0;
    uint64_t v = s_uptime_secs;
    if (v == 0) buf[i++] = '0';
    else { char tmp[24]; int ti = 0; while (v) { tmp[ti++] = '0' + (v % 10); v /= 10; }
           while (ti) buf[i++] = tmp[--ti]; }
    buf[i++] = '.'; buf[i++] = '0'; buf[i++] = '0'; buf[i++] = ' ';
    v = s_uptime_secs;
    if (v == 0) buf[i++] = '0';
    else { char tmp[24]; int ti = 0; while (v) { tmp[ti++] = '0' + (v % 10); v /= 10; }
           while (ti) buf[i++] = tmp[--ti]; }
    buf[i++] = '.'; buf[i++] = '0'; buf[i++] = '0'; buf[i++] = '\n'; buf[i] = 0;
    KVFS::WriteString("/system/proc/uptime", buf);

    // refresh hrtimer table snapshot
    static char hrt_buf[4096];
    HRTimer::DumpProcInfo(hrt_buf, sizeof(hrt_buf));
    KVFS::WriteString("/system/proc/timer_list", hrt_buf);

    // refresh live ARP cache + routing table from the network stack
    static char net_buf[2048];
    Network::DumpARPTable(net_buf, sizeof(net_buf));
    KVFS::WriteString("/system/proc/net/arp", net_buf);
    Network::DumpRoutes(net_buf, sizeof(net_buf));
    KVFS::WriteString("/system/proc/net/route", net_buf);
}

const char* const* LibrarySearchPath() {
    return g_lib_search;
}

}  // namespace RuntimeLayout
