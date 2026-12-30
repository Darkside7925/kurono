// host pictures of the question: the same hv_look.cpp, over a picture of the desktop.
// look_host OUTDIR DESK.ppm PERCENT [THREADS]; writes OUTDIR/NN-what.ppm. see look.sh
#include "water_host.h"
static const HvTile* g_t; static void page(const HvTile* t) { if (g_t) hv_look(HV_L_PAGE); g_t = t; t->draw(); }
void hv_look_beat() { if (!g_real) { g_clock += 1000 / g_hv.beat; g_calls = 0; } }
bool hv_water_slow() { return !g_real; } void hv_water_shown() {}
static void go(uint32_t ms, const char* tag = nullptr) { const uint32_t t = hv_now(); int n = 0; do { g_t->draw(); hv_look(HV_L_FRAME); if (tag && !g_real && n++ % 3 == 0) save(tag); } while (hv_now() - t < ms); }
static void type(const char* s) { for (; *s; s++) { hv_type(&g_talk.line, (uint32_t)*s, 60); go(60); } }
int main(int c, char** v) {
    FILE* f = fopen(v[2], "rb"); uint32_t w, h; if (!f || fscanf(f, "P6 %u %u 255", &w, &h) != 2) return 1;
    fgetc(f); start(v[1], w, h, c > 4 ? atoi(v[4]) : 0); std::vector<uint8_t> b((size_t)w * h * 3); if (fread(b.data(), 1, b.size(), f) != b.size()) return 1;
    uint32_t* fb = (uint32_t*)g_fb; for (uint32_t i = 0; i < w * h; i++) fb[i] = (uint32_t)b[i * 3] << 16 | (uint32_t)b[i * 3 + 1] << 8 | b[i * 3 + 2];
    std::vector<uint32_t> before(fb, fb + w * h); g_hv.scale = (uint32_t)atoi(v[3]); if (const char* r = getenv("ROOM")) g_hv.ask_room = strtoull(r, nullptr, 0) << 20;     // a screen that outgrew what was put aside
    g_talk.what = 3; strcpy(g_talk.detail, "terminal: write to /system/etc/b0.txt"); g_secret.word = g_secret.have_key = true; strcpy(g_secret.text, "moonboat harbor");
    auto quick = [&] { g_talk.note = nullptr; g_talk.bad = false; memset(&g_talk.line, 0, sizeof(HvLine)); g_t = nullptr; };
    uint64_t t0 = rdtsc(); page(&hv_tile_asked); if (!hv_look(HV_L_OPEN)) { puts("does not open"); return 1; } hv_look(HV_L_FRAME); printf("first picture %.1f ms\n", (double)(rdtsc() - t0) / (double)g_hv.tsc_ms);
    go(600, "in"); if (!g_real) save("closed");
    page(&hv_tile_answer); go(700, "opens"); type("Birne-7431"); if (!g_real) save("open");
    hv_look(HV_L_NO); hv_no("That's not your password. 2 tries left."); memset(&g_talk.line, 0, sizeof(HvLine)); go(420, "no"); if (!g_real) save("wrong");
    g_talk.note = nullptr; const uint32_t n0 = hv_now(); int n = 0; t0 = rdtsc(); while (hv_now() - n0 < 1000) { g_t->draw(); hv_look(HV_L_FRAME); n++; } printf("%d pictures in the last second\n", n);
    t0 = rdtsc(); hv_look(HV_L_CLOSE); printf("closed in %.0f ms\n", (double)(rdtsc() - t0) / (double)g_hv.tsc_ms);
    uint32_t bad = 0; for (uint32_t i = 0; i < w * h; i++) bad += fb[i] != before[i]; printf("%u pixels are not what they were\n", bad);
    if (!g_real) for (int k = 0; k < 2; k++) { quick(); g_secret.word = !k; page(&hv_tile_nobody); hv_look(HV_L_OPEN); go(700); save(k ? "nobody-no-word" : "nobody"); page(&hv_tile_old); go(700); save("old"); page(&hv_tile_help); go(700); save("code"); hv_look(HV_L_CLOSE); }
    for (uint32_t what = 0; !g_real && what < HV_ASK_N; what++) { quick(); g_talk.what = what; g_talk.rescue = what == HV_ASK_RESCUE; memset(g_talk.detail, 0, sizeof g_talk.detail); if (what & 1) memset(g_talk.detail, 'W', 96); g_secret.code = true; page(&hv_tile_answer); hv_look(HV_L_OPEN); go(500); if (what == 1 || what >= HV_ASK_RESCUE) save("each"); hv_look(HV_L_CLOSE); }
    end(); return 0;
}
