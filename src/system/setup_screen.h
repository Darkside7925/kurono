// setup_screen: kurono's full screen setup. it draws over the whole output instead of the desktop. the
// girl-in-the-grass clip plays behind everything (the live wallpaper ring, decoded by kwallpaperd on
// the program cpus). the screens that need input sit on a frosted panel. while the install runs, the
// panel gives way to a low scrim with a glowing bar and a fact now and then.
#pragma once
#include "../kernel/types.h"

namespace SetupScreen {

// boot: kurono.setup.classic=1, kurono.setup.video=PATH (a .kvid or
// kurono:NAME.KVD, overrides the picked clip), kurono.installer.auto=1 drives
// the screens for a headless test. call before the desktop starts.
void SetClassic(bool on);
void SetMirror(int mode);   // several screens: 0 own layout (kurono.setup.mirror=0), 1 scaled copy (=scale), 2 native (default)
bool Classic();
void SetVideoOverride(const char* src);
void SetAuto(bool on);
// kurono.setup.hold=PAGE: with kurono.installer.auto=1, stop the driver on that
// page (a page name from kPageName, e.g. "timezone") so a headless screendump /
// synthetic keys can look at it.
void SetHoldPage(const char* name);
void SetFullRate(bool on);   // kurono.setup.fullrate=1: 60 fps during the install too
void SetRenderKls(bool on);  // kurono.setup.kls=1: draw the frame holding kls (old way)
// kurono.setup.linux=alpine|debian|none: what kurono.installer.auto=1 picks on the linux page
void SetAutoLinux(const char* lx);
// kurono.setup.lxdisk=file|part[:GB]: where kurono.installer.auto=1 puts linux
void SetAutoLinuxDisk(const char* v);
void SetAutoReinstall(bool on);   // kurono.setup.reinstall=1, with the auto driver only
void SetAutoGptFix(bool on);      // kurono.setup.gptfix=1, the same
// kurono.lxpart=0: no "Its own partition" choice; linux is always a file inside KURONO (old)
void SetLinuxPartAllowed(bool on);
// kurono.setup.boot=shared|own: where the boot files go for kurono.installer.auto=1
// (the layout page's two cards; a person still picks them).
void SetAutoBoot(const char* v);
// kurono.setup.look=v1: the look before the redesign (no account step)
void SetLookV1(bool on);
// kurono.setup.firstboot=0: no hand-off (the installer downloads linux itself
// and the installed system logs in as "user", as before); 1 (default): the
// installer writes SETUP.CFG and the first boot finishes the setup (skipped by
// kurono.installer.auto=1); 2 (=test): with the auto driver too, which then
// also types a test account on the first boot
void SetAccountMode(int mode);

// registers the setup clips the installer kernel links under
// /system/share/setup (no copy: the files point at the kernel image).
void RegisterClips();

// opens the setup over the desktop. false when it cannot (classic mode, not a
// 32 bpp framebuffer, no font): the caller opens the kui installer instead.
bool Open();
// open once the gui loop is up (the "Kurono Setup" grub entry).
void OpenAtBoot();
// the installed system's first boot (SETUP.CFG pending, system/setup_state.h):
// the same setup opens with the rest of the questions, downloads linux and
// the drivers, tests the system and restarts into the sign-in screen.
void OpenFirstBoot();
// the setup can draw here (32 bpp, a font, not classic). the first boot falls
// back to the lock screen's first-account wizard when it cannot.
// the live stick: the first page (install, or try live mode) over the desktop. SkipWelcome: the
// installer started from there goes on to its next page by itself.
void OpenLiveWelcome();
void SkipWelcome();
void SetBesideLive();   // "try live mode" restarts into the live system of the same stick
bool CanOpen();

bool Active();
// the same without the boot-open side effect, for other threads (input).
bool IsOpen();
// the gui loop should draw a frame now: always on the input screens, at most
// 30 a second while the install runs (the job comes first).
bool WantsFrame();
// gui loop, kls held, before g_fb_lock: the live wallpaper frame, the job
// status, the disk worker's answers. Render calls it itself when the caller
// did not.
void Prepare();
// true when the prepared frame may be drawn with kls let go (sched=2): the
// drawing touches only the setup's own state and the pinned picture.
bool DrawsWithoutKls();
// gui loop, g_fb_lock held: draws the whole frame (no desktop under it).
// may_prepare false: the caller let kls go, use what Prepare left.
void Render(bool may_prepare = true);
// gui loop, instead of the desktop's input: mouse, keys.
void PumpInput();
// the input manager's key presses while the setup is open: arrows and esc
// are latched here, so a short press between two frames is not lost
void KeyEvent(int key);

}  // namespace SetupScreen

// end of file.
