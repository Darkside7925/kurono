#include "hv.h"
#include "ask.h"
// the old keyboard controller belongs to the hypervisor. every access of kurono's to its two
// ports ends here: a byte is looked at first and handed on in its order, so Ctrl+Alt+Del is
// seen before kurono sees it and nothing typed after it ever gets there. what could switch
// the keyboard off, change its codes or make up a key is answered but not carried out.

#define K_DEL 0x53u
#define OBF   1u        // a byte waits
#define IBF   2u        // it still works on the last command
#define AUX   0x20u     // the waiting byte is the mouse's

static struct {
    volatile uint32_t lock;
    uint8_t  cfg, last, next;           // its settings as kurono sees them; the last byte read; what the next data byte is for
    bool     e0, caps, asking;
    uint8_t  q[64], aux[64]; uint32_t in, out;          // on the way to kurono
    uint16_t a[32]; uint32_t ain, aout;                 // on the way to a question
    uint32_t down[8], seen[8], mute[8];                 // held now; held as kurono knows it; its release is not kurono's
    uint32_t reads, reads_then; bool sat;
} K;

static bool bit(const uint32_t* m, uint32_t n) { return m[n >> 5] >> (n & 31) & 1; }
static void put(uint32_t* m, uint32_t n, bool on) { if (on) m[n >> 5] |= 1u << (n & 31); else m[n >> 5] &= ~(1u << (n & 31)); }

static void give(uint8_t v, bool aux = false) {
    if (K.in - K.out >= 64) return;
    K.q[K.in % 64] = v; K.aux[K.in % 64] = aux; K.in++;
}
static bool idle() {
    const uint64_t t = rdtsc();
    while (inb(0x64) & IBF) if (rdtsc() - t > 60000000ull) return false;
    return true;
}
static void command(uint8_t v) { if (idle()) outb(0x64, v); }
static void data(uint8_t v) { if (idle()) outb(0x60, v); }

static void key(uint8_t b) {
    if (b == 0xE0) { K.e0 = true; return; }
    // answers of the keyboard, not keys
    if (b == 0xFA || b == 0xFE || b == 0xE1 || b == 0 || b == 0xFF) { K.e0 = false; if (!K.asking) give(b); return; }
    const uint32_t n = (b & 0x7Fu) | (K.e0 ? 0x80u : 0u); const bool ext = K.e0, up = b & 0x80;
    K.e0 = false;
    if (up) {
        put(K.down, n, false);
        if (bit(K.mute, n)) { put(K.mute, n, false); return; }
        if (!bit(K.seen, n) && K.asking) return;
        put(K.seen, n, false);          // also in a question: kurono must not think it is held for ever
    } else {
        const bool again = bit(K.down, n);
        put(K.down, n, true);
        if (n == 0x3A && !again) K.caps = !K.caps;
        const bool ctrl = bit(K.down, 0x1D) || bit(K.down, 0x9D), alt = bit(K.down, 0x38) || bit(K.down, 0xB8);
        const bool three = (n & 0x7F) == K_DEL && ctrl && alt;
        if (three || K.asking) put(K.mute, n, true);
        if (three && !again && !K.asking) g_hv.attention = 1;
        if (K.asking && (!again || n == 0x0E) && K.ain - K.aout < 32) K.a[K.ain++ % 32] = (uint16_t)(three ? HV_K_THREE : n);
        if (bit(K.mute, n)) return;
        put(K.seen, n, true);
    }
    if (ext) give(0xE0);
    give(b);
}

// one byte of the real controller
static bool pull() {
    const uint8_t s = inb(0x64);
    if (!(s & OBF) || s == 0xFF) return false;
    const uint8_t b = inb(0x60);
    if (!(s & AUX)) key(b); else if (!K.asking) give(b, true);
    return true;
}
static void fill() { for (uint32_t i = 0; i < 4 && K.in == K.out && !g_hv.attention && pull(); i++) {} }

