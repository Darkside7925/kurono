#include "logging.h"
#include "kpaths.h"
#include "../fs/kvfs.h"
#include "../drivers/timer.h"   // GetRealMs64: time-bounded proc-event flush
#include "kos.h"   // Kos::Cmdline for the kurono.kls.proclog revert flag

// kurono runtime logging: lightweight, no daemon. one canonical root,
// /kurono/var/log (see kpaths.h).

namespace {
    static bool g_fs_ready = false;

    // serial mirror staging: EVERY serial line lands here first (any context),
    // and only the LoggingProcess moves it into kvfs. 32k of headroom; when full
    // the mirror drops lines (the real serial console always has everything).
    static char g_serial_pending[32768];
    static int  g_serial_pending_len = 0;

    static char g_boot_pending[8192];
    static int  g_boot_pending_len = 0;

    static char g_system_pending[8192];
    static int  g_system_pending_len = 0;

    // per-process lifecycle events wait in this ring instead of being appended to
    // kvfs inside kls. LoggingProcess moves them out every 500 ms.
    // kurono.kls.proclog=global appends them directly instead.
    struct PendingProcLog {
        char name[40];
        char event[12];
        char detail[48];
        int  pid;
        uint32_t serial;      // drop detector: enqueue order
    };
    static constexpr int PROC_PENDING_N = 512;
    static PendingProcLog g_proc_pending[PROC_PENDING_N];
    static int  g_proc_pending_head = 0;   // next write slot
    static int  g_proc_pending_tail = 0;   // next read slot
    static uint32_t g_proc_pending_seq = 0;
    static uint32_t g_proc_pending_drops = 0;

    static int str_len(const char* s) {
        int n = 0;
        if (!s) return 0;
        while (s[n]) n++;
        return n;
    }

    static void str_cpy(char* dst, const char* src, int max_len) {
        if (!dst || max_len < 1) return;
        int i = 0;
        if (src) {
            while (src[i] && i < max_len - 1) { dst[i] = src[i]; i++; }
        }
        dst[i] = 0;
    }

    static void str_cat(char* dst, const char* src, int max_len) {
        if (!dst || max_len < 1) return;
        int n = str_len(dst);
        int i = 0;
        if (src) {
            while (src[i] && n < max_len - 1) { dst[n++] = src[i++]; }
        }
        dst[n] = 0;
    }

    static void int_to_str(int value, char* out, int out_len) {
        if (!out || out_len < 2) return;
        if (value < 0) { out[0] = '-'; int_to_str(-value, out + 1, out_len - 1); return; }
        char tmp[16];
        int len = 0;
        do { tmp[len++] = (char)('0' + (value % 10)); value /= 10; } while (value && len < (int)sizeof(tmp));
        int i = 0;
        while (len > 0 && i < out_len - 1) out[i++] = tmp[--len];
        out[i] = 0;
    }

    static bool is_safe_log_char(char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
    }

    static void sanitize_log_name(char* dst, const char* src, int max_len) {
        if (!dst || max_len < 2) return;
        int out = 0;
        if (src) {
            for (int i = 0; src[i] && out < max_len - 1; i++)
                dst[out++] = is_safe_log_char(src[i]) ? src[i] : '_';
        }
        if (out == 0) { str_cpy(dst, "process", max_len); return; }
        dst[out] = 0;
    }

    static void append_buffer(char* buffer, int& len, int cap, const char* text) {
        if (!buffer || cap <= 1 || !text) return;
        for (int i = 0; text[i] && len < cap - 1; i++) buffer[len++] = text[i];
        buffer[len] = 0;
    }

    static void ensure_file(const char* path) {
        if (!KVFS::Exists(path)) KVFS::CreateFile(path);
    }

    // the log files live in ram. at the cap the file becomes NAME.1 (the one before it
    // goes) and a new one starts.
    static const int LOG_FILE_CAP = 1024 * 1024;
    static void rotate_if_big(const char* path) {
        if (KVFS::GetFileSize(path) < LOG_FILE_CAP) return;
        char old[240];
        str_cpy(old, path, sizeof(old));
        str_cat(old, ".1", sizeof(old));
        KVFS::Unlink(old);
        if (KVFS::Move(path, old) != KVFS_OK) KVFS::Truncate(path, 0);
    }

