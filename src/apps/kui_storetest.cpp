// kui_storetest.cpp: the test card for the store's toolkit additions
// ring-3 only (the kernel launch entry just says so). boot with kurono.kuitest=store: a window that draws a colour wash from
// a decoded icon, display-font headlines, rounded scaled JPEGs, gradients with alpha at both ends, a vertical page scroller
// and a horizontal screenshot strip, and runs the decoder self test (kui::img::Selftest) with its verdict on screen and on
// the serial log: "[kuitest] ..." lines.
#include "../kui/kui.h"
#include "../kui/kui_image.h"
#include "../kui/kui_scroll.h"
#include "kui_storetest_data.h"

namespace {

using namespace kui;

struct Card : AppHandler {
    img::Image icon{}, shot{}, prog{}, shot_small{}, cached{};
    uint32_t dominant = 0xFF808080, average = 0xFF808080, wash = 0xFF202020;
    bool washed_dark = true;
    Scroller vs, hs;
    int strip_y = 0, strip_h = 0, view_w = 0, view_h = 0;
    char report[1200];
    int fails = -1, step = 0;
    int cache_ok = 0;
    uint32_t t_dec = 0, t_start = 0;

    void OnCreate(Window& w) override {
        uint32_t t0 = NowMs();
        bool a = img::Decode(k_png_icon, sizeof(k_png_icon), &icon);
        bool b = img::Decode(k_jpg_shot, sizeof(k_jpg_shot), &shot);
        bool c = img::Decode(k_jpg_prog, sizeof(k_jpg_prog), &prog);
        t_dec = NowMs() - t0;
        if (a) { dominant = img::DominantColor(icon); average = img::AverageColor(icon); }
        if (b) img::Resize(shot, 336, 210, &shot_small);
        // the disk cache: a downloaded screenshot goes in, comes back decoded
        if (img::CacheOpen("/home/user/.cache/kurono/kuitest", 2u << 20)) {
            img::CachePut("https://store.example/shots/krita-1.jpg", k_jpg_shot, sizeof(k_jpg_shot));
            if (img::CacheGet("https://store.example/shots/krita-1.jpg", &cached)) cache_ok = 1;
        }
        char line[160];
        int n = 0;
        const char* h = "decode png/jpg/progressive: ";
        while (*h) line[n++] = *h++;
        line[n++] = a ? '1' : '0'; line[n++] = b ? '1' : '0'; line[n++] = c ? '1' : '0';
        line[n] = 0;
        Log("kuitest", line);
        report[0] = 0;
        (void)w;
    }

    ~Card() override { img::Free(&icon); img::Free(&shot); img::Free(&prog); img::Free(&shot_small); img::Free(&cached); }

    void run_selftest(Window& w) {
        uint32_t t0 = NowMs();
        fails = img::Selftest(k_png_icon, sizeof(k_png_icon), k_jpg_shot, sizeof(k_jpg_shot), report, sizeof(report));
        uint32_t ms = NowMs() - t0;
        // one log line per report line, then the verdict the harness greps for
        char line[160];
        int n = 0;
        for (const char* p = report;; p++) {
            if (*p == '\n' || *p == 0) {
                line[n] = 0;
                if (n) Log("kuitest", line);
                n = 0;
                if (!*p) break;
            } else if (n < 150) line[n++] = *p;
        }
        char v[96];
        int k = 0;
        const char* s = fails == 0 ? "SELFTEST PASS" : "SELFTEST FAIL";
        while (*s) v[k++] = *s++;
        v[k++] = ' '; v[k++] = 'm'; v[k++] = 's'; v[k++] = '=';
        char t[12]; int tn = 0; uint32_t m = ms;
        do { t[tn++] = (char)('0' + m % 10); m /= 10; } while (m);
        while (tn) v[k++] = t[--tn];
        v[k] = 0;
        Log("kuitest", v);
        w.Invalidate();
    }

