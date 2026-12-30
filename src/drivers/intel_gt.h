#pragma once
#include "../kernel/types.h"

// intel gt bring-up and 2d blits on xe-lpg (meteor lake / arrow lake, graphics 12.70) without guc
// firmware: forcewake, pat and mocs, a logical ring context with its own ppgtt, execlist submission on
// the blitter engine (bcs0), and XY_FAST_COLOR_BLT / XY_FAST_COPY_BLT batches. everything is off by
// default. kurono.igpu.gt=1 starts the engine and checks that a no-op batch ran.
namespace IntelGt {

// boot entry, after IntelAccel::Boot. gt = kurono.igpu.gt=1, blt =
// kurono.igpu.blt=1 (implies gt), sim = kurono.igpu.gttest=1 (qemu stand-in,
// implies both). silent and inert when all are false.
int Boot(bool gt, bool blt, bool sim);
// kurono.igpu.selftest=N: N random fills and copies checked against a cpu model after the
// blitter ladder (default off).
void SetSelftest(int n, int jobops, int mode, int flush);   // flush: 0 none, 1 on overlap (default), 2 every blit

bool Ready();        // the engine ran the no-op job
bool BlitReady();    // the fill and copy tests passed too
bool Simulated();    // the qemu software model stands in for the engine
// the copy test with a cpu-cached, unflushed source passed: the engine reads
// what the cpu wrote without a clflush (pat index 3, one way coherent).
bool CoherentRead();

// make a physically contiguous ram buffer addressable by the engine, at the
// address of its physical pages. scanout = the display reads it: uncached, so
// what the engine writes is in ram when the plane fetches it.
bool MapBuffer(uint64_t phys, uint64_t bytes, bool scanout);

// one job at a time: Begin, any number of Add*, Submit. Submit returns the
// job's sequence number, 0 when nothing could be submitted.
bool Busy();
bool Begin();
bool AddCopy(uint64_t dst_phys, uint32_t dst_pitch, int dx, int dy,
             uint64_t src_phys, uint32_t src_pitch, int sx, int sy, int w, int h);
bool AddFill(uint64_t dst_phys, uint32_t dst_pitch, int x, int y, int w, int h, uint32_t color);
uint32_t Submit();
// 1 = finished, 0 = still running, -1 = failed (timed out: the gt is now off).
int Poll(uint32_t seq);
// spin until the job finishes or timeout_us passes on this cpu.
bool Wait(uint32_t seq, uint32_t timeout_us);

void Off(const char* why);
int Status(char* out, int maxo);
int SelfTest(char* out, int maxo);   // `gpuaccel gttest`: runs the blit ladder again
// [gui] report: jobs, kilobytes blitted and engine microseconds since the last call.
void TakeStats(uint32_t* jobs, uint64_t* kb, uint64_t* job_us, uint32_t* fails);

}
// end of file.
