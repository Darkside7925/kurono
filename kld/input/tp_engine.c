// tp_engine: see tp_engine.h. the thresholds follow libinput where it documents them:
// taps up to 180 ms and 1.3 mm, a drag that starts within that time after a tap, two
// finger tap right and three middle, clickfinger, edge strips for palms, touches that
// begin while typing are ignored, a resting thumb does not count.

#include "tp_engine.h"

#define TAP_MOVE_UM     1300    // a tap moves less than this
#define DRAG_WAIT_MS     200    // after a tap, this long to touch again
#define EDGE_LET_MS      200    // an edge touch has this long to move inwards
#define GEST_MOVE_UM    1200    // two fingers: a gesture is decided past this
#define STILL_UM         600    // this little is standing still
#define SWIPE_UM        1500    // three or four fingers: a swipe past this
#define THUMB_ZONE_UM  14000    // the bottom strip where a thumb rests
#define JUMP_UM        20000    // more than this between two reports is a jump
#define SETTLE_MS         30    // after a finger lands or lifts the pointer waits this long
#define AFTER_SCROLL_MS   80    // the finger left after a scroll does not drag the pointer along
#define HOLD_MS          180
#define UM_PER_NOTCH    3000    // 3 mm of fingers are one wheel notch

static int iabs(int v) { return v < 0 ? -v : v; }

static unsigned isqrt64(unsigned long long v)
{
    unsigned long long r = 0, b = 1ull << 62;
    while (b > v) b >>= 2;
    while (b) {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; }
        else r >>= 1;
        b >>= 2;
    }
    return (unsigned)r;
}
static int dist(int dx, int dy)
{
    return (int)isqrt64((unsigned long long)((long long)dx * dx) + (unsigned long long)((long long)dy * dy));
}

// atan2 in degrees x256, within a degree
static int atan_deg(int y, int x)
{
    int ax = iabs(x), ay = iabs(y);
    if (!ax && !ay) return 0;
    long long z = ax >= ay ? (long long)ay * 1024 / ax : (long long)ax * 1024 / ay;   // 0..1024
    // atan(z) in degrees: 45z - z(z-1)(14.0 + 3.8z)
    long long d = 45 * 256 * z / 1024 + (z * (1024 - z) / 1024) * (14 * 256 + 973 * z / 1024) / 1024;
    int a = (int)d;
    if (ay > ax) a = 90 * 256 - a;
    if (x < 0) a = 180 * 256 - a;
    return y < 0 ? -a : a;
}

static void emit(struct tpe_event *out, int *n, int max, int type, int a, int b, int c, int d)
{
    if (*n >= max) return;
    out[*n].type = type; out[*n].a = a; out[*n].b = b; out[*n].c = c; out[*n].d = d;
    (*n)++;
}

void tpe_default_config(struct tpe_config *c, int pad_w_um, int pad_h_um)
{
    unsigned char *p = (unsigned char *)c;
    for (unsigned i = 0; i < sizeof(*c); i++) p[i] = 0;
    c->pad_w_um = pad_w_um;
    c->pad_h_um = pad_h_um;
    c->px_per_mm_q8 = 2688;    // 10.5
    c->tap = c->tap_drag = c->tap_guard = 1;
    c->tap_ms = 180;
    c->scroll_speed = 100;
    c->scroll_lock = 1;
    c->dwt = 1;
    c->palm_edge_um = 8000;
    c->palm_size_um = 20000;
    c->jitter_um = 100;
}

void tpe_init(struct tpe_state *s)
{
    unsigned char *p = (unsigned char *)s;
    for (unsigned i = 0; i < sizeof(*s); i++) p[i] = 0;
    s->pslot = -1;
}

// the pointer curve (libinput's shape): below 7 mm/s it slows down for precision, up to
// 40 mm/s it is 1:1, from there it climbs to 3x at 300 mm/s
int tpe_gain(int v)
{
    if (v < 0) v = 0;
    if (v < 7) return 358 + v * (1024 - 358) / 7;
    if (v <= 40) return 1024;
    if (v >= 300) return 3072;
    return 1024 + (v - 40) * 2048 / 260;
}

// -100..100 to a factor x1024: about 0.43, 0.66, 1, 1.5, 2.3
static int speed_factor(int sp)
{
    static const int t[9] = { 440, 537, 676, 832, 1024, 1255, 1556, 1920, 2355 };
    if (sp < -100) sp = -100;
    if (sp > 100) sp = 100;
    int i = (sp + 100) / 25, r = (sp + 100) % 25;
    if (i >= 8) return t[8];
    return t[i] + (t[i + 1] - t[i]) * r / 25;
}