struct Hold {
    Hold() { while (__atomic_exchange_n(&K.lock, 1u, __ATOMIC_ACQUIRE)) asm volatile("pause"); }
    ~Hold() { __atomic_store_n(&K.lock, 0u, __ATOMIC_RELEASE); }
};

// is there a keyboard on it, and does it send what is expected here
bool hv_keys_on() {
    if (inb(0x64) == 0xFF) return false;
    command(0xAD); command(0xA7);
    for (uint32_t i = 0; i < 64 && (inb(0x64) & OBF); i++) (void)inb(0x60);
    auto answer = [](uint32_t ms) { const uint64_t t = rdtsc(); while (!(inb(0x64) & OBF)) if (rdtsc() - t > ms * 3000000ull) return 0x100u; return (uint32_t)inb(0x60); };
    command(0x20);
    const uint32_t c = answer(50);
    if (c > 0xFF) return false;
    K.cfg = (uint8_t)((c & ~0x10u) | 0x40);             // keyboard on, codes translated to the old set
    command(0x60); data(K.cfg);
    command(0xAE);
    data(0xEE);                                          // echo
    bool there = false;
    for (uint32_t i = 0; i < 4 && !there; i++) { const uint32_t v = answer(60); if (v > 0xFF) break; there = v == 0xEE; }
    if (there) { data(0xF4); (void)answer(60); }
    if (!(c & 0x20)) command(0xA8);
    return there;
}

// all ones: no such port here
static uint32_t read(uint16_t port) {
    fill();
    if (port == 0x64) return (inb(0x64) & ~(uint32_t)(OBF | AUX)) | (K.in == K.out ? 0u : K.aux[K.out % 64] ? OBF | AUX : OBF);
    K.reads++;
    if (K.in != K.out) K.last = K.q[K.out++ % 64];
    return K.last;
}
static void write(uint16_t port, uint8_t v) {
    if (port == 0x64) {
        K.next = 0;
        switch (v) {
            case 0x20: give(K.cfg); break;
            case 0x60: case 0xD4: K.next = v; break;
            case 0xD1: case 0xD2: case 0xD3: K.next = 1; break;     // makes up keys, or works its other pins
            case 0xA7: K.cfg |= 0x20; command(v); break;
            case 0xA8: K.cfg &= (uint8_t)~0x20; command(v); break;
            case 0xAD: K.cfg |= 0x10; break;
            case 0xAE: K.cfg &= (uint8_t)~0x10; break;
            case 0xAA: give(0x55); break;
            case 0xA9: case 0xAB: give(0); break;
            case 0xD0: give(0xCF); break;
            case 0xFE: command(v); break;                           // the reset line: a restart is kurono's to ask for
            default: break;
        }
        return;
    }
    const uint8_t what = K.next;
    K.next = 0;
    switch (what) {
        case 0x60: K.cfg = v; command(0x60); data((uint8_t)((v & 0x27) | 0x40)); return;
        case 0xD4: command(0xD4); data(v); return;
        case 0xED: data(v & 7); return;                             // the lamps
        case 1: return;
        case 2: give(0xFA); return;
        default: break;
    }
    switch (v) {
        case 0xED: K.next = v; data(v); break;
        case 0xF0: case 0xF3: K.next = 2; give(0xFA); break;
        case 0xEE: give(0xEE); break;
        case 0xF2: give(0xFA); give(0xAB); give(0x41); break;
        case 0xFF: give(0xFA); give(0xAA); break;
        default: give(0xFA); break;
    }
}

