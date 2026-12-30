// stallrec.h - where time goes missing: per cpu the longest gap between two timer
// ticks and the longest stretch one kernel context kept the cpu.
#ifndef KURONO_STALLREC_H
#define KURONO_STALLREC_H
#include "../kernel/types.h"
struct Process;
struct InterruptFrame;
namespace StallRec {
void Tick(uint32_t cpu, const InterruptFrame* frame);   // from the timer interrupt
void Switch(uint32_t cpu, Process* next);               // the cpu takes another task
void Ticks(uint32_t n);                                 // timer interrupts cpu 0 took
void Guest(uint32_t cpu, bool on);                      // the ticks between on and off interrupted a guest
void Flush();                                           // process context: print what was caught
void SetHoldLog(bool on);                               // kurono.holdlog=0: no [hold1] lines
}
#endif
// end of file.
