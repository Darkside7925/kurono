#pragma once
#include "../kernel/types.h"

// host support for the real claude code binary. it is too big to embed in the kernel
// image, so it lives as a root file on the KURONO partition and is streamed read-only
// into physical memory on first use.
namespace ClaudeHost {
    // any launcher can start claude. env files are read once at boot, and values are added
    // at exec time for names the caller lacks, so terminals do not get not-logged-in.
    void CacheEnvFile();
    bool IsClaudeBinary(const char* vfs_path);
    int  AugmentExecEnv(const char** ev, int count, int max);
    // load CLAUDE from the KURONO partition if /system/bin/claude is not present
    // yet. returns true when /system/bin/claude is ready. msg gets a one line
    // reason on failure (never a crash on a missing or damaged file).
    bool EnsureLoaded(char* msg, int msgmax);
    // the shell shim calls this when several shells start claude at once: the
    // old shim is replaced and the image loaded under one load lock.
    bool EnsureLoadedForShim(char* msg, int msgmax);

    // true if a claude image exists this boot (already loaded) or is installed
    // on disk (the KURONO root file or the persistent /opt copy). the boot path
    // uses this to decide whether the fixed-image ram window below the kernel
    // must stay reserved. does not read the image.
    bool Installed();
    // read-only disk probe for the boot image-window policy: looks for the
    // persistent copy or the CLAUDE root file without opening the disk log.
    bool ProbeInstalled();

    // `kpkg install claude` hands over the verified image it just registered at
    // /system/bin/claude so EnsureLoaded treats it as loaded. buf is a pmm
    // block that stays allocated for the boot; nullptr forgets it.
    void AdoptImage(uint8_t* buf, uint64_t len);

    // drop the loaded image and give its ~300 mb pmm block back. the vfs nodes
    // that borrow it are unlinked first, so the next launch reloads from the
    // volume (or the KURONO root file). call only after no claude process is
    // left (ReleaseImage kills any lingering members of the last group).
    void ReleaseImage();
    extern bool g_release;   // kurono.claude.release=1: give the image back after each run even with much memory

    // run claude to completion with the given argument line (argv[0] is added).
    // env_extra is an optional space separated list of NAME=value pairs that
    // is appended to the default environment (used by tests and the shell).
    // console output is echoed to the serial log and also captured; returns
    // the process exit code, or a negative value if it could not start.
    int Run(const char* args_line, const char* env_extra, char* msg, int msgmax);

    // remember the kurono.claude.args / kurono.claude.env boot values for the
    // headless gate.
    void SetBootArgs(const char* args, const char* env);
    // kurono.window.test=1: exercise the demand-backed low window after the
    // desktop/firefox is up (owned-frame refusal, repeated claude/static runs, a
    // heap checksum). test only.
    void SetWindowTest(bool on);
    // kurono.claude.par=N kurono.claude.iter=K kurono.claude.oc=1: the headless
    // gate runs N claude copies at once, K runs each, plus one opencode runner
    // doing K runs when oc is set. ends with one [claudepar] summary line.
    void SetParallelTest(int copies, int iters, bool opencode);

    // lay the mozilla root store at /system/etc/ssl/certs/ca-certificates.crt
    // (guest /etc/ssl/certs/...) if it is not there yet; shared with opencode.
    void EnsureCaBundle();

    // kurono.claude=1 headless gate entry (spawned as a kernel process).
    [[noreturn]] void BootRunnerEntry();
}

// end of file.
