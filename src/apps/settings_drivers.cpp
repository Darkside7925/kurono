// Settings driver rows: kernel side, the same KDriver table as `kos driver list`.
#include "settings_drivers.h"
#include "../system/kdriver.h"

namespace SettingsDrivers {
int Count() { return KDriver::InfoCount(); }
bool Info(int i, char* plain, int pcap, char* family, int fcap, char* device, int dcap,
          char* state, int scap, char* reason, int rcap, bool* can)
{
    return KDriver::InfoAt(i, plain, pcap, family, fcap, device, dcap, state, scap, reason, rcap, can);
}
void Restart(const char* name) { KDriver::RequestRestart(name, false); }
bool Busy() { return KDriver::Busy(); }
int  LastStatus() { int st = -1; KDriver::LastResult(&st, nullptr, 0, nullptr, 0); return st; }
void LastMessage(char* out, int cap) { KDriver::LastResult(nullptr, out, cap, nullptr, 0); }
}  // namespace SettingsDrivers
// end of file.

