// Pure HDA input-path selection, shared by the kernel driver and host tests.
// No kernel calls here: the caller supplies pin-presence sensing.
#pragma once
#include <stdint.h>

namespace HdaInputSelect {
constexpr int MAX_NODES = 256;
constexpr int MAX_CONN = 16;
constexpr int MAX_PATH = 8;

struct Node {
    uint8_t  present;
    uint8_t  type;
    uint8_t  nconn;
    uint8_t  conn[MAX_CONN];
    uint32_t wcap;
    uint32_t pincap;
    uint32_t cfg;
    uint32_t ampo;
    uint32_t ampi;
};

struct Path {
    uint8_t nodes[MAX_PATH];
    uint8_t idx[MAX_PATH];
    int     n;
    int     pin;
    int     dev;
};

typedef int (*SenseFn)(int nid, uint32_t pincap, void* user);

static inline bool pin_used_by_output(const Path* outs, int nout, int pin) {
    for (int i = 0; i < nout; i++) if (outs && outs[i].pin == pin) return true;
    return false;
}

// internal microphone first, then a jack with presence; never speaker,
// headphone or line-out, an output path's pin, or a digital pin.
static inline int input_score(const Node* nodes, int cad, int pin,
                              SenseFn sense, void* user) {
    if (pin < 0 || pin >= MAX_NODES) return -1;
    const Node& w = nodes[pin];
    if (!w.present || w.type != 4 || !(w.pincap & 0x20)) return -1;
    if (w.wcap & 0x200) return -1;
    int dev = (w.cfg >> 20) & 0xF;
    int loc = (w.cfg >> 24) & 0x3F;
    if (dev == 0 || dev == 1 || dev == 2) return -1;
    if (dev < 8 || dev > 11) return -1;
    int conn = (w.cfg >> 30) & 0x3;
    if (conn == 1) return -1;   // port connectivity none
    int sn = sense ? sense(pin, w.pincap, user) : -1;
    if (conn == 0 && sn == 0) return -1;   // a jack whose presence says empty
    (void)cad;
    bool internal = (loc & 0x30) == 0x10;
    int score = 100;
    if (dev == 10 && internal) score = 1000;
    else if (sn == 1) score = 500;
    if (dev == 10) score += 20;
    else if (dev == 8) score += 10;
    if (internal) score += 5;
    return score;
}

static inline void collect(const Node* nodes, int nid, int depth, bool* visited,
                           Path& p, Path* out, int& no, int maxout) {
    if (nid < 0 || nid >= MAX_NODES || no >= maxout) return;
    const Node& w = nodes[nid];
    if (!w.present || depth >= 7) return;
    p.nodes[depth] = (uint8_t)nid;
    p.n = depth + 1;
    if (w.type == 4) {
        if ((w.pincap & 0x20) && p.n >= 2) {
            p.pin = nid;
            out[no++] = p;
        }
        return;
    }
    if (w.type != 1 && w.type != 2 && w.type != 3) return; // ADC, MIX, SEL
    for (int i = 0; i < w.nconn; i++) {
        int c = w.conn[i];
        if (c < 0 || c >= MAX_NODES || visited[c]) continue;
        visited[c] = true;
        p.idx[depth] = (uint8_t)i;
        collect(nodes, c, depth + 1, visited, p, out, no, maxout);
        visited[c] = false;
        if (no >= maxout) return;
    }
}

static inline bool choose(const Node* nodes, const Path* outputs, int nout,
                          SenseFn sense, void* user, Path* result) {
    Path cands[16];
    int nc = 0;
    for (int nid = 0; nid < MAX_NODES && nc < 16; nid++) {
        const Node& w = nodes[nid];
        if (!w.present || w.type != 1 || w.nconn == 0) continue;
        Path p; p.n = 0; p.pin = -1; p.dev = 0;
        bool visited[MAX_NODES] = {};
        visited[nid] = true;
        collect(nodes, nid, 0, visited, p, cands, nc, 16);
    }
    int best = -1, best_score = -1;
    for (int i = 0; i < nc; i++) {
        int pin = cands[i].nodes[cands[i].n - 1];
        if (pin_used_by_output(outputs, nout, pin)) continue;
        int sc = input_score(nodes, 0, pin, sense, user);
        if (sc > best_score) { best_score = sc; best = i; }
    }
    if (best < 0) return false;
    Path p = cands[best];
    p.dev = (nodes[p.pin].cfg >> 20) & 0xF;
    *result = p;
    return true;
}
} // namespace HdaInputSelect
