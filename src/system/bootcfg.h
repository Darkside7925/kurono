// boot decisions stored in KBOOT.CFG on the KURONO partition, created by kcrash
// (kurono.kcrash=1) or the installer. the EFI loader reads and updates the same 512
// bytes; writes overwrite in place, and a missing file makes every call a no-op.
// layout (little endian):
// 0 u32 magic 'KBOT'; 4 u16 version; 6 u16 pad; 8 u32 boot_count (kcrash bumps)
// 12 u32 flags: bit0 recovery once, bit1 previous kernel once, bit2 start with
// drivers disabled once, bit3 last trial kernel failed (loader)
// 16 char last_good[32]  kernel slot that last reached the desktop
// 48 u32 trial_tries; 52 char trial[32] 8.3 root name, "" none
// 84 char current[32] 8.3 root name, "" = kernel embedded in loader
// 116 u32 confirmed_boot; 120 u32 fail_streak (loader increments, desktop clears)
// 124 u32 recovery_reason 0 none, 1 asked, 2 two failed boots, 3 key held
// 128 char previous[32]  slot current replaced; 160 u32 panic_boot (0 none)
// 164 u32 panic_stop (StopCode); 168 u32 panic_uptime_s
// 172 u32 panic_streak  early panics after a panic (boot watch clears); 176 u32 panic_total
// 180 u32 recovery_fails  recovery boots that missed home; 2+ = text menu
// 192 char oneshot[256]  kernel flags for next start only (bit5); loader appends once,
// clears bit5 + text
// 448..507 reserved, zero; 508 u32 fnv-1a over bytes 0..507
// bit4 last boot panicked, bit5 oneshot holds next-start flags, bit6 recovery boot in
// progress, bit7 recovery runs from protected RECOVERY\ copy.
// recovery_reason: 0 none, 1 asked, 2 two failed boots, 3 key held, 4 second panic
// early after a panic, 5 recovery itself failed (text menu), 6 boot without EFI loader.
#pragma once
#include "../kernel/types.h"

namespace BootCfg {

enum Flags : uint32_t {
    F_RECOVERY_ONCE = 1u << 0,
    F_PREVIOUS_ONCE = 1u << 1,
    F_SAFE_ONCE     = 1u << 2,
    F_TRIAL_FAILED  = 1u << 3,
    F_PANIC_LAST    = 1u << 4,
    F_ONESHOT       = 1u << 5,
    F_IN_RECOVERY   = 1u << 6,
    F_RECOVERY_COPY = 1u << 7,
};

enum Reason : uint32_t {
    R_NONE = 0, R_ASKED = 1, R_FAILED_BOOTS = 2, R_KEY = 3,
    R_REPEAT_PANIC = 4, R_RECOVERY_FAILED = 5,
};

struct State {
    uint32_t boot_count, flags, trial_tries, confirmed_boot, fail_streak, recovery_reason;
    char last_good[32], trial[32], current[32], previous[32];
    uint32_t panic_boot, panic_stop, panic_uptime_s, panic_streak, panic_total, recovery_fails;
    char oneshot[256];   // NUL terminated, at most 255 chars
};

bool Read(State* out);
// read, let `edit` change the state, reseal and write back.
bool Update(void (*edit)(State& s, void* ctx), void* ctx);

bool RequestRecoveryOnce();
bool RequestSafeStartOnce();
bool RequestPreviousOnce();
// the desktop has run long enough: clear fail_streak, remember the slot this
// boot came from as last_good and, for a trial boot, promote it to current.
void ConfirmDesktop(const char* slot);
// the user asked for this restart or shutdown: it is not a failed start, even before the
// desktop counted. a trial the user restarts from its desktop keeps its try.
void CleanRestart();
// stage a kernel slot for one trial boot.
bool SetTrial(const char* name83, uint32_t tries);

// the boot watch (3a): started once at boot with kurono.boot.slot (null when
// the loader did not say). 60 s after the desktop came up it confirms the
// boot; a trial slot that has no desktop after kTrialDeadlineS restarts the
// machine so the loader falls back to the previous kernel.
static const uint32_t kConfirmAfterS = 60;
static const uint32_t kTrialDeadlineS = 180;
void StartWatch(const char* slot);
void NoteDesktop();
// kurono.kcrash=1: the watch process opens the crash store on disk (KBOOT.CFG,
// KDRIVERS.CFG, KCRASH.LOG, created when missing) before it reads KBOOT.CFG.
void SetCrashStoreDisk(bool on);
// the boot watch writes a fresh KBOOT.CFG when the KURONO partition has none. set for starts by
// our efi loader, not for the setup's own boot; kurono.kboot.create=0 turns it off.
void SetMayCreate(bool on);

// panic -> reboot -> a second early panic -> Recovery
// the panic window: a panic this many minutes or less after boot (or before
// the desktop) counts as "early". kurono.panic.window=N, default 10.
void SetPanicWindowMin(uint32_t minutes);
uint32_t PanicWindowMin();
// once at boot from a kernel process (the boot watch): keeps KBOOT.CFG's
// extent and a copy of its 512 bytes, so the panic path can update the file
// with no allocation, no sleeping lock and no fat walk.
void PanicPrepare();
// record a panic from the panic path. it always marks the boot failed, and after
// an early panic on a boot that followed a panic it asks for recovery once. in a
// recovery boot it counts a failed recovery. returns 0, 1, or 2 (2 = recovery next).
int  PanicNote(uint32_t stop_code, uint64_t uptime_ms);
// this boot is a recovery boot: PanicNote must not loop back into it.
void SetRecoveryBoot(bool on);
// a kernel started without the EFI loader (grub, no kurono.boot.slot) makes
// the loader's decision itself, once, synchronously, after DiskLog is up:
// recovery once / two failed boots -> Recovery, else count this boot in
// fail_streak and take F_SAFE_ONCE. returns the recovery reason (0 = boot
// normally); *safe is set for a one-time safe start.
int  KernelDecide(bool* safe);
// the recovery home screen is up: clear F_IN_RECOVERY and recovery_fails.
void RecoveryReached();
// one-time kernel flags for the next start (the EFI loader applies them; a
// grub boot cannot, see KernelDecide). empty/nullptr clears.
bool SetOneShotFlags(const char* flags);

}  // namespace BootCfg

// end of file.
