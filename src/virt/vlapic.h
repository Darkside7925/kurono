// kurono os - per vcpu local apic (xapic mmio mode) for smp linux guests
// the register file belongs to the vcpu's own thread. irr is the one part that others
// write (ipis, a timer that fires while the vcpu is parked), with atomic operations,
// so no lock is needed.
#pragma once
#include <stdint.h>

constexpr int VLAPIC_MAX = 32;

namespace VLapic {
    // init / sipi delivery: mode 5 = init, 6 = sipi (vector = start page)
    typedef void (*IpiFn)(int target, int mode, uint8_t vector);
    void Reset(int ncpu, IpiFn ipi);
    int  Count();
    uint32_t Read(int cpu, uint32_t off);
    void Write(int cpu, uint32_t off, uint32_t value);
    void Poll(uint64_t now_ns);                 // fire due timers of every vcpu
    int  Pending(int cpu);                      // highest vector that may be delivered, or -1
    bool IrrPending(int cpu);                   // any interrupt is waiting in irr
    int  InService(int cpu);                    // the highest one being handled, -1 = none (debug line)
    void Accept(int cpu, int vector);           // irr -> isr
    void Raise(int cpu, uint8_t vector);        // set irr (ipi, timer)
    void ResetOne(int cpu);                     // init: back to power-on state
    bool Enabled(int cpu);
    void SetKick(void (*fn)(int cpu));          // called when a vcpu gets a new interrupt
    void DumpCounts();                          // debug
    void Msi(uint32_t addr_lo, uint32_t addr_hi, uint32_t data);   // a device's message (any thread)
    void SetX2(bool on);                        // the next guest starts in x2apic mode, with a tsc-deadline timer
    bool X2();
    bool MsrRead(int cpu, uint32_t msr, uint64_t* v);    // 0x800..0x8ff and the tsc deadline; false = not ours
    bool MsrWrite(int cpu, uint32_t msr, uint64_t v);
    uint64_t DueNs(int cpu);                    // guest clock time of the next timer interrupt, 0 = none
    void FireDue(int cpu, uint64_t now_ns);     // raise it if that time has come (any thread)
}

// end of file.
