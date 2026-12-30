// store_inflate.h: streaming gzip/deflate reader for the Store catalog.
// pull style: the caller gives a read callback (hands over the next block of compressed bytes, which may block on
// the network) and a write callback (receives decompressed bytes in pieces of at most 32 KiB). memory: one 32 KiB
// window plus the code tables (about 40 KiB in all, heap), whatever the size of the file. no recursion, every
// length and distance is checked, so hostile input ends in an error code, never in a bad access.
#pragma once
#include "store_env.h"

namespace StoreP {

struct Inflate {
    typedef int  (*ReadFn)(void* ctx, const uint8_t** buf);                  // >0 bytes available at *buf, 0 end, <0 error
    typedef bool (*WriteFn)(void* ctx, const uint8_t* buf, uint32_t n);      // false stops the stream (error -20)

    enum { OK = 0, E_READ = -1, E_EOF = -2, E_HDR = -3, E_BLOCK = -4, E_CODE = -5, E_DIST = -6, E_CRC = -7, E_STOP = -20,
           E_OVERSIZE = -21 };

    static const uint32_t WIN = 32768;
    struct Huff { uint16_t count[16]; uint16_t sym[288]; };

    ReadFn rd; WriteFn wr; void* rctx; void* wctx;
    const uint8_t* in; const uint8_t* inend;
    uint32_t bitbuf; int bitcnt;
    uint8_t* win; uint32_t wpos;
    uint64_t out_total;          // bytes produced in the current member
    uint64_t out_limit;          // stop with E_OVERSIZE past this many output bytes (0: no limit)
    uint32_t crc;
    uint64_t in_total;
    Huff lencode, distcode;
    bool eof;

    Inflate() : rd(0), wr(0), rctx(0), wctx(0), in(0), inend(0), bitbuf(0), bitcnt(0), win(0), wpos(0), out_total(0), out_limit(0),
                crc(0), in_total(0), eof(false) {}

    static Inflate* Make() {
        Inflate* z = (Inflate*)ST_ALLOC(sizeof(Inflate));
        if (!z) return 0;
        mzero(z, sizeof(Inflate));
        z->win = (uint8_t*)ST_ALLOC(WIN);
        if (!z->win) { ST_FREE(z); return 0; }
        return z;
    }
    static void Free(Inflate* z) { if (!z) return; ST_FREE(z->win); ST_FREE(z); }

    // crc32 (bitwise with a 16 entry nibble table: small, fast enough)
    static uint32_t crc_update(uint32_t c, const uint8_t* p, uint32_t n) {
        static const uint32_t t[16] = { 0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4,
                                        0x4db26158, 0x5005713c, 0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
                                        0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c };
        c = ~c;
        for (uint32_t i = 0; i < n; i++) {
            c ^= p[i];
            c = (c >> 4) ^ t[c & 15];
            c = (c >> 4) ^ t[c & 15];
        }
        return ~c;
    }

    // input
    int need() {                      // make sure one byte is available. 0 ok, else error code
        if (in < inend) return 0;
        const uint8_t* b = 0;
        int n = rd(rctx, &b);
        if (n < 0) return E_READ;
        if (n == 0) { eof = true; return E_EOF; }
        in = b; inend = b + n; in_total += (uint64_t)n;
        return 0;
    }
    int getbyte(int* out) {
        int r = need(); if (r) return r;
        *out = *in++;
        return 0;
    }
    int bits(int n, uint32_t* out) {
        uint32_t v = bitbuf;
        while (bitcnt < n) {
            int r = need(); if (r) return r;
            v |= (uint32_t)(*in++) << bitcnt;
            bitcnt += 8;
        }
        bitbuf = v >> n;
        bitcnt -= n;
        *out = v & ((1u << n) - 1u);
        return 0;
    }

    // output
    int flush() {
        if (wpos) {
            crc = crc_update(crc, win, wpos);
            if (!wr(wctx, win, wpos)) return E_STOP;
            wpos = 0;
        }
        return 0;
    }
    int put(uint8_t b) {
        if (out_limit && out_total >= out_limit) return E_OVERSIZE;
        win[wpos++] = b;
        out_total++;
        if (wpos == WIN) return flush_keep();
        return 0;
    }
    // a flush that keeps the window contents reachable: the ring is the window, so we hand out the buffer and keep
    // writing at the start; distances are resolved against a separate history copy kept in the same ring by
    // reading (wpos - dist) mod WIN, valid because the ring is only overwritten after being handed out.
    int flush_keep() {
        crc = crc_update(crc, win, wpos);
        bool ok = wr(wctx, win, wpos);
        wpos = 0;
        return ok ? 0 : E_STOP;
    }

