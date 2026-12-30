// media_video.cpp: see media_video.h
#include "media_video.h"
#include <emmintrin.h>
#include <tmmintrin.h>   // used only behind a cpu check
#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>
#include "media_spawn.h"

namespace MpVideo {

static const int RING = 12;          // decoded frames waiting
static const int MAX_HELPERS = 8;

static pid_t     g_pid = -1;
static int       g_out = -1;
static int       g_wake[2] = { -1, -1 };
static pthread_t g_reader;
static bool      g_reading = false;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_room = PTHREAD_COND_INITIALIZER;
static uint8_t*  g_ring[RING];
static int       g_head, g_count;       // oldest frame and how many
static int64_t   g_first_index;         // the index of the oldest frame in the stream
static bool      g_eof, g_quit, g_got_any;
static int       g_sw, g_sh;            // the size of the decoded frames
static size_t    g_bytes;
static double    g_fps;
static int       g_base_ms;
static int64_t   g_shown_index = -1;
static uint32_t  g_shown, g_dropped, g_conv_us, g_conv_n, g_pipe_us, g_pipe_n;

static uint32_t now_us() {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000000ull + t.tv_nsec / 1000);
}

static void word(const char* at, char* out, int cap) {
    int i = 0;
    while (at[i] && at[i] != ' ' && at[i] != ',' && at[i] != '\n' && i < cap - 1) { out[i] = at[i]; i++; }
    out[i] = 0;
}

static bool parse(const char* text, Info* in) {
    memset(in, 0, sizeof(*in));
    const char* d = strstr(text, "Duration: ");
    int h = 0, m = 0, sec = 0, cs = 0;
    if (d && sscanf(d + 10, "%d:%d:%d.%d", &h, &m, &sec, &cs) == 4) in->dur_ms = ((h * 60 + m) * 60 + sec) * 1000 + cs * 10;
    const char* a = strstr(text, "Audio: ");
    if (a) word(a + 7, in->acodec, sizeof(in->acodec));
    // the first picture stream that is not a cover image
    for (const char* v = strstr(text, "Video: "); v; v = strstr(v + 7, "Video: ")) {
        const char* eol = strchr(v, '\n');
        const char* pic = strstr(v, "(attached pic)");
        if (pic && (!eol || pic < eol)) continue;
        word(v + 7, in->vcodec, sizeof(in->vcodec));
        for (const char* p = v; *p && p != eol; p++) {
            int w = 0, ht = 0;
            if (p[0] == ',' && p[1] == ' ' && sscanf(p + 2, "%dx%d", &w, &ht) == 2 && w > 0 && ht > 0) { in->w = w; in->h = ht; break; }
        }
        const char* f = strstr(v, " fps");
        if (f && (!eol || f < eol)) {
            const char* q = f;
            while (q > v && q[-1] != ' ') q--;
            word(q, in->fps, sizeof(in->fps));
        }
        if (strstr(text, "arib-std-b67")) in->hdr = 1;
        else if (strstr(text, "smpte2084")) in->hdr = 2;
        // phones film sideways and say so: ffmpeg turns the picture, so the size turns too
        const char* rot = strstr(v, "rotation of ");
        if (rot) {
            double deg = atof(rot + 12);
            if ((deg > 45 && deg < 135) || (deg < -45 && deg > -135) || deg > 225 || deg < -225) { int t = in->w; in->w = in->h; in->h = t; }
        }
        break;
    }
    return d != nullptr || in->acodec[0] || in->vcodec[0];
}

// one probe in flight: what ffmpeg says about a file is collected as it comes
struct Pending { pid_t pid; int fd; int n; char text[16384]; };

