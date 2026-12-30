// kui_scroll.h: a scroll container for kui apps, one axis, header only
//
// API note (kui::Scroller). The app keeps one Scroller per scrolling area (vertical page, horizontal strip) and the
// content stays app code: draw everything at (y - s.Offset()) between Begin and End, so only the viewport is touched.
//   s.horizontal = true                       the axis (wheel dx, or the wheel with Shift, drives it; Left/Right keys)
//   s.SetExtent(content_px, view_px)          call every frame (cheap); clamps the position after a resize
//   bool s.OnEvent(e, now)                    Scroll (smooth, with a rubber band at both ends), Up/Down/PgUp/PgDn/Home/End
//                                             (Left/Right only when horizontal). true = the offset changed
//   bool s.BarEvent(e, bar_rect)              drag the scrollbar thumb; true = handled / moved
//   bool s.Tick(now)                          advance the spring; true while it still moves: then Window::RequestAnimationFrame
//   int  s.Offset()                           pixels scrolled (may be slightly negative / past the end while the band stretches)
//   void s.ScrollTo(px, animate)              e.g. "back to top" on a page change; Jump(px) for no animation
//   void s.Begin(canvas, view_rect)           clip to the viewport;  void s.End(canvas) pops it
//   void s.DrawBar(canvas, bar_rect, now)     overlay scrollbar, fades out 1 s after the last activity
//   void s.DrawFades(canvas, view_rect, bg, px)   top/bottom (left/right) fade to bg where more content is hidden
//   bool s.Active(now)                        something still to animate or fade (keep requesting frames)
// Reduced motion (CurrentTheme().reduced_motion): no spring, the offset jumps.
#pragma once
#include "kui.h"

namespace kui {

struct Scroller {
    bool  horizontal = false;
    float step = 56.0f;               // px per wheel notch
    float rubber = 64.0f;             // how far the band may stretch past an end

    // state
    float pos = 0, target = 0;
    int   content = 0, view = 0;
    uint32_t last_tick = 0, last_input = 0, bar_until = 0;
    bool  drag = false;
    float drag_grab = 0;

    float Max() const { return content > view ? (float)(content - view) : 0.0f; }
    int   Offset() const { return (int)(pos >= 0 ? pos + 0.5f : pos - 0.5f); }

    void SetExtent(int content_px, int view_px) {
        content = content_px < 0 ? 0 : content_px;
        view = view_px < 0 ? 0 : view_px;
        float m = Max();
        if (pos > m && !drag && target <= m) { pos = m; }
        if (target > m + rubber) target = m;
    }

    void Jump(float px) {
        float m = Max();
        if (px < 0) px = 0;
        if (px > m) px = m;
        pos = target = px; last_input = 0;
    }
    void ScrollTo(float px, bool animate) {
        float m = Max();
        if (px < 0) px = 0;
        if (px > m) px = m;
        target = px;
        if (!animate || CurrentTheme().reduced_motion) pos = px;
    }

    // wheel / keys. returns true when the target moved
    bool OnEvent(const Event& e, uint32_t now) {
        float m = Max();
        float d = 0;
        bool hit = false;
        if (e.type == EventType::Scroll) {
            // dy is positive for wheel up, an offset grows downward
            float amt = horizontal ? (e.dx != 0 ? e.dx : ((e.mods & M_SHIFT) ? -e.dy : 0)) : ((e.mods & M_SHIFT) ? 0 : -e.dy);
            if (amt == 0) return false;
            d = amt * step; hit = true;
        } else if (e.type == EventType::KeyDown) {
            float page = (float)view * 0.9f;
            switch (e.key) {
            case K_UP:   if (!horizontal) { d = -step; hit = true; } break;
            case K_DOWN: if (!horizontal) { d = step; hit = true; } break;
            case K_LEFT: if (horizontal) { d = -step; hit = true; } break;
            case K_RIGHT: if (horizontal) { d = step; hit = true; } break;
            case K_PGUP: if (!horizontal) { d = -page; hit = true; } break;
            case K_PGDN: if (!horizontal) { d = page; hit = true; } break;
            case K_HOME: if (!horizontal) { d = -target; hit = true; } break;
            case K_END:  if (!horizontal) { d = m - target; hit = true; } break;
            default: break;
            }
        }
        if (!hit) return false;
        bool wheel = e.type == EventType::Scroll;
        // at an end the extra input is damped: the band stretches a little, then springs back
        float nt = target + d;
        if (wheel && ((nt < 0 && d < 0) || (nt > m && d > 0))) {
            float over = nt < 0 ? -nt : nt - m;
            float keep = (nt < 0 ? target : target - m);
            if (keep < 0) keep = -keep;
            float room = rubber - keep; if (room < 0) room = 0;
            float give = over * 0.4f; if (give > room) give = room;
            nt = nt < 0 ? -(keep + give) : m + keep + give;
        } else {
            if (nt < 0) nt = 0;
            if (nt > m) nt = m;
        }
        target = nt;
        last_input = now; bar_until = now + 1000;
        if (CurrentTheme().reduced_motion) { if (target < 0) target = 0; if (target > m) target = m; pos = target; }
        return true;
    }