    void OnFrame(Window& w, Canvas& c, uint32_t now) override {
        (void)w;
        const Palette& P = CurrentTheme().pal;
        Color bg = P.dark ? 0xFF16171C : 0xFFF4F5F8;
        Color tx = P.dark ? 0xFFF2F3F8 : 0xFF14151A, tx2 = P.dark ? 0xFF9A9CA8 : 0xFF5C5E6A;
        Color card = P.dark ? 0xFF22242C : 0xFFFFFFFF;
        view_w = c.Width(); view_h = c.Height();
        vs.SetExtent(1320, view_h);
        int oy = -vs.Offset();
        c.Clear(bg);
        vs.Begin(c, Rect{ 0, 0, view_w, view_h });

        // colour wash from the icon, gradient into the page background
        Color wc = img::WashColor(dominant, P.dark);
        c.GradientV(0, oy, view_w, 330, wc, wc & 0x00FFFFFFu);

        // header: icon, kicker, display headline
        c.SoftShadow(32, (float)(oy + 44), 112, 112, 25, 18, 8, 90);
        if (icon.px) c.BlitScaledRounded(Rect{ 32, oy + 40, 112, 112 }, icon.px, icon.w, icon.h, icon.w, 25);
        c.TextTracked(168, oy + 44, Face::SansBold, 12.0f, "GRAPHICS  ·  KRITA FOUNDATION", tx2, 1.6f);
        c.Text(166, oy + 62, Face::Display, 44.0f, "Krita", tx);
        c.Text(168, oy + 120, Face::DisplayBold, 20.0f, "Digital painting for artists", tx2);
        c.RoundRect(168, oy + 156, 96, 36, 18, P.accent, 255);
        c.TextCenter(168 + 48, oy + 164, Face::SansBold, 15.0f, "Get", 0xFFFFFFFF);

        // screenshot strip, scrolls sideways
        c.Text(32, oy + 216, Face::DisplayBold, 22.0f, "Screenshots", tx);
        strip_y = 252; strip_h = 210;
        hs.horizontal = true;
        hs.SetExtent(32 + 5 * (336 + 16) + 16, view_w);
        Rect sv{ 0, oy + strip_y - 6, view_w, strip_h + 12 };
        hs.Begin(c, sv);
        int ox = 32 - hs.Offset();
        for (int i = 0; i < 5; i++) {
            Rect r{ ox + i * (336 + 16), oy + strip_y, 336, strip_h };
            c.SoftShadow((float)r.x, (float)(r.y + 2), 336, 210, 12, 14, 6, 70);
            if (i == 0 && shot.px) c.BlitScaledRounded(r, shot.px, shot.w, shot.h, shot.w, 12, true);            // area-average downscale
            else if (i == 1 && prog.px) c.BlitScaledRounded(r, prog.px, prog.w, prog.h, prog.w, 12, true);       // bilinear upscale
            else if (i == 2 && shot_small.px) c.BlitScaledRounded(r, shot_small.px, shot_small.w, shot_small.h, shot_small.w, 12);   // pre-resized
            else if (i == 3 && cached.px) c.BlitScaledRounded(r, cached.px, cached.w, cached.h, cached.w, 12, true);   // from the disk cache
            else if (shot.px) c.BlitScaledRounded(r, shot.px, shot.w, shot.h, shot.w, 40);                       // stretched, big radius
            // caption scrim: alpha 0 at the top, 220 at the bottom, rounded to the tile
            c.GradientV(r.x, r.y + 120, r.w, 90, 0x00000000u, 0xDC000000u, 12);
            static const char* cap[5] = { "downscale 640x400 > 336x210", "upscale 320x200 (progressive jpeg)", "pre-resized once", "from the disk cache", "stretched, radius 40" };
            c.Text(r.x + 14, r.y + 182, Face::Sans, 13.0f, cap[i], 0xFFFFFFFF);
        }
        hs.End(c);
        hs.DrawFades(c, sv, bg, 40);

        // icons at small sizes (box filter, alpha edges), on cards
        c.Text(32, oy + 490, Face::DisplayBold, 22.0f, "Icons and washes", tx);
        c.RoundRect(32, oy + 526, view_w - 64 > 720 ? 720 : view_w - 64, 112, 14, card, 255);
        int ix = 52;
        static const int sizes[5] = { 16, 24, 32, 48, 64 };
        for (int i = 0; i < 5 && icon.px; i++) {
            c.BlitScaledRounded(Rect{ ix, oy + 546 + (64 - sizes[i]) / 2, sizes[i], sizes[i] }, icon.px, icon.w, icon.h, icon.w, 0);
            ix += sizes[i] + 20;
        }
        c.Text(ix + 10, oy + 540, Face::SansBold, 14.0f, "dominant", tx2);
        c.RoundRect(ix + 10, oy + 562, 40, 40, 10, dominant, 255);
        c.Text(ix + 70, oy + 540, Face::SansBold, 14.0f, "average", tx2);
        c.RoundRect(ix + 70, oy + 562, 40, 40, 10, average, 255);
        c.Text(ix + 130, oy + 540, Face::SansBold, 14.0f, "wash dark / light", tx2);
        c.RoundRect(ix + 130, oy + 562, 40, 40, 10, img::WashColor(dominant, true), 255);
        c.RoundRect(ix + 180, oy + 562, 40, 40, 10, img::WashColor(dominant, false), 255);
        // gradients: alpha at both ends over a hard pattern, horizontal and rounded
        int gx = 32 + 0;
        for (int i = 0; i < 24; i++) c.FillRect(gx + i * 30, oy + 656, 15, 60, P.dark ? 0xFF3A3D4A : 0xFFCFD2DE);
        c.GradientH(gx, oy + 656, 720, 60, 0xFFE0405Au, 0x0030A0E0u, 14);
        c.GradientV(gx + 740 > view_w - 40 ? gx : gx + 740, oy + 656, 80, 60, 0x00000000u, 0xFFE0405Au, 14);

        // type
        c.Text(32, oy + 740, Face::DisplayBold, 22.0f, "Type", tx);
        c.Text(32, oy + 776, Face::Display, 40.0f, "Display Black 40  Aa Gg 123", tx);
        c.Text(32, oy + 826, Face::DisplayBold, 28.0f, "Display Bold 28  The quick brown fox", tx);
        c.Text(32, oy + 868, Face::SansBold, 16.0f, "Inter SemiBold 16: same text API as before", tx);
        char wb[48] = "Display Black 40 measures ";
        int wn = MeasureWidth(Face::Display, 40.0f, "Display Black 40  Aa Gg 123");
        int k = 26; char t[8]; int tn = 0;
        do { t[tn++] = (char)('0' + wn % 10); wn /= 10; } while (wn);
        while (tn) wb[k++] = t[--tn];
        wb[k++] = ' '; wb[k++] = 'p'; wb[k++] = 'x'; wb[k] = 0;
        c.Text(32, oy + 894, Face::Sans, 14.0f, wb, tx2);

        // verdict
        c.Text(32, oy + 960, Face::DisplayBold, 22.0f, "Decoder self test", tx);
        Color vc = fails == 0 ? 0xFF30C85A : (fails > 0 ? 0xFFFF453A : tx2);
        c.RoundRect(32, oy + 998, 140, 30, 15, vc, 255);
        c.TextCenter(32 + 70, oy + 1004, Face::SansBold, 14.0f, fails == 0 ? "PASS" : (fails > 0 ? "FAIL" : "running..."), 0xFF101010);
        int ly = oy + 1044;
        char line[140]; int ln = 0;
        for (const char* p = report;; p++) {
            if (*p == '\n' || *p == 0) {
                line[ln] = 0;
                if (ln) { c.Text(32, ly, Face::Mono, 13.0f, line, tx2); ly += 20; }
                ln = 0;
                if (!*p) break;
            } else if (ln < 130) line[ln++] = *p;
        }
        c.Text(32, oy + 1250, Face::Sans, 13.0f, cache_ok ? "cache: put + get from /home/user/.cache/kurono/kuitest ok" : "cache: not available", tx2);

        vs.End(c);
        // top and bottom edge fades of the page and its scrollbar
        vs.DrawFades(c, Rect{ 0, 0, view_w, view_h }, bg, 24);
        vs.DrawBar(c, Rect{ view_w - 10, 4, 8, view_h - 8 }, now);
    }

