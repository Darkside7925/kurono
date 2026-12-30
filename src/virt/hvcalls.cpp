#include "hvcalls.h"
#include "../hyper/hyper.h"
#include "../hyper/load.h"
#include "../kernel/kimage.h"
#include "../drivers/serial.h"
#include "../proc/smp.h"
#include "hypervisor.h"      // test flags
// kurono's side of the guest calls (src/hyper/hv_guest.cpp). nothing in here protects anything: ring -1
// checks all of it again.

bool HvCalls::g_on = false;
namespace {
    HvVcpu* g_page[SMP_MAX_CPUS];
    uint64_t g_vm = HV_BAD_CALL;
    enum { K_HANDLE, K_FORGET };            // kurono[]
    constexpr uint32_t KICK = 0x42;         // SMP::KickCpu's vector

    int field(uint32_t f) {
        switch (f) {
#define X(n, e) case e: return VF_##n;
            HV_FIELDS(X)
#undef X
#define X(n, e) case e: return 64 + VX_##n;
            HV_EXIT_FIELDS(X)
#undef X
            default: return -1;             // host state, controls, addresses: ring -1's own business
        }
    }
    HvVcpu*& mine() { const uint32_t i = SMP::CpuIndex(); return g_page[i < SMP_MAX_CPUS ? i : 0]; }
    void say(const char* what, uint64_t a, uint64_t b) {
        SerialLogger::Log("[hvguest] "); SerialLogger::Log(what); SerialLogger::Log(" 0x"); SerialLogger::LogHex64(a);
        SerialLogger::Log(" 0x"); SerialLogger::LogHex64(b); SerialLogger::Log("\r\n");
    }
}

bool HvCalls::Init() {
    if (!Hyper::Guests() || Cap(0x480) == HV_BAD_CALL) return false;
    g_on = true;
    SerialLogger::Log("[hvguest] guests run beside kurono, through the hypervisor\r\n");
    return true;
}
uint64_t HvCalls::Cap(uint32_t msr) { return Hyper::Call(HV_CALL_VM_CAP, msr); }
void HvCalls::Current(void* page) { mine() = (HvVcpu*)page; }

bool HvCalls::Read(uint32_t f, uint64_t* out) {
    const int i = field(f);
    HvVcpu* p = mine();
    if (i < 0 || !p) return false;
    if (i >= 64) { *out = p->x[i - 64]; return true; }
    if (((p->valid | p->dirty) >> i & 1) || !p->kurono[K_HANDLE]) { *out = p->f[i]; return true; }
    for (int tries = 0; tries < 100000; tries++) {
        const uint64_t r = Hyper::Call(HV_CALL_CPU_READ, p->kurono[K_HANDLE]);
        if (!r) { *out = p->f[i]; return true; }
        if (r == HV_RUN_BUSY || r == HV_RUN_ELSEWHERE) { asm volatile("pause"); continue; }
        say("a field could not be read", f, r);
        return false;
    }
    say("a field read stayed busy", f, p->kurono[K_HANDLE]);
    return false;
}
void HvCalls::Write(uint32_t f, uint64_t v) {
    const int i = field(f);
    HvVcpu* p = mine();
    if (i < 0 || i >= 64 || !p) return;
    p->f[i] = v;
    p->dirty |= 1ull << i;
}

bool HvCalls::VmOpen() {
    if (g_vm != HV_BAD_CALL) return true;
    g_vm = Hyper::Call(HV_CALL_VM_CREATE);
    if (g_vm == HV_BAD_CALL) say("the hypervisor gives no guest", 0, 0);
    return g_vm != HV_BAD_CALL;
}
bool HvCalls::VmClose() {
    if (g_vm == HV_BAD_CALL) return true;
    uint64_t last = 0;
    for (int tries = 0; tries < 100000; tries++) {
        last = Hyper::Call(HV_CALL_VM_DESTROY, g_vm);
        if (!last) { g_vm = HV_BAD_CALL; return true; }
        asm volatile("pause");
    }
    say("the guest does not go away", g_vm, last);
    return false;
}
bool HvCalls::Map(uint64_t gpa, uint64_t pa, uint64_t bytes, uint32_t rights, bool large) {
    for (uint64_t at = 0; at < bytes; ) {
        uint64_t n = (bytes - at + 4095) >> 12;
        uint64_t edge = 512 - (((gpa + at) >> 12) & 511);     // whole 2 mb pieces where there are any
        if (!large && n > edge) n = edge;
        if (large) n = 512;
        const uint32_t r = rights | (large ? HV_MAP_LARGE : 0);
        if (Hyper::Call(HV_CALL_VM_MAP, g_vm | n << 32, (gpa + at) | r, pa + at)) { say("this memory was refused to the guest", gpa + at, pa + at); return false; }
        at += n << 12;
    }
    return true;
}
bool HvCalls::Unmap(uint64_t gpa, uint64_t pages) {
    if (Hypervisor::HasFlag("kurono.hv.failunmap=1")) { say("test: unmap refused", gpa, pages); return false; }   // test only
    if (Hyper::Call(HV_CALL_VM_UNMAP, g_vm | pages << 32, gpa | 1) == HV_BAD_CALL) { say("unmap refused", gpa, pages); return false; }
    return true;
}
void HvCalls::Flush() { Hyper::Call(HV_CALL_VM_UNMAP, g_vm, 0); }

