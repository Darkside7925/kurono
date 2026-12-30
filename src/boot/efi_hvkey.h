/* the key that closes the hypervisor's record (word, password check, rescue code;
    * src/hyper/hv_record.cpp). 32 random bytes that kurono never gets to see twice. the
    * loader asks the tpm for them once per start, hands them over in a tag and shuts the
    * door behind it.
    *
    * the tpm gives them out only while pcr 4 (this loader, measured by the firmware) and
    * pcr 11 (the kernel with the hypervisor in it) are what they were when the key was
    * made. right afterwards pcr 11 is extended once more, so a kurono hacked later can ask
    * the tpm all it likes and the tpm will not give the key out. an update of the kernel
    * changes pcr 11 and with it the key.
    *
    * without a tpm the key lies in a firmware variable, which exists only before
    * ExitBootServices. programs and other systems do not see it, but whoever owns the
    * kernel can still read the flash chip. the hypervisor says so on its tile. */

#define HVK_REC 192
struct hvk_tag { UINT32 type, size, have, zero; UINT8 key[32], rec[HVK_REC]; };

static const EFI_GUID hvk_vendor = { 0x9c1f7a52u, 0x3b0eu, 0x4d6au, { 0x9d,0x41,0x6b,0x75,0x72,0x6f,0x6e,0x6f } };
typedef EFI_STATUS (__attribute__((ms_abi)) *hvk_setvar)(CHAR16 *, const EFI_GUID *, UINT32, UINTN, void *);
typedef EFI_STATUS (__attribute__((ms_abi)) *hvk_getvar)(CHAR16 *, const EFI_GUID *, UINT32 *, UINTN *, void *);
struct hvk_tcg2 { void *cap, *log, *extend; EFI_STATUS (__attribute__((ms_abi)) *submit)(struct hvk_tcg2 *, UINT32, UINT8 *, UINT32, UINT8 *); };

static struct hvk_tcg2 *hvk_tpm;
static UINT8 hvk_in[1024], hvk_out[1024];
static UINT32 hvk_n;

static void hvk_wipe(void *p, UINTN n) { volatile UINT8 *b = p; while (n--) *b++ = 0; }
static void w8(UINT32 v) { if (hvk_n < sizeof(hvk_in)) hvk_in[hvk_n++] = (UINT8)v; }
static void w16(UINT32 v) { w8(v >> 8); w8(v); }
static void w32(UINT32 v) { w16(v >> 16); w16(v); }
static void wb(const UINT8 *p, UINTN n) { while (n--) w8(*p++); }
static UINT32 r16(const UINT8 *p) { return (UINT32)p[0] << 8 | p[1]; }
static UINT32 r32(const UINT8 *p) { return r16(p) << 16 | r16(p + 2); }

static void hvk_begin(UINT32 cc, int auth) { hvk_n = 0; w16(auth ? 0x8002 : 0x8001); w32(0); w32(cc); }
static void hvk_auth(UINT32 session) { w32(9); w32(session); w16(0); w8(0); w16(0); }
/* 1: done, the answer is in hvk_out, at least `least` bytes of it */
static int hvk_go(UINT32 least) {
    UINT32 n = hvk_n;
    if (!hvk_tpm || n >= sizeof(hvk_in)) return 0;
    hvk_in[2] = (UINT8)(n >> 24); hvk_in[3] = (UINT8)(n >> 16); hvk_in[4] = (UINT8)(n >> 8); hvk_in[5] = (UINT8)n;
    hvk_wipe(hvk_out, sizeof(hvk_out));
    if (EFI_ERROR(hvk_tpm->submit(hvk_tpm, n, hvk_in, sizeof(hvk_out), hvk_out))) return 0;
    return r32(hvk_out + 6) == 0 && r32(hvk_out + 2) >= least && r32(hvk_out + 2) <= sizeof(hvk_out);
}

