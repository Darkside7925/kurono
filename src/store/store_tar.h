// store_tar.h: streaming ustar reader (push) for the AppStream icon tarballs.
// calls Begin(name, size) for every regular file; when Begin returns true the file's bytes go to Data(), then End().
// GNU long names (type L) and pax path records are honoured; everything else (dirs, links) is skipped. Sizes are
// bounded by the caller through Begin: a file bigger than max_file is skipped.
#pragma once
#include "store_env.h"

namespace StoreP {

struct TarReader {
    typedef bool (*BeginFn)(void* ctx, const char* name, uint64_t size);      // true: deliver the data
    typedef void (*DataFn)(void* ctx, const uint8_t* d, uint32_t n);
    typedef void (*EndFn)(void* ctx, bool complete);

    BeginFn begin; DataFn data; EndFn end; void* ctx;
    uint8_t hdr[512]; uint32_t hlen;
    uint64_t remain, pad; bool deliver; int mode;         // 0 header, 1 data, 2 padding, 3 long name collect, 4 pax collect, 9 done
    char longname[300]; uint32_t lnlen; char name[300];
    uint64_t files, bytes;

    void Reset(BeginFn b, DataFn d, EndFn e, void* c) {
        begin = b; data = d; end = e; ctx = c; hlen = 0; remain = pad = 0; deliver = false; mode = 0; lnlen = 0;
        longname[0] = 0; files = bytes = 0;
    }
    static uint64_t octal(const uint8_t* p, int n) {
        uint64_t v = 0;
        if (p[0] & 0x80) { for (int i = 1; i < n; i++) v = (v << 8) | p[i]; return v; }     // base-256 size
        int i = 0; while (i < n && (p[i] == ' ' || p[i] == 0)) i++;
        for (; i < n && p[i] >= '0' && p[i] <= '7'; i++) v = v * 8 + (uint64_t)(p[i] - '0');
        return v;
    }
    void on_header() {
        bool zero = true;
        for (int i = 0; i < 512; i++) if (hdr[i]) { zero = false; break; }
        if (zero) { mode = 9; return; }                                  // end of archive
        uint64_t size = octal(hdr + 124, 12);
        char type = (char)hdr[156];
        char nm[300]; uint32_t k = 0;
        if (hdr[345] && type != 'L') {                                   // ustar prefix
            for (int i = 0; i < 155 && hdr[345 + i] && k < 150; i++) nm[k++] = (char)hdr[345 + i];
            nm[k++] = '/';
        }
        for (int i = 0; i < 100 && hdr[i] && k < 299; i++) nm[k++] = (char)hdr[i];
        nm[k] = 0;
        pad = (512 - (size & 511)) & 511;
        if (type == 'L' || type == 'x') {
            mode = type == 'L' ? 3 : 4; remain = size; lnlen = 0;
            if (size == 0) on_collect_done();
            return;
        }
        if (type == 'g') { remain = size; deliver = false; mode = size ? 1 : 0; return; }
        const char* use = longname[0] ? longname : nm;
        bool regular = (type == '0' || type == 0 || type == '7');
        files++;
        if (regular && begin && begin(ctx, use, size)) deliver = true; else deliver = false;
        longname[0] = 0;
        remain = size;
        if (size == 0) { if (deliver && end) end(ctx, true); deliver = false; mode = 0; }
        else mode = 1;
    }
    void on_collect_done() {
        if (mode == 3) { longname[lnlen < 299 ? lnlen : 299] = 0; }
        else {                                                           // pax: "len path=value\n" records
            uint32_t i = 0; char* b = longname;
            // longname holds the raw records here; extract path=
            b[lnlen < 299 ? lnlen : 299] = 0;
            char found[300]; found[0] = 0;
            while (i < lnlen && i < 299) {
                uint32_t j = i; while (j < lnlen && j < 299 && b[j] != ' ') j++;
                if (j >= lnlen || j >= 299) break;
                uint32_t k = j + 1;
                if (b[k] == 'p' && b[k + 1] == 'a' && b[k + 2] == 't' && b[k + 3] == 'h' && b[k + 4] == '=') {
                    uint32_t o = 0, q = k + 5; while (q < lnlen && q < 299 && b[q] != '\n' && o < 298) found[o++] = b[q++];
                    found[o] = 0;
                }
                uint32_t l = 0; for (uint32_t t = i; t < j; t++) l = l * 10 + (uint32_t)(b[t] - '0');
                if (l == 0) break;
                i += l;
            }
            for (uint32_t t = 0; t < 300; t++) longname[t] = found[t];
        }
        mode = 2;
    }
    void Feed(const uint8_t* d, uint32_t n) {
        uint32_t i = 0;
        while (i < n && mode != 9) {
            if (mode == 0) {
                uint32_t k = 512 - hlen; if (k > n - i) k = n - i;
                for (uint32_t t = 0; t < k; t++) hdr[hlen + t] = d[i + t];
                hlen += k; i += k;
                if (hlen == 512) { hlen = 0; on_header(); if (mode == 1 && false) {} }
                if (mode == 2 && pad == 0) mode = 0;
            } else if (mode == 1) {
                uint64_t k = remain; if (k > n - i) k = n - i;
                if (deliver && data) data(ctx, d + i, (uint32_t)k);
                bytes += k; i += (uint32_t)k; remain -= k;
                if (remain == 0) { if (deliver && end) end(ctx, true); deliver = false; mode = pad ? 2 : 0; }
            } else if (mode == 2) {
                uint64_t k = pad; if (k > n - i) k = n - i;
                pad -= k; i += (uint32_t)k;
                if (pad == 0) mode = 0;
            } else {                                                    // 3, 4: collect up to 299 bytes, skip the rest
                uint64_t k = remain; if (k > n - i) k = n - i;
                for (uint64_t t = 0; t < k; t++) if (lnlen < 299) longname[lnlen++] = (char)d[i + t];
                i += (uint32_t)k; remain -= k;
                if (remain == 0) on_collect_done();
            }
        }
    }
    void Finish() { if (deliver && end) end(ctx, false); deliver = false; }
};

}  // namespace StoreP
