#include "jpeg.h"

static const uint8_t zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

struct Frame { uint32_t w, h, n; uint8_t tq[3], dc[3], ac[3], id[3]; const uint8_t* scan; };

// walks the markers up to the picture data. j may be 0: only the size is wanted.
static bool markers(FsJpeg* j, const uint8_t* d, uint32_t len, Frame* f) {
    f->w = f->h = f->n = 0;
    if (len < 4 || d[0] != 0xFF || d[1] != 0xD8) return false;
    uint32_t p = 2;
    while (p + 4 <= len) {
        if (d[p] != 0xFF) return false;
        uint8_t m = d[p + 1];
        if (m == 0xFF) { p++; continue; }
        uint32_t n = ((uint32_t)d[p + 2] << 8) | d[p + 3];
        const uint8_t* b = d + p + 4;
        if (n < 2 || p + 2 + n > len) return false;
        uint32_t left = n - 2;
        if (m == 0xC0) {
            if (f->n || left < 6 || b[0] != 8) return false;
            f->h = ((uint32_t)b[1] << 8) | b[2]; f->w = ((uint32_t)b[3] << 8) | b[4]; f->n = b[5];
            if (!f->w || !f->h || f->w > 16384 || f->h > 65500 || (f->n != 1 && f->n != 3) || left < 6 + f->n * 3) return false;
            for (uint32_t i = 0; i < f->n; i++) {
                f->id[i] = b[6 + i * 3]; f->tq[i] = b[8 + i * 3] & 3;
                if (f->n == 3 && b[7 + i * 3] != (i ? 0x11 : 0x22)) return false;
            }
        } else if (m > 0xC0 && m < 0xD0 && m != 0xC4 && m != 0xC8 && m != 0xCC) return false;   // progressive and the like
        else if (m == 0xDD) { if (left < 2 || b[0] || b[1]) return false; }
        else if (m == 0xDB && j) {
            while (left >= 65) {
                if (b[0] & 0xF0) return false;
                for (int i = 0; i < 64; i++) j->q[b[0] & 3][zigzag[i]] = b[1 + i];
                b += 65; left -= 65;
            }
        } else if (m == 0xC4 && j) {
            while (left >= 17) {
                if ((b[0] & 0xEF) > 1) return false;
                FsJpeg::Huff& h = (b[0] & 0x10) ? j->ac[b[0] & 1] : j->dc[b[0] & 1];
                uint32_t total = 0, code = 0, k = 0;
                for (int i = 1; i <= 16; i++) total += b[i];
                if (total > 256 || left < 17 + total) return false;
                for (auto& x : h.fast) x = 0;
                for (uint32_t i = 0; i < 256; i++) h.val[i] = i < total ? b[17 + i] : 0;
                for (int l = 1; l <= 16; l++) {
                    h.delta[l] = (int32_t)k - (int32_t)code;
                    for (uint32_t i = 0; i < b[l]; i++, k++, code++) {
                        if (code >> l) return false;
                        if (l <= 9) for (uint32_t x = 0; x < (1u << (9 - l)); x++) h.fast[(code << (9 - l)) + x] = (uint16_t)((l << 8) | h.val[k]);
                    }
                    h.max[l] = b[l] ? (int32_t)code : -1;       // one past the last code of this length
                    code <<= 1;
                }
                h.ok = true;
                b += 17 + total; left -= 17 + total;
            }
        } else if (m == 0xDA) {
            if (!f->n || left < 1 || b[0] != f->n || left < 4 + f->n * 2) return false;
            for (uint32_t i = 0; i < f->n; i++) {
                if (b[1 + i * 2] != f->id[i] || (b[2 + i * 2] & 0xEE)) return false;
                f->dc[i] = b[2 + i * 2] >> 4; f->ac[i] = b[2 + i * 2] & 15;
            }
            f->scan = d + p + 2 + n;
            return true;
        }
        p += 2 + n;
    }
    return false;
}

