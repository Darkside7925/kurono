//  kurono os - the text on the screen, with its places (see uitext.h)
#include "uitext.h"
#include "font.h"
#include "desktop.h"
#include "window_manager.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../proc/scheduler.h"

namespace {
    const char* const DIR = "/system/tmp/.kui-text";      // /tmp/.kui-text for a program
    struct Item { short x, y, w, h; char s[96]; };
    const int MAX = 700;
    Item*  g_it = nullptr;
    int    g_n = 0;
    volatile int g_state = 0;            // 0 idle, 1 asked, 2.. recording, -1 done
    volatile uint32_t g_busy = 0;
    bool   g_on = false;

    bool same(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

    // the font engine hands every string over before it paints it; false = paint as always
    bool rec(int, int x, int y, float px, const char* s, uint32_t color, int w) {
        if (!s || !*s || (color >> 24 && (color >> 24) < 40) || g_n >= MAX) return false;
        bool ink = false;
        for (const char* q = s; *q; q++) if (*q != ' ') { ink = true; break; }
        if (!ink) return false;
        Item& t = g_it[g_n];
        t.h = (short)(px + 0.5f); t.x = (short)x; t.y = (short)(y - (int)(px * 0.8f)); t.w = (short)w;
        int k = 0;
        while (s[k] && k < (int)sizeof(t.s) - 1) { t.s[k] = s[k]; k++; }
        t.s[k] = 0;
        // a frame paints in several passes, and a label's shadow is the label a pixel away: each string once
        for (int i = g_n - 1; i >= 0; i--) {
            const int dx = g_it[i].x - t.x, dy = g_it[i].y - t.y;
            if (dx < 3 && dx > -3 && dy < 3 && dy > -3 && same(g_it[i].s, t.s)) { g_it[i].x = t.x; g_it[i].y = t.y; return false; }
        }
        g_n++;
        return false;
    }

    struct Out {
        char* b; int p, mx;
        void c(char ch) { if (p < mx - 1) { b[p++] = ch; b[p] = 0; } }
        void s(const char* t) { while (*t) c(*t++); }
        void q(const char* t) { c('"'); while (*t) { c(*t == '"' || *t == '\n' ? '\'' : *t); t++; } c('"'); }
        void n(int v) { if (v < 0) { c('-'); v = -v; } char d[12]; int k = 0; do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) c(d[--k]); }
        void at(int x, int y, int w, int h) { c(' '); n(x + w / 2); c(','); n(y + h / 2); c(' '); n(w); c('x'); n(h); c('\n'); }
    };

    // the window on top at a place, nullptr for the desktop
    Window* top_at(int x, int y) {
        Window* w = WindowManager::GetWindows(); Window* best = nullptr;
        for (int i = 0; i < WM_MAX_WINDOWS; i++) {
            if (w[i].state == WIN_CLOSED || w[i].state == WIN_MINIMIZED || !w[i].visible) continue;
            if (x < w[i].x || y < w[i].y || x >= w[i].x + w[i].w || y >= w[i].y + w[i].h) continue;
            if (!best || w[i].z_order > best->z_order) best = &w[i];
        }
        return best;
    }

