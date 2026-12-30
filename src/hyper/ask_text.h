#pragma once
#include <stdint.h>
// what kurono can ask an administrator for. the sentences lie in the hypervisor, kurono only
// names a number; both sides are built from this file.

enum HvAskWhat : uint32_t {
    // RESCUE: PASSWORD: only the hypervisor itself asks for this.
    HV_ASK_OTHER = 0, HV_ASK_SETTINGS, HV_ASK_COMMAND, HV_ASK_FILES, HV_ASK_DISK, HV_ASK_DRIVER, HV_ASK_KILL,
    HV_ASK_USER, HV_ASK_MOUNT, HV_ASK_LINUX, HV_ASK_INSTALL, HV_ASK_REPAIR, HV_ASK_SCRIPT, HV_ASK_ACCOUNTS,
    HV_ASK_PROGRAMS, HV_ASK_KERNEL, HV_ASK_BACKUP, HV_ASK_NO_MORE, HV_ASK_SCREEN, HV_ASK_CAMERA, HV_ASK_RESTART,
    HV_ASK_PART, HV_ASK_RIGHTS, HV_ASK_RESCUE, HV_ASK_PASSWORD, HV_ASK_N,
    HV_ASK_SETUP = 0xFF         // not a question: the three tiles, only while there is no word
};

#ifdef HV_ASK_SENTENCES
static const char* const g_say[HV_ASK_N] = {
    "Do something that is not on the list?", "Change system settings?", "Run a command as administrator?", "Change system files?",
    "Write directly to a disk?", "Let a driver use the hardware?", "End a program of another user?", "Act as another user?",
    "Connect a disk or partition?", "Write to your installed Linux?", "Install Kurono on a disk?", "Repair the partition table?",
    "Run a script?", "Manage user accounts?", "Install or remove programs?", "Replace the Kurono kernel?", "Back up or restore this PC?",
    "Stop asking before system changes?", "Change the screen settings?", "Use the camera or microphone?",
    "Restart into another system?", "Switch a part of the system?", "Use administrator rights?", "Forgot your password?", "Change the administrator password?",
};
#endif