static int fingers(const struct tpe_state *s)
{
    int n = 0;
    for (int i = 0; i < TPE_MAX; i++)
        if (s->s[i].present && !s->s[i].why && !s->s[i].edge && !s->s[i].rest) n++;
    return n;
}
static int usable(const struct tpe_slot *c) { return c->present && !c->why && !c->edge && !c->rest; }

static void centroid(const struct tpe_state *s, int *cx, int *cy)
{
    long long x = 0, y = 0;
    int n = 0;
    for (int i = 0; i < TPE_MAX; i++) {
        if (!usable(&s->s[i])) continue;
        x += s->s[i].fx; y += s->s[i].fy; n++;
    }
    *cx = n ? (int)(x / n) : 0;
    *cy = n ? (int)(y / n) : 0;
}

// the two fingers of a two finger gesture, in slot order
static int two(const struct tpe_state *s, int *a, int *b)
{
    int n = 0;
    *a = *b = -1;
    for (int i = 0; i < TPE_MAX; i++) {
        if (!usable(&s->s[i])) continue;
        if (!n) *a = i; else if (n == 1) *b = i;
        n++;
    }
    return n;
}

static void gesture_base(struct tpe_state *s)
{
    for (int i = 0; i < TPE_MAX; i++) { s->s[i].gx = s->s[i].fx; s->s[i].gy = s->s[i].fy; }
    s->g_hi = 0;
    for (int i = 0; i < 8; i++) s->g_hist_t[i] = 0;
}

static void end_gesture(struct tpe_state *s, long long now, int cancelled, struct tpe_event *out, int *n, int max)
{
    if (s->mode == TPE_M_SCROLL) {
        // the speed of the last 60 ms, for a page that runs on
        long long h = 0, v = 0, first = now, last = 0;
        int k = 0;
        for (int i = 0; i < 8; i++) {
            if (!s->sc_hist_t[i] || now - s->sc_hist_t[i] > 70) continue;
            h += s->sc_hist_h[i]; v += s->sc_hist_v[i];
            if (s->sc_hist_t[i] < first) first = s->sc_hist_t[i];
            if (s->sc_hist_t[i] > last) last = s->sc_hist_t[i];
            k++;
        }
        long long span = last - first + 8;
        emit(out, n, max, TPE_SCROLL_END, k >= 2 ? (int)(h * 1000 / span) : 0, k >= 2 ? (int)(v * 1000 / span) : 0, 0, 0);
        s->pref_ms = now + AFTER_SCROLL_MS;
    } else if (s->mode == TPE_M_SWIPE) {
        long long x = 0, y = 0, first = now, last = 0;
        int k = 0;
        for (int i = 0; i < 8; i++) {
            if (!s->g_hist_t[i] || now - s->g_hist_t[i] > 90) continue;
            x += s->g_hist_x[i]; y += s->g_hist_y[i];
            if (s->g_hist_t[i] < first) first = s->g_hist_t[i];
            if (s->g_hist_t[i] > last) last = s->g_hist_t[i];
            k++;
        }
        long long span = last - first + 8;
        emit(out, n, max, TPE_SWIPE_END, cancelled, k >= 2 ? (int)(x * 1000 / span) : 0, k >= 2 ? (int)(y * 1000 / span) : 0, 0);
    } else if (s->mode == TPE_M_PINCH) {
        emit(out, n, max, TPE_PINCH_END, cancelled, 0, 0, 0);
    }
}

static void hold_end(struct tpe_state *s, int cancelled, struct tpe_event *out, int *n, int max)
{
    if (!s->hold) return;
    s->hold = 0;
    emit(out, n, max, TPE_HOLD_END, cancelled, 0, 0, 0);
}

static void tap_release(struct tpe_state *s, struct tpe_event *out, int *n, int max)
{
    if (!s->tap_state) return;
    s->tap_state = 0;
    emit(out, n, max, TPE_BUTTON, s->phys_mask, 1, 0, 0);
}

