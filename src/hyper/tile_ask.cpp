#include "ask.h"
#define HV_ASK_SENTENCES
#include "ask_text.h"
// the administrator's question, the answer, and what Ctrl+Alt+Del shows when nothing
// asks. all are the same small panel (hv_look.cpp), and this holds what it says.

static const char g_told[] = "Told by Kurono, not checked.";
static bool about_password() { return g_talk.what == HV_ASK_PASSWORD; }
static void head() {
    HvPanel& p = g_panel;
    p = { g_talk.rescue ? "Forgot your password?" : g_say[g_talk.what], g_talk.detail, g_talk.detail[0] ? g_told : nullptr, about_password() ? "Your old password" : "Your password",
          { { "Allow", "Enter", true }, { "Deny", "Esc", false }, { nullptr, nullptr, false } }, 2, true };
    if (about_password() || g_talk.rescue) p.small = nullptr;       // these words are our own
    if (about_password()) p.says = "It was changed. Agree with the old one, or the new one does not count here.";
    if (g_talk.rescue) p.says = "Your rescue code opens it.";
}

static void draw_asked() { head(); g_panel.room = 1; g_panel.b[0] = { "Deny", "Esc", false }; g_panel.b[1].text = nullptr; }
static const HvTile* key_asked(uint32_t k) {
    if (k == HV_K_ESC) return nullptr;
    if (k == HV_K_THREE) return g_talk.rescue ? &hv_tile_help : &hv_tile_answer;
    return &hv_tile_asked;
}
const HvTile hv_tile_asked = { 0, draw_asked, key_asked };

static void draw_answer() { head(); if (about_password() && g_secret.code) g_panel.b[2] = { "Forgot it", "F4", false }; }
// the typed password: true = right. three wrong ones end the question
static bool check(bool* over) {
    if (hv_wait_left()) return false;
    g_talk.note = "One moment."; g_talk.bad = false;
    hv_look(HV_L_FRAME);
    g_talk.note = nullptr;
    const bool ok = hv_right_password(g_talk.line);
    if (ok) return true;
    KCrypto::Wipe(&g_talk.line, sizeof(HvLine)); hv_look(HV_L_NO);
    hv_no(++g_talk.tries == 1 ? "That's not your password. 2 tries left." : "That's not your password. 1 try left.");
    *over = g_talk.tries >= 3;
    return false;
}
static const HvTile* key_answer(uint32_t k) {
    if (k == HV_K_ESC) return nullptr;
    if (k == HV_K_F4 && about_password() && g_secret.code) return &hv_tile_help;
    if (k != HV_K_ENTER) { hv_type(&g_talk.line, k, 60); return &hv_tile_answer; }
    bool over = false;
    if (check(&over)) { g_talk.said = HV_SAID_YES; return nullptr; }
    return over ? nullptr : &hv_tile_answer;
}
const HvTile hv_tile_answer = { 0, draw_answer, key_answer };

static void draw_nobody() {
    g_panel = { "Nothing is asking you", "If you just saw a question for your password, it was not real. Don't answer it.", nullptr, "Your word",
                { { "Back", "Esc", true }, { g_secret.have_key ? g_secret.word ? "Change my word" : "Pick a word" : nullptr, "F3", false }, { nullptr, nullptr, false } }, 3, false };
    if (!g_secret.have_key) g_panel.small = "Kurono was started in a way that leaves no place to keep a word.";
}
static const HvTile* key_nobody(uint32_t k) {
    if (k == HV_K_ESC || k == HV_K_ENTER) return nullptr;
    if (k != HV_K_F3 || !g_secret.have_key) return &hv_tile_nobody;
    g_talk.change = true;
    return g_secret.pass ? &hv_tile_old : &hv_tile_word;
}
const HvTile hv_tile_nobody = { 0, draw_nobody, key_nobody };

static void draw_old() {
    g_panel = { "First your password", "So that nobody else can change your word.", nullptr, "Your password",
                { { "Go on", "Enter", true }, { "Back", "Esc", false }, { g_secret.code ? "Forgot it" : nullptr, "F4", false } }, 2, true };
}
static const HvTile* key_old(uint32_t k) {
    if (k == HV_K_ESC) return nullptr;
    if (k == HV_K_F4 && g_secret.code) return &hv_tile_help;
    if (k != HV_K_ENTER) { hv_type(&g_talk.line, k, 60); return &hv_tile_old; }
    bool over = false;
    if (check(&over)) return &hv_tile_word;
    return over ? nullptr : &hv_tile_old;
}
const HvTile hv_tile_old = { 0, draw_old, key_old };

static void draw_ok() { hv_text((HV_TILE_W - hv_text_w("OK", HV_BIG)) / 2, 54, 200, "OK", INK, HV_BIG, 1); }
static const HvTile* key_ok(uint32_t) { return &hv_tile_ok; }
const HvTile hv_tile_ok = { 150, draw_ok, key_ok };
