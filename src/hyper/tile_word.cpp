#include "ask.h"
// the first tile: a word that only its owner and the hypervisor know.

static const char* not_that(const HvLine& l) {
    static const char* const common[] = { "password", "passwort", "kurono", "admin", "administrator", "word", "secret", "geheim", "test", "hello", "hallo",
        "1234", "12345", "123456", "qwerty", "qwertz", "asdf", "root", "user", "login", "welcome", "computer", "laptop", "letmein", "none", "abc", "abcd", "abc123", "123" };
    char s[24]; uint32_t n = 0; bool one = true;
    for (uint32_t i = 0; i < l.n && n < 23; i++) if (l.t[i] != ' ') { s[n] = l.t[i] >= 'A' && l.t[i] <= 'Z' ? (char)(l.t[i] + 32) : l.t[i]; one = one && s[n] == s[0]; n++; }
    s[n] = 0;
    const char* why = n < 3 ? "A little longer, three letters at least." : one ? "Too easy to guess. Take one only you would pick." : nullptr;
    for (const char* c : common) { uint32_t i = 0; while (c[i] && c[i] == s[i]) i++; if (!c[i] && !s[i] && n >= 3) why = "Too easy to guess. Take one only you would pick."; }
    KCrypto::Wipe(s, sizeof(s));
    return why;
}
static const char* const g_again = "Is this your word? Enter keeps it.";

static void draw() {
    const int y = hv_head("Pick a word", "It shows up in every admin prompt. If a prompt doesn't show your word, don't type your password.") + 14;
    hv_field(y, g_talk.line, false);
    hv_note(y + 70, g_secret.chip ? "Kurono never gets to see it." : "No security chip in this PC: the word is a weaker sign.");
    hv_button(HV_TILE_W - HV_M, 304, "Continue", "Enter", true);
    hv_button(HV_TILE_W - HV_M - 206, 304, g_talk.change ? "Back" : "Later", "Esc", false);
    hv_layout_line(304);
}
static const HvTile* key(uint32_t k) {
    HvLine& l = g_talk.line;
    if (k == HV_K_ESC) return g_talk.change ? nullptr : &hv_tile_code;
    if (k != HV_K_ENTER) { hv_type(&l, k, 20); return &hv_tile_word; }
    if (g_talk.note != g_again) { g_talk.bad = false; if (const char* why = not_that(l)) hv_no(why); else g_talk.note = g_again; return &hv_tile_word; }
    hv_keep_word(l);
    if (g_talk.setup) g_talk.said = HV_SAID_SET;
    return &hv_tile_code;
}
const HvTile hv_tile_word = { 408, draw, key };
