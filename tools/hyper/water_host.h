#pragma once
// what both host programs stand on: ordinary memory as the screen, threads as the cpus that stand still
#include "../../src/hyper/ask.h"
#include "../../src/hyper/ask_text.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <x86intrin.h>
HvShared g_hv; HvTalk g_talk; HvSecret g_secret;
static uint8_t* g_fb; static const char* g_out; static uint32_t g_w, g_h, g_t0, g_every = 40; static int g_nr;
uint64_t hv_ticks(uint64_t ms) { return ms * g_hv.tsc_ms; }
static uint32_t g_clock, g_calls; static bool g_real;
uint32_t hv_now() { return g_real ? (uint32_t)(rdtsc() / g_hv.tsc_ms) : g_clock + g_calls++ / 6; }
void hv_speed(uint32_t, uint64_t) {}
bool hv_caps() { return false; } const char* hv_layout_name() { return "English (US)"; } void hv_no(const char* w) { g_talk.note = w; g_talk.bad = true; }
bool hv_type(HvLine* l, uint32_t k, uint32_t) { l->t[l->n++] = (char)k; return true; } void hv_keep_word(const HvLine&) {} void hv_keep_spares(uint32_t) {} bool hv_right_code(const HvLine&) { return true; } uint32_t hv_wait_left() { return 0; }
void hv_new_code(char o[24]) { strcpy(o, "K7QM 4XTR 9HVD 2WPN"); } bool hv_right_password(const HvLine&) { return true; }
namespace KCrypto { void Wipe(void* p, uint32_t n) { memset(p, 0, n); } }
void save(const char* tag) {
    char n[200]; snprintf(n, sizeof n, "%s/%03d-%s.ppm", g_out, g_nr++, tag); FILE* f = fopen(n, "wb"); fprintf(f, "P6\n%u %u\n255\n", g_w, g_h);
    std::vector<uint8_t> b(g_w * g_h * 3); const uint32_t* p = (const uint32_t*)g_fb;
    for (uint32_t i = 0; i < g_w * g_h; i++) { b[i * 3] = p[i] >> 16; b[i * 3 + 1] = p[i] >> 8; b[i * 3 + 2] = p[i]; }
    fwrite(b.data(), 1, b.size(), f); fclose(f);
}
static std::atomic<bool> g_stop{false}; static std::vector<std::thread> g_others;
void start(const char* o, uint32_t w, uint32_t h, int threads) {
    g_out = o; g_w = w; g_h = h; g_real = threads > 0;
    g_fb = (uint8_t*)aligned_alloc(4096, (size_t)g_w * g_h * 4); memset(g_fb, 0, (size_t)g_w * g_h * 4);
    g_hv.ask_room = hv_ask_bytes(w, h); g_hv.top = (uint64_t)aligned_alloc(4096, hv_ask_bytes(w, h)); g_hv.screen = { (uint64_t)g_fb, g_w, g_h, g_w * 4 };
    { const uint64_t a = rdtsc(); timespec s = { 0, 100000000 }; nanosleep(&s, nullptr); g_hv.tsc_ms = (rdtsc() - a) / 100; } if (!g_real) { g_hv.tsc_ms = 1000; }
    for (int i = 1; i < threads; i++) g_others.emplace_back([=] { while (!g_stop) { hv_lend_water(); _mm_pause(); } });
}
void end() { g_stop = true; for (auto& x : g_others) x.join(); }
