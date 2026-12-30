#include "limits.h"
#include "kos.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"

namespace Limits {
namespace {

struct Def { const char* name; uint32_t cap, old; };
const Def kDef[ID_COUNT] = {
#define KLIM_DEF(id, name, cap, old) { name, cap, old },
    KLIMITS(KLIM_DEF)
#undef KLIM_DEF
};
uint32_t g_peak[ID_COUNT];
uint8_t  g_said[ID_COUNT];
int8_t   g_old = -1, g_report = -1;

bool flag(const char* k) {
    const char* c = Kos::Cmdline();
    for (; c && *c; c++) {
        int i = 0; while (k[i] && c[i] == k[i]) i++;
        if (!k[i] && (c[i] == 0 || c[i] == ' ')) return true;
    }
    return false;
}

void line(int i) {
    SerialLogger::Log("[limits] "); SerialLogger::Log(kDef[i].name); SerialLogger::Log(": peak ");
    SerialLogger::LogDec((int)__atomic_load_n(&g_peak[i], __ATOMIC_RELAXED));
    SerialLogger::Log(" of "); SerialLogger::LogDec((int)Cap((Id)i)); SerialLogger::Log("\r\n");
}

}  // namespace

uint32_t Cap(Id id) {
    if (g_old < 0) {
        if (!Kos::Cmdline() || !Kos::Cmdline()[0]) return kDef[id].cap;   // asked before the command line is in
        g_old = flag("kurono.limits.old=1") ? 1 : 0;
    }
    return g_old ? kDef[id].old : kDef[id].cap;
}

void Used(Id id, uint32_t n) {
    uint32_t p = __atomic_load_n(&g_peak[id], __ATOMIC_RELAXED);
    while (n > p && !__atomic_compare_exchange_n(&g_peak[id], &p, n, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

uint32_t Peak(Id id) { return __atomic_load_n(&g_peak[id], __ATOMIC_RELAXED); }

void Full(Id id) {
    Used(id, Cap(id));
    if (__atomic_exchange_n(&g_said[id], 1, __ATOMIC_RELAXED)) return;
    SerialLogger::Log("[full] "); SerialLogger::Log(kDef[id].name);
    SerialLogger::Log(", limit "); SerialLogger::LogDec((int)Cap(id)); SerialLogger::Log("\r\n");
}

void Tick() {
    static uint64_t next = 0;
    const uint64_t now = Timer::GetRealMs64();
    if (g_report < 0) { g_report = flag("kurono.limits=1") ? 1 : 0; next = now + (g_report ? 30000 : 3600000); }
    if (now < next) return;
    // the self test: all tables at 30 s and every 5 min. else only what passed 75 %, hourly
    next = now + (g_report ? 300000 : 3600000);
    for (int i = 0; i < ID_COUNT; i++)
        if (g_report || (uint64_t)__atomic_load_n(&g_peak[i], __ATOMIC_RELAXED) * 4 > (uint64_t)Cap((Id)i) * 3) line(i);
}

}
