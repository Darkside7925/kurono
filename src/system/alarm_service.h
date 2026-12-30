//  kurono os - clock service, kernel side (clock-ds)
//
//  owns the alarm/timer/world-clock data, next-fire computation in local time,
//  persistence, the ringing state machine and the tones. the clock app reaches
//  it through ClockApi (apps/clock_api.h); the ring-3 app reaches it over the
//  settings service, which calls AlarmService::HandleAction.
//
//  Tick() runs on the desktop gui thread (KuiKernel::Pump), never in interrupt
//  context, which is why posting a notification and starting a tone are safe
//  there. Init() runs once at boot, after UIConfig and the dnd settings.
//
//  boot flags: kurono.clocktest=1 runs the self-test, kurono.clocktest=seed
//  seeds data and starts a ring ~20 s after boot for screenshots.
#pragma once
#include "../kernel/types.h"

struct KssReq;

namespace AlarmService {

void Init();        // load persistence, report missed alarms, first snapshot
void Tick();        // once per gui pass: timers, due alarms, tone, snapshot
void ShutdownSave();            // write clock.conf before power-off / sleep if it changed
bool Ringing();     // an alarm or timer is ringing now
uint32_t NextIn();              // seconds until the next alarm, snooze or timer, 0 = none
void Slept(uint32_t seconds);   // the machine slept: running timers went on
bool HandleAction(const struct KssReq& r);   // clock.* settings-service actions

// boot self-test / seed, spawned as kernel processes by the boot flags.
void BootTestEntry();
void BootSeedEntry();

}  // namespace AlarmService

// end (clock-ds)
