// live_wallpaper: animated (video) wallpapers for the desktop. the decoding runs in ring 3
// (kwallpaperd, userprogs/kwallpaperd.c) on the program cpus. it fills a small ring of output sized
// pictures in a memfd that the kernel pins (see livewp_proto.h).
#pragma once
#include "../kernel/types.h"

struct Process;

namespace LiveWP {

enum Opt {
    OPT_FIT = 0,      // KwpFit: fill / fit / stretch / center
    OPT_FPS,          // frame-rate cap, 0 = the clip's own
    OPT_BATTERY,      // on battery: POL_RUN / POL_DRIFT / POL_PAUSE
    OPT_POWER,        // power-saver plan: same choices
    OPT_COVERED,      // covered by a maximised / full screen window: same choices
    OPT_XFADE_MS,     // crossfade length, 0 = cut
    OPT_COUNT
};
enum Policy { POL_RUN = 0, POL_DRIFT = 1, POL_PAUSE = 2 };

// boot: flags from the kernel command line (call before the desktop starts).
void SetEnabled(bool on);         // false with kurono.wallpaper.anim=0
bool Enabled();
void SetBench(bool on);           // kurono.wallpaper.bench=1: every frame is a wallpaper frame and the decoder rests, to measure
void SetRingSlots(int n);         // kurono.wallpaper.slots=2..4 (default 3)
void SetWorkers(int n);           // kurono.wallpaper.workers=1..4 (default 2)
void SetBootSource(const char* path);   // kurono.wallpaper.live=PATH (tests): output 0
void SetLocked(bool on);          // lock screen up / down
void LoadConfig();                // /etc/kurono/livewp.conf, once kvfs + persist are up

// settings (gui thread: the settings service applies these as actions)
void SetSource(int out, const char* src);   // "" turns that output's live wallpaper off
// the same for this session only: livewp.conf keeps the user's choice. the
// setup plays its clip this way and puts the old source back after.
void SetSessionSource(int out, const char* src);
// play at full rate whatever the battery, the power plan or covering windows
// say (the setup's scene is the screen).
void SetForceRun(bool on);
// battery saver: pause every output for this session (gui thread). wins over
// the battery/plan policies and is cleared again when the saver turns off.
//
void SetSaverPaused(bool on);
// a frame-rate cap for this session only, 0 = none (the setup halves the clip
// while the install runs). wins over OPT_FPS when lower.
void SetSessionFpsCap(int fps);
void SetSessionXfadeMs(int ms);   // > 0: this session's crossfade length (the setup's scenes), not saved
const char* Source(int out);                // "" when none
void SetOption(int opt, int v);
int  Option(int opt);
bool AnyLive();                   // some output has a source and anim is on
// settings asks the daemon to rewrite its catalog (KWP_CATALOG + thumbnails)
void RequestScan();
bool LazyScan();                  // settings scans only when the section is looked at
void SetLazyScan(bool on);        // kurono.livewp.lazyscan=0
bool ScanWanted();
uint32_t ScanDone();              // last scan request the daemon finished
bool Failed(int out);             // that output's source could not be played
// read a small file the daemon wrote (the catalog, a thumbnail): kvfs in the
// kernel, the file system in the ring-3 settings app. bytes or <0.
int ReadFile(const char* path, void* buf, int cap);

// compositor (gui thread)
void FrameBegin();                // top of every composite, before damage is collected
// the picture to blit for output `out` this frame, or null (static path).
// w,h are the ring's size (== the output's), rows are w pixels apart. `ident`
// stays the same across frames of one attach so the wallpaper's "changed"
// check does not turn every new frame into a full repaint: FrameBegin already
// damaged what the new frame changes.
const uint32_t* Picture(int out, int* w, int* h, const void** ident);
// crossfade: snapshot what is on screen (call before the picture changes).
// cache is the outgoing w x h picture (the static cache or a ring slot).
void BeginFade(const uint32_t* cache, int w, int h);
// during a fade the blend of the snapshot and `target` (w x h), else target.
const uint32_t* FadeCompose(const uint32_t* target, int w, int h, const void** ident);
bool Fading();
bool Playing();
// output 0 since attach, false with no live wallpaper (drag log)
bool Counters(uint32_t* shown, uint32_t* late, uint32_t* drops, uint32_t* waits, uint32_t* forced, uint32_t* pause);   // the primary shows a live picture that is not paused
bool TookPicture();   // the last FrameBegin marked the visible part of a new picture
// output's ring is attached but its first picture is not in yet (at most 4 s)
bool Waiting(int out);

// SYS_KWP_CALL from the daemon (ring 0, interrupts on)
int64_t Call(Process* cur, uint32_t op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);

// supervisor (kurono_kernel.cpp)
void SetOwner(uint64_t address_space);
bool DaemonAlive();
void OwnerGone();                 // daemon exited: freeze the frame on screen, unpin the rings
void Census(char* out, int max);  // one [livewp] line (heartbeat)

}  // namespace LiveWP

// end of file.
