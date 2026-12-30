// the driver error screen. a supervisor calls Handle when a driver dies or hangs. a notify device
// gets a notice and two quiet retries; a blue device freezes apps, holds presents, draws the blue
// screen, retries after 1 and 4 s, then resumes or offers retry, terminal, recovery or restart.
#pragma once
#include "../kernel/types.h"

namespace ErrorScreen {

enum DevClass : uint8_t {
    DC_GENERIC = 0x00, DC_DISPLAY = 0x01, DC_STORAGE = 0x02, DC_NETWORK = 0x03,
    DC_WIFI = 0x04, DC_KEYBOARD = 0x05, DC_AUDIO = 0x06, DC_TOUCHPAD = 0x07,
    DC_BLUETOOTH = 0x08, DC_CAMERA = 0x09, DC_USB = 0x0A, DC_SERVICE = 0x0B,
};
enum Kind : uint8_t { K_CRASH = 0x01, K_HANG = 0x02, K_IOMMU = 0x03, K_INIT = 0x04 };

enum Outcome : uint8_t {
    O_NOTIFIED = 0,      // notify tier: handled with notifications
    O_RESTARTED,         // a retry worked, everything resumed
    O_CONTINUE,          // the person chose to go on without the device
    O_BASIC,             // the basic driver took over
    O_REBOOTING,         // never returns in practice
};

struct Failure {
    const char* family;          // "iwlwifi", "i915", ...
    DevClass    dev_class;
    Kind        kind;
    uint32_t    bdf;             // bus << 8 | dev << 3 | fn, 0 = unknown
    uint16_t    vendor, device;
    const char* detail;          // "exit=SIGSEGV", "no heartbeat for 5 s"
    bool        only_device;     // the only display / keyboard, or the system disk
    bool        endangers;       // iommu storm, holds a cpu or the system lock
    const char* basic_label;     // "Use basic display" when a fallback exists
    // reload the driver (attempt 1 or 2). true when it works again.
    bool (*retry)(void* ctx, int attempt);
    bool (*use_basic)(void* ctx);
    void*       ctx;
};

Outcome Handle(const Failure& f);

// true while the blue screen owns the display and the keyboard. graphics
// holds its presents and the keyboard routes chars here meanwhile.
bool Active();
// keyboard.cpp hands every typed char here while Active().
void OnChar(char c);
// another full-screen owner (idle sleep): hold presents and take the keys
// the same way, then give both back. PopChar is -1 when nothing was typed.
void BeginExclusive();
void EndExclusive();
int  PopChar();

// shell `errscreen <class> [ok|fail|ok2]`: fault injection without a real
// driver; the retry callback succeeds on the given attempt.
int  TestCommand(int argc, const char** argv, char* out, int mx);

}  // namespace ErrorScreen

// for the two hooks outside this module (graphics, keyboard).
extern volatile bool g_kscreen_hold;

// end of file.