static bool probe_start(Pending* p, const char* path) {
    char* av[] = { (char*)"ffmpeg", (char*)"-nostdin", (char*)"-hide_banner", (char*)"-i", (char*)path, nullptr };
    p->n = 0;
    p->pid = mp_spawn(av, nullptr, &p->fd);
    return p->pid > 0;
}
// true when it has finished; false = ask again (a non blocking fd)
static bool probe_step(Pending* p) {
    for (;;) {
        ssize_t r = read(p->fd, p->text + p->n, sizeof(p->text) - 1 - (size_t)p->n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN) return false;
        if (r <= 0) break;
        p->n += (int)r;
        if (p->n >= (int)sizeof(p->text) - 1) p->n = 8192;   // chapters and tags can be long
    }
    p->text[p->n] = 0;
    if (strstr(p->text, "[media]") || !p->n) fprintf(stderr, "[media] probe said %d bytes: %.120s\n", p->n, p->text);
    close(p->fd);
    waitpid(p->pid, nullptr, 0);
    p->pid = 0;
    return true;
}

bool Probe(const char* path, Info* in) {
    static Pending p;
    memset(in, 0, sizeof(*in));
    if (!probe_start(&p, path)) return false;
    while (!probe_step(&p)) {}
    return parse(p.text, in);
}

static Pending g_bg;
bool LengthBusy() { return g_bg.pid > 0; }
bool LengthStart(const char* path) {
    if (g_bg.pid > 0 || !probe_start(&g_bg, path)) return false;
    fcntl(g_bg.fd, F_SETFL, O_NONBLOCK);
    return true;
}
bool LengthPoll(int* ms) {
    if (g_bg.pid <= 0 || !probe_step(&g_bg)) return false;
    Info in;
    parse(g_bg.text, &in);
    *ms = in.dur_ms;
    return true;
}

static pid_t g_thumb_pid;
static int   g_thumb_fd = -1;
bool ThumbBusy() { return g_thumb_pid > 0; }
bool ThumbStart(const char* path) {
    char* av[] = { (char*)"ffmpeg", (char*)"-nostdin", (char*)"-v", (char*)"error", (char*)"-ss", (char*)"0.5", (char*)"-i", (char*)path,
                   (char*)"-map", (char*)"0:V:0", (char*)"-frames:v", (char*)"1",
                   (char*)"-vf", (char*)"scale=48:27:force_original_aspect_ratio=decrease,pad=48:27:(ow-iw)/2:(oh-ih)/2",
                   (char*)"-pix_fmt", (char*)"bgra", (char*)"-f", (char*)"rawvideo", (char*)"pipe:1", nullptr };
    g_thumb_pid = mp_spawn(av, &g_thumb_fd, nullptr);
    if (g_thumb_pid <= 0) return false;
    fcntl(g_thumb_fd, F_SETFL, O_NONBLOCK);
    return true;
}
bool ThumbPoll(uint32_t* argb, bool* got) {
    // the whole picture fits in the pipe: collect it when the decoder is done
    if (g_thumb_pid <= 0 || waitpid(g_thumb_pid, nullptr, WNOHANG) == 0) return false;
    const size_t want = THUMB_W * THUMB_H * 4;
    size_t n = 0;
    while (n < want) {
        ssize_t r = read(g_thumb_fd, (uint8_t*)argb + n, want - n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(g_thumb_fd);
    g_thumb_fd = -1;
    g_thumb_pid = 0;
    *got = n == want;
    return true;
}

static bool in_list(const char* c, const char* list) {
    size_t n = strlen(c);
    for (const char* p = list; (p = strstr(p, c)); p += n)
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || !p[n])) return true;
    return false;
}
bool VideoCodecOk(const char* c) { return in_list(c, "h264 hevc mpeg4 mpeg2video mjpeg vp8 vp9 av1 png gif"); }
bool AudioCodecOk(const char* c) { return in_list(c, "aac aac_latm mp2 mp3 flac vorbis opus ac3 eac3 pcm_s16le pcm_s16be pcm_u8 pcm_s24le pcm_s24be "
                                                    "pcm_s32le pcm_s32be pcm_f32le pcm_f32be pcm_f64le pcm_alaw pcm_mulaw pcm_bluray pcm_dvd"); }