    static void append_file_text(const char* path, const char* text) {
        if (!path || !text || !*text) return;
        rotate_if_big(path);
        ensure_file(path);
        KVFS::AppendFile(path, text, (uint32_t)str_len(text));
    }

    static void format_line(char* out, int out_len, const char* prefix, const char* message, const char* detail) {
        if (!out || out_len < 2) return;
        out[0] = 0;
        if (prefix && *prefix) str_cat(out, prefix, out_len);
        if (message && *message) str_cat(out, message, out_len);
        if (detail && *detail) { str_cat(out, ": ", out_len); str_cat(out, detail, out_len); }
        str_cat(out, "\n", out_len);
    }

    //  create the single canonical log tree ONCE (the dirs/files persist, so a
    //  per-line storm of Mkdirs would needlessly take the vfs lock).
    static void ensure_core_layout() {
        static bool done = false;
        if (done) return;
        done = true;
        KVFS::Mkdirs(KP_LOG_DIR);
        KVFS::Mkdirs(KP_LOG_CRASH_DIR);
        KVFS::Mkdirs(KP_LOG_APPS_DIR);
        KVFS::Mkdirs(KP_LOG_PROC_DIR);
        ensure_file(KP_LOG_SERIAL);
        ensure_file(KP_LOG_SYSTEM);
        ensure_file(KP_LOG_BOOT);
        ensure_file(KP_LOG_NETWORK);
        ensure_file(KP_LOG_SECURITY);
    }

    //  /kurono/var/log/<dir>/<pid>_<name>.log
    static void build_sub_log_path(char* out, int out_len, const char* dir, const char* name, int pid) {
        char safe_name[64];
        char pid_text[16];
        sanitize_log_name(safe_name, name, sizeof(safe_name));
        int_to_str(pid, pid_text, sizeof(pid_text));
        out[0] = 0;
        str_cat(out, dir, out_len);
        str_cat(out, "/", out_len);
        str_cat(out, pid_text, out_len);
        str_cat(out, "_", out_len);
        str_cat(out, safe_name, out_len);
        str_cat(out, ".log", out_len);
    }

    static void flush_pending_logs() {
        if (!g_fs_ready) return;
        append_file_text(KP_LOG_SERIAL, g_serial_pending);
        append_file_text(KP_LOG_BOOT,   g_boot_pending);
        append_file_text(KP_LOG_SYSTEM, g_system_pending);
        g_serial_pending_len = 0; g_serial_pending[0] = 0;
        g_boot_pending_len   = 0; g_boot_pending[0]   = 0;
        g_system_pending_len = 0; g_system_pending[0] = 0;
    }
}

// every serial line mirrors into kvfs, and with several cores logging that was
// unsynchronised mutation. this recursive guard serialises it.
#include "../proc/smp.h"
static volatile uint32_t g_rtlog_word  = 0;
static volatile int      g_rtlog_owner = -1;
// returns false when this cpu already owns it (nested: nothing to release).
static bool rtlog_acquire() {
    int cpu = (int)SMP::CpuIndex();
    if (g_rtlog_owner == cpu) return false;
    for (;;) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&g_rtlog_word, &expected, 1u, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
        do { __asm__ __volatile__("pause" ::: "memory"); }
        while (__atomic_load_n(&g_rtlog_word, __ATOMIC_RELAXED) != 0);
    }
    g_rtlog_owner = cpu;
    return true;
}
static void rtlog_release() {
    g_rtlog_owner = -1;
    __atomic_store_n(&g_rtlog_word, 0u, __ATOMIC_RELEASE);
}
struct RtLogGuard {
    bool nested;
    RtLogGuard() { nested = !rtlog_acquire(); }
    ~RtLogGuard() { if (!nested) rtlog_release(); }
};

// the rtlog guard only protects the static staging buffers. holding it across
// kvfs or heap work inverted against those locks, so it is released before that
// work. kurono.rtlogleaf=0 holds it across them again.
static bool g_rtlog_hold_across_kvfs = false;
void RuntimeLog::SetHoldGuardAcrossKvfs(bool on) { g_rtlog_hold_across_kvfs = on; }

