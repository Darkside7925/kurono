// kurono keeps the screen and an i915 container gets only the render, copy and
// video engines. display registers and the rest of the ggtt are read-only, and
// the vt-d domain always holds the screen's frames.
#pragma once

#include "types.h"

namespace KldIgpu {

// what the container is told (LX_KLD_OP_IGPU_INFO). layout shared with
// kld/drm/i915_share.c.
struct Info {
    uint32_t version;        // 1
    uint32_t shared;         // 1: render only
    uint64_t ggtt_lo, ggtt_hi;   // the container's range, ggtt addresses
    uint64_t top_lo, top_hi;     // and the one above the guc's reach
    uint64_t gsm_phys;       // ggtt entries behind their own address, 0 = bar0 + 8 mib
    uint32_t nro;            // read-only register ranges in bar0, inclusive
    uint32_t pad;
    struct { uint32_t lo, hi; } ro[8];
};

// the starter turns this on before it launches the container. it stays on for
// the whole boot.
void SetShare(bool on);
bool ShareOn();

// true when this grant is a shared one: share mode, the i915 family and a
// display class device.
bool IsShared(const char* family, uint32_t bdf);
bool SpaceShared(uint64_t as);

// the grant. false = refused, the reason is in the log and in Why().
bool Prepare(uint64_t as, uint32_t bdf);
bool Attach(uint64_t as, uint32_t bdf);
// the container is gone. called where the iommu domain of any other container
// is blocked. the gt is reset here.
void Release(uint64_t as, uint32_t bdf);
const char* Why();

bool RegWritable(uint64_t off);        // bar0 page at off may be written
bool GsmPageWritable(uint64_t page);   // ggtt entry page (512 entries, 2 mib)
bool CfgWriteRefused(uint32_t bdf, uint32_t off, uint32_t width);
int64_t FillInfo(uint64_t as, Info* out);
// one ggtt entry page for LX_KLD_OP_IGPU_GSM: its physical address.
uint64_t GsmPagePhys(uint32_t bdf, uint64_t page);

// the native driver's side. ggtt addresses at or above this belong to a
// container (4 gib when none does).
uint64_t NativeGgttTop();
// a surface a plane may go back to later, such as the firmware's.
void NoteSurface(uint32_t ggtt, uint64_t bytes);
// frames that a plane is about to scan, and frames no plane uses any more.
//
void ScanoutAdd(uint64_t phys, uint32_t pages);
void ScanoutDrop(uint64_t phys, uint32_t pages);

// the display's ggtt entries still read as they did at the grant.
bool DisplayIntact(bool log);

}  // namespace KldIgpu

// end of file.