static void* reader(void*) {
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (g_count == RING && !g_quit) pthread_cond_wait(&g_room, &g_lock);
        int slot = (g_head + g_count) % RING;
        bool quit = g_quit;
        pthread_mutex_unlock(&g_lock);
        if (quit) break;
        size_t got = 0;
        uint32_t t0 = now_us();   // waiting for room is not counted
        while (got < g_bytes) {
            // in pieces: one huge read holds the kernel's linux lock while it copies
            size_t want = g_bytes - got;
            if (want > 262144) want = 262144;
            ssize_t r = read(g_out, g_ring[slot] + got, want);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            got += (size_t)r;
        }
        pthread_mutex_lock(&g_lock);
        g_pipe_us += now_us() - t0; g_pipe_n++;
        if (got == g_bytes) { g_count++; g_got_any = true; } else g_eof = true;
        bool stop = g_eof;
        pthread_mutex_unlock(&g_lock);
        char c = 1;
        if (write(g_wake[1], &c, 1) < 0) {}
        if (stop) break;
    }
    return nullptr;
}

static void make_tone(int hdr);

bool Start(const char* path, const Info& in, int at_ms, int max_w, int max_h, uint32_t bytes_per_s) {
    Stop();
    if (in.w <= 0 || in.h <= 0) return false;
    g_fps = atof(in.fps);
    if (g_fps < 1 || g_fps > 120) g_fps = 30;
    make_tone(in.hdr);
    // a phone's rate wobbles around 30 or 60: that average would drop or double frames all the time
    char rate[12];
    snprintf(rate, sizeof(rate), "%s", in.fps[0] ? in.fps : "30");
    if (g_fps > 28.5 && g_fps < 30.5 && strcmp(rate, "29.97")) { g_fps = 30; strcpy(rate, "30"); }
    if (g_fps > 57 && g_fps < 61 && strcmp(rate, "59.94")) { g_fps = 60; strcpy(rate, "60"); }
    // larger than the screen: let ffmpeg shrink it, the pipe and the conversion stay small
    g_sw = in.w; g_sh = in.h;
    if (g_sw > max_w) { g_sh = (int)((int64_t)g_sh * max_w / g_sw); g_sw = max_w; }
    if (g_sh > max_h) { g_sw = (int)((int64_t)g_sw * max_h / g_sh); g_sh = max_h; }
    // a raw picture is 1.5 bytes a pixel, many times a second
    double room = bytes_per_s / (1.5 * g_fps);
    if ((double)g_sw * g_sh > room) {
        double k = sqrt(room / ((double)g_sw * g_sh));
        g_sw = (int)(g_sw * k); g_sh = (int)(g_sh * k);
    }
    g_sw &= ~1; g_sh &= ~1;
    if (g_sw < 2 || g_sh < 2) return false;
    g_bytes = (size_t)g_sw * g_sh * 3 / 2;
    for (int i = 0; i < RING; i++) if (!(g_ring[i] = (uint8_t*)malloc(g_bytes))) return false;
    char ss[24], vf[96];
    snprintf(ss, sizeof(ss), "%d.%03d", at_ms / 1000, at_ms % 1000);
    // no scale step at all when the picture is taken as it is
    if (g_sw == (in.w & ~1) && g_sh == (in.h & ~1)) snprintf(vf, sizeof(vf), "fps=%s", rate);
    else snprintf(vf, sizeof(vf), "fps=%s,scale=%d:%d:flags=fast_bilinear", rate, g_sw, g_sh);
    char* av[] = { (char*)"ffmpeg", (char*)"-nostdin", (char*)"-v", (char*)"error",
                   (char*)"-threads", (char*)"4",   // decode ahead on the spare cpus; 8 was slower
                   (char*)"-ss", ss, (char*)"-i", (char*)path,
                   (char*)"-map", (char*)"0:V:0", (char*)"-an", (char*)"-sn", (char*)"-vf", vf,
                   (char*)"-pix_fmt", (char*)"yuv420p",
                   (char*)"-avioflags", (char*)"direct",   // a picture per write, not 32 kb pieces
                   (char*)"-f", (char*)"rawvideo", (char*)"pipe:1", nullptr };
    g_pid = mp_spawn(av, &g_out, nullptr);
    if (g_pid < 0) return false;
    if (g_wake[0] < 0 && pipe2(g_wake, O_CLOEXEC | O_NONBLOCK) != 0) return false;
    g_head = g_count = 0; g_first_index = 0; g_eof = g_quit = g_got_any = false;
    g_base_ms = at_ms; g_shown_index = -1; g_shown = g_dropped = 0;
    g_reading = pthread_create(&g_reader, nullptr, reader, nullptr) == 0;
    return g_reading;
}

