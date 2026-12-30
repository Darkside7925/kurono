#pragma once
// mixer_glyph.h: the small app icon of a mixer row (Settings > Sound > Apps and
// the Control Center list). Header only, no state: the caller hands in a tiny
// drawing adapter D with  round(x,y,w,h,r,argb)  disc(cx,cy,r,argb)
// text(x,y,px,s,argb), so the same picture is drawn through SettingsUI in the
// Settings build and through MDraw in the Control Center. (mixer)
#include "../kernel/types.h"

namespace MixerGlyph {

enum Kind { K_OTHER = 0, K_FIREFOX, K_MEDIA, K_SYSTEM };

static inline bool ieq_prefix(const char* s, const char* p) {
    for (; *p; s++, p++) {
        char a = *s, b = *p;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (a != b) return false;
    }
    return true;
}

// name -> kind. Names are the stable ones the mixer reports. (mixer)
static inline int KindOf(const char* name) {
    if (!name) return K_OTHER;
    if (ieq_prefix(name, "firefox")) return K_FIREFOX;
    if (ieq_prefix(name, "media")) return K_MEDIA;
    if (ieq_prefix(name, "system")) return K_SYSTEM;
    return K_OTHER;
}

static inline uint32_t HueColor(const char* name) {
    static const uint32_t pal[6] = { 0xFF5B8DEF, 0xFF3FB68B, 0xFFB26BD6, 0xFFE0A030, 0xFFD9647A, 0xFF4FA8C8 };
    uint32_t h = 2166136261u;
    for (const char* p = name ? name : ""; *p; p++) { h ^= (uint8_t)*p; h *= 16777619u; }
    return pal[h % 6u];
}

// draws the s x s icon at x,y. glyph_icon is only used for K_SYSTEM: an
// adapter callback draws the host's speaker icon (kept out of this header). (mixer)
template <class D>
static inline void Draw(D& d, const char* name, int x, int y, int s) {
    int r = s / 4;
    switch (KindOf(name)) {
    case K_FIREFOX: {
        d.round(x, y, s, s, r, 0xFF3B2A7A);                      // deep violet tile
        d.disc(x + s / 2, y + s / 2, s * 3 / 8, 0xFFFF7A2E);     // orange globe
        d.disc(x + s / 2 + s / 10, y + s / 2 - s / 10, s / 5, 0xFFFFC53D); // warm centre
        break;
    }
    case K_MEDIA: {
        d.round(x, y, s, s, r, 0xFFE0485F);                      // red tile, play triangle
        int th = s / 2, tw = s * 2 / 5;
        int tx = x + s / 2 - tw / 3, ty = y + (s - th) / 2;
        for (int i = 0; i < th; i++) {
            int dist = i < th / 2 ? i : th - 1 - i;
            int w = 1 + dist * tw * 2 / th;
            d.round(tx, ty + i, w, 1, 0, 0xFFFFFFFF);
        }
        break;
    }
    case K_SYSTEM: {
        d.round(x, y, s, s, r, 0xFF4C6FFF);                      // blue tile, bell
        int cx = x + s / 2, cy = y + s / 2;
        d.disc(cx, cy - s / 12, s / 4, 0xFFFFFFFF);
        d.round(cx - s / 4, cy - s / 12, s / 2, s / 6, 1, 0xFFFFFFFF);
        d.disc(cx, cy + s / 4, s / 14 + 1, 0xFFFFFFFF);
        break;
    }
    default: {
        d.round(x, y, s, s, r, HueColor(name));
        char one[2] = { name && name[0] ? name[0] : '?', 0 };
        if (one[0] >= 'a' && one[0] <= 'z') one[0] = (char)(one[0] - 32);
        float px = (float)s * 0.52f;
        d.text(x + s / 2 - (int)(px * 0.3f), y + s / 2 - (int)(px * 0.55f), px, one, 0xFFFFFFFF);
        break;
    }
    }
}

}  // namespace MixerGlyph
// end (mixer)