struct Reader {
    const uint8_t *p, *end; uint64_t v; uint32_t n, past;
    void fill() {
        while (n <= 56) {
            uint8_t b = 0;
            if (p < end && !(p[0] == 0xFF && (p + 1 >= end || p[1]))) { b = p[0]; p += b == 0xFF ? 2 : 1; } else past++;
            v |= (uint64_t)b << (56 - n); n += 8;
        }
    }
    uint32_t bits(uint32_t k) { if (!k) return 0; uint32_t r = (uint32_t)(v >> (64 - k)); v <<= k; n -= k; return r; }
    // one code and its extra bits are at most 32 bits, so one fill is enough for both
    int code(const FsJpeg::Huff& h) {
        fill();
        uint32_t f = h.fast[v >> 55];
        if (f) { v <<= f >> 8; n -= f >> 8; return (int)(f & 255); }
        for (int l = 10; l <= 16; l++) {
            int32_t c = (int32_t)(v >> (64 - l));
            if (h.max[l] > 0 && c < h.max[l]) { v <<= l; n -= (uint32_t)l; return h.val[(uint32_t)(c + h.delta[l]) & 255]; }
        }
        return -1;
    }
    int32_t value(uint32_t k) { if (!k) return 0; int32_t r = (int32_t)bits(k); return r < (1 << (k - 1)) ? r - (1 << k) + 1 : r; }
};

