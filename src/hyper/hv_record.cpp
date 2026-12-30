#include "ask.h"
// the word, the check value of the administrator password, the one of the rescue code and the
// choice of spares: 192 bytes that only the key from the loader opens. kurono keeps the closed
// record on the disk and cannot read, change or make one.

HvSecret g_secret;
static struct Inside {
    uint32_t iters; uint8_t layout, has, spares, salt_len;      // has: 1 word, 2 password, 4 code
    char     salt[24]; uint8_t digest[32];                      // the account's own salt and pbkdf2 digest
    char     word[24];
    uint8_t  code_salt[8], code[32], zero[32];
} I;
static_assert(sizeof(Inside) == 160 && HV_REC_BYTES == 192, "nonce 16, closed 160, seal 16");
static uint8_t g_key[32], g_rec[HV_REC_BYTES];

uint64_t hv_ticks(uint64_t ms) { return ms * (g_hv.tsc_ms ? g_hv.tsc_ms : 3000000); }
void hv_speed(uint32_t i, uint64_t since) { const uint64_t t = (rdtsc() - since) * 10 / hv_ticks(1); g_hv.speed[i] = t > 65535 ? 65535 : (uint16_t)t; }
uint32_t hv_now() { return (uint32_t)(rdtsc() / (g_hv.tsc_ms ? g_hv.tsc_ms : 3000000)); }

static void key_for(const char* what, uint8_t out[32]) { uint32_t n = 0; while (what[n]) n++; KCrypto::HmacSha256(g_key, 32, what, n, out); }
static void cover(const uint8_t* nonce, uint8_t* p) {           // the same call closes and opens
    uint8_t k[32], in[17], pad[32];
    key_for("kurono hypervisor record: closed", k);
    for (uint32_t i = 0; i < 16; i++) in[i] = nonce[i];
    for (uint32_t n = 0; n < 5; n++) { in[16] = (uint8_t)n; KCrypto::HmacSha256(k, 32, in, 17, pad); for (uint32_t i = 0; i < 32; i++) p[n * 32 + i] ^= pad[i]; }
    KCrypto::Wipe(k, 32); KCrypto::Wipe(pad, 32);
}
static void seal(const uint8_t* rec, uint8_t out[32]) { uint8_t k[32]; key_for("kurono hypervisor record: seal", k); KCrypto::HmacSha256(k, 32, rec, 176, out); KCrypto::Wipe(k, 32); }

static void keep() {
    I.layout = (uint8_t)g_secret.layout; I.spares = (uint8_t)g_secret.spares;
    I.has = (uint8_t)(g_secret.word | g_secret.pass << 1 | g_secret.code << 2);
    if (!g_secret.have_key) return;                             // then it lasts until the pc is switched off
    KCrypto::Random(g_rec, 16);
    for (uint32_t i = 0; i < 160; i++) g_rec[16 + i] = ((const uint8_t*)&I)[i];
    cover(g_rec, g_rec + 16);
    uint8_t t[32]; seal(g_rec, t);
    for (uint32_t i = 0; i < 16; i++) g_rec[176 + i] = t[i];
    g_secret.fresh = true;
}

// once, before anything of kurono's but its first steps ran
void hv_record_start(const HvBoot* b) {
    g_secret.spares = 15;
    if (!(b->have & HV_HAVE_KEY)) return;
    for (uint32_t i = 0; i < 32; i++) g_key[i] = b->key[i];
    g_secret.have_key = true; g_secret.chip = b->have & HV_HAVE_CHIP;
    if (!(b->have & HV_HAVE_REC)) return;
    uint8_t t[32];
    seal(b->rec, t);
    if (!KCrypto::Equal(t, b->rec + 176, 16)) { g_secret.lost = true; hv_say("the kept word does not open: another pc, an update, or changed", 0, 0); return; }
    for (uint32_t i = 0; i < 160; i++) ((uint8_t*)&I)[i] = b->rec[16 + i];
    cover(b->rec, (uint8_t*)&I);
    g_secret.word = I.has & 1; g_secret.pass = I.has & 2; g_secret.code = I.has & 4;
    g_secret.layout = I.layout < hv_layouts ? I.layout : 0; g_secret.spares = I.spares & 15;
    for (uint32_t i = 0; i < 23; i++) g_secret.text[i] = I.word[i];
}
// rbx: 0 is there a new one, 1 it is on the disk, 2 and 3: its two halves in twelve registers. closed, so anybody may have it
const uint8_t hv_twelve[12] = { RCX, RDX, RSI, RDI, 8, 9, 10, 11, 12, 13, 14, 15 };
uint64_t hv_record_call(HvRegs* r) {
    const uint64_t what = r->r[RBX];
    if (what == 1) g_secret.fresh = false;
    if (what > 3) return HV_BAD_CALL;
    if (what < 2 || !g_secret.fresh) return what == 0 && g_secret.fresh;
    for (uint32_t i = 0; i < 12; i++) { uint64_t v = 0; for (uint32_t k = 0; k < 8; k++) v |= (uint64_t)g_rec[(what - 2) * 96 + i * 8 + k] << (k * 8); r->r[hv_twelve[i]] = v; }
    return 1;
}

// tries are counted together, whatever was tried.

