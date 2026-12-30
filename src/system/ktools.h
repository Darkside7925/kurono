#pragma once
// ktools: the kdrv and ksys shell commands for driver control and system diagnostics. the operator at
// the console uses them, and so does the claude agent that runs inside kurono. both are reachable
// through /dev/kshell.

namespace KTools {

// register `kdrv` and `ksys`. `shell` is the KuronoShell instance (opaque here).
void RegisterShellCommands(void* shell);

// /dev/kshell sets this around Execute(), so kdrv can refuse the few actions that
// are fine at the console but would cut the agent's own lifeline, such as unloading
// the nic or switching off usb input.
void SetAgentCaller(bool on);

// native driver rows for `kos driver list` and Settings > Devices. state is
// running/off/absent/active; why_not is non-null when a change is refused.
struct NativeRow {
    const char* name;      // kdrv name
    const char* state;
    const char* why_not;
    bool restartable;
    char detail[128];
};
int  NativeCount();
bool NativeAt(int i, NativeRow* out);
bool NativeRestart(const char* name, char* why, int cap);

}  // namespace KTools

// end of file.
