#pragma once
#include "../kernel/types.h"
// the vm part under the hypervisor (kurono.hyper=1): vt-x is not kurono's then, a guest cpu's stay is one
// call and its vmcs is a page in memory. VMM and EPTManager ask On() and come here.
namespace HvCalls {
    extern bool g_on;                       // set once by VMM::Init
    static inline bool On() { return __builtin_expect(g_on, 0); }
    bool Init();
    uint64_t Cap(uint32_t msr);             // a vt-x capability msr
    void Current(void* page);               // what VMRead and VMWrite mean on this cpu
    bool Read(uint32_t field, uint64_t* out);   // false: the value could not be read, do not take a zero
    void Write(uint32_t field, uint64_t v);
    bool VmOpen();
    bool VmClose();                         // false: the hypervisor still has it, keep its memory
    bool Map(uint64_t gpa, uint64_t pa, uint64_t bytes, uint32_t rights, bool large);
    bool Unmap(uint64_t gpa, uint64_t pages);       // false: refused, nothing was changed; Flush() must follow
    void Flush();                           // no cpu reaches an unmapped page any more
    // 0 = the guest stopped, -1 = it never ran. interrupts are off
    int  Run(void* page, uint64_t* regs, uint8_t* fx, uint64_t* cr2, uint64_t* msr);
    void Forget(void* page);                // its linear translations, at the next run
    bool Put(void* page);
    bool CpuGone(void* page);               // false: the hypervisor still has it, keep its memory
}
