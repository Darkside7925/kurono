// Host test for the shared HDA input-path selector.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include "../../src/drivers/hda_input_select.h"
using namespace HdaInputSelect;
static int g_sense[256];
static int sense_cb(int nid, uint32_t, void*) { return (nid >= 0 && nid < 256) ? g_sense[nid] : -1; }
int main(int argc, char** argv) {
    if (argc < 2) return 2;
    for (int a = 1; a < argc; a++) {
        Node nodes[MAX_NODES] = {};
        Path outs[8] = {};
        int nout = 0;
        for (int i = 0; i < 256; i++) g_sense[i] = -1;
        std::ifstream f(argv[a]);
        if (!f) { printf("%s: cannot open\n", argv[a]); return 1; }
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream is(line);
            std::string kw; is >> kw;
            if (kw == "outpin") {
                std::string v; is >> v;
                if (nout < 8) outs[nout].pin = (int)std::stoul(v, nullptr, 0), nout++;
            } else if (kw == "sense") {
                std::string n, v; is >> n >> v;
                int nid = (int)std::stoul(n, nullptr, 0);
                if (nid >= 0 && nid < 256) g_sense[nid] = std::stoi(v, nullptr, 0);
            } else if (kw == "node") {
                std::string n, t, wc, pc, cfg, ai;
                is >> n >> t >> wc >> pc >> cfg >> ai;
                int nid = (int)std::stoul(n, nullptr, 0);
                if (nid < 0 || nid >= 256) continue;
                Node& w = nodes[nid];
                w.present = 1;
                w.type = (uint8_t)std::stoul(t, nullptr, 0);
                w.wcap = (uint32_t)std::stoul(wc, nullptr, 0);
                w.pincap = (uint32_t)std::stoul(pc, nullptr, 0);
                w.cfg = (uint32_t)std::stoul(cfg, nullptr, 0);
                w.ampi = (uint32_t)std::stoul(ai, nullptr, 0);
                if (is) {
                    std::string cs; is >> cs;
                    std::stringstream ss(cs);
                    std::string c;
                    while (std::getline(ss, c, ',') && w.nconn < MAX_CONN)
                        w.conn[w.nconn++] = (uint8_t)std::stoul(c, nullptr, 0);
                }
            }
        }
        Path p;
        bool ok = choose(nodes, outs, nout, sense_cb, nullptr, &p);
        printf("%s: ", argv[a]);
        if (!ok) { printf("no microphone (clean no-path)\n"); continue; }
        printf("pin=0x%02x dev=%d route=", p.pin, p.dev);
        for (int k = 0; k < p.n; k++) {
            if (k) printf(">");
            printf("0x%02x", p.nodes[k]);
        }
        printf(" amp_idx=");
        for (int k = 0; k < p.n - 1; k++) {
            if (nodes[p.nodes[k]].ampi) printf("%s%d", k ? "," : "", p.idx[k]);
        }
        printf("\n");
    }
    return 0;
}