void Stop() {
    // the reader may sit in read(): ending the decoder closes the pipe under it
    mp_end(g_pid);
    g_pid = -1;
    if (g_reading) {
        pthread_mutex_lock(&g_lock);
        g_quit = true;
        pthread_cond_broadcast(&g_room);
        pthread_mutex_unlock(&g_lock);
        pthread_join(g_reader, nullptr);
        g_reading = false;
    }
    if (g_out >= 0) { close(g_out); g_out = -1; }
    for (int i = 0; i < RING; i++) { free(g_ring[i]); g_ring[i] = nullptr; }
    g_count = 0; g_eof = false;
}

// hdr phone video on a normal screen: each channel from its hdr curve to srgb, bright parts
// rolled off (reinhard). the wider colours are left as they are.
static uint8_t g_tone[256];
static bool g_hdr;
static void make_tone(int hdr) {
    g_hdr = hdr != 0;
    for (int i = 0; i < 256 && hdr; i++) {
        double e = i / 255.0, nits;
        if (hdr == 1) nits = 1000.0 * pow(e <= 0.5 ? e * e / 3.0 : (exp((e - 0.55991073) / 0.17883277) + 0.28466892) / 12.0, 1.2);
        else {
            double p = pow(e, 1.0 / 78.84375), n = p - 0.8359375;
            nits = 10000.0 * pow((n > 0 ? n : 0) / (18.8515625 - 18.6875 * p), 1.0 / 0.1593017578125);
        }
        double x = nits / 203.0, y = x * (1.0 + x / 24.0) / (1.0 + x);
        if (y > 1) y = 1;
        double s = y <= 0.0031308 ? 12.92 * y : 1.055 * pow(y, 1.0 / 2.4) - 0.055;
        g_tone[i] = (uint8_t)(s * 255.0 + 0.5);
    }
}

// yuv 4:2:0 (bt.709, limited range) to argb at dw x dh, rows y0..y1. bilinear luma,
// nearest chroma
struct Job { const uint8_t* src; uint32_t* dst; int stride, dw, dh, y0, y1; };

// each source line is stretched to the output width once and kept (two of them), an output row
// mixes the two nearest and turns eight pixels at a time into argb (8.8 fixed point, bt.709
// limited range). ssse3 stretches eight pixels at a time when the source is not much wider.
static const int MAXW = 8184;
static uint32_t g_xstep;
static uint16_t g_sx0[MAXW / 8 + 1];              // first source byte of each group of eight
static uint8_t  g_shuf[MAXW / 8 + 1][16], g_wgt[MAXW / 8 + 1][16];
static bool     g_simd_x;
static int      g_tab_sw, g_tab_dw;

static void make_tables(int dw) {
    if (g_tab_sw == g_sw && g_tab_dw == dw) return;
    g_tab_sw = g_sw; g_tab_dw = dw;
    g_xstep = (uint32_t)(((uint64_t)(g_sw - 1) << 16) / (dw > 1 ? dw - 1 : 1));
    g_simd_x = __builtin_cpu_supports("ssse3") && g_xstep < (7u << 14);   // eight outputs inside 16 source bytes
    for (int g = 0; g < (dw + 7) / 8; g++) {
        uint32_t fx = (uint32_t)(g * 8) * g_xstep;
        g_sx0[g] = (uint16_t)(fx >> 16);
        for (int k = 0; k < 8; k++) {
            uint32_t p = fx + (uint32_t)k * g_xstep;
            int off = (int)(p >> 16) - g_sx0[g], w = (int)((p >> 9) & 127);
            g_shuf[g][2 * k] = (uint8_t)off; g_shuf[g][2 * k + 1] = (uint8_t)(off + 1);
            g_wgt[g][2 * k] = (uint8_t)(127 - w); g_wgt[g][2 * k + 1] = (uint8_t)w;
        }
    }
}

