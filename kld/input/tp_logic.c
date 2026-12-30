// this turns touchpad contacts into pointer events, with y positive down and the
// wheel positive up. one finger taps, two fingers scroll, and palms are ignored.

#include "tp_logic.h"

static const struct tp_config g_default = {
    .tap_slop = 8,
    .tap_ms = 180,
    .scroll_step = 10,
    .palm_size = 30,
    .max_contacts = 3,
};

void tp_logic_init(struct tp_state *s, const struct tp_config *cfg)
{
    for (unsigned i = 0; i < sizeof(*s); i++)
        ((unsigned char *)s)[i] = 0;
    s->cfg = cfg ? *cfg : g_default;
}

static int iabs(int v) { return v < 0 ? -v : v; }

static int emit(struct tp_event *out, int ne, int max, int type, int dx, int dy,
                int buttons, int wheel, int tap)
{
    if (ne >= max)
        return ne;
    out[ne].type = type;
    out[ne].dx = dx;
    out[ne].dy = dy;
    out[ne].buttons = buttons;
    out[ne].wheel = wheel;
    out[ne].tap = tap;
    return ne + 1;
}

int tp_logic_frame(struct tp_state *s, const struct tp_frame *f,
                   struct tp_event *out, int max)
{
    const struct tp_config *cfg = &s->cfg;
    int ne = 0, n = 0, total = 0, first = -1;
    int sum_y = 0;
    long long sum_fy = 0;

    // a contact that was ever large or flagged as a palm stays one until lifted
    for (int i = 0; i < TP_MAX_CONTACTS; i++) {
        if (!f->c[i].active) {
            s->palm[i] = 0;
            continue;
        }
        total++;
        if (f->c[i].palm || f->c[i].size > cfg->palm_size)
            s->palm[i] = 1;
        if (s->palm[i])
            continue;
        if (first < 0)
            first = i;
        sum_y += f->c[i].y;
        sum_fy += f->c[i].fy;
        n++;
    }

    if (n > cfg->max_contacts) {
        // a hand on the pad: cancel the gesture so lifting it never taps
        s->prev_count = 0;
        s->gesture_dead = 1;
        n = 0;
        first = -1;
    }

    // gesture bookkeeping: from the first finger down to the last one up
    if (n > 0 && !s->in_gesture) {
        s->in_gesture = 1;
        s->down_ms = (int)f->now_ms;
        s->max_count = 0;
        s->moved = 0;
        s->gesture_dead = total > n;   // a resting palm: no tap from this touch
        for (int i = 0; i < TP_MAX_CONTACTS; i++)
            s->seen[i] = 0;
    }
    if (n > s->max_count)
        s->max_count = n;
    for (int i = 0; i < TP_MAX_CONTACTS; i++) {
        if (!f->c[i].active || s->palm[i])
            continue;
        if (!s->seen[i]) {
            s->seen[i] = 1;
            s->start_x[i] = f->c[i].x;
            s->start_y[i] = f->c[i].y;
        } else if (iabs(f->c[i].x - s->start_x[i]) > cfg->tap_slop ||
                   iabs(f->c[i].y - s->start_y[i]) > cfg->tap_slop) {
            s->moved = 1;
        }
    }

    // physical button first. two fingers on a clickpad press the right button,
    // and the mapping holds until the button is released
    int phys = f->buttons;
    if (phys && !s->phys)
        s->phys_right = (n >= 2);
    int mapped = (phys && s->phys_right) ? 2 : phys;
    s->phys = phys;
    if (phys)
        s->gesture_dead = 1;
    if (mapped != s->buttons) {
        s->buttons = mapped;
        ne = emit(out, ne, max, TP_EV_BUTTON, 0, 0, mapped, 0, 0);
    }

    // one finger moves. a changed finger count or slot restarts the reference
    // point, so lifting one of two fingers never jumps the pointer
    if (n == 1) {
        if (s->prev_count == 1 && s->prev_slot == first) {
            int dx = f->c[first].x - s->prev_x;
            int dy = f->c[first].y - s->prev_y;
            while ((dx || dy) && ne < max) {
                int cx = dx > 100 ? 100 : dx < -100 ? -100 : dx;
                int cy = dy > 100 ? 100 : dy < -100 ? -100 : dy;
                ne = emit(out, ne, max, TP_EV_MOVE, cx, cy, s->buttons, 0, 0);
                dx -= cx;
                dy -= cy;
            }
        }
        s->prev_x = f->c[first].x;
        s->prev_y = f->c[first].y;
        s->prev_slot = first;
    }

    // the scroll ends when a finger lifts: the reader may let the page run on
    if (s->scrolling && n != 2) {
        s->scrolling = 0;
        ne = emit(out, ne, max, TP_EV_SCROLL_END, 0, 0, s->buttons, 0, 0);
    }

    if (n == 2 && cfg->fine) {
        // every tenth of a millimetre counts. the sum of both fingers is kept, so half a step is
        // carried to the next report and nothing is lost
        if (s->prev_count == 2) {
            s->scroll_accum += (int)(sum_fy - s->prev_sum_fy);
            int v = s->scroll_accum / 2;
            if (v && ne < max) {
                s->scroll_accum -= v * 2;
                s->scrolling = 1;
                s->scroll_count++;
                ne = emit(out, ne, max, TP_EV_SCROLL, 0, 0, s->buttons, -v, 0);
            }
        } else {
            s->scroll_accum = 0;
        }
        s->prev_sum_fy = sum_fy;
    } else if (n == 2) {
        int avg = sum_y / 2;
        if (s->prev_count == 2) {
            s->scroll_accum += avg - s->prev_avg_y;
            while (s->scroll_accum >= cfg->scroll_step) {
                ne = emit(out, ne, max, TP_EV_SCROLL, 0, 0, s->buttons, -1, 0);
                s->scroll_accum -= cfg->scroll_step;
                s->scroll_count++;
            }
            while (s->scroll_accum <= -cfg->scroll_step) {
                ne = emit(out, ne, max, TP_EV_SCROLL, 0, 0, s->buttons, 1, 0);
                s->scroll_accum += cfg->scroll_step;
                s->scroll_count++;
            }
        } else {
            s->scroll_accum = 0;
        }
        s->prev_avg_y = avg;
    }

    // all fingers up: a short still touch is a tap
    if (n == 0 && total == 0 && s->in_gesture) {
        int button = s->max_count == 1 ? 1 : s->max_count == 2 ? 2 : 0;
        if (button && !s->moved && !s->gesture_dead && !s->buttons &&
            (int)f->now_ms - s->down_ms <= cfg->tap_ms) {
            ne = emit(out, ne, max, TP_EV_BUTTON, 0, 0, button, 0, 1);
            ne = emit(out, ne, max, TP_EV_BUTTON, 0, 0, 0, 0, 1);
            s->tap_count++;
        }
        s->in_gesture = 0;
        s->gesture_dead = 0;
    }

    s->prev_count = n;
    return ne;
}

// end of file.
