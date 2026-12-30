#pragma once
#include "../kernel/types.h"

// opencode is a bun binary needing libstdc++ and libgcc_s in /system/lib. it lives
// as the root file OPENCODE, is exposed at /system/bin/opencode, and its keys are never logged.
namespace OpenCodeHost {
    // OPENCODE root file present (cheap stat; never reads the payload).
    bool Installed();
    // read-only probe for the boot image-window policy (no disk log init).
    bool ProbeInstalled();
    // load /system/bin/opencode if needed. msg gets a one line reason on failure.
    bool EnsureLoaded(char* msg, int msgmax);
    // drop the loaded image once no opencode process is left.
    void ReleaseImage();
    // drop any loaded copy, also one that is only in memory (kpkg install/remove).
    void Forget();
    // keep a downloaded program in memory for this boot (no room on the partition).
    bool Adopt(uint8_t* buf, uint64_t len);
    // run opencode to completion. args_line: space separated, 'single quotes'
    // group words. env_extra: optional NAME=value pairs. returns the exit code,
    // or a negative value if it could not start.
    int Run(const char* args_line, const char* env_extra, char* msg, int msgmax);

    // the same launch environment for an opencode exec'd by any launcher
    // (bash, sh): defaults + the cached env file lines, for names the caller's
    // env does not already have. CacheEnvFile runs once at boot.
    void CacheEnvFile();
    bool IsOpenCodeBinary(const char* vfs_path);
    // the [oc] log records the command the terminal got, and the answer of the admin
    // gate (true = approved).
    void NoteTyped();
    void NoteApproval(bool ok);
    // a kpkg download of opencode's parts: what, bytes, ms, result, tries.
    void LogFetch(const char* what, uint64_t bytes, uint64_t ms, int rc, int attempts);
    int  AugmentExecEnv(const char** ev, int count, int max);
}

// end of file.
