// tp_logic: pure touchpad-slot to pointer-event logic for the KLD touchpad.
//
// no kernel or shim headers: the same translation unit runs in the container,
// in the host expectation tests, and (later) behind the broker. coordinates are
// screen coordinates, y positive down; wheel is +up.

#ifndef KLD_TP_LOGIC_H
#define KLD_TP_LOGIC_H

#define TP_MAX_CONTACTS 5

struct tp_contact {
    int active;
    int x, y;
    int fy;         // y again in 1/120 of a wheel notch, for the scroll
    int size;       // contact width/area; palm rejection threshold
    int palm;       // the device says this contact is not a finger
};

struct tp_frame {
    struct tp_contact c[TP_MAX_CONTACTS];
    int n;          // active contacts reported by i2c-hid
    int buttons;    // physical button state, bit0 left
    unsigned now_ms;
};

enum tp_event_type {
    TP_EV_MOVE = 0,
    TP_EV_BUTTON = 1,
    TP_EV_SCROLL = 2,
    TP_EV_SCROLL_END = 3,  // the fingers left the pad after a scroll
};

struct tp_event {
    int type;
    int dx, dy;     // move: screen delta, y positive down
    int buttons;    // button: full left/right/middle bitmask
    int wheel;      // scroll: +up / -down clicks, with cfg.fine 1/120 of one
    int tap;        // button: comes from a tap, not the physical button
};

struct tp_config {
    int tap_slop;    // max movement for a tap
    int tap_ms;      // max down time for a tap
    int scroll_step; // y pixels per wheel click
    int palm_size;   // contact size above which the frame is ignored
    int max_contacts;// more contacts than this are ignored
    int fine;        // scroll by the real distance (fy), not in whole clicks
};

struct tp_state {
    struct tp_config cfg;
    int prev_count;
    int prev_slot;
    int prev_x, prev_y;
    int prev_avg_y;
    int in_gesture;
    int gesture_dead;               // no tap from this touch
    int down_ms;
    int max_count;
    int moved;
    int buttons;
    int phys, phys_right;
    int scroll_accum;
    long long prev_sum_fy;
    int scrolling;                  // this touch has scrolled
    int tap_count;
    int scroll_count;
    char palm[TP_MAX_CONTACTS];
    char seen[TP_MAX_CONTACTS];
    int start_x[TP_MAX_CONTACTS], start_y[TP_MAX_CONTACTS];
};

void tp_logic_init(struct tp_state *s, const struct tp_config *cfg);
int tp_logic_frame(struct tp_state *s, const struct tp_frame *f,
                   struct tp_event *out, int max);

#endif
// end of file.