// what a press of the clickpad means
static int click_button(const struct tpe_state *s, const struct tpe_config *cfg)
{
    int count = 0, low = -1, lowy = -1, miny = 1 << 30, maxy = 0, minx = 1 << 30, maxx = 0;
    for (int i = 0; i < TPE_MAX; i++) {
        const struct tpe_slot *c = &s->s[i];
        if (!c->present) continue;
        if (c->fy > lowy) { lowy = c->fy; low = i; }
        if (c->why) continue;              // palms never count
        count++;
        if (c->fy < miny) miny = c->fy;
        if (c->fy > maxy) maxy = c->fy;
        if (c->fx < minx) minx = c->fx;
        if (c->fx > maxx) maxx = c->fx;
    }
    if (cfg->click_method == TPE_CLICK_AREAS) {
        if (low >= 0 && s->s[low].fy > cfg->pad_h_um - THUMB_ZONE_UM) {
            int x = s->s[low].fx;
            if (x > cfg->pad_w_um * 3 / 5) return 2;
            if (x > cfg->pad_w_um * 2 / 5) return 4;
        }
        return 1;
    }
    // a thumb far from the other finger does not count (libinput's proximity rule)
    if (count == 2 && (maxx - minx > 45000 || maxy - miny > 35000)) count = 1;
    if (cfg->click_method == TPE_CLICK_CORNER && count <= 1 && low >= 0 &&
        s->s[low].fy > cfg->pad_h_um - THUMB_ZONE_UM && s->s[low].fx > cfg->pad_w_um - 35000)
        return 2;
    return count >= 3 ? 4 : count == 2 ? 2 : 1;
}

// move the pointer by the finger's movement in this report
static void pointer_move(struct tpe_state *s, const struct tpe_config *cfg, const struct tpe_frame *f,
                         int dx, int dy, struct tpe_event *out, int *n, int max)
{
    unsigned dt = f->dt_us;
    if (dt < 2000 || dt > 50000) dt = 8000;
    int d = dist(dx, dy);
    int v_q4 = (int)((long long)d * 16000 / dt);     // um/us = mm/ms, x1000 = mm/s
    // the speed only picks the gain, so smoothing it adds no delay to the movement
    s->vel_q4 = s->vel_q4 ? (s->vel_q4 + v_q4) / 2 : v_q4;
    long long g = cfg->flat ? 1024 : tpe_gain(s->vel_q4 / 16);
    g = g * speed_factor(cfg->speed) / 1024;
    g = g * cfg->px_per_mm_q8;                       // x 1024 x 256 per mm
    s->remx += (long long)dx * g / 4000;             // um*g/1000 = px*262144, /4 = px*65536
    s->remy += (long long)dy * g / 4000;
    int px = (int)(s->remx / 65536), py = (int)(s->remy / 65536);
    s->remx -= (long long)px * 65536;
    s->remy -= (long long)py * 65536;
    if (px || py) {
        emit(out, n, max, TPE_MOVE, px, py, 0, 0);
        s->moved_ms = f->now_ms;
    }
}

static void scroll_move(struct tpe_state *s, const struct tpe_config *cfg, long long now,
                        int dx, int dy, struct tpe_event *out, int *n, int max)
{
    if (cfg->scroll_lock) {
        // unlock an axis once the other one clearly takes over
        if (s->sc_axis) {
            s->sc_main += s->sc_axis == 1 ? iabs(dy) : iabs(dx);
            s->sc_cross += s->sc_axis == 1 ? iabs(dx) : iabs(dy);
            if (s->sc_main + s->sc_cross > 6000) {
                if (s->sc_cross > s->sc_main * 2) s->sc_axis = 0;
                s->sc_main /= 2; s->sc_cross /= 2;
            }
        }
        if (s->sc_axis == 1) dx = 0;
        else if (s->sc_axis == 2) dy = 0;
    }
    int sign = cfg->natural ? -1 : 1;
    long long per = 120ll * cfg->scroll_speed / 100;          // 1/120 notch per UM_PER_NOTCH
    s->sc_remh += (long long)sign * dx * per * 1000 / UM_PER_NOTCH;
    s->sc_remv += (long long)sign * dy * per * 1000 / UM_PER_NOTCH;
    int h = (int)(s->sc_remh / 1000), v = (int)(s->sc_remv / 1000);
    s->sc_remh -= (long long)h * 1000;
    s->sc_remv -= (long long)v * 1000;
    s->sc_hist_t[s->sc_hi & 7] = now; s->sc_hist_h[s->sc_hi & 7] = h; s->sc_hist_v[s->sc_hi & 7] = v; s->sc_hi++;
    if (h || v) emit(out, n, max, TPE_SCROLL, h, v, 0, 0);
}

// a finger that only rests: it stands while another moves well away from it, or it sits
// low on the pad as a thumb does
static void find_resting(struct tpe_state *s, const struct tpe_config *cfg, long long now)
{
    for (int i = 0; i < TPE_MAX; i++) {
        struct tpe_slot *a = &s->s[i];
        if (!a->present || a->why) continue;
        if (a->rest) {
            if (dist(a->fx - a->sx, a->fy - a->sy) > 5000) a->rest = 0;   // it woke up
            continue;
        }
        if (a->travel > 1500) continue;
        int low = a->sy > cfg->pad_h_um - THUMB_ZONE_UM;
        for (int j = 0; j < TPE_MAX; j++) {
            struct tpe_slot *b = &s->s[j];
            if (j == i || !usable(b)) continue;
            int apart = dist(a->fx - b->fx, a->fy - b->fy);
            if (low && b->fy < a->fy - 25000 && (now - a->born_ms > 120 || b->travel > 2000)) { a->rest = 1; break; }
            // had been lying there a while before the other one landed, or far from it
            if (b->travel > 3000 && a->travel < STILL_UM &&
                (b->born_ms - a->born_ms > 300 || apart > 55000)) { a->rest = 1; break; }
        }
    }
}

