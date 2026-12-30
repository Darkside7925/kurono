// setup_state.cpp: see setup_state.h.
#include "setup_state.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "user_mgmt.h"
#include "../proc/scheduler.h"
#include "ui_config.h"

extern "C" void* memset(void* dst, int v, size_t n);
extern "C" void* memcpy(void* dst, const void* src, size_t n);

namespace {

const char NAME83[] = "SETUP   CFG";

int sl(const char* s) { int n = 0; if (s) while (s[n]) n++; return n; }
bool seq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
int put(char* out, int p, int cap, const char* s) {
    while (s && *s && p < cap - 1) out[p++] = *s++;
    out[p] = 0;
    return p;
}
// only plain name characters go into the file
int put_safe(char* out, int p, int cap, const char* s, int maxn) {
    for (int i = 0; s && s[i] && i < maxn && p < cap - 1; i++) {
        char c = s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') out[p++] = c;
    }
    out[p] = 0;
    return p;
}

bool g_fw = false;

}  // namespace

namespace SetupState {

int FormatPending(bool fw, char* out, int cap) {
    if (!out || cap < 128) return -1;
    int p = put(out, 0, cap, HEADER);
    p = put(out, p, cap, " (system/setup_state.cpp)\nv=1\nstate=pending\nfw=");
    p = put(out, p, cap, fw ? "1" : "0");
    p = put(out, p, cap, "\n");
    return p < cap - 1 ? p : -1;
}

int AtBoot() {
    g_fw = false;
    if (!DiskLog::Ready()) return NONE;
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(NAME83, &sz) != 0 || sz == 0) return NONE;
    static char buf[FILE_BYTES + 1];
    memset(buf, 0, sizeof(buf));
    int64_t got = DiskLog::ReadRootFileAt(NAME83, 0, buf, sz > (uint64_t)FILE_BYTES ? (uint64_t)FILE_BYTES : sz);
    if (got <= 0) { SerialLogger::Log("[setupstate] SETUP.CFG could not be read\r\n"); return NONE; }
    int hl = sl(HEADER);
    for (int i = 0; i < hl; i++) if (buf[i] != HEADER[i]) { SerialLogger::Log("[setupstate] SETUP.CFG is not ours, ignored\r\n"); return NONE; }
    int st = NONE, v = 0;
    // key=value lines up to the zero padding
    for (int i = 0; i < (int)got && buf[i];) {
        char* line = buf + i;
        while (i < (int)got && buf[i] && buf[i] != '\n') i++;
        if (i < (int)got && buf[i] == '\n') buf[i++] = 0;
        int ln = sl(line);
        while (ln > 0 && (line[ln - 1] == '\r' || line[ln - 1] == ' ')) line[--ln] = 0;   // a file saved elsewhere
        if (line[0] == '#') continue;
        if (seq(line, "v=1")) v = 1;
        else if (seq(line, "state=pending")) st = PENDING;
        else if (seq(line, "state=done")) st = DONE;
        else if (seq(line, "fw=1")) g_fw = true;
    }
    if (v != 1) { SerialLogger::Log("[setupstate] SETUP.CFG: unknown version, ignored\r\n"); return NONE; }
    // the first-boot setup runs with nobody signed in, so it is only for a
    // machine with no account yet. "pending" on one that has accounts (a
    // power cut after the save, or the file edited from another system) is
    // treated as set up, and the file says so from now on
    if (st == PENDING) {
        UserManager::Init();
        if (UserManager::GetUserCount() > 0) {
            SerialLogger::Log("[setupstate] pending, but accounts exist: treated as set up\r\n");
            const User& u = UserManager::users[0];
            MarkDone(u.username, UIConfig::Str("system.hostname", ""));
            return DONE;
        }
    }
    SerialLogger::Log(st == PENDING ? "[setupstate] first boot: the setup continues\r\n"
                      : st == DONE ? "[setupstate] set up: the sign-in screen\r\n" : "[setupstate] SETUP.CFG: no state\r\n");
    return st;
}

bool WantsFirmware() { return g_fw; }

bool MarkDone(const char* user, const char* pc) {
    if (!DiskLog::Ready()) return false;
    uint64_t lba = 0, span = 0; uint32_t size = 0;
    uint32_t lb = DiskLog::LbaSize();
    const uint32_t gen = DiskLog::VolumeGen();
    // the whole 4 KiB, inside the file's own size: a shorter entry would hide
    // the new state past its end
    if (!lb || FILE_BYTES % lb || DiskLog::RootFileExtent(NAME83, &lba, &span, &size) != 0 || span < (uint64_t)FILE_BYTES ||
        size < (uint32_t)FILE_BYTES)
        return false;
    static char rec[FILE_BYTES];
    memset(rec, 0, sizeof(rec));
    int p = put(rec, 0, sizeof(rec), HEADER);
    p = put(rec, p, sizeof(rec), " (system/setup_state.cpp)\nv=1\nstate=done\nuser=");
    p = put_safe(rec, p, sizeof(rec), user, 31);
    p = put(rec, p, sizeof(rec), "\npc=");
    p = put_safe(rec, p, sizeof(rec), pc, 63);
    p = put(rec, p, sizeof(rec), "\n");
    bool ok = false;
    for (int t = 0; t < 40 && !ok; t++) {
        ok = DiskLog::WriteRootExtent(lba, rec, (uint32_t)FILE_BYTES, gen);
        if (!ok) {
            if (Scheduler::IsPreemptiveKernelSchedulerActive()) Scheduler::SleepMs(20);
            else for (volatile int d = 0; d < 200000; d++) __asm__ __volatile__("pause");
        }
    }
    SerialLogger::Log(ok ? "[setupstate] SETUP.CFG: done\r\n" : "[setupstate] SETUP.CFG could not be marked done\r\n");
    return ok;
}

}  // namespace SetupState

// end of file.
