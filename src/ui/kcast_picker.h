#pragma once
#include <stdint.h>
//  the window that asks "what should the others see?" before a program gets a picture of the screen.
//  it only shows and asks. who asks, what can be shared and the pictures come from kcast.cpp; the answer goes
//  back there. drawn over the windows by the desktop frame, owns pointer and keyboard while open.
namespace KCastPicker {

struct Source {
    int  kind;            // KCAST_SCREEN or KCAST_WINDOW
    int  id;              // output index or window id
    int  icon;            // AppIcons id, -1 none
    int  x, y, w, h;      // where it stands on the desktop: the tile starts there and goes back there
    bool on_desk;         // false: minimised or on another workspace, it grows in place instead
    char name[48];        // "Whole screen", "Files"
};
const int MAX_SOURCES = 40;

struct Request {
    char app[48];         // the name the kernel looked up, never one the program sent
    int  app_icon;
    bool cursor_choice;   // the program can take the pointer in the picture: show the switch
    int  n;               // windows front to back, the way they lie on each other; screens anywhere
    Source src[MAX_SOURCES];
};

// a live picture of a source, at most want_w wide. the pixels stay valid until the next call for the same source.
// gen changes when the picture changed. false: none yet, the tile shows the app icon.
typedef bool (*PictureFn)(int kind, int id, int want_w, const uint32_t** px, int* w, int* h, uint32_t* gen);
// called once. ok false: the person said no, closed it, or it timed out (why: 1 no, 2 time)
typedef void (*AnswerFn)(void* ctx, bool ok, int why, int kind, int id, bool cursor);

bool Open(const Request& r, PictureFn pic, AnswerFn answer, void* ctx);   // false: one is open already
void SourceGone(int kind, int id);     // a window closed while the picker is open
void Cancel();                         // the asking program died: closes without an answer
bool IsOpen();
bool Key(int key, bool pressed, bool shift, bool ctrl, bool alt);   // input thread, true = eaten
bool HandleInput(int mx, int my, bool down, bool clicked);          // desktop frame, true = swallowed
void Render();                         // desktop frame, after the windows and the bars
bool Animating();
// whole numbers only here: kcast.cpp is built without sse, a float would arrive as rubbish.
// while a window is shared: the red frame around it. stopped < 0: live, else ms since it ended, it falls to pieces
// and returns false once nothing is left.
bool LiveFrame(int x, int y, int w, int h, int stopped_ms);
// the mark in the bar: app, ms since it began (it slides in), pointer over stop. gives back its own box and the stop
// button's.
void LiveMark(const char* app, int more, uint32_t ms, bool hot, int box[4], int stop[4]);
// what the desktop frame has to draw: 0 all as usual, 1 all (it is copied), 2 all but the windows (copied too),
// 3 nothing, the picker draws the whole screen. SceneDone() comes last in a frame of 1 or 2.
int  Stage();
void SceneDone();
void TestTick();         // kurono.kcastpick=SECONDS: opens it once with the windows that are there, shares nothing

}  // namespace KCastPicker