static void hvk_flush(UINT32 h) { hvk_begin(0x165, 0); w32(h); hvk_go(10); }
static void hvk_pcrs(void) { w32(1); w16(0x000B); w8(3); w8(0x10); w8(0x08); w8(0); }    /* sha-256: 4 and 11 */
static int hvk_random(UINT8 *p, UINT32 n) {
    hvk_begin(0x17B, 0); w16(n);
    if (!hvk_go(12 + n) || r16(hvk_out + 10) < n) return 0;
    for (UINT32 i = 0; i < n; i++) p[i] = hvk_out[12 + i];
    return 1;
}
static int hvk_extend(const UINT8 digest[32]) {
    hvk_begin(0x182, 1); w32(11); hvk_auth(0x40000009); w32(1); w16(0x000B); wb(digest, 32);
    return hvk_go(10);
}
/* the storage key: the one most pcs have, or else one made from a seed. */
static UINT32 hvk_parent(void) {
    hvk_begin(0x173, 0); w32(0x81000001);
    if (hvk_go(12)) return 0x81000001;
    hvk_begin(0x131, 1); w32(0x40000001); hvk_auth(0x40000009);
    w16(4); w16(0); w16(0);
    w16(26); w16(0x0023); w16(0x000B); w32(0x00030472); w16(0); w16(6); w16(128); w16(0x0043); w16(0x0010); w16(3); w16(0x0010); w16(0); w16(0);
    w16(0); w32(0);
    return hvk_go(14) ? r32(hvk_out + 10) : 0;
}
static UINT32 hvk_session(int trial) {
    UINT8 nonce[16];
    UINT32 h;
    if (!hvk_random(nonce, 16)) return 0;
    hvk_begin(0x176, 0); w32(0x40000007); w32(0x40000007); w16(16); wb(nonce, 16); w16(0); w8(trial ? 3 : 1); w16(0x0010); w16(0x000B);
    if (!hvk_go(14)) return 0;
    h = r32(hvk_out + 10);
    hvk_begin(0x17F, 0); w32(h); w16(0); hvk_pcrs();
    if (hvk_go(10)) return h;
    hvk_flush(h);
    return 0;
}
/* blob: private | public, each with its length. 1: *key holds the 32 bytes */
static int hvk_open(const UINT8 *blob, UINTN len, UINT8 key[32]) {
    UINT32 p = hvk_parent(), item = 0, s = 0; int ok = 0;
    if (!p) return 0;
    hvk_begin(0x157, 1); w32(p); hvk_auth(0x40000009); wb(blob, len);
    if (hvk_go(14)) item = r32(hvk_out + 10);
    if (item && (s = hvk_session(0))) {
        hvk_begin(0x15E, 1); w32(item); hvk_auth(s);
        if (hvk_go(48) && r16(hvk_out + 14) == 32) { for (int i = 0; i < 32; i++) key[i] = hvk_out[16 + i]; ok = 1; }
        else hvk_flush(s);                          /* a session that was used is gone by itself */
    }
    if (item) hvk_flush(item);
    if (p != 0x81000001) hvk_flush(p);
    return ok;
}
static UINTN hvk_close(const UINT8 key[32], UINT8 *blob, UINTN most) {
    UINT8 policy[32]; UINT32 p, s; UINTN n = 0;
    if (!(s = hvk_session(1))) return 0;
    hvk_begin(0x189, 0); w32(s);
    int ok = hvk_go(44) && r16(hvk_out + 10) == 32;
    for (int i = 0; ok && i < 32; i++) policy[i] = hvk_out[12 + i];
    hvk_flush(s);
    if (!ok || !(p = hvk_parent())) return 0;
    hvk_begin(0x153, 1); w32(p); hvk_auth(0x40000009);
    w16(36); w16(0); w16(32); wb(key, 32);
    w16(46); w16(0x0008); w16(0x000B); w32(0x00000412); w16(32); wb(policy, 32); w16(0x0010); w16(0);
    w16(0); w32(0);
    if (hvk_go(18)) {
        UINT32 a = r16(hvk_out + 14) + 2, b = a < 700 ? r16(hvk_out + 14 + a) + 2 : 0;
        if (b && a + b <= most && 14 + a + b < sizeof(hvk_out)) { for (n = 0; n < a + b; n++) blob[n] = hvk_out[14 + n]; }
    }
    if (p != 0x81000001) hvk_flush(p);
    return n;
}

/* the loader is built without optimisation: 0.5 s for the kernel, 0.2 with */
/* no vector instructions: they want an aligned stack, and there is none here */
__attribute__((optimize("O2", "no-tree-loop-distribute-patterns"), target("general-regs-only")))
static void hvk_sha256(const UINT8 *d, UINTN len, UINT8 out[32]) {
    static const UINT32 k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
    UINT32 h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    UINT8 end[128]; UINTN whole = len & ~(UINTN)63, rest = len - whole, tail = rest < 56 ? 64 : 128;
    for (UINTN i = 0; i < 128; i++) end[i] = i < rest ? d[whole + i] : i == rest ? 0x80 : 0;
    for (int i = 0; i < 8; i++) end[tail - 1 - i] = (UINT8)(((UINT64)len * 8) >> (i * 8));
    #define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))
    for (UINTN at = 0; at < whole + tail; at += 64) {
        const UINT8 *b = at < whole ? d + at : end + (at - whole);
        UINT32 w[64], v[8];
        for (int i = 0; i < 16; i++) w[i] = r32(b + i * 4);
        for (int i = 16; i < 64; i++) w[i] = w[i - 16] + w[i - 7] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ w[i - 15] >> 3) + (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10);
        for (int i = 0; i < 8; i++) v[i] = h[i];
        for (int i = 0; i < 64; i++) {
            UINT32 t1 = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
            UINT32 t2 = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
            for (int j = 7; j; j--) v[j] = v[j - 1];
            v[4] += t1; v[0] = t1 + t2;
        }
        for (int i = 0; i < 8; i++) h[i] += v[i];
    }
    #undef ROR
    for (int i = 0; i < 32; i++) out[i] = (UINT8)(h[i / 4] >> (24 - i % 4 * 8));
}

