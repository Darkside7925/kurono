#include "../hotswap/hotswap.h"
#include "screen_power.h"   // kurono.sleep=idle
#include "power.h"
#include "kos.h"
#include "../kernel/kld_supervisor.h"
#include "bootcfg.h"
#include "../drivers/disklog.h"
#include "../drivers/intel_accel.h"   // CursorHideAll before reset
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../fs/kvfs.h"
#include "../fs/persist.h"
#include "../hal/hal.h"
#include "../linux/linux_syscall.h"
#include "../linux/ext4.h"   // clean unmount of a read-write ext4 volume at power-off (ext4-perf)
#include "../fs/datafs.h"    // the data volume: commit + unmount before power off/restart
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../shell/shell.h"
#include "../security/ksa.h"
#include "recovery_restart.h"
#include "user_mgmt.h"
#include "../system/kinit.h"
#include "../ui/boot_anim.h"
#include "../ui/control_center.h"
#include "../ui/notification.h"
#include "suspend.h"
#include "../kernel/time.h"
#include "../kernel/pmm.h"
#include "alarm_service.h"
#include "hw_trial.h"   // a normal shutdown clears unfinished trial marks

bool ls_boot_flag(const char* token);   // linux_syscall.cpp

namespace {

// 0 idle, 1 queued, 2 running. a single manager state keeps a second request
// from replacing one already in flight.
volatile uint32_t g_state = 0;
bool g_firmware_s3 = false;   // kurono.sleep=s3
volatile int      g_action = PowerManager::ACTION_NONE;
char              g_origin[48] = {0};
const char* const BUTTON_ORIGIN = "acpi power button";
volatile bool     g_button = false;
bool              g_worker_spawned = false;
Process*          g_worker = nullptr;
uint64_t          g_last_pump_kick_ms = 0;
uint64_t          g_last_auto_kick_ms = 0;

// test hooks (kurono.power.test=...).
char     g_test[48] = {0};
uint32_t g_test_delay_ms = 15000;
bool     g_test_force_user = false;
bool     g_test_fast_autosave = false;

uint64_t g_last_autosave_ms = 0;
// the save of what changed: 2 s after the first change, and after a save at least ten times
// as long as it took, more when it wrote much.
uint64_t g_dirty_since = 0, g_next_save_ms = 0;
Process* g_saver = nullptr;   // the one kernel process that saves, away from the desktop's cpu
volatile uint32_t g_save_req = 0, g_save_done = 0;   // sync(2) tickets
volatile bool g_save_soon = false;                   // an fsync since the last save
volatile bool g_save_ok = true;
uint64_t g_last_claude_check_ms = 0;
uint64_t g_last_claude_fp = 0;

void log_str(const char* s) { SerialLogger::Log(s); }
void log_dec(int v) { SerialLogger::LogDec(v); }
bool streq(const char* a, const char* b) {
    int i = 0;
    while (a[i] && b[i]) { if (a[i] != b[i]) return false; i++; }
    return a[i] == 0 && b[i] == 0;
}

void log_action_name(int a) {
    if (a == PowerManager::ACTION_SLEEP) log_str("sleep");
    else if (a == PowerManager::ACTION_RESTART) log_str("restart");
    else if (a == PowerManager::ACTION_SHUTDOWN) log_str("shutdown");
    else log_str("none");
}

bool user_task_alive() {
    if (g_test_force_user) return true;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* p = LinuxSyscall::GetProcess(i);
        if (p && p->active && !p->exited && p->task && !p->task->is_kernel_proc) return true;
    }
    return false;
}

bool claude_running() {
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* p = LinuxSyscall::GetProcess(i);
        if (!p || !p->active || p->exited || !p->task) continue;
        const char* n = p->name;
        if (n[0] == 'c' && n[1] == 'l' && n[2] == 'a' && n[3] == 'u' &&
            n[4] == 'd' && n[5] == 'e') return true;
    }
    return false;
}

int live_user_tasks() {
    int n = 0;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* p = LinuxSyscall::GetProcess(i);
        if (p && p->active && !p->exited && p->task && !p->task->is_kernel_proc) n++;
    }
    return n;
}

// ask every ring-3 program to end. claude handles SIGTERM by writing its
// session/history, and the shell command that launched it then saves too.
int term_ring3() {
    int n = 0;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* p = LinuxSyscall::GetProcess(i);
        if (!p || !p->active || p->exited || !p->task) continue;
        if (p->task->is_kernel_proc) continue;
        LinuxSyscall::PostSignalIdx(i, 15);   // SIGTERM
        n++;
    }
    return n;
}

// after the bounded SIGTERM grace, take down whatever is still alive. the
// user-data save runs after this, so nothing that could still flush is lost.
int force_ring3() {
    uint64_t seen[64];
    int nseen = 0, killed = 0;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* p = LinuxSyscall::GetProcess(i);
        if (!p || !p->active || p->exited || !p->task) continue;
        if (p->task->is_kernel_proc) continue;
        uint64_t as = p->task->address_space;
        bool dup = false;
        for (int k = 0; k < nseen; k++) if (seen[k] == as) { dup = true; break; }
        if (dup) continue;
        if (nseen < 64) seen[nseen++] = as;
        Scheduler::KillProcessGroupAsync(p->task->pid, nullptr);
        killed++;
    }
    return killed;
}