// takes the guard only in the reverted (kurono.rtlogleaf=0) mode, for the whole
// log call as before; otherwise a no-op.
struct RtLogLegacyGuard {
    bool held;
    RtLogLegacyGuard() : held(g_rtlog_hold_across_kvfs && rtlog_acquire()) {}
    ~RtLogLegacyGuard() { if (held) rtlog_release(); }
};

namespace {
    // exact boot-cmdline token match, the same semantics as linux_syscall.cpp's
    // ls_boot_flag (logging is below the linux layer and does not include it).
    bool boot_token(const char* token) {
        const char* s = Kos::Cmdline();
        if (!s || !token || !*token) return false;
        size_t n = 0; while (token[n]) n++;
        for (const char* p = s; *p; p++) {
            if (p != s && p[-1] != ' ') continue;
            size_t i = 0; while (i < n && p[i] == token[i]) i++;
            if (i == n && (p[n] == 0 || p[n] == ' ')) return true;
        }
        return false;
    }
    // read once; benign race (every cpu computes the same value).
    bool proc_log_queue_enabled() {
        static int mode = -1;
        int m = mode;
        if (m < 0) {
            m = (boot_token("kurono.kls.proclog=global") || boot_token("kurono.kls=global")) ? 0 : 1;
            mode = m;
        }
        return m == 1;
    }
    void append_proc_event(const PendingProcLog& e) {
        char path[224];
        char line[512];
        char prefix[128];
        char pid_text[16];
        build_sub_log_path(path, sizeof(path), KP_LOG_PROC_DIR, e.name, e.pid);
        int_to_str(e.pid, pid_text, sizeof(pid_text));
        prefix[0] = 0;
        str_cat(prefix, "[pid ", sizeof(prefix));
        str_cat(prefix, pid_text, sizeof(prefix));
        str_cat(prefix, " ", sizeof(prefix));
        str_cat(prefix, e.name, sizeof(prefix));
        str_cat(prefix, "] ", sizeof(prefix));
        format_line(line, sizeof(line), prefix, e.event, e.detail);
        ensure_core_layout();
        // one file per process, for the last 128 processes.
        static char s_kept[128][112];
        static int s_next = 0;
        char drop[112]; drop[0] = 0;
        {
            RtLogGuard _rtg;
            bool have = false;
            for (int i = 0; i < 128 && !have; i++) {
                int k = 0;
                while (k < 111 && s_kept[i][k] && s_kept[i][k] == path[k]) k++;
                have = path[0] && s_kept[i][k] == path[k];
            }
            if (!have) {
                str_cpy(drop, s_kept[s_next], sizeof(drop));
                str_cpy(s_kept[s_next], path, sizeof(s_kept[0]));
                s_next = (s_next + 1) % 128;
            }
        }
        if (drop[0]) KVFS::Unlink(drop);
        append_file_text(path, line);
    }
    // called from the syscall's kls window: plain ring copy under the leaf log
    // guard, no kvfs/heap.
    void enqueue_proc_event(const char* name, int pid, const char* event, const char* detail) {
        RtLogGuard _rtg;
        int next = (g_proc_pending_head + 1) % PROC_PENDING_N;
        if (next == g_proc_pending_tail) {
            __atomic_add_fetch(&g_proc_pending_drops, 1u, __ATOMIC_RELAXED);
            return;
        }
        PendingProcLog* e = &g_proc_pending[g_proc_pending_head];
        str_cpy(e->name, name, sizeof(e->name));
        str_cpy(e->event, event, sizeof(e->event));
        str_cpy(e->detail, detail ? detail : "", sizeof(e->detail));
        e->pid = pid;
        e->serial = ++g_proc_pending_seq;
        g_proc_pending_head = next;
    }
    // this stages out under the guard and appends without it. it is bounded at 32 lines
    // and 3 ms per tick so the logging kproc's kls hold stays short.
    void flush_proc_events() {
        if (!g_fs_ready) return;
        int budget = 32;
        uint64_t t0 = Timer::GetRealMs64();
        while (budget > 0 && (Timer::GetRealMs64() - t0) < 3) {
            PendingProcLog batch[16];
            int n = 0;
            {
                RtLogGuard _rtg;
                while (n < 16 && budget > 0 && g_proc_pending_tail != g_proc_pending_head) {
                    batch[n++] = g_proc_pending[g_proc_pending_tail];
                    g_proc_pending_tail = (g_proc_pending_tail + 1) % PROC_PENDING_N;
                    budget--;
                }
                if (n == 0) break;
            }
            for (int i = 0; i < n; i++) append_proc_event(batch[i]);
        }
        // a lost line is otherwise invisible: one summary line per loss episode.
        // exchange, not read+store: a producer may be counting right now.
        uint32_t d = __atomic_exchange_n(&g_proc_pending_drops, 0u, __ATOMIC_RELAXED);
        if (d) {
            char msg[48];
            char num[16];
            msg[0] = 0;
            str_cat(msg, "proc-event ring full, dropped=", sizeof(msg));
            int_to_str((int)d, num, sizeof(num));
            str_cat(msg, num, sizeof(msg));
            RuntimeLog::LogSystem("proclog", msg);
        }
    }
    // before kvfs is up, stage the line under the guard and return true; once
    // it is up, return false WITHOUT holding anything so the caller writes kvfs
    // lock-free of rtlog.
    bool stage_unless_fs_ready(char* buf, int& len, int cap, const char* line) {
        RtLogGuard _rtg;
        if (g_fs_ready) return false;
        append_buffer(buf, len, cap, line);
        return true;
    }
    bool fs_ready_now() {
        RtLogGuard _rtg;
        return g_fs_ready;
    }
}