__attribute__((target("ssse3"))) static void stretch_simd(const uint8_t* src, uint8_t* out, int dw) {
    for (int g = 0; g < (dw + 7) / 8; g++) {
        __m128i p = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(src + g_sx0[g])), _mm_loadu_si128((const __m128i*)g_shuf[g]));
        __m128i v = _mm_maddubs_epi16(p, _mm_loadu_si128((const __m128i*)g_wgt[g]));
        v = _mm_srli_epi16(_mm_add_epi16(v, _mm_set1_epi16(64)), 7);
        _mm_storel_epi64((__m128i*)(out + g * 8), _mm_packus_epi16(v, v));
    }
}

static void stretch(const uint8_t* src, uint8_t* out, int dw) {
    static __thread uint8_t pad[MAXW + 32];
    if (dw == g_sw) { memcpy(out, src, (size_t)dw); return; }
    memcpy(pad, src, (size_t)g_sw);
    memset(pad + g_sw, src[g_sw - 1], 24);   // reading past the last pixel repeats it
    if (g_simd_x) { stretch_simd(pad, out, dw); return; }
    uint32_t fx = 0;
    for (int x = 0; x < dw; x++, fx += g_xstep) {
        int sx = (int)(fx >> 16), wx = (int)((fx >> 8) & 255);
        out[x] = (uint8_t)((pad[sx] * (256 - wx) + pad[sx + 1] * wx) >> 8);
    }
}

static void convert(const Job& j) {
    const uint8_t* Y = j.src;
    const uint8_t* U = Y + (size_t)g_sw * g_sh;
    const uint8_t* V = U + (size_t)(g_sw / 2) * (g_sh / 2);
    uint32_t ystep = (uint32_t)(((uint64_t)(g_sh - 1) << 16) / (j.dh > 1 ? j.dh - 1 : 1));
    static __thread uint8_t line[2][MAXW + 8], ly[MAXW + 8], lu[MAXW + 8], lv[MAXW + 8];
    int tag[2] = { -1, -1 }, cline = -1;
    const __m128i zero = _mm_setzero_si128();
    for (int y = j.y0; y < j.y1; y++) {
        uint32_t fy = (uint32_t)y * ystep;
        int sy = (int)(fy >> 16), sy1 = sy + 1 < g_sh ? sy + 1 : sy;
        int wy = (int)((fy >> 9) & 127);
        // the two lines live in the slot of their parity, so moving down one line keeps the other
        if (tag[sy & 1] != sy) { stretch(Y + (size_t)sy * g_sw, line[sy & 1], j.dw); tag[sy & 1] = sy; }
        if (tag[sy1 & 1] != sy1) { stretch(Y + (size_t)sy1 * g_sw, line[sy1 & 1], j.dw); tag[sy1 & 1] = sy1; }
        const uint8_t* a = line[sy & 1];
        const uint8_t* b = line[sy1 & 1];
        const uint8_t* lum = a;
        if (wy > 4) {
            const __m128i wb = _mm_set1_epi16((short)wy), wa = _mm_set1_epi16((short)(128 - wy));
            for (int x = 0; x < j.dw; x += 16) {
                __m128i p = _mm_loadu_si128((const __m128i*)(a + x)), q = _mm_loadu_si128((const __m128i*)(b + x));
                __m128i l = _mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(p, zero), wa), _mm_mullo_epi16(_mm_unpacklo_epi8(q, zero), wb));
                __m128i h = _mm_add_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(p, zero), wa), _mm_mullo_epi16(_mm_unpackhi_epi8(q, zero), wb));
                _mm_storeu_si128((__m128i*)(ly + x), _mm_packus_epi16(_mm_srli_epi16(l, 7), _mm_srli_epi16(h, 7)));
            }
            lum = ly;
        }
        if (sy / 2 != cline) {
            cline = sy / 2;
            const uint8_t* u = U + (size_t)cline * (g_sw / 2);
            const uint8_t* v = V + (size_t)cline * (g_sw / 2);
            uint32_t fx = 0;
            for (int x = 0; x < (j.dw + 1) / 2; x++, fx += g_xstep * 2) { int cx = (int)(fx >> 17); lu[x] = u[cx]; lv[x] = v[cx]; }
        }
        uint32_t* out = j.dst + (size_t)y * j.stride;
        const __m128i c16 = _mm_set1_epi16(16), c128 = _mm_set1_epi16(128);
        const __m128i ky = _mm_set1_epi16(1192), krv = _mm_set1_epi16(1836), kgu = _mm_set1_epi16(220), kgv = _mm_set1_epi16(544), kbu = _mm_set1_epi16(2164);
        int x = 0;
        for (; x + 8 <= j.dw; x += 8) {
            __m128i yy = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(lum + x)), zero);
            uint32_t u4, v4;
            memcpy(&u4, lu + x / 2, 4); memcpy(&v4, lv + x / 2, 4);
            __m128i uu = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)u4), zero);
            __m128i vv = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)v4), zero);
            uu = _mm_slli_epi16(_mm_sub_epi16(_mm_unpacklo_epi16(uu, uu), c128), 6);
            vv = _mm_slli_epi16(_mm_sub_epi16(_mm_unpacklo_epi16(vv, vv), c128), 6);
            yy = _mm_mulhi_epi16(_mm_slli_epi16(_mm_sub_epi16(yy, c16), 6), ky);
            __m128i r = _mm_adds_epi16(yy, _mm_mulhi_epi16(vv, krv));
            __m128i g = _mm_subs_epi16(yy, _mm_adds_epi16(_mm_mulhi_epi16(uu, kgu), _mm_mulhi_epi16(vv, kgv)));
            __m128i bl = _mm_adds_epi16(yy, _mm_mulhi_epi16(uu, kbu));
            __m128i bg = _mm_unpacklo_epi8(_mm_packus_epi16(bl, bl), _mm_packus_epi16(g, g));
            __m128i ra = _mm_unpacklo_epi8(_mm_packus_epi16(r, r), _mm_set1_epi8((char)255));
            _mm_storeu_si128((__m128i*)(out + x), _mm_unpacklo_epi16(bg, ra));
            _mm_storeu_si128((__m128i*)(out + x + 4), _mm_unpackhi_epi16(bg, ra));
        }
        for (; x < j.dw; x++) out[x] = 0xFF000000u;
        if (g_hdr) for (x = 0; x < j.dw; x++) {
            uint32_t p = out[x];
            out[x] = 0xFF000000u | ((uint32_t)g_tone[(p >> 16) & 255] << 16) | ((uint32_t)g_tone[(p >> 8) & 255] << 8) | g_tone[p & 255];
        }
    }
}

