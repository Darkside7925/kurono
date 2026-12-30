#pragma once

//  kurono.gfx.aphelp: the gui hands half of a large scaled blit to an idle ap.
//  the ap idle loop (proc/smp.cpp) polls this next to the boot film's job.
//  plain declarations only: smp.cpp builds with -mno-sse.
namespace WMMotion {
bool ApJobPending();
void ApJobService();
// run fn over rows [y0, y1): the lower half posted for a halted ap, the upper
// half here; the half nobody claimed is drawn here too. false = not split
// (flag off, small, one cpu, a job in flight): the caller draws it all. fn's
// `ap` says which side runs it (per-side scratch).
bool ParallelRows(void (*fn)(void* ctx, int ya, int yb, bool ap), void* ctx, int y0, int y1);
// a large plain copy on several cpus: [y0, y1) cut in bands, up to three idle
// aps take them beside the caller, which waits for all of them. fn keeps no
// shared scratch and ends its own non-temporal stores with sfence. false = not
// split (kurono.gfx.parcopy=0, one cpu, small, already in use).
bool ParallelBands(void (*fn)(void* ctx, int ya, int yb), void* ctx, int y0, int y1, size_t row_bytes);
}
