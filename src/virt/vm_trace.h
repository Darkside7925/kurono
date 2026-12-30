#pragma once
#include "../kernel/types.h"

// Fixed storage only. The watchdog must work even if the VM lock is stuck.
namespace VmTrace {
    struct alignas(64) Counts {
        uint64_t halts, fires, late_fires, worst_ns;
        uint64_t late_wakes, wakes, worst_wake_ns, kicks;
        uint64_t rip, exits, ready_ns;
        uint32_t flags, reason;
        bool parked;
        void fire(uint64_t delay) {
            fires++;
            if (delay >= 1000000) late_fires++;
            if (delay > worst_ns) worst_ns = delay;
        }
        void woke(uint64_t delay) {
            wakes++;
            if (delay >= 10000000) late_wakes++;
            if (delay > worst_wake_ns) worst_wake_ns = delay;
        }
    };
    extern Counts cpu[];
    extern uint32_t ports[65536];
    extern volatile int lock_cpu;
    struct State {
        uint64_t rip, exits, wake_at, runs;
        uint32_t flags, reason, kicks, pv, host;
        bool started, halted, parking, busy, pv_pending;
    };
    State Read(int k, bool threaded);
    struct DiskCounts {
        uint32_t queued, replied, nudges, delayed, delayed_replied, delayed_errors, max_wait_us;
    };
    DiskCounts DiskSnapshot();
    uint32_t DiskPending();
    void Tick();
    void Begin(uint32_t mb);
    void Plan(int n);
    void Stage(const char* name, uint64_t kernel, uint64_t initrd);
    void Running();
    void Reject(const char* reason);
    void End(const char* reason, bool failure);
}
