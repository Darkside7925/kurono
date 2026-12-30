#pragma once
#include "../kernel/types.h"

// the one place for every reboot, shutdown and sleep request is PowerManager. the control center, the
// shell commands, the start menu and the acpi power button all queue their action here. one worker
// kernel process runs the sequence off the gui thread:
namespace PowerManager {

enum Action : uint8_t {
    ACTION_NONE = 0,
    ACTION_SLEEP,
    ACTION_RESTART,
    ACTION_SHUTDOWN
};

// spawn the worker (idempotent) and arm the acpi power button. called once
// from kernel_main after the scheduler is up.
void Start();

// queue an action. returns false when an action is already queued/running.
// origin is only for the [power] log line.
bool Request(Action action, const char* origin);

// true while a request is queued or the sequence is running.
bool Busy();
// true while a restart or shutdown (not a sleep) is queued or running.
bool Ending();
// kurono.sleep=s3: Sleep enters the firmware's s3, whose wake is a fresh boot.
void SetFirmwareS3(bool on);

// one background pass: poll the acpi power button, run a queued action and
// check the autosave cadence. called from the power worker and, because that
// kernel proc can be starved under a firefox cpu load, from the disk log
// worker as well. only one caller wins each action / save.
void BackgroundTick();

// sync(2) when the user tree lives in KURONO.KFS: ask the worker for a save now.
// returns a ticket (0 = there is nowhere to save). SaveDone: that save, or a later
// one, has finished; ok says whether it reached the disk.
uint32_t RequestSave();
// an fsync: save within a few seconds, without making the caller wait.
void RequestSaveSoon();
bool SaveDone(uint32_t ticket, bool* ok);
// PersistStore::SaveTree of any other kernel process: the saver does it and this waits.
// false when there is no saver or the caller is it. kurono.save.own=0: no saver, every
// caller saves on its own cpu, the autosave on the desktop's.
bool SaveElsewhere(bool* ok);

// starvation valve hook: true when the worker should get a slice now (a queued
// action, or the 1 s poll that services the acpi button and autosave).
// PumpKick hands it one and returns true when that happened. called from the
// user syscall path with the kls released, where a kernel proc can safely run
// even while firefox starves the normal scheduler.
bool PumpKickDue();
bool PumpKick();

// one power button press: ScreenPower decides what it does (Settings).
void NotifyPowerButton();

// test hooks (kurono.power.test=...). parsed once before Start().
void SetTest(const char* spec, uint32_t delay_ms);
void SetStorm(int mb);   // kurono.savestorm=MB: saves of so much all the time

}  // namespace PowerManager

// end of file.
