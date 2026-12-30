// hw_trial: the shared start guard for experimental hardware drivers. if the machine hangs, panics, is
// powered off by hand or reboots before Healthy, the mark is still there. the next boot skips that one
// driver, says so with one notification and boots normally. interface:
#pragma once
#include "../kernel/types.h"

namespace HwTrial {

static const int MAX_DRIVERS = 14;
static const uint32_t TRIAL_TIMEOUT_MS = 20000;

// plain state for Settings and diagnostics
struct St {
    bool enabled;     // the Settings switch (stored in the mark file)
    bool marked;      // last start did not finish; it is skipped
    bool retry;       // mark was cleared for a retry: one retry per boot
    bool running;     // being tried in this boot
    bool waiting;     // retry, but another retried driver went first this boot
    bool watching;    // serves, but nobody has used the desktop with it yet
    bool ok;          // last start ran well (Healthy)
    bool failed;      // last start reported Failed
    bool flag_set;    // kurono.hw.<name>=0|1 was given
    bool flag_on;
    bool guard_off;   // kurono.hwtrial=0
    bool safe_boot;   // safe start, Recovery, installer or setup
    bool store_ok;    // HWTRIAL.CFG is usable
    char reason[64];  // last Failed reason
};

bool MayStart(const char* name);
void StaleTest();   // kurono.disklog.staletest=1, qemu only
void Healthy(const char* name);
void Failed(const char* name, const char* reason);
// this boot the driver has nothing to do or must keep off (no device, no firmware, ...). only
// words for Settings: no mark, no message, nothing on disk.
void NotStarted(const char* name, const char* why);
// somebody opened or closed a window or a program: the picture is there.
void NoteUse();
// a graphics driver runs that nobody has used the desktop with yet
bool Watching();
bool Reset(const char* name);
bool SetEnabled(const char* name, bool on);
bool GetState(const char* name, St* out);
// one line of plain words for the Settings row ("On", "Left off: ...", ...)
bool StateText(const char* name, char* buf, int cap);

bool Known(const char* name);
int Count();
const char* NameAt(int i);
const char* HumanName(int i);

// boot side (kernel_main and the hwtrial kernel process)
void ParseBoot(const char* cmdline);
void SetBootContext(bool safe, bool recovery, bool setup);
void NoteDesktopPainted();
// button: the hardware power button asked for it
void CleanShutdown(bool button = false);
// kernel process: loads/creates the file, posts mark notifications once the
// desktop is painted and runs the kurono.hwtrial.test fake driver.
void BootEntry();

// test hook for kernel_main: true when kurono.hwtrial.test registered a fake
// driver; TestMode is ok/fail/hang/panic/reboot and TestName its driver.
bool TestWanted();
const char* TestMode();
const char* TestName();

}  // namespace HwTrial

// end of file.