void RuntimeLog::InitFilesystem() {
    if (g_fs_ready) return;
    ensure_core_layout();
    KVFS::WriteString(KP_LOG_DIR "/README.txt",
        "Kurono system logs (minimal, no daemon)\n"
        "  boot.log     - boot milestones\n"
        "  system.log   - general runtime events\n"
        "  serial.log   - mirrored serial/driver/kernel console\n"
        "  network.log  - connect/disconnect/link/errors\n"
        "  security.log - amdo escalations, ksa prompts, grants/denials\n"
        "  crash/       - kernel panics + minidumps\n"
        "  apps/<app>.log         - per-app activity\n"
        "  processes/<pid>_<name>.log - per-process lifecycle\n");
    g_fs_ready = true;
    flush_pending_logs();
    RuntimeLog::LogSystem("logging", "log layout initialized at " KP_LOG_DIR);
    RuntimeLog::LogBoot("boot log online");
}

void RuntimeLog::MirrorSerial(const char* text) {
    RtLogGuard _rtg;   // cross-core kvfs/log serialization
    if (!text || !*text) return;
    // this always defers and never touches kvfs or heap, because it can run from a
    // timer irq or a fault dump. the static ring is flushed every 500 ms.
    if (g_serial_pending_len >= (int)sizeof(g_serial_pending) - 1) return;
    append_buffer(g_serial_pending, g_serial_pending_len, sizeof(g_serial_pending), text);
}

void RuntimeLog::FlushSerialMirror() {
    if (!g_fs_ready) return;
    flush_proc_events();   // queued per-process lifecycle lines
    // stage the pending text out under the log lock, then write to kvfs with
    // the lock RELEASED - an exception mid-append then finds no half-held log
    // state to recurse into (its MirrorSerial just stages into the ring).
    static char staged[sizeof(g_serial_pending)];
    int n;
    {
        RtLogGuard _rtg;
        n = g_serial_pending_len;
        if (n <= 0) return;
        for (int i = 0; i < n; i++) staged[i] = g_serial_pending[i];
        staged[n] = 0;
        g_serial_pending_len = 0;
        g_serial_pending[0]  = 0;
    }
    ensure_core_layout();
    append_file_text(KP_LOG_SERIAL, staged);
}

void RuntimeLog::LogSystem(const char* component, const char* message) {
    RtLogLegacyGuard _lg;   // kurono.rtlogleaf=0 only
    char line[512];
    char prefix[96];
    prefix[0] = 0;
    str_cat(prefix, "[", 96);
    str_cat(prefix, component ? component : "system", 96);
    str_cat(prefix, "] ", 96);
    format_line(line, sizeof(line), prefix, message, nullptr);
    if (stage_unless_fs_ready(g_system_pending, g_system_pending_len, sizeof(g_system_pending), line)) return;
    ensure_core_layout(); append_file_text(KP_LOG_SYSTEM, line);
}

