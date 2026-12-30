#include "ask.h"
#include "ask_text.h"
#include "../system/key_layouts_list.inc"
// kurono stands still, on all cpus and in its own time; one tile follows the other; kurono goes
// on. it hears allowed, denied or nobody there, never a key. the reasons: DESIGN.md.

HvTalk g_talk;
static uint32_t g_noes; static uint64_t g_quiet_until;       // questions without a yes in a row; no more before this tsc
static uint64_t g_parked_at, g_last_key;

// the key tables are the same ones Kurono types with.
static const struct { const char *base, *shift, *altgr; } g_maps[] = {
#include "../system/key_layouts_tables.inc"
};
static const struct { const char *id, *name; } g_names[] = { KEY_LAYOUT_LIST };
static_assert(sizeof(g_maps) / sizeof(g_maps[0]) == sizeof(g_names) / sizeof(g_names[0]), "one map per name");
const uint32_t hv_layouts = sizeof(g_names) / sizeof(g_names[0]);
const char* hv_layout_name() { return g_names[g_secret.layout].name; }

char hv_letter(uint32_t k) {
    static const char us[] = "`1234567890-=qwertyuiop[]\\asdfghjkl;'zxcvbnm,./", US[] = "~!@#$%^&*()_+QWERTYUIOP{}|ASDFGHJKL:\"ZXCVBNM<>?", pad[] = "789-456+1230.";
    if (k == 0x39) return ' ';
    if (k >= 0x47 && k <= 0x53) return pad[k - 0x47];
    const int at = k == 0x29 ? 0 : k >= 2 && k <= 13 ? (int)k - 1 : k >= 0x10 && k <= 0x1B ? (int)k - 0x10 + 13 : k == 0x2B ? 25
                 : k >= 0x1E && k <= 0x28 ? (int)k - 0x1E + 26 : k >= 0x2C && k <= 0x35 ? (int)k - 0x2C + 37 : -1;
    if (at < 0) return 0;
    const bool shift = hv_key_held(0x2A) || hv_key_held(0x36), alt = hv_key_held(0xB8);
    const auto& m = g_maps[g_secret.layout];
    const char* row = !m.base ? (alt ? nullptr : shift ? US : us) : alt ? m.altgr : shift ? m.shift : m.base;
    char c = row ? row[at] : 0;
    if (hv_caps() && !alt) { if (c >= 'a' && c <= 'z') c -= 32; else if (c >= 'A' && c <= 'Z') c += 32; }
    return c >= 32 ? c : 0;
}
bool hv_type(HvLine* l, uint32_t k, uint32_t most) {
    if (k == 0x0E) { if (l->n) l->t[--l->n] = 0; g_talk.note = nullptr; return true; }
    const char c = hv_letter(k);
    if (!c) return false;
    if (l->n < most) { l->t[l->n++] = c; l->t[l->n] = 0; }
    g_talk.note = nullptr;
    return true;
}
void hv_no(const char* why) { g_talk.note = why; g_talk.bad = true; }

// ---- stopping kurono for a while

