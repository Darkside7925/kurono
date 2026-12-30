// bluetooth start policy: run the btusb container when a controller is there.
// on by default through the shared hwtrial guard; kurono.bt=0 never starts it.
//
#include "kld_bt.h"
#include "kld_auto.h"
#include "kld_input.h"
#include "pmm.h"
#include "../drivers/disklog.h"
#include "../drivers/usb_bridge.h"
#include "../drivers/usb.h"
#include "../drivers/timer.h"
#include "../system/hw_trial.h"
#include "../ui/notification.h"
#include "../drivers/serial.h"
#include "../linux/uaccess.h"
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"

namespace KldBt {

static int g_flag = -1;   // -1 = no flag, on by default
static int g_test;
static int g_rounds = 20;        // kurono.bttest=1 pair, 2 connect unpaired, 3 policy, 4 off/on stress
static bool g_picked;
static bool g_power_sent; // the kernel asks the manager to power the adapter
static bool g_offon_started;
static int g_offon_left;

// state for Settings > Bluetooth
static BtDevInfo g_devs[16];
static uint8_t g_keep[16];   // known/paired/connected devices survive a new scan
static int g_ndev;
static bool g_ready, g_powered, g_scanning;
static char g_local[18];
static int g_prompt;
static char g_prompt_addr[18];
static unsigned g_prompt_value;
static char g_error[96];

static void NoteEvent(const char* line);

static constexpr int CMDS = 32, CMDLEN = 200;
static char g_cmd[CMDS][CMDLEN];
static unsigned g_head, g_tail;
static Spinlock g_lock;

// the bluetooth key store is a root file on the KURONO partition, never in
// kvfs/ext4. no partition: the keys live only in this boot's memory.
static const char g_keyfile[11] = { 'B','T','K','E','Y','S',' ',' ','D','A','T' };
static const int BTK_KEY_MAX = 16384;
static uint8_t g_key_mem[16384];
static int g_key_mem_len;
static Spinlock g_key_lock;

static bool starts(const char* s, const char* w)
{
    while (*w && *s == *w) { s++; w++; }
    return !*w;
}

void ContainerStopped()
{
    SpinLockGuard g(g_lock);
    g_head = g_tail = 0;   // stale commands do not reach the next container
    g_ready = false;
    g_powered = false;
    g_scanning = false;
    g_prompt = 0;
    g_prompt_addr[0] = 0;
    g_prompt_value = 0;
    g_local[0] = 0;
    g_power_sent = false;
    g_picked = false;
    for (int i = 0; i < g_ndev; i++) {
        g_devs[i].connected = false;
        g_devs[i].paired = false;
    }
    for (int i = 0; i < g_ndev; ) {
        if (g_keep[i]) { i++; continue; }
        for (int j = i; j < g_ndev - 1; j++) { g_devs[j] = g_devs[j + 1]; g_keep[j] = g_keep[j + 1]; }
        g_ndev--;
    }
}

void ContainerStarted()
{
    g_error[0] = 0;
}

void ContainerFailed(const char* why)
{
    int i = 0;
    if (why) while (why[i] && i < (int)sizeof(g_error) - 1) { g_error[i] = why[i]; i++; }
    g_error[i] = 0;
    g_ready = false;
    g_powered = false;
}

void Command(const char* line)
{
    SpinLockGuard g(g_lock);
    if (g_head - g_tail >= CMDS) return;
    char* d = g_cmd[g_head % CMDS];
    int i = 0;
    for (; line[i] && i < CMDLEN - 1; i++) d[i] = line[i];
    d[i] = 0;
    g_head++;
}

long TakeCommand(uint64_t buf_va, uint64_t cap)
{
    char line[CMDLEN];
    int n = 0;
    {
        SpinLockGuard g(g_lock);
        if (g_head == g_tail) return 0;
        const char* s = g_cmd[g_tail % CMDS];
        for (; s[n]; n++) line[n] = s[n];
        g_tail++;
    }
    if ((uint64_t)n > cap) return 0;
    if (UAccess::CopyToUser(buf_va, line, n)) return -14;
    return n;
}

// "verb ADDR ..." -> "out ADDR tail"
static void reply(const char* out, const char* ev, const char* tail)
{
    char c[64];
    int n = 0;
    while (*out) c[n++] = *out++;
    c[n++] = ' ';
    while (*ev && *ev != ' ') ev++;
    if (*ev) ev++;
    for (int i = 0; i < 17 && ev[i]; i++) c[n++] = ev[i];
    while (*tail && n < 62) c[n++] = *tail++;
    c[n] = 0;
    Command(c);
}

static void TestStep(const char* ev)
{
    if (starts(ev, "powered 1")) {
        if (g_test == 4 && g_offon_started) {
            if (g_offon_left > 0) g_offon_left--;
            if (g_offon_left > 0) {
                Command("power 0");
            } else {
                uint32_t gap = USB::PollGapMaxMs();
                SerialLogger::Log("[usbpoll] offon cycles=30 max_gap_ms=");
                SerialLogger::LogDec((int)gap);
                SerialLogger::Log(gap < 50 ? " PASS\r\n" : " FAIL\r\n");
            }
        } else if (g_test == 3) {
            Command("selftest");
        } else {
            Command("scan 1");
        }
    } else if (starts(ev, "powered 0")) {
        if (g_test == 4 && g_offon_started && g_offon_left > 0)
            Command("power 1");
    } else if (starts(ev, "connected ")) {
        if (g_test == 4 && !g_offon_started) {
            g_offon_started = true;
            g_offon_left = 30;
            USB::ResetPollGap();
            Command("power 0");
        }
    } else if (starts(ev, "found ") && !g_picked) {
        g_picked = true;
        Command("scan 0");
        if (g_test == 2) reply("connect", ev, "");
        else reply("pair", ev, "");
    }
    else if (starts(ev, "confirm ")) reply("confirm", ev, " 1");
    else if (starts(ev, "passkey-ask ")) reply("passkey", ev, " 000000");
    else if (starts(ev, "pin-ask ")) reply("pin", ev, " 0000");
    else if (starts(ev, "paired ")) reply("connect", ev, "");
}

static unsigned g_note_keys, g_note_moves;

void NoteInput(bool key)
{
    unsigned& n = key ? g_note_keys : g_note_moves;
    if (++n == 1 || n == 20)
        SerialLogger::Log(key ? "[bt] key reports in the input path\r\n" : "[bt] pointer reports in the input path\r\n");
}

uint32_t InputKeys() { return __atomic_load_n(&g_note_keys, __ATOMIC_ACQUIRE); }

bool AnyConnected()
{
    for (int i = 0; i < g_ndev; i++)
        if (g_devs[i].connected) return true;
    return false;
}

long Event(uint64_t buf_va, uint64_t len)
{
    char line[256];
    if (len >= sizeof(line)) len = sizeof(line) - 1;
    if (UAccess::CopyFromUser(line, buf_va, len)) return -14;
    line[len] = 0;
    for (char* p = line; *p; p++)
        if ((unsigned char)*p < 32) *p = '?';   // device names are untrusted
    SerialLogger::Log("[bt] ");
    SerialLogger::Log(line);
    SerialLogger::Log("\r\n");
    NoteEvent(line);
    // the adapter is powered by the kernel, test or not, unless the user's
    // Settings switch is off; a restart keeps that choice.
    if (starts(line, "ready ")) {
        g_error[0] = 0;
        if (!g_power_sent) {
            g_power_sent = true;
            HwTrial::St hs;
            bool on = HwTrial::GetState("bluetooth", &hs) ? hs.enabled : Enabled();
            Command(on ? "power 1" : "power 0");
        }
    } else if (starts(line, "powered 1")) {
        HwTrial::Healthy("bluetooth");
    }
    if (g_test) TestStep(line);
    return 0;
}

long KeyRead(uint64_t buf_va, uint64_t cap)
{
    if (!buf_va || cap == 0 || cap > (uint64_t)BTK_KEY_MAX) return -22;
    uint64_t sz = 0;
    int rc = DiskLog::StatRootFile(g_keyfile, &sz);
    if (rc == 1) {
        SpinLockGuard g(g_key_lock);
        if (g_key_mem_len <= 0) return -2;
        if ((uint64_t)g_key_mem_len > cap) return -34;
        if (UAccess::CopyToUser(buf_va, g_key_mem, (uint64_t)g_key_mem_len)) return -14;
        return g_key_mem_len;
    }
    if (rc == 2) return -2;
    if (rc != 0 || sz == 0 || sz > (uint64_t)BTK_KEY_MAX) return -5;
    if (sz > cap) return -34;
    uint8_t* b = (uint8_t*)PMM::AllocBytes(BTK_KEY_MAX);
    if (!b) return -12;
    rc = DiskLog::ReadRootFile(g_keyfile, b, BTK_KEY_MAX, nullptr);
    if (rc != 0) {
        PMM::FreeBytes(b, BTK_KEY_MAX);
        return rc == 2 ? -2 : -5;
    }
    if (UAccess::CopyToUser(buf_va, b, sz)) {
        PMM::FreeBytes(b, BTK_KEY_MAX);
        return -14;
    }
    PMM::FreeBytes(b, BTK_KEY_MAX);
    return (long)sz;
}

long KeyWrite(uint64_t buf_va, uint64_t len)
{
    if (!buf_va || len == 0 || len > (uint64_t)BTK_KEY_MAX) return -22;
    uint8_t* b = (uint8_t*)PMM::AllocBytes((size_t)len);
    if (!b) return -12;
    if (UAccess::CopyFromUser(b, buf_va, len)) {
        PMM::FreeBytes(b, (size_t)len);
        return -14;
    }
    int rc = DiskLog::WriteRootFileReplace(g_keyfile, b, (uint32_t)len);
    if (rc == 1) {
        SpinLockGuard g(g_key_lock);
        __builtin_memcpy(g_key_mem, b, (size_t)len);
        g_key_mem_len = (int)len;
        PMM::FreeBytes(b, (size_t)len);
        return (long)len;
    }
    PMM::FreeBytes(b, (size_t)len);
    if (rc != 0) return -5;
    SpinLockGuard g(g_key_lock);
    g_key_mem_len = 0;
    return (long)len;
}

static int bt_len(const char* s)
{
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void bt_copy(char* d, const char* s, int mx)
{
    if (!d || mx <= 0) return;
    int i = 0;
    if (s) for (; s[i] && i < mx - 1; i++) d[i] = s[i];
    d[i] = 0;
}

static const char* bt_tok(const char* s, char* out, int mx)
{
    int i = 0;
    if (out) {
        for (; *s && *s != ' ' && i < mx - 1; s++) out[i++] = *s;
        out[i] = 0;
    } else {
        while (*s && *s != ' ') s++;
    }
    while (*s == ' ') s++;
    return s;
}

static int bt_num(const char* s, const char** end)
{
    int neg = 0, v = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    if (end) *end = s;
    return neg ? -v : v;
}

static bool bt_same(const char* a, const char* b)
{
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return !*a && !*b;
}

static BtDevInfo* bt_dev(const char* addr, bool create)
{
    if (!addr || !addr[0]) return nullptr;
    for (int i = 0; i < g_ndev; i++)
        if (bt_same(g_devs[i].addr, addr)) return &g_devs[i];
    if (!create) return nullptr;
    int slot = g_ndev;
    if (slot >= 16) {
        for (int i = 0; i < g_ndev; i++)
            if (!g_keep[i] && !g_devs[i].paired && !g_devs[i].connected &&
                !(g_prompt && bt_same(g_devs[i].addr, g_prompt_addr))) { slot = i; break; }
        if (slot >= 16) return nullptr;
    } else {
        g_ndev++;
    }
    BtDevInfo* d = &g_devs[slot];
    __builtin_memset(d, 0, sizeof(*d));
    g_keep[slot] = 0;
    bt_copy(d->addr, addr, sizeof(d->addr));
    bt_copy(d->name, addr, sizeof(d->name));
    d->battery = -1;
    return d;
}

static bool bt_has(const char* s, const char* w)
{
    for (; s && *s; s++) {
        const char* a = s; const char* b = w;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return true;
    }
    return false;
}

static void bt_post(const char* title, const char* body, int icon)
{
    NotificationManager::Post(title, body, icon, 6000);
}

static void NoteEvent(const char* line)
{
    char addr[18], nm[48];
    const char* q;
    if (starts(line, "ready ")) {
        bt_tok(line + 6, addr, sizeof(addr));
        if (addr[0]) bt_copy(g_local, addr, sizeof(g_local));
        g_ready = true; g_scanning = false;
    } else if (starts(line, "powered ")) {
        g_powered = line[8] == '1';
    } else if (starts(line, "scanning ")) {
        g_scanning = line[9] == '1';
    } else if (starts(line, "found ")) {
        q = bt_tok(line + 6, addr, sizeof(addr));
        BtDevInfo* d = bt_dev(addr, true);
        if (!d) return;
        d->type = (unsigned char)bt_num(q, &q);
        while (*q == ' ') q++;
        d->rssi = (signed char)bt_num(q, &q);
        while (*q == ' ') q++;
        bt_copy(nm, q, sizeof(nm));
        int n = bt_len(nm);
        while (n > 0 && (nm[n - 1] == ' ' || nm[n - 1] == '\r' || nm[n - 1] == '\n')) nm[--n] = 0;
        if (nm[0]) bt_copy(d->name, nm, sizeof(d->name));
    } else if (starts(line, "known ")) {
        q = bt_tok(line + 6, addr, sizeof(addr));
        BtDevInfo* d = bt_dev(addr, true);
        if (!d) return;
        d->type = (unsigned char)bt_num(q, &q);
        while (*q == ' ') q++;
        bt_copy(nm, q, sizeof(nm));
        if (nm[0]) bt_copy(d->name, nm, sizeof(d->name));
        d->paired = true;
        for (int i = 0; i < g_ndev; i++) if (&g_devs[i] == d) g_keep[i] = 1;
    } else if (starts(line, "paired ")) {
        bt_tok(line + 7, addr, sizeof(addr));
        BtDevInfo* d = bt_dev(addr, true);
        if (d) {
            d->paired = true;
            for (int i = 0; i < g_ndev; i++) if (&g_devs[i] == d) g_keep[i] = 1;
            g_prompt = 0;
            char b[64] = "Paired with ";
            bt_copy(b + bt_len(b), d->name, 48);
            bt_post("Bluetooth", b, NotificationManager::ICON_SUCCESS);
        }
    } else if (starts(line, "connected ")) {
        bt_tok(line + 10, addr, sizeof(addr));
        BtDevInfo* d = bt_dev(addr, true);
        if (d) {
            d->connected = true; d->paired = true; g_prompt = 0;
            for (int i = 0; i < g_ndev; i++) if (&g_devs[i] == d) g_keep[i] = 1;
        }
    } else if (starts(line, "disconnected ")) {
        bt_tok(line + 13, addr, sizeof(addr));
        BtDevInfo* d = bt_dev(addr, false);
        if (d) d->connected = false;
        g_note_keys = g_note_moves = 0;
    } else if (starts(line, "battery ")) {
        q = bt_tok(line + 8, addr, sizeof(addr));
        BtDevInfo* d = bt_dev(addr, true);
        if (d) d->battery = bt_num(q, nullptr);
    } else if (starts(line, "forgotten ")) {
        bt_tok(line + 10, addr, sizeof(addr));
        for (int i = 0; i < g_ndev; i++)
            if (bt_same(g_devs[i].addr, addr)) {
                for (int j = i; j < g_ndev - 1; j++) { g_devs[j] = g_devs[j + 1]; g_keep[j] = g_keep[j + 1]; }
                g_ndev--;
                break;
            }
    } else if (starts(line, "confirm ")) {
        q = bt_tok(line + 8, addr, sizeof(addr));
        bt_copy(g_prompt_addr, addr, sizeof(g_prompt_addr));
        g_prompt_value = (unsigned)bt_num(q, nullptr);
        g_prompt = 1;
    } else if (starts(line, "passkey-ask ")) {
        bt_tok(line + 12, addr, sizeof(addr));
        bt_copy(g_prompt_addr, addr, sizeof(g_prompt_addr));
        g_prompt_value = 0;
        g_prompt = 2;
    } else if (starts(line, "pin-ask ")) {
        bt_tok(line + 8, addr, sizeof(addr));
        bt_copy(g_prompt_addr, addr, sizeof(g_prompt_addr));
        g_prompt = 3;
    } else if (starts(line, "passkey-show ")) {
        q = bt_tok(line + 13, addr, sizeof(addr));
        bt_copy(g_prompt_addr, addr, sizeof(g_prompt_addr));
        g_prompt_value = (unsigned)bt_num(q, nullptr);
        g_prompt = 4;
    } else if (starts(line, "failed ")) {
        if (bt_has(line, " pair ")) {
            g_prompt = 0;
            char b[96] = "Pairing failed";
            bt_post("Bluetooth", b, NotificationManager::ICON_WARNING);
        }
    }
}

void FeedForTest(const char* line) { NoteEvent(line); }

bool GetStatus(BtStatus* out)
{
    if (!out) return false;
    __builtin_memset(out, 0, sizeof(*out));
    HwTrial::St hs;
    out->enabled = HwTrial::GetState("bluetooth", &hs) ? (hs.enabled && !hs.marked) : Enabled();
    out->ready = g_ready;
    out->powered = g_powered;
    out->scanning = g_scanning;
    bt_copy(out->local, g_local, sizeof(out->local));
    out->dev_count = g_ndev;
    for (int i = 0; i < g_ndev; i++) out->devs[i] = g_devs[i];
    out->prompt = g_prompt;
    bt_copy(out->prompt_addr, g_prompt_addr, sizeof(out->prompt_addr));
    out->prompt_value = g_prompt_value;
    bt_copy(out->error, g_error, sizeof(out->error));
    return true;
}

void SetOn(bool on)
{
    HwTrial::SetEnabled("bluetooth", on);
    Command(on ? "power 1" : "power 0");
    if (on) g_powered = true; else g_powered = false;
}

void Power(bool on)
{
    Command(on ? "power 1" : "power 0");
    g_powered = on;
}

void Scan(bool on)
{
    if (on) {
        for (int i = 0; i < g_ndev; ) {
            if (g_keep[i] || g_devs[i].connected || g_devs[i].paired) { i++; continue; }
            for (int j = i; j < g_ndev - 1; j++) { g_devs[j] = g_devs[j + 1]; g_keep[j] = g_keep[j + 1]; }
            g_ndev--;
        }
    }
    Command(on ? "scan 1" : "scan 0");
    g_scanning = on;
}

static bool bt_addr_ok(const char* s)
{
    if (!s || bt_len(s) != 17) return false;
    for (int i = 0; i < 17; i++) {
        if (i % 3 == 2) { if (s[i] != ':') return false; }
        else {
            char c = s[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F'))) return false;
        }
    }
    return true;
}

static int bt_put(char* d, int cap, int n, const char* s)
{
    if (!d || cap <= 0) return 0;
    if (n < 0) n = 0;
    if (n > cap - 1) n = cap - 1;
    if (s) while (*s && n < cap - 1) d[n++] = *s++;
    d[n] = 0;
    return n;
}

void Pair(const char* addr)
{
    if (!bt_addr_ok(addr)) return;
    char c[64]; int n = 0;
    n = bt_put(c, sizeof(c), n, "pair ");
    n = bt_put(c, sizeof(c), n, addr);
    Command(c);
}

void Connect(const char* addr)
{
    if (!bt_addr_ok(addr)) return;
    char c[64]; int n = 0;
    n = bt_put(c, sizeof(c), n, "connect ");
    n = bt_put(c, sizeof(c), n, addr);
    Command(c);
}

void Forget(const char* addr)
{
    if (!bt_addr_ok(addr)) return;
    char c[64]; int n = 0;
    n = bt_put(c, sizeof(c), n, "forget ");
    n = bt_put(c, sizeof(c), n, addr);
    Command(c);
}

void Confirm(const char* addr, bool yes)
{
    if (!bt_addr_ok(addr)) return;
    char c[64]; int n = 0;
    n = bt_put(c, sizeof(c), n, "confirm ");
    n = bt_put(c, sizeof(c), n, addr);
    n = bt_put(c, sizeof(c), n, yes ? " 1" : " 0");
    g_prompt = 0;
    Command(c);
}

void Passkey(const char* addr, unsigned code)
{
    if (!bt_addr_ok(addr)) return;
    char c[80]; int n = 0;
    char num[16];
    int k = 0;
    unsigned v = code;
    char rev[16];
    do { rev[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 15);
    for (int i = 0; i < k; i++) num[i] = rev[k - 1 - i];
    num[k] = 0;
    n = bt_put(c, sizeof(c), n, "passkey ");
    n = bt_put(c, sizeof(c), n, addr);
    n = bt_put(c, sizeof(c), n, " ");
    n = bt_put(c, sizeof(c), n, num);
    g_prompt = 0;
    Command(c);
}

void Pin(const char* addr, const char* pin)
{
    if (!bt_addr_ok(addr)) return;
    const char* p = pin ? pin : "0000";
    for (int i = 0; p[i]; i++)
        if (i >= 16) return;
    char c[96]; int n = 0;
    n = bt_put(c, sizeof(c), n, "pin ");
    n = bt_put(c, sizeof(c), n, addr);
    n = bt_put(c, sizeof(c), n, " ");
    n = bt_put(c, sizeof(c), n, p);
    g_prompt = 0;
    Command(c);
}

void ParseFlags(const char* cmdline)
{
    if (!cmdline) return;
    const char* key = "kurono.bt=";
    for (const char* p = cmdline; *p; p++) {
        const char* k = key;
        const char* q = p;
        while (*k && *q == *k) { q++; k++; }
        if (!*k) g_flag = (*q != '0');
        k = "kurono.bttest=";
        q = p;
        while (*k && *q == *k) { q++; k++; }
        if (!*k) {
            if (q[0] == '2') g_test = 2;
            else if (q[0] == 'p' && q[1] == 'o') g_test = 3;
            else if (q[0] == 'o' && q[1] == 'f') g_test = 4;
            else if (q[0] == 'k' && q[1] == 'i' && q[2] == 'l') g_test = 5;
            else g_test = 1;
        }
        k = "kurono.bttest.rounds=";
        q = p;
        while (*k && *q == *k) { q++; k++; }
        if (!*k) {
            int v = 0;
            while (*q >= '0' && *q <= '9') { v = v * 10 + (*q - '0'); q++; }
            if (v >= 1 && v <= 100) g_rounds = v;
        }
    }
    KldAuto::SetBtKillTest(g_test == 5);
    UsbBridge::ParseFlags(cmdline);
}

bool Enabled() { return g_flag != 0; }

static bool bt_kill_wait(uint32_t launch, uint32_t keys, int timeout_ms, bool want_in)
{
    uint64_t end = Timer::GetRealMs64() + (uint64_t)timeout_ms;
    while (Timer::GetRealMs64() < end) {
        if (KldAuto::BtKillLaunchSeq() >= launch && AnyConnected() &&
            InputKeys() > keys && KldInput::LastKeyUsage() == 4 &&
            (!want_in || UsbBridge::TestInFlightIn(KldAuto::BtKillAs()) > 0))
            return true;
        Scheduler::SleepMs(10);
    }
    return false;
}

[[noreturn]] static void bt_kill_test_entry()
{
    uint64_t start_ms = Timer::GetRealMs64();
    uint32_t fail = 0, start_slots = 0, last_slots = 0;
    uint32_t keys = InputKeys();
    uint32_t la = KldAuto::BtKillLaunchSeq();
    SerialLogger::Log("[btkill] begin rounds="); SerialLogger::LogDec(g_rounds); SerialLogger::Log("\r\n");
    for (int round = 1; round <= g_rounds; round++) {
        if (round == 1 && !bt_kill_wait(la, keys, 30000, true)) {
            SerialLogger::Log("[btkill] round="); SerialLogger::LogDec(round);
            SerialLogger::Log(" WAIT_READY FAIL after ");
            SerialLogger::LogDec((int)(Timer::GetRealMs64() - start_ms));
            SerialLogger::Log(" ms\r\n");
            fail++;
            break;
        }
        uint64_t as = KldAuto::BtKillAs();
        uint32_t slots_before = UsbBridge::TestSlotsInUse(as);
        if (round == 1) start_slots = slots_before;
        keys = InputKeys();
        uint32_t launch_before = KldAuto::BtKillLaunchSeq();
        uint8_t pat = (uint8_t)(0xA0 + (uint8_t)round);
        if (!UsbBridge::TestArm(as, pat)) {
            SerialLogger::Log("[btkill] round="); SerialLogger::LogDec(round);
            SerialLogger::Log(" ARM FAIL\r\n");
            fail++;
            break;
        }
        if (!KldAuto::BtKillRequest()) {
            SerialLogger::Log("[btkill] round="); SerialLogger::LogDec(round);
            SerialLogger::Log(" KILL FAIL\r\n");
            UsbBridge::TestReleaseHeld();
            fail++;
            break;
        }
        uint64_t end = Timer::GetRealMs64() + 5000;
        while (!UsbBridge::TestCaptureReady() && Timer::GetRealMs64() < end)
            Scheduler::SleepMs(2);
        if (!UsbBridge::TestCaptureReady()) {
            SerialLogger::Log("[btkill] round="); SerialLogger::LogDec(round);
            SerialLogger::Log(" CAPTURE_TIMEOUT\r\n");
            UsbBridge::TestReleaseHeld();
            fail++;
            break;
        }
        Scheduler::SleepMs(200);
        UsbBridge::TestResult tr;
        UsbBridge::TestCheck(&tr);
        if (tr.bytes_changed != 0) fail++;
        uint32_t keybase = InputKeys();
        uint64_t tgo = Timer::GetRealMs64();
        UsbBridge::TestReleaseHeld();
        KldAuto::BtKillGo();
        bool got = bt_kill_wait(launch_before + 1, keybase, 30000, true);
        uint64_t restart_ms = (got ? Timer::GetRealMs64() : tgo) - tgo;
        if (!got) {
            fail++;
            SerialLogger::Log("[btkill] restart miss connected=");
            SerialLogger::LogDec(AnyConnected() ? 1 : 0);
            SerialLogger::Log(" inflight_in=");
            SerialLogger::LogDec((int)UsbBridge::TestInFlightIn(KldAuto::BtKillAs()));
            SerialLogger::Log(" keys=");
            SerialLogger::LogDec((int)InputKeys());
            SerialLogger::Log(" keybase=");
            SerialLogger::LogDec((int)keybase);
            SerialLogger::Log(" last=");
            SerialLogger::LogDec((int)KldInput::LastKeyUsage());
            SerialLogger::Log("\r\n");
            UsbBridge::TestDump(KldAuto::BtKillAs());
        }
        last_slots = UsbBridge::TestSlotsInUse(KldAuto::BtKillAs());
        la = KldAuto::BtKillLaunchSeq();
        keys = InputKeys();
        SerialLogger::Log("[btkill] round="); SerialLogger::LogDec(round);
        SerialLogger::Log(" endpoints_stopped="); SerialLogger::LogDec((int)tr.endpoints_stopped);
        SerialLogger::Log(" slots_returned="); SerialLogger::LogDec((int)tr.slots_returned);
        SerialLogger::Log(" bytes_changed="); SerialLogger::LogDec((int)tr.bytes_changed);
        SerialLogger::Log(" slots_in_use="); SerialLogger::LogDec((int)last_slots);
        SerialLogger::Log(" restart_ms="); SerialLogger::LogDec((int)restart_ms);
        SerialLogger::Log(tr.bytes_changed == 0 && got ? " PASS\r\n" : " FAIL\r\n");
    }
    if (last_slots != start_slots) fail++;
    SerialLogger::Log("[btkill] slots_start="); SerialLogger::LogDec((int)start_slots);
    SerialLogger::Log(" slots_end="); SerialLogger::LogDec((int)last_slots);
    SerialLogger::Log(" fail="); SerialLogger::LogDec((int)fail);
    SerialLogger::Log(fail ? " FAIL\r\n" : " PASS\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

void RunnerEntry()
{
    // wait for an adapter before touching the guard, so a machine without one
    // never leaves a mark.
    Scheduler::SleepMs(9000);
    bool waiting = false;
    while (!UsbBridge::HaveCandidate()) {
        if (!waiting) {
            waiting = true;
            SerialLogger::Log("[bt] enabled, no controller yet\r\n");
        }
        Scheduler::SleepMs(3000);
    }
    if (!HwTrial::MayStart("bluetooth")) return;
    if (KldAuto::StartFamily("btusb")) {
        SerialLogger::Log("[bt] controller found, starting the btusb container\r\n");
        if (g_test == 5)
            Scheduler::SpawnKernelProcess("btkill", bt_kill_test_entry, PRIO_NORMAL, 64, 64 * 1024);
    } else {
        SerialLogger::Log("[bt] controller found but no btusb image (KLDBT.ELF)\r\n");
        HwTrial::Failed("bluetooth", "no btusb image on the KURONO partition");
        return;
    }
    for (;;) Scheduler::SleepMs(60000);
}

// device list checks for kurono.devself=1: scanned devices are evicted when
// the table is full and a new scan/stop drops the unkept ones.
bool SelfTest() {
    g_ndev = 0;
    __builtin_memset(g_keep, 0, sizeof(g_keep));
    bool ok = true;
    for (int i = 0; i < 16; i++) {
        char line[96];
        int n = 0;
        const char* pfx = "found AA:00:00:00:00:";
        for (const char* p = pfx; *p; p++) line[n++] = *p;
        line[n++] = (char)('0' + (i >> 4));
        line[n++] = (char)('0' + (i & 15));
        const char* tail = " 1 -50 Dev";
        for (const char* p = tail; *p; p++) line[n++] = *p;
        line[n++] = (char)('0' + (i / 10));
        line[n++] = (char)('0' + (i % 10));
        line[n] = 0;
        NoteEvent(line);
    }
    bool full = (g_ndev == 16);
    NoteEvent("found 00:11:22:33:44:55 1 -60 NewDevice");
    bool evicted = (g_ndev == 16) && bt_dev("00:11:22:33:44:55", false) != nullptr;
    NoteEvent("known AA:00:00:00:00:00 1 Paired");
    Scan(true);
    bool kept = (g_ndev == 1) && bt_dev("AA:00:00:00:00:00", false) != nullptr &&
                bt_dev("00:11:22:33:44:55", false) == nullptr;
    NoteEvent("found 00:22:33:44:55:66 1 -70 Temp");
    ContainerStopped();
    bool stopped = (g_ndev == 1) && bt_dev("AA:00:00:00:00:00", false) != nullptr &&
                   bt_dev("00:22:33:44:55:66", false) == nullptr;
    ok = full && evicted && kept && stopped;
    SerialLogger::Log("[devself] bt device list evicts scanned devices: ");
    SerialLogger::Log(ok ? "ok\r\n" : "FAIL\r\n");
    g_ndev = 0;
    __builtin_memset(g_keep, 0, sizeof(g_keep));
    return ok;
}

}  // namespace KldBt