int tpe_frame(struct tpe_state *s, const struct tpe_config *cfg, const struct tpe_frame *f,
              struct tpe_event *out, int max)
{
    int n = 0;
    long long now = f->now_ms;
    int changed_count = 0, landed = 0, present = 0, moved_any = 0;

    // contacts: birth, filtering, palms
    for (int i = 0; i < TPE_MAX; i++) {
        struct tpe_slot *c = &s->s[i];
        const struct tpe_contact *in = &f->c[i];
        if (!in->active) {
            if (c->present) { c->present = 0; changed_count = 1; }
            continue;
        }
        present++;
        if (!c->present) {
            c->present = 1; c->why = 0; c->rest = 0; c->travel = 0;
            c->born_ms = now;
            c->sx = c->fx = c->px = c->rx = in->x;
            c->sy = c->fy = c->py = c->ry = in->y;
            c->gx = in->x; c->gy = in->y;
            c->edge = cfg->palm_edge_um > 0 &&
                      (in->x < cfg->palm_edge_um || in->x > cfg->pad_w_um - cfg->palm_edge_um);
            if (cfg->dwt && f->typing) { c->why = TPE_TYPING; emit(out, &n, max, TPE_PALM, TPE_TYPING, in->x, in->y, 0); }
            changed_count = 1;
            landed = 1;
        } else {
            c->px = c->fx; c->py = c->fy;
            // hysteresis: a finger at rest trembles inside the margin, a moving one is
            // only shifted by it, never delayed
            int m = cfg->jitter_um;
            if (in->x - c->fx > m) c->fx = in->x - m; else if (c->fx - in->x > m) c->fx = in->x + m;
            if (in->y - c->fy > m) c->fy = in->y - m; else if (c->fy - in->y > m) c->fy = in->y + m;
            c->rx = in->x; c->ry = in->y;
            // the typing is over and this touch came after the last key: a finger after all
            // (libinput does the same). it was dead until it was lifted, which felt like a dead
            // pad after every word. a palm that lay there while keys went down stays out.
            if (c->why == TPE_TYPING && f->typing) c->typed_on = f->key_ms > c->born_ms;
            if (c->why == TPE_TYPING && !f->typing && !c->typed_on && !(f->key_ms > c->born_ms)) {
                c->why = 0; changed_count = 1;
                c->sx = c->fx; c->sy = c->fy; c->px = c->fx; c->py = c->fy; c->travel = TAP_MOVE_UM + 1;   // never a tap
            }
            int d = dist(c->fx - c->sx, c->fy - c->sy);
            if (d > c->travel) c->travel = d;
            if (c->fx != c->px || c->fy != c->py) moved_any = 1;
        }
        if (!c->why) {
            int why = in->palm ? TPE_PALM_FLAG : (cfg->palm_size_um > 0 && in->major > cfg->palm_size_um) ? TPE_PALM_SIZE : 0;
            if (why) { c->why = why; changed_count = 1; emit(out, &n, max, TPE_PALM, why, in->x, in->y, 0); }
        }
        if (c->edge) {
            int inner = in->x > cfg->palm_edge_um + 500 && in->x < cfg->pad_w_um - cfg->palm_edge_um - 500;
            if (inner && now - c->born_ms <= EDGE_LET_MS) {
                // it came in from the edge: a finger after all
                c->edge = 0; changed_count = 1;
                c->sx = c->fx; c->sy = c->fy; c->travel = TAP_MOVE_UM + 1;
            } else if (now - c->born_ms > EDGE_LET_MS && !c->why) {
                c->why = TPE_PALM_EDGE;
                emit(out, &n, max, TPE_PALM, TPE_PALM_EDGE, in->x, in->y, 0);
            }
        }
    }