    bool OnEvent(Window& w, const Event& e) override {
        uint32_t now = NowMs();
        bool over_strip = e.y >= -vs.Offset() + strip_y - 6 && e.y < -vs.Offset() + strip_y + strip_h + 6;
        bool moved = false;
        if (e.type == EventType::Scroll) {
            bool horiz = over_strip && (e.dx != 0 || (e.mods & M_SHIFT));
            moved = horiz ? hs.OnEvent(e, now) : vs.OnEvent(e, now);
        } else if (e.type == EventType::KeyDown) {
            moved = vs.OnEvent(e, now);       // up / down / page keys
            if (hs.OnEvent(e, now)) moved = true;   // left / right move the strip
        } else {
            moved = vs.BarEvent(e, Rect{ view_w - 10, 4, 8, view_h - 8 });
        }
        if (moved) w.RequestAnimationFrame();
        return moved;
    }

    void OnTick(Window& w, uint32_t now) override {
        if (fails < 0) {
            if (!t_start) { t_start = now; w.RequestFrameAt(now + 1200); }
            else if (now - t_start >= 1200) run_selftest(w);   // after the first frames are on screen
            else w.RequestFrameAt(t_start + 1200);
        }
        if (vs.Active(now) || hs.Active(now)) {
            vs.Tick(now); hs.Tick(now);
            w.Invalidate();
            w.RequestAnimationFrame();
        }
    }
};

AppHandler* make() { return new Card; }

WindowSpec spec() {
    WindowSpec s;
    s.title = "KUI Store Test";
    s.app_id = "kuitest";
    s.w = 900; s.h = 640;
    s.min_w = 480; s.min_h = 360;
    s.x = -1; s.y = -1;
    s.resizable = true;
    s.closable = true;
    s.bg = CurrentTheme().pal.dark ? 0xFF16171C : 0xFFF4F5F8;
    s.app_icon = -1;
    return s;
}

}  // namespace

KUI_APP(kuitest, spec(), make)

// end
