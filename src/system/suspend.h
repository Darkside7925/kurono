#pragma once
#include "../kernel/types.h"

//  sleep to ram (acpi s3) with a way back. every cpu saves its state and halts, the
//  boot cpu writes the sleep type, the firmware wakes it in real mode at the ap
//  trampoline, and all of them go on where they were. devices are stopped before and
//  brought up again after by the device list in suspend.cpp.
namespace Suspend {

// does this machine offer s3, and is nothing running that cannot be stopped. why is
// a plain sentence for the user.
bool Available(const char** why);

// the whole way down and up again, from a kernel process with the screen dark. false
// when the machine did not sleep; everything runs on in both cases.
// wake_s: the clock's alarm wakes it after that many seconds, 0 = only a person.
bool Run(uint32_t wake_s);

uint32_t LastSleptS();   // by the cmos clock
bool WokeByClock();      // its alarm, not a person

// vector 0x43: another cpu asked everybody to stop. returns after the wake.
constexpr uint8_t PARK_VECTOR = 0x43;
void ParkHere();

// a loop that waits with interrupts off for a stopped device has to call this, or
// its cpu never parks.
void PollPark();

// wait until a device's gate opens: sleeps when it may, else spins and parks.
void WaitGate(volatile uint32_t* gate);

// runs the acpi interpreter as a program; negative = there is none
void SetAcpiRunner(int (*run)(const char* const* argv));

void SetTestWake(uint32_t s);   // kurono.s3.wake=N

// bring the keyboard and mouse back after sleep; also the devself test entry.
void ReinitInputForResume();

}  // namespace Suspend

// end of file.