// helpers that stay: one job each per frame
static int g_helpers = -1;
static Job g_jobs[MAX_HELPERS];
static pthread_mutex_t g_jl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_jgo = PTHREAD_COND_INITIALIZER, g_jdone = PTHREAD_COND_INITIALIZER;
static uint32_t g_jgen;
static int g_jleft;

static void* helper(void* p) {
    int me = (int)(intptr_t)p;
    uint32_t seen = 0;
    for (;;) {
        pthread_mutex_lock(&g_jl);
        while (g_jgen == seen) pthread_cond_wait(&g_jgo, &g_jl);
        seen = g_jgen;
        Job j = g_jobs[me];
        pthread_mutex_unlock(&g_jl);
        convert(j);
        pthread_mutex_lock(&g_jl);
        if (--g_jleft == 0) pthread_cond_signal(&g_jdone);
        pthread_mutex_unlock(&g_jl);
    }
    return nullptr;
}

static void scale(const uint8_t* src, uint32_t* dst, int stride, int dw, int dh) {
    if (dw > MAXW || g_sw > MAXW) return;
    make_tables(dw);
    if (g_helpers < 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN) - 1;   // one stays with the window
        int want = n > MAX_HELPERS ? MAX_HELPERS : n < 1 ? 1 : (int)n;
        g_helpers = 0;
        for (int i = 1; i < want; i++) {
            pthread_t t;
            if (pthread_create(&t, nullptr, helper, (void*)(intptr_t)(g_helpers)) != 0) break;
            pthread_detach(t);
            g_helpers++;
        }
        fprintf(stderr, "[media] %ld cpus, %d conversion threads\n", sysconf(_SC_NPROCESSORS_ONLN), g_helpers + 1);
    }
    int parts = g_helpers + 1;
    pthread_mutex_lock(&g_jl);
    for (int i = 0; i < g_helpers; i++) g_jobs[i] = { src, dst, stride, dw, dh, dh * i / parts, dh * (i + 1) / parts };
    g_jleft = g_helpers;
    g_jgen++;
    pthread_cond_broadcast(&g_jgo);
    pthread_mutex_unlock(&g_jl);
    convert({ src, dst, stride, dw, dh, dh * g_helpers / parts, dh });
    pthread_mutex_lock(&g_jl);
    while (g_jleft) pthread_cond_wait(&g_jdone, &g_jl);
    pthread_mutex_unlock(&g_jl);
}

