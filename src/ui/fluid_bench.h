#pragma once
#include "../kernel/types.h"

namespace FluidBench {

// boot cmdline parse. called once from the kernel init (kurono.fluid=...).
void Configure(const char* boot_cmdline);

// gui loop top (driven from GfxBench::Tick, before the damage gate).
void Tick();

// gui loop, after a composited frame (driven from GfxBench::FrameDone).
void FrameDone(uint64_t render_ns, uint64_t present_ns, int passes);

bool Running();

}  // namespace FluidBench

// end of file.
