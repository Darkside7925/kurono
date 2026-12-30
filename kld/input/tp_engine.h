// tp_engine: what a touchpad's contacts mean. pure C, no allocation, no clock and no
// floating point, so the same file runs in the kernel and in host tests. positions come
// in micrometres on the pad (the driver turns device units into real units), pointer
// movement goes out in screen pixels, scrolling in wl_pointer axis sense. the model is
// libinput's: thresholds in millimetres and milliseconds.

#ifndef KURONO_TP_ENGINE_H
#define KURONO_TP_ENGINE_H

#ifdef __cplusplus
extern "C" {
#endif

#define TPE_MAX 5

struct tpe_contact {
    int active;
    int palm;              // the pad says this is not a finger
    int x, y;              // micrometres from the pad's top left
    int major;             // contact width in micrometres, 0 = the pad does not say
};

struct tpe_frame {
    struct tpe_contact c[TPE_MAX];
    int buttons;           // physical clickpad button, bit0
    long long now_ms;      // kernel clock: timeouts
    unsigned dt_us;        // time since the last report by the pad's own clock, 0 = unknown
    int typing;            // a character was typed a moment ago
    long long key_ms;      // when the last one was, on the clock of now_ms; 0 = not known
};

enum tpe_click { TPE_CLICK_FINGERS = 0, TPE_CLICK_CORNER = 1, TPE_CLICK_AREAS = 2 };

struct tpe_config {
    int pad_w_um, pad_h_um;
    int px_per_mm_q8;      // pointer pixels per millimetre at normal speed, x256
    int speed;             // -100..100
    int flat;              // 1: no acceleration
    int tap, tap_drag, drag_lock, tap_guard, tap_ms;
    int click_method;      // enum tpe_click
    int natural;
    int scroll_speed;      // percent
    int scroll_lock;
    int dwt;               // disable while typing
    int palm_edge_um, palm_size_um;
    int jitter_um;
};

enum tpe_type {
    TPE_MOVE = 1,          // a: dx pixels, b: dy pixels (down positive)
    TPE_BUTTON,            // a: mask 1 left, 2 right, 4 middle; b: 1 from a tap
    TPE_SCROLL,            // a: horizontal, b: vertical, in 1/120 notch, + = right/down
    TPE_SCROLL_END,        // a, b: speed at the lift in 1/120 notch per second
    TPE_SWIPE_BEGIN,       // a: fingers
    TPE_SWIPE_UPDATE,      // a: dx um, b: dy um since the last update
    TPE_SWIPE_END,         // a: cancelled; b, c: speed um/s x and y at the end
    TPE_PINCH_BEGIN,       // a: fingers
    TPE_PINCH_UPDATE,      // a: dx um, b: dy um, c: scale x65536 (against the start), d: rotation delta, degrees x256
    TPE_PINCH_END,         // a: cancelled
    TPE_HOLD_BEGIN,        // a: fingers
    TPE_HOLD_END,          // a: cancelled
    TPE_CONTACT_DOWN,      // a new finger: scrolling that still runs stops
    TPE_TAP_REFUSED,       // a: enum tpe_why, b: fingers
    TPE_PALM,              // a: enum tpe_why, b: x um, c: y um
};

enum tpe_why { TPE_OK = 0, TPE_TYPING, TPE_MOVING, TPE_PALM_FLAG, TPE_PALM_SIZE, TPE_PALM_EDGE, TPE_TOO_LONG, TPE_MOVED };

struct tpe_event { int type, a, b, c, d; };

enum tpe_mode { TPE_M_NONE = 0, TPE_M_POINTER, TPE_M_DECIDE2, TPE_M_SCROLL, TPE_M_PINCH, TPE_M_DECIDE3, TPE_M_SWIPE, TPE_M_DONE };

struct tpe_slot {
    int present;
    int why;               // palm reason, 0 = a finger
    int typed_on;          // keys went down after it landed: a palm
    int edge;              // began in the edge strip, not yet let go
    int rest;              // a resting thumb or finger: left out of everything
    long long born_ms;
    int sx, sy;            // where it began
    int fx, fy;            // filtered position
    int px, py;            // filtered position in the last report
    int rx, ry;            // raw position
    int travel;            // farthest from the start, um
    int gx, gy;            // position when the current gesture began
};

struct tpe_state {
    struct tpe_slot s[TPE_MAX];
    int mode;
    int n_prev;            // fingers in the last report
    int pslot;             // the finger that moves the pointer, -1 none
    long long pref_ms;     // no pointer movement before this (finger count just changed)
    int vel_q4;            // smoothed finger speed, mm/s x16
    long long remx, remy;  // sub pixel remainder, 1/65536 px
    long long moved_ms;    // the pad last moved the pointer

    // a touch from the first finger down to the last up, for taps
    int sess, sess_fingers, sess_dead, sess_why;
    long long sess_ms;
    long long sess_moved_before;   // moved_ms when it began

    int phys, phys_mask;   // clickpad button and what it became

    int tap_state;         // 0 none, 1 tapped (button down, waiting), 2 second touch, 3 dragging, 4 locked, 5 locked and touched
    int tap_mask;
    long long tap_deadline;

    // scroll
    int sc_axis;           // 0 both, 1 vertical, 2 horizontal
    long long sc_remh, sc_remv;    // 1/120 notch x1000
    long long sc_hist_t[8];
    int sc_hist_h[8], sc_hist_v[8], sc_hi;
    int sc_cross, sc_main;

    // gesture
    int g_fingers;
    int g_cx, g_cy;        // centroid at the last update
    int g_dist0;           // finger distance when the pinch began
    int g_ang_prev;        // degrees x256
    long long g_hist_t[8];
    int g_hist_x[8], g_hist_y[8], g_hi;
    int g_tx, g_ty;        // total swipe movement

    int hold;              // hold gesture open
    int hold_fingers;
    long long still_ms;    // nothing has moved since
};

void tpe_default_config(struct tpe_config *c, int pad_w_um, int pad_h_um);
void tpe_init(struct tpe_state *s);
// one report. returns the number of events written
int tpe_frame(struct tpe_state *s, const struct tpe_config *cfg, const struct tpe_frame *f,
              struct tpe_event *out, int max);
// timeouts that run without reports (tap release, hold).
int tpe_tick(struct tpe_state *s, const struct tpe_config *cfg, long long now_ms,
             struct tpe_event *out, int max);
// when tpe_tick wants to run next, 0 = never
long long tpe_deadline(const struct tpe_state *s, const struct tpe_config *cfg);
// everything down goes up: the driver went away, the pad was switched off
int tpe_reset(struct tpe_state *s, struct tpe_event *out, int max);

// the acceleration curve: gain x1024 for a finger speed in mm/s
int tpe_gain(int mm_s);

#ifdef __cplusplus
}
#endif
#endif
// end of file.
