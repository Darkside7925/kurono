#!/bin/bash
# Exercise the host's real parked-vcpu scan and LAPIC with a deterministic clock.
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
# Interrupt the old host after the due_ns CAS, just before it fires the old event.
sed 's/) timer_fire(c, due, now);/) { resume_owner(); timer_fire(c, due, now); }/' src/virt/vlapic.cpp > "$tmp/lapic.inc"
sed -n '/^VMState Hypervisor::RunSliceThreads(/,/^    if (PicPending())/ {
  /^    const uint64_t now = /,/^    if (PicPending())/ { /if (PicPending())/!p; }
}' src/virt/vcpu_run.cpp > "$tmp/scan.inc"
grep -q 'VcpuKick(k)' "$tmp/scan.inc"
grep -q 'resume_owner' "$tmp/lapic.inc"
cat > "$tmp/test.cpp" <<'CPP'
static void resume_owner();
#include "lapic.inc"
VmTrace::Counts VmTrace::cpu[VLAPIC_MAX] = {};
extern "C" int printf(const char*, ...);
static uint64_t clock_ns;
uint64_t VMExitHandler::GuestClockNs() { return clock_ns; }
uint64_t VMExitHandler::GuestTscToNs(uint64_t tsc) { return tsc; }
struct Th { bool started, halted, halt_off; unsigned busy; };
static Th g_th[2];
static int mode, kicks;
static void resume_owner() {
    if (!g_th[1].halted) return;
    g_th[1].halted = false;
    clock_ns = 125;
    if (mode == 2) VLapic::MsrWrite(1, 0x6e0, 225);
    else VLapic::Write(1, 0x380, 5);
}
static void VcpuKick(int k) { if (k == 1) { kicks++; resume_owner(); } }
static void scan() {
    const int nvcpus = 2;
    #include "scan.inc"
}
int main() {
    VLapic::SetX2(true);
    int failures = 0;
    for (mode = 0; mode <= 2; ++mode) {
        VLapic::Reset(2, nullptr);
        g_th[1] = {true, true, false, 0};
        clock_ns = 100; kicks = 0;
        VLapic::Write(1, 0xf0, 0x1ff);
        VLapic::Write(1, 0x320, (mode << 17) | 0xec);
        if (mode == 2) VLapic::MsrWrite(1, 0x6e0, 120);
        else VLapic::Write(1, 0x380, 1);
        clock_ns = 120;
        scan();
        clock_ns = 145;
        const int count = VLapic::Read(1, 0x390);
        uint64_t deadline = 0;
        VLapic::MsrRead(1, 0x6e0, &deadline);
        const int due = VLapic::DueNs(1);
        bool ok = kicks == 1 && due == 225 && (mode == 2 ? deadline == 225 : count == 4);
        clock_ns = 225;
        VLapic::FireDue(1, clock_ns);
        ok &= VLapic::Pending(1) == 0xec && VLapic::DueNs(1) == (mode == 1 ? 325 : 0);
        VLapic::Accept(1, 0xec);
        VLapic::Write(1, 0xb0, 0);
        if (mode == 2) {
            VLapic::MsrWrite(1, 0x6e0, 220);
            VLapic::FireDue(1, clock_ns);
            ok &= VLapic::Pending(1) == 0xec && VLapic::DueNs(1) == 0;
        }
        printf("%s %s due=%d current=%d deadline=%d kicks=%d\n", ok ? "PASS" : "FAIL",
               mode == 0 ? "one-shot" : mode == 1 ? "periodic" : "tsc", due, count, (int)deadline, kicks);
        failures += !ok;
    }
    return failures != 0;
}
CPP
g++ -std=c++17 -O2 -ffunction-sections -fdata-sections -I src/virt -Wl,--gc-sections "$tmp/test.cpp" -o "$tmp/test"
"$tmp/test"