void wait_ring3(uint32_t max_ms) {
    // hlt one irq at a time while staying the current process: a SleepMs here
    // hands the cpu back to a scheduler that can leave this worker Ready and
    // never pick it again under a firefox load. pumping the ui from here also
    // shows the shutdown film during the wait.
    uint64_t t0 = Timer::GetRealMs64();
    while (live_user_tasks() > 0 && Timer::GetRealMs64() - t0 < max_ms) {
        // kurono.svccpu: this worker lives on the desktop cpu with the gui and
        // no program runs there, so a plain sleep keeps the film playing.
        if (Scheduler::IsServiceCpu(SMP::CpuIndex())) { Scheduler::SleepMs(2); continue; }
        HAL::WaitForInterrupt();
        if (SMP::CpuIndex() == 0) KuronoShell::PumpUI();
    }
}

// let the shutdown film finish before the power goes: the work above usually
// covers most of it, so this waits for the rest (bounded), pumping the ui the
// same way wait_ring3 does.
void wait_film(uint32_t max_ms) {
    uint64_t t0 = Timer::GetRealMs64();
    while (!BootAnim::ShutdownDone() && Timer::GetRealMs64() - t0 < max_ms) {
        if (Scheduler::IsServiceCpu(SMP::CpuIndex())) { Scheduler::SleepMs(2); continue; }
        HAL::WaitForInterrupt();
        if (SMP::CpuIndex() == 0) KuronoShell::PumpUI();
    }
}

bool ask_continue_after_failed_save() {
    KSARequest req;
    req.title     = "User data was not saved";
    req.detail    = "The power action can continue, but unsaved work will be lost. Continue?";
    req.command   = req.detail;
    req.category  = KSA_CAT_KERNEL;
    req.username  = "root";
    req.want_cred = false;
    KSAVerdict v;
    return KSA::Prompt(req, v) && v.approved;
}

volatile uint32_t g_auto_busy = 0;

// the volume cannot be mounted for writing: offer the check once somebody has signed in. Recovery
// runs e2fsck and asks before it changes anything.
[[noreturn]] void repair_entry() {
    while (!UserManager::GetCurrentUsername() || !UserManager::GetCurrentUsername()[0]) Scheduler::SleepMs(1000);
    Scheduler::SleepMs(5000);
    KSARequest req;
    req.title     = "The data volume needs a check";
    req.detail    = "Files are read-only; the newest changes may be missing. Nothing is saved. Recovery can repair it.";
    req.command   = "recovery";
    req.category  = KSA_CAT_KERNEL;
    req.username  = "root";
    req.want_cred = false;
    req.deny_default = true;
    KSAVerdict v;
    log_str("[power] on screen: restart into Recovery to repair the data volume?\r\n");
    if (KSA::Prompt(req, v) && v.approved) RecoveryRestart();
    log_str("[power] repair put off\r\n");
    for (;;) Scheduler::SleepMs(600000);
}

const char* const T_LOST = "Files and settings are lost at the next restart";
const char* const T_ROOM = "Not everything fits on the disk";