static int64_t pts_ms(int64_t index) { return g_base_ms + (int64_t)(index * 1000.0 / g_fps); }

void Drain() { if (g_wake[0] >= 0) { char tmp[64]; while (read(g_wake[0], tmp, sizeof(tmp)) > 0) {} } }
void Costs(Cost* c) {
    pthread_mutex_lock(&g_lock);
    c->convert_us = g_conv_us; c->convert_n = g_conv_n; c->pipe_us = g_pipe_us; c->frames_in = g_pipe_n;
    g_conv_us = g_conv_n = g_pipe_us = g_pipe_n = 0;
    pthread_mutex_unlock(&g_lock);
}

static int g_due_slot = -1;

bool Due(int clock_ms, int dw, int dh, int* ow, int* oh, bool* new_one) {
    Drain();
    if (!g_reading || dw < 2 || dh < 2 || dw > MAXW) return false;
    // fit, keeping the shape
    int w = dw, h = (int)((int64_t)dw * g_sh / g_sw);
    if (h > dh) { h = dh; w = (int)((int64_t)dh * g_sw / g_sh); }
    pthread_mutex_lock(&g_lock);
    // the screen beats at its own pace: one that has been shown gives way as soon as the next is
    // due, one that has not is only given up when it is a frame and a half late
    int slack = (int)(1500.0 / g_fps);
    while (g_count > 1 && pts_ms(g_first_index + 1) <= clock_ms + 4 &&
           (g_first_index == g_shown_index || pts_ms(g_first_index + 1) + slack <= clock_ms)) {
        if (g_first_index != g_shown_index) g_dropped++;
        g_head = (g_head + 1) % RING; g_count--; g_first_index++;
        pthread_cond_signal(&g_room);
    }
    bool have = g_count > 0;
    g_due_slot = have ? g_head : -1;
    int64_t index = g_first_index;
    pthread_mutex_unlock(&g_lock);
    if (!have) return false;
    *new_one = index != g_shown_index && (pts_ms(index) <= clock_ms + 4 || g_shown_index < 0);
    *ow = w; *oh = h;
    return true;
}

// the reader never writes a slot that is still counted
void Draw(uint32_t* dst, int stride_px, int ow, int oh) {
    if (g_due_slot < 0) return;
    uint32_t t0 = now_us();
    scale(g_ring[g_due_slot], dst, stride_px, ow, oh);
    g_conv_us += now_us() - t0; g_conv_n++;
    if (g_first_index != g_shown_index) g_shown++;
    g_shown_index = g_first_index;
}

int NextDueMs(int clock_ms) {
    int64_t d = pts_ms(g_shown_index + 1) - clock_ms;
    return d < 1 ? 1 : d > 100 ? 100 : (int)d;
}

bool Ended() {
    pthread_mutex_lock(&g_lock);
    bool r = g_eof && g_count <= 1 && g_shown_index >= g_first_index;
    pthread_mutex_unlock(&g_lock);
    return r;
}
bool Failed() {
    pthread_mutex_lock(&g_lock);
    bool r = g_eof && !g_got_any;
    pthread_mutex_unlock(&g_lock);
    return r;
}
int  WakeFd() { return g_wake[0]; }
void Stats(uint32_t* shown, uint32_t* dropped) { *shown = g_shown; *dropped = g_dropped; }
int LagMs(int clock_ms) { return g_shown_index < 0 ? 0 : (int)(clock_ms - pts_ms(g_shown_index)); }

}  // namespace MpVideo

// end of file.
