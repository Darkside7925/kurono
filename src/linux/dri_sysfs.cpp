// the /sys files libdrm and Mesa read to find a drm device, made when a drm container
// attaches. readlink answers from this table because kvfs follows a final symlink away.
#include "dri_dev.h"
#include "../fs/kvfs.h"
#include "../kernel/kld_broker.h"
#include "../drivers/serial.h"

namespace DriDev {

namespace {

struct Link { char path[160]; char target[160]; };
constexpr int MAX_LINKS = 40;
Link g_link[MAX_LINKS];
int  g_nlink;

struct Str {
    char s[260]; int n = 0;
    Str() { s[0] = 0; }
    Str& a(const char* t) { while (*t && n < (int)sizeof(s) - 1) s[n++] = *t++; s[n] = 0; return *this; }
    Str& x(uint32_t v, int digits) { for (int i = digits - 1; i >= 0; i--) { char c[2] = { "0123456789abcdef"[(v >> (i * 4)) & 15], 0 }; a(c); } return *this; }
    Str& d(uint32_t v) { char t[12]; int k = 11; t[k] = 0; do { t[--k] = (char)('0' + v % 10); v /= 10; } while (v); return a(t + k); }
};

void mkdir(const char* p)                { Str b; b.a("/system").a(p); KVFS::Mkdirs(b.s); }
void write(const char* dir, const char* name, const char* v) { Str b; b.a("/system").a(dir).a("/").a(name); KVFS::WriteString(b.s, v); }
void link(const char* path, const char* target) {
    Str a, t; a.a("/system").a(path); t.a("/system").a(target);
    KVFS::Symlink(a.s, t.s);
    int k = 0;                                       // the same path again (a restart): replace
    for (; k < g_nlink; k++) { const char* p = g_link[k].path; const char* q = path; while (*p && *p == *q) { p++; q++; } if (!*p && !*q) break; }
    if (k == g_nlink) { if (g_nlink >= MAX_LINKS) { SerialLogger::Log("[dri] sysfs link table full\r\n"); return; } g_nlink++; }
    Str x, y; x.a(path); y.a(target);
    int i = 0; for (; x.s[i] && i < 159; i++) g_link[k].path[i] = x.s[i]; g_link[k].path[i] = 0;
    for (i = 0; y.s[i] && i < 159; i++) g_link[k].target[i] = y.s[i]; g_link[k].target[i] = 0;
}

}  // namespace

int Readlink(const char* r, char* buf, int bufsiz) {
    const char* sys = "/system"; int q = 0;
    while (sys[q] && r[q] == sys[q]) q++;
    if (!sys[q]) r += 7;
    for (int k = 0; k < g_nlink; k++) {
        const char* a = g_link[k].path; const char* b = r;
        while (*a && *a == *b) { a++; b++; }
        if (*a || *b) continue;
        int n = 0; while (g_link[k].target[n] && n < bufsiz) { buf[n] = g_link[k].target[n]; n++; }
        return n;
    }
    return -1;
}

void MakeSysfs(uint64_t as, uint32_t minors, const char* family, int server) {
    uint32_t bdf = 0, ven = 0, dev = 0, sv = 0, sd = 0, cls = 0x030000, rev = 0;
    if (!KldBroker::DisplayDeviceOf(as, &bdf, &ven, &dev, &sv, &sd, &cls, &rev))
        SerialLogger::Log("[dri] sysfs: the container holds no display device, ids are 0\r\n");
    Str slot; slot.a("0000:").x((bdf >> 16) & 0xFF, 2).a(":").x((bdf >> 8) & 0x1F, 2).a(".").x(bdf & 7, 1);
    Str pci; pci.a("/sys/devices/pci0000:00/").a(slot.s);
    Str drv; drv.a("/sys/bus/pci/drivers/").a(family);
    mkdir("/sys/bus/pci/devices"); mkdir("/sys/class/drm"); mkdir("/sys/dev/char");
    mkdir(pci.s); mkdir(drv.s);
    { Str v; v.a("0x").x(ven, 4).a("\n"); write(pci.s, "vendor", v.s); }
    { Str v; v.a("0x").x(dev, 4).a("\n"); write(pci.s, "device", v.s); }
    { Str v; v.a("0x").x(sv, 4).a("\n"); write(pci.s, "subsystem_vendor", v.s); }
    { Str v; v.a("0x").x(sd, 4).a("\n"); write(pci.s, "subsystem_device", v.s); }
    { Str v; v.a("0x").x(rev, 2).a("\n"); write(pci.s, "revision", v.s); }
    { Str v; v.a("0x").x(cls, 6).a("\n"); write(pci.s, "class", v.s); }
    { Str v; v.a("DRIVER=").a(family).a("\nPCI_CLASS=").x(cls, 5).a("\nPCI_ID=").x(ven, 4).a(":").x(dev, 4)
        .a("\nPCI_SUBSYS_ID=").x(sv, 4).a(":").x(sd, 4).a("\nPCI_SLOT_NAME=").a(slot.s).a("\n"); write(pci.s, "uevent", v.s); }
    link(Str().a(pci.s).a("/subsystem").s, "/sys/bus/pci");
    link(Str().a(pci.s).a("/driver").s, drv.s);
    link(Str().a("/sys/bus/pci/devices/").a(slot.s).s, pci.s);
    for (int i = 0; i < 2; i++) {
        if (!(minors & (1u << i))) continue;
        uint32_t minor = (i ? 128u : 0u) + (uint32_t)server;
        Str name; name.a(i ? "renderD" : "card").d(minor);
        Str node; node.a(pci.s).a("/drm/").a(name.s);
        Str dn; dn.a("226:").d(minor);
        mkdir(node.s);
        write(node.s, "dev", Str().a(dn.s).a("\n").s);
        write(node.s, "uevent", Str().a("MAJOR=226\nMINOR=").d(minor).a("\nDEVNAME=dri/").a(name.s).a("\nDEVTYPE=drm_minor\n").s);
        link(Str().a(node.s).a("/device").s, pci.s);
        link(Str().a(node.s).a("/subsystem").s, "/sys/class/drm");
        link(Str().a("/sys/class/drm/").a(name.s).s, node.s);
        link(Str().a("/sys/dev/char/").a(dn.s).s, node.s);
    }
    SerialLogger::Log("[dri] sysfs "); SerialLogger::Log(pci.s); SerialLogger::Log(" "); SerialLogger::LogHex((ven << 16) | dev); SerialLogger::Log("\r\n");
}

}  // namespace DriDev