static bool held(const HvCpu* c) { const uint32_t h = __atomic_load_n(&g_hv.hold, __ATOMIC_SEQ_CST); return h && h != c->index + 1 && !g_hv.dead; }
// some cpus leak their first cache past the ept: letters and pictures of letters must not stay in
// it (DESIGN.md: no secret may live here). a cpu that says it does not leak has nothing to do.
void hv_forget_cache() {
    uint32_t a, b, c, d;
    cpuid(7, 0, &a, &b, &c, &d);
    if ((d & (1u << 29)) && (rdmsr(0x10A) & 1)) return;
    if (d & (1u << 28)) wrmsr(0x10B, 1); else asm volatile("wbinvd" ::: "memory");
}
// the last thing on the way back to kurono; also from an nmi that hits right there
bool hv_hold_here(HvCpu* c) {
    bool stood = false;
    while (held(c)) { c->parked = 1; stood = true; hv_lend_water(); asm volatile("pause"); }
    if (stood && !g_hv.dead) { hv_forget_cache(); const uint32_t s = c->nmi_settled; if ((int32_t)(s - c->nmi_got) > 0) c->nmi_got = s; }
    if (!g_hv.dead) c->parked = 0;
    if (c->tsc != g_hv.tsc_off) { c->tsc = g_hv.tsc_off; vmwrite(F_TSC_OFFSET, c->tsc); }
    return stood;
}
static bool freeze(HvCpu* c) {
    uint32_t none = 0;
    const uint64_t t0 = g_hv.asked_at = rdtsc();
    if (g_hv.dead || !__atomic_compare_exchange_n(&g_hv.hold, &none, c->index + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return false;
    for (uint32_t k = 0; k < 10 && !g_hv.dead && hv_others_running(c, false); k++) {
        // one nmi each, and it is written down that this one is not kurono's
        for (uint32_t i = 0; i < HV_MAX_CPUS; i++) if (g_hv.cpu[i] && g_hv.cpu[i] != c) __atomic_add_fetch(&g_hv.cpu[i]->nmi_sent, 1u, __ATOMIC_SEQ_CST);
        hv_ipi_others(0xC4400);
        for (const uint64_t t = rdtsc(); rdtsc() - t < hv_ticks(5) && !g_hv.dead && hv_others_running(c, false); ) asm volatile("pause");
    }
    if (g_hv.dead || hv_others_running(c, false)) { __atomic_store_n(&g_hv.hold, 0u, __ATOMIC_SEQ_CST); return false; }
    for (uint32_t i = 0; i < HV_MAX_CPUS; i++) if (g_hv.cpu[i]) g_hv.cpu[i]->nmi_settled = g_hv.cpu[i]->nmi_sent;
    g_parked_at = rdtsc();
    hv_speed(3, t0);
    hv_keys_ask(true);
    return true;
}
// from here kurono's clocks go on where they stood. -> ms
static uint32_t go_on() {
    hv_keys_ask(false);
    KCrypto::Wipe(&g_talk, sizeof(g_talk));
    hv_forget_cache();
    hv_speed(2, g_last_key);
    const uint64_t gone = rdtsc() - g_parked_at;
    g_hv.tsc_off -= gone; g_hv.frozen += gone; g_hv.quiet = 0;
    __atomic_store_n(&g_hv.hold, 0u, __ATOMIC_SEQ_CST);
    return (uint32_t)(gone / hv_ticks(1));
}

// ---- one tile after the other

static bool typed_here(const HvTile* t) { return t == &hv_tile_answer || t == &hv_tile_old || t == &hv_tile_help; }
static bool begin(const HvTile* t) {                             // the tiles take the whole screen
    if (!hv_draw_open()) return false;
    hv_draw_begin(t->h); t->draw(); hv_water(HV_W_BEGIN, t->h);
    return true;
}
static uint64_t run(const HvTile* t) {
    bool water = t->h;
    if (!(water ? begin(t) : hv_look(HV_L_OPEN))) return HV_SAID_CANNOT;
    uint32_t last = hv_now(), opened = last, second = 0;
    while (t && !g_hv.dead) {
        if (g_secret.wait && typed_here(t)) {
            const uint32_t w = hv_wait_left();
            if (w != second) { second = w; if (w) hv_no(hv_say_wait()); else { g_secret.wait = 0; g_talk.note = nullptr; } }
        }
        if (water) hv_water(HV_W_FRAME); else { t->draw(); hv_look(HV_L_FRAME); }
        const uint32_t k = hv_key();
        if (!k) {
            const uint32_t now = hv_now();
            // the setup waits: somebody may look for paper and a pen. not for ever, though
            if (now - last > (g_talk.setup ? 600000u : 60000u) || (!g_talk.setup && now - opened > 300000u)) { if (g_talk.said == HV_SAID_NO) g_talk.said = HV_SAID_NOBODY; break; }
            if (t == &hv_tile_ok && now - last > 1350) break;
            continue;
        }
        last = hv_now(); g_last_key = rdtsc();
        const HvTile* n = t;
        if (k == HV_K_F2 && t != &hv_tile_asked) g_secret.layout = (g_secret.layout + 1) % hv_layouts;
        else n = t->key(k == 0x9C ? HV_K_ENTER : k);
        if (n != t) { KCrypto::Wipe(&g_talk.line, sizeof(HvLine)); g_talk.note = nullptr; g_talk.bad = false; g_talk.row = 0; }
        if (water && n == t) { hv_water(g_talk.bad && g_talk.note ? HV_W_NO : HV_W_KEY); hv_draw_begin(t->h); t->draw(); }
        else if (water && n) { hv_water(HV_W_POUR, n->h, n == &hv_tile_ok ? 150 : 0); hv_draw_begin(n->h); n->draw(); hv_water(HV_W_WRITE); last = hv_now(); }
        else if (n && n != t && !n->h) hv_look(HV_L_PAGE);
        else if (n && n->h) { hv_look(HV_L_LEAVE); water = true; if (!begin(n)) break; last = hv_now(); }
        t = n;
    }
    const uint64_t said = g_talk.said;
    if (water) { if (!g_hv.dead) hv_water(HV_W_END); hv_draw_close(g_hv.dead); }
    else hv_look(g_hv.dead ? HV_L_GONE : HV_L_CLOSE);
    return said;
}

static uint64_t question(HvCpu* c, const HvRegs* r, uint32_t what, uint32_t n, bool cut) {
    if (g_quiet_until > rdtsc()) return HV_SAID_REFUSED;
    if (!freeze(c)) return HV_SAID_BUSY;
    g_talk.setup = what == HV_ASK_SETUP; g_talk.what = what; g_talk.rescue = what == HV_ASK_RESCUE;
    g_talk.said = g_talk.setup ? HV_SAID_SKIPPED : HV_SAID_NO;
    uint32_t at = 0;
    for (uint32_t i = 0; i < n; i++) { const char ch = (char)(r->r[hv_twelve[i / 8]] >> (i % 8 * 8)); g_talk.detail[at++] = ch >= 32 && ch < 127 ? ch : '?'; }
    if (cut) for (uint32_t i = 0; i < 4; i++) g_talk.detail[at++] = " ..."[i];
    const uint64_t out = run(g_talk.setup ? &hv_tile_word : &hv_tile_asked);
    // three times no, or nobody there: a while without questions, longer each time
    if (out == HV_SAID_YES || out == HV_SAID_SET) g_noes = 0;
    else if (out != HV_SAID_CANNOT && ++g_noes >= 3) { const uint32_t k = g_noes - 3; g_quiet_until = rdtsc() + hv_ticks(k >= 6 ? 3600000 : 60000ull << k); }
    if (out == HV_SAID_YES && what == HV_ASK_RESCUE) g_secret.opened = rdtsc() + hv_ticks(600000);
    if (out == HV_SAID_YES && what == HV_ASK_PASSWORD) hv_password_take();
    return out | (uint64_t)go_on() << 32;
}
static bool can_ask() { return g_hv.keys && g_hv.screen.phys && g_hv.ask_room; }

// call 19. rbx: number | letters << 8 | cut << 16, the letters in twelve registers. no pointers.
uint64_t hv_ask(HvCpu* c, const HvRegs* r) {
    const uint64_t b = r->r[RBX]; const uint32_t what = b & 0xFF, n = b >> 8 & 0xFF;
    if ((what >= HV_ASK_N && what != HV_ASK_SETUP) || what == HV_ASK_PASSWORD || n > 96 || b >> 17) return HV_BAD_CALL;
    // the three tiles come once. a word that is there is changed after the password only
    if (what == HV_ASK_SETUP && (!can_ask() || !g_secret.have_key || g_secret.word)) return HV_SAID_FAILED;
    if (!can_ask() || (what == HV_ASK_RESCUE ? !g_secret.code : what != HV_ASK_SETUP && !g_secret.pass)) return HV_SAID_CANNOT;
    return question(c, r, what, n, b >> 16 & 1);
}
// call 21: the account password was made or changed
uint64_t hv_password(HvCpu* c, const HvRegs* r) {
    if (__atomic_exchange_n(&g_hv.password_busy, 1u, __ATOMIC_ACQUIRE)) return HV_SAID_BUSY;
    uint64_t out = hv_password_call(r);
    if (!out) out = HV_SAID_YES;
    else if (out == 1) out = can_ask() ? question(c, r, HV_ASK_PASSWORD, 0, false) : (uint64_t)HV_SAID_CANNOT;
    __atomic_store_n(&g_hv.password_busy, 0u, __ATOMIC_RELEASE);
    return out;
}

// Ctrl+Alt+Del while kurono ran
void hv_attention(HvCpu* c) {
    if (!can_ask()) { g_hv.attention = 0; return; }
    if (!freeze(c)) return;                 // somebody else is at it, or it is dying; the wish stays
    g_hv.attention = 0;
    run(&hv_tile_nobody);
    go_on();
}
