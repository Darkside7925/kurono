#pragma once
#include "../kernel/types.h"

namespace GfxTrace {

enum Phase {
    PH_IN = 0,   // device poll + input event drain
    PH_WM,       // window-manager / desktop update (motion, layout)
    PH_DMG,      // damage compute (scissor rounds, dirty rects)
    PH_BG,       // wallpaper / desktop background
    PH_WIN,      // window composite (bodies, titlebars, content)
    PH_FX,       // modern_draw: rounded corners, shadows, blur
    PH_TEXT,     // TTF glyph draw
    PH_CUR,      // software cursor
    PH_PRESENT,  // copy to fb / igpu flip / vblank wait
    PH_COUNT
};

// parsed once at boot (kurono.gfxtrace=N). 0 = off.
void Configure(int level);
int  Level();
// the hot-path guard: one load, inlined.
extern volatile bool g_on;
inline bool On() { return g_on; }

// frame path (call only while On())
uint64_t NowUs();
void FrameBegin(uint64_t start_ns, uint64_t busy_ms);
// the pacer wait is not frame work: exclude it from total and from the steps.
void PacerBegin();
void PacerEnd(uint64_t busy_ms);
void FrameEnd(uint64_t end_ns, uint64_t busy_ms);
// the pacer's period and whether the frame started past its deadline.
void NotePacer(uint32_t period_ns, bool late);
// ambient phase: the span since the last mark belongs to the previous phase.
void Mark(Phase p);
// nested span (a function that draws one category): restores the previous
// ambient phase on exit.
void Enter(Phase p);
void Exit();
// scoped nested span; nothing at all (a bool) when tracing is off.
struct Scope {
    bool active;
    explicit Scope(Phase p) : active(g_on) { if (active) Enter(p); }
    ~Scope() { if (active) Exit(); }
};
// time the gui loop spent waiting for kls at a LayerLock call.
void NoteKlsWait(uint64_t ns);
// the UTC us stamp of the last delivered pointer motion, called at the present:
// lat_in_us is then how old the pointer position this frame displays already is
// (device poll -> photon). the early poll measures it from the loop top, the
// late poll from just before the render.
void NoteInputEvent(uint64_t event_us);
// heap hot path counters (heap.cpp); no-ops unless tracing.
void NoteHeap(size_t bytes);
// a TTF glyph cache miss (font.cpp).
void NoteTextMiss();
uint64_t HeapAllocCount();
uint64_t HeapAllocBytes();
uint32_t TextMissCount();

// consumer context (never the frame path)
// read new ring records into the per-second window, emit [ftrace]/[fstall]
// (and [fr] at level 2). self-rate-limited to one summary per second.
void Dump();
// shell `gfxtrace`: format the last frames + a histogram into out.
int DumpLast(char* out, int cap);

}  // namespace GfxTrace

// end of file.