// a watched pm1 control port: reads pass through, writes only when they ask for off.
bool hv_pm1(bool wr, uint16_t port, uint32_t size, uint64_t* v) {
    bool hit = false;
    for (uint32_t i = 0; i < g_hv.npm1; i++) if (port < (uint32_t)g_hv.pm1_port[i] + 4 && (uint32_t)port + size > g_hv.pm1_port[i]) hit = true;
    if (!hit) return false;
    HvCpu* c = this_cpu();
    if (!wr) {
        uint64_t x = 0;
        if (size == 1) { uint8_t b; asm volatile("inb %1,%0" : "=a"(b) : "Nd"(port)); x = b; }
        else if (size == 2) { uint16_t w; asm volatile("inw %1,%0" : "=a"(w) : "Nd"(port)); x = w; }
        else { uint32_t l; asm volatile("inl %1,%0" : "=a"(l) : "Nd"(port)); x = l; }
        *v = x;
        return true;
    }
    const uint64_t val = *v;
    bool allowed = false;
    for (uint32_t i = 0; i < g_hv.npm1; i++) if (port == g_hv.pm1_port[i]) {
        const uint16_t w = (uint16_t)val;
        allowed = !(w & 0x2000u) || ((w & 0x3C00u) == (uint16_t)(((uint32_t)g_hv.pm1_off[i] << 10) | 0x2000u));
    }
    if (size < 2 || size > 4) allowed = false;       // byte writes can set the high byte of the control word
    if (allowed) {
        if (size == 2) { const uint16_t w = (uint16_t)val; asm volatile("outw %0,%1" :: "a"(w), "Nd"(port)); }
        else { const uint32_t l = (uint32_t)val; asm volatile("outl %0,%1" :: "a"(l), "Nd"(port)); }
    } else {
        if (++c->refused <= 20) hv_say("refused: a pm1 write that is not off", port, val);
    }
    return true;
}

// kurono touched 0x60 or 0x64
void hv_port(HvRegs* r) {
    const uint64_t q = vmread(F_QUAL);
    const uint32_t size = (q & 7) + 1, port = (uint32_t)(q >> 16) & 0xFFFF;
    if (q & 0x10) { hv_bad_guest(); return; }                       // string forms: nobody here uses them
    if (hv_pm1(!(q & 8), (uint16_t)port, size, &r->r[RAX])) { hv_advance(); return; }
    const uint64_t mask = size == 1 ? 0xFF : size == 2 ? 0xFFFF : 0xFFFFFFFF;
    {
        Hold h;
        if (!(q & 8)) { if (size == 1) write((uint16_t)port, (uint8_t)r->r[RAX]); }
        else {
            const uint64_t v = size == 1 ? read((uint16_t)port) : mask;
            r->r[RAX] = size == 4 ? v : (r->r[RAX] & ~mask) | v;
        }
    }
    hv_advance();
}

// about once a second: bytes that lie there although nobody fetches them
void hv_keys_tick() {
    if (!g_hv.keys || __atomic_exchange_n(&K.lock, 1u, __ATOMIC_ACQUIRE)) return;
    const bool waits = (inb(0x64) & OBF) != 0, same = K.reads == K.reads_then;
    if (waits && K.sat && same) for (uint32_t i = 0; i < 32 && !g_hv.attention && pull(); i++) {}
    K.sat = waits; K.reads_then = K.reads;
    __atomic_store_n(&K.lock, 0u, __ATOMIC_RELEASE);
}

void hv_keys_fresh() { K.lock = 0; K.in = K.out = 0; K.next = 0; K.asking = false; for (uint32_t& m : K.seen) m = 0; for (uint32_t& m : K.mute) m = 0; }
// a question begins or ends. everybody else is parked.
void hv_keys_ask(bool on) {
    if (on) { command(0xA7); K.asking = true; K.ain = K.aout = 0; return; }
    for (uint32_t i = 0; i < 32; i++) *(volatile uint16_t*)&K.a[i] = 0;
    K.asking = false;
    if (!(K.cfg & 0x20)) command(0xA8);
}
uint32_t hv_key() {
    while (K.ain == K.aout) if (!pull()) return 0;
    return K.a[K.aout++ % 32];
}
bool hv_key_held(uint32_t n) { return bit(K.down, n); }
bool hv_caps() { return K.caps; }
