#pragma once
#include <stdint.h>
// kurono's side of the hypervisor (DESIGN.md).
namespace Hyper {
    void Early(uint64_t magic, uint64_t mbi);   // first act of kernel_main: keeps what a new start needs
    void Start(const char* cmdline);    // kurono.hyper=1: this cpu goes under it
    void Finish();                      // kurono knows its cpus now: are all of them under it
    void Leaving();                     // power off or restart asked for: silence is fine from now on
    void Busy(uint32_t secs);           // may be silent for that long once, up to 120
    uint32_t DmaUnits();                // vt-d units the hypervisor owns; 0 = it keeps no device out
    bool Active();
    bool Guests();                      // it runs guests for kurono
    bool CleanData(const uint8_t** p, uint32_t* n);     // .data as it was before the first line ran
    bool StartInfo(const uint8_t** p, uint32_t* n);     // the multiboot2 block of this start
    uint64_t Call(uint64_t nr, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t* second = nullptr);
    void CallAll(uint64_t* r);          // sixteen registers in the cpu's numbering, for calls that carry letters
    // its own questions, load_ask.cpp
    uint32_t Ask(uint32_t what, const char* detail);        // HvAskWhat -> HV_SAID_*
    uint32_t WhatIs(const char* action);                    // a name of action_table.h -> HvAskWhat
    uint32_t Setup();                   // word, rescue code, spares: only while there is no word
    const char* WhyNot();               // a line for kurono's own prompt, null without the hypervisor
    void PushPassword();
    void KeepClock();
    void KeepRecord();
    void Service();                     // now and then, from a kernel process
    uint32_t Scale();                   // of the desktop, percent
    void PaintAgain();
    void Beat();                        // once a second from the core's own housekeeping
    void Screen(uint64_t phys, uint32_t w, uint32_t h, uint32_t pitch);     // where a last message can be painted
    void Died(const char* why);         // the end of a panic; comes back only when the hypervisor is off
    void LogCounts(const char* when);   // one [hyper] line with the exits so far
    uint64_t OwnBytes();
    uint64_t OwnMemory();               // where it lives, for the self test
    void SelfTest();                    // kurono.hypertest=1
}