// the store is missing or read-only: say it, a session that forgets everything must not look
// like a normal one.
void store_notice() {
    // no store at all: once, some seconds after the desktop is there
    static bool s_none = false;
    static bool s_part = false;
    if (!s_part && Timer::GetRealMs64() > 20000u && PersistStore::Available()) {
        s_part = true;
        if (PersistStore::RestoreIncomplete()) {
            NotificationManager::Post("Some files did not load at this start", "They are still on the disk and stay there. Restart to get them back.", NotificationManager::ICON_WARNING, 24u * 3600u * 1000u);
            log_str("[persist] told the user: some files did not load\r\n");
        }
    }
    static bool s_none_up = false;
    if (s_none_up && PersistStore::Available()) { s_none_up = false; NotificationManager::Withdraw(T_LOST); }
    if (!s_none && !DataFs::Active() && DataFs::WhyNotSaved() == DataFs::WHY_NONE && Timer::GetRealMs64() > 20000u) {
        s_none = true;
        char why[160];
        const char* name = UserManager::GetCurrentUsername();
        if (!name || !name[0]) s_none = false;   // nobody signed in yet
        else if (!PersistStore::SavesBlocked() && !PersistStore::Where(nullptr, nullptr, nullptr, why, sizeof(why))) {
            if (PersistStore::CanCreate()) { int n = 0; while (why[n]) n++; const char* m = " Settings > Storage can make it."; for (int i = 0; m[i] && n < (int)sizeof(why) - 1; i++) why[n++] = m[i]; why[n] = 0; }
            s_none_up = true;
            NotificationManager::Post(T_LOST, why, NotificationManager::ICON_WARNING, 24u * 3600u * 1000u);
            log_str("[persist] told the user: nothing can be saved: "); log_str(why); log_str("\r\n");
        }
    }
    static bool s_moved_due = false;
    if (DataFs::TakeMovedNow()) s_moved_due = true;
    if (s_moved_due && UserManager::GetCurrentUsername() && UserManager::GetCurrentUsername()[0] && Timer::GetRealMs64() > 20000u) {
        s_moved_due = false;
        NotificationManager::Post("Your files were moved", "Checked. The old copy is kept too.", NotificationManager::ICON_INFO, 24u * 3600u * 1000u);
        log_str("[power] on screen: the files were moved\r\n");
    }
    static bool s_grown_due = false;
    if (DataFs::TakeGrownNow()) s_grown_due = true;
    if (s_grown_due && UserManager::GetCurrentUsername() && UserManager::GetCurrentUsername()[0] && Timer::GetRealMs64() > 15000u) {
        s_grown_due = false;
        NotificationManager::Post("Your files have more room now", "See Settings > Storage.", NotificationManager::ICON_INFO, 24u * 3600u * 1000u);
    }
    static int s_said = DataFs::WHY_NONE;
    int why = DataFs::WhyNotSaved();
    if (why == s_said || why == DataFs::WHY_NONE) return;
    s_said = why;
    const uint32_t day = 24u * 3600u * 1000u;
    if (why == DataFs::WHY_DISK) {
        NotificationManager::Post("The disk reported an error", "Nothing can be saved any more until the next start. Copy open work elsewhere, then restart.",
                                  NotificationManager::ICON_ERROR, day);
        log_str("[power] on screen: the disk failed, nothing can be saved any more\r\n");
        return;
    }
    if (why == DataFs::WHY_NOT_MOVED) {
        //  a card holds one short line, so the reason goes on cards of its own, a few words each
        const char* note = DataFs::MoveNote();
        for (const char* p = note; *p; p++) if (p[0] == ':' && p[1] == ' ') { note = p + 2; break; }
        static const char* const kTitle[3] = { "Why they were not moved", "Why, continued", "Why, the end" };
        char line[3][44];
        int lines = 0;
        while (*note && lines < 3) {
            int len = 0, cut = 0;
            while (note[len] && len < 40) { if (note[len] == ' ') cut = len; len++; }
            if (!note[len] || !cut) cut = len;
            for (int k = 0; k < cut; k++) line[lines][k] = note[k];
            line[lines][cut] = 0;
            lines++;
            note += cut;
            while (*note == ' ') note++;
        }
        NotificationManager::Post("Your files were not moved", "They are safe. Next start tries again.", NotificationManager::ICON_WARNING, day);
        for (int k = 0; k < lines; k++) NotificationManager::Post(kTitle[k], line[k], NotificationManager::ICON_WARNING, day);
        log_str("[power] on screen: "); log_str(DataFs::MoveNote()); log_str("\r\n");
        return;
    }
    const char* b = why == DataFs::WHY_VOLUME ? "Files can be read; nothing saved; newest changes may be missing. Recovery can repair." :
                                                "KURONO storage is missing or cannot be read. Nothing is saved this session.";
    NotificationManager::Post(why == DataFs::WHY_VOLUME ? "Nothing is saved this session" : "KURONO storage is unreadable", b, NotificationManager::ICON_ERROR, day);
    log_str("[power] on screen: nothing is saved in this session\r\n");
    if (why == DataFs::WHY_VOLUME) Scheduler::SpawnKernelProcess("datafs-repair", repair_entry, PRIO_NORMAL, 64, 1024);
}

// kurono.savestorm=MB, qemu only: a file of that size with a byte changed in every 256 KB
// every 2 s, so a save of all of it runs over and over: what does the desktop feel?
int g_storm_mb = 0;
void storm_tick() {
    static const char* const f = "/home/user/.savestorm";
    static uint8_t* mem = nullptr;
    static uint64_t next = 0;
    const uint32_t bytes = (uint32_t)g_storm_mb << 20;
    const uint64_t now = Timer::GetRealMs64();
    if (now < 15000u || now < next) return;
    if (!mem) {
        mem = (uint8_t*)PMM::AllocBytes(bytes);
        if (!mem) { g_storm_mb = 0; return; }
        for (uint32_t i = 0; i < bytes; i += 4096) mem[i] = (uint8_t)(i >> 12);
    }
    for (uint32_t i = 0; i < bytes; i += 262144) mem[i]++;
    KVFS::WriteFileStatic(f, mem, bytes);
    next = now + 2000u;
    g_next_save_ms = 0;
    __atomic_store_n(&g_save_soon, true, __ATOMIC_RELEASE);
}