    // fingers that come down together are meant: neither is a palm for touching an
    // edge (a scroll or a tap with two fingers near the side)
    for (int i = 0; i < TPE_MAX; i++) {
        struct tpe_slot *c = &s->s[i];
        if (!c->present || c->why || !c->edge) continue;
        for (int j = 0; j < TPE_MAX; j++) {
            const struct tpe_slot *o = &s->s[j];
            if (j == i || !o->present || o->why || o->edge || o->rest) continue;
            long long gap = o->born_ms - c->born_ms;
            if (gap < 0) gap = -gap;
            if (gap <= 60 && now - c->born_ms <= EDGE_LET_MS) { c->edge = 0; changed_count = 1; break; }
        }
    }
    find_resting(s, cfg, now);
    int nf = fingers(s);
    if (nf != s->n_prev) changed_count = 1;
    if (landed) emit(out, &n, max, TPE_CONTACT_DOWN, nf, 0, 0, 0);
    if (moved_any) s->still_ms = now;
    if (changed_count) s->still_ms = now;

    // the clickpad button
    int phys = f->buttons & 1;
    if (phys != s->phys) {
        s->phys = phys;
        if (phys) {
            tap_release(s, out, &n, max);
            s->phys_mask = click_button(s, cfg);
            s->sess_dead = 1;
            hold_end(s, 1, out, &n, max);
            end_gesture(s, now, 1, out, &n, max);
            s->mode = TPE_M_NONE;
            emit(out, &n, max, TPE_BUTTON, s->phys_mask, 0, 0, 0);
        } else {
            s->phys_mask = 0;
            emit(out, &n, max, TPE_BUTTON, 0, 0, 0, 0);
        }
    }

    // the touch session: from the first finger to the last, for taps
    if (!s->sess && (nf > 0 || present > 0)) {
        s->sess = 1;
        s->sess_fingers = 0;
        s->sess_dead = s->phys;
        s->sess_why = 0;
        s->sess_ms = now;
        s->sess_moved_before = s->moved_ms;
    }
    if (s->sess) {
        int typed = 0;          // fingers ignored for typing still count for the refusal
        for (int i = 0; i < TPE_MAX; i++) typed += s->s[i].present && s->s[i].why == TPE_TYPING;
        if (nf + typed > s->sess_fingers) s->sess_fingers = nf + typed;
        for (int i = 0; i < TPE_MAX; i++) {
            const struct tpe_slot *c = &s->s[i];
            if (!c->present) continue;
            if (c->why == TPE_TYPING) { s->sess_why = TPE_TYPING; }
            if (usable(c) && c->travel > TAP_MOVE_UM) { s->sess_dead = 1; if (!s->sess_why) s->sess_why = TPE_MOVED; }
        }
    }

    // tap and drag: a finger again after a tap
    if (s->tap_state == 1 && now >= s->tap_deadline) tap_release(s, out, &n, max);
    if (s->tap_state == 1 && nf > 0) {
        if (nf == 1) s->tap_state = 2;
        else tap_release(s, out, &n, max);
    } else if (s->tap_state == 4 && nf > 0) {
        s->tap_state = 5;              // touched while locked: a tap ends it, a move drags on
    }
    if ((s->tap_state == 2 || s->tap_state == 5) && nf > 0) {
        for (int i = 0; i < TPE_MAX; i++)
            if (usable(&s->s[i]) && (s->s[i].travel > TAP_MOVE_UM || now - s->s[i].born_ms > cfg->tap_ms))
                s->tap_state = 3;
    }

    // which gesture this is
    int mode = s->mode;
    if (changed_count) {
        hold_end(s, nf ? 1 : 0, out, &n, max);
        if (mode == TPE_M_SCROLL && nf != 2) { end_gesture(s, now, 0, out, &n, max); mode = TPE_M_NONE; }
        else if (mode == TPE_M_PINCH && nf != s->g_fingers) { end_gesture(s, now, 0, out, &n, max); mode = TPE_M_DONE; }
        else if (mode == TPE_M_SWIPE && nf != s->g_fingers) { end_gesture(s, now, 0, out, &n, max); mode = TPE_M_DONE; }
        else if (mode != TPE_M_SCROLL && mode != TPE_M_PINCH && mode != TPE_M_SWIPE && mode != TPE_M_DONE)
            mode = TPE_M_NONE;
        if (nf > s->n_prev && nf >= 3 && mode == TPE_M_DONE) mode = TPE_M_NONE;   // fingers put down one after another
    }
    if (nf == 0) mode = TPE_M_NONE;
    if (s->phys) mode = nf ? TPE_M_POINTER : TPE_M_NONE;   // click and drag
    else if (mode == TPE_M_NONE) {
        if (nf == 1) mode = TPE_M_POINTER;
        else if (nf == 2) { mode = TPE_M_DECIDE2; gesture_base(s); }
        else if (nf >= 3) { mode = TPE_M_DECIDE3; gesture_base(s); }
    } else if (mode == TPE_M_DECIDE2 && nf != 2) {
        mode = nf == 1 ? TPE_M_POINTER : TPE_M_DECIDE3; gesture_base(s);
    } else if (mode == TPE_M_DECIDE3 && nf != s->g_fingers) {
        gesture_base(s);
    }
    if (mode == TPE_M_DECIDE3 || (mode == TPE_M_DECIDE2)) s->g_fingers = nf;
    // a finger still when the others move must not freeze the pointer
    if (mode == TPE_M_POINTER && nf == 2 && !s->phys && s->tap_state != 3) { mode = TPE_M_DECIDE2; gesture_base(s); s->g_fingers = 2; }

