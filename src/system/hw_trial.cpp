// hw_trial.cpp: see hw_trial.h.
#include "hw_trial.h"
#include "../kernel/kcrash.h"
#include "../kernel/kld_auto.h"   // TryAgain
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../drivers/nvme.h"
#include "../drivers/timer.h"
#include "../proc/scheduler.h"
#include "../ui/notification.h"
#include "../hal/hal.h"
#include "freezerec.h"

extern "C" void* memset(void* dst, int v, size_t n);
extern "C" void* memcpy(void* dst, const void* src, size_t n);

namespace {

const char FILE83[] = "HWTRIAL CFG";
const uint32_t FILE_BYTES = 8192;
const uint32_t SLOT_BYTES = 4096;
const uint32_t SLOT_MAGIC = 0x48575431u;   // 'HWT1'
const uint16_t SLOT_VERSION = 1;
const uint32_t REC_BYTES = 72;
const uint32_t RECS_OFF = 12;
const uint32_t CKSUM_OFF = SLOT_BYTES - 4;
const uint32_t SEEN_OFF = 3072;            // magic, driver bits, build id; zeros in older files
const uint32_t SEEN_MAGIC = 0x4E454553u;   // 'SEEN'
const uint32_t WATCH_NEW_MS = 30000, WATCH_SEEN_MS = 60000, WATCH_USES = 3;

enum { STATUS_NONE = 0, STATUS_OK = 1, STATUS_FAILED = 2 };

struct Def { const char* name; const char* human; };
const Def kDefs[HwTrial::MAX_DRIVERS] = {
    { "wifi",      "Wi-Fi" },
    { "touchpad",  "touchpad" },
    { "bluetooth", "Bluetooth" },
    { "camera",    "camera" },
    { "printing",  "printing" },
    { "igpu",      "Intel graphics" },
    { "nvidia",    "NVIDIA graphics" },
    { "battery",   "battery and lid" },
    { "r8169",     "Realtek Ethernet" },
    { "igc",       "Intel 2.5G Ethernet" },
    { "usbnet",    "USB Ethernet" },
    { "tg3",       "Broadcom Ethernet" },
    { "atlantic",  "Aquantia Ethernet" },
    { "alx",       "Atheros Ethernet" },
};
const int FIRST_COUNT = 7;
static_assert(RECS_OFF + REC_BYTES * HwTrial::MAX_DRIVERS <= SEEN_OFF, "hw trial records overlap the seen block");

struct Rec {
    bool enabled, marked, retry;
    uint8_t status;
    char reason[48];
};

Rec g_rec[HwTrial::MAX_DRIVERS];
bool g_rec_valid = false;
uint32_t g_seq = 0;
int g_active_slot = -1;
uint64_t g_lba = 0, g_span = 0;
uint32_t g_vol = 0;   // DiskLog::VolumeGen of g_lba
uint32_t g_lb = 0;
bool g_store_ok = false;

bool g_guard_off = false;
bool g_flag_set[HwTrial::MAX_DRIVERS];
bool g_flag_on[HwTrial::MAX_DRIVERS];
bool g_safe = false, g_recovery = false, g_setup = false;
bool g_ctx_ready = false;
volatile bool g_ready = false;
volatile bool g_desktop_up = false;

volatile uint32_t g_entry_lock = 0;
volatile uint32_t g_mutex = 0;
char g_baton[16] = "";
uint64_t g_baton_start = 0;
uint32_t g_started_mask = 0;   // drivers that got a real mark this boot
bool g_retry_used = false;
// graphics drivers that serve but still have their mark, and since when
uint32_t g_watch_mask = 0;
uint64_t g_watch_ms[HwTrial::MAX_DRIVERS];
uint32_t g_watch_base[HwTrial::MAX_DRIVERS];
uint32_t g_seen_mask = 0;      // drivers the desktop was used with, on this very kernel
volatile uint32_t g_uses = 0;
int g_test_uses = 0;
bool g_notified[HwTrial::MAX_DRIVERS];
uint8_t g_slotbuf[SLOT_BYTES];

int g_test_mode = -1;   // -1 none, 0 ok, 1 fail, 2 hang, 3 panic, 4 reboot
char g_test_name[16] = "";

int slen(const char* s) { int n = 0; if (s) while (s[n]) n++; return n; }
bool seq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
void scopy(char* d, const char* s, int cap) {
    int i = 0;
    if (s) while (s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
int find_idx(const char* name) {
    if (!name) return -1;
    for (int i = 0; i < HwTrial::MAX_DRIVERS; i++)
        if (seq(kDefs[i].name, name)) return i;
    return -1;
}
bool is_gpu(int i) { return seq(kDefs[i].name, "igpu") || seq(kDefs[i].name, "nvidia"); }
uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
void wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
uint16_t rd16(const uint8_t* p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
void wr16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
uint32_t fnv(const uint8_t* p, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

void lock_mutex() {
    for (;;) {
        uint32_t e = 0;
        if (__atomic_compare_exchange_n(&g_mutex, &e, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
        if (Scheduler::IsPreemptiveKernelSchedulerActive()) Scheduler::SleepMs(1);
        else for (volatile int d = 0; d < 10000; d++) __asm__ __volatile__("pause");
    }
}
void unlock_mutex() { __atomic_store_n(&g_mutex, 0u, __ATOMIC_RELEASE); }

void lock_entry() {
    for (;;) {
        uint32_t e = 0;
        if (__atomic_compare_exchange_n(&g_entry_lock, &e, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
        Scheduler::SleepMs(5);
    }
}
void unlock_entry() { __atomic_store_n(&g_entry_lock, 0u, __ATOMIC_RELEASE); }

void log_s(const char* s) { SerialLogger::Log(s); }
void log_name(const char* name) { SerialLogger::Log(name ? name : "?"); }
void log_reason(const char* r) {
    if (!r) return;
    char t[48];
    int n = 0;
    for (int i = 0; r[i] && n < 47; i++) {
        char c = r[i];
        if (c == '\r' || c == '\n') c = ' ';
        t[n++] = c;
    }
    t[n] = 0;
    SerialLogger::Log(t);
}

// fill a slot from g_rec and write it to the other slot, flushed.
bool write_slot_locked() {
    if (!g_store_ok || !g_lba || !g_lb || SLOT_BYTES % g_lb) return false;
    if (g_vol != DiskLog::VolumeGen()) {
        g_store_ok = false;
        log_s("[hwtrial] the setup formatted the KURONO partition: no marks for the rest of this boot\r\n");
        return false;
    }
    uint32_t use_seq = g_seq + 1;
    int slot = (int)(use_seq & 1u);
    memset(g_slotbuf, 0, SLOT_BYTES);
    wr32(g_slotbuf + 0, SLOT_MAGIC);
    wr16(g_slotbuf + 4, SLOT_VERSION);
    wr16(g_slotbuf + 6, (uint16_t)HwTrial::MAX_DRIVERS);
    wr32(g_slotbuf + 8, use_seq);
    for (int i = 0; i < HwTrial::MAX_DRIVERS; i++) {
        uint8_t* r = g_slotbuf + RECS_OFF + i * REC_BYTES;
        scopy((char*)r, kDefs[i].name, 16);
        r[16] = g_rec[i].enabled ? 1 : 0;
        r[17] = g_rec[i].marked ? 1 : 0;
        r[18] = g_rec[i].retry ? 1 : 0;
        r[19] = g_rec[i].status;
        scopy((char*)r + 20, g_rec[i].reason, 48);
    }
    uint64_t build = KPanicLog::BuildId();
    wr32(g_slotbuf + SEEN_OFF, SEEN_MAGIC);
    wr32(g_slotbuf + SEEN_OFF + 4, g_seen_mask);
    wr32(g_slotbuf + SEEN_OFF + 8, (uint32_t)build);
    wr32(g_slotbuf + SEEN_OFF + 12, (uint32_t)(build >> 32));
    wr32(g_slotbuf + CKSUM_OFF, fnv(g_slotbuf, CKSUM_OFF));
    uint64_t lba = g_lba + (uint64_t)slot * (SLOT_BYTES / g_lb);
    bool ok = false;
    for (int t = 0; t < 20 && !ok; t++) {
        ok = DiskLog::WriteRootExtent(lba, g_slotbuf, SLOT_BYTES, g_vol);
        if (!ok && Scheduler::IsPreemptiveKernelSchedulerActive()) Scheduler::SleepMs(10);
    }
    if (!ok) {
        log_s("[hwtrial] mark write FAILED\r\n");
        return false;
    }
    if (!NVMe::FlushSleeping()) log_s("[hwtrial] flush did not complete\r\n");
    g_seq = use_seq;
    g_active_slot = slot;
    return true;
}

bool slot_valid(const uint8_t* b) {
    if (rd32(b) != SLOT_MAGIC || rd16(b + 4) != SLOT_VERSION) return false;
    // an older file has fewer records and stays valid: its marks must not be lost
    if (rd16(b + 6) < FIRST_COUNT || rd16(b + 6) > (uint16_t)HwTrial::MAX_DRIVERS) return false;
    return rd32(b + CKSUM_OFF) == fnv(b, CKSUM_OFF);
}

void load_slot(const uint8_t* b) {
    for (int i = 0; i < (int)rd16(b + 6); i++) {
        const uint8_t* r = b + RECS_OFF + i * REC_BYTES;
        char stored[17];
        scopy(stored, (const char*)r, 17);
        int idx = find_idx(stored);
        if (idx < 0) idx = i;
        g_rec[idx].enabled = r[16] != 0;
        g_rec[idx].marked = r[17] != 0;
        g_rec[idx].retry = r[18] != 0;
        g_rec[idx].status = r[19];
        scopy(g_rec[idx].reason, (const char*)r + 20, 48);
    }
    // another kernel may draw nothing where the last one was fine
    uint64_t build = KPanicLog::BuildId();
    bool same = rd32(b + SEEN_OFF) == SEEN_MAGIC && rd32(b + SEEN_OFF + 8) == (uint32_t)build &&
                rd32(b + SEEN_OFF + 12) == (uint32_t)(build >> 32);
    g_seen_mask = same ? rd32(b + SEEN_OFF + 4) : 0;
}

void defaults() {
    for (int i = 0; i < HwTrial::MAX_DRIVERS; i++) {
        g_rec[i].enabled = true;
        g_rec[i].marked = false;
        g_rec[i].retry = false;
        g_rec[i].status = STATUS_NONE;
        g_rec[i].reason[0] = 0;
    }
}

void read_file() {
    g_store_ok = false;
    g_seq = 0;
    g_active_slot = -1;
    g_lba = 0; g_span = 0; g_lb = DiskLog::LbaSize();
    g_vol = DiskLog::VolumeGen();
    if (!DiskLog::Ready()) {
        log_s("[hwtrial] no KURONO partition: guard has no mark store\r\n");
        g_rec_valid = true;
        return;
    }
    uint64_t sz = 0;
    int rc = DiskLog::StatRootFile(FILE83, &sz);
    if (rc != 0) {
        int cr = DiskLog::CreateRootFileContig(FILE83, FILE_BYTES);
        if (cr != 0) {
            log_s("[hwtrial] could not create HWTRIAL.CFG rc=");
            SerialLogger::LogDec(cr);
            log_s("\r\n");
            g_rec_valid = true;
            return;
        }
        log_s("[hwtrial] created HWTRIAL.CFG\r\n");
    }
    uint32_t size = 0;
    rc = DiskLog::RootFileExtent(FILE83, &g_lba, &g_span, &size);
    if (rc != 0 || size != FILE_BYTES || g_span < FILE_BYTES) {
        log_s("[hwtrial] HWTRIAL.CFG unusable rc=");
        SerialLogger::LogDec(rc);
        log_s(" size="); SerialLogger::LogDec((int)size);
        log_s("\r\n");
        g_rec_valid = true;
        return;
    }
    static uint8_t buf[FILE_BYTES];
    memset(buf, 0, sizeof(buf));
    int64_t got = DiskLog::ReadRootFileAt(FILE83, 0, buf, FILE_BYTES);
    g_rec_valid = true;
    if (got != (int64_t)FILE_BYTES) {
        log_s("[hwtrial] HWTRIAL.CFG short read, using defaults\r\n");
        defaults();
        g_store_ok = true;
        lock_mutex();
        write_slot_locked();
        unlock_mutex();
        return;
    }
    bool v0 = slot_valid(buf);
    bool v1 = slot_valid(buf + SLOT_BYTES);
    if (!v0 && !v1) {
        log_s("[hwtrial] HWTRIAL.CFG no valid slot, using defaults\r\n");
        defaults();
        g_store_ok = true;
        lock_mutex();
        write_slot_locked();
        unlock_mutex();
        return;
    }
    const uint8_t* use = buf;
    int slot = 0;
    if (v0 && v1) {
        if (rd32(buf + SLOT_BYTES + 8) > rd32(buf + 8)) { use = buf + SLOT_BYTES; slot = 1; }
    } else if (v1) { use = buf + SLOT_BYTES; slot = 1; }
    defaults();
    load_slot(use);
    g_seq = rd32(use + 8);
    g_active_slot = slot;
    g_store_ok = true;
    (void)sz;
}

// value of "key=" in the cmdline into out
bool cmd_value(const char* cmd, const char* key, char* out, int cap) {
    if (!cmd || !key) return false;
    int kl = slen(key);
    for (const char* p = cmd; *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        const char* start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        int len = (int)(p - start);
        if (len > kl && start[kl] == '=') {
            int ok = 1;
            for (int i = 0; i < kl; i++) if (start[i] != key[i]) { ok = 0; break; }
            if (ok) {
                const char* v = start + kl + 1;
                int vn = len - kl - 1, n = 0;
                while (n < vn && n < cap - 1) { out[n] = v[n]; n++; }
                out[n] = 0;
                return true;
            }
        }
    }
    return false;
}

void post_left_off_many(int* idxs, int n) {
    if (n <= 0) return;
    char body[240];
    int p = 0;
    const char* pre = "The ";
    while (*pre && p < 200) body[p++] = *pre++;
    for (int k = 0; k < n && p < 200; k++) {
        if (k > 0) {
            const char* sep = (k == n - 1) ? (n > 2 ? ", and " : " and ") : ", ";
            for (int i = 0; sep[i] && p < 200; i++) body[p++] = sep[i];
        }
        const char* h = kDefs[idxs[k]].human;
        for (int i = 0; h[i] && p < 200; i++) body[p++] = h[i];
    }
    const char* suf = (n == 1)
        ? " driver was left off because the last start did not finish. Turn it on again in Settings."
        : " drivers were left off because the last start did not finish. Turn them on again in Settings.";
    for (int i = 0; suf[i] && p < 230; i++) body[p++] = suf[i];
    body[p] = 0;
    NotificationManager::Post("Hardware driver left off", body, NotificationManager::ICON_WARNING, 12000);
}

void post_failed(int idx, const char* reason) {
    char body[200];
    const char* h = kDefs[idx].human;
    int p = 0;
    const char* pre = "The ";
    while (*pre && p < 190) body[p++] = *pre++;
    for (int i = 0; h[i] && p < 190; i++) body[p++] = h[i];
    const char* mid = " driver reported a problem: ";
    for (int i = 0; mid[i] && p < 190; i++) body[p++] = mid[i];
    if (reason) for (int i = 0; reason[i] && p < 190; i++) {
        char c = reason[i]; if (c == '\r' || c == '\n') c = ' ';
        body[p++] = c;
    }
    const char* suf = ". It will try again on the next start.";
    for (int i = 0; suf[i] && p < 190; i++) body[p++] = suf[i];
    body[p] = 0;
    NotificationManager::Post("Hardware driver failed", body, NotificationManager::ICON_ERROR, 10000);
}

[[noreturn]] void park() {
    for (;;) Scheduler::SleepMs(600000);
}

}  // namespace

namespace HwTrial {

bool Known(const char* name) { return find_idx(name) >= 0; }
int Count() { return MAX_DRIVERS; }
const char* NameAt(int i) { return (i >= 0 && i < MAX_DRIVERS) ? kDefs[i].name : ""; }
const char* HumanName(int i) { return (i >= 0 && i < MAX_DRIVERS) ? kDefs[i].human : ""; }

void ParseBoot(const char* cmdline) {
    char v[32];
    g_guard_off = cmd_value(cmdline, "kurono.hwtrial", v, (int)sizeof(v)) && v[0] == '0' && v[1] == 0;
    for (int i = 0; i < MAX_DRIVERS; i++) {
        char key[48];
        int p = 0;
        const char* pre = "kurono.hw.";
        while (*pre) key[p++] = *pre++;
        for (int k = 0; kDefs[i].name[k]; k++) key[p++] = kDefs[i].name[k];
        key[p] = 0;
        if (cmd_value(cmdline, key, v, (int)sizeof(v))) {
            g_flag_set[i] = true;
            g_flag_on[i] = v[0] == '1';
        }
    }
    g_test_mode = -1;
    g_test_name[0] = 0;
    // kurono.hwtrial.use=N: the test driver is followed by N uses of the desktop
    if (cmd_value(cmdline, "kurono.hwtrial.use", v, (int)sizeof(v)) && v[0] >= '0' && v[0] <= '9') g_test_uses = v[0] - '0';
    if (cmd_value(cmdline, "kurono.hwtrial.test", v, (int)sizeof(v)) && v[0]) {
        char mode[16]; int n = 0;
        int i = 0;
        while (v[i] && v[i] != ':' && n < 15) mode[n++] = v[i++];
        mode[n] = 0;
        if (v[i] == ':') { scopy(g_test_name, v + i + 1, 16); }
        else scopy(g_test_name, "touchpad", 16);
        if (!Known(g_test_name)) scopy(g_test_name, "touchpad", 16);
        if (seq(mode, "ok")) g_test_mode = 0;
        else if (seq(mode, "fail")) g_test_mode = 1;
        else if (seq(mode, "hang")) g_test_mode = 2;
        else if (seq(mode, "panic")) g_test_mode = 3;
        else if (seq(mode, "reboot")) g_test_mode = 4;
    }
}

void SetBootContext(bool safe, bool recovery, bool setup) {
    g_safe = safe;
    g_recovery = recovery;
    g_setup = setup;
    __atomic_store_n(&g_ctx_ready, true, __ATOMIC_RELEASE);
}

bool TestWanted() { return g_test_mode >= 0; }
const char* TestMode() {
    switch (g_test_mode) {
        case 0: return "ok";
        case 1: return "fail";
        case 2: return "hang";
        case 3: return "panic";
        case 4: return "reboot";
        default: return "";
    }
}
const char* TestName() { return g_test_name; }

void NoteDesktopPainted() {
    FreezeRec::Arm();   // the first painted desktop starts the freeze watcher
    if (!__atomic_exchange_n(&g_desktop_up, true, __ATOMIC_ACQ_REL)) {
        // nothing else; BootEntry polls it and posts the mark notifications
    }
}

bool MayStart(const char* name) {
    int idx = find_idx(name);
    if (idx < 0) return false;
    lock_entry();
    while (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(10);
    // a graphics driver is guarded in any case: a black screen has no other way back, and
    // kurono.hwtrial=0 is in the start entries that keep a log.
    const bool guard_off = g_guard_off && !is_gpu(idx);
    if (!guard_off) {
        while (!__atomic_load_n(&g_desktop_up, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(20);
    }
    if (guard_off) {
        log_s("[hwtrial] "); log_name(name); log_s(": guard off (kurono.hwtrial=0), starting\r\n");
        unlock_entry();
        return true;
    }
    lock_mutex();
    bool safe = g_safe || g_recovery;
    bool setup = g_setup;
    bool setup_ok = seq(name, "wifi") || seq(name, "touchpad");
    bool eff = g_flag_set[idx] ? g_flag_on[idx] : g_rec[idx].enabled;
    if (safe) {
        unlock_mutex(); unlock_entry();
        log_s("[hwtrial] "); log_name(name); log_s(": not started (safe start or Recovery)\r\n");
        return false;
    }
    // the setup boot has no KURONO partition for a mark: only the touchpad
    // and wi-fi start there, never a gpu or other trial driver.
    if (setup && !setup_ok) {
        unlock_mutex(); unlock_entry();
        log_s("[hwtrial] "); log_name(name); log_s(": not started (setup boot: touchpad and wi-fi only)\r\n");
        return false;
    }
    if (!eff) {
        bool flagoff = g_flag_set[idx] && !g_flag_on[idx];
        unlock_mutex(); unlock_entry();
        log_s("[hwtrial] "); log_name(name); log_s(flagoff ? ": not started (kurono.hw flag is 0)\r\n"
                                                         : ": not started (switched off in Settings)\r\n");
        return false;
    }
    if (g_rec[idx].marked) {
        unlock_mutex(); unlock_entry();
        log_s("[hwtrial] "); log_name(name); log_s(": skipped, the last start did not finish\r\n");
        return false;
    }
    if (g_rec[idx].retry && g_retry_used) {
        // another retried driver already went first this boot
        unlock_mutex(); unlock_entry();
        log_s("[hwtrial] "); log_name(name); log_s(": waiting for a later start (one retry per boot)\r\n");
        return false;
    }
    bool is_retry = g_rec[idx].retry;
    unlock_mutex();

    // wait for the previous driver: Healthy, Failed or 20 s
    for (;;) {
        lock_mutex();
        bool busy = g_baton[0] != 0 && !seq(g_baton, name);
        bool expired = false;
        if (busy) {
            uint64_t now = Scheduler::NowMs();
            if (now >= g_baton_start && now - g_baton_start >= TRIAL_TIMEOUT_MS) {
                log_s("[hwtrial] "); log_name(g_baton);
                log_s(": no Healthy or Failed after 20 s, continuing\r\n");
                g_baton[0] = 0;
                busy = false;
                expired = true;
            }
        }
        if (!busy) {
            unlock_mutex();
            (void)expired;
            break;
        }
        unlock_mutex();
        Scheduler::SleepMs(20);
    }

    lock_mutex();
    // the state may have changed while we waited
    eff = g_flag_set[idx] ? g_flag_on[idx] : g_rec[idx].enabled;
    safe = g_safe || g_recovery;
    setup = g_setup;
    if (safe || !eff || g_rec[idx].marked || (g_rec[idx].retry && g_retry_used) ||
        (setup && !setup_ok)) {
        unlock_mutex(); unlock_entry();
        log_s("[hwtrial] "); log_name(name); log_s(": not started (state changed while waiting)\r\n");
        return false;
    }
    if (g_rec[idx].retry) is_retry = true;
    g_rec[idx].marked = true;
    g_rec[idx].retry = false;
    g_rec[idx].status = STATUS_NONE;
    bool w = write_slot_locked();
    if (!w && !setup) {
        g_rec[idx].marked = false;
        unlock_mutex(); unlock_entry();
        log_s("[hwtrial] "); log_name(name); log_s(": not started (mark could not be written)\r\n");
        return false;
    }
    if (!w) g_rec[idx].marked = false;   // setup boot with no mark store
    if (is_retry) g_retry_used = true;
    scopy(g_baton, name, 16);
    g_baton_start = Scheduler::NowMs();
    g_started_mask |= (1u << idx);
    unlock_mutex();
    unlock_entry();
    if (w) {
        log_s("[hwtrial] mark "); log_name(name); log_s(": starting (promise kept on disk)\r\n");
    } else {
        log_s("[hwtrial] "); log_name(name); log_s(": starting (setup boot, no mark store)\r\n");
    }
    return true;
}

void Healthy(const char* name) {
    int idx = find_idx(name);
    if (idx < 0) return;
    lock_mutex();
    bool started = (g_started_mask & (1u << idx)) != 0;
    if (seq(g_baton, name)) g_baton[0] = 0;
    if (!started) {
        unlock_mutex();
        log_s("[hwtrial] "); log_name(name); log_s(": healthy (no mark to clear)\r\n");
        return;
    }
    if (is_gpu(idx) && g_rec[idx].marked) {
        if (!(g_watch_mask & (1u << idx))) {
            g_watch_mask |= 1u << idx;
            g_watch_ms[idx] = Scheduler::NowMs();
            g_watch_base[idx] = g_uses;
            log_s("[hwtrial] "); log_name(name);
            log_s(g_seen_mask & (1u << idx) ? ": serves, was seen working before, mark stays 60 s\r\n"
                                            : ": serves, mark stays until the desktop was used\r\n");
        }
        unlock_mutex();
        return;
    }
    g_rec[idx].marked = false;
    g_rec[idx].retry = false;
    g_rec[idx].status = STATUS_OK;
    g_rec[idx].reason[0] = 0;
    g_started_mask &= ~(1u << idx);
    bool w = write_slot_locked();
    unlock_mutex();
    log_s("[hwtrial] "); log_name(name); log_s(w ? ": healthy, mark cleared\r\n" : ": healthy, could not clear mark\r\n");
}

void NoteUse() { __atomic_add_fetch(&g_uses, 1u, __ATOMIC_RELAXED); }

bool Watching() { return __atomic_load_n(&g_watch_mask, __ATOMIC_ACQUIRE) != 0; }

// once a second: a graphics driver whose picture somebody has worked with loses its mark
static void settle_watched() {
    if (!Watching()) return;
    lock_mutex();
    uint64_t now = Scheduler::NowMs();
    for (int i = 0; i < MAX_DRIVERS; i++) {
        uint32_t bit = 1u << i;
        if (!(g_watch_mask & bit)) continue;
        uint64_t t = now - g_watch_ms[i];
        uint32_t uses = __atomic_load_n(&g_uses, __ATOMIC_RELAXED) - g_watch_base[i];
        bool seen = t >= WATCH_NEW_MS && uses >= WATCH_USES;
        if (!seen && !((g_seen_mask & bit) && t >= WATCH_SEEN_MS)) continue;
        g_watch_mask &= ~bit;
        g_started_mask &= ~bit;
        g_seen_mask |= bit;
        g_rec[i].marked = false;
        g_rec[i].retry = false;
        g_rec[i].status = STATUS_OK;
        g_rec[i].reason[0] = 0;
        bool w = write_slot_locked();
        log_s("[hwtrial] "); log_name(kDefs[i].name);
        log_s(seen ? ": the desktop was used with it" : ": 60 s without trouble");
        log_s(w ? ", healthy, mark cleared\r\n" : ", healthy, could not clear mark\r\n");
    }
    unlock_mutex();
}

void Failed(const char* name, const char* reason) {
    int idx = find_idx(name);
    if (idx < 0) return;
    lock_mutex();
    bool started = (g_started_mask & (1u << idx)) != 0;
    if (seq(g_baton, name)) g_baton[0] = 0;
    if (!started) {
        unlock_mutex();
        log_s("[hwtrial] "); log_name(name); log_s(": failed (no mark to clear): "); log_reason(reason); log_s("\r\n");
        return;
    }
    g_rec[idx].marked = false;
    g_rec[idx].retry = false;
    g_rec[idx].status = STATUS_FAILED;
    scopy(g_rec[idx].reason, reason ? reason : "", 48);
    g_watch_mask &= ~(1u << idx);
    g_seen_mask &= ~(1u << idx);
    g_started_mask &= ~(1u << idx);
    bool w = write_slot_locked();
    unlock_mutex();
    log_s("[hwtrial] "); log_name(name); log_s(w ? ": failed, mark cleared: " : ": failed, could not clear mark: ");
    log_reason(reason);
    log_s("\r\n");
    post_failed(idx, reason);
}

bool Reset(const char* name) {
    int idx = find_idx(name);
    if (idx < 0) return false;
    lock_mutex();
    g_watch_mask &= ~(1u << idx);
    g_seen_mask &= ~(1u << idx);
    g_rec[idx].enabled = true;
    g_rec[idx].marked = false;
    g_rec[idx].retry = true;
    g_rec[idx].status = STATUS_NONE;
    g_rec[idx].reason[0] = 0;
    bool w = g_store_ok ? write_slot_locked() : false;
    unlock_mutex();
    log_s("[hwtrial] "); log_name(name); log_s(w ? ": reset (try again)\r\n" : ": reset in memory only\r\n");
    KldAuto::TryAgain(name);   // at once, not only after a restart
    return w;
}

bool SetEnabled(const char* name, bool on) {
    int idx = find_idx(name);
    if (idx < 0) return false;
    lock_mutex();
    g_watch_mask &= ~(1u << idx);
    g_seen_mask &= ~(1u << idx);
    bool was_marked = g_rec[idx].marked;
    g_rec[idx].enabled = on;
    if (on) {
        g_rec[idx].marked = false;
        g_rec[idx].status = STATUS_NONE;
        g_rec[idx].reason[0] = 0;
        if (was_marked) g_rec[idx].retry = true;
    } else {
        g_rec[idx].marked = false;
        g_rec[idx].retry = false;
    }
    bool w = g_store_ok ? write_slot_locked() : false;
    unlock_mutex();
    log_s("[hwtrial] "); log_name(name); log_s(on ? ": switched on\r\n" : ": switched off\r\n");
    return w;
}

bool GetState(const char* name, St* out) {
    int idx = find_idx(name);
    if (idx < 0 || !out) return false;
    memset(out, 0, sizeof(*out));
    lock_mutex();
    out->enabled = g_rec[idx].enabled;
    out->marked = g_rec[idx].marked;
    out->retry = g_rec[idx].retry;
    out->running = seq(g_baton, name);
    out->watching = (g_watch_mask & (1u << idx)) != 0;
    out->waiting = g_rec[idx].retry && g_retry_used && !out->running;
    out->ok = g_rec[idx].status == STATUS_OK;
    out->failed = g_rec[idx].status == STATUS_FAILED;
    out->flag_set = g_flag_set[idx];
    out->flag_on = g_flag_on[idx];
    out->guard_off = g_guard_off && !is_gpu(idx);
    out->safe_boot = g_safe || g_recovery || g_setup;
    out->store_ok = g_store_ok;
    scopy(out->reason, g_rec[idx].reason, 64);
    unlock_mutex();
    return true;
}

static char g_note[MAX_DRIVERS][64];

void NotStarted(const char* name, const char* why) {
    for (int i = 0; i < Count(); i++) {
        const char* a = NameAt(i); const char* b = name;
        while (*a && *a == *b) { a++; b++; }
        if (*a == *b) { scopy(g_note[i], why, sizeof(g_note[i])); return; }
    }
}

bool StateText(const char* name, char* buf, int cap) {
    St st;
    if (!buf || cap < 8 || !GetState(name, &st)) return false;
    int p = 0;
    auto add = [&](const char* s) { while (s && *s && p < cap - 1) buf[p++] = *s++; buf[p] = 0; };
    if (st.guard_off) add("On: guard off");
    else if (st.safe_boot) add("Not started: safe start or setup");
    else if (st.flag_set && !st.flag_on) add("Off: boot option kurono.hw is 0");
    else if (!st.enabled) add("Off");
    else if (st.running) add("Starting now");
    else if (st.watching) add("On: on trial until you have used the desktop a little");
    else if (st.marked) add("Left off: the last start did not finish");
    else if (st.waiting) add("On: tried on a later start");
    else if (st.failed) {
        add("Failed: ");
        int room = cap - 8 - p;
        if (room > 0) {
            const char* r = st.reason[0] ? st.reason : "no reason given";
            int n = 0;
            while (r[n] && n < room) { buf[p++] = r[n++]; }
            buf[p] = 0;
        }
    }
    if (p) return true;
    for (int i = 0; i < Count(); i++) {
        const char* a = NameAt(i); const char* b = name;
        while (*a && *a == *b) { a++; b++; }
        if (*a != *b || !g_note[i][0] || p) continue;
        add("Not started: "); add(g_note[i]);
        return true;
    }
    if (p) return true;
    if (st.ok) add("On: ran well");
    else if (!st.store_ok) add("On: no mark store");
    else add("On: starts at boot");
    return true;
}

void CleanShutdown(bool button) {
    lock_mutex();
    bool any = false, kept = false;
    char names[8 * 16];
    int nn = 0;
    names[0] = 0;
    for (int i = 0; i < MAX_DRIVERS; i++) {
        if ((g_started_mask & (1u << i)) && g_rec[i].marked) {
            // the power button is the only way out of a black screen: a graphics start that
            // had not finished keeps its mark and is left off next time
            if (button && is_gpu(i)) {
                log_s("[hwtrial] power button during the start of "); log_name(kDefs[i].name);
                log_s(": mark kept\r\n");
                kept = true;
                continue;
            }
            g_rec[i].marked = false;
            g_rec[i].retry = false;
            g_rec[i].status = STATUS_NONE;
            g_started_mask &= ~(1u << i);
            any = true;
            if (nn + 16 < (int)sizeof(names)) {
                scopy(names + nn * 16, kDefs[i].name, 16);
                nn++;
            }
        }
    }
    if (g_baton[0]) g_baton[0] = 0;
    if (any && g_store_ok) write_slot_locked();
    unlock_mutex();
    if (any) {
        log_s("[hwtrial] clean shutdown: cleared unfinished trial mark\r\n");
        for (int i = 0; i < nn; i++) {
            int idx = find_idx(names + i * 16);
            if (idx >= 0) { g_notified[idx] = true; }
        }
    } else if (!kept) {
        log_s("[hwtrial] clean shutdown: no unfinished trial\r\n");
    }
}

void BootEntry() {
    while (!__atomic_load_n(&g_ctx_ready, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(10);
    defaults();
    read_file();
    // snapshot the previous boot's marks before a driver can start and write a
    // fresh one; otherwise the desktop wakeup races MayStart and reports it.
    bool marked_at_boot[MAX_DRIVERS];
    for (int i = 0; i < MAX_DRIVERS; i++) marked_at_boot[i] = g_rec[i].marked;
    __atomic_store_n(&g_ready, true, __ATOMIC_RELEASE);
    log_s("[hwtrial] store "); log_s(g_store_ok ? "ok" : "off");
    log_s(" guard="); log_s(g_guard_off ? "off" : "on");
    log_s(" safe="); log_s((g_safe || g_recovery || g_setup) ? "1" : "0");
    log_s("\r\n");
    while (!__atomic_load_n(&g_desktop_up, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(50);
    int marked_now[MAX_DRIVERS];
    int n_marked_now = 0;
    lock_mutex();
    const bool normal = !(g_safe || g_recovery || g_setup);
    for (int i = 0; i < MAX_DRIVERS; i++) {
        if (marked_at_boot[i] && g_rec[i].marked && !g_notified[i]) {
            g_notified[i] = true;
            if (!normal || (g_guard_off && !is_gpu(i))) continue;
            log_s("[hwtrial] "); log_name(kDefs[i].name);
            log_s(": left off this boot, last start did not finish\r\n");
            if (n_marked_now < MAX_DRIVERS) marked_now[n_marked_now++] = i;
        }
    }
    unlock_mutex();
    post_left_off_many(marked_now, n_marked_now);

    if (g_test_mode >= 0) {
        const char* nm = g_test_name;
        log_s("[hwtrial-test] mode="); log_s(TestMode());
        log_s(" driver="); log_name(nm);
        log_s("\r\n");
        if (MayStart(nm)) {
            if (g_test_mode == 0) {
                Scheduler::SleepMs(400);
                Healthy(nm);
                log_s("[hwtrial-test] ok: Healthy called\r\n");
                for (int u = 0; u < g_test_uses; u++) NoteUse();
            } else if (g_test_mode == 1) {
                Scheduler::SleepMs(300);
                Failed(nm, "test failure");
                log_s("[hwtrial-test] fail: Failed called\r\n");
            } else if (g_test_mode == 2) {
                log_s("[hwtrial-test] hang: never calls Healthy, holding\r\n");
                park();
            } else if (g_test_mode == 3) {
                log_s("[hwtrial-test] panic: ud2 now\r\n");
                Scheduler::SleepMs(200);
                __asm__ __volatile__("ud2");
                park();
            } else if (g_test_mode == 4) {
                log_s("[hwtrial-test] reboot: hard reset now\r\n");
                Scheduler::SleepMs(200);
                HAL::Reboot();
                park();
            }
        } else {
            log_s("[hwtrial-test] driver not started this boot\r\n");
        }
    }
    for (;;) { settle_watched(); Scheduler::SleepMs(1000); }
}

// kurono.disklog.staletest=1: the mark file's position from before the format must be refused
// on the new volume
void StaleTest() {
    uint64_t now = 0, span = 0; uint32_t size = 0;
    const uint64_t old = g_lba;
    const bool had = g_store_ok && old;
    int rc = DiskLog::RootFileExtent(FILE83, &now, &span, &size);
    lock_mutex();
    memset(g_slotbuf, 0x5A, SLOT_BYTES);
    bool wrote = had && DiskLog::WriteRootExtent(old, g_slotbuf, SLOT_BYTES, g_vol);
    bool marked = had && write_slot_locked();
    unlock_mutex();
    log_s("[staletest] volume open="); SerialLogger::LogDec(DiskLog::LbaSize() && rc != 1 ? 1 : 0);
    log_s(" position kept from before="); SerialLogger::LogDec(had ? 1 : 0);
    log_s(" write accepted="); SerialLogger::LogDec(wrote || marked ? 1 : 0);
    log_s(rc != 1 && had && !wrote && !marked ? " PASS\r\n" : " FAIL\r\n");
}

}  // namespace HwTrial

// end of file.