static uint8_t clamp(int32_t v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// the accurate integer transform of the jpeg group's library (loeffler, ligtenberg, moschytz)
static void pass(int32_t* c, int s, int shift, int32_t add) {
    int32_t z2 = c[2 * s], z3 = c[6 * s], z1 = (z2 + z3) * 4433;
    int32_t t2 = z1 - z3 * 15137, t3 = z1 + z2 * 6270;
    int32_t t0 = (c[0] + c[4 * s]) * 8192, t1 = (c[0] - c[4 * s]) * 8192;
    int32_t a0 = t0 + t3, a3 = t0 - t3, a1 = t1 + t2, a2 = t1 - t2;
    t0 = c[7 * s]; t1 = c[5 * s]; t2 = c[3 * s]; t3 = c[s];
    z1 = t0 + t3; z2 = t1 + t2; z3 = t0 + t2;
    int32_t z4 = t1 + t3, z5 = (z3 + z4) * 9633;
    t0 *= 2446; t1 *= 16819; t2 *= 25172; t3 *= 12299;
    z1 *= -7373; z2 *= -20995; z3 = z3 * -16069 + z5; z4 = z4 * -3196 + z5;
    t0 += z1 + z3; t1 += z2 + z4; t2 += z2 + z3; t3 += z1 + z4;
    a0 += add; a1 += add; a2 += add; a3 += add;
    c[0] = (a0 + t3) >> shift; c[7 * s] = (a0 - t3) >> shift; c[s] = (a1 + t2) >> shift; c[6 * s] = (a1 - t2) >> shift;
    c[2 * s] = (a2 + t1) >> shift; c[5 * s] = (a2 - t1) >> shift; c[3 * s] = (a3 + t0) >> shift; c[4 * s] = (a3 - t0) >> shift;
}

static bool block(Reader& r, const FsJpeg* j, const Frame& f, uint32_t c, int32_t* pred, uint8_t* o, uint32_t stride) {
    int32_t b[64];
    for (auto& x : b) x = 0;
    const uint16_t* q = j->q[f.tq[c]];
    int s = r.code(j->dc[f.dc[c]]);
    if (s < 0 || s > 11) return false;
    *pred += r.value((uint32_t)s);
    if (*pred > 32767 || *pred < -32768) return false;
    b[0] = *pred * q[0];
    bool flat = true;
    for (uint32_t k = 1; k < 64; k++) {
        int rs = r.code(j->ac[f.ac[c]]);
        if (rs < 0) return false;
        uint32_t run = (uint32_t)rs >> 4, z = (uint32_t)rs & 15;
        if (!z) { if (run != 15) break; k += 15; continue; }
        k += run;
        if (k > 63 || z > 10) return false;
        // out of any sane range only in a broken file; keeps the sums below 32 bits
        int32_t v = r.value(z) * q[zigzag[k]];
        b[zigzag[k]] = v > 16383 ? 16383 : v < -16383 ? -16383 : v;
        flat = false;
    }
    b[0] = b[0] > 16383 ? 16383 : b[0] < -16383 ? -16383 : b[0];
    if (flat) {
        uint8_t v = clamp(((b[0] * 4 + 16) >> 5) + 128);
        for (int y = 0; y < 8; y++, o += stride) for (int x = 0; x < 8; x++) o[x] = v;
        return true;
    }
    for (int i = 0; i < 8; i++) pass(b + i, 8, 11, 1 << 10);
    for (int i = 0; i < 8; i++) pass(b + i * 8, 1, 18, 1 << 17);
    for (int y = 0; y < 8; y++, o += stride) for (int x = 0; x < 8; x++) o[x] = clamp(b[y * 8 + x] + 128);
    return true;
}

uint32_t fs_jpeg_room(const uint8_t* d, uint32_t len, uint32_t* w, uint32_t* h, uint32_t* channels) {
    Frame f;
    if (!markers(0, d, len, &f)) return 0;
    *w = f.w; *h = f.h; *channels = f.n;
    return f.n == 1 ? ((f.w + 7) & ~7u) * ((f.h + 7) & ~7u) : ((f.w + 15) & ~15u) * ((f.h + 15) & ~15u) * 3 / 2;
}

bool fs_jpeg(FsJpeg* j, const uint8_t* d, uint32_t len, uint8_t* room, uint8_t* out) {
    for (int i = 0; i < 2; i++) j->dc[i].ok = j->ac[i].ok = false;
    for (auto& t : j->q) for (auto& x : t) x = 0;
    Frame f;
    if (!markers(j, d, len, &f)) return false;
    for (uint32_t c = 0; c < f.n; c++) if (!j->dc[f.dc[c]].ok || !j->ac[f.ac[c]].ok) return false;
    Reader r = { f.scan, d + len, 0, 0, 0 };
    int32_t pred[3] = { 0, 0, 0 };
    if (f.n == 1) {
        uint32_t sw = (f.w + 7) & ~7u;
        for (uint32_t y = 0; y < f.h; y += 8) for (uint32_t x = 0; x < f.w; x += 8) if (r.past > 16 || !block(r, j, f, 0, &pred[0], room + y * sw + x, sw)) return false;
        for (uint32_t y = 0; y < f.h; y++) for (uint32_t x = 0; x < f.w; x++) out[y * f.w + x] = room[y * sw + x];
        return true;
    }
    const uint32_t sw = (f.w + 15) & ~15u, sh = (f.h + 15) & ~15u, cw = sw / 2;
    uint8_t* cb = room + sw * sh; uint8_t* cr = cb + cw * (sh / 2);
    for (uint32_t y = 0; y < f.h; y += 16) for (uint32_t x = 0; x < f.w; x += 16) {
        if (r.past > 16) return false;
        for (uint32_t k = 0; k < 4; k++) if (!block(r, j, f, 0, &pred[0], room + (y + (k >> 1) * 8) * sw + x + (k & 1) * 8, sw)) return false;
        if (!block(r, j, f, 1, &pred[1], cb + y / 2 * cw + x / 2, cw) || !block(r, j, f, 2, &pred[2], cr + y / 2 * cw + x / 2, cw)) return false;
    }
    // colour at half size: each pixel takes 9 parts of the nearest sample, 3, 3 and 1 of the others
    const int32_t rw = (int32_t)((f.w + 1) / 2), rh = (int32_t)((f.h + 1) / 2);
    for (uint32_t y = 0; y < f.h; y++) {
        int32_t cy = (int32_t)(y / 2), oy = (y & 1) ? cy + 1 : cy - 1;
        if (oy < 0) oy = 0;
        if (oy >= rh) oy = rh - 1;
        uint8_t* w = out + (uint64_t)y * f.w * 3; const uint8_t* Y = room + y * sw;
        for (uint32_t x = 0; x < f.w; x++, w += 3) {
            int32_t cx = (int32_t)(x / 2), ox = (x & 1) ? cx + 1 : cx - 1, v[2];
            for (int k = 0; k < 2; k++) {
                const uint8_t *n = (k ? cr : cb) + (uint32_t)cy * cw, *m = (k ? cr : cb) + (uint32_t)oy * cw;
                int32_t a = n[cx] * 3 + m[cx];
                if (ox < 0 || ox >= rw) v[k] = (a * 4 + ((x & 1) ? 7 : 8)) >> 4;
                else v[k] = (a * 3 + n[ox] * 3 + m[ox] + ((x & 1) ? 7 : 8)) >> 4;
            }
            int32_t l = Y[x], b = v[0] - 128, q = v[1] - 128;
            w[0] = clamp(l + ((91881 * q + 32768) >> 16));
            w[1] = clamp(l + ((-22554 * b - 46802 * q + 32768) >> 16));
            w[2] = clamp(l + ((116130 * b + 32768) >> 16));
        }
    }
    return true;
}
