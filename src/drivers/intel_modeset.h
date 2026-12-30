#pragma once
#include "../kernel/types.h"

// stage 2 of intel display setup: light an external displayport sink on a type-c port
// through pipe b on meteor lake and arrow lake. every mmio write goes through an
// allowlist, waits are bounded, and a failure rolls back what it enabled.
namespace IntelModeset {

// boot entry: runs only when the last stage 1 aux probe found an external
// dp sink on a type-c port. skipped when disabled is true
// (kurono.igpu.modeset=0) or when a root file KUROMODE.OFF exists on the
// KURONO fat partition.
int Boot(bool disabled);

// `gpumode light [hz]`: light now (hz picks the edid timing at the native
// resolution closest to it, default 60).
int Light(char* out, int maxo, uint32_t target_hz);
// `gpumode off`: undo everything Light enabled (the framebuffer memory is
// kept, a second screen may still point at it).
int Off(char* out, int maxo);
// `gpumode status`
int Status(char* out, int maxo);

// live refresh switching on the lit pipe b sink
// the integer refresh rates the sink's edid offers at the current resolution,
// ascending. 0 while nothing is lit or no edid was decoded.
int Rates(uint32_t* hz, int max);
// the rate pipe b scans out now (0 while off).
uint32_t CurrentHz();
uint32_t CurrentMilliHz();
// `gpumode rate HZ` / Settings > Display: turn pipe b off and light it again
// at the edid timing closest to hz at the current resolution. the accelerated
// present paths are suspended first and re-arm on the new mode. on failure the
// previous timing is restored and 0 is returned.
int SetRate(char* out, int maxo, uint32_t hz);
// boot: re-light pipe b at UIConfig display.dp_hz after the config store is
// up (the early Boot() call runs before KVFS). 0 when nothing changed.
int ApplySavedRate();
// push the lit pipe's current rate into the registered compositor output so
// the pacer ceiling and the settings page see it. no-op before registration.
//
void PublishOutputRate();

// the lit output for the outputs layer: framebuffer physical address
// (identity mapped, 2 mb aligned, size a 2 mb multiple), mode and pitch.
// false while nothing is lit.
bool GetOutput(uint64_t* phys, int* w, int* h, uint32_t* pitch);

// the ggtt offset plane 1 of pipe b scans while lit (the window ggtt_setup
// programmed), for stage 3 acceleration which reuses that mapping. false
// while nothing is lit.
bool GetOutputGgtt(uint32_t* ggtt);

// kurono.igpu.legacytc=1: true when pipe b is lit on a legacy type-c port
// and the sink reported lock after enable, i.e. the external screen should
// carry the menu bar and dock (the boot code makes it the primary).
bool LegacyTcLit();

}

// end of file.
