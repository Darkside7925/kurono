// kunzstd: the one zstd tool the "my linux" initramfs needs: unpack a
// .ko.zst module so busybox insmod can load it (busybox has unxz and gunzip,
// no zstd). static musl, linked against libzstd's decoder.
//   kunzstd IN OUT
// build: tools/ownlinux/build_kunzstd.sh
#include <zstd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
    if (argc != 3) { fprintf(stderr, "usage: kunzstd IN OUT\n"); return 2; }
    FILE* in = fopen(argv[1], "rb");
    if (!in) { perror(argv[1]); return 1; }
    FILE* out = fopen(argv[2], "wb");
    if (!out) { perror(argv[2]); return 1; }
    size_t isz = ZSTD_DStreamInSize(), osz = ZSTD_DStreamOutSize();
    void* ib = malloc(isz); void* ob = malloc(osz);
    ZSTD_DCtx* dc = ZSTD_createDCtx();
    if (!ib || !ob || !dc) { fprintf(stderr, "kunzstd: no memory\n"); return 1; }
    size_t r, last = 0;
    int any = 0;
    while ((r = fread(ib, 1, isz, in)) > 0) {
        ZSTD_inBuffer zi = { ib, r, 0 };
        any = 1;
        while (zi.pos < zi.size) {
            ZSTD_outBuffer zo = { ob, osz, 0 };
            last = ZSTD_decompressStream(dc, &zo, &zi);
            if (ZSTD_isError(last)) { fprintf(stderr, "kunzstd: %s\n", ZSTD_getErrorName(last)); return 1; }
            if (fwrite(ob, 1, zo.pos, out) != zo.pos) { perror("write"); return 1; }
        }
    }
    if (!any || last != 0) { fprintf(stderr, "kunzstd: truncated input\n"); return 1; }
    if (fclose(out) != 0) { perror("close"); return 1; }
    return 0;
}
// end of file.
