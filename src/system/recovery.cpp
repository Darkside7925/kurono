// the Kurono Recovery boot mode. see recovery.h.
#include "../kernel/pci.h"         // locked pci config pair
#include "recovery.h"
#include "bootcfg.h"
#include "../kernel/kscreen.h"
#include "../kernel/kcrash.h"
#include "../kernel/panic.h"
#include "../drivers/keyboard.h"
#include "../drivers/serial.h"
#include "../drivers/disklog.h"
#include "../fs/datafs.h"   // flush the data store (DataFs::SyncAll) before a restart
#include "../drivers/blockdev.h"
#include "../drivers/timer.h"
#include "../drivers/usb.h"
#include "../kernel/time.h"
#include "../proc/scheduler.h"
#include "../hal/hal.h"
#include "../shell/shell.h"
#include "../fs/kvfs.h"
#include "../kernel/pmm.h"
#include "kos.h"
#include "installer.h"
#include "installer_disk.h"   // RemoveSharedBoot: the shared ESP's boot files
#include "recovery_ui.h"
#include "fault_screen.h"
#include "kbackup.h"   // restore from a backup

namespace Recovery {
namespace {

KScreen::Fb g_fb;
int g_reason = 0;

void sapp(char* d, int cap, const char* s) {
    int n = 0; while (d[n]) n++;
    while (s && *s && n < cap - 1) d[n++] = *s++;
    d[n] = 0;
}
void sdec(char* d, int cap, uint64_t v) {
    char t[24]; int n = 0;
    if (!v) t[n++] = '0';
    while (v && n < 23) { t[n++] = (char)('0' + v % 10); v /= 10; }
    char r[24]; int k = 0;
    while (n) r[k++] = t[--n];
    r[k] = 0;
    sapp(d, cap, r);
}
void shex(char* d, int cap, uint32_t v, int digits) {
    static const char* h = "0123456789abcdef";
    char t[9]; int i = 0;
    for (int k = digits - 1; k >= 0; k--) t[i++] = h[(v >> (k * 4)) & 0xF];
    t[i] = 0;
    sapp(d, cap, t);
}


// input: the cli loop's way (no desktop runs in this mode)
enum Key { K_NONE, K_UP, K_DOWN, K_ENTER, K_BACK, K_CHAR, K_PGUP, K_PGDN, K_HOME, K_END };
int g_char = 0;

void pump() {
    uint32_t el = Timer::ElapsedSinceLast();
    if (el) TimeManager::AdvanceByMs(el);
    Scheduler::Tick();
    Keyboard::Poll();
    USB::PollHID();   // usb keyboards: no input process runs in this mode
}

// key edges straight from the driver callback (no desktop drains the input
// manager's ring in this mode, and a quick press can fall between two polls
// of the key state).
volatile uint32_t g_kh = 0, g_kt = 0;
uint8_t g_kring[32];
void key_cb(::Key k, char c, bool pressed) {
    (void)c;
    if (!pressed) return;
    uint8_t v = k == KEY_UP ? 1 : k == KEY_DOWN ? 2 : k == KEY_ESC ? 3 :
                k == KEY_PAGEUP ? 4 : k == KEY_PAGEDOWN ? 5 : k == KEY_HOME ? 6 : k == KEY_END ? 7 : 0;
    if (!v) return;
    uint32_t h = g_kh;
    if (h - g_kt >= 32) return;
    g_kring[h % 32] = v;
    __atomic_store_n(&g_kh, h + 1, __ATOMIC_RELEASE);
}

// drop keys typed before a page opened, so one Esc is not seen twice (once
// from the ring and once as a character).
void flush_keys() {
    Keyboard::FlushBuffers();
    g_kt = __atomic_load_n(&g_kh, __ATOMIC_ACQUIRE);
}

Key next_key() {
    for (;;) {
        pump();
        if (g_kt != __atomic_load_n(&g_kh, __ATOMIC_ACQUIRE)) {
            uint8_t v = g_kring[g_kt % 32];
            g_kt++;
            if (v == 1) return K_UP;
            if (v == 2) return K_DOWN;
            if (v == 3) return K_BACK;
            if (v == 4) return K_PGUP;
            if (v == 5) return K_PGDN;
            if (v == 6) return K_HOME;
            if (v == 7) return K_END;
        }
        if (Keyboard::HasChar()) {
            char c = Keyboard::GetChar();
            if (c == '\n' || c == '\r' || c == ' ') return K_ENTER;
            if (c == 27 || c == 8) return K_BACK;
            if (c == 'k' || c == 'w') return K_UP;
            if (c == 'j' || c == 's') return K_DOWN;
            g_char = (unsigned char)c;
            return K_CHAR;
        }
        for (volatile int i = 0; i < 20000; i++) __asm__ __volatile__("pause");
    }
}

bool g_input_ready = false;
void setup_input() {
    if (g_input_ready) return;
    g_input_ready = true;
    Keyboard::FlushBuffers();
    Keyboard::SetCallback(key_cb);
}

// the first page drawn is the home page (or a page asked for on the command
// line): the loader's "recovery in progress" mark is cleared then.
bool g_reach_pending = true;
void after_draw() {
    if (!g_reach_pending) return;
    g_reach_pending = false;
    BootCfg::RecoveryReached();
    SerialLogger::Log("[recovery] home screen reached\r\n");
}

// a menu page. returns the chosen row, or -1 for back. rows are numbered 1..9
// (and 0 for a tenth), a digit picks one.
int menu(const char* crumb, const char* para, const RUi::Item* items, int n, int start = 0,
         const char* hint = "Up and Down to move, Enter to choose, a digit to jump, Esc to go back") {
    int sel = start < n ? start : 0, top = 0;
    flush_keys();
    for (;;) {
        RUi::Begin(crumb);
        RUi::Para(para);
        RUi::List(items, n, sel, &top);
        RUi::Hint(hint);
        after_draw();
        Key k = next_key();
        if (k == K_UP) sel = (sel + n - 1) % n;
        else if (k == K_DOWN) sel = (sel + 1) % n;
        else if (k == K_ENTER) return sel;
        else if (k == K_BACK) return -1;
        else if (k == K_CHAR && n <= 10) {
            int d = g_char == '0' ? 9 : g_char - '1';
            if (d >= 0 && d < n) return d;
        }
    }
}

void message(const char* crumb, const char* text) {
    RUi::Item ok[1] = { { "OK", nullptr } };
    menu(crumb, text, ok, 1);
}

// true only when the person picks the second row.
bool confirm(const char* crumb, const char* text, const char* yes) {
    RUi::Item it[2] = { { "Cancel", "Change nothing" }, { yes, nullptr } };
    return menu(crumb, text, it, 2, 0, "Enter to choose, Esc to cancel") == 1;
}

// a one line editor. Enter returns true, Esc false.
bool ask_text(const char* crumb, const char* para, char* buf, int cap) {
    int len = 0; while (buf[len]) len++;
    flush_keys();
    for (;;) {
        RUi::Begin(crumb);
        RUi::Para(para);
        RUi::Input(buf);
        RUi::Hint("Type, Enter to accept, Esc to cancel");
        after_draw();
        bool got = false;
        while (!got) {
            pump();
            if (g_kt != __atomic_load_n(&g_kh, __ATOMIC_ACQUIRE)) {
                uint8_t v = g_kring[g_kt % 32];
                g_kt++;
                if (v == 3) return false;
            }
            while (Keyboard::HasChar()) {
                char c = Keyboard::GetChar();
                got = true;
                if (c == 27) return false;
                if (c == '\n' || c == '\r') return true;
                if (c == 8 || c == 127) { if (len) buf[--len] = 0; continue; }
                if ((unsigned char)c >= 32 && (unsigned char)c < 127 && len < cap - 1) { buf[len++] = c; buf[len] = 0; }
            }
            if (!got) for (volatile int i = 0; i < 20000; i++) __asm__ __volatile__("pause");
        }
    }
}

// a scrollable text page: lines are wrapped to the pane. a line may start
// with one of the RUi::Tag bytes to colour it.
const int MAXL = 1600;
RUi::Line g_ln[MAXL];
int split_doc(const char* t, int cols) {
    int n = 0, i = 0;
    while (t[i] && n < MAXL) {
        uint8_t tag = 0;
        if ((unsigned char)t[i] >= 1 && (unsigned char)t[i] <= 5) tag = (uint8_t)t[i++];
        int len = 0;
        while (t[i + len] && t[i + len] != '\n') len++;
        if (len == 0) { g_ln[n++] = { t + i, 0, tag }; }
        int p = 0;
        while (p < len && n < MAXL) {
            int take = len - p;
            if (take > cols) {
                int ls = -1;
                for (int k = 0; k < cols; k++) if (t[i + p + k] == ' ') ls = k;
                take = ls > cols / 3 ? ls : cols;
            }
            g_ln[n++] = { t + i + p, take, tag };
            p += take;
            while (p < len && t[i + p] == ' ' && take != cols) p++;
        }
        i += len;
        if (t[i] == '\n') i++;
    }
    return n;
}

// returns true when Enter ended it, false for Esc.
bool view_doc(const char* crumb, const char* para, const char* doc,
              const char* hint = "Up, Down, PgUp, PgDn to scroll, Esc to go back") {
    int n = split_doc(doc, RUi::Cols()), top = 0;
    flush_keys();
    for (;;) {
        RUi::Begin(crumb);
        RUi::Para(para);
        RUi::Pane(g_ln, n, top);
        RUi::Hint(hint);
        after_draw();
        int v = RUi::Visible();
        int mx = n > v ? n - v : 0;
        Key k = next_key();
        if (k == K_UP) top--;
        else if (k == K_DOWN) top++;
        else if (k == K_PGUP) top -= v - 1;
        else if (k == K_PGDN) top += v - 1;
        else if (k == K_HOME) top = 0;
        else if (k == K_END) top = mx;
        else if (k == K_ENTER) return true;
        else if (k == K_BACK) return false;
        if (top < 0) top = 0;
        if (top > mx) top = mx;
    }
}

[[noreturn]] void reboot() {
    DataFs::SyncAll();
    DiskLog::Flush();
    SerialLogger::Log("[recovery] restarting\r\n");
    HAL::Reboot();
    for (;;) __asm__ __volatile__("hlt");
}

// small text helpers
bool seq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
bool starts(const char* a, const char* b, int n) { for (int i = 0; i < n; i++) if (a[i] != b[i]) return false; return true; }
char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
bool has_ci(const char* hay, const char* needle) {
    for (; *hay; hay++) {
        int k = 0;
        while (needle[k] && hay[k] && lc(hay[k]) == lc(needle[k])) k++;
        if (!needle[k]) return true;
    }
    return false;
}
// "key value" line of a KPANIC.LOG record, value copied to out.
bool rec_field(const char* rec, const char* key, char* out, int cap) {
    out[0] = 0;
    int kl = 0; while (key[kl]) kl++;
    for (const char* p = rec; *p; ) {
        if (p[0] && starts(p, key, kl) && p[kl] == ' ') {
            const char* v = p + kl + 1;
            int n = 0;
            while (v[n] && v[n] != '\n' && n < cap - 1) { out[n] = v[n]; n++; }
            out[n] = 0;
            return true;
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    return false;
}
// is a kernel command line word with this prefix present (Kos keeps the cmdline).
bool cmd_word(const char* prefix, char* val, int cap) {
    const char* c = Kos::Cmdline();
    if (val) val[0] = 0;
    if (!c) return false;
    int pl = 0; while (prefix[pl]) pl++;
    for (const char* p = c; *p; ) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char* w = p;
        while (*p && *p != ' ') p++;
        if ((int)(p - w) >= pl && starts(w, prefix, pl)) {
            if (val) { int n = 0; for (const char* q = w + pl; q < p && n < cap - 1; q++) val[n++] = *q; val[n] = 0; }
            return true;
        }
    }
    return false;
}
// a one-time start flag needs the EFI loader; grub boots cannot apply it.
bool from_loader() { return cmd_word("kurono.boot.slot=", nullptr, 0); }
void add_line(char* d, int cap, uint8_t tag, const char* s) {
    char t[2] = { (char)tag, 0 };
    if (tag) sapp(d, cap, t);
    sapp(d, cap, s);
    sapp(d, cap, "\n");
}
// "Start Kurono normally" leaves no failure count behind that would send the
// next start straight back into Recovery.
void clear_streaks() {
    BootCfg::Update([](BootCfg::State& st, void*) {
        st.fail_streak = 0;
        st.panic_streak = 0;
        st.flags &= ~(BootCfg::F_RECOVERY_ONCE | BootCfg::F_IN_RECOVERY);
    }, nullptr);
}

// terminal: the kernel shell (plus the embedded rescue toolbox through
// its `recovery` command) on a plain console. "exit" returns.
const int TL = 150, TW = 132;
char g_lines[TL][TW];
const char* g_lp[TL];
int g_nl = 0;
void push(const char* s, int n) {
    if (g_nl == TL) {
        for (int i = 1; i < TL; i++) for (int k = 0; k < TW; k++) g_lines[i - 1][k] = g_lines[i][k];
        g_nl--;
    }
    int k = 0;
    for (; k < n && k < TW - 1; k++) g_lines[g_nl][k] = s[k] == '\t' ? ' ' : s[k];
    g_lines[g_nl][k] = 0;
    g_nl++;
}
void terminal() {
    g_nl = 0;
    const char* intro = "Kurono Recovery terminal. Rescue tools: type recovery. Type exit to go back.";
    push(intro, 80);
    char in[160]; int il = 0; in[0] = 0;
    static char out[16384];
    for (;;) {
        for (int i = 0; i < g_nl; i++) g_lp[i] = g_lines[i];
        KScreen::DrawConsole(g_fb, KScreen::TONE_BLUE, g_lp, g_nl, in);
        bool got = false;
        while (!got) {
            pump();
            while (Keyboard::HasChar()) {
                char c = Keyboard::GetChar();
                got = true;
                if (c == 8 || c == 127) { if (il) in[--il] = 0; continue; }
                if (c == '\n' || c == '\r') {
                    char echo[170]; echo[0] = 0;
                    sapp(echo, sizeof(echo), "> "); sapp(echo, sizeof(echo), in);
                    push(echo, 170);
                    if (in[0] == 'e' && in[1] == 'x' && in[2] == 'i' && in[3] == 't' && !in[4]) return;
                    if (il) {
                        out[0] = 0;
                        KuronoShell::Execute(in, out, sizeof(out));
                        int i = 0;
                        while (out[i]) {
                            int j = i;
                            while (out[j] && out[j] != '\n') j++;
                            push(out + i, j - i);
                            i = out[j] ? j + 1 : j;
                        }
                    }
                    il = 0; in[0] = 0;
                    continue;
                }
                if ((unsigned char)c >= 32 && (unsigned char)c < 127 && il < 158) { in[il++] = c; in[il] = 0; }
            }
            if (!got) for (volatile int i = 0; i < 20000; i++) __asm__ __volatile__("pause");
        }
    }
}

// what went wrong last
bool g_have_rec = false;
KCrash::Record g_rec;
char g_issue[160];
char g_issue_code[16];

void describe_issue() {
    g_issue[0] = 0; g_issue_code[0] = 0;
    g_have_rec = KCrash::LastRecord(&g_rec);
    uint32_t panic_stop = KernelPanic::LastRecoveredStopCode();
    if (panic_stop != 0xFFFFFFFFu) {
        KScreen::PanicStopCode(panic_stop, g_issue_code);
        sapp(g_issue, sizeof(g_issue), "The kernel stopped with ");
        sapp(g_issue, sizeof(g_issue), g_issue_code);
        sapp(g_issue, sizeof(g_issue), " and restarted.");
        return;
    }
    if (g_have_rec) {
        char fam[17];
        for (int i = 0; i < 16; i++) fam[i] = g_rec.family[i];
        fam[16] = 0;
        sapp(g_issue, sizeof(g_issue), "The ");
        sapp(g_issue, sizeof(g_issue), fam);
        sapp(g_issue, sizeof(g_issue), g_rec.signal == 9 ? " driver stopped responding" : " driver crashed");
        sapp(g_issue, sizeof(g_issue), g_rec.result == KCrash::RES_GAVE_UP ? " and could not be restarted." : ".");
        KScreen::FormatStopCode(g_issue_code, "DRV", g_rec.signal == 9 ? 0x0200 : 0x0100);
        return;
    }
    if (g_reason == 2) sapp(g_issue, sizeof(g_issue), "Kurono did not reach the desktop twice in a row.");
}

void page_safe();
void page_drivers();
void page_export();
void page_restore();
void page_uninstall();
void page_checkdata();
void page_gptrepair();
void terminal();

// this runs read-only checks through the shell's recovery tools. fsck.fat -n on
// KURONO reports a dirty bit and stale free count while in use, and true means only those.
bool fat_in_use_only(const char* out) {
    static const char* bad[] = { "rphan", "lost", "differ", "nvalid", "Bad ", "bad ", "corrupt", "Unable", "unable",
                                 "loop", "crosslink", "Cluster chain", "start cluster", "Duplicate", "duplicate", nullptr };
    bool dirty = false;
    for (const char* q = out; *q; q++) {
        if ((q[0] == 'd' || q[0] == 'D') && q[1] == 'i' && q[2] == 'r' && q[3] == 't' && q[4] == 'y') dirty = true;
        for (int k = 0; bad[k]; k++) {
            int j = 0;
            while (bad[k][j] && q[j] == bad[k][j]) j++;
            if (!bad[k][j]) return false;
        }
    }
    return dirty;
}

int run_tool(const char* cmd, char* out, int cap) {
    out[0] = 0;
    char path[48] = "/system/bin/";
    int pl = 12;
    for (int i = 0; cmd[i] && cmd[i] != ' ' && pl < 46; i++) path[pl++] = cmd[i];
    path[pl] = 0;
    if (!KVFS::Exists(path)) return -2;
    SerialLogger::Log("[recovery] run: "); SerialLogger::Log(cmd); SerialLogger::Log("\r\n");
    KuronoShell::Execute(cmd, out, cap);
    int rc = -1;
    for (int i = 0; out[i]; i++)
        if (out[i] == 'e' && starts(out + i, "exited ", 7)) {
            int v = 0, k = i + 7;
            while (out[k] >= '0' && out[k] <= '9') v = v * 10 + (out[k++] - '0');
            rc = v;
        }
    return rc;
}

void ensure_parts() {
    static bool tried = false;
    if (tried || Installer::GetPartitionCount() > 0) return;
    tried = true;
    Installer::Init();
}

// the tool and options for a partition by its filesystem.
void part_cmd(const InstallerPartitionInfo* p, bool repair, char* cmd, int cap) {
    cmd[0] = 0;
    const char* tool = p->fs_type == INST_FS_FAT32 ? (repair ? "fsck.fat -a " : "fsck.fat -n ")
                     : p->fs_type == INST_FS_EXT4 ? (repair ? "e2fsck -p " : "e2fsck -n ")
                     : (repair ? "ntfsfix " : "ntfsfix -n ");
    sapp(cmd, cap, tool);
    sapp(cmd, cap, "/dev/");
    sapp(cmd, cap, p->name);
}

// 1. startup repair
char g_live[4096];
bool g_in_fault = false;    // startup repair runs behind the fault screen: its lamps instead of a page
int  g_fault_steps = 0;
void live_step(uint8_t tag, const char* msg) {
    add_line(g_live, sizeof(g_live), tag, msg);
    SerialLogger::Log("[startrep] "); SerialLogger::Log(msg); SerialLogger::Log("\r\n");
    if (g_in_fault) { int s = ++g_fault_steps; FaultScreen::Step((uint32_t)(s > 9 ? 9 : s) * 4096 / 10); return; }
    int n = split_doc(g_live, RUi::Cols());
    RUi::Begin("Startup Repair");
    RUi::Para("Checking Kurono. This takes a moment.");
    RUi::Pane(g_ln, n, 0);
    int v = RUi::Visible();
    if (n > v) { RUi::Begin("Startup Repair"); RUi::Para("Checking Kurono. This takes a moment."); RUi::Pane(g_ln, n, n - v); }
    after_draw();
}

struct AreaFlag { const char* word; const char* flags; };
const AreaFlag kAreas[] = {
    { "futex", "kurono.kls.poll=global" }, { "epoll", "kurono.kls.poll=global" }, { "poll", "kurono.kls.poll=global" },
    { "ext4", "kurono.kls.ext4=global kurono.kls.ext4rd=global kurono.kls.ext4meta=global" },
    { "mmap", "kurono.kls.mmap=global kurono.kls.fault=global" }, { "vma", "kurono.kls.mmap=global" },
    { "fork", "kurono.kls.fork=global" }, { "clone", "kurono.kls.fork=global" }, { "exec", "kurono.kls.exec=global" },
    { "signal", "kurono.kls.sig=global kurono.kls.sigact=global" }, { "pty", "kurono.kls.pty=global" },
    { "vmhost", "kurono.kls.vmhost=global" }, { "vfs", "kurono.kls.fs=global kurono.kls.fs2=global" },
    { "proctab", "kurono.kls.proctab=global" }, { "kill", "kurono.kls.kill=global" },
    { "kls", "kurono.kls=global" }, { "linux", "kurono.kls=global" }, { "syscall", "kurono.kls=global" },
    { "lock", "kurono.kls=global" },
};

void add_words(char* dst, int cap, const char* words) {   // each word once
    int i = 0;
    while (words[i]) {
        while (words[i] == ' ') i++;
        char w[64]; int n = 0;
        while (words[i] && words[i] != ' ' && n < 63) w[n++] = words[i++];
        w[n] = 0;
        if (!n) break;
        bool dup = false;
        for (int k = 0; dst[k]; k++) if (starts(dst + k, w, n) && (dst[k + n] == 0 || dst[k + n] == ' ') && (k == 0 || dst[k - 1] == ' ')) dup = true;
        if (dup) continue;
        if ((int)__builtin_strlen(dst) + n + 2 >= cap) break;
        if (dst[0]) sapp(dst, cap, " ");
        sapp(dst, cap, w);
    }
}

void page_startrep() {
    flush_keys();
    g_live[0] = 0;
    static char found[3072], did[3072], tmp[256], rec[KPanicLog::SLOT_BYTES], ev[640], flags[256], outb[8192];
    found[0] = did[0] = flags[0] = ev[0] = 0;
    bool restart = false, any = false;
    bool loader = from_loader();
    BootCfg::State s;
    bool have = BootCfg::Read(&s);
    if (have) {
        tmp[0] = 0;
        sapp(tmp, sizeof(tmp), "Boot history: "); sdec(tmp, sizeof(tmp), s.boot_count);
        sapp(tmp, sizeof(tmp), " starts, last confirmed start "); sdec(tmp, sizeof(tmp), s.confirmed_boot);
        sapp(tmp, sizeof(tmp), ", failed starts in a row "); sdec(tmp, sizeof(tmp), s.fail_streak);
        live_step(RUi::TAG_OK, tmp);
        tmp[0] = 0;
        sapp(tmp, sizeof(tmp), "Kernel panics noted: "); sdec(tmp, sizeof(tmp), s.panic_total);
        sapp(tmp, sizeof(tmp), ", in a row "); sdec(tmp, sizeof(tmp), s.panic_streak);
        live_step(RUi::TAG_OK, tmp);
    } else {
        live_step(RUi::TAG_WARN, "No boot history (KBOOT.CFG) on the KURONO partition.");
    }
    // crash reports
    int nrec = KPanicLog::Count();
    bool newest = nrec > 0 && KPanicLog::Get(0, rec, sizeof(rec));
    char reason[160], proc[96], when[64];
    reason[0] = proc[0] = when[0] = 0;
    if (newest) {
        rec_field(rec, "reason", reason, sizeof(reason));
        rec_field(rec, "process", proc, sizeof(proc));
        rec_field(rec, "time", when, sizeof(when));
        sapp(ev, sizeof(ev), reason); sapp(ev, sizeof(ev), " "); sapp(ev, sizeof(ev), proc);
        tmp[0] = 0;
        sdec(tmp, sizeof(tmp), (uint64_t)nrec); sapp(tmp, sizeof(tmp), " crash report(s). Newest: ");
        sapp(tmp, sizeof(tmp), when[0] ? when : "time unknown"); sapp(tmp, sizeof(tmp), ", ");
        sapp(tmp, sizeof(tmp), reason[0] ? reason : "no reason recorded");
        live_step(RUi::TAG_OK, tmp);
    } else {
        live_step(RUi::TAG_OK, "No crash reports were saved.");
    }
    bool recent = have ? (s.panic_boot > s.confirmed_boot || (s.flags & BootCfg::F_PANIC_LAST)) : newest;
    // a crash after a kernel update
    bool after_update = have && recent &&
        ((s.flags & BootCfg::F_TRIAL_FAILED) || s.trial[0] ||
         (s.current[0] && s.last_good[0] && !seq(s.current, s.last_good)));
    if (have) {
        tmp[0] = 0;
        sapp(tmp, sizeof(tmp), "Kernel versions: now ");
        sapp(tmp, sizeof(tmp), s.current[0] ? s.current : "built in");
        sapp(tmp, sizeof(tmp), ", previous "); sapp(tmp, sizeof(tmp), s.previous[0] ? s.previous : "none");
        if (s.trial[0]) { sapp(tmp, sizeof(tmp), ", on trial "); sapp(tmp, sizeof(tmp), s.trial); }
        live_step(RUi::TAG_OK, tmp);
    }
    if (after_update) {
        any = true;
        add_line(found, sizeof(found), RUi::TAG_WARN, "Kurono stopped after the kernel was updated.");
        if (s.previous[0]) {
            if (BootCfg::RequestPreviousOnce()) {
                restart = true;
                add_line(did, sizeof(did), RUi::TAG_OK, "Set the next start to use the previous kernel version, once.");
                live_step(RUi::TAG_OK, "Rolled back: the next start uses the previous kernel version.");
            } else {
                add_line(did, sizeof(did), RUi::TAG_ERR, "Could not save the rollback to KBOOT.CFG.");
            }
        } else {
            add_line(did, sizeof(did), RUi::TAG_WARN, "No previous kernel version is recorded, so there is nothing to roll back to.");
        }
    } else live_step(RUi::TAG_OK, "No sign of a failed kernel update.");
    // the linux layer / lock work
    if (recent && ev[0]) {
        for (unsigned i = 0; i < sizeof(kAreas) / sizeof(kAreas[0]); i++)
            if (has_ci(ev, kAreas[i].word)) add_words(flags, sizeof(flags), kAreas[i].flags);
    }
    if (flags[0]) {
        any = true;
        tmp[0] = 0;
        sapp(tmp, sizeof(tmp), "The last crash points at the Linux layer or its locking: "); sapp(tmp, sizeof(tmp), reason);
        add_line(found, sizeof(found), RUi::TAG_WARN, tmp);
        if (BootCfg::SetOneShotFlags(flags)) {
            restart = true;
            tmp[0] = 0;
            sapp(tmp, sizeof(tmp), "Set one-time start flags: "); sapp(tmp, sizeof(tmp), flags);
            add_line(did, sizeof(did), RUi::TAG_OK, tmp);
            live_step(RUi::TAG_OK, "The next start uses the old global lock for that area.");
        } else {
            add_line(did, sizeof(did), RUi::TAG_ERR, "Could not save the one-time flags to KBOOT.CFG.");
        }
    } else live_step(RUi::TAG_OK, "The last crash does not point at one area of the Linux layer.");
    // drivers that keep crashing
    int dn = KCrash::DriverCount(), off = 0;
    for (int i = 0; i < dn && i < 64; i++) {
        char fam[17]; uint8_t pol = 0; uint32_t fails = 0;
        if (!KCrash::DriverAt(i, fam, &pol, &fails)) continue;
        if (pol == 0 && fails >= 2 && KCrash::SetDriverPolicy(fam, 1)) {
            off++; any = true;
            tmp[0] = 0;
            sapp(tmp, sizeof(tmp), "The "); sapp(tmp, sizeof(tmp), fam); sapp(tmp, sizeof(tmp), " driver failed ");
            sdec(tmp, sizeof(tmp), fails); sapp(tmp, sizeof(tmp), " times; it is turned off now (Drivers turns it back on).");
            add_line(did, sizeof(did), RUi::TAG_OK, tmp);
        }
    }
    live_step(RUi::TAG_OK, off ? "A driver that kept crashing was turned off." : "No driver is failing repeatedly.");
    // disks, read only
    ensure_parts();
    int bad = 0, checked = 0, ext = 0;
    for (int i = 0; i < Installer::GetPartitionCount() && i < INSTALLER_MAX_PARTITIONS; i++) {
        InstallerPartitionInfo* p = Installer::GetPartition(i);
        if (!p || !p->present) continue;
        bool kur = p->fs_type == INST_FS_FAT32 && has_ci(p->label, "kurono");
        bool ex4 = p->fs_type == INST_FS_EXT4 && ext < 2;
        if (!kur && !ex4) continue;
        if (ex4) ext++;
        char cmd[96];
        part_cmd(p, false, cmd, sizeof(cmd));
        tmp[0] = 0; sapp(tmp, sizeof(tmp), "Checking "); sapp(tmp, sizeof(tmp), p->name); sapp(tmp, sizeof(tmp), " (read only)");
        live_step(RUi::TAG_DIM, tmp);
        int rc = run_tool(cmd, outb, sizeof(outb));
        if (rc == -2) { live_step(RUi::TAG_WARN, "The disk tools are not in this build; skipped."); break; }
        checked++;
        if (rc == 1 && kur && fat_in_use_only(outb)) {
            live_step(RUi::TAG_OK, "The KURONO partition is in use (marked dirty); no damage found.");
            rc = 0;
        }
        // only "[tool exited N]" and nothing else: the tool could not say what
        // is wrong (no device node, no output). not counted as damage.
        bool silent = rc > 0 && outb[0] == '[';
        if (silent) {
            tmp[0] = 0; sapp(tmp, sizeof(tmp), "The check of "); sapp(tmp, sizeof(tmp), p->name);
            sapp(tmp, sizeof(tmp), " ended without a report; Disk check and repair can run it again.");
            live_step(RUi::TAG_DIM, tmp);
            checked--;
            rc = 0;
        }
        if (rc > 0) {
            SerialLogger::Log("[startrep] tool output: ");
            { char head[240]; int k = 0; for (; k < 239 && outb[k]; k++) head[k] = outb[k] == '\n' ? '|' : outb[k]; head[k] = 0; SerialLogger::Log(head); }
            SerialLogger::Log("\r\n");
            bad++; any = true;
            tmp[0] = 0;
            sapp(tmp, sizeof(tmp), "The check of "); sapp(tmp, sizeof(tmp), p->name); sapp(tmp, sizeof(tmp), " reported problems (code ");
            sdec(tmp, sizeof(tmp), (uint64_t)rc); sapp(tmp, sizeof(tmp), "). Disk check and repair can fix it after you confirm.");
            add_line(found, sizeof(found), RUi::TAG_WARN, tmp);
        }
    }
    tmp[0] = 0;
    sdec(tmp, sizeof(tmp), (uint64_t)checked); sapp(tmp, sizeof(tmp), " partition(s) checked, ");
    sdec(tmp, sizeof(tmp), (uint64_t)bad); sapp(tmp, sizeof(tmp), " with problems.");
    live_step(bad ? RUi::TAG_WARN : RUi::TAG_OK, tmp);
    // settings file
    static char sbuf[65536];
    int sl = KVFS::Exists("/etc/kurono/ui.conf") ? KVFS::ReadFile("/etc/kurono/ui.conf", sbuf, sizeof(sbuf)) : -1;
    if (sl < 0) {
        live_step(RUi::TAG_DIM, "The settings file is not reachable from Recovery; skipped.");
    } else {
        bool corrupt = false;
        for (int i = 0; i < sl; i++) {
            unsigned char c = (unsigned char)sbuf[i];
            // utf-8 values are fine; a NUL or a control byte mid-file is not.
            if (c == 0) { bool tail = true; for (int k = i; k < sl; k++) if (sbuf[k]) { tail = false; break; } if (tail) break; corrupt = true; break; }
            if (c < 32 && c != '\n' && c != '\r' && c != '\t') { corrupt = true; break; }
        }
        if (corrupt) {
            any = true;
            add_line(found, sizeof(found), RUi::TAG_WARN, "The settings file holds unreadable data. Reset Kurono can start it fresh and keeps a .bak copy.");
            live_step(RUi::TAG_WARN, "The settings file looks damaged.");
        } else live_step(RUi::TAG_OK, "The settings file is readable.");
    }
    // the summary
    static char doc[8192];
    doc[0] = 0;
    add_line(doc, sizeof(doc), RUi::TAG_ACCENT, "What was found");
    if (found[0]) sapp(doc, sizeof(doc), found);
    else add_line(doc, sizeof(doc), 0, "Nothing that explains a failure.");
    add_line(doc, sizeof(doc), 0, "");
    add_line(doc, sizeof(doc), RUi::TAG_ACCENT, "What was done");
    if (did[0]) sapp(doc, sizeof(doc), did);
    else add_line(doc, sizeof(doc), 0, "No changes were made.");
    if (restart && !loader) {
        add_line(doc, sizeof(doc), 0, "");
        add_line(doc, sizeof(doc), RUi::TAG_WARN, "This start did not come from the Kurono loader, so the one-time settings above do not take effect. Pick the previous version in the boot menu instead.");
    }
    if (!any) {
        add_line(doc, sizeof(doc), 0, "");
        add_line(doc, sizeof(doc), 0, "Safe mode starts Kurono with the smallest set of parts. It is the next thing to try.");
    }
    SerialLogger::Log(any ? "[startrep] done, findings above\r\n" : "[startrep] done, nothing found\r\n");
    if (g_in_fault) {
        // nothing to repair and it still does not start: the version before, or the smallest set of parts
        if (!any && (g_reason == 2 || g_reason == 4) && !(have && s.previous[0] && BootCfg::RequestPreviousOnce())) BootCfg::RequestSafeStartOnce();
        clear_streaks();
        FaultScreen::Finish();
        reboot();
    }
    view_doc("Startup Repair", "Summary", doc, "Up and Down to scroll, Enter for options, Esc to go back");
    RUi::Item it[3]; int n = 0, kind[3];
    if (restart && loader) { it[n] = { "Restart now", "Applies the changes above" }; kind[n++] = 0; }
    if (!any) { it[n] = { "Open Safe mode", "Start Kurono once with the smallest set of parts" }; kind[n++] = 1; }
    it[n] = { "Back to Recovery", nullptr }; kind[n++] = 2;
    int c = menu("Startup Repair", any ? "Repair finished." : "Nothing was found that needs repair.", it, n);
    if (c >= 0 && kind[c] == 0) reboot();
    if (c >= 0 && kind[c] == 1) page_safe();
}

// item 2 of the recovery menu: go back to the previous kernel.
void page_previous() {
    for (;;) {
        BootCfg::State s;
        if (!BootCfg::Read(&s)) {
            message("Previous kernel", "Kernel versions are kept in KBOOT.CFG on the KURONO partition, and it was not found. Start once with kurono.kcrash=1 or reinstall.");
            return;
        }
        static char cur[64], prev[64], para[256];
        cur[0] = 0; sapp(cur, sizeof(cur), "Now: "); sapp(cur, sizeof(cur), s.current[0] ? s.current : "built in");
        prev[0] = 0; sapp(prev, sizeof(prev), "Previous: "); sapp(prev, sizeof(prev), s.previous[0] ? s.previous : "none yet");
        para[0] = 0;
        sapp(para, sizeof(para), "Kurono keeps the version that last reached the desktop. ");
        sapp(para, sizeof(para), cur); sapp(para, sizeof(para), ". "); sapp(para, sizeof(para), prev); sapp(para, sizeof(para), ".");
        if (!from_loader()) sapp(para, sizeof(para), " This start did not come from the Kurono loader: the one-time choice needs it.");
        RUi::Item items[2] = {
            { "Start the previous version once", "The next start only; the default stays as it is" },
            { "Make the previous version the default", "Swaps current and previous" },
        };
        int c = menu("Go back to the previous kernel", para, items, 2);
        if (c < 0) return;
        if (!s.previous[0]) { message("Previous kernel", "There is no previous version recorded yet."); continue; }
        if (c == 0) {
            if (BootCfg::RequestPreviousOnce()) reboot();
            message("Previous kernel", "Could not save the request to KBOOT.CFG.");
        } else {
            BootCfg::Update([](BootCfg::State& st, void*) {
                char t[32];
                for (int i = 0; i < 32; i++) t[i] = st.current[i];
                for (int i = 0; i < 32; i++) st.current[i] = st.previous[i];
                for (int i = 0; i < 32; i++) st.previous[i] = t[i];
                // "EMBEDDED" is how the loader names the kernel inside itself.
                if (st.current[0] == 'E' && st.current[1] == 'M') st.current[0] = 0;
            }, nullptr);
            message("Previous kernel", "The previous version starts by default now.");
        }
    }
}

// 3. safe mode
// what one safe start passes: kurono.safe=1 comes from the loader's safe bit
// (no KLD drivers), the rest is the one-time text.
const char* const kSafeFlags = "kurono.kls=global kurono.gfx.fastblit=0 kurono.gfx.damage=0";
void page_safe() {
    RUi::Item items[2] = {
        { "Start in safe mode", "Restart once with the smallest set of parts" },
        { "Back", nullptr },
    };
    const char* para = "One start with: kurono.safe=1 (no KLD drivers, Linux drivers off, basic display path), "
                       "kurono.kls=global (the old global lock), plain drawing (kurono.gfx.fastblit=0, kurono.gfx.damage=0). "
                       "The next start after that is normal. Apps do not start themselves in a safe start.";
    int c = menu("Safe mode", para, items, 2);
    if (c != 0) return;
    if (!from_loader() && !confirm("Safe mode", "This start did not come from the Kurono loader, so the one-time flags cannot be applied. Only kurono.safe=1 can be requested, through the loader's safe bit.", "Restart anyway")) return;
    bool a = BootCfg::RequestSafeStartOnce();
    bool b = BootCfg::SetOneShotFlags(kSafeFlags);
    SerialLogger::Log(a && b ? "[recovery] safe mode requested\r\n" : "[recovery] safe mode request partly failed\r\n");
    if (!a) { message("Safe mode", "Could not save the request to KBOOT.CFG."); return; }
    reboot();
}

// 4. crash reports
void page_records() {
    int start = 0;
    for (;;) {
        int n = KPanicLog::Count();
        if (n > 14) n = 14;
        static char lab[14][96], sub[14][160];
        static RUi::Item items[16];
        static char rec[KPanicLog::SLOT_BYTES];
        int k = 0;
        items[k++] = { "Drivers", "Turn Linux drivers on or off" };
        items[k++] = { "Export diagnostics", "Save a report to the KURONO partition" };
        for (int i = 0; i < n; i++) {
            lab[i][0] = sub[i][0] = 0;
            char t[96];
            if (KPanicLog::Get(i, rec, sizeof(rec))) {
                rec_field(rec, "time", t, sizeof(t));
                sapp(lab[i], 96, t[0] ? t : "time unknown");
                const char* kd = "";
                for (int q = 0; rec[q] && rec[q] != '\n'; q++) if (starts(rec + q, "kind=", 5)) { kd = rec + q + 5; break; }
                sapp(lab[i], 96, starts(kd, "user", 4) ? "   user program fault" :
                                    starts(kd, "FREEZE", 6) ? "   system freeze" : "   kernel panic");
                char rs[128]; rec_field(rec, "reason", rs, sizeof(rs));
                sapp(sub[i], 160, rs[0] ? rs : "no reason recorded");
                if (i == 0) {
                    uint32_t sc = KernelPanic::LastRecoveredStopCode();
                    if (sc != 0xFFFFFFFFu) { char cd[16]; KScreen::PanicStopCode(sc, cd); sapp(sub[i], 160, "   "); sapp(sub[i], 160, cd); }
                }
            } else sapp(lab[i], 96, "(unreadable record)");
            items[k++] = { lab[i], sub[i] };
        }
        int c = menu("Crash reports", n ? "The newest crash is first. Enter opens the full text." : "No crash reports were saved yet.", items, k, start);
        if (c < 0) return;
        start = c;
        if (c == 0) { page_drivers(); continue; }
        if (c == 1) { page_export(); continue; }
        static char full[KPanicLog::SLOT_BYTES];
        if (KPanicLog::Get(c - 2, full, sizeof(full))) {
            // the record text, line by line
            view_doc("Crash report", "Up, Down, PgUp, PgDn to scroll, Esc to go back", full);
        } else message("Crash report", "That record could not be read.");
    }
}

// 5. disk check and repair
void run_and_show(const char* cmd, const char* crumb) {
    static char out[16384];
    RUi::Begin(crumb);
    RUi::Para("Running. Large disks can take a while.");
    RUi::Hint(cmd);
    after_draw();
    int rc = run_tool(cmd, out, sizeof(out));
    static char doc[17000];
    doc[0] = 0;
    add_line(doc, sizeof(doc), RUi::TAG_ACCENT, cmd);
    if (rc == -2) add_line(doc, sizeof(doc), RUi::TAG_WARN, "That tool is not in this build.");
    else sapp(doc, sizeof(doc), out);
    view_doc(crumb, "Output", doc);
}

void page_disks() {
    ensure_parts();
    int start = 0;
    for (;;) {
        static char lab[INSTALLER_MAX_PARTITIONS][96], sub[INSTALLER_MAX_PARTITIONS][64];
        static RUi::Item items[INSTALLER_MAX_PARTITIONS + 4];
        static int pidx[INSTALLER_MAX_PARTITIONS + 4];
        int k = 0;
        items[k] = { "Partition tables", "testdisk /list: every disk and its partitions" }; pidx[k++] = -1;
        if (InstallerDisk::GptRepairEnabled()) {
            items[k] = { "Repair the partition table", "Rewrite the damaged GPT copy from the good copy" }; pidx[k++] = -3;
        }
        for (int i = 0; i < Installer::GetPartitionCount() && i < INSTALLER_MAX_PARTITIONS && k < INSTALLER_MAX_PARTITIONS; i++) {
            InstallerPartitionInfo* p = Installer::GetPartition(i);
            if (!p || !p->present) continue;
            int q = k;
            lab[q][0] = sub[q][0] = 0;
            sapp(lab[q], 96, p->name); sapp(lab[q], 96, "   "); sapp(lab[q], 96, p->label[0] ? p->label : "no label");
            sapp(sub[q], 64, p->fs_type == INST_FS_FAT32 ? "FAT32" : p->fs_type == INST_FS_EXT4 ? "ext4" : "other or NTFS");
            sapp(sub[q], 64, ", "); sdec(sub[q], 64, p->size_bytes / 1000000000ull); sapp(sub[q], 64, " GB");
            items[k] = { lab[q], sub[q] }; pidx[k++] = i;
        }
        items[k] = { "Command prompt", "ntfsfix, e2fsck, fsck.fat, testdisk, photorec" }; pidx[k++] = -2;
        int c = menu("Disk check and repair", "Checks are read only. A repair changes the disk and asks first.", items, k, start);
        if (c < 0) return;
        start = c;
        if (pidx[c] == -1) { run_and_show("testdisk /list", "Disk check and repair"); continue; }
        if (pidx[c] == -3) { page_gptrepair(); continue; }
        if (pidx[c] == -2) { terminal(); continue; }
        InstallerPartitionInfo* p = Installer::GetPartition(pidx[c]);
        if (!p) continue;
        RUi::Item acts[2] = { { "Check (read only)", "Reports problems and changes nothing" }, { "Repair", "Writes to the partition, after you confirm" } };
        int a = menu(p->name, "Choose what to do with this partition.", acts, 2);
        char cmd[96];
        if (a == 0) { part_cmd(p, false, cmd, sizeof(cmd)); run_and_show(cmd, "Disk check and repair"); }
        else if (a == 1) {
            part_cmd(p, true, cmd, sizeof(cmd));
            static char para[256];
            para[0] = 0;
            sapp(para, sizeof(para), "This runs: "); sapp(para, sizeof(para), cmd);
            sapp(para, sizeof(para), ". It writes to the partition. Back up anything important first. Nothing is changed unless you confirm.");
            if (confirm("Confirm repair", para, "Repair now")) run_and_show(cmd, "Disk check and repair");
        }
    }
}

// gpt partition table repair: the same inspector and repair as the setup, on
// the disks BlockDev knows. recovery uses no administrator gate; it never
// writes until the person confirms, and the disk write guard is never lifted.
static void size_text(uint64_t bytes, char* out, int cap) {
    out[0] = 0;
    if (bytes >= 1000000000ull) { sdec(out, cap, bytes / 1000000000ull); sapp(out, cap, " GB"); }
    else if (bytes >= 1000000ull) { sdec(out, cap, bytes / 1000000ull); sapp(out, cap, " MB"); }
    else { sdec(out, cap, bytes / 1000ull); sapp(out, cap, " KB"); }
}
void page_gptrepair() {
    if (!InstallerDisk::GptRepairEnabled()) {
        message("Repair the partition table", "Partition table repair is turned off (kurono.gptrepair=0).");
        return;
    }
    for (;;) {
        static char lab[BLOCKDEV_MAX][96], sub[BLOCKDEV_MAX][96];
        static RUi::Item items[BLOCKDEV_MAX + 1];
        static int didx[BLOCKDEV_MAX + 1];
        int k = 0;
        for (int d = 0; d < BlockDev::Count() && d < BLOCKDEV_MAX; d++) {
            BlockDevice* bd = BlockDev::Get(d);
            if (!bd) continue;
            static GptRepair::Info in;
            InstallerDisk::GptInspect(d, &in);
            lab[k][0] = sub[k][0] = 0;
            sapp(lab[k], 96, bd->model[0] ? bd->model : bd->name);
            sapp(lab[k], 96, "   ");
            sapp(lab[k], 96, bd->name);
            sapp(sub[k], 96, GptRepair::StateName(in.state));
            if (in.repairable) sapp(sub[k], 96, ", can be repaired");
            else if (in.state == GptRepair::HEALTHY) sapp(sub[k], 96, ", nothing to repair");
            items[k] = { lab[k], sub[k] };
            didx[k] = d;
            k++;
        }
        if (k == 0) { message("Repair the partition table", "No disks were found."); return; }
        int c = menu("Repair the partition table", "Pick a disk. The two copies of its partition table are read first; nothing is written until you confirm.", items, k);
        if (c < 0) return;
        int dev = didx[c];
        static GptRepair::Info in;
        InstallerDisk::GptInspect(dev, &in);
        if (!in.repairable) {
            char msg[400];
            msg[0] = 0;
            if (in.state == GptRepair::HEALTHY) sapp(msg, sizeof(msg), "This partition table is healthy; there is nothing to repair.");
            else if (in.state == GptRepair::NOT_GPT) sapp(msg, sizeof(msg), "This disk does not have a GPT partition table to repair.");
            else if (in.state == GptRepair::BOTH_DAMAGED) sapp(msg, sizeof(msg), "Both copies of the partition table are damaged; nothing can be used to repair the other copy. Use another computer or testdisk to recover the partitions.");
            else sapp(msg, sizeof(msg), in.reason[0] ? in.reason : "This partition table cannot be repaired safely here.");
            message("Repair the partition table", msg);
            continue;
        }
        static char para[256], doc[16384];
        para[0] = 0; doc[0] = 0;
        if (in.state == GptRepair::PRIMARY_DAMAGED)
            sapp(para, sizeof(para), "The primary copy (at the start of the disk) is damaged. The backup copy is good.");
        else if (in.state == GptRepair::BACKUP_DAMAGED)
            sapp(para, sizeof(para), "The backup copy (at the end of the disk) is damaged. The primary copy is good.");
        else
            sapp(para, sizeof(para), "Both copies are valid but list different partitions. The primary copy is used, as firmware, Windows and Linux use it.");
        sapp(doc, sizeof(doc), "Partitions in the good copy:\n");
        BlockDevice* bd = BlockDev::Get(dev);
        uint32_t ss = bd && bd->sector_size ? bd->sector_size : 512;
        for (uint32_t i = 0; i < in.parts_n; i++) {
            const GptRepair::Part& pt = in.parts[i];
            char sz[24];
            size_text((pt.last_lba - pt.first_lba + 1) * (uint64_t)ss, sz, sizeof(sz));
            sapp(doc, sizeof(doc), "  "); sapp(doc, sizeof(doc), pt.name);
            sapp(doc, sizeof(doc), "  "); sapp(doc, sizeof(doc), sz);
            if (pt.fstype[0]) { sapp(doc, sizeof(doc), "  "); sapp(doc, sizeof(doc), pt.fstype); if (pt.label[0]) { sapp(doc, sizeof(doc), ", "); sapp(doc, sizeof(doc), pt.label); } }
            sapp(doc, sizeof(doc), "\n");
        }
        if (in.parts_n == 0) sapp(doc, sizeof(doc), "  No partitions are listed in the good copy.\n");
        sapp(doc, sizeof(doc), "\nKurono will rewrite only the damaged copy. Your files are not touched.");
        if (!view_doc("Repair the partition table", para, doc, "Up, Down, PgUp, PgDn to scroll, Enter to continue, Esc to cancel")) continue;
        if (!confirm("Repair the partition table", "Rewrite only the damaged copy from the good one? Your files are not touched.", "Repair the damaged copy")) continue;
        static GptRepair::Info post;
        char why[192]; why[0] = 0;
        bool ok = InstallerDisk::GptRepairNow(dev, in.fp, &post, why, sizeof(why));
        if (ok) message("Repair the partition table", "The partition table was repaired. The damaged copy was rewritten from the good one, and your files were not touched.");
        else {
            static char msg[400];
            msg[0] = 0;
            sapp(msg, sizeof(msg), "The repair did not finish. ");   // a late failure has already written
            sapp(msg, sizeof(msg), why);
            message("Repair the partition table", msg);
        }
    }
}

// "Check the data volume": KURONO-DATA with the volume unmounted (a recovery boot never
// mounts it), through the embedded rescue e2fsck: -fn first, then an optional repair after
// a confirmation.
void page_checkdata() {
    KBackup::DataPart dp;
    if (!KBackup::FindDataVolume(&dp)) {
        SerialLogger::Log("[recovery] check data volume: no KURONO-DATA on the KURONO disk\r\n");
        message("Check the data volume", "No KURONO-DATA partition was found on the KURONO disk (looked for DATAFS.CFG's partition guid, then the GPT name KURONO-DATA).");
        return;
    }
    SerialLogger::Log("[recovery] check data volume: /dev/");
    SerialLogger::Log(dp.dev_name);
    SerialLogger::Log("\r\n");
    static char cmd[96], out[16384], doc[17000], lab[128], para[256];
    cmd[0] = 0; sapp(cmd, sizeof(cmd), "e2fsck -fn /dev/"); sapp(cmd, sizeof(cmd), dp.dev_name);
    out[0] = 0;
    RUi::Begin("Check the data volume");
    RUi::Para("Checking KURONO-DATA (read only, the volume is not mounted).");
    RUi::Hint(cmd);
    after_draw();
    int rc = run_tool(cmd, out, sizeof(out));
    doc[0] = 0;
    add_line(doc, sizeof(doc), RUi::TAG_ACCENT, cmd);
    if (rc == -2) add_line(doc, sizeof(doc), RUi::TAG_WARN, "e2fsck is not in this build (the recovery toolbox is missing).");
    else sapp(doc, sizeof(doc), out);
    view_doc("Check the data volume", "Output", doc);
    lab[0] = 0;
    if (rc == 0) sapp(lab, sizeof(lab), "No problems were found on KURONO-DATA.");
    else if (rc == -2) sapp(lab, sizeof(lab), "The disk tools are not in this build; nothing could be checked.");
    else {
        sapp(lab, sizeof(lab), "e2fsck reported problems on KURONO-DATA (code ");
        sdec(lab, sizeof(lab), (uint64_t)rc);
        sapp(lab, sizeof(lab), ").");
    }
    RUi::Item acts[3] = {
        { "Run a repair", "e2fsck -fy writes to KURONO-DATA after you confirm" },
        { "Mount read-only", "Mounts KURONO-DATA read-only for copying files out in the Command prompt" },
        { "OK", nullptr },
    };
    int c = menu("Check the data volume", lab, acts, 3);
    if (c == 0) {
        para[0] = 0;
        sapp(para, sizeof(para), "This runs: e2fsck -fy /dev/");
        sapp(para, sizeof(para), dp.dev_name);
        sapp(para, sizeof(para), ". It writes to the data volume. Back up anything important first. Nothing is changed unless you confirm.");
        if (!confirm("Repair the data volume", para, "Repair now")) return;
        cmd[0] = 0; sapp(cmd, sizeof(cmd), "e2fsck -fy /dev/"); sapp(cmd, sizeof(cmd), dp.dev_name);
        run_and_show(cmd, "Check the data volume");
    } else if (c == 1) {
        // read-only mount for copying files out: mount -r <partition>, then els/ecat in the
        // Command prompt (the ext4 driver is mounted read-only: no write callback).
        cmd[0] = 0; sapp(cmd, sizeof(cmd), "mount -r "); sapp(cmd, sizeof(cmd), dp.dev_name);
        out[0] = 0;
        KuronoShell::Execute(cmd, out, sizeof(out));
        static char msg[320];
        msg[0] = 0;
        if (out[0]) {
            sapp(msg, sizeof(msg), out);
            sapp(msg, sizeof(msg), "\n");
        } else {
            sapp(msg, sizeof(msg), "KURONO-DATA is mounted read-only.\n");
        }
        sapp(msg, sizeof(msg), "In the Command prompt: els /  and  ecat /FILE  copy files out.");
        message("Mount read-only", msg);
    }
}

// 6b. remove Kurono's shared boot files from the EFI partition
// The shared install puts \EFI\KURONO\ on another system's ESP and adds a firmware boot
// entry. This undoes exactly that and nothing else: the KURONO partition keeps its own
// boot files, so Kurono still starts where the firmware finds them.
void page_uninstall() {
    const char* para =
        "Removes the EFI\\KURONO folder from every EFI system partition on this machine and "
        "the Kurono boot entries from the firmware. Only a folder that holds Kurono's own "
        "KURONO.EFI is touched. The Kurono partition, its own boot files and all your data "
        "stay. Files on the EFI partition that are not Kurono's are never changed.";
    if (!confirm("Remove Kurono from the EFI partition", para, "Remove")) return;
    SerialLogger::Log("[recovery] removing Kurono's shared boot files\r\n");
    char why[96];
    why[0] = 0;
    int n = InstallerDisk::RemoveSharedBoot(why, sizeof(why));
    static char msg[320];
    msg[0] = 0;
    if (n < 0) sapp(msg, sizeof(msg), why[0] ? why : "the disks could not be read");
    else if (n == 0) sapp(msg, sizeof(msg), "No Kurono boot files were found on an EFI partition.");
    else {
        sapp(msg, sizeof(msg), "Removed the EFI\\KURONO boot files from ");
        sdec(msg, sizeof(msg), (uint64_t)n);
        sapp(msg, sizeof(msg), " EFI partition(s).");
    }
    message("Remove Kurono from the EFI partition", msg);
}

// 7. boot flags editor
void page_flags() {
    BootCfg::State s;
    bool have = BootCfg::Read(&s);
    static char buf[256], para[640];
    buf[0] = 0;
    if (have) sapp(buf, sizeof(buf), s.oneshot);
    para[0] = 0;
    sapp(para, sizeof(para), "One-time kernel flags for the next start only. Current: ");
    sapp(para, sizeof(para), have ? (s.oneshot[0] ? s.oneshot : "none") : "(no KBOOT.CFG)");
    sapp(para, sizeof(para), ". Empty clears them. Running with: ");
    const char* cl = Kos::Cmdline();
    int pl = (int)__builtin_strlen(para);
    for (int i = 0; cl && cl[i] && pl < 600; i++) para[pl++] = cl[i];
    para[pl] = 0;
    if (!from_loader()) sapp(para, sizeof(para), "   (This start did not come from the Kurono loader, so saved flags are not applied.)");
    if (!ask_text("Boot flags", para, buf, sizeof(buf))) return;
    if (BootCfg::SetOneShotFlags(buf)) {
        SerialLogger::Log("[recovery] one-time flags saved\r\n");
        message("Boot flags", buf[0] ? "Saved. They apply to the next start only." : "Cleared.");
    } else message("Boot flags", "Could not save to KBOOT.CFG on the KURONO partition.");
}

// 8. reset kurono: settings only, never user files
void page_reset() {
    const char* para = "Resets Kurono's settings to their defaults. Your files, apps and disks are not touched. "
                       "The old settings file is kept as ui.conf.bak. Type RESET and press Enter. Esc cancels.";
    static char in[16];
    in[0] = 0;
    flush_keys();
    if (!KVFS::Exists("/etc/kurono/ui.conf")) {
        message("Reset Kurono", "No settings file is reachable from Recovery (the data disk is not mounted here), so there is nothing to reset. Boot flags can still be changed.");
        return;
    }
    if (!ask_text("Reset Kurono", para, in, sizeof(in))) return;
    if (!seq(in, "RESET")) { message("Reset Kurono", "Nothing was reset: the word did not match."); return; }
    static char sbuf[65536];
    int sl = KVFS::ReadFile("/etc/kurono/ui.conf", sbuf, sizeof(sbuf));
    if (sl < 0 || sl >= (int)sizeof(sbuf)) { message("Reset Kurono", "The settings file is too large to back up, so it was left alone."); return; }
    if (KVFS::WriteFile("/etc/kurono/ui.conf.bak", sbuf, (uint32_t)sl) < 0) {
        message("Reset Kurono", "Could not write the backup, so the settings were left alone.");
        return;
    }
    KVFS::Unlink("/etc/kurono/ui.conf");
    SerialLogger::Log("[recovery] settings reset, backup ui.conf.bak\r\n");
    message("Reset Kurono", "Settings are reset. The old file is ui.conf.bak. They are rebuilt with defaults at the next start.");
}

void page_drivers() {
    int start = 0;
    for (;;) {
        int n = KCrash::DriverCount();
        if (n <= 0) { message("Drivers", "No driver has failed yet, so there is nothing to change."); return; }
        if (n > 32) n = 32;
        static char names[32][17], subs[32][48];
        RUi::Item items[32];
        for (int i = 0; i < n; i++) {
            uint8_t pol = 0; uint32_t fails = 0;
            KCrash::DriverAt(i, names[i], &pol, &fails);
            subs[i][0] = 0;
            sapp(subs[i], 48, pol == 1 ? "Off" : "On");
            sapp(subs[i], 48, ", ");
            sdec(subs[i], 48, fails);
            sapp(subs[i], 48, fails == 1 ? " failure" : " failures");
            items[i] = { names[i], subs[i] };
        }
        int c = menu("Drivers", "Enter turns a driver on or off for the next starts.", items, n, start);
        if (c < 0) return;
        uint8_t pol = 0; uint32_t fails = 0;
        KCrash::DriverAt(c, names[c], &pol, &fails);
        KCrash::SetDriverPolicy(names[c], pol == 1 ? 0 : 1);
        start = c;
    }
}

// export diagnostics: a text report on the KURONO partition, no secrets
void page_export() {
    static char rep[24576];
    rep[0] = 0;
    const int cap = (int)sizeof(rep);
    sapp(rep, cap, "Kurono diagnostics\n\n");
    BootCfg::State s;
    if (BootCfg::Read(&s)) {
        sapp(rep, cap, "boot_count="); sdec(rep, cap, s.boot_count);
        sapp(rep, cap, " fail_streak="); sdec(rep, cap, s.fail_streak);
        sapp(rep, cap, " flags=0x"); shex(rep, cap, s.flags, 8);
        sapp(rep, cap, "\ncurrent="); sapp(rep, cap, s.current);
        sapp(rep, cap, " previous="); sapp(rep, cap, s.previous);
        sapp(rep, cap, " last_good="); sapp(rep, cap, s.last_good);
        sapp(rep, cap, " trial="); sapp(rep, cap, s.trial);
        sapp(rep, cap, "\n");
    } else sapp(rep, cap, "KBOOT.CFG: none\n");
    describe_issue();
    sapp(rep, cap, "last issue: "); sapp(rep, cap, g_issue[0] ? g_issue : "none"); sapp(rep, cap, "\n");
    int dn = KCrash::DriverCount();
    for (int i = 0; i < dn && i < 64; i++) {
        char fam[17]; uint8_t pol = 0; uint32_t fails = 0;
        if (!KCrash::DriverAt(i, fam, &pol, &fails)) continue;
        sapp(rep, cap, "driver "); sapp(rep, cap, fam); sapp(rep, cap, pol == 1 ? " off" : " on");
        sapp(rep, cap, " fails="); sdec(rep, cap, fails); sapp(rep, cap, "\n");
    }
    for (int i = 0; i < BlockDev::Count() && i < 16; i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (!d || !d->present) continue;
        sapp(rep, cap, "disk "); sapp(rep, cap, d->name); sapp(rep, cap, " "); sapp(rep, cap, d->model);
        sapp(rep, cap, " lba="); sdec(rep, cap, d->capacity_lba); sapp(rep, cap, "\n");
    }
    // pci ids (bus 0..63 is enough for a laptop).
    for (uint32_t bus = 0; bus < 64; bus++)
        for (uint32_t dev = 0; dev < 32; dev++)
            for (uint32_t fn = 0; fn < 8; fn++) {
                uint32_t a = (1u << 31) | (bus << 16) | (dev << 11) | (fn << 8);
                uint32_t id = PCI::Read32Raw(a), cls = 0;
                if ((id & 0xFFFF) == 0xFFFF) { if (fn == 0) break; continue; }
                cls = PCI::Read32Raw(a | 8);
                sapp(rep, cap, "pci "); shex(rep, cap, bus, 2); sapp(rep, cap, ":"); shex(rep, cap, dev, 2);
                sapp(rep, cap, "."); shex(rep, cap, fn, 1); sapp(rep, cap, " ");
                shex(rep, cap, id & 0xFFFF, 4); sapp(rep, cap, ":"); shex(rep, cap, id >> 16, 4);
                sapp(rep, cap, " class "); shex(rep, cap, cls >> 8, 6); sapp(rep, cap, "\n");
            }
    // the last log lines, without anything that could carry a secret.
    sapp(rep, cap, "\nlog tail:\n");
    const char* log = SerialLogger::CaptureData();
    uint32_t len = SerialLogger::CaptureLen();
    uint32_t from = len > 8192 ? len - 8192 : 0;
    while (from < len && log[from] != '\n') from++;
    int n = 0; while (rep[n]) n++;
    uint32_t i = from;
    while (i < len && n < cap - 2) {
        uint32_t j = i;
        while (j < len && log[j] != '\n') j++;
        bool secret = false;
        for (uint32_t k = i; k + 3 < j; k++) {
            char a = log[k], b = log[k + 1], c = log[k + 2];
            if ((a == 'P' && b == 'S' && c == 'K') || (a == 'p' && b == 'a' && c == 's' && log[k + 3] == 's') ||
                (a == 'e' && b == 'n' && c == 'v' && log[k + 3] == '=')) { secret = true; break; }
        }
        if (!secret) for (uint32_t k = i; k <= j && k < len && n < cap - 2; k++) rep[n++] = log[k];
        i = j + 1;
    }
    rep[n] = 0;
    // KDIAG001.TXT .. KDIAG999.TXT: the first free name (new files only).
    char name83[12];
    int wr = -1;
    for (int num = 1; num < 1000 && wr != 0; num++) {
        const char* b = "KDIAG";
        for (int k = 0; k < 5; k++) name83[k] = b[k];
        name83[5] = (char)('0' + num / 100); name83[6] = (char)('0' + (num / 10) % 10); name83[7] = (char)('0' + num % 10);
        name83[8] = 'T'; name83[9] = 'X'; name83[10] = 'T'; name83[11] = 0;
        uint64_t sz = 0;
        if (DiskLog::StatRootFile(name83, &sz) == 0) continue;   // taken
        wr = DiskLog::WriteRootFile(name83, rep, (uint32_t)n);
        if (wr != 0 && wr != 7) break;
    }
    static char msg[96];
    msg[0] = 0;
    if (wr == 0) {
        sapp(msg, sizeof(msg), "Saved as ");
        char nice[13]; int p = 0;
        for (int k = 0; k < 8; k++) nice[p++] = name83[k];
        nice[p++] = '.'; nice[p++] = 'T'; nice[p++] = 'X'; nice[p++] = 'T'; nice[p] = 0;
        sapp(msg, sizeof(msg), nice);
        sapp(msg, sizeof(msg), " on the KURONO partition.");
        SerialLogger::Log("[recovery] diagnostics exported\r\n");
    } else {
        sapp(msg, sizeof(msg), "Could not write to the KURONO partition (");
        sapp(msg, sizeof(msg), DiskLog::RootFileMsg(wr));
        sapp(msg, sizeof(msg), ").");
    }
    message("Export diagnostics", msg);
}

// restore from a backup (system/kbackup.cpp). the same engine as Settings > Backup, run on this
// thread: Recovery has no worker. a plan is shown first and nothing is written until it is confirmed.
char g_rb_crumb[48];
void restore_progress(const KBackup::Status& s) {
    char t[200]; t[0] = 0;
    sapp(t, sizeof(t), s.label);
    sapp(t, sizeof(t), "   ");
    sdec(t, sizeof(t), (uint32_t)s.pct);
    sapp(t, sizeof(t), "%");
    RUi::Begin(g_rb_crumb);
    RUi::Para(t);
    RUi::Hint("Do not turn the power off");
}
void restore_busy(const char* crumb, const char* para) {
    sapp(g_rb_crumb, sizeof(g_rb_crumb), "");
    g_rb_crumb[0] = 0; sapp(g_rb_crumb, sizeof(g_rb_crumb), crumb);
    RUi::Begin(crumb);
    RUi::Para(para);
    RUi::Hint("Please wait");
}
void size_text(char* d, int cap, uint64_t b) {
    uint64_t mb = b >> 20, gb = mb >> 10;
    if (gb >= 10) { sdec(d, cap, (uint32_t)gb); sapp(d, cap, " GB"); }
    else if (gb >= 1) { sdec(d, cap, (uint32_t)gb); sapp(d, cap, "."); sdec(d, cap, (uint32_t)((mb % 1024) * 10 / 1024)); sapp(d, cap, " GB"); }
    else { sdec(d, cap, (uint32_t)mb); sapp(d, cap, " MB"); }
}
void page_restore() {
    if (!KBackup::Enabled()) { message("Restore from a backup", "Backups are turned off for this start (kurono.backup=0)."); return; }
    static KBackup::Target tg[KBackup::MAX_TARGETS];
    static KBackup::Plan plan;
    static char doc[4096];
    char why[200];
    KBackup::SetProgressHook(restore_progress);
    for (;;) {
        restore_busy("Restore from a backup", "Looking at the disks for a Kurono backup...");
        KBackup::RunSync(KBackup::OP_SCAN, -1, 0, why, sizeof(why));
        int n = KBackup::Targets(tg, KBackup::MAX_TARGETS);
        static RUi::Item items[KBackup::MAX_TARGETS + 1];
        static char lab[KBackup::MAX_TARGETS][64], sub[KBackup::MAX_TARGETS][96];
        static int idx[KBackup::MAX_TARGETS + 1];
        int k = 0;
        for (int i = 0; i < n; i++) {
            if (!tg[i].has_backup) continue;
            lab[k][0] = 0; sapp(lab[k], 64, tg[i].dev_name); sdec(lab[k], 64, (uint32_t)tg[i].part_no);
            sapp(lab[k], 64, "  "); sapp(lab[k], 64, tg[i].label[0] ? tg[i].label : "(no name)");
            sub[k][0] = 0; sapp(sub[k], 96, "Made "); sapp(sub[k], 96, tg[i].backup_when); sapp(sub[k], 96, ", "); size_text(sub[k], 96, tg[i].backup_bytes);
            items[k] = { lab[k], sub[k] }; idx[k] = i; k++;
        }
        items[k] = { "Look again", "Read the disks again" }; idx[k] = -1; k++;
        int c = menu("Restore from a backup",
                     k > 1 ? "Choose the backup to restore from. It is checked first; nothing is written until you confirm."
                           : "No Kurono backup was found. Plug in the disk that holds one and choose Look again.",
                     items, k);
        if (c < 0) break;
        if (idx[c] < 0) continue;
        restore_busy("Restore from a backup", "Checking the backup against its hashes. This reads all of it and can take a few minutes...");
        if (!KBackup::RunSync(KBackup::OP_INSPECT, idx[c], 0, why, sizeof(why))) { message("Restore from a backup", why); continue; }
        uint32_t opt = KBackup::F_RESTORE_DEFAULT;
        for (;;) {
            KBackup::GetPlan(opt, &plan);
            doc[0] = 0;
            for (int i = 0; i < plan.n_lines; i++) {
                char tag[2] = { (char)(plan.lines[i].sev >= 3 ? RUi::TAG_ERR : plan.lines[i].sev == 2 ? RUi::TAG_WARN : plan.lines[i].sev == 1 ? RUi::TAG_ACCENT : 0), 0 };
                if (tag[0]) sapp(doc, sizeof(doc), tag);
                sapp(doc, sizeof(doc), plan.lines[i].text);
                sapp(doc, sizeof(doc), "\n");
            }
            if (!view_doc("What a restore would do", "Read this first. Enter goes on to the choices, Esc goes back.", doc,
                          "Up and Down to scroll, Enter for the choices, Esc to go back")) break;
            static char l0[64], l1[64], l2[64], l3[64];
            l0[0] = l1[0] = l2[0] = l3[0] = 0;
            sapp(l0, 64, plan.has_guests ? ((opt & KBackup::F_GUESTS) ? "Linux disks: yes" : "Linux disks: no") : "Linux disks: none in the backup");
            sapp(l1, 64, plan.has_logins ? ((opt & KBackup::F_LOGINS) ? "Saved logins: yes" : "Saved logins: no") : "Saved logins: none in the backup");
            sapp(l2, 64, (opt & KBackup::F_KEEP_NEWER) ? "Files newer here: keep them" : "Files newer here: the backup wins");
            sapp(l3, 64, (opt & KBackup::F_INPLACE) ? "No room for a second copy: write over the old one" : "No room for a second copy: stop");
            RUi::Item ch[6] = {
                { plan.can_restore ? "Restore now" : "Restore now (not possible, see the plan)", plan.can_restore ? "Write the files, each one checked first" : "Fix the problem the plan names first" },
                { l0, nullptr }, { l1, nullptr }, { l2, nullptr }, { l3, nullptr }, { "Back", nullptr },
            };
            int s = menu("Restore from a backup", "Choose what to restore.", ch, 6);
            if (s < 0 || s == 5) break;
            if (s == 1) opt ^= KBackup::F_GUESTS;
            else if (s == 2) opt ^= KBackup::F_LOGINS;
            else if (s == 3) opt ^= KBackup::F_KEEP_NEWER;
            else if (s == 4) opt ^= KBackup::F_INPLACE;
            else if (s == 0 && plan.can_restore) {
                if (!confirm("Restore from a backup", "Files of this install that the backup replaces are put aside until the new copy is checked, so a stop in the middle puts them back on the next start.", "Restore now")) continue;
                restore_busy("Restore from a backup", "Restoring...");
                bool ok = KBackup::RunSync(KBackup::OP_RESTORE, -1, opt, why, sizeof(why));
                KBackup::Status st; KBackup::GetStatus(&st);
                if (ok) {
                    if (st.restart_needed) {
                        RUi::Item r[2] = { { "Restart now", "Your restored files are read when Kurono starts" }, { "Later", nullptr } };
                        if (menu("Restore from a backup", why, r, 2) == 0) reboot();
                    } else message("Restore from a backup", why);
                } else message("Restore from a backup", why);
                KBackup::SetProgressHook(nullptr);
                return;
            }
        }
    }
    KBackup::SetProgressHook(nullptr);
}

// the plain text menu: a loop guard, no rounded ui, only the KScreen Text grid on a
// blue screen, so it works when the full environment itself failed to come up.
bool init_once() {
    static bool done = false;
    if (done) return g_fb.addr != 0;
    done = true;
    if (!KernelPanic::GetFramebuffer(&g_fb.addr, &g_fb.pitch, &g_fb.width, &g_fb.height, &g_fb.bpp)) { g_fb.addr = 0; return false; }
    // the crash store and the driver policy file (KURONO partition only).
    KCrash::BootInit(true);
    KPanicLog::BootInit();   // KPANIC.LOG: the disklog worker that opens it does not run in this mode
    setup_input();
    return true;
}

// crashes and starts that failed again and again open the designed screen first; T and
// every other way in open the pages below.
void fault_first() {
    static char text[1200];
    describe_issue();
    text[0] = 0;
    static char rec[KPanicLog::SLOT_BYTES];
    const bool have = KPanicLog::Get(0, rec, sizeof(rec));
    // two starts that just did not reach the desktop leave no record; the newest one is then of something older
    const bool ours = have && (g_reason == 4 || g_issue[0]);
    sapp(text, sizeof(text), Describe(ours ? rec : nullptr, ours && has_ci(rec, "kind=FREEZE"), g_reason == 2 || g_reason == 4));
    if (g_reason != 7) {
        FaultScreen::Choice c = FaultScreen::Show(text, 0);
        Keyboard::SetCallback(key_cb);
        if (c == FaultScreen::TOOLS) { FaultScreen::Close(); return; }
        if (c == FaultScreen::RESTORE) {
            // the last kurono that worked: the version before when this one never reached the desktop
            BootCfg::State s;
            if (BootCfg::Read(&s) && s.previous[0] && !seq(s.current, s.last_good)) BootCfg::RequestPreviousOnce();
            clear_streaks();
            reboot();
        }
    }
    g_in_fault = true;
    page_startrep();        // ends in a restart
    g_in_fault = false;
}

}  // namespace

// the facts of the record, one to a line, nothing else. the smallest surface holds eight
// lines of 26 letters.
const char* Describe(const char* rec, bool freeze, bool failed_starts) {
    static char t[400], f[200];
    t[0] = 0;
    if (failed_starts) sapp(t, sizeof(t), "Start failed twice");
    else if (freeze) sapp(t, sizeof(t), "No response");
    else if (rec && rec_field(rec, "reason", f, sizeof(f))) {      // Divide-by-Zero (#DE) (stop 0x0, vector 0)
        char stop[16]; int n = 0; stop[0] = 0;
        for (int k = 0; f[k]; k++) if (starts(f + k, "stop 0x", 7)) {
            for (k += 5; n < 14 && f[k] && f[k] != ',' && f[k] != ')' && f[k] != ' '; k++) stop[n++] = f[k];
            stop[n] = 0;
            break;
        }
        for (int k = 0; f[k]; k++) if (f[k] == ' ' && f[k + 1] == '(') { f[k] = 0; break; }
        sapp(t, sizeof(t), f[0] ? f : "Panic");
        if (stop[0]) { sapp(t, sizeof(t), "\nStop "); sapp(t, sizeof(t), stop); }
    } else sapp(t, sizeof(t), "Panic, no record");
    if (!rec) return t;
    static const char* const rows[4][2] = { { "process", "\nProcess " }, { "cpu", "\nCPU " }, { "rip", "\nRIP " }, { "time", "\n" } };
    for (int r = 0; r < 4; r++) {
        if (!rec_field(rec, rows[r][0], f, sizeof(f)) || !f[0]) continue;
        if (r == 2) for (int k = 0; f[k]; k++) if (f[k] == ' ') f[k] = 0;                      // cs, rflags
        if (r == 3) {
            char* up = nullptr;
            for (int k = 0; f[k]; k++) if (starts(f + k, " uptime ", 8)) { f[k] = 0; up = f + k + 8; break; }
            sapp(t, sizeof(t), "\n"); sapp(t, sizeof(t), f);
            if (up && *up) { sapp(t, sizeof(t), "\nUptime "); sapp(t, sizeof(t), up); }
            continue;
        }
        sapp(t, sizeof(t), rows[r][1]); sapp(t, sizeof(t), f);
    }
    if (rec_field(rec, "build", f, sizeof(f)) && f[0]) { sapp(t, sizeof(t), "\nBuild "); sapp(t, sizeof(t), f); }
    return t;
}

[[noreturn]] void RunTextMenu(int reason) {
    BootCfg::SetRecoveryBoot(true);
    g_reason = reason;
    if (!init_once()) {
        SerialLogger::Log("[recovery] no framebuffer: staying in the cli\r\n");
        for (;;) __asm__ __volatile__("hlt");
    }
    SerialLogger::Log("[recovery] text menu, reason=");
    SerialLogger::LogDec(reason);
    SerialLogger::Log("\r\n");
    static const char* const names[6] = {
        "Start Kurono normally", "Safe start", "Start the previous version",
        "Try Recovery again", "Command prompt", "Restart",
    };
    int sel = 0;
    flush_keys();
    for (;;) {
        KScreen::Text t;
        KScreen::TextInit(t, g_fb, KScreen::BLUE_BG, KScreen::TEXT_FG);
        KScreen::TextClear(t);
        KScreen::TextPut(t, 2, 1, " KURONO ", true);
        int r = KScreen::TextWrap(t, 2, 3, reason == 5
            ? "Kurono Recovery could not start. Choose how to continue."
            : "Choose how to continue.", t.cols - 4);
        r += 1;
        for (int i = 0; i < 6; i++) {
            char line[64]; line[0] = 0;
            sapp(line, sizeof(line), " "); sdec(line, sizeof(line), (uint64_t)(i + 1)); sapp(line, sizeof(line), ". ");
            sapp(line, sizeof(line), names[i]); sapp(line, sizeof(line), " ");
            KScreen::TextPut(t, 2, r + i, line, i == sel);
        }
        KScreen::TextPut(t, 2, r + 7, "Up and Down to move, Enter to choose, or press a number.");
        after_draw();
        Key k = next_key();
        int pick = -1;
        if (k == K_UP) sel = (sel + 5) % 6;
        else if (k == K_DOWN) sel = (sel + 1) % 6;
        else if (k == K_ENTER) pick = sel;
        else if (k == K_CHAR && g_char >= '1' && g_char <= '6') pick = g_char - '1';
        if (pick < 0) continue;
        switch (pick) {
            case 0: clear_streaks(); reboot();
            case 1: clear_streaks(); BootCfg::RequestSafeStartOnce(); reboot();
            case 2: clear_streaks(); BootCfg::RequestPreviousOnce(); reboot();
            case 3: BootCfg::RequestRecoveryOnce(); reboot();
            case 4: terminal(); flush_keys(); break;
            case 5: reboot();
        }
    }
}

[[noreturn]] static void run_pages(int reason) {
    BootCfg::SetRecoveryBoot(true);   // a panic in here must not loop back into Recovery
    g_reason = reason;
    if (!init_once()) {
        SerialLogger::Log("[recovery] no framebuffer: staying in the cli\r\n");
        for (;;) __asm__ __volatile__("hlt");
    }
    SerialLogger::Log("[recovery] Kurono Recovery, reason=");
    SerialLogger::LogDec(reason);
    SerialLogger::Log("\r\n");
    char pg[24];
    cmd_word("kurono.recovery.page=", pg, sizeof(pg));
    if (reason == 5 || seq(pg, "text") || !RUi::Init(g_fb)) {
        if (reason != 5 && !seq(pg, "text")) SerialLogger::Log("[recovery] full ui unavailable: text menu\r\n");
        RunTextMenu(reason);
    }
    if (FaultScreen::On() && !pg[0] && (reason == 2 || reason == 4 || reason == 7)) { after_draw(); fault_first(); }
    const char* why = reason == 1 ? "You asked to start in Recovery."
                    : reason == 2 ? "Kurono could not start twice in a row."
                    : reason == 3 ? "R was held at power-on."
                    : reason == 4 ? "Kurono stopped twice in a row early after starting."
                    : reason == 6 ? "Chosen at start-up."
                    : "Choose an option.";
    if (pg[0] && !seq(pg, "home")) {
        // a page asked for on the command line opens at once; Esc goes home.
        RUi::Begin("Starting");
        after_draw();
        if (seq(pg, "startrep")) page_startrep();
        else if (seq(pg, "previous")) page_previous();
        else if (seq(pg, "safe")) page_safe();
        else if (seq(pg, "crashes")) page_records();
        else if (seq(pg, "disks")) page_disks();
        else if (seq(pg, "checkdata")) page_checkdata();
        else if (seq(pg, "prompt")) terminal();
        else if (seq(pg, "flags")) page_flags();
        else if (seq(pg, "reset")) page_reset();
        else if (seq(pg, "drivers")) page_drivers();
        else if (seq(pg, "export")) page_export();
        else if (seq(pg, "restore")) page_restore();
        else if (seq(pg, "uninstall")) page_uninstall();
    }
    for (;;) {
        describe_issue();
        static char fix_sub[96];
        fix_sub[0] = 0;
        sapp(fix_sub, sizeof(fix_sub), g_issue[0] ? g_issue : "Finds what stopped Kurono and fixes it");
        RUi::Item home[13] = {
            { "Startup Repair", fix_sub },
            { "Go back to the previous kernel", "Run the last version that reached the desktop" },
            { "Safe mode", "Start once with the smallest set of parts" },
            { "Crash reports", "What stopped, drivers, export diagnostics" },
            { "Disk check and repair", "Read only checks first, repairs after you confirm" },
            { "Check the data volume", "Read-only e2fsck on KURONO-DATA, repair after you confirm" },
            { "Command prompt", "Kernel shell and the rescue tools" },
            { "Boot flags", "Kernel flags for the next start only" },
            { "Restore from a backup", "Bring your files back from a Kurono backup" },
            { "Reset Kurono", "Reset settings, keep all your files" },
            { "Remove Kurono from the EFI partition", "Delete the shared EFI\\KURONO boot files and boot entry" },
            { "Continue to Kurono", "Start normally" },
            { "Restart", "Restart the computer" },
        };
        int c = menu("Home", why, home, 13);
        switch (c) {
            case 0: page_startrep(); break;
            case 1: page_previous(); break;
            case 2: page_safe(); break;
            case 3: page_records(); break;
            case 4: page_disks(); break;
            case 5: page_checkdata(); break;
            case 6: terminal(); break;
            case 7: page_flags(); break;
            case 8: page_restore(); break;
            case 9: page_reset(); break;
            case 10: page_uninstall(); break;
            case 11: clear_streaks(); reboot();
            case 12: reboot();
            default: break;
        }
    }
}

// the boot stack is 64 kb and the kernel's page tables lie right under it. repairing a
// partition table alone took 180 kb, so the pages get a stack of their own.
[[noreturn]] void Run(int reason) {
    constexpr uint64_t BYTES = 1024 * 1024;
    uint8_t* st = (uint8_t*)PMM::AllocBytes(BYTES);
    if (st) {
        SerialLogger::Log("[recovery] own stack, 1024 KB\r\n");
        __asm__ __volatile__("mov %0, %%rsp\n\txor %%ebp, %%ebp\n\tcall *%1\n\tud2"
                             : : "r"(st + BYTES), "r"(&run_pages), "D"((long)reason) : "memory");
        __builtin_unreachable();
    }
    run_pages(reason);
}

}  // namespace Recovery

// end of file.
