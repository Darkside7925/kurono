// audio_devices: the output device list Settings and the Control Center show,
// with a volume remembered per device (like every desktop does: headphones and
// speakers keep their own level). wraps AudioServer's backend registry; the
// levels live in ui.conf as audio.vol.<backend>. recording is hd audio's
// capture side: one microphone, its volume in ui.conf audio.mic_volume.
#pragma once
#include "../kernel/types.h"

namespace AudioDevices {

int  OutputCount();
// name: the backend id ("hda", "usb", ...); label: what a person reads.
bool OutputInfo(int i, char* name, int ncap, char* label, int lcap, bool* active, bool* ready);
// switch the active output and apply its remembered volume.
bool SelectOutput(const char* name);
// store the current master volume for the active output (call on commit).
void RememberVolume(int v);
int  InputCount();
int  InputVolume();
void SetInputVolume(int v, bool commit);
// 0..100 as it is heard now. asking keeps the microphone open for a second;
// nothing while programs may not use it.
int  InputLevel();
// left, then right, then both, on the output `name`, at a capped level; returns at once.
void TestOutput(const char* name);
void SetSideTest(bool on);   // kurono.audio.sidetest=0: the old single short tone

}  // namespace AudioDevices

// end of file.