    int num(const char*& p) { while (*p == ' ') p++; bool m = *p == '-'; if (m) p++; int v = 0; while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0'); return m ? -v : v; }

    // an app's own list: first line "pid w h title", then "kind x y w h text"
    bool app_list(Out& o, const Window& w, char* buf, int cap) {
        // names are copied out under the file system's lock: apps rename their file while this runs
        for (int at = 0;;) {
            KVFSEntry f; int next = 0;
            if (KVFS::ListNode(DIR, at, &f, 1, &next, nullptr, nullptr) <= 0 || next <= at) break;
            at = next;
            if (f.type != KVFS_FILE) continue;
            char path[96]; int k = 0;
            for (const char* q = DIR; *q; q++) path[k++] = *q;
            path[k++] = '/';
            for (int j = 0; f.name[j] && k < 94; j++) path[k++] = f.name[j];
            path[k] = 0;
            int n = KVFS::ReadFile(path, buf, (uint32_t)cap - 1);
            if (n <= 0) continue;
            buf[n] = 0;
            const char* p = buf;
            num(p); const int aw = num(p), ah = num(p);
            while (*p == ' ') p++;
            int t = 0; bool eq = true;
            while (p[t] && p[t] != '\n') { if (t < 63 && w.title[t] != p[t]) eq = false; t++; }
            if (!eq || (t < 63 && w.title[t]) || aw != w.content_w || ah != w.content_h) continue;
            p += t; if (*p) p++;
            while (*p) {
                const char kind = *p++;
                const int x = num(p), y = num(p), ww = num(p), hh = num(p);
                if (*p == ' ') p++;
                char s[160]; int m = 0;
                while (*p && *p != '\n') { if (m < 159) s[m++] = *p; p++; }
                s[m] = 0; if (*p) p++;
                const int cx = w.content_x + x + ww / 2, cy = w.content_y + y + hh / 2;
                if (cx < 0 || cy < 0 || cx >= Graphics::GetWidth() || cy >= Graphics::GetHeight() || top_at(cx, cy) != &w) continue;
                o.s(kind == 'b' ? "  box  " : "  text "); o.q(s); o.at(w.content_x + x, w.content_y + y, ww, hh);
            }
            return true;
        }
        return false;
    }
}

void UiText::Enable() {
    g_on = true;
    KVFS::Mkdirs(DIR);
    KVFS::Chmod(DIR, 0777);
}
bool UiText::Enabled() { return g_on; }

void UiText::GuiTurn() {
    const int st = g_state;
    if (st <= 0) return;
    if (st == 1) { g_n = 0; FontTTF::SetRecorder(rec); Graphics::MarkFullScreenDirty(); Graphics::MarkUIDirty(); g_state = 2; return; }
    // a turn without a frame between two calls is possible: go on until something was drawn
    if (g_n == 0 && st < 40) { Graphics::MarkFullScreenDirty(); Graphics::MarkUIDirty(); g_state = st + 1; return; }
    FontTTF::SetRecorder(nullptr);
    __atomic_store_n(&g_state, -1, __ATOMIC_RELEASE);
}

int UiText::List(char* out, int max) {
    Out o{out, 0, max};
    out[0] = 0;
    if (__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)) { o.s("busy\n"); return o.p; }
    if (!g_it) g_it = (Item*)KernelHeap::Alloc(sizeof(Item) * MAX);
    char* buf = (char*)KernelHeap::Alloc(64 * 1024);
    bool drawn = false;
    if (g_it && buf) {
        __atomic_store_n(&g_state, 1, __ATOMIC_RELEASE);
        Graphics::MarkUIDirty();
        const uint64_t t0 = Timer::GetRealMs64();
        while (!(drawn = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE) == -1) && Timer::GetRealMs64() - t0 < 8000) Scheduler::SleepMs(4);
        if (!drawn) { FontTTF::SetRecorder(nullptr); }
        g_state = 0;
    }
    if (!drawn) { o.s("the desktop does not draw\n"); if (buf) KernelHeap::Free(buf); g_busy = 0; return o.p; }
    Window* w = WindowManager::GetWindows();
    o.s("screen "); o.n(Graphics::GetWidth()); o.c('x'); o.n(Graphics::GetHeight());
    o.s(", every place is the middle of the thing: x,y then its size\n");
    static uint8_t used[MAX];
    for (int i = 0; i < g_n; i++) used[i] = 0;
    // windows from the top down
    int last = 0x7FFFFFFF;
    for (;;) {
        Window* b = nullptr;
        for (int i = 0; i < WM_MAX_WINDOWS; i++)
            if (w[i].state != WIN_CLOSED && w[i].visible && w[i].z_order < last && (!b || w[i].z_order > b->z_order)) b = &w[i];
        if (!b) break;
        last = b->z_order;
        o.s("window "); o.n(b->id); o.c(' '); o.q(b->title); if (b->focused) o.s(" focused");
        if (b->state == WIN_MINIMIZED) { o.s(" minimised\n"); continue; }
        if (b->state == WIN_MAXIMIZED) o.s(" maximised");
        o.c(' '); o.n(b->x); o.c(','); o.n(b->y); o.c(' '); o.n(b->w); o.c('x'); o.n(b->h); o.s(" (corner and size)\n");
        if (!app_list(o, *b, buf, 64 * 1024)) o.s("  (this program does not tell what it shows: use the picture)\n");
        for (int i = 0; i < g_n; i++) {
            const Item& t = g_it[i];
            const int cx = t.x + t.w / 2, cy = t.y + t.h / 2;
            if (used[i] || top_at(cx, cy) != b) continue;
            used[i] = 1;
            if (cy < b->content_y) continue;                       // its own title
            o.s("  text "); o.q(t.s); o.at(t.x, t.y, t.w, t.h);
        }
    }
    o.s("dock\n");
    for (int i = 0; i < 40; i++) {
        const char* nm; int x, y, sz; bool run;
        if (!Taskbar::DockThing(i, &nm, &x, &y, &sz, &run)) break;
        if (nm[0]) { o.s(run ? "  open " : "  tile "); o.q(nm); o.at(x, y, sz, sz); }
    }
    o.s("desktop and bars\n");
    for (int i = 0; i < g_n; i++) {
        const Item& t = g_it[i];
        if (used[i] || top_at(t.x + t.w / 2, t.y + t.h / 2)) continue;
        if (t.x + t.w < 0 || t.y + t.h < 0 || t.x >= Graphics::GetWidth() || t.y >= Graphics::GetHeight()) continue;
        o.s("  text "); o.q(t.s); o.at(t.x, t.y, t.w, t.h);
    }
    KernelHeap::Free(buf);
    __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    return o.p;
}

// end of file.
