// Settings > Devices / Touchpad: the driver rows and their Restart button.
#pragma once
#include "../kernel/types.h"

namespace SettingsDrivers {
int  Count();
bool Info(int i, char* plain, int pcap, char* family, int fcap, char* device, int dcap,
          char* state, int scap, char* reason, int rcap, bool* can);
void Restart(const char* name);
bool Busy();
int  LastStatus();
void LastMessage(char* out, int cap);
}  // namespace SettingsDrivers
// end of file.
