// kui_r3_text.cpp: text, fonts, theme and small services for the ring-3 kui backend
// the kernel's own ui/font.cpp and third_party/stb_truetype_glue.cpp are compiled unchanged into the
// ring-3 program; this file gives them the three kernel things they call (KernelHeap, SerialLogger,
// Graphics::BlendPixel / FillRect), pointed at the kui canvas being drawn. same rasterizer, same gamma,
// same layout: the text is the kernel's text, pixel for pixel.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <pthread.h>
#include "../kui_internal.h"
#include "../kui_flags.h"
#include "../kui_uitext.h"
#include "kui_rec.h"
#include "../../kernel/heap.h"
#include "../../drivers/serial.h"
#include "../../drivers/graphics.h"
#include "../../ui/font.h"
#include "../../ui/emoji.h"

// the c++ runtime pieces a -nostdlib++ static program needs

void* operator new(size_t n) { void* p = malloc(n ? n : 1); if (!p) abort(); return p; }
void* operator new[](size_t n) { void* p = malloc(n ? n : 1); if (!p) abort(); return p; }
void operator delete(void* p) noexcept { free(p); }
void operator delete[](void* p) noexcept { free(p); }
void operator delete(void* p, size_t) noexcept { free(p); }
void operator delete[](void* p, size_t) noexcept { free(p); }
extern "C" void __cxa_pure_virtual() { abort(); }

// kernel names font.cpp and the stb glue use

void* KernelHeap::Alloc(size_t n) { return malloc(n); }
void* KernelHeap::Realloc(void* p, size_t n) { return realloc(p, n); }
void  KernelHeap::Free(void* p) { free(p); }

static bool g_debug = false;
void SerialLogger::Log(const char* s) { if (g_debug && s) fputs(s, stderr); }
void SerialLogger::LogDec(int v) { if (g_debug) fprintf(stderr, "%d", v); }

static kui::raster::Target* g_text_target = nullptr;   // set around every text draw

// FontTTF blends a glyph straight into the buffer when it knows it, the same arithmetic the kernel uses;
// without it every lit pixel is a BlendPixel call.
static void r3_text_target(uint32_t** buf, size_t* pitch_px, int* x0, int* y0, int* x1, int* y1) {
    kui::raster::Target* t = g_text_target;
    if (!t || !t->px) return;
    *buf = t->px; *pitch_px = (size_t)t->pitch;
    *x0 = t->x0; *y0 = t->y0; *x1 = t->x1; *y1 = t->y1;
}

// a string while the frame is written down; painted later with g_text_target set again
static bool r3_text_record(int face, int x, int y, float px, const char* s, uint32_t color, int w) {
    kui::raster::Target* t = g_text_target;
    if (!t || !t->rec) return false;
    if (!s || !s[0]) return true;
    if (kui::uitext::g_on) kui::uitext::Text(x, y - (int)(px * 0.95f), w, (int)(px * 1.2f), s);
    const int i[] = { face, x, y, (int)color }; const float f[] = { px };
    kui::rec::Custom([](kui::raster::Target& t, const int* i, const float* f, const void* p) {
        kui::raster::Target* was = g_text_target; g_text_target = &t;
        FontTTF::PaintFace(i[0], i[1], i[2], f[0], (const char*)p, (uint32_t)i[3]);
        g_text_target = was;
    }, kui::rec::Box{ x - (int)px, y - (int)(px * 1.5f) - 2, x + w + (int)px, y + (int)px + 2 }, i, 4, 4, f, 1, 0, s, (uint32_t)strlen(s) + 1);
    return true;
}

namespace kui {
namespace bk {
void SetTextTarget(raster::Target* t) { g_text_target = t; }
}
}