    // two fingers: scroll, pinch, or one of them only rests
    if (mode == TPE_M_DECIDE2) {
        int a, b;
        if (two(s, &a, &b) == 2) {
            struct tpe_slot *p = &s->s[a], *q = &s->s[b];
            int ax = p->fx - p->gx, ay = p->fy - p->gy, bx = q->fx - q->gx, by = q->fy - q->gy;
            int da = dist(ax, ay), db = dist(bx, by);
            int big = da > db ? da : db, small = da > db ? db : da;
            long long dot = (long long)ax * bx + (long long)ay * by;
            int d0 = dist(p->gx - q->gx, p->gy - q->gy), d1 = dist(p->fx - q->fx, p->fy - q->fy);
            if (small >= STILL_UM && big >= GEST_MOVE_UM && dot > 0) {
                // the same way: scroll, unless the distance changes more than they travel
                if (iabs(d1 - d0) > big) mode = TPE_M_PINCH;
                else mode = TPE_M_SCROLL;
            } else if (small >= STILL_UM && big >= GEST_MOVE_UM && iabs(d1 - d0) >= GEST_MOVE_UM) {
                mode = TPE_M_PINCH;
            } else if (small < STILL_UM && big >= 4000) {
                // one stands: a thumb and a finger can pinch only if both came at about
                // the same time and are close, else the standing one rests
                struct tpe_slot *still = da > db ? q : p, *go = da > db ? p : q;
                if (iabs((int)(still->born_ms - go->born_ms)) < 150 && iabs(d1 - d0) > 3000 && d0 < 55000 &&
                    still->sy < cfg->pad_h_um - THUMB_ZONE_UM)
                    mode = TPE_M_PINCH;
                else {
                    still->rest = 1;
                    nf = 1;
                    mode = TPE_M_POINTER;
                    s->pslot = -1;
                }
            }
            if (mode == TPE_M_SCROLL) {
                int mx = iabs(ax + bx) / 2, my = iabs(ay + by) / 2;
                s->sc_axis = !cfg->scroll_lock ? 0 : my > mx * 2 ? 1 : mx > my * 2 ? 2 : 0;
                s->sc_main = s->sc_cross = 0;
                s->sc_remh = s->sc_remv = 0;
                s->sc_hi = 0;
                for (int i = 0; i < 8; i++) s->sc_hist_t[i] = 0;
                s->sess_dead = 1;
                hold_end(s, 1, out, &n, max);
                // the movement that decided it counts, so nothing is lost
                scroll_move(s, cfg, now, (ax + bx) / 2, (ay + by) / 2, out, &n, max);
                centroid(s, &s->g_cx, &s->g_cy);
            } else if (mode == TPE_M_PINCH) {
                s->sess_dead = 1;
                hold_end(s, 1, out, &n, max);
                s->g_fingers = 2;
                s->g_dist0 = d0 > 1000 ? d0 : 1000;
                s->g_ang_prev = atan_deg(q->gy - p->gy, q->gx - p->gx);
                s->g_cx = (p->gx + q->gx) / 2; s->g_cy = (p->gy + q->gy) / 2;
                emit(out, &n, max, TPE_PINCH_BEGIN, 2, 0, 0, 0);
            }
        }
    } else if (mode == TPE_M_DECIDE3) {
        int cx = 0, cy = 0, k = 0;
        for (int i = 0; i < TPE_MAX; i++) {
            if (!usable(&s->s[i])) continue;
            cx += s->s[i].fx - s->s[i].gx; cy += s->s[i].fy - s->s[i].gy; k++;
        }
        if (k) { cx /= k; cy /= k; }
        if (k >= 3 && dist(cx, cy) >= SWIPE_UM) {
            mode = TPE_M_SWIPE;
            s->g_fingers = nf;
            s->sess_dead = 1;
            hold_end(s, 1, out, &n, max);
            centroid(s, &s->g_cx, &s->g_cy);
            s->g_cx -= cx; s->g_cy -= cy;
            s->g_tx = s->g_ty = 0;
            emit(out, &n, max, TPE_SWIPE_BEGIN, nf, 0, 0, 0);
        }
    }

