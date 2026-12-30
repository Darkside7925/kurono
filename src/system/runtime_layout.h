#ifndef KURONO_SYSTEM_RUNTIME_LAYOUT_H
#define KURONO_SYSTEM_RUNTIME_LAYOUT_H

#include "../kernel/types.h"


namespace RuntimeLayout {

    void Init();

    // Ensure the per-user runtime directory exists with the right perms.
    // Called from the lockscreen on successful login.
    void EnsureUserRuntime(const char* user, uint32_t uid);

    // Re-seed dynamic /proc files at the given moment.  Called by the
    // scheduler tick at low frequency so /proc/uptime stays current.
    void RefreshProc();
    // this install's id, 32 hex digits (/etc/machine-id). valid after Init.
    const char* MachineId();

    // List of canonical search paths for ld.so / dlopen().
    // NULL-terminated.
    const char* const* LibrarySearchPath();
}

#endif
