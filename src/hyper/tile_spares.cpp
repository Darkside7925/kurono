#include "ask.h"
// the third tile: the choice of which drivers get a clean copy down here is kept only;
// HV_COUNT_SPARES tells Kurono what to hand over when copies are taken.

static const char* const g_kind[4] = { "Wi-Fi", "Touchpad", "Keyboard", "Graphics" };       // bit 0..3, HV_SPARE_*

static void draw() {
    const int y0 = hv_head("Keep spare drivers?", "Clean copies, locked away here. If one breaks or gets hijacked, the spare takes over.") + 4;
    for (int i = 0; i < 4; i++) {
        const int y = y0 + i * 47, x = HV_TILE_W - HV_M - 58; const bool on = g_secret.spares >> i & 1;
        if ((uint32_t)i == g_talk.row) hv_box(HV_M - 12, y + 2, HV_TILE_W - 2 * HV_M + 24, 43, 14, 0x14324A, 20);
        hv_text(HV_M + 2, y + 13, 300, g_kind[i], INK, HV_SMALL, 1);
        hv_well(x, y + 8, 58, 32, 16);
        if (on) hv_box(x + 1, y + 9, 56, 30, 15, BLUE, 256);
        hv_box(x + (on ? 29 : 3), y + 11, 26, 26, 13, 0xFFFFFF, 256);
    }
    hv_text(HV_M, 392, 300, "Arrows and Space", SOFT, HV_SMALL, 1);
    hv_button(HV_TILE_W - HV_M, 378, "Done", "Enter", true);
}
static const HvTile* key(uint32_t k) {
    if (k == HV_K_UP) g_talk.row = (g_talk.row + 3) % 4;
    if (k == HV_K_DOWN || k == 0x0F) g_talk.row = (g_talk.row + 1) % 4;
    if (k == 0x39) g_secret.spares ^= 1u << g_talk.row;
    if (k != HV_K_ENTER) return &hv_tile_spares;
    hv_keep_spares(g_secret.spares);
    return &hv_tile_ok;
}
const HvTile hv_tile_spares = { 482, draw, key };
