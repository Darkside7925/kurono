// host picture of the tiles' water: the same hv_water.cpp and hv_draw.cpp, drawn into ordinary
// memory. water_host OUTDIR W H [threads]; writes OUTDIR/NN-ms.ppm. see tools/hyper/water.sh
#include "water_host.h"
// called by hv_water.cpp after every picture when it is built for this
bool hv_water_slow() { return !g_real; }
void hv_water_shown() { static uint32_t n; n++; g_clock = n * 1000 / g_hv.beat; g_calls = 0; char t[32]; if (!g_real && g_clock - g_t0 >= g_every) { g_t0 = g_clock; snprintf(t, sizeof t, "%u", g_clock); save(t); } }
static void run(uint32_t ms) { const uint32_t t = hv_now(); while (hv_now() - t < ms) hv_water(HV_W_FRAME); }
void hv_look_beat() {}
int main(int c, char** v) {
    const int threads = c > 4 ? atoi(v[4]) : 0; start(v[1], atoi(v[2]), atoi(v[3]), threads);
    g_talk.setup = true; g_secret.spares = 13; g_hv.hz = c > 5 ? atoi(v[5]) : 60;
    const HvTile* t = &hv_tile_word; const HvTile* order[3] = { &hv_tile_code, &hv_tile_spares, &hv_tile_ok };
    hv_draw_open(); hv_draw_begin(t->h); t->draw(); hv_water(HV_W_BEGIN, t->h); run(700); if (!g_real) save("word");
    for (const char* s = "moonboat harbor"; *s; s++) { hv_type(&g_talk.line, (uint32_t)*s, 20); hv_water(HV_W_KEY); hv_draw_begin(t->h); t->draw(); run(60); }
    if (!g_real) save("typed");
    hv_no("Too easy to guess. Take one only you would pick."); hv_water(HV_W_NO); hv_draw_begin(t->h); t->draw(); run(300);
    if (!g_real) save("no");
    run(500); g_talk.note = nullptr;
    for (auto n : order) { hv_water(HV_W_POUR, n->h, n == &hv_tile_ok ? 150 : 0); memset(&g_talk.line, 0, sizeof(HvLine)); hv_draw_begin(n->h); n->draw(); hv_water(HV_W_WRITE); run(g_real ? 3000 : 900); if (!g_real) save("there"); }
    printf("cost %.2f ms, dearest %.2f ms, %u pictures a second, %u threads\n", g_hv.water[0] / 100., g_hv.water[1] / 100., g_hv.water[2], threads);
    hv_water(HV_W_END); end(); return 0;
}
