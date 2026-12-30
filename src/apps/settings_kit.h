//  kurono os - settings control kit internals shared by the kit and the shell
#pragma once
#include "system_settings.h"

#if defined(KUI_BACKEND_WAYLAND)
#include <stdio.h>
// [sett] lines: one per event a person understands; [sett+] the numbers behind it. 200 lines per call site a boot.
#define SETT_LOG(tag, ...) do { static int sett_n_ = 0; if (sett_n_++ < 200) fprintf(stderr, tag " " __VA_ARGS__); } while (0)
#else
#define SETT_LOG(tag, ...) do {} while (0)
#endif
namespace SKit {

enum Pass { P_LAYOUT = 0, P_DRAW = 1, P_EVENT = 2, P_SEARCH = 3 };
enum Ev   { EV_NONE = 0, EV_CLICK, EV_DOWN, EV_UP, EV_MOVE, EV_KEY, EV_PICK };

// key codes the kit understands (printables arrive as themselves).
enum Keys {
    K_BS = 8, K_TAB = 9, K_ENTER = 10, K_ESC = 27, K_SPACE = 32,
    K_UP = 0x90, K_DOWN = 0x91, K_LEFT = 0x92, K_RIGHT = 0x93,
    K_HOME = 0x94, K_END = 0x95, K_PGUP = 0x96, K_PGDN = 0x97, K_DEL = 0x98, K_BTAB = 0x99,
};

// icon ids (vector, drawn at any size).
enum Icons {
    IC_NETWORK = 0, IC_DISPLAY, IC_SOUND, IC_POWER, IC_APPEARANCE, IC_A11Y, IC_SECURITY,
    IC_STORAGE, IC_DEVICES, IC_SYSTEM, IC_ABOUT, IC_SEARCH, IC_CHEV_R, IC_CHEV_UD, IC_CHECK,
    IC_LOCK, IC_CLEAR, IC_WIFI_SMALL, IC_ETHERNET, IC_USER, IC_GENERIC, IC_CHEV_L, IC_LINUX, IC_GLOBE, IC_KEYBOARD,
    IC_BELL, IC_BLUETOOTH, IC_PRINTER, IC_TOUCHPAD, IC_WINDOWS, IC_SHIELD, IC_BAG, IC_PLUS, IC_BACK, IC_COUNT
};

struct Pop {
    uint32_t id;
    bool     open;
    int      ax, ay, aw, ah;   // anchor (screen)
    int      n, sel, hi;
    char     items[40][44];
    int      off, vis;         // first row shown and rows shown, long lists scroll
    uint32_t t_open;
};

struct Ctx {
    Pass pass;
    uint32_t now;
    // content column + viewport (screen coords)
    int col_x, col_w;
    int view_x, view_y, view_w, view_h;
    int origin_y;             // screen y of content y=0 (view_y - scroll)
    int y;                    // running content y
    int content_h;
    int page;
    uint32_t page_ms;
    int dir;                  // +1 page entered from below, -1 from above
    // groups
    bool in_group;
    int  group_seq, group_y0, row_in_group;
    int  group_h[64];
    const char* title;        // of the open section
    int  hang;                // width of the margin the section name stands in, 0 = above its settings
    int  row_x, row_w;        // the settings column
    bool tucked;              // narrow page: the row stands on the line of the heading that says the same
    int  group_top, head_h;   // where the section starts, how tall its name and note are
    int  last_kind;           // the row before this one: none, a setting, a fact
    bool any, panel;          // something is on the page already; the section has a panel behind it
    int  wide_y;
    int  press_x, press_y;    // where the button went down in a Zone
    bool dragged;
    // focus
    int  focus_count, focus;
    bool focus_visible;       // keyboard navigation in progress: draw focus rings
    uint32_t focus_id;
    uint32_t down_id;         // control that took the last EV_DOWN (slider drags)
    uint32_t down_ms;
    int  focus_y0, focus_y1;  // content y span of the focused row
    // pointer (screen coords)
    int  mx, my;
    bool down;
    bool pointer_ok;          // pointer is over the viewport, not under the popover
    uint32_t hot, active;
    // event
    Ev   ev;
    int  ev_x, ev_y, ev_key;
    bool consumed, changed, committed, submitted;
    uint32_t pick_id;
    int  pick_index;
    // ids
    uint32_t id_stack[8];
    int  id_sp;
    uint32_t group_id;
    // drawing state
    bool animating;
    int  alpha;               // 0..255 multiplier for page fades
    int  dy;                  // draw-only vertical offset (stagger rise)
    uint32_t under;           // colour under the current drawing (text fades into it)
    // search
    const char* query;
    bool search_hit;
    const char* hit_label;    // the first row that matched
    int  first_hit_y;         // content y of the first row matching the query
    int  first_hit_f;         // and the first control in it, by focus index
    // text editing
    uint32_t edit_id;
    uint32_t edit_ms;
    bool edit_next;          // the next field on the page takes the keyboard: a button just opened it
    bool edit_seen;          // the field being typed into is still on the page
    uint32_t pw_ms;          // last click or typing in a password field
    uint32_t pw_drop_ms;     // last keys dropped for it, for the log
    // popover
    Pop pop;
    // navigation request from GoTo
    char goto_id[24];
    bool reduced;             // reduced motion / animations off
    bool smooth;              // false with kurono.settings.smooth=0: the old springs and scroll
    int  fresh, replay;       // [setst] springs made again on a settled page / ones that grew in again
};

extern Ctx C;

// the look: shape, not colour. one per shell theme
struct Look {
    const char* id;
    int  r;           // corner of a control
    int  rule;        // over a section: 0 none, 1 hairline, 2 heavy ink, 3 graduations, 4 black bar
    int  mark;        // the open page in the sidebar: 0 fill, 1 seam, 2 plate, 3 dot, 4 route line, 5 pill, 6 underline
    int  ctl;         // controls: 0 flat, 1 ink and offset shadow, 2 rings, 3 thick outline, 4 enamel rim, 5 engraved
    int  title_face;  // 0 semibold inter, 3 red hat display black, 4 bold
    bool upper;       // titles in capitals
    bool panel;       // a panel behind each section
    int  gap;         // between sections
    int  page_ms, slide;   // how a page comes in
};
const Look& L();

// theme
void ThemeUpdate();           // per frame: reads ui.appearance + accent, crossfades
bool ThemeAnimating();

// clip stack (also pushes onto Graphics so text clips too)
void PushClip(int x, int y, int w, int h);
void PopClip();
void ResetClip(int x, int y, int w, int h);

// drawing
void Shadow(int x, int y, int w, int h, int r, int spread, int dy, int alpha);
int  TextFit(int x, int y, float px, const char* s, uint32_t c, int maxw, bool bold = false);
int  TextW(float px, const char* s, int face);          // face 0 regular, 1 semibold, 2 mono, 3 display black, 4 display bold
int  TextIn(int x, int y, float px, const char* s, uint32_t c, int face);
int  Paragraph(int x, int y, float px, const char* s, uint32_t c, int maxw, int lh, int face, bool draw);   // returns its height
bool WarmStep(uint32_t budget_us, uint64_t (*now)());
uint32_t CtlBox(int x, int y, int w, int h, int kind, float hv, float pv);   // the body of a control, returns the ink on it
uint32_t Fade(uint32_t c);    // mix toward C.under by C.alpha

// pass control
void BeginPass(Pass p);
void EndPass();
bool Match(const char* hay, const char* needle);

// popover (drawn by the shell after the page; events routed first)
void DrawPopover(int win_x, int win_y, int win_w, int win_h);
void PopoverWheel(int delta);                     // positive scrolls up
bool PopoverEvent(Ev ev, int x, int y, int key);   // true if consumed
void ClosePopover();

// one call per drawn frame: a spring not asked for in the last frame was off screen
void NewFrame();
// animation table upkeep
void AnimSweep();
// spring that starts from `seed` the first time the id is seen (grow-in bars)
float SpringSeed(uint32_t id, float target, int kind, float seed);
// eased 0..1 progress of a one-shot tween started at t0 (out-cubic), marks animating
float Ease(uint32_t t0, int delay_ms, int dur_ms);

}
// end of file.