void autosave_tick() {
    store_notice();
    if (!DataFs::Active() && !PersistStore::Available()) return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&g_auto_busy, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    struct Release { ~Release() { __atomic_store_n(&g_auto_busy, 0u, __ATOMIC_RELEASE); } } rel;
    uint64_t now = Timer::GetRealMs64();
    bool user = user_task_alive();
    // everything asked for before this pass is covered by its save
    uint32_t req = __atomic_load_n(&g_save_req, __ATOMIC_ACQUIRE);
    bool due = req != __atomic_load_n(&g_save_done, __ATOMIC_ACQUIRE);

    const bool inc = PersistStore::IncSave() && !DataFs::Active();
    if (inc && g_saver && Scheduler::GetCurrentProcess() != g_saver) return;   // the saver does it
    if (inc) {
        if (g_storm_mb) storm_tick();
        if (!PersistStore::Dirty()) g_dirty_since = 0;
        else if (!g_dirty_since) g_dirty_since = now;
        const bool soon = __atomic_exchange_n(&g_save_soon, false, __ATOMIC_ACQ_REL);
        if (now >= 15000u && now >= g_next_save_ms && g_dirty_since && (soon || now - g_dirty_since >= 2000u)) due = true;
        else if (soon) __atomic_store_n(&g_save_soon, true, __ATOMIC_RELEASE);
        if (!due) return;
    }
    // a save writes only what changed, so it runs every 30 s.
    uint32_t normal_ms = g_test_fast_autosave ? 3000u : 30000u;
    if (!inc && now - g_last_autosave_ms >= normal_ms && (user || now - g_last_autosave_ms >= 60000u)) due = true;
    if (!inc && now - g_last_autosave_ms >= 5000u && __atomic_exchange_n(&g_save_soon, false, __ATOMIC_ACQ_REL)) due = true;

    // right after a claude session file changes: hash only ~/.claude, and do
    // not turn a fast-writing session into a save every few seconds.
    if (!due && claude_running() && KVFS::Exists("/home/user/.claude") &&
        now - g_last_claude_check_ms >= 30000u) {
        g_last_claude_check_ms = now;
        uint64_t fp = PersistStore::ClaudeFingerprint();
        if (g_last_claude_fp && fp != g_last_claude_fp &&
            now - g_last_autosave_ms >= 45000u)
            due = true;
        g_last_claude_fp = fp;
    }
    if (!due) return;

    bool ok = PersistStore::SaveTree();
    g_last_autosave_ms = Timer::GetRealMs64();
    if (inc) {
        uint64_t wait = (g_last_autosave_ms - now) * 10u, wrote = PersistStore::LastSavedBytes() >> 23;   // 8 MB: one second more
        if (wait < wrote * 1000u) wait = wrote * 1000u;
        if (!ok) wait = 30000u;
        else if (PersistStore::Unreadable()[0]) wait = 10000u;
        else if (wait < 5000u && PersistStore::LeftOutText()[0]) wait = 5000u;   // the rest goes on being saved
        g_next_save_ms = g_last_autosave_ms + (wait < 2000u ? 2000u : ok && wait > 10000u ? 10000u : wait);
        g_dirty_since = 0;
    } else g_last_claude_fp = PersistStore::ClaudeFingerprint();
    g_save_ok = ok;
    __atomic_store_n(&g_save_done, req, __ATOMIC_RELEASE);
    static uint64_t s_told = 0;
    if (!ok) {
        SerialLogger::Log("[persist] autosave FAILED, next attempt in ");
        log_dec((int)(normal_ms / 1000u));
        log_str(" s\r\n");
        // say it on screen too, and leave it there: until a save works again the changes are
        // only in ram. shown again 10 minutes after the user closed it.
        if (!PersistStore::SavesBlocked() && (!s_told || g_last_autosave_ms - s_told >= 600000u)) {
            s_told = g_last_autosave_ms ? g_last_autosave_ms : 1;
            const uint64_t short_b = PersistStore::SaveShortBytes();
            char body[96];
            int n = 0;
            auto add = [&](const char* s) { while (*s && n < (int)sizeof(body) - 1) body[n++] = *s++; };
            if (short_b) {
                char d[12];
                int k = 0;
                for (uint64_t mb = (short_b + 0xFFFFFu) >> 20; mb && k < 11; mb /= 10) d[k++] = (char)('0' + mb % 10);
                while (k && n < (int)sizeof(body) - 1) body[n++] = d[--k];
                add(" MB more space is needed. Delete or move files.");
            } else if (PersistStore::RestoreIncomplete()) add("Some files did not load at start. Nothing is overwritten. Restart.");
            else add("The KURONO partition may be failing. Copy your work elsewhere.");
            body[n] = 0;
            const char* title = short_b ? "Your files could not be saved: the disk is full" : "Your files could not be saved";
            log_str("[persist] told the user: ");
            log_str(title);
            log_str(" / ");
            log_str(body);
            log_str("\r\n");
            NotificationManager::Post(title, body, NotificationManager::ICON_ERROR, 0x7FFFFFFFu);
        }
    } else {
        s_told = 0;
    }
    if (inc && ok) {   // a file that cannot be read: say it once
        static bool s_bad = false;
        const char* f = PersistStore::Unreadable();
        if (!f[0]) s_bad = false;
        else if (!s_bad) {
            s_bad = true;
            char body[120];
            int n = 0;
            auto add = [&](const char* s, int max) { for (int i = 0; s[i] && i < max && n < (int)sizeof(body) - 1; i++) body[n++] = s[i]; };
            add(f, 60); add(" could not be read. Its last saved copy stays.", 60);
            body[n] = 0;
            NotificationManager::Post("A file could not be saved", body, NotificationManager::ICON_WARNING, 60000u);
            log_str("[persist] told the user: "); log_str(body); log_str("\r\n");
        }
    }
    if (inc) {   // something did not fit: say what, once for each new set and not more often than every minute
        static uint64_t s_key = 0, s_key_ms = 0;
        const uint64_t key = PersistStore::LeftOutKey();
        if (!key && s_key) { s_key = 0; NotificationManager::Withdraw(T_ROOM); }
        else if (key != s_key && (!s_key_ms || g_last_autosave_ms - s_key_ms >= 60000u)) {
            s_key = key; s_key_ms = g_last_autosave_ms;
            log_str("[persist] told the user: "); log_str(PersistStore::LeftOutText()); log_str("\r\n");
            NotificationManager::Withdraw(T_ROOM);
            NotificationManager::Post(T_ROOM, PersistStore::LeftOutText(), NotificationManager::ICON_WARNING, 0x7FFFFFFFu);
        }
        return;
    }
    // the files are saved but an app is not: say which, once for each new set
    static char s_left[200];
    const char* left = PersistStore::LeftOutText();
    bool same = true;
    for (int i = 0; i < (int)sizeof(s_left); i++) { if (s_left[i] != left[i]) same = false; if (!left[i]) break; }
    if (ok && !same) {
        for (int i = 0; i < (int)sizeof(s_left); i++) { s_left[i] = left[i]; if (!left[i]) break; }
        if (left[0]) {
            log_str("[persist] told the user: "); log_str(left); log_str("\r\n");
            NotificationManager::Post("Not everything fits on the disk", left, NotificationManager::ICON_WARNING, 0x7FFFFFFFu);
        }
    }
}

