// host check: the supplicant answers an ap whatever 802.1x version it speaks
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wpa_psk.h"
#include "wpa_psk_crypto.h"

int wpa_crypto_pbkdf2_sha1(const u8 *a, unsigned al, const u8 *b, unsigned bl, unsigned it, u8 *o, unsigned n) { memset(o, 1, n); return 0; }
int wpa_crypto_hmac_sha1(const u8 *k, unsigned kl, const u8 *d, unsigned dl, u8 o[20]) { memset(o, 2, 20); return 0; }
int wpa_crypto_hmac_sha256(const u8 *k, unsigned kl, const u8 *d, unsigned dl, u8 o[32]) { memset(o, 3, 32); return 0; }
int wpa_crypto_cmac_aes(const u8 *k, unsigned kl, const u8 *d, unsigned dl, u8 o[16]) { memset(o, 4, 16); return 0; }
int wpa_crypto_aes_unwrap(const u8 k[16], const u8 *in, unsigned n, u8 *o) { memcpy(o, in + 8, n - 8); return (int)n - 8; }
int wpa_crypto_aes_wrap(const u8 k[16], const u8 *in, unsigned n, u8 *o) { memset(o, 0, 8); memcpy(o + 8, in, n); return 0; }
void wpa_crypto_random_bytes(void *b, unsigned n) { memset(b, 5, n); }

static int sent;
static int tx(void *p, const u8 *f, unsigned len) { sent++; return 0; }
static void done(void *p, enum wpa_psk_status s) {}
static u8 gk[32]; static unsigned gl, gid, pairs;
static int key(void *p, enum wpa_psk_key_type t, unsigned i, const u8 *k, unsigned kl, const u8 *r, unsigned rl, u8 x) { if (t == WPA_PSK_KEY_GROUP) { gl = kl; gid = i; memcpy(gk, k, kl); } else if (t == WPA_PSK_KEY_PAIRWISE) pairs += kl == 16; return 0; }

// a router in wpa/wpa2 mixed mode: the group key is tkip (group = 2, 32 bytes), ours stays
// ccmp. want 0 = the router must be refused. gtk_n = the key length it hands out.
static int mixed(int group, int pair, int gtk_n, int want) {
    u8 rsn[] = {48, 20, 1, 0, 0, 15, 172, (u8)group, 1, 0, 0, 15, 172, (u8)pair, 1, 0, 0, 15, 172, 2, 0, 0};
    struct wpa_psk_ops ops = { tx, key, done, 0 };
    struct wpa_psk_cfg cfg = { (const u8 *)"net", 3, "secretpass", 10, {2}, {4}, rsn, sizeof(rsn) };
    static struct wpa_psk_ctx ctx;
    int can = wpa_psk_can_join(rsn, sizeof(rsn)), rc = wpa_psk_init(&ctx, &cfg, &ops);
    if (!!can != (rc == 0)) return printf("BAD can_join and init differ %d %d\n", can, rc), 1;
    if (rc) return want ? (printf("BAD group %d refused\n", group), 1) : 0;
    if (!want && gtk_n == (group == 2 ? 32 : 16)) return printf("BAD group %d pair %d taken\n", group, pair), 1;
    if (ctx.assoc_ie[7] != group || ctx.assoc_ie[13] != 4 || ctx.group_tkip != (group == 2)) return printf("BAD our element\n"), 1;
    u8 f[400] = {0};
    f[0] = 2; f[1] = 3; f[3] = 95; f[4] = 2; f[6] = 0x8a; f[8] = 16; f[16] = 1; memset(f + 17, 9, 32);
    rc = wpa_psk_rx_eapol(&ctx, f, 99);
    if (rc) return printf("BAD 1/4 rc %d\n", rc), 1;
    u8 kd[200]; int n = 0; memset(kd, 7, 8); n = 8;             // the wrap's own 8 bytes
    memcpy(kd + n, rsn, sizeof(rsn)); n += sizeof(rsn);
    kd[n++] = 0xdd; kd[n++] = 6 + gtk_n; kd[n++] = 0; kd[n++] = 15; kd[n++] = 172; kd[n++] = 1; kd[n++] = 1; kd[n++] = 0;
    for (int i = 0; i < gtk_n; i++) kd[n++] = 100 + i;
    if (n % 8) { kd[n++] = 0xdd; while (n % 8) kd[n++] = 0; }
    f[5] = 0x13; f[6] = 0xca; f[16] = 2; f[3] = 95 + n; f[97] = 0; f[98] = n; memcpy(f + 99, kd, n); memset(f + 81, 2, 16);
    gl = 0; pairs = 0; rc = wpa_psk_rx_eapol(&ctx, f, 99 + n);
    if (!want) return rc && !gl ? 0 : (printf("BAD a wrong key length was taken\n"), 1);
    if (rc || pairs != 1 || gl != (unsigned)gtk_n || gid != 1) return printf("BAD 3/4 rc %d pair %u gtk %u id %u\n", rc, pairs, gl, gid), 1;
    for (int i = 0; i < gtk_n; i++) {
        int from = gtk_n == 32 && i >= 16 ? (i < 24 ? i + 8 : i - 8) : i;   // the two michael keys swapped
        if (gk[i] != 100 + from) return printf("BAD key byte %d\n", i), 1;
    }
    return 0;
}


int main(void) {
    static const u8 rsn[] = {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 2, 0, 0};
    struct wpa_psk_ops ops = { tx, key, done, 0 };
    struct wpa_psk_cfg cfg = { (const u8 *)"net", 3, "secretpass", 10, {2}, {4}, rsn, sizeof(rsn) };
    static struct wpa_psk_ctx ctx;
    int fails = 0;
    fails += mixed(4, 4, 16, 1);   // plain wpa2
    fails += mixed(2, 4, 32, 1);   // mixed mode, tkip broadcasts
    fails += mixed(2, 4, 16, 0);   // a tkip router with a short key
    fails += mixed(4, 4, 32, 0);   // a ccmp router with a long one
    fails += mixed(2, 2, 32, 0);   // tkip only: refused
    fails += mixed(1, 4, 16, 0);   // wep broadcasts: refused
    printf("mixed mode: %s\n", fails ? "FAILED" : "6 of 6 ok");
    for (int v = 1; v <= 3; v++) {
        u8 f[99] = {0};
        f[0] = v; f[1] = 3; f[3] = 95; f[4] = 2;
        f[5] = 0; f[6] = 0x8a;             // version 2, pairwise, ack
        f[16] = 1;                          // replay counter
        if (wpa_psk_init(&ctx, &cfg, &ops)) return 2;
        sent = 0;
        int rc = wpa_psk_rx_eapol(&ctx, f, sizeof(f));
        printf("%s 802.1x version %d: message 1 answered\n", sent ? "PASS" : "FAIL", v);
        fails += !sent;
    }
    wpa_psk_init(&ctx, &cfg, &ops);
    srand(9);
    for (int r = 0; r < 200000; r++) {
        int n = rand() % 400;
        u8 *f = malloc(n + 1);
        for (int i = 0; i < n; i++) f[i] = rand();
        if (n > 99 && (r & 3)) { f[0] = 2; f[1] = 3; f[4] = 2; f[2] = 0; f[3] = rand() % (n - 3); f[97] = 0; f[5] = r & 1 ? 0x13 : 0; f[6] = (r & 4) ? 0xca : (r & 8) ? 0x8a : 0x82; }
        wpa_psk_rx_eapol(&ctx, f, n);
        free(f);
    }
    printf("PASS fuzz\n");
    return fails != 0;
}