    // movement in the gesture
    if (mode == TPE_M_SCROLL && s->mode == TPE_M_SCROLL && !changed_count) {
        int cx, cy;
        centroid(s, &cx, &cy);
        scroll_move(s, cfg, now, cx - s->g_cx, cy - s->g_cy, out, &n, max);
        s->g_cx = cx; s->g_cy = cy;
    } else if (mode == TPE_M_SCROLL && changed_count) {
        centroid(s, &s->g_cx, &s->g_cy);
    } else if (mode == TPE_M_SWIPE && !changed_count) {
        int cx, cy;
        centroid(s, &cx, &cy);
        int dx = cx - s->g_cx, dy = cy - s->g_cy;
        s->g_cx = cx; s->g_cy = cy;
        s->g_hist_t[s->g_hi & 7] = now; s->g_hist_x[s->g_hi & 7] = dx; s->g_hist_y[s->g_hi & 7] = dy; s->g_hi++;
        if (dx || dy) emit(out, &n, max, TPE_SWIPE_UPDATE, dx, dy, 0, 0);
    } else if (mode == TPE_M_PINCH && !changed_count) {
        int a, b;
        if (two(s, &a, &b) == 2) {
            struct tpe_slot *p = &s->s[a], *q = &s->s[b];
            int cx = (p->fx + q->fx) / 2, cy = (p->fy + q->fy) / 2;
            int d1 = dist(p->fx - q->fx, p->fy - q->fy);
            int ang = atan_deg(q->fy - p->fy, q->fx - p->fx);
            int rot = ang - s->g_ang_prev;
            if (rot > 180 * 256) rot -= 360 * 256;
            if (rot < -180 * 256) rot += 360 * 256;
            s->g_ang_prev = ang;
            int scale = (int)((long long)d1 * 65536 / s->g_dist0);
            emit(out, &n, max, TPE_PINCH_UPDATE, cx - s->g_cx, cy - s->g_cy, scale, rot);
            s->g_cx = cx; s->g_cy = cy;
        }
    }

    // the pointer
    // while two fingers are being judged, only one that was already pointing goes on
    if (mode == TPE_M_POINTER || (mode == TPE_M_DECIDE2 && s->pslot >= 0 && usable(&s->s[s->pslot]) &&
                                  s->s[s->pslot].travel > TAP_MOVE_UM)) {
        int want = -1;
        if (s->phys) {
            // click and drag: the finger that has moved most moves the pointer
            int best = -1;
            for (int i = 0; i < TPE_MAX; i++) {
                struct tpe_slot *c = &s->s[i];
                if (!c->present || c->why) continue;
                int d = dist(c->fx - c->px, c->fy - c->py);
                if (d > best) { best = d; want = i; }
            }
            if (s->pslot >= 0 && s->s[s->pslot].present && !s->s[s->pslot].why &&
                dist(s->s[s->pslot].fx - s->s[s->pslot].px, s->s[s->pslot].fy - s->s[s->pslot].py) * 2 >= best)
                want = s->pslot;
        } else if (s->pslot >= 0 && usable(&s->s[s->pslot]))
            want = s->pslot;
        else
            for (int i = 0; i < TPE_MAX; i++)
                if (usable(&s->s[i])) { want = i; break; }
        if (want >= 0) {
            struct tpe_slot *c = &s->s[want];
            int dx = c->fx - c->px, dy = c->fy - c->py;
            if (s->pslot != want) {
                s->vel_q4 = 0;
                s->pslot = want;
                if (changed_count) { dx = dy = 0; }
            }
            if (iabs(dx) > JUMP_UM || iabs(dy) > JUMP_UM) dx = dy = 0;
            if (landed && c->born_ms == now) dx = dy = 0;
            // while the touch can still be a tap the pointer stays put, so the click lands
            // where it was aimed
            int may_tap = cfg->tap && !s->phys && !s->sess_dead && (s->tap_state < 3 || s->tap_state == 5) &&
                          now - s->sess_ms <= cfg->tap_ms && c->travel <= TAP_MOVE_UM;
            if (!may_tap && now >= s->pref_ms && (dx || dy))
                pointer_move(s, cfg, f, dx, dy, out, &n, max);
        }
    } else if (mode != TPE_M_DECIDE2) {
        s->pslot = -1;
        s->vel_q4 = 0;
    }
    if (changed_count && nf != s->n_prev && s->n_prev > 0 && s->tap_state < 3 && s->pref_ms < now + SETTLE_MS)
        s->pref_ms = now + SETTLE_MS;

