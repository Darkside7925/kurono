#include "ask.h"
// the second tile: the rescue code, shown once. and the page where it is typed when the
// password is forgotten; a used one is gone and the next is shown.

static void draw() {
    if (!g_talk.code[0]) hv_new_code(g_talk.code);
    const int y = hv_head("Your rescue code", "Write it on paper. If you ever forget your password, this is the way back in. You will only see it once.") + 16;
    for (int i = 0; i < 4; i++) {
        const int x = HV_M + i * 135;
        hv_well(x, y, 123, 60, 18);
        for (int j = 0; j < 4; j++) { const char c[2] = { g_talk.code[i * 5 + j], 0 }; hv_text(x + 34 + j * 20 - hv_text_w(c, HV_MID) / 2, y + 16, 40, c, INK, HV_MID, 1); }
    }
    hv_button(HV_TILE_W - HV_M, 304, "I wrote it down", "Enter", true);
}
static const HvTile* key(uint32_t k) {
    if (k != HV_K_ENTER) return &hv_tile_code;
    KCrypto::Wipe(g_talk.code, sizeof(g_talk.code));
    if (g_talk.rescue || (!g_talk.setup && !g_talk.change)) return nullptr;
    return &hv_tile_spares;
}
const HvTile hv_tile_code = { 408, draw, key };

static void draw_help() {
    g_panel = { "Your rescue code", "The sixteen letters and digits from your paper. Spaces do not matter. It works once, then you get a new one.", nullptr, "Rescue code",
                { { "Go on", "Enter", true }, { "Back", "Esc", false }, { nullptr, nullptr, false } }, 2, false };
}
static const HvTile* key_help(uint32_t k) {
    if (k == HV_K_ESC) return nullptr;
    if (k != HV_K_ENTER) { hv_type(&g_talk.line, k, 28); return &hv_tile_help; }
    if (hv_wait_left()) return &hv_tile_help;
    // on the way to change it all, the new code comes after the word anyway
    if (hv_right_code(g_talk.line)) { if (g_talk.change) return &hv_tile_word; g_talk.said = HV_SAID_YES; return &hv_tile_code; }
    KCrypto::Wipe(&g_talk.line, sizeof(HvLine));
    hv_look(HV_L_NO); hv_no("That is not the code.");
    return ++g_talk.tries >= 3 ? nullptr : &hv_tile_help;
}
const HvTile hv_tile_help = { 0, draw_help, key_help };
