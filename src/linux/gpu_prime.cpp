//  see gpu_prime.h
#include "gpu_prime.h"
#include "gpu_env.h"
#include "../kernel/kld_dri.h"
#include "../kernel/kld_nvidia.h"
#include "../fs/kvfs.h"
#include "../store/store_native.h"
#include "../drivers/serial.h"

namespace GpuPrime {

static const char CONF[] = "/etc/kurono/nvidia-apps.conf";
static const int  CAP = 2048;
static volatile bool g_once;

static int  len(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
static bool eq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static int  cat(char* o, int p, int mx, const char* s) { while (*s && p < mx - 1) o[p++] = *s++; if (mx > 0) o[p] = 0; return p; }

static int load(char* b) {
    int n = KVFS::ReadFile(CONF, b, CAP - 1);
    if (n < 0) n = 0;
    b[n] = 0;
    return n;
}

// the line of an app in the list: start offset, or -1
static int find(const char* b, const char* app, int* end) {
    int al = len(app);
    for (int i = 0; b[i]; ) {
        int e = i; while (b[e] && b[e] != '\n') e++;
        int l = e - i; if (l && b[e - 1] == '\r') l--;
        bool same = l == al;
        for (int k = 0; same && k < l; k++) same = b[i + k] == app[k];
        if (same) { if (end) *end = b[e] ? e + 1 : e; return i; }
        i = b[e] ? e + 1 : e;
    }
    return -1;
}

bool Offload() { return GpuEnv::HasNvidia(); }

void Once(bool on) { g_once = on; }

bool Picked(const char* app) {
    if (g_once) return true;
    char b[CAP];
    if (!load(b)) return false;
    return find(b, "*", nullptr) >= 0 || (app && app[0] && find(b, app, nullptr) >= 0);
}

bool Pick(const char* app, bool on) {
    if (!app || !app[0] || len(app) > 100) return false;
    char b[CAP]; int e = 0, n = load(b), at = find(b, app, &e);
    if (on == (at >= 0)) return true;
    if (on) {
        if (n + len(app) + 3 >= CAP) return false;
        if (n && b[n - 1] != '\n') b[n++] = '\n';
        n = cat(b, n, CAP, app); n = cat(b, n, CAP, "\n");
    } else {
        for (int i = e; i <= n; i++) b[at + i - e] = b[i];
        n -= e - at;
    }
    return KVFS::WriteFile(CONF, b, (uint32_t)n) >= 0;
}

int Put(const char** env, int n, int cap) {
    static const char* const nv[] = {
        "MESA_LOADER_DRIVER_OVERRIDE=zink",   // the old nouveau gl driver has no blackwell
        "MESA_VK_DEVICE_SELECT=10de:2f58",
        "VK_LOADER_DRIVERS_SELECT=*nouveau*",  // without it zink may land on the software vulkan
        "DRI_PRIME=10de:2f58",                // gl: open the nvidia node, not the compositor's
        nullptr
    };
    for (int i = 0; nv[i] && n < cap; i++) env[n++] = nv[i];
    return n;
}

int Cmd(KuronoShell*, int argc, const char** argv, char* out, int mx) {
    const char* a = argc > 1 ? argv[1] : "";
    if (eq(a, "list") && argc == 2) {
        char b[CAP]; int p = load(b);
        return p ? cat(out, 0, mx, b) : cat(out, 0, mx, "no program is set to use the nvidia gpu\n");
    }
    if ((eq(a, "add") || eq(a, "remove")) && argc == 3) {
        bool on = eq(a, "add");
        if (!Pick(argv[2], on)) return cat(out, 0, mx, "prime-run: could not save the list\n");
        int p = cat(out, 0, mx, argv[2]);
        return cat(out, p, mx, on ? " uses the nvidia gpu from its next start\n" : " no longer uses the nvidia gpu\n");
    }
    if (argc != 2 || a[0] == '-' || !a[0])
        return cat(out, 0, mx, "usage: prime-run APP            start an installed app on the nvidia gpu\n"
                               "       prime-run add|remove APP  always (or no longer) use it for this app\n"
                               "       prime-run list\n");
    if (!Offload()) {
        int p = cat(out, 0, mx, "prime-run: the nvidia gpu is not available: ");
        p = cat(out, p, mx, KldNvidia::Status());
        return cat(out, p, mx, "\n");
    }
    Once(true);
    int pid = StoreNative::Launch(a);
    Once(false);
    if (pid < 0) { int p = cat(out, 0, mx, "prime-run: could not start "); p = cat(out, p, mx, a); return cat(out, p, mx, "\n"); }
    return cat(out, 0, mx, "started on the nvidia gpu\n");
}

}  // namespace GpuPrime