void sleep_action() {
    log_str("[power] sleep requested, saving user data first\r\n");
    AlarmService::ShutdownSave();   // clock.conf once before the screen goes off
    if (DataFs::Active() || PersistStore::Available()) {
        bool ok = PersistStore::SaveTree();
        log_str(ok ? "[power] save before sleep ok\r\n" : "[power] save before sleep FAILED\r\n");
        if (!ok && !ask_continue_after_failed_save()) {
            log_str("[power] sleep cancelled after a failed save\r\n");
            return;
        }
    }
    // the screen goes dark and the programs stop either way. kurono.sleep=s3 then
    // sleeps to ram (suspend.h); without it the machine only looks asleep.
    const char* why = nullptr;
    bool ram = g_firmware_s3 && Suspend::Available(&why);
    ScreenPower::RequestOff("sleep", true);
    if (!ram) {
        if (why) { log_str("[power] no sleep to ram: "); log_str(why); log_str("\r\n"); }
        return;
    }
    uint64_t t0 = Timer::GetRealMs64();
    while (!ScreenPower::IsOff() && Timer::GetRealMs64() - t0 < 5000) Scheduler::SleepMs(20);
    Scheduler::SleepMs(300);   // the stop signals reach the programs
    if (!ScreenPower::IsOff()) { log_str("[power] the screen did not go off, no sleep\r\n"); return; }
    bool woke = false;
    for (;;) {
        // alarms and timers ring on time: the clock wakes the machine for them. it only
        // counts one day, so a later one means a short wake and back to sleep.
        uint32_t next = AlarmService::NextIn();
        if (next && next < 10) break;   // rings in the dark in a moment
        if (!Suspend::Run(next > 80000u ? 80000u : next)) break;
        woke = true;
        TimeManager::WatchRTC();   // it steps the clock when two looks agree
        TimeManager::WatchRTC();
        AlarmService::Slept(Suspend::LastSleptS());
        if (next <= 80000u || !Suspend::WokeByClock() || !ScreenPower::IsOff()) break;
    }
    if (woke) {
        ScreenPower::Wake("woke from sleep");
    }
}

// kurono.power.testslow=1: a restart that takes six seconds longer, as a slow save does
bool test_slow() {
    static const char w[] = "kurono.power.testslow=1";
    for (const char* p = Kos::Cmdline(); p && *p; p++) {
        int i = 0;
        while (w[i] && p[i] == w[i]) i++;
        if (!w[i]) return true;
    }
    return false;
}