uint32_t hv_wait_left() { const uint64_t t = rdtsc(); return g_secret.wait > t ? (uint32_t)((g_secret.wait - t) / hv_ticks(1000)) + 1 : 0; }
const char* hv_say_wait() {
    static char out[56];
    uint32_t s = hv_wait_left(), n = 0;
    char d[12]; int k = 11; d[k] = 0;
    do d[--k] = (char)('0' + s % 10); while (s /= 10);
    const char* const part[3] = { "Too many wrong tries. Wait ", d + k, " seconds." };
    for (const char* t : part) for (uint32_t i = 0; t[i] && n < 55; i++) out[n++] = t[i];
    out[n] = 0;
    return out;
}
static bool judge(bool ok) {
    if (ok) { g_secret.wrong = 0; g_secret.wait = 0; return true; }
    if (++g_secret.wrong >= 5) { const uint32_t n = g_secret.wrong - 5; g_secret.wait = rdtsc() + hv_ticks(n >= 7 ? 3600000 : 30000ull << n); }
    return false;
}

bool hv_right_password(const HvLine& l) {
    uint8_t d[32];
    if (!g_secret.pass || hv_wait_left()) return false;
    KCrypto::Pbkdf2Sha256((const uint8_t*)l.t, l.n, (const uint8_t*)I.salt, I.salt_len, I.iters, d, 32);
    const bool ok = KCrypto::Equal(d, I.digest, 32);
    KCrypto::Wipe(d, 32);
    return judge(ok);
}

// the check value of the account that may answer, from kurono, where that password is made.
// 0: there was none, or it is the same. 1: another one, somebody has to agree.
static struct { uint32_t iters, n; char salt[24]; uint8_t digest[32]; } g_new;
uint64_t hv_password_call(const HvRegs* r) {
    const uint64_t b = r->r[RBX];
    g_new.iters = (uint32_t)b; g_new.n = (uint32_t)(b >> 32);
    // not weaker than the accounts are today, and not so slow that a question hangs
    if (g_new.iters < 200000 || g_new.iters > 4000000 || g_new.n < 8 || g_new.n > 24) return HV_BAD_CALL;
    for (uint32_t i = 0; i < 32; i++) g_new.digest[i] = (uint8_t)(r->r[hv_twelve[i / 8]] >> (i % 8 * 8));
    for (uint32_t i = 0; i < 24; i++) g_new.salt[i] = i < g_new.n ? (char)(r->r[hv_twelve[4 + i / 8]] >> (i % 8 * 8)) : 0;
    if (g_secret.pass && g_secret.opened < rdtsc())
        return !(I.iters == g_new.iters && I.salt_len == g_new.n && KCrypto::Equal(I.salt, g_new.salt, 24) && KCrypto::Equal(I.digest, g_new.digest, 32));
    hv_password_take();
    return 0;
}
void hv_password_take() {
    I.iters = g_new.iters; I.salt_len = (uint8_t)g_new.n;
    for (uint32_t i = 0; i < 24; i++) I.salt[i] = g_new.salt[i];
    for (uint32_t i = 0; i < 32; i++) I.digest[i] = g_new.digest[i];
    g_secret.pass = true; g_secret.opened = 0; g_secret.wrong = 0; g_secret.wait = 0;
    keep();
}

void hv_keep_word(const HvLine& l) {
    for (uint32_t i = 0; i < 24; i++) g_secret.text[i] = I.word[i] = i < 23 ? l.t[i] : 0;
    g_secret.word = true; g_secret.lost = false;
    keep();
}
uint32_t hv_spares() { return g_secret.word ? g_secret.spares : 0; }
uint32_t hv_has() { return g_secret.word | g_secret.pass << 1 | g_secret.code << 2 | g_hv.keys << 3 | g_secret.have_key << 4 | g_secret.chip << 5; }
void hv_keep_spares(uint32_t bits) { g_secret.spares = bits & 15; keep(); }

// ---- the rescue code: sixteen signs of 32, 80 bits. no I, L, O or U: nobody misreads them
static const char g_signs[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
static void code_digest(const char* sixteen, uint8_t out[32]) { KCrypto::Pbkdf2Sha256((const uint8_t*)sixteen, 16, I.code_salt, 8, 200000, out, 32); }
void hv_new_code(char out[24]) {
    uint8_t r[16]; char s[16]; uint32_t n = 0;
    KCrypto::Random(r, 16); KCrypto::Random(I.code_salt, 8);
    for (uint32_t i = 0; i < 16; i++) { s[i] = g_signs[r[i] & 31]; if (i && !(i & 3)) out[n++] = ' '; out[n++] = s[i]; }
    out[n] = 0;
    code_digest(s, I.code);
    g_secret.code = true;
    keep();
    KCrypto::Wipe(r, 16); KCrypto::Wipe(s, 16);
}
bool hv_right_code(const HvLine& l) {
    char s[16]; uint32_t n = 0; uint8_t d[32];
    if (!g_secret.code || hv_wait_left()) return false;
    for (uint32_t i = 0; i < l.n; i++) {
        char c = l.t[i];
        if (c == ' ' || c == '-') continue;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        if (n == 16) { n++; break; }
        s[n++] = c;
    }
    bool ok = n == 16;
    if (ok) { code_digest(s, d); ok = KCrypto::Equal(d, I.code, 32); }
    KCrypto::Wipe(s, 16); KCrypto::Wipe(d, 32);
    return judge(ok);
}
