//  see gpu_env.h
#include "gpu_env.h"
#include "dri_dev.h"
#include "gpu_prime.h"
#include "../kernel/kld_dri.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"

namespace GpuEnv {

static bool g_off;                 // kurono.gpu=0
struct Server {                    // one per /dev/dri server, see kld_dri_two.cpp
    volatile bool bad;
    char family[24];
    char why[96];
    uint32_t deaths;               // containers lost since boot
};
static Server g_srv[2];

static bool has_token(const char* cmd, const char* tok) {
    uint32_t tl = 0; while (tok[tl]) tl++;
    for (const char* p = cmd; p && *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        const char* t = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if ((uint32_t)(p - t) != tl) continue;
        uint32_t i = 0; while (i < tl && t[i] == tok[i]) i++;
        if (i == tl) return true;
    }
    return false;
}
static void cpy(char* d, const char* s, int cap) { int i = 0; for (; s && s[i] && i < cap - 1; i++) d[i] = s[i]; d[i] = 0; }

void BootInit(const char* cmdline) {
    g_off = has_token(cmdline, "kurono.gpu=0") || has_token(cmdline, "kurono.gpu=off");
    if (g_off) SerialLogger::Log("[gpu] kurono.gpu=0: programs render in software\r\n");
}

static bool usable(int i) { return !g_off && !g_srv[i].bad && KldDri::ServerAttached(i) && KldDri::MinorAvailable(128u + (uint32_t)i); }
static bool nvidia(int i) { const char* a = g_srv[i].family; const char* b = "nouveau"; while (*b && *a == *b) { a++; b++; } return *a == *b; }

// the server ordinary programs and the compositor use: never the nvidia one while another
// gpu serves. -1 none.
static int main_server() {
    for (int i = 0; i < 2; i++) if (usable(i) && !nvidia(i)) return i;
    for (int i = 0; i < 2; i++) if (usable(i)) return i;
    return -1;
}

bool Hardware() { return main_server() >= 0; }
bool Driving(const char* family) {
    for (int i = 0; i < 2; i++) {
        if (!usable(i)) continue;
        const char* a = g_srv[i].family; const char* b = family;
        while (*b && *a == *b) { a++; b++; }
        if (*a == *b) return true;
    }
    return false;
}
bool HasNvidia() { return (usable(0) && nvidia(0)) || (usable(1) && nvidia(1)); }
uint32_t RenderMinor() { int i = main_server(); return 128u + (uint32_t)(i < 0 ? 0 : i); }

bool ImplicitLayout() {
    const char* v = "virtio_gpu"; int i = 0;
    const char* f = Family();
    while (v[i] && f[i] == v[i]) i++;
    return !v[i] && !f[i];
}

static void mark(int i, const char* why) {
    if (g_srv[i].bad) return;
    cpy(g_srv[i].why, why, sizeof(g_srv[i].why));
    g_srv[i].bad = true;
    SerialLogger::Log("[gpu] programs no longer use "); SerialLogger::Log(g_srv[i].family); SerialLogger::Log(": "); SerialLogger::Log(why); SerialLogger::Log("\r\n");
}
void MarkBad(const char* why) { int i = main_server(); mark(i < 0 ? 0 : i, why); }

void OnAttach(int server, const char* family) {
    Server& s = g_srv[server];
    const char* f = family ? family : ""; int k = 0;
    while (f[k] && f[k] == s.family[k]) k++;
    if (f[k] != s.family[k]) s.deaths = 0;      // another driver than last time
    cpy(s.family, f, sizeof(s.family));
    // three deaths in one boot: the supervisor may still restart it, but no program is sent there again
    if (s.deaths < 3) { s.bad = false; s.why[0] = 0; }
}

void OnDetach(int server) {
    Server& s = g_srv[server];
    if (!s.family[0]) return;
    s.deaths++;
    if (s.deaths >= 3) mark(server, "the graphics driver stopped three times");
}

int Put(const char** env, int n, int cap, const char* app) {
    static const char* const soft[] = {
        "LIBGL_ALWAYS_SOFTWARE=1", "GALLIUM_DRIVER=llvmpipe", "MESA_LOADER_DRIVER_OVERRIDE=llvmpipe",
        "QT_QUICK_BACKEND=software", "GSK_RENDERER=cairo", "GDK_DISABLE=gl,vulkan", nullptr
    };
    if (Hardware()) {
        if (HasNvidia() && GpuPrime::Picked(app)) return GpuPrime::Put(env, n, cap);   // the nvidia gpu, per program
        if (!nvidia(main_server())) return n;
    }
    for (int i = 0; soft[i] && n < cap; i++) env[n++] = soft[i];
    return n;
}

const char* Family() { int i = main_server(); return i < 0 ? g_srv[0].family : g_srv[i].family; }

int Status(char* out, int cap) {
    int p = 0;
    auto cat = [&](const char* s) { while (*s && p < cap - 1) out[p++] = *s++; if (cap > 0) out[p] = 0; };
    if (g_off) { cat("software (turned off with kurono.gpu=0)"); return p; }
    if (Hardware()) { cat("hardware ("); cat(Family());
        if (HasNvidia() && !nvidia(main_server())) cat(", nouveau for chosen programs");
        cat(")"); return p; }
    cat("software");
    if (g_srv[0].bad) { cat(" ("); cat(g_srv[0].why); cat(")"); }
    else if (!KldDri::Attached()) cat(" (no graphics driver container)");
    return p;
}

}  // namespace GpuEnv