    // hold: fingers standing still
    if (!s->hold && nf > 0 && !s->phys && (mode == TPE_M_POINTER || mode == TPE_M_DECIDE2 || mode == TPE_M_DECIDE3)) {
        int still = 1;
        for (int i = 0; i < TPE_MAX; i++)
            if (usable(&s->s[i]) && s->s[i].travel > TAP_MOVE_UM) still = 0;
        if (still && now - s->sess_ms >= HOLD_MS) {
            s->hold = 1; s->hold_fingers = nf;
            emit(out, &n, max, TPE_HOLD_BEGIN, nf, 0, 0, 0);
        }
    } else if (s->hold) {
        for (int i = 0; i < TPE_MAX; i++)
            if (usable(&s->s[i]) && s->s[i].travel > TAP_MOVE_UM) { hold_end(s, 1, out, &n, max); break; }
    }

    // fingers up
    if (nf == 0 && s->sess) {
        hold_end(s, 0, out, &n, max);
        if (s->tap_state == 3) {
            if (cfg->drag_lock) s->tap_state = 4;
            else tap_release(s, out, &n, max);
        } else if (s->tap_state == 2) {
            // a second tap: the first click ends, the next begins below, or the drag lock ends
            tap_release(s, out, &n, max);
        } else if (s->tap_state == 5) {
            tap_release(s, out, &n, max);
            s->sess_dead = 1;
        }
        if (present == 0) {
            int cnt = s->sess_fingers;
            int button = cnt == 1 ? 1 : cnt == 2 ? 2 : cnt == 3 ? 4 : 0;
            long long held = now - s->sess_ms;
            if (cfg->tap && button && !s->phys) {
                int why = 0;
                if (s->sess_why == TPE_TYPING || (cfg->dwt && cfg->tap_guard && f->typing)) why = TPE_TYPING;
                else if (s->sess_dead) why = s->sess_why;
                else if (held > cfg->tap_ms) why = TPE_TOO_LONG;
                else if (cfg->tap_guard && s->sess_moved_before && s->sess_ms - s->sess_moved_before < 150) why = TPE_MOVING;
                if (why && (why == TPE_TYPING || why == TPE_MOVING))
                    emit(out, &n, max, TPE_TAP_REFUSED, why, cnt, 0, 0);
                if (!why && !s->sess_dead && !s->tap_state) {
                    emit(out, &n, max, TPE_BUTTON, button, 1, 0, 0);
                    if (cfg->tap_drag) {
                        s->tap_state = 1;
                        s->tap_mask = button;
                        s->tap_deadline = now + DRAG_WAIT_MS;
                    } else
                        emit(out, &n, max, TPE_BUTTON, 0, 1, 0, 0);
                }
            }
            s->sess = 0;
        }
    }
    if (present == 0) {
        s->sess = 0;
        s->pslot = -1;
        s->vel_q4 = 0;
    }

    s->mode = mode;
    s->n_prev = nf;
    return n;
}

int tpe_tick(struct tpe_state *s, const struct tpe_config *cfg, long long now,
             struct tpe_event *out, int max)
{
    int n = 0;
    if (s->tap_state == 1 && now >= s->tap_deadline) tap_release(s, out, &n, max);
    // a pad sends nothing while fingers stand still, so a hold starts here
    if (!s->hold && s->sess && s->n_prev > 0 && !s->phys && now - s->sess_ms >= HOLD_MS &&
        (s->mode == TPE_M_POINTER || s->mode == TPE_M_DECIDE2 || s->mode == TPE_M_DECIDE3)) {
        int still = 1;
        for (int i = 0; i < TPE_MAX; i++)
            if (usable(&s->s[i]) && s->s[i].travel > TAP_MOVE_UM) still = 0;
        if (still) {
            s->hold = 1; s->hold_fingers = s->n_prev;
            emit(out, &n, max, TPE_HOLD_BEGIN, s->n_prev, 0, 0, 0);
        }
    }
    (void)cfg;
    return n;
}

long long tpe_deadline(const struct tpe_state *s, const struct tpe_config *cfg)
{
    (void)cfg;
    if (s->tap_state == 1) return s->tap_deadline;
    if (!s->hold && s->sess && s->n_prev > 0 && !s->phys &&
        (s->mode == TPE_M_POINTER || s->mode == TPE_M_DECIDE2 || s->mode == TPE_M_DECIDE3)) return s->sess_ms + HOLD_MS;
    return 0;
}

int tpe_reset(struct tpe_state *s, struct tpe_event *out, int max)
{
    int n = 0;
    hold_end(s, 1, out, &n, max);
    end_gesture(s, s->still_ms, 1, out, &n, max);
    if (s->phys_mask || s->tap_state) emit(out, &n, max, TPE_BUTTON, 0, 0, 0, 0);
    tpe_init(s);
    return n;
}

// end of file.
