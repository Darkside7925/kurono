#pragma once
#include "../kernel/types.h"

// a benchmark and frame statistics for the compositor, off unless asked.
// kurono.gfxstats=1 logs frame timing once a second. kurono.gfxbench=1 runs cursor,
// drag and idle phases after the desktop settles, and the shell command runs it too.
namespace GfxBench {

// boot flags.
void Configure(bool stats_line, bool run_at_boot);

// shell: start the benchmark (false if one is already running).
bool Start();
bool Running();
// one line for the shell after a run (empty while running or before).
const char* LastSummary();

// gui loop, top of each iteration: moves the synthetic pointer.
void Tick();

// gui loop, after each composited frame: the frame's render and present
// time, how many render passes it took (damage scissor), the paced period
// and whether the previous iteration also rendered.
void FrameDone(uint64_t render_ns, uint64_t present_ns, int passes,
               uint64_t period_ns, bool continuous, uint64_t late_ns);

}  // namespace GfxBench

// end of file.