void Graphics::BlendPixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (g_text_target) kui::raster::BlendPixel(*g_text_target, x, y, r, g, b, a);
}
void Graphics::FillRect(int x, int y, int w, int h, uint32_t color) {
    if (g_text_target) kui::raster::FillRect(*g_text_target, x, y, w, h, color);
}
bool Graphics::ClipRegionOn() { return false; }
bool Graphics::ClipRegionHit(int, int) { return true; }
bool Graphics::ClipRegionIntersects(int, int, int, int) { return true; }

namespace kui {

// misc

void* Alloc(size_t n) { return malloc(n); }
void  Free(void* p) { free(p); }
bool  IsRing3() { return true; }
uint32_t NowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}
void Log(const char* tag, const char* msg) {
    fprintf(stderr, "[kui] %s: %s\n", tag ? tag : "?", msg ? msg : "");
}

static void* load_file(const char* path, size_t* out_n) {
    *out_n = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return nullptr;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size <= 0) { close(fd); return nullptr; }
    size_t n = (size_t)st.st_size;
    uint8_t* p = (uint8_t*)malloc(n);
    size_t got = 0;
    while (p && got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (!p || got != n) { free(p); return nullptr; }
    *out_n = n;
    return p;
}

// theme: /system/run/kui/theme, written by the kernel (key=hex per line)

static Theme g_theme;
static bool g_theme_ok = false;

static void theme_defaults() {
    g_theme.appearance = Appearance::Dark;
    g_theme.style = Style::Modern;
    g_theme.minimal_icons = false;
    g_theme.reduced_motion = false;
    g_theme.high_contrast = false;
    g_theme.ui_scale = 100;
    // MDraw::Pal's dark palette and default accent
    g_theme.pal.panel = 0xFF2A2B33; g_theme.pal.panel2 = 0xFF22232A; g_theme.pal.line = 0xFFFFFFFF;
    g_theme.pal.text = 0xFFF2F3F8; g_theme.pal.text2 = 0xFF9A9CA8; g_theme.pal.hover = 0xFF0A84FF;
    g_theme.pal.danger = 0xFFFF6B61; g_theme.pal.accent = 0xFF0A84FF; g_theme.pal.dark = true;
}

static const char* theme_path() {
    const char* p = getenv("KUI_THEME");
    return (p && p[0]) ? p : "/system/run/kui/theme";
}

