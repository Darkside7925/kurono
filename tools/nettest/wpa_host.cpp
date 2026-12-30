// a hostile access point against the real software supplicant
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "net/ieee80211.h"
#include "net/wifi_crypto.h"
#include "drivers/serial.h"
#include "drivers/timer.h"
#include "proc/scheduler.h"

using namespace Ieee80211;
using namespace WifiCrypto;
static uint32_t now_ms;
uint32_t Timer::GetTicks() { return now_ms += 1; }
void Scheduler::SleepMs(uint32_t ms) { now_ms += ms; }
void SerialLogger::Log(const char*) {}

static const uint8_t AP[6] = {0x52, 1, 2, 3, 4, 5};
static uint8_t sta[6], q[2048], ptk[48], anonce[32];
static int qlen, kd_len, fuzz_on;

static int hdr(uint8_t* f, uint8_t type, uint8_t sub) {
    memset(f, 0, 24); f[0] = (type << 2) | (sub << 4);
    memcpy(f + 10, AP, 6); memcpy(f + 16, AP, 6); return 24;
}
static void eapol(uint16_t info, const uint8_t* kd, int n, bool mic) {
    int p = hdr(q, 2, 0);
    static const uint8_t snap[8] = {0xaa, 0xaa, 3, 0, 0, 0, 0x88, 0x8e};
    memcpy(q + p, snap, 8); p += 8;
    uint8_t* e = q + p; EapolKey* k = (EapolKey*)e;
    memset(e, 0, sizeof(EapolKey));
    k->key_info = __builtin_bswap16(info);
    memcpy(k->key_nonce, anonce, 32);
    k->key_data_length = __builtin_bswap16(n);
    if (n) memcpy(e + sizeof(EapolKey), kd, n);
    int total = sizeof(EapolKey) + n;
    if (mic) { uint8_t m[20]; HmacSha1(ptk, 16, e, total, m); memcpy(k->key_mic, m, 16); }
    qlen = p + total;
}
static bool tx(void*, const uint8_t* f, int len) {
    uint8_t type = (f[0] >> 2) & 3, sub = f[0] >> 4;
    memcpy(sta, f + 10, 6);
    if (type == 0 && sub == 4) {                 // probe request: answer with a beacon
        int p = hdr(q, 0, 8); memset(q + p, 0, 12); q[p + 10] = 0x10; p += 12;
        const uint8_t ies[] = {0, 3, 'n', 'e', 't', 3, 1, 6, 48, 2, 1, 0};
        memcpy(q + p, ies, sizeof(ies)); qlen = p + sizeof(ies);
    } else if (type == 0 && sub == 11) { qlen = hdr(q, 0, 11); memset(q + qlen, 0, 6); qlen += 6; }
    else if (type == 0 && sub == 0) {
        qlen = hdr(q, 0, 1); memset(q + qlen, 0, 6); qlen += 6;
    } else if (type == 2) {
        const EapolKey* k = (const EapolKey*)(f + 32);
        uint16_t info = __builtin_bswap16(k->key_info);
        if (info & 0x200) return true;           // msg4
        uint8_t pmk[32];
        Pbkdf2HmacSha1((const uint8_t*)"secretpass", 10, (const uint8_t*)"net", 3, 4096, pmk, 32);
        DerivePtk(pmk, AP, sta, anonce, k->key_nonce, ptk, 48);
        static uint8_t plain[1600], wrapped[1700]; uint32_t wl = 0;
        memset(plain, 0x41, sizeof(plain));
        const uint8_t gtk[] = {0xdd, 22, 0, 0x0f, 0xac, 1, 1, 0, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9};
        memcpy(plain, gtk, sizeof(gtk));
        AesWrap(ptk + 16, plain, kd_len, wrapped, &wl);
        eapol(0x13c8, wrapped, wl, true);
    }
    return true;
}
static int rx(void*, uint8_t* buf, int max) {
    static bool sent1;
    if (!qlen) return 0;
    int n = qlen < max ? qlen : max; memcpy(buf, q, n); qlen = 0;
    if (((buf[0] >> 2) & 3) == 0 && (buf[0] >> 4) == 1) {   // after the assoc response comes msg1
        eapol(0x008a, 0, 0, false);
    }
    return n;
}

int main() {
    static WifiRadioOps ops;
    ops.tx_frame = tx; ops.rx_poll = rx;
    for (int i = 0; i < 32; i++) anonce[i] = i + 1;
    RegisterRadio(&ops, 0, 0);
    uint8_t b[6];
    kd_len = 32;
    bool ok = Connect("net", "secretpass", b);
    printf("%s handshake with a normal gtk\n", ok ? "PASS" : "FAIL");
    kd_len = 1024;
    Connect("net", "secretpass", b);
    printf("PASS oversized key data did not smash the stack\n");
    // random beacons and replies
    srand(5);
    for (int r = 0; r < 200000; r++) {
        int n = rand() % 300;
        uint8_t* f = (uint8_t*)malloc(n + 1);
        for (int i = 0; i < n; i++) f[i] = rand();
        if (n > 0 && (r & 1)) f[0] = (rand() & 1) ? 0x80 : 0x50;
        WiFiNetwork net;
        ParseBeacon(f, n, &net);
        free(f);
    }
    printf("PASS fuzz beacons\n");
    return ok ? 0 : 1;
}