void power_action(int action) {
    log_str("[power] ");
    log_action_name(action);
    log_str(" requested by ");
    log_str(g_origin[0] ? g_origin : "unknown");
    log_str("\r\n");

    if (action == PowerManager::ACTION_SLEEP) {
        sleep_action();
        return;
    }
    HwTrial::CleanShutdown(streq(g_origin, BUTTON_ORIGIN));   // a normal shutdown is not a driver failure

    // a visible "something is happening" frame before the potentially long
    // term/save steps, and it doubles as the shutdown screen.
    const bool swap = action == PowerManager::ACTION_RESTART && HotSwap::Going();   // the last picture stays
    if (!swap) HotSwap::CancelWaiting();   // a restart or shutdown of the PC is not a swap that only waits
    if (!swap) log_str("[power] starting the shutdown film\r\n");
    bool film = !swap && BootAnim::StartShutdown(0);
    if (swap) { Scheduler::SleepMs(60); HotSwap::HoldPicture(true); }

    KldSupervisor::Ending(true);   // no driver is started again on the way down
    int asked = term_ring3();
    log_str("[power] sent SIGTERM to ");
    log_dec(asked);
    log_str(" ring-3 programs\r\n");
    uint64_t t0 = Timer::GetRealMs64();
    wait_ring3(5000);
    log_str("[power] ring-3 wait done in ");
    log_dec((int)(Timer::GetRealMs64() - t0));
    log_str(" ms, still live=");
    log_dec(live_user_tasks());
    log_str("\r\n");
    if (live_user_tasks() > 0) {
        int forced = force_ring3();
        log_str("[power] forced down ");
        log_dec(forced);
        log_str(" remaining thread groups\r\n");
        wait_ring3(500);
    }

    AlarmService::ShutdownSave();   // clock.conf once before shutdown / restart
    if (DataFs::Active() || PersistStore::Available()) {
        log_str("[power] saving user data\r\n");
        uint64_t s0 = Timer::GetRealMs64();
        bool ok = PersistStore::SaveTree();
        // a restore from a backup replaced the kfs and blocked saves on purpose: that is not a failed save
        if (!ok && PersistStore::SavesBlocked()) { ok = true; log_str("[power] saves are blocked after a restore from a backup: the restored kfs stays\r\n"); }
        log_str(ok ? "[power] save ok in " : "[power] save FAILED in ");
        log_dec((int)(Timer::GetRealMs64() - s0));
        log_str(" ms\r\n");
        if (!ok) {
            // the film would hide the prompt, so put the desktop back first.
            BootAnim::CancelShutdown();
            if (swap) HotSwap::HoldPicture(false);
            if (!ask_continue_after_failed_save()) {
                log_str("[power] cancelled after a failed save - nothing was reset\r\n");
                KldSupervisor::Ending(false);
                HotSwap::Cancelled();
                return;
            }
            log_str("[power] user chose to continue without a save\r\n");
            film = !swap && BootAnim::StartShutdown(0);
            if (swap) HotSwap::HoldPicture(true);
        }
    } else {
        log_str("[power] no persistent store, nothing to save\r\n");
    }

    // a read-write ext4 volume (shell `mount -t ext4`, kurono.homeext4, ...) is "in use" on disk
    // (VALID_FS cleared) until it is unmounted, and the write-behind superblock counters and the
    // journal's open batch live only in memory. without this the next mount of that volume
    // treats it as a crash (forced read-only) and e2fsck finds stale free counts. ring 3 is
    // down and the user data save is done, so nothing writes to it any more. (ext4-perf)
    // the data volume first (its own window is lifted while it is mounted, so it
    // must unmount while that is still true); then any volume the shell mounted.
    DataFs::UnmountAll();
    if (Ext4::IsMounted() && !Ext4::IsReadOnly()) {
        log_str("[power] unmounting the read-write ext4 volume\r\n");
        Ext4::Unmount();
    }

    if (film) {
        uint64_t f0 = Timer::GetRealMs64();
        wait_film(3500);
        log_str("[power] shutdown film waited ");
        log_dec((int)(Timer::GetRealMs64() - f0));
        log_str(" ms\r\n");
    }
    if (test_slow()) Scheduler::SleepMs(6000);
    log_str("[power] stopping kinit targets\r\n");
    KInit::Shutdown();
    log_str("[power] kinit targets stopped\r\n");

    log_str(action == PowerManager::ACTION_RESTART
                ? "[power] resetting the machine\r\n"
                : "[power] powering the machine off\r\n");
    // no hardware cursor plane may stay lit through the reset: the firmware
    // would show it frozen on top of its own screens. raw mmio, no locks.
    IntelAccel::CursorHideAll();
    DiskLog::Flush();
    BootCfg::CleanRestart();   // asked for: not a failed start
    if (swap) { HotSwap::Go(); log_str("[power] the swap could not be done, a normal restart\r\n"); }
    if (action == PowerManager::ACTION_RESTART) HAL::Reboot();
    else HAL::PowerOff();
}

uint64_t g_test_at_ms = 0;
bool     g_test_armed = false;

