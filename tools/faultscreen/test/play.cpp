// play FILE|- [still] < commands : runs the player on the host. times in ms.
//   key up|down|enter|back T    frame OUT.ppm W H BYTES T    due T    progress PART T    done T
//   fail T    over T    can ACT 0|1    details TEXT    speed W H N
#include "../../../src/faultscreen/player.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
static std::vector<uint8_t> load(const char* n) {
    std::vector<uint8_t> v; FILE* f = fopen(n, "rb");
    if (f) { int c; while ((c = fgetc(f)) != EOF) v.push_back((uint8_t)c); fclose(f); }
    return v;
}
int main(int argc, char** argv) {
    std::vector<uint8_t> file = argc > 1 && strcmp(argv[1], "-") ? load(argv[1]) : std::vector<uint8_t>();
    uint32_t need = fs_need(file.data(), (uint32_t)file.size()), len = need ? need : FS_MIN;
    uint8_t* mem = (uint8_t*)aligned_alloc(16, (len + 64 + 15) & ~15u);
    memset(mem + len, 0xA5, 64);                                    // nothing may be written past what it asked for
    auto t0 = std::chrono::steady_clock::now();
    FsPlayer* p = fs_init(mem, len, file.data(), (uint32_t)file.size(), argc > 2, 0);
    printf("need %u plain %d open_ms %.0f\n", need, fs_is_plain(p), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    char line[4096]; static std::string details;
    while (fgets(line, sizeof line, stdin)) {
        char a[512], b[512]; int w, h, n; unsigned t;
        // what happens at a moment changes where a value goes, not where the value is.
        int32_t before[64]; unsigned at = 0;
        const char* last = strrchr(line, ' ');
        const bool event = last && (!strncmp(line, "key", 3) || !strncmp(line, "done", 4) || !strncmp(line, "fail", 4) || !strncmp(line, "progress", 8));
        if (event) { at = (unsigned)atoi(last); fs_progress(p, 0, at); for (uint32_t c = 0; c < 64; c++) before[c] = fs_live(p, c, at); }
        if (sscanf(line, "key %511s %u", b, &t) == 2) fs_key(p, !strcmp(b, "up") ? FS_UP : !strcmp(b, "down") ? FS_DOWN : !strcmp(b, "enter") ? FS_ENTER : FS_BACK, t);
        else if (sscanf(line, "frame %511s %d %d %d %u", a, &w, &h, &n, &t) == 5) {
            uint32_t stride = (uint32_t)(w * n + 12);
            std::vector<uint8_t> px(stride * h + 64, 0x5A);
            FsTarget g = { px.data(), (uint32_t)w, (uint32_t)h, stride, (uint8_t)n, 16, 8, 0 };
            fs_frame(p, &g, t);
            for (int y = 0; y < h; y++) for (int x = w * n; x < (int)stride; x++) if (px[y * stride + x] != 0x5A) { printf("WROTE OUTSIDE row %d\n", y); return 1; }
            for (int x = 0; x < 64; x++) if (px[stride * h + x] != 0x5A) { printf("WROTE PAST THE END\n"); return 1; }
            FILE* f = fopen(a, "wb"); fprintf(f, "P6\n%d %d\n255\n", w, h);
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
                const uint8_t* o = &px[y * stride + x * n];
                if (n == 2) { int v = o[0] | o[1] << 8, r = v >> 11, gg = (v >> 5) & 63, bb = v & 31; fputc(r * 255 / 31, f); fputc(gg * 255 / 63, f); fputc(bb * 255 / 31, f); }
                else { fputc(o[2], f); fputc(o[1], f); fputc(o[0], f); }
            }
            fclose(f);
        }
        else if (sscanf(line, "due %u", &t) == 1) printf("due %u %d\n", t, fs_due(p, t));
        else if (sscanf(line, "over %u", &t) == 1) printf("over %u %d\n", t, fs_over(p, t));
        else if (sscanf(line, "progress %d %u", &w, &t) == 2) fs_progress(p, (uint32_t)w, t);
        else if (sscanf(line, "done %u", &t) == 1) fs_done(p, t);
        else if (sscanf(line, "fail %u", &t) == 1) fs_failed(p, "that did not work. nothing was changed.", t);
        else if (sscanf(line, "can %d %d", &w, &h) == 2) fs_can(p, (FsAct)w, h);
        else if (!strncmp(line, "details ", 8)) { details = line + 8; for (auto& c : details) if (c == '|') c = '\n'; fs_details(p, details.c_str()); }
        else if (sscanf(line, "speed %d %d %d", &w, &h, &n) == 3) {
            std::vector<uint8_t> px((size_t)w * h * 4); FsTarget g = { px.data(), (uint32_t)w, (uint32_t)h, (uint32_t)w * 4, 4, 16, 8, 0 };
            auto s = std::chrono::steady_clock::now();
            for (int i = 0; i < n; i++) fs_frame(p, &g, 3000 + i * 40);
            printf("speed %dx%d %.1f ms a frame\n", w, h, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s).count() / n);
        }
        if (event) for (uint32_t c = 0; c < 64; c++) if (abs(fs_live(p, c, at) - before[c]) > 1) { printf("JUMP in number %u at %u: %d to %d\n", c, at, before[c], fs_live(p, c, at)); return 1; }
    }
    for (int i = 0; i < 64; i++) if (mem[len + i] != 0xA5) { printf("WROTE PAST THE MEMORY\n"); return 1; }
    free(mem);
    return 0;
}
