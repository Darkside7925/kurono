#pragma once
//  kurono os - virtual workspaces (desktops)
//
//  The model of the workspace feature lives here and in the window manager:
//  every window has a workspace and an optional sticky flag ("show on all"),
//  there is one current workspace, and switching slides the desktop layer.
//  This header is deliberately ring-3 safe (plain ints only, no Window): the
//  ring-3 Settings page includes it and answers the same functions over the
//  settings service (kui/ring3/kui_r3_settings.cpp).
//
//  config (ui.conf, persisted):   ws.count (1..9, default 4)
//                                 ws.alttab_all (bool, default 0)
//                                 ws.anim (bool, default 1)
//  boot self test:                kurono.wstest=1 | =seed | =overview

namespace Workspaces {

enum { MAX = 9 };

// configuration
void ReloadFromConfig();                 // read ws.* from ui.conf and apply
int  Count();                            // 1..9
void SetCount(int n);                    // clamp, persist, re-home windows
bool AltTabAll();                        // false: alt-tab current workspace only
void SetAltTabAll(bool all);
bool AnimationEnabled();                 // switch slide on
void SetAnimationEnabled(bool on);

// model
int  Current();                          // 0-based current workspace
void SwitchTo(int ws, bool animate = true);
void Next();                             // clamp at the last workspace (no wrap)
void Prev();                             // clamp at the first
void MoveFocusedNext();                  // take the focused window along
void MoveFocusedPrev();

int  OfWindow(int win_id);               // workspace index, -1 if sticky or unknown
bool IsSticky(int win_id);               // "show on all workspaces"
void SetSticky(int win_id, bool on);
bool MoveWindow(int win_id, int ws);     // move it, do not change focus or current

// queries for indicators / overview / dock
bool WindowShown(int win_id);            // on the current workspace, or sticky
bool WindowOnOther(int win_id);          // alive, not sticky, on another workspace
int  CountOn(int ws);                    // windows assigned to ws (sticky included)
int  WindowsOn(int ws, int* ids, int max);   // ids on ws, z-order bottom -> top
int  ShownCount();                       // windows visible on the current workspace

// animation / render support (the window manager uses these)
bool  Switching();                       // a switch slide is in flight
inline bool Animating() { return Switching(); }   // the indicator's repaint hook
float SlideProgress();                   // 0..1 of the current slide (indicator)
void  Tick();                            // step the slide; called from FrameTick
// the touchpad's slide: it follows the fingers. offset in workspaces from where it
// began (+ = the next one); the end picks a workspace by offset and speed
bool  SwipeBegin();
void  SwipeTo(float offset);
int   SwipeEnd(float velocity, bool cancel);
int   DrawOffsetPx(int win_id);          // horizontal slide offset of a window
void  EnsureVisibleFor(int win_id);      // switch to its workspace if hidden
void  RehomeFocus();                     // focus a visible window if the focused one is hidden

// overview integration (the overview installs these)
typedef bool (*KeyFn)(int key, bool pressed, bool shift, bool ctrl,
                      bool alt, bool super);
void SetOverviewKeyHandler(KeyFn fn);
void SetOverviewOpenFn(bool (*fn)());
bool OverviewOpen();
// every key edge the shell sees passes here first; true = consumed by the overview.
bool OverviewKey(int key, bool pressed, bool shift, bool ctrl,
                 bool alt, bool super);
void RequestOverviewToggle();
bool TakeOverviewToggle();

// boot self test
void BootInit(bool selftest, bool seed, bool overview);

}  // namespace Workspaces
