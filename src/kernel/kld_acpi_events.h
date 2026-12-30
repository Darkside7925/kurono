#pragma once
#include "types.h"

// kernel half of the ACPI container's power/lid/event reports (KLD_OP_ACPI_EVENT,
// on when KldAuto starts the container for the battery, or kurono.kld.acpi.events=1). the container evaluates the AML; this
// file only keeps the last reported state for the platform code and logs each
// change once. a lid change goes to ScreenPower, which decides what it does.
namespace KldAcpiEvents {

// event types of KLD_OP_ACPI_EVENT (a0 = type, a1 = value).
enum Type : uint32_t {
    EV_POWER_BUTTON = 1,   // reserved
    EV_SLEEP_BUTTON = 2,   // reserved
    EV_LID          = 3,   // 0 closed, 1 open
    EV_AC           = 4,   // 0 unplugged, 1 plugged
    EV_KEY          = 5,   // reserved
    EV_STATUS       = 6,   // alive report of a poll round; a1 = battery code (0 absent, 1 unknown, 2 discharging, 3 charging, 4 full)
};

void SetEnabled(bool on);
bool Enabled();

// KLD_OP_ACPI_EVENT. the broker has already checked the caller is the ACPI
// container. returns KLD_OK, KLD_EINVAL, KLD_EPERM (reserved/disabled) or
// KLD_EBUSY (rate limited).
int64_t Report(uint32_t type, uint64_t value);

// getters for the platform code. Known() is false until the first report and
// again 30 s after the last one (container dead or hung): a frozen value must
// not be shown forever.
bool Known();
bool OnAc();       // last reported AC state (false when unknown)
bool LidOpen();    // last reported lid state (true when unknown: never assume closed)
int  BatteryCode();

// kernel process: logs /system/run/kld/battery whenever its content changes
// and when the reports go stale. started only with the flag.
[[noreturn]] void WatchEntry();

}  // namespace KldAcpiEvents
// end of file.