// re-read the theme; true when it changed
int g_kbd_layout = 0;   // index into the kernel's layout list, 0 = us
bool ThemeReload() {
    Theme old = g_theme;
    bool had = g_theme_ok;
    if (!g_theme_ok) theme_defaults();
    g_theme_ok = true;
    size_t n = 0;
    char* b = (char*)load_file(theme_path(), &n);
    if (b) {
        for (size_t i = 0; i < n; ) {
            size_t e = i;
            while (e < n && b[e] != '\n') e++;
            char key[24]; size_t k = 0;
            size_t j = i;
            while (j < e && b[j] != '=' && k < sizeof(key) - 1) key[k++] = b[j++];
            key[k] = 0;
            uint32_t v = 0;
            if (j < e && b[j] == '=') {
                for (j++; j < e; j++) {
                    char c = b[j];
                    int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
                    if (d < 0) break;
                    v = (v << 4) | (uint32_t)d;
                }
                if (!strcmp(key, "dark")) { g_theme.pal.dark = v != 0; g_theme.appearance = v ? Appearance::Dark : Appearance::Light; }
                else if (key[0] == 'a' && key[1] == '_') {
                    static const char* const app[] = { "win", "win2", "card", "hover", "sel", "line", "text", "text2", "accent", "accent_ink", "focus", "ok", "danger", "term_bg", "term_text", "term_hi" };
                    static_assert(sizeof(g_theme.app) == 4 * sizeof(app) / sizeof(*app));
                    for (unsigned a = 0; a < sizeof(app) / sizeof(*app); ++a)
                        if (!strcmp(key + 2, app[a])) ((uint32_t*)&g_theme.app)[a] = v;
                }
                else if (!strcmp(key, "modern")) g_theme.style = v ? Style::Modern : Style::Classic;
                else if (!strcmp(key, "tile_generation")) g_theme.tile_generation = v;
                else if (!strcmp(key, "tile_style")) g_theme.tiles.style = v;
                else if (!strcmp(key, "tile_edge")) g_theme.tiles.edge = v;
                else if (!strcmp(key, "tile_card")) g_theme.tiles.card = v;
                else if (!strcmp(key, "tile_text")) g_theme.tiles.text = v;
                else if (!strcmp(key, "tile_focus")) g_theme.tiles.focus = v;
                else if (!strcmp(key, "tile_ink")) g_theme.tiles.ink = v;
                else if (k == 4 && key[3] >= '0' && key[3] <= '7') {
                    if (!strncmp(key,"app",3)) g_theme.tiles.apps[key[3]-'0'] = v;
                    if (!strncmp(key,"ink",3)) g_theme.tiles.glyph[key[3]-'0'] = v;
                }
                else if (!strcmp(key, "minimal_icons")) g_theme.minimal_icons = v != 0;
                else if (!strcmp(key, "reduced_motion")) g_theme.reduced_motion = v != 0;
                else if (!strcmp(key, "high_contrast")) g_theme.high_contrast = v != 0;
                else if (!strcmp(key, "ui_scale")) g_theme.ui_scale = (int)v;
                else if (!strcmp(key, "kbd")) g_kbd_layout = (int)v;
                else if (!strcmp(key, "panel")) g_theme.pal.panel = v;
                else if (!strcmp(key, "panel2")) g_theme.pal.panel2 = v;
                else if (!strcmp(key, "line")) g_theme.pal.line = v;
                else if (!strcmp(key, "text")) g_theme.pal.text = v;
                else if (!strcmp(key, "text2")) g_theme.pal.text2 = v;
                else if (!strcmp(key, "hover")) g_theme.pal.hover = v;
                else if (!strcmp(key, "danger")) g_theme.pal.danger = v;
                else if (!strcmp(key, "accent")) g_theme.pal.accent = v;
            }
            i = e + 1;
        }
        free(b);
    }
    // the classic style draws the 8x16 font even with faces loaded, like the kernel
    FontTTF::SetActive(g_theme.style == Style::Modern);
    return !had || memcmp(&old, &g_theme, sizeof(Theme)) != 0;
}

const Theme& CurrentTheme() {
    if (!g_theme_ok) ThemeReload();
    return g_theme;
}

// fonts

static bool g_fonts_tried = false;

// the thread that reads the emoji packs and unpacks pictures, so drawing never does
static pthread_mutex_t g_em_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_em_cond = PTHREAD_COND_INITIALIZER;
static int g_em_kicked = 0, g_em_thread = 0;
static void* emoji_worker(void*) {
    for (;;) {
        pthread_mutex_lock(&g_em_lock);
        while (!g_em_kicked) pthread_cond_wait(&g_em_cond, &g_em_lock);
        g_em_kicked = 0;
        pthread_mutex_unlock(&g_em_lock);
        while (Emoji::Work()) {}
    }
    return nullptr;
}
static void emoji_kick() {
    pthread_mutex_lock(&g_em_lock);
    if (!g_em_thread) {
        pthread_t t;
        g_em_thread = pthread_create(&t, nullptr, emoji_worker, nullptr) == 0 ? 1 : -1;
    }
    g_em_kicked = 1;
    pthread_cond_signal(&g_em_cond);
    pthread_mutex_unlock(&g_em_lock);
}
static uint32_t emoji_clock() { return NowMs(); }
bool EmojiTick(bool* pending) {
    static uint32_t seen = 0;
    *pending = Emoji::Pending();
    const uint32_t gen = Emoji::Generation();
    const bool changed = gen != seen || *pending;
    seen = gen;
    return changed;
}