int HvCalls::Run(void* page, uint64_t* regs, uint8_t* fx, uint64_t* cr2, uint64_t* msr) {
    HvVcpu* p = (HvVcpu*)page;
    if (!p->kurono[K_HANDLE]) {
        const uint64_t h = Hyper::Call(HV_CALL_CPU_CREATE, g_vm, KernelPhysOf(p), KICK);
        if (h == HV_BAD_CALL) { say("no guest cpu", g_vm, 0); return -1; }
        p->kurono[K_HANDLE] = h;
    }
    for (int i = 0; i < 16; i++) p->r[i] = regs[i];
    p->cr2 = *cr2;
    for (int i = 0; i < 6; i++) p->msr[i] = msr[i];
    const uint64_t forget = p->kurono[K_FORGET];
    p->kurono[K_FORGET] = 0;
    uint64_t a = 0, b = p->kurono[K_HANDLE], c = forget, d = 0;
    for (int tries = 0;; tries++) {
        a = HV_CALL_CPU_RUN; b = p->kurono[K_HANDLE]; c = forget; d = 0;
        // the guest's fpu goes in last and comes out first, no line of kurono's runs on it
        asm volatile("fxrstor64 (%[fx])\n vmcall\n fxsave64 (%[fx])" : "+a"(a), "+b"(b), "+c"(c), "+d"(d) : [fx] "r"(fx)
                     : "cc", "memory");
        if (a == HV_RUN_BUSY && tries < 100000) { asm volatile("pause"); continue; }
        break;
    }
    if (a) {
        SerialLogger::Log("[hvguest] run rc="); SerialLogger::LogHex64(a);
        SerialLogger::Log(" handle="); SerialLogger::LogHex64(b);
        SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)SMP::CpuIndex());
        SerialLogger::Log(" reason="); SerialLogger::LogHex64(d); SerialLogger::Log("\r\n");
        say(a == HV_RUN_REFUSED ? "a value was refused, field and value" : a == HV_RUN_ELSEWHERE ? "this guest cpu is on another cpu" :
            a == HV_RUN_FAILED ? "the processor refused the entry, error" : a == HV_RUN_BUSY ? "this guest cpu stayed busy" : "no such guest cpu",
            d, a == HV_RUN_REFUSED && d < 64 ? p->f[d] : 0);
        return -1;
    }
    for (int i = 0; i < 16; i++) regs[i] = p->r[i];
    *cr2 = p->cr2;
    msr[0] = p->msr[0];
    return 0;
}
void HvCalls::Forget(void* page) { ((HvVcpu*)page)->kurono[K_FORGET] = 1; }
bool HvCalls::Put(void* page) {
    HvVcpu* p = (HvVcpu*)page;
    if (p->kurono[K_HANDLE]) {
        for (int tries = 0;; tries++) {
            const uint64_t r = Hyper::Call(HV_CALL_CPU_PUT, p->kurono[K_HANDLE]);
            if (!r) break;
            if ((r == HV_RUN_BUSY || r == HV_RUN_ELSEWHERE) && tries < 100000) { asm volatile("pause"); continue; }
            SerialLogger::Log("[hvguest] put rc="); SerialLogger::LogHex64(r); SerialLogger::Log(" handle="); SerialLogger::LogHex64(p->kurono[K_HANDLE]); SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)SMP::CpuIndex()); SerialLogger::Log("\r\n");
            return false;
        }
    }
    if (mine() == p) mine() = nullptr;
    return true;
}
bool HvCalls::CpuGone(void* page) {
    HvVcpu* p = (HvVcpu*)page;
    static bool s_failed;
    if (Hypervisor::HasFlag("kurono.hv.failteardown=1") && !s_failed) { s_failed = true; say("test: cpu destroy refused", p->kurono[K_HANDLE], 0); return false; }   // test only
    if (p->kurono[K_HANDLE]) {
        for (int tries = 0;; tries++) {
            const uint64_t r = Hyper::Call(HV_CALL_CPU_DESTROY, p->kurono[K_HANDLE]);
            if (!r) break;
            if ((r == HV_RUN_BUSY || r == HV_RUN_ELSEWHERE) && tries < 100000) { asm volatile("pause"); continue; }
            say("a guest cpu does not go away", p->kurono[K_HANDLE], r);
            return false;
        }
    }
    for (auto& g : g_page) if (g == p) g = nullptr;
    p->kurono[K_HANDLE] = 0;
    return true;
}