void test_tick() {
    if (!g_test[0] || !g_test_armed) return;
    if (Timer::GetRealMs64() < g_test_at_ms) return;
    g_test_armed = false;

    if (g_test[0] == 'a' && g_test[1] == 'u') {   // "autosave"
        static const char* path = "/home/user/power_autosave_marker";
        if (KVFS::Exists(path)) {
            log_str("[power-test] autosave PASS: marker survived a hard reset\r\n");
        } else {
            KVFS::WriteString(path, "kurono-power-autosave-v1");
            log_str("[power-test] autosave marker written, waiting for a save\r\n");
        }
        // no user app is needed for this test; the 3 s cadence proves the
        // worker path, the hard reset proves it reached the disk.
        g_test_force_user = true;
        g_test_fast_autosave = true;
        return;
    }
    // one-shot action tests: a restart boots the same iso again, so a marker
    // keeps the second boot from starting another action. the marker is in
    // /home and therefore also proves the save reached the disk.
    static const char* done_path = "/home/user/.power_test_done";
    if (KVFS::Exists(done_path)) {
        log_str("[power-test] action already ran on a previous boot, skipping\r\n");
        return;
    }
    if (g_test[0] == 'c' && g_test[1] == 'c') {    // "cc-restart" / "cc-shutdown"
        int act = (g_test[4] == 's' || g_test[3] == 's')
                      ? PowerManager::ACTION_SHUTDOWN
                      : PowerManager::ACTION_RESTART;
        KVFS::WriteString(done_path, "cc");
        log_str("[power-test] driving ControlCenter::ExecutePowerAction\r\n");
        ControlCenter::ExecutePowerActionForTest(act);
        return;
    }
    if (g_test[0] == 'b') {                        // "button"
        KVFS::WriteString(done_path, "button");
        log_str("[power-test] simulating the ACPI power button\r\n");
        g_button = true;
        return;
    }
    if (g_test[0] == 'r') { KVFS::WriteString(done_path, "restart"); PowerManager::Request(PowerManager::ACTION_RESTART, "test"); }
    else if (g_test[0] == 's' && g_test[1] == 'h') { KVFS::WriteString(done_path, "shutdown"); PowerManager::Request(PowerManager::ACTION_SHUTDOWN, "test"); }
    else if (g_test[0] == 's') { KVFS::WriteString(done_path, "sleep"); PowerManager::Request(PowerManager::ACTION_SLEEP, "test"); }
}

void test_arm() {
    if (!g_test[0]) return;
    if (streq(g_test, "buttonpoll")) {   // diagnostic: print the PM1 status each second
        for (int i = 0; i < 90; i++) {
            log_str("[power-test] pm1 status = ");
            log_dec((int)HAL::AcpiPowerButtonStatus());
            log_str("\r\n");
            Scheduler::SleepMs(1000);
        }
        g_test[0] = 0;
        return;
    }
    // arm the action on the worker's own 250 ms loop instead of sleeping for
    // seconds in a row: a long single sleep was not resumed under firefox load.
    g_test_at_ms = Timer::GetRealMs64() + g_test_delay_ms;
    g_test_armed = true;
    log_str("[power-test] armed in ");
    log_dec((int)(g_test_delay_ms / 1000u));
    log_str(" s\r\n");
}

void background_pass() {
    if (g_test[0]) {
        log_str("[power-test] bg t=");
        log_dec((int)(Timer::GetRealMs64() / 1000u));
        log_str(" armed=");
        log_dec(g_test_armed ? 1 : 0);
        log_str("\r\n");
    }
    test_tick();
    if (HAL::AcpiPowerButtonPressed()) g_button = true;
    if (g_button) {
        g_button = false;
        log_str("[power] ACPI power button pressed\r\n");
        ScreenPower::PowerButton();
    }
    uint32_t st = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
    if (st == 1) {
        uint32_t expected = 1;
        if (__atomic_compare_exchange_n(&g_state, &expected, 2, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            int action = (int)__atomic_load_n(&g_action, __ATOMIC_ACQUIRE);
            power_action(action);
            __atomic_store_n(&g_state, 0, __ATOMIC_RELEASE);
        }
    }
    autosave_tick();
}

[[noreturn]] void worker_entry() {
    log_str("[power] worker up (autosave every 30 s while a user program runs)\r\n");
    if (!HAL::AcpiPowerButtonInit())
        log_str("[power] ACPI power button not available on this machine\r\n");
    test_arm();
    for (;;) {
        PowerManager::BackgroundTick();
        // a program sitting in sync() should not wait out the whole second
        for (int i = 0; i < 4 && g_save_req == g_save_done; i++) Scheduler::SleepMs(250);
        if (g_save_req != g_save_done) Scheduler::SleepMs(10);
    }
}

}  // namespace

// looks 20 times a second whether something waits for a save, and four times whether
// something changed: both read a few words of memory
static void saver_entry() {
    log_str("[persist] saver up on cpu "); log_dec((int)SMP::CpuIndex()); log_str("\r\n");
    for (;;) {
        autosave_tick();
        for (int i = 0; i < 5 && g_save_req == g_save_done; i++) Scheduler::SleepMs(50);
    }
}

bool PowerManager::SaveElsewhere(bool* ok) {
    Process* me = Scheduler::GetCurrentProcess();
    if (!g_saver || !me || me == g_saver) return false;
    const uint32_t t = RequestSave();
    if (!t) return false;
    const uint64_t t0 = Timer::GetRealMs64();
    while (!SaveDone(t, ok)) {
        if (Timer::GetRealMs64() - t0 > 120000u) { log_str("[persist] the save takes too long, not waiting any more\r\n"); *ok = false; break; }
        Scheduler::SleepMs(5);
    }
    return true;
}

void PowerManager::SetStorm(int mb) { g_storm_mb = mb; }

