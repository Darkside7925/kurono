// record what froze a running kurono in KPANIC.LOG as kind FREEZE. detection watches the tick,
// the kls owner word and desktop heartbeat, plus an NMI for all-cpus-stuck. the write
// gives up after 2 s so a disk hang does not block it.
#pragma once
#include "../kernel/types.h"

struct InterruptFrame;

namespace FreezeRec {

void ParseBoot(const char* cmdline);   // kurono.freezerec / .freeze.restart / .freezetest
void InitCpu();                        // bsp + each ap: arm the PMU NMI if cpuid has one
void Init();                           // bsp after SMP/CPUDetect
void Arm();                            // the desktop painted: start watching
bool Armed();

void OnTimer(uint32_t cpu, uint64_t rip, uint64_t cs, uint64_t rsp);
void NoteTimerIrq(uint32_t cpu, bool in);
void NoteIrq(uint32_t cpu, uint32_t vec, uint64_t rip);
bool OnNmi(InterruptFrame* f);
bool OnTestIpi();                      // kurono.freezetest=4 only
void OnGuiHook();                      // kurono.freezetest=3 only
void Poll();                           // monitor: disklog worker + watchdog

void SpawnTest();                      // spawn the kurono.freezetest runner
bool Enabled();
bool TestAllSpinWanted();

}  // namespace FreezeRec

// read by the GUI loop and the resched ipi path: one predictable load, off in
// every normal boot
extern volatile int  g_freezetest_mode;
extern volatile bool g_freeze_test_allspin;

// end of file.
