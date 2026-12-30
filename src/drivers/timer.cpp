#include "timer.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "cpu_detect.h"   // tsc frequency for the ms clock.

uint16_t Timer::pit_div;
uint32_t Timer::pit_freq;
volatile uint32_t Timer::ticks = 0;
uint16_t Timer::last_counter = 0;
uint32_t Timer::accum_ticks = 0;
uint32_t Timer::total_real_ms = 0;
uint32_t Timer::last_elapsed_ms = 0;

void Timer::Init(uint32_t hz) {
    pit_freq = hz;
    pit_div = (uint16_t)(1193182u / hz);
    if (pit_div == 0) pit_div = 1;
    outb_io(0x43, 0x34);              // channel 0, lo/hi, rate generator
    outb_io(0x40, (uint8_t)(pit_div & 0xFF));
    outb_io(0x40, (uint8_t)((pit_div >> 8) & 0xFF));

    ticks = 0;
    last_counter = ReadCounter();
    accum_ticks = 0;
    total_real_ms = 0;
    last_elapsed_ms = 0;
}

// call this frequently (every frame) to accumulate real pit ticks
void Timer::PollUpdate() {
    uint16_t cur = ReadCounter();
    // pit counts down from pit_div to 0
    uint16_t diff;
    if (last_counter >= cur) {
        diff = last_counter - cur;
    } else {
        // counter wrapped around (crossed reload value)
        diff = last_counter + pit_div - cur;
    }
    last_counter = cur;

    // accumulate sub-ms pit ticks
    accum_ticks += diff;

    // convert accumulated ticks to milliseconds
    // pit_div ticks = 1 ms (at programmed frequency)
    while (accum_ticks >= pit_div) {
        accum_ticks -= pit_div;
        total_real_ms++;
        ticks++;
    }
}

// the damage oracle holds the ui clock while it renders its reference frame: on the one
// cpu that renders, GetRealMs returns the held value, so animations step by the same
// dt as in the frame being checked. every other cpu and GetRealMs64 (the scheduler
// timebase) are untouched.
static volatile uint32_t g_ui_hold_cpu = 0xFFFFFFFFu;
static volatile uint32_t g_ui_hold_ms = 0;
void Timer::HoldUiMs(bool on, uint32_t ms) {
    if (on) { g_ui_hold_ms = ms; g_ui_hold_cpu = SMP::CpuIndex(); }
    else g_ui_hold_cpu = 0xFFFFFFFFu;
}
bool Timer::UiHeld() { return g_ui_hold_cpu != 0xFFFFFFFFu; }
uint32_t Timer::GetRealMs() {
    if (__builtin_expect(g_ui_hold_cpu != 0xFFFFFFFFu, 0) && SMP::CpuIndex() == g_ui_hold_cpu) return g_ui_hold_ms;
    return (uint32_t)GetRealMs64();
}

static bool g_tsc_clock = false;
bool Timer::TscClock() { return g_tsc_clock; }

static uint64_t g_tsc_base = 0;
void Timer::StartAt(uint64_t ms) { GetRealMs64(); if (g_tsc_clock) g_tsc_base -= ms * TscPerMs(); }

uint64_t Timer::GetRealMs64() {
    // the kernel millisecond clock. before Start() the polled clock is all there is; after that,
    // the PIT-IRQ tick undercounts when VMware coalesces interrupts, and the polled clock loses whole
    // periods between samples. use the TSC, calibrated once at boot, which is immune to both.
    static uint64_t tsc_per_ms = 0;
    uint64_t& tsc_base = g_tsc_base;
    static bool     tsc_ready  = false;
    if (!tsc_ready) {
        uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
        // a tsc that changes rate with the p-state (core 2, k8/k10 and other
        // pre-invariant parts) cannot be a wall clock: boot calibration would
        // go wrong on the first downclock. hypervisors present a constant-rate
        // virtual tsc even when they hide cpuid.80000007.
        bool steady = CPUDetect::HasInvariantTSC() || CPUDetect::IsHypervisor();
        if (steady && f >= 1000000ull) {            // sane (>= 1 MHz)
            tsc_per_ms = f / 1000ull;
            uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
            tsc_base = ((uint64_t)hi << 32) | lo;
            tsc_ready = true;
            g_tsc_clock = true;
        }
    }
    if (tsc_ready) {
        uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
        uint64_t now = ((uint64_t)hi << 32) | lo;
        return (now - tsc_base) / tsc_per_ms;   // 64-bit: no 49.7-day wrap
    }
    // pre-CPUDetect early-boot fallback
    if (Scheduler::IsPreemptiveKernelSchedulerActive())
        return Scheduler::NowMs();
    PollUpdate();
    return total_real_ms;
}

uint64_t Timer::TscPerMs() {
    uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
    return f >= 1000000ull ? f / 1000ull : 2000000ull;
}

uint32_t Timer::ElapsedSinceLast() {
    uint32_t now = GetRealMs();
    uint32_t elapsed = now - last_elapsed_ms;
    // clamp impossible deltas: the clock source switches once at boot
    // (polled -> TSC), which can produce a one-time backward/huge jump, and a
    // single call never legitimately spans >60s of real time.
    if (elapsed > 60000u) elapsed = 0;
    last_elapsed_ms = now;
    return elapsed;
}

uint32_t Timer::GetTicks() {
    return GetRealMs();  // real ms, kept for callers that expect ms.
}

void Timer::WaitMs(uint32_t ms) {
    uint32_t start = GetRealMs();
    while (GetRealMs() - start < ms) {
        __asm__ __volatile__("pause");
    }
}

uint16_t Timer::ReadCounter() {
    outb_io(0x43, 0x00);     // latch counter 0
    uint8_t lo = inb_io(0x40);
    uint8_t hi = inb_io(0x40);
    return (uint16_t)((uint16_t)lo | ((uint16_t)hi << 8));
}

void Timer::outb_io(uint16_t port, uint8_t val) {
    __asm__ __volatile__("outb %0, %1" : : "a"(val), "Nd"(port));
}

uint8_t Timer::inb_io(uint16_t port) {
    uint8_t ret;
    __asm__ __volatile__("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
