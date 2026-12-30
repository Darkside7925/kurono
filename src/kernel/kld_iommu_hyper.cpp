// the third half next to vt-d and amd-vi: kurono runs under its hypervisor, which owns
// the vt-d units and their tables. everything here is a call.
#include "kld_iommu.h"
#include "kld_iommu_hw.h"
#include "../hyper/load.h"
#include "../hyper/hyper.h"

namespace KldIommu {
namespace {

bool enable(uint32_t) { return Hyper::DmaUnits() != 0; }
bool covered(uint32_t) { return true; }                 // every unit is on
int  levels() { return (int)Hyper::Call(HV_CALL_COUNT, HV_COUNT_DMA_LEVELS); }
uint64_t no_table(uint64_t, int) { return 0; }
uint64_t no_leaf(uint64_t, int, uint32_t) { return 0; }
bool is_leaf(uint64_t, int) { return false; }
void no_flush(uint64_t, uint64_t) {}
void no_domain_flush(uint16_t) {}                       // each map and unmap does it
void set_device(uint32_t bdf, uint64_t, uint16_t did) {
    if (Hyper::Call(HV_CALL_DMA_ASSIGN, BdfToRid(bdf), did)) {
        Hyper::Call(HV_CALL_DMA_ASSIGN, BdfToRid(bdf), 0);
        Log("[kld-iommu] the hypervisor refused a device, it is blocked\r\n");
    }
}
void block_device(uint32_t bdf, uint16_t) { Hyper::Call(HV_CALL_DMA_ASSIGN, BdfToRid(bdf), 0); }
bool device_blocked(uint32_t bdf) { return Hyper::Call(HV_CALL_DMA_ASSIGN, BdfToRid(bdf), HV_DMA_ASK) == 0; }
bool reserved(uint32_t bdf, bool shared, int i, uint64_t* b, uint64_t* e, uint32_t* p) { return g_vtd_ops.Reserved(bdf, shared, i, b, e, p); }
uint32_t requester(uint32_t bdf) { return bdf; }
void drain() {
    for (int i = 0; i < 16; i++) {
        uint64_t addr = 0, f = Hyper::Call(HV_CALL_DMA_FAULT, 0, 0, 0, &addr);
        if (!(f >> 63)) return;
        ReportFault(RidToBdf((uint16_t)f), addr, (uint32_t)(f >> 32) & 0xFF, "refused by the hypervisor's tables");
    }
}
void describe(bool) { Log("[iommu-report] vt-d units owned by the hypervisor: "); LogDec(Hyper::DmaUnits()); Log("\r\n"); }

uint32_t map_run(uint16_t did, uint64_t iova, uint64_t pa, uint32_t pages, uint32_t prot) {
    uint32_t done = 0;
    while (done < pages) {
        uint32_t n = pages - done > HV_DMA_RUN ? HV_DMA_RUN : pages - done;
        uint64_t off = (uint64_t)done * 4096;
        if (Hyper::Call(HV_CALL_DMA_MAP, did | (prot << 8) | ((uint64_t)n << 16), iova + off, pa + off)) break;
        done += n;
    }
    return done;
}
uint32_t unmap_run(uint16_t did, uint64_t iova, uint32_t pages) {
    uint32_t gone = 0;
    for (uint32_t at = 0; at < pages; at += HV_DMA_RUN) {
        uint32_t n = pages - at > HV_DMA_RUN ? HV_DMA_RUN : pages - at;
        uint64_t r = Hyper::Call(HV_CALL_DMA_UNMAP, did | ((uint64_t)n << 16), iova + (uint64_t)at * 4096);
        if (r != HV_BAD_CALL) gone += (uint32_t)r;
    }
    return gone;
}
void close_domain(uint16_t did) { Hyper::Call(HV_CALL_DMA_CLOSE, did); }

}  // namespace

const HwOps g_hyper_ops = {
    "vt-d under the hypervisor", nullptr, enable, covered, nullptr,
    levels, no_table, no_leaf, is_leaf, no_flush,
    set_device, set_device, block_device, device_blocked, no_domain_flush,
    reserved, requester,
    nullptr, nullptr,
    drain, describe, nullptr,
    nullptr,
    map_run, unmap_run, close_domain,
};

}  // namespace KldIommu