// the emoji and fallback packs, published by the kernel next to the ui fonts
static bool pack_read(int which, uint64_t off, void* dst, uint32_t len) {
    static int fd[2] = { -2, -2 };
    int i = which == Emoji::PAK_EMOJI ? 0 : 1;
    if (fd[i] == -2)
        fd[i] = open(i ? "/system/share/fonts/kurono/FALLBK.PAK" : "/system/share/fonts/kurono/EMOJI.PAK",
                     O_RDONLY | O_CLOEXEC);
    if (fd[i] < 0) return false;
    uint32_t got = 0;
    while (got < len) {
        ssize_t r = pread(fd[i], (char*)dst + got, len - got, (off_t)(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        got += (uint32_t)r;
    }
    return true;
}

void FontsLoad() {
    if (g_fonts_tried) return;
    g_fonts_tried = true;
    g_debug = getenv("KUI_DEBUG") != nullptr;
    Emoji::SetReader(pack_read);
    Emoji::SetWorker(emoji_kick, emoji_clock);
    size_t n = 0;
    void* reg = load_file("/system/share/fonts/kurono/Inter-Regular.otf", &n);
    if (reg) FontTTF::Init((const uint8_t*)reg, (int)n);
    void* bold = load_file("/system/share/fonts/kurono/Inter-SemiBold.otf", &n);
    if (bold) FontTTF::InitBold((const uint8_t*)bold, (int)n);
    void* mono = load_file("/system/share/fonts/kurono/DejaVuSansMono.ttf", &n);
    if (mono) FontTTF::InitMono((const uint8_t*)mono, (int)n);
    if (!reg) Log("kui", "no ui font (/system/share/fonts/kurono), using the 8x16 font");
    if (!(kui_flags() & KF_SLOWTEXT)) FontTTF::SetTarget(r3_text_target);
    FontTTF::SetRecorder(r3_text_record);
    CurrentTheme();
    FontTTF::SetActive(g_theme.style == Style::Modern);
}

}  // namespace kui

extern "C" int tt_ascent_face(int face, float pixel_height);

namespace kui {
namespace bk {

// Face::Display / DisplayBold: red hat display Black and Bold, loaded on first use (apps that draw no headline never
// read them) into the glue's face slots 3 and 4; -1 = file missing, the caller draws semibold Inter
static int display_face(Face f) {
    static bool tried = false;
    if (!tried) {
        tried = true;
        FontsLoad();
        size_t n = 0;
        void* blk = load_file("/system/share/fonts/kurono/RedHatDisplay-Black.otf", &n);
        if (blk) FontTTF::InitFace(3, (const uint8_t*)blk, (int)n);
        void* bld = load_file("/system/share/fonts/kurono/RedHatDisplay-Bold.otf", &n);
        if (bld) FontTTF::InitFace(4, (const uint8_t*)bld, (int)n);
    }
    int fc = f == Face::Display ? 3 : 4;
    return FontTTF::HasFace(fc) ? fc : -1;
}

bool FontsOk() { FontsLoad(); return FontTTF::ok; }

int TextWidth(Face f, float px, const char* s) {
    FontsLoad();
    switch (f) {
    case Face::SansBold:   return FontTTF::MeasureText(px, s, true);
    case Face::Mono:       return FontTTF::MeasureMono(px, s);
    case Face::Bitmap8x16: return raster::Bitmap8x16Width(px, s, 1 << 30);
    case Face::Display: case Face::DisplayBold: {
        int fc = display_face(f);
        return fc >= 0 ? FontTTF::MeasureFaceText(fc, px, s) : FontTTF::MeasureText(px, s, true);
    }
    default:               return FontTTF::MeasureText(px, s, false);
    }
}

int TextAscent(Face f, float px) {
    FontsLoad();
    if (!FontTTF::ok || f == Face::Bitmap8x16) return 0;
    if (f == Face::Mono) return tt_ascent_face(FontTTF::HasMono() ? 2 : 0, px);
    if (f == Face::Display || f == Face::DisplayBold) {
        int fc = display_face(f);
        return fc >= 0 ? FontTTF::AscentFaceText(fc, px) : FontTTF::Ascent(px, true);
    }
    return FontTTF::Ascent(px, f == Face::SansBold);
}

int TextDraw(Canvas::Impl& ci, int ax, int atop, Face f, float px, const char* s, Color c) {
    FontsLoad();
    raster::Target* prev = g_text_target;
    g_text_target = &ci.t;
    int adv;
    switch (f) {
    case Face::SansBold:   adv = FontTTF::DrawText(ax, atop, px, s, c, true); break;
    case Face::Mono:       adv = FontTTF::DrawMono(ax, atop, px, s, c); break;
    case Face::Bitmap8x16: adv = raster::Bitmap8x16(ci.t, ax, atop, px, s, 1 << 30, c); break;
    case Face::Display: case Face::DisplayBold: {
        int fc = display_face(f);
        adv = fc >= 0 ? FontTTF::DrawFaceText(fc, ax, atop, px, s, c) : FontTTF::DrawText(ax, atop, px, s, c, true);
        break;
    }
    default:               adv = FontTTF::DrawText(ax, atop, px, s, c, false); break;
    }
    g_text_target = prev;
    return adv;
}

static uint8_t* g_icons = nullptr;
static size_t g_icons_n = 0;
static bool g_icons_tried = false;

const uint8_t* IconBlob(size_t* n) {
    if (!g_icons_tried) {
        g_icons_tried = true;
        g_icons = (uint8_t*)load_file("/system/share/kurono/modern_icons.bin", &g_icons_n);
    }
    *n = g_icons_n;
    return g_icons;
}

}  // namespace bk

// clipboard lives in kui_wayland.cpp (the compositor data device)

// files through the linux abi

namespace Fs {
int ReadFile(const char* p, void* buf, int max) {
    int fd = open(p, O_RDONLY);
    if (fd < 0) return -1;
    int got = 0;
    while (got < max) {
        ssize_t r = read(fd, (char*)buf + got, (size_t)(max - got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (int)r;
    }
    close(fd);
    return got;
}
bool WriteFile(const char* p, const void* d, int len) {
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    int put = 0;
    while (put < len) {
        ssize_t r = write(fd, (const char*)d + put, (size_t)(len - put));
        if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (r <= 0) break;
        put += (int)r;
    }
    close(fd);
    return put == len;
}
int  FileSize(const char* p) { struct stat st; return stat(p, &st) == 0 ? (int)st.st_size : -1; }
bool Exists(const char* p) { struct stat st; return stat(p, &st) == 0; }
bool IsDir(const char* p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
bool Mkdirs(const char* p) {
    char b[256];
    size_t n = strlen(p);
    if (n >= sizeof(b)) return false;
    memcpy(b, p, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (b[i] == '/' || b[i] == 0) {
            char c = b[i]; b[i] = 0;
            if (mkdir(b, 0755) < 0 && errno != EEXIST) return false;
            b[i] = c;
        }
    }
    return true;
}
bool Remove(const char* p) { return IsDir(p) ? rmdir(p) == 0 : unlink(p) == 0; }
bool Rename(const char* a, const char* b) { return rename(a, b) == 0; }
int  ListDir(const char* p, DirEntry* out, int max) {
    DIR* d = opendir(p);
    if (!d) return -1;
    int n = 0;
    struct dirent* e;
    while (n < max && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        strncpy(out[n].name, e->d_name, 63); out[n].name[63] = 0;
        char full[512];
        snprintf(full, sizeof(full), "%s/%s", p, e->d_name);
        struct stat st;
        bool ok = stat(full, &st) == 0;
        out[n].dir = ok ? S_ISDIR(st.st_mode) : (e->d_type == DT_DIR);
        out[n].size = ok ? (uint32_t)st.st_size : 0;
        n++;
    }
    closedir(d);
    return n;
}
}

}  // namespace kui

// end of file.