    // thumb rect inside bar: x,y,w,h of the thumb (0 size when nothing scrolls)
    Rect Thumb(const Rect& bar) const {
        float len = horizontal ? (float)bar.w : (float)bar.h;
        float m = Max();
        if (m <= 0 || content <= 0 || len <= 0) return Rect{ 0, 0, 0, 0 };
        float th = len * (float)view / (float)content;
        if (th < 28.0f) th = 28.0f;
        if (th > len) th = len;
        float p = pos < 0 ? 0 : (pos > m ? m : pos);
        float off = (len - th) * p / m;
        if (horizontal) return Rect{ bar.x + (int)off, bar.y, (int)th, bar.h };
        return Rect{ bar.x, bar.y + (int)off, bar.w, (int)th };
    }

    bool BarEvent(const Event& e, const Rect& bar) {
        float m = Max();
        if (m <= 0) return false;
        Rect t = Thumb(bar);
        float len = horizontal ? (float)bar.w : (float)bar.h;
        float th = horizontal ? (float)t.w : (float)t.h;
        float mp = horizontal ? (float)e.x : (float)e.y;
        if (e.type == EventType::PointerDown && e.button == Button::Left) {
            bool in = e.x >= bar.x - 4 && e.x < bar.x + bar.w + 4 && e.y >= bar.y && e.y < bar.y + bar.h;
            if (!in) return false;
            float tstart = horizontal ? (float)t.x : (float)t.y;
            if (mp >= tstart && mp < tstart + th) drag_grab = mp - tstart;
            else drag_grab = th * 0.5f;
            drag = true;
            float o0 = horizontal ? (float)bar.x : (float)bar.y;
            float f = (mp - drag_grab - o0) / (len - th > 1 ? len - th : 1);
            Jump(f * m);
            return true;
        }
        if (drag && e.type == EventType::PointerMove) {
            float o0 = horizontal ? (float)bar.x : (float)bar.y;
            float f = (mp - drag_grab - o0) / (len - th > 1 ? len - th : 1);
            Jump(f * m);
            bar_until = e.time_ms + 1000;
            return true;
        }
        if (drag && e.type == EventType::PointerUp) { drag = false; return true; }
        return false;
    }

    bool Tick(uint32_t now) {
        uint32_t dt_ms = last_tick ? now - last_tick : 16;
        last_tick = now;
        if (dt_ms > 50) dt_ms = 50;
        float dt = (float)dt_ms / 1000.0f;
        float m = Max();
        bool moving = false;
        if (drag) return true;
        // after input stops, a stretched band springs back to the end
        if ((target < 0 || target > m) && now - last_input > 70) {
            float goal = target < 0 ? 0.0f : m;
            float k = dt * 14.0f; k = k / (1.0f + k);
            target += (goal - target) * k;
            if ((target - goal) < 0.4f && (goal - target) < 0.4f) target = goal;
        }
        float k = dt * 18.0f; k = k / (1.0f + k);
        float diff = target - pos;
        if (diff > 0.35f || diff < -0.35f) { pos += diff * k; moving = true; }
        else if (diff != 0.0f) pos = target;
        if (target < 0 || target > m) moving = true;
        return moving;
    }

    bool Active(uint32_t now) const {
        float diff = target - pos;
        return diff > 0.35f || diff < -0.35f || target < 0 || target > Max() || drag || (int32_t)(bar_until - now) > 0;
    }

    void Begin(Canvas& c, const Rect& r) const { c.PushClip(r.x, r.y, r.w, r.h); }
    void End(Canvas& c) const { c.PopClip(); }

    void DrawBar(Canvas& c, const Rect& bar, uint32_t now) const {
        Rect t = Thumb(bar);
        if (t.w <= 0 || t.h <= 0) return;
        int a = 0;
        if (drag) a = 150;
        else if ((int32_t)(bar_until - now) > 0) {
            int left = (int32_t)(bar_until - now);
            a = left > 250 ? 120 : left * 120 / 250;
        }
        if (a <= 0) return;
        const Palette& P = CurrentTheme().pal;
        Color col = P.dark ? 0xFFFFFFFFu : 0xFF000000u;
        int th = horizontal ? t.h : t.w;
        int inset = th > 6 ? (th - 6) / 2 : 0;
        if (horizontal) c.RoundRect(t.x, t.y + inset, t.w, 6, 3, col, a);
        else c.RoundRect(t.x + inset, t.y, 6, t.h, 3, col, a);
    }

    void DrawFades(Canvas& c, const Rect& v, Color bg, int px) const {
        float m = Max();
        if (m <= 0 || px <= 0) return;
        Color clear = bg & 0x00FFFFFFu;
        Color solid = bg | 0xFF000000u;
        if (pos > 1.0f) {
            if (horizontal) c.GradientH(v.x, v.y, px, v.h, solid, clear);
            else c.GradientV(v.x, v.y, v.w, px, solid, clear);
        }
        if (pos < m - 1.0f) {
            if (horizontal) c.GradientH(v.x + v.w - px, v.y, px, v.h, clear, solid);
            else c.GradientV(v.x, v.y + v.h - px, v.w, px, clear, solid);
        }
    }
};

}  // namespace kui

// end
