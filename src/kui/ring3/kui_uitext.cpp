//  kui_uitext.cpp: what text an app shows (see kui_uitext.h)
#include "../kui_uitext.h"
#include "kui_rec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

namespace kui {
namespace uitext {

bool g_on = false;

namespace {
struct R { int x0, y0, x1, y1; };
struct T { R r; int at; };
const int NT = 600, NB = 500, CAP = 48 * 1024;
int g_sw = -1;                           // -1 not looked yet
T* g_t; R* g_b; char* g_s; char* g_o; int g_nt, g_nb, g_sn, g_w, g_h;
R g_win;
struct Last { unsigned long long h; } g_last[8];

R cut(R a, R b) { R r = { a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1 }; return r; }
// an app that is not written down paints only what changed, and its clip is that part: the window's edge counts there
R clip() {
    if (!rec::On()) return g_win;
    const rec::Box b = rec::ClipNow();
    return cut(g_win, R{ b.x0, b.y0, b.x1, b.y1 });
}
}

void Begin(int w, int h) {
    if (g_sw < 0) {
        g_sw = access("/tmp/.kui-text", F_OK) == 0;
        if (g_sw) {
            g_t = (T*)malloc(sizeof(T) * NT); g_b = (R*)malloc(sizeof(R) * NB); g_s = (char*)malloc(CAP); g_o = (char*)malloc(CAP * 2);
            if (!g_t || !g_b || !g_s || !g_o) g_sw = 0;
        }
    }
    g_on = g_sw == 1;
    if (!g_on) return;
    g_nt = g_nb = g_sn = 0; g_w = w; g_h = h;
    g_win = R{ 0, 0, w, h };
}

void Text(int x, int y, int w, int h, const char* s) {
    const char* q = s;
    while (*q == ' ') q++;
    if (!*q || g_nt >= NT) return;
    R r = cut(R{ x, y, x + w, y + h }, clip());
    // most of it hidden: not something to click on
    if (r.x1 - r.x0 < w / 2 || r.y1 - r.y0 < h / 2) return;
    int n = (int)strlen(s); if (n > 150) n = 150;
    if (g_sn + n + 1 > CAP) return;
    g_t[g_nt].r = r; g_t[g_nt].at = g_sn; g_nt++;
    memcpy(g_s + g_sn, s, (size_t)n); g_s[g_sn + n] = 0; g_sn += n + 1;
}

void Box(int x, int y, int w, int h) {
    if (g_nb >= NB || w < 16 || h < 14 || h > 84 || w * 10 > g_w * 9) return;      // buttons, rows and fields, no panels
    R r = cut(R{ x, y, x + w, y + h }, clip());
    if (r.x1 - r.x0 >= w / 2 && r.y1 - r.y0 >= h / 2) g_b[g_nb++] = r;
}

void End(int slot, const char* title) {
    if (!g_on) return;
    g_on = false;
    if (slot < 0 || slot >= 8) return;
    int p = snprintf(g_o, 200, "%d %d %d %s\n", (int)getpid(), g_w, g_h, title ? title : "");
    static int own[NT];
    for (int i = 0; i < g_nt; i++) {
        const R& t = g_t[i].r;
        const int cx = (t.x0 + t.x1) / 2, cy = (t.y0 + t.y1) / 2;
        long best = 0; own[i] = -1;
        for (int b = 0; b < g_nb; b++) {
            const R& q = g_b[b];
            if (cx < q.x0 || cx >= q.x1 || cy < q.y0 || cy >= q.y1 || t.x0 < q.x0 - 2 || t.x1 > q.x1 + 2) continue;
            long a = (long)(q.x1 - q.x0) * (q.y1 - q.y0);
            if (own[i] < 0 || a < best) { own[i] = b; best = a; }
        }
        // several boxes at one place (fill, outline): the same one for all texts in it
        if (own[i] >= 0) for (int b = 0; b < own[i]; b++) if (!memcmp(&g_b[b], &g_b[own[i]], sizeof(R))) { own[i] = b; break; }
    }
    auto put = [&](char kind, const R& r) { p += snprintf(g_o + p, 64, "%c %d %d %d %d ", kind, r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0); };
    for (int i = 0; i < g_nt && p < CAP * 2 - 2048; i++) {
        if (own[i] == -2) continue;
        if (own[i] < 0) { put('t', g_t[i].r); p += snprintf(g_o + p, 200, "%s\n", g_s + g_t[i].at); continue; }
        const int b = own[i];
        put('b', g_b[b]);
        int n = 0;
        for (int k = i; k < g_nt && n < 6; k++) if (own[k] == b) { p += snprintf(g_o + p, 200, n ? " | %s" : "%s", g_s + g_t[k].at); own[k] = -2; n++; }
        g_o[p++] = '\n';
    }
    unsigned long long h = 1469598103934665603ull;
    for (int i = 0; i < p; i++) { h ^= (unsigned char)g_o[i]; h *= 1099511628211ull; }
    if (h == g_last[slot].h) return;
    g_last[slot].h = h;
    char path[64], tmp[72];
    snprintf(path, sizeof(path), "/tmp/.kui-text/%d.%d", (int)getpid(), slot);
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    ssize_t r = write(fd, g_o, (size_t)p);
    close(fd);
    if (r == p) rename(tmp, path);
}

}  // namespace uitext
}  // namespace kui

// end of file.