void PowerManager::Start() {
    if (g_worker_spawned) return;
    g_worker_spawned = true;
    // high tier: under a firefox cpu load the NORMAL kernel procs (gui, shell)
    // can be starved for a long time, and a power request must never wait.
    g_worker = Scheduler::SpawnKernelProcess("power", worker_entry, PRIO_HIGH, 64, 512);
    if (PersistStore::IncSave() && !DataFs::Active() && !ls_boot_flag("kurono.save.own=0"))
        g_saver = Scheduler::SpawnKernelProcess("saver", saver_entry, PRIO_NORMAL, 64, 1024);
}

// serialize the request fields before publishing the queued state, so the
// worker never reads a half-written action/origin.
static volatile uint32_t g_req_lock = 0;

bool PowerManager::Request(Action action, const char* origin) {
    if (action == ACTION_NONE) return false;
    while (__atomic_exchange_n(&g_req_lock, 1u, __ATOMIC_ACQ_REL)) {
        if (__atomic_load_n(&g_state, __ATOMIC_ACQUIRE) != 0) {
            SerialLogger::Log("[power] request ignored: another power action is in progress\r\n");
            return false;
        }
        Scheduler::SleepMs(1);
    }
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&g_state, &expected, 3u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_req_lock, 0u, __ATOMIC_RELEASE);
        SerialLogger::Log("[power] request ignored: another power action is in progress\r\n");
        return false;
    }
    __atomic_store_n(&g_action, (int)action, __ATOMIC_RELAXED);
    int i = 0;
    if (origin) {
        while (origin[i] && i < (int)sizeof(g_origin) - 1) { g_origin[i] = origin[i]; i++; }
    }
    g_origin[i] = 0;
    __atomic_store_n(&g_state, 1u, __ATOMIC_RELEASE);   // publish
    __atomic_store_n(&g_req_lock, 0u, __ATOMIC_RELEASE);
    SerialLogger::Log("[power] queued ");
    log_action_name((int)action);
    SerialLogger::Log(" from ");
    SerialLogger::Log(g_origin);
    SerialLogger::Log("\r\n");
    return true;
}

bool PowerManager::Busy() {
    return __atomic_load_n(&g_state, __ATOMIC_ACQUIRE) != 0;
}

void PowerManager::BackgroundTick() {
    background_pass();
}

uint32_t PowerManager::RequestSave() {
    if (!g_worker_spawned || (!DataFs::Active() && !PersistStore::Available())) return 0;
    uint32_t t = __atomic_add_fetch(&g_save_req, 1u, __ATOMIC_ACQ_REL);
    return t ? t : __atomic_add_fetch(&g_save_req, 1u, __ATOMIC_ACQ_REL);
}

void PowerManager::RequestSaveSoon() { __atomic_store_n(&g_save_soon, true, __ATOMIC_RELEASE); }

bool PowerManager::SaveDone(uint32_t ticket, bool* ok) {
    if ((int32_t)(__atomic_load_n(&g_save_done, __ATOMIC_ACQUIRE) - ticket) < 0) return false;
    if (ok) *ok = g_save_ok;
    return true;
}

bool PowerManager::PumpKickDue() {
    // while an action is queued or in progress, always. otherwise a slow background
    // kick runs only after the desktop is well past the firefox startup handshake, so
    // autosave can run even when the normal kernel picker starves the worker.
    if (__atomic_load_n(&g_state, __ATOMIC_ACQUIRE) != 0) return true;
    uint64_t now = Timer::GetRealMs64();
    if (now < 90000u) return false;
    if (now - g_last_auto_kick_ms < 30000u) return false;
    g_last_auto_kick_ms = now;
    return true;
}

bool PowerManager::PumpKick() {
    // the acpi button is polled from this always-running path as well, so a
    // press is seen even when the power worker itself is starved.
    uint64_t now = Timer::GetRealMs64();
    if (now - g_last_pump_kick_ms >= 200u) {
        g_last_pump_kick_ms = now;
        if (HAL::AcpiPowerButtonPressed()) {
            log_str("[power] ACPI power button pressed\r\n");
            ScreenPower::PowerButton();
        }
    }
    if (!g_worker || !PumpKickDue()) return false;
    return Scheduler::DonateToKernelProc(g_worker, 2);
}

bool PowerManager::Ending() {
    return Busy() && __atomic_load_n(&g_action, __ATOMIC_ACQUIRE) >= ACTION_RESTART;
}

void PowerManager::SetFirmwareS3(bool on) { g_firmware_s3 = on; if (on) ScreenPower::SetPauseApps(true); }

void PowerManager::NotifyPowerButton() {
    g_button = true;
}

void PowerManager::SetTest(const char* spec, uint32_t delay_ms) {
    if (!spec) { g_test[0] = 0; return; }
    int i = 0;
    while (spec[i] && i < (int)sizeof(g_test) - 1) { g_test[i] = spec[i]; i++; }
    g_test[i] = 0;
    g_test_delay_ms = delay_ms ? delay_ms : 15000;
}

// end of file.
