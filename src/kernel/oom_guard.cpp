// oom_guard.cpp: keeps the machine alive when programs use up the ram, see oom_guard.h
#include "oom_guard.h"
#include "pmm.h"
#include "memacct.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../linux/linux_syscall.h"
#include "../proc/scheduler.h"
#include "../ui/notification.h"

namespace OomGuard {
namespace {

volatile uint64_t g_floor = 0;        // bytes; 0 = guard off
volatile uint64_t g_hold_since = 0;   // ms of the first held fault of this shortage
volatile uint32_t g_closed = 0;
const uint32_t HOLD_MAX_MS = 6000;    // nothing got free in this time: give the reserve out after all

// the address space with the most memory, by its share of every page
int pick(uint32_t skip_pid, uint32_t* kb_out) {
    int best = -1; uint32_t best_kb = 0;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        if (!lp || !lp->active || lp->exited || lp->pid == skip_pid) continue;
        Process* t = lp->task;
        if (!t || t->is_thread() || !t->is_user()) continue;
        MemAcct::SpaceMem m;
        if (!MemAcct::QuerySpace(t->address_space, 200, &m)) continue;
        if (m.pss_kb > best_kb) { best_kb = m.pss_kb; best = i; }
    }
    *kb_out = best_kb;
    return best;
}

void say(const char* name, uint32_t mb) {
    static char body[160];
    int p = 0;
    auto put = [&](const char* s) { while (*s && p < (int)sizeof(body) - 1) body[p++] = *s++; };
    put(name); put(" was using "); 
    char d[12]; int n = 0; do { d[n++] = (char)('0' + mb % 10); mb /= 10; } while (mb);
    while (n > 0 && p < (int)sizeof(body) - 1) body[p++] = d[--n];
    put(" MB and was closed so everything else keeps running."); body[p] = 0;
    NotificationManager::Post("The computer ran out of memory", body, NotificationManager::ICON_WARNING, 12000);
}

[[noreturn]] void worker() {
    uint32_t last_pid = 0; uint64_t last_ms = 0;
    for (;;) {
        uint64_t freeb = PMM::GetFreeMemory();
        uint64_t trig = g_floor * 2;
        if (freeb >= g_floor) __atomic_store_n(&g_hold_since, 0ull, __ATOMIC_RELEASE);
        if (freeb >= trig) { Scheduler::SleepMs(freeb < trig * 8 ? 10 : 100); continue; }
        uint64_t now = Timer::GetRealMs64();
        // the one just closed needs a moment to give its pages back; one that is still
        // there after 3 s does not block the next choice.
        if (last_pid && now - last_ms < 3000) {
            bool there = false;
            for (int i = 0; i < LINUX_MAX_PROCS && !there; i++) {
                LinuxProcess* lp = LinuxSyscall::GetProcess(i);
                there = lp && lp->active && !lp->exited && lp->pid == last_pid;
            }
            if (there || now - last_ms < 200) { Scheduler::SleepMs(10); continue; }
        }
        uint32_t kb = 0;
        int v = pick(now - last_ms < 10000 ? last_pid : 0, &kb);
        LinuxProcess* lp = v >= 0 ? LinuxSyscall::GetProcess(v) : nullptr;
        if (!lp || kb < 1024) { Scheduler::SleepMs(50); continue; }   // nothing of a program's to win back
        char name[32]; int k = 0;
        const char* nm = lp->task && lp->task->name[0] ? lp->task->name : "A program";
        for (; nm[k] && k < 31; k++) name[k] = nm[k];
        name[k] = 0;
        last_pid = lp->pid; last_ms = now;
        LinuxSyscall::PostSignalIdx(v, 9);
        __atomic_fetch_add(&g_closed, 1u, __ATOMIC_RELAXED);
        SerialLogger::Log("[oom] free "); SerialLogger::LogDec((int)(freeb >> 20));
        SerialLogger::Log(" MB: closed "); SerialLogger::Log(name);
        SerialLogger::Log(" pid="); SerialLogger::LogDec((int)last_pid);
        SerialLogger::Log(" using "); SerialLogger::LogDec((int)(kb >> 10)); SerialLogger::Log(" MB\r\n");
        say(name, kb >> 10);
        Scheduler::SleepMs(10);
    }
}
}   // namespace

uint64_t Reserve() { return g_floor * 3; }
uint32_t Closed() { return g_closed; }

void Start() {
    uint64_t f = PMM::GetTotalMemory() / 128;
    if (f < (8ull << 20)) f = 8ull << 20;
    if (f > (48ull << 20)) f = 48ull << 20;
    if (!Scheduler::SpawnKernelProcess("oomguard", worker, PRIO_HIGH, 32, 128)) return;
    __atomic_store_n(&g_floor, f, __ATOMIC_RELEASE);
}

bool HoldFault() {
    uint64_t f = g_floor;
    if (!f || PMM::GetFreeMemory() >= f) return false;
    uint64_t now = Timer::GetRealMs64(), zero = 0;
    if (!now) now = 1;
    if (__atomic_compare_exchange_n(&g_hold_since, &zero, now, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
    return now - zero < HOLD_MAX_MS;
}
}   // namespace OomGuard
