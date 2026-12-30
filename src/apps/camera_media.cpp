// camera_media.cpp: see camera_media.h
#include "camera_media.h"
#include "../media/kvid.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace CamMedia {

void Free(Buf& b) { free(b.p); b.p = nullptr; b.n = b.cap = 0; b.failed = false; }

static bool reserve(Buf& b, size_t extra) {
    if (b.failed) return false;
    if (b.n + extra <= b.cap) return true;
    size_t cap = b.cap ? b.cap : 65536;
    while (cap < b.n + extra) cap *= 2;
    uint8_t* p = (uint8_t*)realloc(b.p, cap);
    if (!p) { b.failed = true; return false; }
    b.p = p; b.cap = cap;
    return true;
}
static void put(Buf& b, const void* p, size_t n) { if (reserve(b, n)) { memcpy(b.p + b.n, p, n); b.n += n; } }
static void put1(Buf& b, int v) { if (reserve(b, 1)) b.p[b.n++] = (uint8_t)v; }
static void put2(Buf& b, int v) { put1(b, v >> 8); put1(b, v & 255); }

static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

static inline uint32_t yuv_px(int y, int u, int v) {
    int c = 298 * (y - 16) + 128, d = u - 128, e = v - 128;
    int r = clamp8((c + 409 * e) >> 8);
    int g = clamp8((c - 100 * d - 208 * e) >> 8);
    int b = clamp8((c + 516 * d) >> 8);
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

void YuyvToArgb(const uint8_t* src, int stride, int w, int h, uint32_t* dst) {
    for (int y = 0; y < h; y++) {
        const uint8_t* s = src + (size_t)y * stride;
        uint32_t* d = dst + (size_t)y * w;
        for (int x = 0; x + 1 < w; x += 2, s += 4) {
            d[x] = yuv_px(s[0], s[1], s[3]);
            d[x + 1] = yuv_px(s[2], s[1], s[3]);
        }
        if (w & 1) d[w - 1] = w > 1 ? d[w - 2] : 0xFF000000u;
    }
}

// the standard tables of itu t.81 annex k
static const uint8_t kZig[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };
static const uint8_t kQLum[64] = {
    16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99 };
static const uint8_t kQChr[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99 };
static const uint8_t kBitsDcL[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t kBitsDcC[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static const uint8_t kValDc[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t kBitsAcL[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d };
static const uint8_t kValAcL[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08,
    0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
    0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
    0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa };
static const uint8_t kBitsAcC[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 };
static const uint8_t kValAcC[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91,
    0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
    0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
    0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa };

static void put_dht(Buf& b) {
    static const struct { uint8_t id; const uint8_t* bits; const uint8_t* val; int n; } t[4] = {
        { 0x00, kBitsDcL, kValDc, 12 }, { 0x10, kBitsAcL, kValAcL, 162 },
        { 0x01, kBitsDcC, kValDc, 12 }, { 0x11, kBitsAcC, kValAcC, 162 } };
    int len = 2;
    for (int i = 0; i < 4; i++) len += 17 + t[i].n;
    put2(b, 0xFFC4); put2(b, len);
    for (int i = 0; i < 4; i++) { put1(b, t[i].id); put(b, t[i].bits, 16); put(b, t[i].val, (size_t)t[i].n); }
}

bool MjpegToJpeg(const uint8_t* src, size_t n, Buf& out) {
    out.n = 0; out.failed = false;
    if (n < 4 || src[0] != 0xFF || src[1] != 0xD8) return false;
    size_t i = 2;
    bool have_dht = false;
    while (i + 4 <= n) {
        if (src[i] != 0xFF) return false;
        int m = src[i + 1];
        if (m == 0xFF) { i++; continue; }
        if (m == 0xDA) {                        // start of scan: the tables go before it
            put(out, src, i);
            if (!have_dht) put_dht(out);
            put(out, src + i, n - i);
            return !out.failed;
        }
        if (m == 0xC4) have_dht = true;
        size_t len = ((size_t)src[i + 2] << 8) | src[i + 3];
        if (len < 2 || i + 2 + len > n) return false;
        i += 2 + len;
    }
    return false;
}

struct Huff { uint16_t code[256]; uint8_t size[256]; };
static void make_huff(Huff& h, const uint8_t* bits, const uint8_t* val) {
    memset(&h, 0, sizeof(h));
    int code = 0, k = 0;
    for (int len = 1; len <= 16; len++) {
        for (int i = 0; i < bits[len - 1]; i++) { h.code[val[k]] = (uint16_t)code++; h.size[val[k]] = (uint8_t)len; k++; }
        code <<= 1;
    }
}

struct Bits { Buf* b; uint32_t acc; int n; };
static inline void emit(Bits& w, uint32_t code, int size) {
    w.acc = (w.acc << size) | (code & ((1u << size) - 1));
    w.n += size;
    while (w.n >= 8) {
        int c = (int)((w.acc >> (w.n - 8)) & 255);
        put1(*w.b, c);
        if (c == 0xFF) put1(*w.b, 0);
        w.n -= 8;
    }
}

// aan float forward dct, as in libjpeg's jfdctflt. the scale factors are in the quant table
static void fdct(float* d) {
    for (int pass = 0; pass < 2; pass++) {
        int step = pass ? 8 : 1, line = pass ? 1 : 8;
        for (int i = 0; i < 8; i++) {
            float* p = d + i * line;
            float t0 = p[0] + p[7 * step], t7 = p[0] - p[7 * step], t1 = p[step] + p[6 * step], t6 = p[step] - p[6 * step];
            float t2 = p[2 * step] + p[5 * step], t5 = p[2 * step] - p[5 * step], t3 = p[3 * step] + p[4 * step], t4 = p[3 * step] - p[4 * step];
            float a = t0 + t3, b = t0 - t3, c = t1 + t2, e = t1 - t2;
            p[0] = a + c; p[4 * step] = a - c;
            float z1 = (e + b) * 0.707106781f;
            p[2 * step] = b + z1; p[6 * step] = b - z1;
            a = t4 + t5; c = t5 + t6; e = t6 + t7;
            float z5 = (a - e) * 0.382683433f, z2 = 0.541196100f * a + z5, z4 = 1.306562965f * e + z5, z3 = c * 0.707106781f;
            float z11 = t7 + z3, z13 = t7 - z3;
            p[5 * step] = z13 + z2; p[3 * step] = z13 - z2; p[step] = z11 + z4; p[7 * step] = z11 - z4;
        }
    }
}

static inline int magnitude(int v) { int a = v < 0 ? -v : v, n = 0; while (a) { a >>= 1; n++; } return n; }

static void block(Bits& w, float* d, const float* q, int& dc, const Huff& hd, const Huff& ha) {
    fdct(d);
    int z[64];
    for (int i = 0; i < 64; i++) {
        float v = d[kZig[i]] * q[kZig[i]];
        z[i] = (int)(v < 0 ? v - 0.5f : v + 0.5f);
    }
    int diff = z[0] - dc;
    dc = z[0];
    int s = magnitude(diff);
    emit(w, hd.code[s], hd.size[s]);
    if (s) emit(w, (uint32_t)(diff < 0 ? diff - 1 : diff), s);
    int run = 0;
    for (int i = 1; i < 64; i++) {
        int v = z[i];
        if (!v) { run++; continue; }
        while (run > 15) { emit(w, ha.code[0xF0], ha.size[0xF0]); run -= 16; }
        s = magnitude(v);
        int sym = (run << 4) | s;
        emit(w, ha.code[sym], ha.size[sym]);
        emit(w, (uint32_t)(v < 0 ? v - 1 : v), s);
        run = 0;
    }
    if (run) emit(w, ha.code[0], ha.size[0]);
}

bool YuyvToJpeg(const uint8_t* src, int stride, int w, int h, int quality, Buf& out) {
    out.n = 0; out.failed = false;
    if (w < 2 || h < 1 || (w & 1) || w > 65535 || h > 65535) return false;
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
    uint8_t qt[2][64];
    float fq[2][64];
    static const float aan[8] = { 1.0f, 1.387039845f, 1.306562965f, 1.175875602f, 1.0f, 0.785694958f, 0.541196100f, 0.275899379f };
    for (int t = 0; t < 2; t++) {
        for (int i = 0; i < 64; i++) {
            int v = ((t ? kQChr[i] : kQLum[i]) * scale + 50) / 100;
            qt[t][i] = (uint8_t)(v < 1 ? 1 : v > 255 ? 255 : v);
            fq[t][i] = 1.0f / ((float)qt[t][i] * aan[i / 8] * aan[i % 8] * 8.0f);
        }
    }
    put2(out, 0xFFD8);
    static const uint8_t jfif[] = { 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 };
    put(out, jfif, sizeof(jfif));
    for (int t = 0; t < 2; t++) {
        put2(out, 0xFFDB); put2(out, 67); put1(out, t);
        for (int i = 0; i < 64; i++) put1(out, qt[t][kZig[i]]);
    }
    put2(out, 0xFFC0); put2(out, 17); put1(out, 8); put2(out, h); put2(out, w); put1(out, 3);
    put1(out, 1); put1(out, 0x21); put1(out, 0);
    put1(out, 2); put1(out, 0x11); put1(out, 1);
    put1(out, 3); put1(out, 0x11); put1(out, 1);
    put_dht(out);
    static const uint8_t sos[] = { 0xFF, 0xDA, 0, 12, 3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0 };
    put(out, sos, sizeof(sos));

    Huff dl, al, dc, ac;
    make_huff(dl, kBitsDcL, kValDc); make_huff(al, kBitsAcL, kValAcL);
    make_huff(dc, kBitsDcC, kValDc); make_huff(ac, kBitsAcC, kValAcC);
    // the camera sends video range, jfif wants full range
    float ly[256], lc[256];
    for (int i = 0; i < 256; i++) {
        float y = (float)(i - 16) * 255.0f / 219.0f, c = (float)(i - 128) * 255.0f / 224.0f;
        ly[i] = (y < 0 ? 0 : y > 255 ? 255 : y) - 128.0f;
        lc[i] = c < -128 ? -128 : c > 127 ? 127 : c;
    }
    Bits bits = { &out, 0, 0 };
    int pdc[3] = { 0, 0, 0 };
    float b[64];
    for (int my = 0; my < h; my += 8) {
        for (int mx = 0; mx < w; mx += 16) {
            for (int k = 0; k < 2; k++) {
                for (int y = 0; y < 8; y++) {
                    const uint8_t* row = src + (size_t)(my + y < h ? my + y : h - 1) * stride;
                    for (int x = 0; x < 8; x++) {
                        int px = mx + k * 8 + x;
                        b[y * 8 + x] = ly[row[(px < w ? px : w - 1) * 2]];
                    }
                }
                block(bits, b, fq[0], pdc[0], dl, al);
            }
            for (int c = 0; c < 2; c++) {
                for (int y = 0; y < 8; y++) {
                    const uint8_t* row = src + (size_t)(my + y < h ? my + y : h - 1) * stride;
                    for (int x = 0; x < 8; x++) {
                        int px = mx + x * 2;
                        if (px > w - 2) px = w - 2;
                        b[y * 8 + x] = lc[row[px * 2 + 1 + c * 2]];
                    }
                }
                block(bits, b, fq[1], pdc[1 + c], dc, ac);
            }
        }
        if (out.failed) return false;
    }
    if (bits.n) emit(bits, 0x7F, 8 - bits.n);
    put2(out, 0xFFD9);
    return !out.failed;
}

bool WriteAll(int fd, const void* p, size_t n) {
    const uint8_t* s = (const uint8_t*)p;
    while (n) {
        ssize_t r = write(fd, s, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        s += r; n -= (size_t)r;
    }
    return true;
}

bool SaveFile(const char* path, const void* p, size_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = WriteAll(fd, p, n);
    if (close(fd) != 0) ok = false;
    if (!ok) unlink(path);
    return ok;
}

void Init(KvidWriter& k) { memset(&k, 0, sizeof(k)); k.fd = -1; }

static void part_name(const KvidWriter& k, char* out, size_t n) { snprintf(out, n, "%s.part", k.path); }

bool KvidOpen(KvidWriter& k, const char* path, int w, int h) {
    Init(k);
    snprintf(k.path, sizeof(k.path), "%s", path);
    char part[280];
    part_name(k, part, sizeof(part));
    k.fd = open(part, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (k.fd < 0) return false;
    KVID::Header hdr;
    memset(&hdr, 0, sizeof(hdr));
    if (!WriteAll(k.fd, &hdr, sizeof(hdr))) { close(k.fd); unlink(part); Init(k); return false; }
    k.pos = sizeof(hdr);
    k.w = w; k.h = h;
    return true;
}

bool KvidAdd(KvidWriter& k, const uint8_t* jpeg, size_t n, uint64_t now_ms) {
    if (k.fd < 0 || !n || k.pos + n > 0xF0000000ull) return false;
    if (k.count == k.cap) {
        uint32_t cap = k.cap ? k.cap * 2 : 512;
        void* p = realloc(k.index, (size_t)cap * sizeof(KVID::IndexEntry));
        if (!p) return false;
        k.index = p; k.cap = cap;
    }
    if (!WriteAll(k.fd, jpeg, n)) {
        lseek(k.fd, (off_t)k.pos, SEEK_SET);      // drop the half written frame
        return false;
    }
    if (!k.count) k.first_ms = now_ms;
    KVID::IndexEntry e;
    memset(&e, 0, sizeof(e));
    e.offset = (uint32_t)k.pos;
    e.video_size = (uint32_t)n;
    e.dts_us = (now_ms - k.first_ms) * 1000ull;
    ((KVID::IndexEntry*)k.index)[k.count++] = e;
    k.pos += n;
    k.last_ms = now_ms;
    return true;
}

bool KvidClose(KvidWriter& k) {
    if (k.fd < 0) return false;
    char part[280];
    part_name(k, part, sizeof(part));
    bool ok = k.count > 0 && WriteAll(k.fd, k.index, (size_t)k.count * sizeof(KVID::IndexEntry));
    if (ok) {
        KVID::Header hdr;
        memset(&hdr, 0, sizeof(hdr));
        memcpy(&hdr.magic, "KVID", 4);
        hdr.version = KVID::kVersion;
        hdr.width = (uint16_t)k.w;
        hdr.height = (uint16_t)k.h;
        hdr.frame_count = k.count;
        // average rate, so frame_count / fps is the real length
        uint64_t span = k.last_ms - k.first_ms;
        uint64_t fps100 = (k.count > 1 && span) ? (uint64_t)(k.count - 1) * 100000ull / span : 1500;
        hdr.fps_num = (uint16_t)(fps100 < 1 ? 1 : fps100 > 65535 ? 65535 : fps100);
        hdr.fps_den = 100;
        hdr.audio_bits_per_sample = 16;
        hdr.index_offset = (uint32_t)k.pos;
        hdr.index_count = k.count;
        ok = lseek(k.fd, 0, SEEK_SET) == 0 && WriteAll(k.fd, &hdr, sizeof(hdr));
    }
    if (close(k.fd) != 0) ok = false;
    if (ok) ok = rename(part, k.path) == 0;
    if (!ok) unlink(part);
    free(k.index);
    Init(k);
    return ok;
}

}  // namespace CamMedia
