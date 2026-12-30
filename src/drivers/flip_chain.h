#pragma once
// the page flip logic, without the kernel: which of the three picture buffers is
// drawn, which one waits for the vblank and which one the panel shows, what every
// buffer still misses, and the register sequence of one flip. pure code, so the
// same file runs in the kernel, against the register model of flip_model.h in a
// vm, and in the host test (flip_hosttest.cpp).
#ifdef FLIP_CHAIN_HOST
#include <stdint.h>
#else
#include "../kernel/types.h"
#endif

namespace FlipChain {

struct Box { int x0, y0, x1, y1; };

inline bool Empty(const Box& a) { return a.x1 <= a.x0 || a.y1 <= a.y0; }
inline bool Has(const Box& a, const Box& b) { return b.x0 >= a.x0 && b.y0 >= a.y0 && b.x1 <= a.x1 && b.y1 <= a.y1; }
inline bool Meets(const Box& a, const Box& b) { return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1; }
inline Box Union(const Box& a, const Box& b) {
    return Box{ a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
                a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
}
inline uint64_t Area(const Box& a) { return Empty(a) ? 0 : (uint64_t)(a.x1 - a.x0) * (uint64_t)(a.y1 - a.y0); }

// a list of boxes. it may only ever cover more than what was added, never less:
// a full list folds a new box into the entry that grows least.
struct Region {
    static constexpr int CAP = 64;
    Box b[CAP];
    int n;
    void Clear() { n = 0; }
    void Add(Box q) {
        if (Empty(q)) return;
        for (int i = 0; i < n; i++) if (Has(b[i], q)) return;
        for (int i = 0; i < n; ) { if (Has(q, b[i])) b[i] = b[--n]; else i++; }
        if (n < CAP) { b[n++] = q; return; }
        int best = 0; uint64_t bg = ~0ull;
        for (int i = 0; i < n; i++) {
            uint64_t g = Area(Union(b[i], q)) - Area(b[i]);
            if (g < bg) { bg = g; best = i; }
        }
        b[best] = Union(b[best], q);
    }
    void AddAll(const Region& r) { for (int i = 0; i < r.n; i++) Add(r.b[i]); }
    uint64_t Sum() const { uint64_t a = 0; for (int i = 0; i < n; i++) a += Area(b[i]); return a; }
};

struct Pieces {
    static constexpr int CAP = 256;
    Box b[CAP];
    int n;
};

// in minus cut. when the pieces run out of room the rest stays uncut: copying
// too much before anything is drawn is always right, copying too little never.
inline void Subtract(const Region& in, const Region* cut, Pieces* out) {
    out->n = 0;
    for (int i = 0; i < in.n; i++) {
        int first = out->n;
        out->b[out->n++] = in.b[i];
        if (!cut) continue;
        for (int c = 0; c < cut->n; c++) {
            const Box& k = cut->b[c];
            int end = out->n;
            for (int p = first; p < end; ) {
                Box a = out->b[p];
                if (!Meets(a, k)) { p++; continue; }
                if (out->n + 4 + (in.n - i) >= Pieces::CAP) { p++; continue; }
                // take it out, put back up to four pieces around the cut
                out->b[p] = out->b[--end];
                out->b[end] = out->b[--out->n];
                if (a.y0 < k.y0) out->b[out->n++] = Box{ a.x0, a.y0, a.x1, k.y0 };
                if (a.y1 > k.y1) out->b[out->n++] = Box{ a.x0, k.y1, a.x1, a.y1 };
                int y0 = a.y0 > k.y0 ? a.y0 : k.y0, y1 = a.y1 < k.y1 ? a.y1 : k.y1;
                if (a.x0 < k.x0) out->b[out->n++] = Box{ a.x0, y0, k.x0, y1 };
                if (a.x1 > k.x1) out->b[out->n++] = Box{ k.x1, y0, a.x1, y1 };
            }
        }
    }
}

// the same area as boxes that do not overlap.
inline void Disjoint(const Region& in, Pieces* out) {
    static Region one, before;
    static Pieces p;
    out->n = 0; before.Clear();
    for (int i = 0; i < in.n; i++) {
        one.Clear(); one.Add(in.b[i]);
        Subtract(one, &before, &p);
        // out of room: the box goes in whole, some of it is copied twice
        if (out->n + p.n + (in.n - i) > Pieces::CAP) out->b[out->n++] = in.b[i];
        else for (int k = 0; k < p.n; k++) out->b[out->n++] = p.b[k];
        before.b[before.n++] = in.b[i];
    }
}

// three buffers. at any time one is shown (live), at most one waits for the
// vblank (pend) and one is drawn (back). cur is the newest finished picture; every
// other buffer has a list of what it misses compared with cur.
struct Chain {
    static constexpr int N = 3;
    int w, h;
    int cur, live, pend, back;
    bool carry;              // back still misses stale[back]: nobody has drawn into it
    Region stale[N];
    Region queued;           // damage of a finished picture in back that could not be sent yet

    Box Whole() const { return Box{ 0, 0, w, h }; }
    Box Clip(Box q) const {
        if (q.x0 < 0) q.x0 = 0;
        if (q.y0 < 0) q.y0 = 0;
        if (q.x1 > w) q.x1 = w;
        if (q.y1 > h) q.y1 = h;
        return q;
    }
    // buffer 0 holds the whole newest picture, the others nothing yet
    void Start(int w_, int h_) {
        w = w_; h = h_;
        cur = 0; live = -1; pend = -1; back = 1;
        stale[0].Clear();
        for (int i = 1; i < N; i++) { stale[i].Clear(); stale[i].Add(Whole()); }
        queued.Clear();
        carry = true;
    }
    // the free buffer that misses least. with a flip still waiting there is only
    // one; once it landed the one shown before it is the better choice.
    int Pick() const {
        int best = -1; uint64_t ba = 0;
        for (int i = 0; i < N; i++) {
            if (i == live || i == pend || i == cur) continue;
            uint64_t a = stale[i].Sum();
            if (best < 0 || a < ba) { best = i; ba = a; }
        }
        return best;
    }
    // what has to be copied from cur into back before it is drawn: everything it
    // misses except what will be painted from the bottom up anyway.
    void Carry(const Region* painted, Pieces* out) {
        Subtract(stale[back], painted, out);
        stale[back].Clear();
        carry = false;
    }
    // back was armed as the next picture: it differs from the last one in d.
    void Sent(const Region& d) {
        for (int i = 0; i < N; i++) if (i != back) stale[i].AddAll(d);
        stale[back].Clear();
        cur = pend = back;
        queued.Clear();
        back = Pick();
        carry = stale[back].n != 0;
    }
    // the panel shows buffer k now (-1: a surface that is not ours). true when
    // another back buffer is the better one now.
    bool Shown(int k) {
        live = k;
        if (k == pend) pend = -1;
        if (!carry || queued.n) return false;
        int b = Pick();
        if (b < 0 || b == back) return false;
        back = b;
        carry = stale[back].n != 0;
        return true;
    }
};

// one flip on display version 14. linux v6.12 icl_plane_update_arm writes PLANE_CTL and
// PLANE_SURF. With the same control word, the surface write alone arms the update, and the hardware
// takes it at the next start of vertical blank. Everything else here is only read.
constexpr uint32_t F_DSL = 0x000, F_TRANSCONF = 0x008, F_FRMCNT = 0x040, F_FLIPCNT = 0x044;
constexpr uint32_t F_FRMTS = 0x048;      // PIPE_FRMTMSTMP: time of the last start of vblank
constexpr uint32_t F_FLIPTS = 0x04c;     // PIPE_FLIPTMSTMP: time the last flip was taken
constexpr uint32_t F_STATUS = 0x058;     // ICL_PIPESTATUS, underrun bits stay set until cleared
constexpr uint32_t F_CTL = 0x180, F_STRIDE = 0x188, F_POS = 0x18c, F_SIZE = 0x190, F_SURF = 0x19c;
constexpr uint32_t F_OFFSET = 0x1a4, F_SURFLIVE = 0x1ac;
constexpr uint32_t R_NOW = 0x44070;      // IVB_TIMESTAMP_CTR, microseconds
constexpr uint32_t R_DE_ISR0 = 0x44400;  // GEN8_DE_PIPE_ISR(pipe) + 0x10 * pipe
constexpr uint32_t STATUS_UNDERRUN = (1u << 31) | (1u << 28) | (1u << 27) | (1u << 26);
constexpr uint32_t ISR_UNDERRUN = (1u << 31) | (1u << 22) | (1u << 21);

// may a bare PLANE_SURF write be used on this display? every value as read. null = yes,
// else the reason.
struct PlaneRegs {
    uint32_t pwr_state, dc_state, srd_ctl, psr2_ctl, fbc_a, fbc_b;
    uint32_t transconf[4];          // pipes a..d, all ones = powered off
    uint32_t ctl[5];                // planes 1..5 of pipe a
    uint32_t stride, pos, size, offset, surf, surflive;
    uint64_t first_pte, gsm_base, fb_phys;
};
inline const char* PlaneRefusal(const PlaneRegs& r) {
    const uint32_t ON = 1u << 31, GONE = 0xFFFFFFFFu;
    if (r.pwr_state == GONE || (r.pwr_state & 3) != 3) return "power wells pw1/pw2 are not up";
    if (r.dc_state & 3) return "dc5/dc6 is enabled";
    if ((r.srd_ctl | r.psr2_ctl) & ON) return "panel self refresh is on";
    if ((r.fbc_a != GONE && (r.fbc_a & ON)) || (r.fbc_b != GONE && (r.fbc_b & ON))) return "framebuffer compression is on";
    for (int i = 1; i < 4; i++) if (r.transconf[i] != GONE && (r.transconf[i] & ON)) return "more than one pipe is lit";
    if (r.transconf[0] == GONE || !(r.transconf[0] & ON) || r.ctl[0] == GONE || !(r.ctl[0] & ON)) return "pipe a or its first plane is off";
    // format 27:23 = xrgb8888 (4 << 24), order 20, keys 22:21, tiling 12:10, async 9,
    // mirror 8, compression 15 and 4, rotation 1:0
    if ((r.ctl[0] & 0x0F800000u) != (4u << 24) ||
        (r.ctl[0] & ((1u << 20) | (3u << 21) | (7u << 10) | (1u << 9) | (1u << 8) | (1u << 15) | (1u << 4) | 3u)))
        return "the plane is not plain linear xrgb8888";
    for (int i = 1; i < 5; i++) if (r.ctl[i] != GONE && (r.ctl[i] & ON)) return "another plane of pipe a is on";
    if (r.offset || r.pos) return "plane offset or position is not 0";
    if ((r.surf & 0xFFFu) || (r.surflive & 0xFFFFF000u) != r.surf) return "the plane's surface is not what is shown";
    // the entry may point into stolen memory (bit 1), then it counts from its base
    const uint64_t at = (r.first_pte & 0x00003FFFFFFFF000ull) + ((r.first_pte & 2) ? r.gsm_base : 0);
    if (!(r.first_pte & 1) || at != r.fb_phys) return "the plane's first ggtt entry does not point at the framebuffer";
    return nullptr;
}

struct Io {
    uint32_t (*rd)(uint32_t off);
    void (*wr)(uint32_t off, uint32_t v);
};

struct Counts {
    uint32_t flips, latched, late, held, skipped;
    uint32_t fts_ok;                // latch times taken from the hardware's own stamp
    uint64_t lat_sum; uint32_t lat_max;
};

struct Flipper {
    enum Got { NOTHING, WAITING, TAKEN, DEAD, UNDERRUN, STOLEN };
    Io io;
    uint32_t base, isr;             // 0x70000 + pipe * 0x1000
    uint32_t period_us;
    uint32_t last_surf;             // what PLANE_SURF has to read back as
    bool armed;
    uint32_t arm_us, arm_frm, prev_frm;
    bool have_prev;
    uint32_t status_seen, isr_seen; // underrun bits set before the first flip: not ours
    uint32_t bad_status, bad_isr;
    uint32_t dead_frames, dead_us;
    Counts c;

    uint32_t R(uint32_t o) { return io.rd(base + o); }

    void Begin(Io i, uint32_t pipe, uint32_t period, uint32_t surf) {
        io = i; base = 0x70000 + pipe * 0x1000; isr = R_DE_ISR0 + pipe * 0x10;
        period_us = period ? period : 16667;
        last_surf = surf;
        armed = false; have_prev = false;
        arm_us = arm_frm = prev_frm = 0;
        status_seen = R(F_STATUS) & STATUS_UNDERRUN;
        isr_seen = io.rd(isr) & ISR_UNDERRUN;
        bad_status = bad_isr = dead_frames = dead_us = 0;
        c = Counts{};
    }
    // somebody else wrote the plane: leave it alone
    bool Ours() { return (R(F_SURF) & 0xFFFFF000u) == (last_surf & 0xFFFFF000u); }

    bool Underrun() {
        uint32_t s = R(F_STATUS) & STATUS_UNDERRUN & ~status_seen;
        uint32_t l = io.rd(isr);
        l = l == 0xFFFFFFFFu ? 0 : l & ISR_UNDERRUN & ~isr_seen;
        if (!s && !l) return false;
        bad_status = s; bad_isr = l;
        return true;
    }
    Got Arm(uint32_t surf) {
        if (!Ours()) return STOLEN;
        uint32_t frm = R(F_FRMCNT);
        uint32_t now = io.rd(R_NOW);
        io.wr(base + F_SURF, surf);
        last_surf = surf;
        // refreshes that showed the old picture again while something moved
        if (have_prev && now - arm_us < period_us * 6u) {
            uint32_t d = frm - prev_frm;
            if (d >= 2 && d < 8) c.skipped += d - 1;
        }
        prev_frm = frm; have_prev = true;
        arm_us = now; arm_frm = frm;
        armed = true;
        c.flips++;
        return WAITING;
    }
    Got Poll() {
        if (!armed) return NOTHING;
        // the counter first: when it says three vblanks went by, the surface read
        // after it cannot be older than that.
        uint32_t frm = R(F_FRMCNT);
        uint32_t now = io.rd(R_NOW);
        uint32_t live = R(F_SURFLIVE) & 0xFFFFF000u;
        if (live == (last_surf & 0xFFFFF000u)) {
            armed = false;
            uint32_t w = now - arm_us, t = R(F_FLIPTS) - arm_us;
            if (t <= w) { w = t; c.fts_ok++; }
            c.latched++;
            c.lat_sum += w;
            if (w > c.lat_max) c.lat_max = w;
            if (w > period_us + period_us / 4u) c.late++;
            return Underrun() ? UNDERRUN : TAKEN;
        }
        uint32_t w = now - arm_us, d = frm - arm_frm;
        if ((d >= 3 && w >= 2u * period_us) || w > 60000u) {
            dead_frames = d; dead_us = w;
            return DEAD;
        }
        return WAITING;
    }
    // microseconds since the last start of vertical blank; false when the stamp
    // makes no sense.
    bool SinceVblank(uint32_t* us) {
        uint32_t t = R(F_FRMTS), now = io.rd(R_NOW);
        uint32_t a = now - t;
        if (!t || a > period_us * 2u) return false;
        *us = a;
        return true;
    }
};

}  // namespace FlipChain

// end of file.
