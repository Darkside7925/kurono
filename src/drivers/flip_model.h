#pragma once
// a stand-in for the registers one flip uses: a pipe that runs at a fixed refresh,
// takes PLANE_SURF at the start of every vertical blank and counts frames and flips.
// the vm test (kurono.igpu.fliptest=1) and the host test put it behind the same
// read and write calls as the chip. any write that is not the surface of pipe a's
// first plane is counted as an error.
#include "flip_chain.h"

namespace FlipChain {

struct PipeModel {
    uint32_t period_us;
    uint64_t t0, now;               // microseconds
    uint64_t frame;                 // vblanks since t0
    uint32_t surf, surflive, flips, flip_ts, status;
    bool pending;
    uint32_t bad_writes, writes;
    // faults to inject
    uint32_t stall_after;           // from this flip on nothing is taken any more, 0 = never
    uint32_t underrun_at;           // the flip that reports an underrun, 0 = never
    void (*on_take)(uint32_t surf); // the panel starts showing this surface

    void Init(uint32_t period, uint64_t start, uint32_t fw_surf) {
        *this = PipeModel{};
        period_us = period; t0 = now = start;
        surf = surflive = fw_surf;
    }
    void Run(uint64_t to) {
        if (to < now) return;
        now = to;
        uint64_t f = (now - t0) / period_us;
        if (f == frame) return;
        if (pending && !(stall_after && flips >= stall_after)) {
            pending = false;
            surflive = surf;
            flips++;
            flip_ts = (uint32_t)(t0 + (frame + 1) * period_us);
            if (underrun_at && flips == underrun_at) status |= 1u << 28;
            if (on_take) on_take(surflive);
        }
        frame = f;
    }
    uint32_t Rd(uint32_t off) {
        switch (off) {
        case 0x70000 + F_DSL: return (uint32_t)(((now - t0) % period_us) * 1800u / period_us);
        case 0x70000 + F_TRANSCONF: return 0xC0000000u;
        case 0x70000 + F_FRMCNT: return (uint32_t)frame;
        case 0x70000 + F_FLIPCNT: return flips;
        case 0x70000 + F_FRMTS: return (uint32_t)(t0 + frame * period_us);
        case 0x70000 + F_FLIPTS: return flip_ts;
        case 0x70000 + F_STATUS: return status;
        case 0x70000 + F_CTL: return 0x84000008u;
        case 0x70000 + F_SURF: return surf;
        case 0x70000 + F_SURFLIVE: return surflive;
        case R_NOW: return (uint32_t)now;
        default: return 0;
        }
    }
    void Wr(uint32_t off, uint32_t v) {
        writes++;
        if (off != 0x70000 + F_SURF) { bad_writes++; return; }
        surf = v;
        pending = true;
    }
};

}  // namespace FlipChain

// end of file.