    // huffman (puff style)
    static int construct(Huff* h, const uint8_t* length, int n) {
        int left = 1;
        for (int l = 0; l < 16; l++) h->count[l] = 0;
        for (int s = 0; s < n; s++) h->count[length[s]]++;
        if (h->count[0] == n) return 0;
        for (int l = 1; l < 16; l++) { left <<= 1; left -= h->count[l]; if (left < 0) return left; }
        uint16_t offs[16];
        offs[1] = 0;
        for (int l = 1; l < 15; l++) offs[l + 1] = (uint16_t)(offs[l] + h->count[l]);
        for (int s = 0; s < n; s++) if (length[s]) h->sym[offs[length[s]]++] = (uint16_t)s;
        return left;
    }
    int decode(const Huff* h, int* sym) {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; len++) {
            uint32_t b;
            int r = bits(1, &b); if (r) return r;
            code |= (int)b;
            int count = h->count[len];
            if (code - count < first) { *sym = h->sym[index + (code - first)]; return 0; }
            index += count; first += count; first <<= 1; code <<= 1;
        }
        return E_CODE;
    }

    // one deflate block body using the given tables
    int codes() {
        static const uint16_t lens[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
        static const uint16_t lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
        static const uint16_t dists[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
        static const uint16_t dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
        for (;;) {
            int sym; int r = decode(&lencode, &sym); if (r) return r;
            if (sym < 256) { r = put((uint8_t)sym); if (r) return r; }
            else if (sym == 256) return 0;
            else {
                sym -= 257;
                if (sym >= 29) return E_CODE;
                uint32_t eb; r = bits(lext[sym], &eb); if (r) return r;
                uint32_t len = lens[sym] + eb;
                int ds; r = decode(&distcode, &ds); if (r) return r;
                if (ds >= 30) return E_CODE;
                r = bits(dext[ds], &eb); if (r) return r;
                uint32_t dist = dists[ds] + eb;
                if (dist > out_total || dist > WIN) return E_DIST;
                // the ring holds the last WIN bytes: byte at distance d back is win[(wpos - d) mod WIN] provided it has
                // not been overwritten: it has not, because a position is only reused after WIN more bytes.
                while (len--) {
                    uint8_t b = win[(wpos + WIN - dist) & (WIN - 1)];
                    r = put(b); if (r) return r;
                }
            }
        }
    }

    int stored() {
        bitbuf = 0; bitcnt = 0;
        int b0, b1, b2, b3;
        int r;
        if ((r = getbyte(&b0)) || (r = getbyte(&b1)) || (r = getbyte(&b2)) || (r = getbyte(&b3))) return r;
        uint32_t len = (uint32_t)b0 | ((uint32_t)b1 << 8), nlen = (uint32_t)b2 | ((uint32_t)b3 << 8);
        if ((len ^ 0xFFFFu) != nlen) return E_BLOCK;
        while (len) {
            if ((r = need())) return r;
            uint32_t k = (uint32_t)(inend - in); if (k > len) k = len;
            for (uint32_t i = 0; i < k; i++) { r = put(in[i]); if (r) return r; }
            in += k; len -= k;
        }
        return 0;
    }

    int fixed() {
        uint8_t l[288];
        int s = 0;
        for (; s < 144; s++) l[s] = 8;
        for (; s < 256; s++) l[s] = 9;
        for (; s < 280; s++) l[s] = 7;
        for (; s < 288; s++) l[s] = 8;
        construct(&lencode, l, 288);
        for (s = 0; s < 30; s++) l[s] = 5;
        construct(&distcode, l, 30);
        return codes();
    }

    int dynamic() {
        static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
        uint32_t nlen, ndist, ncode; int r;
        if ((r = bits(5, &nlen))) return r;
        nlen += 257;
        if ((r = bits(5, &ndist))) return r;
        ndist += 1;
        if ((r = bits(4, &ncode))) return r;
        ncode += 4;
        if (nlen > 286 || ndist > 30) return E_BLOCK;
        uint8_t lengths[320];
        uint32_t idx = 0;
        for (; idx < ncode; idx++) { uint32_t v; if ((r = bits(3, &v))) return r; lengths[order[idx]] = (uint8_t)v; }
        for (; idx < 19; idx++) lengths[order[idx]] = 0;
        if (construct(&lencode, lengths, 19) != 0) return E_BLOCK;
        idx = 0;
        while (idx < nlen + ndist) {
            int sym; if ((r = decode(&lencode, &sym))) return r;
            if (sym < 16) lengths[idx++] = (uint8_t)sym;
            else {
                uint8_t len = 0; uint32_t rep; uint32_t v;
                if (sym == 16) {
                    if (idx == 0) return E_BLOCK;
                    len = lengths[idx - 1];
                    if ((r = bits(2, &v))) return r;
                    rep = 3 + v;
                } else if (sym == 17) { if ((r = bits(3, &v))) return r; rep = 3 + v; }
                else { if ((r = bits(7, &v))) return r; rep = 11 + v; }
                if (idx + rep > nlen + ndist) return E_BLOCK;
                while (rep--) lengths[idx++] = len;
            }
        }
        if (lengths[256] == 0) return E_BLOCK;
        int err = construct(&lencode, lengths, (int)nlen);
        if (err < 0 || (err > 0 && nlen - lencode.count[0] != 1)) return E_BLOCK;
        err = construct(&distcode, lengths + nlen, (int)ndist);
        if (err < 0 || (err > 0 && ndist - distcode.count[0] != 1)) return E_BLOCK;
        return codes();
    }

    // raw deflate stream
    int Deflate() {
        int last, r;
        do {
            uint32_t v;
            if ((r = bits(1, &v))) return r;
            last = (int)v;
            if ((r = bits(2, &v))) return r;
            if (v == 0) r = stored();
            else if (v == 1) r = fixed();
            else if (v == 2) r = dynamic();
            else r = E_BLOCK;
            if (r) return r;
        } while (!last);
        return 0;
    }

    // gzip: one or more members; returns OK at a clean end of input after at least one member.
    int Gunzip(ReadFn r, void* rc, WriteFn w, void* wc, uint64_t limit = 0) {
        rd = r; wr = w; rctx = rc; wctx = wc; out_limit = limit; eof = false; in = inend = 0; bitbuf = 0; bitcnt = 0; in_total = 0;
        int members = 0;
        for (;;) {
            // header
            int b, e;
            e = getbyte(&b);
            if (e == E_EOF) return members ? OK : E_HDR;
            if (e) return e;
            if (b != 0x1f) return E_HDR;
            int id2, cm, flg;
            if ((e = getbyte(&id2))) return e == E_EOF ? E_HDR : e;
            if (id2 != 0x8b) return E_HDR;
            if ((e = getbyte(&cm))) return e;
            if (cm != 8) return E_HDR;
            if ((e = getbyte(&flg))) return e;
            for (int i = 0; i < 6; i++) if ((e = getbyte(&b))) return e;     // mtime, xfl, os
            if (flg & 4) {
                int l0, l1;
                if ((e = getbyte(&l0)) || (e = getbyte(&l1))) return e;
                uint32_t xl = (uint32_t)l0 | ((uint32_t)l1 << 8);
                while (xl--) if ((e = getbyte(&b))) return e;
            }
            if (flg & 8) { do { if ((e = getbyte(&b))) return e; } while (b); }
            if (flg & 16) { do { if ((e = getbyte(&b))) return e; } while (b); }
            if (flg & 2) { if ((e = getbyte(&b)) || (e = getbyte(&b))) return e; }
            crc = 0; out_total = 0; wpos = 0; bitbuf = 0; bitcnt = 0;
            int r2 = Deflate();
            if (r2) return r2;
            r2 = flush(); if (r2) return r2;
            // trailer: byte aligned crc32 + isize (drop the unused bits first)
            bitbuf = 0; bitcnt = 0;
            uint32_t tcrc = 0, tsize = 0;
            for (int i = 0; i < 4; i++) { if ((e = getbyte(&b))) return e; tcrc |= (uint32_t)b << (8 * i); }
            for (int i = 0; i < 4; i++) { if ((e = getbyte(&b))) return e; tsize |= (uint32_t)b << (8 * i); }
            if (tcrc != crc || tsize != (uint32_t)out_total) return E_CRC;
            members++;
            // another member? (need() returns E_EOF only when the source is really at its end)
        }
    }
};

}  // namespace StoreP