void RuntimeLog::LogBoot(const char* message) {
    RtLogLegacyGuard _lg;   // kurono.rtlogleaf=0 only
    char line[512];
    format_line(line, sizeof(line), "[boot] ", message, nullptr);
    if (stage_unless_fs_ready(g_boot_pending, g_boot_pending_len, sizeof(g_boot_pending), line)) return;
    ensure_core_layout(); append_file_text(KP_LOG_BOOT, line);
}

void RuntimeLog::LogNetwork(const char* event, const char* detail) {
    RtLogLegacyGuard _lg;   // kurono.rtlogleaf=0 only
    if (!event || !*event) return;
    char line[512];
    format_line(line, sizeof(line), "[net] ", event, detail);
    if (stage_unless_fs_ready(g_system_pending, g_system_pending_len, sizeof(g_system_pending), line)) return;
    ensure_core_layout(); append_file_text(KP_LOG_NETWORK, line);
}

void RuntimeLog::LogSecurity(const char* event, const char* detail) {
    RtLogLegacyGuard _lg;   // kurono.rtlogleaf=0 only
    if (!event || !*event) return;
    char line[512];
    format_line(line, sizeof(line), "[sec] ", event, detail);
    if (stage_unless_fs_ready(g_system_pending, g_system_pending_len, sizeof(g_system_pending), line)) return;
    ensure_core_layout(); append_file_text(KP_LOG_SECURITY, line);
}

void RuntimeLog::LogCrash(const char* summary, const char* detail) {
    RtLogLegacyGuard _lg;   // kurono.rtlogleaf=0 only
    if (!summary || !*summary) return;
    char line[512];
    format_line(line, sizeof(line), "[crash] ", summary, detail);
    if (stage_unless_fs_ready(g_system_pending, g_system_pending_len, sizeof(g_system_pending), line)) return;
    ensure_core_layout();
    append_file_text(KP_LOG_CRASH_DIR "/crash.log", line);
}

void RuntimeLog::LogAppEvent(const char* app, const char* event, const char* detail) {
    RtLogLegacyGuard _lg;   // kurono.rtlogleaf=0 only
    if (!app || !*app || !event || !*event) return;
    char path[192];
    char line[512];
    char prefix[96];
    char safe[64];
    sanitize_log_name(safe, app, sizeof(safe));
    path[0] = 0;
    str_cat(path, KP_LOG_APPS_DIR "/", sizeof(path));
    str_cat(path, safe, sizeof(path));
    str_cat(path, ".log", sizeof(path));
    prefix[0] = 0;
    str_cat(prefix, "[", 96);
    str_cat(prefix, app, 96);
    str_cat(prefix, "] ", 96);
    format_line(line, sizeof(line), prefix, event, detail);
    if (!fs_ready_now()) { RuntimeLog::LogSystem("apps", line); return; }
    ensure_core_layout(); append_file_text(path, line);
}

void RuntimeLog::LogProcessEvent(const char* process_name, int pid, const char* event, const char* detail) {
    RtLogLegacyGuard _lg;   // kurono.rtlogleaf=0 only
    if (!process_name || !*process_name || !event || !*event) return;
    // once kvfs is up the event is queued, and LoggingProcess appends it. the
    // creating or exiting syscall then does not pay 4-5 kvfs appends while kls is held.
    // at boot, and with kurono.kls.proclog=global, the append happens right away.
    if (g_fs_ready && proc_log_queue_enabled()) {
        enqueue_proc_event(process_name, pid, event, detail);
        return;
    }
    char path[224];
    char line[512];
    char prefix[128];
    char pid_text[16];
    build_sub_log_path(path, sizeof(path), KP_LOG_PROC_DIR, process_name, pid);
    int_to_str(pid, pid_text, sizeof(pid_text));
    prefix[0] = 0;
    str_cat(prefix, "[pid ", sizeof(prefix));
    str_cat(prefix, pid_text, sizeof(prefix));
    str_cat(prefix, " ", sizeof(prefix));
    str_cat(prefix, process_name, sizeof(prefix));
    str_cat(prefix, "] ", sizeof(prefix));
    format_line(line, sizeof(line), prefix, event, detail);
    if (stage_unless_fs_ready(g_system_pending, g_system_pending_len, sizeof(g_system_pending), line)) return;
    ensure_core_layout(); append_file_text(path, line);
}