static int hvk_read_record(UINT8 rec[HVK_REC]) {
    EFI_HANDLE *hs = NULL; UINTN count = 0; int ok = 0;
    if (EFI_ERROR(uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol, &FileSystemProtocol, NULL, &count, &hs)) || !hs) return 0;
    for (UINTN i = 0; i < count && !ok; i++) {
        EFI_FILE_IO_INTERFACE *fs = NULL; EFI_FILE_HANDLE root = NULL, f = NULL; UINTN n = HVK_REC;
        if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3, hs[i], &FileSystemProtocol, (void **)&fs)) || !fs) continue;
        if (EFI_ERROR(uefi_call_wrapper(fs->OpenVolume, 2, fs, &root)) || !root) continue;
        if (!EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, L"HYPER.REC", EFI_FILE_MODE_READ, 0)) && f) {
            ok = !EFI_ERROR(uefi_call_wrapper(f->Read, 3, f, &n, rec)) && n == HVK_REC;
            uefi_call_wrapper(f->Close, 1, f);
        }
        uefi_call_wrapper(root->Close, 1, root);
    }
    uefi_call_wrapper(BS->FreePool, 1, hs);
    return ok;
}

/* fills the tag. on = kurono.hyper=1. without it the door is only shut, when there is one. */
static void hvk_take(int on, const UINT8 *kernel, UINTN len, struct hvk_tag *t) {
    static const EFI_GUID tcg2 = { 0x607f766cu, 0x7455u, 0x42beu, { 0x93,0x0b,0xe4,0xd7,0x6d,0xb2,0x72,0x0f } };
    static const UINT8 shut[] = "kurono: the key is out, no second time";
    static CHAR16 n_seal[] = L"KuronoHvSeal", n_key[] = L"KuronoHvKey";
    hvk_getvar getv = (hvk_getvar)ST->RuntimeServices->GetVariable;
    hvk_setvar setv = (hvk_setvar)ST->RuntimeServices->SetVariable;
    UINT8 blob[512], d[32]; UINTN n = sizeof(blob);
    hvk_wipe(t, sizeof(*t));
    t->type = 0x4B48; t->size = sizeof(*t);
    if (EFI_ERROR(uefi_call_wrapper(BS->LocateProtocol, 3, (EFI_GUID *)&tcg2, NULL, (void **)&hvk_tpm))) hvk_tpm = NULL;
    int sealed = !EFI_ERROR(getv(n_seal, &hvk_vendor, NULL, &n, blob));
    if (!on && !sealed) return;
    hvk_sha256(shut, sizeof(shut), d);
    if (!on) { hvk_extend(d); return; }
    int stuck = 0;
    if (hvk_tpm) {
        UINT8 k[32];
        hvk_sha256(kernel, len, k);
        if (hvk_extend(k)) {
            if (sealed && hvk_open(blob, n, t->key)) t->have = 5;
            else if (hvk_random(t->key, 32) && (n = hvk_close(t->key, blob, sizeof(blob))) && !EFI_ERROR(setv(n_seal, &hvk_vendor, 3, n, blob))) {
                t->have = 5;
                Print(sealed ? L"hypervisor: the tpm gives the old key to another start only, a new one is made\r\n" : L"hypervisor: a key is made and sealed in the tpm\r\n");
            }
        }
        if (!t->have) Print(L"hypervisor: the tpm does not take part, code 0x%x\r\n", r32(hvk_out + 6));
        if (!hvk_extend(d)) { hvk_wipe(t->key, 32); t->have = 0; stuck = 1; Print(L"hypervisor: the tpm's door does not shut, no key\r\n"); }
        /* what the firmware still has of the last answers is written over */
        UINT8 r[32]; hvk_random(r, 32); hvk_random(r, 32);
    }
    if (!t->have && !stuck) {
        n = 32;
        if (EFI_ERROR(getv(n_key, &hvk_vendor, NULL, &n, t->key)) || n != 32) {
            UINT64 v; UINT8 got = 0;
            UINT32 a = 1, b, c, x;
            __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(x));
            for (int i = 0; (c >> 30 & 1) && i < 4; i++) { for (int q = 0; q < 10 && !got; q++) __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(got)); if (!got) break; for (int j = 0; j < 8; j++) t->key[i * 8 + j] = (UINT8)(v >> (j * 8)); if (i < 3) got = 0; }
            if (got && !EFI_ERROR(setv(n_key, &hvk_vendor, 3, 32, t->key))) { t->have = 1; Print(L"hypervisor: no tpm that takes part, the key lies in the firmware\r\n"); }
            else hvk_wipe(t->key, 32);
        } else t->have = 1;
    }
    if (t->have && hvk_read_record(t->rec)) t->have |= 2;
    hvk_wipe(hvk_in, sizeof(hvk_in)); hvk_wipe(hvk_out, sizeof(hvk_out)); hvk_wipe(blob, sizeof(blob));
}
