// terminal_r3.cpp: the terminal as a plain pty emulator on libkurono-ui.
// it opens /dev/ptmx through the linux abi, spawns a shell on the slave and draws the pty
// through the same Vt emulator and cell renderer the in-kernel terminal uses.
// the child is busybox sh when /system/bin/busybox exists, else this same program's --ksh
// mode, a small line shell that runs the kernel's built-in commands through /dev/kexec.
#include "../kui/kui.h"
#include "vt.h"
#include "term_select.h"
#include "../ui/emoji.h"
#include "../kui/kui_flags.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>

// the kss terminal chrome, the same defaults the in-kernel terminal resolves
static uint32_t T_BG     = 0xFF1B1B1D;
static uint32_t T_FG     = 0xFFF0F0F2;
static uint32_t T_CURSOR = 0xFF3498DB;
static uint32_t T_GRAY   = 0xFF9A9CA8;
static const int PAD_X = 8;
static const int PAD_Y = 6;

static int   CELL_W = 8;
static int   CELL_H = 20;
static float cell_pxh = 16.0f;
static bool  metrics_ready = false;
static int   metrics_scale = -1;

static void EnsureMetrics() {
    int scale = kui::CurrentTheme().ui_scale;
    if (metrics_ready && scale == metrics_scale) return;
    metrics_scale = scale;
    float base_pxh = 16.0f * (float)(scale > 0 ? scale : 100) / 100.0f;
    if (base_pxh < 8.0f) base_pxh = 16.0f;
    cell_pxh = base_pxh;
    for (int k = 0; k < 3; k++) {
        int m = kui::MeasureWidth(kui::Face::Mono, cell_pxh, "M");
        if (m <= 0 || m == 8) break;
        cell_pxh = cell_pxh * 8.0f / (float)m;
    }
    CELL_W = 8;
    CELL_H = (int)(base_pxh * 1.30f + 0.5f);
    if (CELL_W < 4) CELL_W = 4;
    if (CELL_H < 10) CELL_H = 10;
    metrics_ready = true;
}

// programs pick colours for a dark screen: on a light one they get darker until they read
static bool g_light_bg;
static int luma(uint32_t c) { return (int)(((c >> 16 & 255) * 77 + (c >> 8 & 255) * 150 + (c & 255) * 29) >> 8); }
static uint32_t Readable(uint32_t c, uint32_t bg) {
    if (g_light_bg && bg == T_BG) for (int i = 0; i < 12 && luma(c) > 95; i++) c = kui::Mix(c, 0xFF000000u, 36);
    return c;
}

static void TermDrawRun(kui::Canvas& c, int sx, int sy, const char* s, uint32_t fg, bool bold) {
    if (!s || !s[0]) return;
    uint32_t draw_fg = fg;
    if (bold && !g_light_bg) {
        uint32_t r = (fg >> 16) & 0xFF, g = (fg >> 8) & 0xFF, b = fg & 0xFF;
        r = r + 50 > 255 ? 255 : r + 50;
        g = g + 50 > 255 ? 255 : g + 50;
        b = b + 50 > 255 ? 255 : b + 50;
        draw_fg = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
    int gy = sy + (CELL_H - (int)cell_pxh) / 2;
    if (gy < sy) gy = sy;
    c.Text(sx, gy, kui::Face::Mono, cell_pxh, s, draw_fg);
    if (bold) c.Text(sx + 1, gy, kui::Face::Mono, cell_pxh, s, draw_fg);
}

// arms as "URDL" digits: 0 none, 1 light, 2 heavy, 3 double. covers u+2500..257f.
static const char* const BOX_MIXED[64] = {
    "0110","0210","0120","0220","0011","0012","0021","0022","1100","1200","2100","2200","1001","1002","2001","2002",
    "1110","1210","2110","1120","2120","2210","1220","2220","1011","1012","2011","1021","2021","2012","1022","2022",
    "0111","0112","0211","0212","0121","0122","0221","0222","1101","1102","1201","1202","2101","2102","2201","2202",
    "1111","1112","1211","1212","2111","1121","2121","2112","2211","1122","1221","2212","1222","2122","2221","2222"
};
static const char* const BOX_DBL[29] = {
    "0303","3030","0310","0130","0330","0013","0031","0033","1300","3100","3300","1003","3001","3003",
    "1310","3130","3330","1013","3031","3033","0313","0131","0333","1303","3101","3303","1313","3131","3333"
};

static bool BoxArms(unsigned int cp, const char** out) {
    static const char* const L = "0101"; static const char* const V = "1010";
    static const char* const HL = "0202"; static const char* const HV = "2020";
    if (cp >= 0x250C && cp <= 0x254B) { *out = BOX_MIXED[cp - 0x250C]; return true; }
    if (cp >= 0x2550 && cp <= 0x256C) { *out = BOX_DBL[cp - 0x2550]; return true; }
    switch (cp) {
    case 0x2500: case 0x2504: case 0x2508: case 0x254C: *out = L; return true;
    case 0x2501: case 0x2505: case 0x2509: case 0x254D: *out = HL; return true;
    case 0x2502: case 0x2506: case 0x250A: case 0x254E: *out = V; return true;
    case 0x2503: case 0x2507: case 0x250B: case 0x254F: *out = HV; return true;
    case 0x256D: *out = "0110"; return true;
    case 0x256E: *out = "0011"; return true;
    case 0x256F: *out = "1001"; return true;
    case 0x2570: *out = "1100"; return true;
    case 0x2574: *out = "0001"; return true;
    case 0x2575: *out = "1000"; return true;
    case 0x2576: *out = "0100"; return true;
    case 0x2577: *out = "0010"; return true;
    case 0x2578: *out = "0002"; return true;
    case 0x2579: *out = "2000"; return true;
    case 0x257A: *out = "0200"; return true;
    case 0x257B: *out = "0020"; return true;
    case 0x257C: *out = "0201"; return true;
    case 0x257D: *out = "1020"; return true;
    case 0x257E: *out = "0102"; return true;
    case 0x257F: *out = "2010"; return true;
    default: return false;
    }
}

static uint32_t BlendRGB(uint32_t a, uint32_t b, int num) {
    uint32_t r = (((a >> 16) & 255) * num + ((b >> 16) & 255) * (8 - num)) / 8;
    uint32_t g = (((a >> 8) & 255) * num + ((b >> 8) & 255) * (8 - num)) / 8;
    uint32_t bl = ((a & 255) * num + (b & 255) * (8 - num)) / 8;
    return 0xFF000000u | (r << 16) | (g << 8) | bl;
}

static bool DrawBlockGlyph(kui::Canvas& c, int x, int y, unsigned int cp, uint32_t fg, uint32_t bg) {
    const int W = CELL_W, H = CELL_H;
    if (cp >= 0x2580 && cp <= 0x259F) {
        if (cp == 0x2580) { c.FillRect(x, y, W, H / 2, fg); return true; }
        if (cp >= 0x2581 && cp <= 0x2588) { int h = H * (int)(cp - 0x2580) / 8; c.FillRect(x, y + H - h, W, h, fg); return true; }
        if (cp >= 0x2589 && cp <= 0x258F) { int w = W * (int)(0x2590 - cp) / 8; if (w < 1) w = 1; c.FillRect(x, y, w, H, fg); return true; }
        if (cp == 0x2590) { c.FillRect(x + W / 2, y, W - W / 2, H, fg); return true; }
        if (cp >= 0x2591 && cp <= 0x2593) { c.FillRect(x, y, W, H, BlendRGB(fg, bg, (int)(cp - 0x2590) * 2)); return true; }
        if (cp == 0x2594) { c.FillRect(x, y, W, H / 8 > 0 ? H / 8 : 1, fg); return true; }
        if (cp == 0x2595) { c.FillRect(x + W - W / 8 - 1, y, W / 8 + 1, H, fg); return true; }
        static const unsigned char Q[10] = { 4, 8, 1, 13, 9, 7, 11, 2, 6, 14 };   // ul=1 ur=2 ll=4 lr=8
        unsigned char m = Q[cp - 0x2596];
        int hw = W / 2, hh = H / 2;
        if (m & 1) c.FillRect(x, y, hw, hh, fg);
        if (m & 2) c.FillRect(x + hw, y, W - hw, hh, fg);
        if (m & 4) c.FillRect(x, y + hh, hw, H - hh, fg);
        if (m & 8) c.FillRect(x + hw, y + hh, W - hw, H - hh, fg);
        return true;
    }
    const char* a = nullptr;
    if (!(cp >= 0x2500 && cp <= 0x257F) || !BoxArms(cp, &a)) return false;
    int cxm = x + W / 2, cym = y + H / 2;
    for (int k = 0; k < 4; k++) {            // 0 up, 1 right, 2 down, 3 left
        int w = a[k] - '0';
        if (w == 0) continue;
        int t = (w == 2) ? 2 : 1;
        int offs[2] = { 0, 0 }; int cnt = 1;
        if (w == 3) { offs[0] = -2; offs[1] = 1; cnt = 2; t = 1; }
        for (int i = 0; i < cnt; i++) {
            int o = offs[i];
            if (k == 0 || k == 2) {
                int lx = cxm - (t > 1 ? 1 : 0) + o;
                int y0 = (k == 0) ? y : cym - 1, y1 = (k == 0) ? cym + 1 : y + H;
                c.FillRect(lx, y0, t, y1 - y0, fg);
            } else {
                int ly = cym - (t > 1 ? 1 : 0) + o;
                int x0 = (k == 3) ? x : cxm - 1, x1 = (k == 3) ? cxm + 1 : x + W;
                c.FillRect(x0, ly, x1 - x0, t, fg);
            }
        }
    }
    return true;
}

static int Utf8Enc(unsigned int cp, char* o) {
    if (cp < 0x80) { o[0] = (char)cp; o[1] = 0; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 63)); o[2] = 0; return 2; }
    if (cp < 0x10000) { o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 63)); o[2] = (char)(0x80 | (cp & 63)); o[3] = 0; return 3; }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 63)); o[2] = (char)(0x80 | ((cp >> 6) & 63)); o[3] = (char)(0x80 | (cp & 63)); o[4] = 0; return 4;
}

// the --ksh child: a line shell over the kernel's exec bridge

static volatile sig_atomic_t g_shell_int = 0;
static void shell_on_int(int) { g_shell_int = 1; }

// `terminal -e <cmd>` (kos term new <cmd>): the shell runs this line first, then stays interactive
static const char* g_first_cmd = nullptr;

static int ksh_run() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = shell_on_int;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    int kexec = open("/dev/kexec", O_RDWR);
    char cwd[256];
    if (chdir("/home/user") != 0) { /* stay where we started */ }
    if (!getcwd(cwd, sizeof(cwd))) { strcpy(cwd, "/"); }

    for (;;) {
        if (g_shell_int) { g_shell_int = 0; const char* nl = "\r\n"; if (write(1, nl, 2) < 0) {} }
        char prompt[320];
        int pn = snprintf(prompt, sizeof(prompt),
                          "\033[38;5;75m[kurono]\033[0m \033[92muser@kurono\033[0m:\033[96m%s\033[0m$ ", cwd);
        if (pn > 0 && write(1, prompt, (size_t)pn) < 0) {}
        char line[512];
        int n = 0, got = 0;
        bool pre = false;
        if (g_first_cmd) {   // shown after the prompt as if typed
            while (g_first_cmd[n] && n < (int)sizeof(line) - 1) { line[n] = g_first_cmd[n]; n++; }
            g_first_cmd = nullptr;
            got = 1;
            pre = true;
            if (write(1, line, (size_t)n) < 0 || write(1, "\r\n", 2) < 0) {}
        }
        while (!pre && n < (int)sizeof(line) - 1) {
            char ch;
            ssize_t r = read(0, &ch, 1);
            if (r < 0) {
                if (errno == EINTR) {
                    if (g_shell_int) { g_shell_int = 0; if (write(1, "\r\n", 2) < 0) {} n = 0; got = 1; break; }
                    continue;
                }
                break;
            }
            if (r == 0) return 0;
            got = 1;
            if (ch == '\n') break;
            if (ch == '\r') continue;
            line[n++] = ch;
        }
        line[n] = 0;
        if (!got) return 0;
        while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == ' ' || line[n - 1] == '\t')) line[--n] = 0;
        if (!line[0]) continue;
        if (!strcmp(line, "exit") || !strcmp(line, "logout")) return 0;
        if (!strcmp(line, "clear")) { if (write(1, "\033[2J\033[H", 7) < 0) {} continue; }
        if (!strcmp(line, "pwd")) {   // local: the kernel's pwd asks which backend to use
            if (write(1, cwd, strlen(cwd)) < 0) {}
            if (write(1, "\r\n", 2) < 0) {}
            continue;
        }
        if (!strncmp(line, "cd", 2) && (line[2] == 0 || line[2] == ' ')) {
            const char* p = line + 2;
            while (*p == ' ') p++;
            if (!*p) p = "/home/user";
            if (chdir(p) == 0) { if (!getcwd(cwd, sizeof(cwd))) { strcpy(cwd, "/"); } }
            else { const char* err = "cd: no such directory\r\n"; if (write(1, err, strlen(err)) < 0) {} }
            continue;
        }
        if (kexec < 0) {
            const char* msg = "kurono: the kernel command bridge (/dev/kexec) is not available\r\n";
            if (write(1, msg, strlen(msg)) < 0) {}
            continue;
        }
        int len = (int)strlen(line);
        if (write(kexec, line, (size_t)len) != len || write(kexec, "\n", 1) != 1) {
            const char* msg = "kurono: the command bridge refused the command\r\n";
            if (write(1, msg, strlen(msg)) < 0) {}
            continue;
        }
        char ob[256];
        for (;;) {
            ssize_t rr = read(kexec, ob, sizeof(ob));
            if (rr > 0) continue;
            if (rr < 0 && errno == EINTR) {
                if (g_shell_int) {
                    g_shell_int = 0;
                    const char* cancel = "!cancel\n";
                    if (write(kexec, cancel, strlen(cancel)) < 0) {}
                }
                continue;
            }
            break;
        }
    }
}

// the terminal app

#if defined(KUI_BACKEND_WAYLAND)
extern "C" uint64_t kui_r3_done_us();
#else
static inline uint64_t kui_r3_done_us() { return 0; }
#endif

namespace {

// kurono.term.stats=1: key to echo to present, and what output costs, on stderr
struct TermStats {
    uint64_t key_us = 0, echo_us = 0, commit_us = 0, pend_key = 0, t0 = 0, last_frame = 0;
    unsigned stale = 0, frames = 0, loops = 0;
    uint64_t bytes = 0, frame_sum = 0, frame_max = 0, drain_max = 0, gap_max = 0;
    void Flush(uint64_t now) {
        if (commit_us && kui_r3_done_us() >= commit_us) {
            fprintf(stderr, "[termstat] key present_us=%u\n", (unsigned)(kui_r3_done_us() - pend_key));
            commit_us = 0;
        }
        if (!t0) t0 = now;
        if (now - t0 < 1000000u) return;
        if (bytes > 4096 || frames > 8)
            fprintf(stderr, "[termstat] 1s bytes=%llu frames=%u frame_avg_us=%u frame_max_us=%u drain_max_us=%u frame_gap_max_us=%u drains=%u\n",
                    (unsigned long long)bytes, frames, frames ? (unsigned)(frame_sum / frames) : 0u, (unsigned)frame_max,
                    (unsigned)drain_max, (unsigned)gap_max, loops);
        t0 = now; bytes = frame_sum = frame_max = drain_max = gap_max = 0; frames = loops = 0;
    }
    void Frame(uint64_t a, uint64_t b) {
        uint64_t d = b - a;
        frames++; frame_sum += d;
        if (d > frame_max) frame_max = d;
        if (last_frame && b - last_frame < 200000 && b - last_frame > gap_max) gap_max = b - last_frame;
        last_frame = b;
        if (!key_us) return;
        if (!echo_us) { stale++; return; }
        fprintf(stderr, "[termstat] key echo_us=%u commit_us=%u stale_frames=%u frame_us=%u\n",
                (unsigned)(echo_us - key_us), (unsigned)(b - key_us), stale, (unsigned)d);
        pend_key = key_us; commit_us = b; key_us = 0;
    }
};

struct TermR3 : kui::AppHandler {
    // what is on screen, to repaint only the rows that changed. one extra column is not needed:
    // rows are compared over the visible columns only.
    VtCell* shown_ = nullptr;          // sized to the grid, zeroed when its shape changes
    int shown_cols_ = 0, shown_rows_ = 0;
    void ShownFit(int rows, int cols) {
        if (cols == shown_cols_ && rows <= shown_rows_) return;
        free(shown_);
        shown_rows_ = rows + 8; shown_cols_ = cols;
        shown_ = (VtCell*)calloc((size_t)shown_rows_ * (size_t)shown_cols_, sizeof(VtCell));
        if (!shown_) shown_rows_ = shown_cols_ = 0;
    }
    int shown_cr_ = 0, shown_cc_ = 0;
    bool shown_cur_ = false;
    uint32_t pushed_seen_ = 0;
    int master = -1;
    pid_t child = -1;
    bool exited = false;
    int exit_status = 0;
    Vt* vt = nullptr;
    int pty_off = 0;
    int last_w = 0, last_h = 0;
    int mouse_btn = 3;                 // the button we reported down, 3 = none
    int mouse_col = -1, mouse_row = -1;   // last reported cell, so motion is sent once per cell
    TermStats st_;
    bool stats_ = (kui_flags() & KF_STATS) != 0;
    TermSel::Sel   sel;                // the mouse selection
    TermSel::Paste paste;              // a paste on its way to the pty
    int menu_x = 0, menu_y = 0;        // the right-click menu
    uint32_t menu_t0 = 0;
    bool menu_on = false;
    int menu_hover = -1;

    ~TermR3() override {
        if (master >= 0) {
            kui::WatchFd(master, false);
            close(master);
            master = -1;
        }
        if (child > 0) {
            kill(child, SIGHUP);
            int st = 0;
            waitpid(child, &st, WNOHANG);
            child = -1;
        }
        free(shown_);
        paste.Drop();
        delete vt;
        vt = nullptr;
    }

    void SizeTo(int w, int h, int cols, int rows) {
        last_w = w; last_h = h;
        if (cols < 20) cols = 20; if (cols > VT_MAXC) cols = VT_MAXC;
        if (rows < 4) rows = 4;   if (rows > VT_MAXR) rows = VT_MAXR;
        if (!vt) vt = new Vt;
        if (!vt) return;
        if (!vt->Init(cols, rows, T_FG, T_BG)) { delete vt; vt = nullptr; return; }
        if (master >= 0) {
            struct winsize ws;
            memset(&ws, 0, sizeof(ws));
            ws.ws_row = (unsigned short)rows;
            ws.ws_col = (unsigned short)cols;
            ioctl(master, TIOCSWINSZ, &ws);
        }
    }

    bool Spawn(int cols, int rows) {
        master = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (master < 0) {
            kui::Log("terminal", "no /dev/ptmx");
            return false;
        }
        int unlock = 0;
        if (ioctl(master, TIOCSPTLCK, &unlock) < 0) {
            kui::Log("terminal", "unlockpt failed");
            close(master); master = -1;
            return false;
        }
        int ptn = -1;
        if (ioctl(master, TIOCGPTN, &ptn) < 0 || ptn < 0) {
            kui::Log("terminal", "TIOCGPTN failed");
            close(master); master = -1;
            return false;
        }
        char slave[32];
        snprintf(slave, sizeof(slave), "/dev/pts/%d", ptn);
        struct winsize ws;
        memset(&ws, 0, sizeof(ws));
        ws.ws_row = (unsigned short)rows;
        ws.ws_col = (unsigned short)cols;
        ioctl(master, TIOCSWINSZ, &ws);

        child = fork();
        if (child < 0) {
            kui::Log("terminal", "fork failed");
            close(master); master = -1;
            return false;
        }
        if (child == 0) {
            // the child owns the slave as its controlling tty and nothing else
            setsid();
            int sfd = open(slave, O_RDWR);
            if (sfd < 0) _exit(127);
            dup2(sfd, 0);
            dup2(sfd, 1);
            dup2(sfd, 2);
            if (sfd > 2) close(sfd);
            for (int fd = 3; fd < 256; fd++) close(fd);
            const char* envp[] = {
                "PATH=/system/bin:/usr/bin:/system/kbin", "HOME=/home/user", "USER=user",
                "TERM=xterm-256color", "SHELL=/bin/ksh", "XDG_RUNTIME_DIR=/system/run/user/1000",
                // the same prompt as the --ksh shell, so both look like kurono's terminal
                "PS1=\\[\\033[38;5;75m\\][kurono]\\[\\033[0m\\] \\[\\033[92m\\]user@kurono\\[\\033[0m\\]:\\[\\033[96m\\]\\w\\[\\033[0m\\]$ ",
                nullptr
            };
            if (chdir("/home/user") != 0) { /* stay in / */ }
            const char* av[] = { "sh", "-i", nullptr, nullptr };
            static char script[600];
            if (g_first_cmd && g_first_cmd[0]) {
                // the command, then the same interactive shell in its place (exec keeps $$)
                snprintf(script, sizeof(script), "%s\nexec sh -i", g_first_cmd);
                av[1] = "-c"; av[2] = script;
            }
            execve("/system/bin/busybox", (char* const*)av, (char* const*)envp);
            ksh_run();
            _exit(0);
        }
        if (!kui::WatchFd(master, true)) kui::Log("terminal", "no watch slot");
        return true;
    }

    void OnCreate(kui::Window& w) override {
        EnsureMetrics();
        kui::Size cs = w.ContentSize();
        int cols = (cs.w - 2 * PAD_X) / CELL_W;
        int rows = (cs.h - 2 * PAD_Y) / CELL_H;
        SizeTo(cs.w, cs.h, cols, rows);
        Spawn(vt ? vt->Cols() : 80, vt ? vt->Rows() : 24);
        w.Invalidate();
    }

    // a kernel swap (system/kswap.cpp SessionSave): the text with its colours, the folder and what comes
    // back by itself go to files with the number the kernel gave this window
    static const char* base(const char* p) { const char* b = p; for (; *p; p++) if (*p == '/') b = p + 1; return b; }
    // claude goes on in its own conversation. its options stay, what it was told at its start does not
    static bool again(const char* args, int n, char* out, size_t max) {
        const char* a[64]; int c = 0;
        for (int i = 0; i < n && c < 64; i += (int)strlen(args + i) + 1) a[c++] = args + i;
        auto is = [](const char* p) { const char* b = base(p); return !strcmp(b, "claude") || !strcmp(b, "claude-real"); };
        const int at = c > 0 && is(a[0]) ? 0 : c > 1 && is(a[1]) ? 1 : -1;
        if (at < 0) return false;
        const bool own = !strncmp(a[at], "/home/", 6) && !strchr(a[at], '\'') && strlen(a[at]) < 200;
        size_t o = (size_t)snprintf(out, max, own ? "'%s'" : "claude", a[at]);
        for (int i = at + 1; i < c && o < max - 300; i++) {
            if (!strcmp(a[i], "--dangerously-skip-permissions")) o += (size_t)snprintf(out + o, max - o, " %s", a[i]);
            else if (i + 1 < c && (!strcmp(a[i], "--model") || !strcmp(a[i], "--permission-mode") || !strcmp(a[i], "--effort"))) {
                bool plain = a[i + 1][0] != 0;
                for (const char* q = a[i + 1]; *q; q++) if (!isalnum((unsigned char)*q) && !strchr("-_.[]", *q)) plain = false;
                if (plain) o += (size_t)snprintf(out + o, max - o, " %s '%s'", a[i], a[i + 1]);
                i++;
            }
        }
        snprintf(out + o, max - o, " --continue 'The kernel of this machine was swapped while you worked. ~/.kurono/hotswap/last.txt says how it went. Go on where you left off.'");
        return true;
    }
    static void put_cells(FILE* f, const VtCell* row, int cols) {
        int end = cols;
        while (end > 0 && (row[end - 1].cp == 0 || row[end - 1].cp == ' ') && row[end - 1].bg == T_BG) end--;
        uint32_t fg = T_FG, bg = T_BG; uint8_t at = 0;
        for (int c = 0; c < end; c++) {
            const VtCell& x = row[c];
            const uint8_t xa = x.attr & ~VA_WRAP;
            if (x.fg != fg || x.bg != bg || xa != at) {
                fputs("\033[0", f);
                if (xa & VA_BOLD) fputs(";1", f);
                if (xa & VA_DIM) fputs(";2", f);
                if (xa & VA_ITALIC) fputs(";3", f);
                if (xa & VA_UNDER) fputs(";4", f);
                if (xa & VA_INVERSE) fputs(";7", f);
                if (x.fg != T_FG) fprintf(f, ";38;2;%u;%u;%u", (x.fg >> 16) & 255, (x.fg >> 8) & 255, x.fg & 255);
                if (x.bg != T_BG) fprintf(f, ";48;2;%u;%u;%u", (x.bg >> 16) & 255, (x.bg >> 8) & 255, x.bg & 255);
                fputs("m", f);
                fg = x.fg; bg = x.bg; at = xa;
            }
            if (x.cp == 0xFFFFFFFFu) continue;
            char u[72];
            if (x.cp < 0x20) { fputc(' ', f); continue; }
            Vt::CellUtf8(x.cp, u);
            fputs(u, f);
            if (Vt::Columns(x.cp) == 2 && !(x.cp & Vt::CLUSTER)) c++;
        }
        fputs(fg != T_FG || bg != T_BG || at ? "\033[0m\n" : "\n", f);
    }
    char later[1500] = "";              // for the shell, when it is ready
    uint32_t later_t0 = 0, later_out = 0;
    int later_timer = 0;                // only so that OnTick runs while the shell is quiet
    void TypeLater(int got) {
        if (!later[0] || master < 0) return;
        const uint32_t now = kui::NowMs();
        if (got > 0) later_out = now;
        if ((!later_out || now - later_out < 120) && now - later_t0 < 3000) return;
        if (write(master, later, strlen(later)) < 0) {}
        later[0] = 0;
        kui::StopTimer(later_timer);
    }
    // a program at work in here would be cut off. claude is not: it comes back
    bool CanLeave(char* why, int max) override {
        const pid_t fg = master >= 0 ? tcgetpgrp(master) : -1;
        if (fg <= 0 || fg == child || exited) return true;
        char p[64], args[1024], cmd[900];
        snprintf(p, sizeof(p), "/proc/%d/cmdline", (int)fg);
        const int fd = open(p, O_RDONLY);
        if (fd < 0) return true;
        const ssize_t n = read(fd, args, sizeof(args) - 1);
        close(fd);
        if (n <= 0) return true;
        args[n] = 0;
        if (again(args, (int)n, cmd, sizeof(cmd))) return true;
        snprintf(why, (size_t)max, "%.60s is running in a terminal", base(args));
        return false;
    }
    int SaveState(char*, int) override {
        char nr[16] = "0", p[160];
        int fd = open("/home/user/.cache/kurono/swap/terminal.req", O_RDONLY);
        if (fd >= 0) { ssize_t n = read(fd, nr, sizeof(nr) - 1); nr[n > 0 ? n : 0] = 0; close(fd); }
        if (!vt || !isdigit((unsigned char)nr[0])) return 0;
        snprintf(p, sizeof(p), "/home/user/.kurono/hotswap/term.%d.txt", atoi(nr));
        if (FILE* f = fopen(p, "w")) {
            for (int i = vt->HistCount() - 1; i >= 0; i--) if (const VtCell* r = vt->HistLine(i)) put_cells(f, r, vt->Cols());
            if (!vt->AltScreen()) for (int r = 0; r < vt->CurRow(); r++) put_cells(f, &vt->Cell(r, 0), vt->Cols());
            fclose(f);
        }
        char cwd[512] = "", cmd[900] = "", args[2048];
        const pid_t fg = master >= 0 ? tcgetpgrp(master) : -1;
        const pid_t look = fg > 0 ? fg : child;
        if (look > 0) {
            snprintf(p, sizeof(p), "/proc/%d/cwd", (int)look);
            ssize_t n = readlink(p, cwd, sizeof(cwd) - 1);
            cwd[n > 0 ? n : 0] = 0;
            snprintf(p, sizeof(p), "/proc/%d/cmdline", (int)look);
            fd = open(p, O_RDONLY);
            if (fd >= 0) { n = read(fd, args, sizeof(args) - 1); close(fd); if (n > 0) { args[n] = 0; again(args, (int)n, cmd, sizeof(cmd)); } }
        }
        snprintf(p, sizeof(p), "/home/user/.kurono/hotswap/term.%d.cmd", atoi(nr));
        if (FILE* f = fopen(p, "w")) { fprintf(f, "%s\n%s\n", cwd, cmd); fclose(f); }
        return 0;
    }
    void RestoreState(kui::Window& w, const char* state) override {
        if (!vt || !state || strncmp(state, "/home/user/.kurono/hotswap/term.", 32)) return;
        char p[200], line[1024];
        snprintf(p, sizeof(p), "%.150s.txt", state);
        if (FILE* f = fopen(p, "r")) {
            while (fgets(line, sizeof(line), f)) {
                size_t n = strlen(line);
                const bool nl = n && line[n - 1] == '\n';
                vt->Feed((const uint8_t*)line, (int)(nl ? n - 1 : n));
                if (nl) vt->Feed((const uint8_t*)"\r\n", 2);
            }
            fclose(f);
        }
        static const char back[] = "\033[0;2mThe kernel was swapped. This terminal came back.\033[0m\r\n";
        vt->Feed((const uint8_t*)back, (int)sizeof(back) - 1);
        char cwd[512] = "", cmd[900] = "";
        snprintf(p, sizeof(p), "%.150s.cmd", state);
        if (FILE* f = fopen(p, "r")) {
            if (fgets(cwd, sizeof(cwd), f)) cwd[strcspn(cwd, "\n")] = 0;
            if (fgets(cmd, sizeof(cmd), f)) cmd[strcspn(cmd, "\n")] = 0;
            fclose(f);
        }
        // typed into the new shell once it has shown its prompt, so the user sees what runs and can
        // stop it with ctrl c.
        int n = 0;
        if (cwd[0] == '/' && !strchr(cwd, '\'') && strcmp(cwd, "/home/user")) n = snprintf(later, sizeof(later), "cd '%s'\n", cwd);
        if (cmd[0] && n >= 0 && n < (int)sizeof(later)) snprintf(later + n, sizeof(later) - (size_t)n, "%s\n", cmd);
        later_t0 = kui::NowMs();
        if (later[0]) later_timer = kui::StartTimer(&w, 40, true);
        w.Invalidate();
    }

    int Drain() {
        if (!vt || master < 0) return 0;
        vt->Tick(kui::NowMs());           // releases a frame held by mode 2026 whose reset never came
        uint8_t buf[4096];
        int total = 0, n;
        // at most 3 ms of output per loop pass, so keys, ctrl+c and frames are served in a flood
        bool limit = !(kui_flags() & KF_NODRAINLIM);
        uint64_t d0 = (stats_ || limit) ? kui_us() : 0;
        while (total < (limit ? (1 << 24) : (1 << 18)) && (n = (int)read(master, buf, sizeof(buf))) > 0) {
            vt->Feed(buf, n);
            total += n;
            if (limit && kui_us() - d0 >= 3000) break;
        }
        uint8_t rep[256];
        int rn;
        while ((rn = vt->TakeReply(rep, sizeof(rep))) > 0) {
            if (write(master, rep, (size_t)rn) < 0) break;
        }
        // a program asked to copy (osc 52)
        uint32_t cn = 0; bool prim = false;
        if (char* t = vt->TakeCopy(&cn, &prim)) {
            if (prim) kui::Clipboard::SetPrimaryText(t); else kui::Clipboard::SetText(t);
            KernelHeap::Free(t);
        }
        uint32_t pushed = vt->Pushed();
        if (kui_flags() & KF_NOFOLLOW) { if (total > 0) pty_off = 0; }
        else if (vt->AltScreen()) pty_off = 0;
        else if (pty_off > 0) {        // reading old output: stay on the same lines while new ones arrive
            pty_off += (int)(pushed - pushed_seen_);
            if (pty_off > vt->HistCount()) pty_off = vt->HistCount();
        }
        pushed_seen_ = pushed;
        if (stats_) {
            uint64_t now = kui_us();
            if (total > 0) {
                st_.bytes += (unsigned)total; st_.loops++;
                if (now - d0 > st_.drain_max) st_.drain_max = now - d0;
                if (st_.key_us && !st_.echo_us) st_.echo_us = now;
            }
            st_.Flush(now);
        }
        return total;
    }

    void OnTick(kui::Window& w, uint32_t) override {
        if (master < 0) return;
        if (paste.Busy()) PumpPaste(w);
        int got = Drain();
        TypeLater(got);
        if (vt) vt->Tick(kui::NowMs());
        if (child > 0) {
            int st = 0;
            pid_t r = waitpid(child, &st, WNOHANG);
            if (r == child) {
                child = -1;
                exit_status = st;
                for (int i = 0; i < 4096 && Drain() > 0; i++) got = 1;   // all that is left
                exited = true;
                if (vt) {
                    char msg[96];
                    int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
                    int mn = snprintf(msg, sizeof(msg), "\r\n\033[90m[process completed (%d)]\033[0m\r\n", code);
                    if (mn > 0) vt->Feed((const uint8_t*)msg, mn);
                }
                w.Invalidate();
            }
        }
        if (!vt) return;
        if (kui_flags() & KF_ALLROWS) { if (vt->Dirty()) { vt->ClearDirty(); w.Invalidate(); } return; }
        if (got > 0 || vt->Dirty()) { vt->ClearDirty(); Changed(w); }
    }

    // invalidate the rows that differ from the screen, and the cursor's old and new row
    void Changed(kui::Window& w) {
        int rows = vt->Rows(), cols = vt->Cols(), ww = w.ContentSize().w;
        ShownFit(rows, cols);
        if (!shown_) { w.Invalidate(); return; }
        auto row_damage = [&](int r) { w.Invalidate(kui::Rect{ 0, PAD_Y + r * CELL_H - 2, ww, CELL_H + 4 }); };
        for (int r = 0; r < rows; r++) {
            const VtCell* row = RowPtr(r);
            if (row && memcmp(row, shown_ + r * shown_cols_, (size_t)cols * sizeof(VtCell))) row_damage(r);
        }
        int cr = vt->CurRow(), cc = vt->CurCol();
        bool on = vt->CursorVisible() && pty_off == 0;
        if (cr != shown_cr_ || cc != shown_cc_ || on != shown_cur_) {
            if (shown_cr_ < rows) row_damage(shown_cr_);
            row_damage(cr);
        }
    }

    int Scrollback() const {
        if (!vt) return 0;
        return vt->HistCount();
    }

    const VtCell* RowPtr(int r) {
        if (!vt) return nullptr;
        int off = pty_off;
        int hn = vt->HistCount();
        if (off > hn) off = hn;
        int v = hn - off + r;
        if (v < hn) return vt->HistLine(hn - 1 - v);
        return &vt->Cell(v - hn, 0);
    }

    void OnFrame(kui::Window& w, kui::Canvas& c, uint32_t) override {
        uint64_t f0 = stats_ ? kui_us() : 0;
        Paint(w, c);
        if (menu_on) {
            const uint32_t el = kui::NowMs() - menu_t0;
            const float t = el >= 140 ? 1.0f : kui::Ease(menu_t0, 0, 140);
            const char* items[MENU_N] = { sel.on ? "Copy" : "~Copy", kui::Clipboard::HasText() ? "Paste" : "~Paste", "Select All" };
            c.Menu(menu_x, menu_y, MENU_W, 4, MENU_ROW, items, MENU_N, menu_hover, t);
            if (el < 140) { w.Invalidate(); w.RequestAnimationFrame(); }
        }
        if (stats_) st_.Frame(f0, kui_us());
    }

    void Paint(kui::Window& w, kui::Canvas& c) {
        EnsureMetrics();
        T_CURSOR = kui::CurrentTheme().pal.accent;
        T_FG = 0xFFF0F0F2; T_BG = 0xFF1B1B1D;
        if (const kui::Theme& t = kui::CurrentTheme(); kui::Themed(t)) { T_BG = t.app.term_bg; T_FG = t.app.term_text; T_CURSOR = t.app.focus; }
        g_light_bg = luma(T_BG) > 140;
        if (!vt) { c.Clear(T_BG); return; }
        vt->SetDefaults(T_FG, T_BG);
        int cw = c.Width(), ch = c.Height();
        int cols = (cw - 2 * PAD_X) / CELL_W;
        int rows = (ch - 2 * PAD_Y) / CELL_H;
        if (cols < 20) cols = 20; if (cols > VT_MAXC) cols = VT_MAXC;
        if (rows < 4) rows = 4;   if (rows > VT_MAXR) rows = VT_MAXR;
        if (cols != vt->Cols() || rows != vt->Rows()) {
            vt->Resize(cols, rows);
            if (master >= 0) {
                struct winsize ws;
                memset(&ws, 0, sizeof(ws));
                ws.ws_row = (unsigned short)rows;
                ws.ws_col = (unsigned short)cols;
                ioctl(master, TIOCSWINSZ, &ws);
            }
        }
        cols = vt->Cols(); rows = vt->Rows();      // the old size when there was no memory for the new one
        int ox = PAD_X, oy = PAD_Y;
        c.Clear(T_BG);
        int hn = vt->HistCount();
        if (pty_off > hn) pty_off = hn;
        char run[VT_MAXC + 1];
        ShownFit(rows, cols);
        kui::Rect dm = c.Damage();
        for (int r = 0; r < rows; r++) {
            const VtCell* row = RowPtr(r);
            if (!row) continue;
            int sy = oy + r * CELL_H;
            // the neighbours of a damaged row are drawn too (clipped): their glyphs may reach into it
            if (sy + 2 * CELL_H <= dm.y || sy - CELL_H >= dm.y + dm.h) continue;
            if (shown_ && dm.y <= sy && dm.y + dm.h >= sy + CELL_H) memcpy(shown_ + r * shown_cols_, row, (size_t)cols * sizeof(VtCell));
            int col = 0;
            while (col < cols) {
                uint32_t bg = row[col].bg, fg = row[col].fg;
                if (row[col].attr & VA_INVERSE) bg = fg;
                if (bg == T_BG) { col++; continue; }
                int s = col;
                while (col < cols) {
                    uint32_t b2 = row[col].bg, f2 = row[col].fg;
                    if (row[col].attr & VA_INVERSE) b2 = f2;
                    if (b2 != bg) break;
                    col++;
                }
                c.FillRect(ox + s * CELL_W, sy, (col - s) * CELL_W, CELL_H, bg);
            }
            int s0, s1;
            if (TermSel::Span(sel, (int64_t)vt->Pushed() - pty_off + r, &s0, &s1) && s0 < cols) {
                if (s1 >= cols) s1 = cols - 1;
                c.RoundRect(ox + s0 * CELL_W, sy, (s1 - s0 + 1) * CELL_W, CELL_H, 0, T_CURSOR, 110);
            }
            col = 0;
            while (col < cols) {
                const VtCell& k = row[col];
                uint32_t cp = k.cp;
                if (cp == 0 || cp == ' ' || cp == 0xFFFFFFFFu || (k.attr & VA_HIDDEN)) { col++; continue; }
                uint32_t fg = k.fg, bg = k.bg;
                if (k.attr & VA_INVERSE) { uint32_t t = fg; fg = bg; bg = t; }
                if (k.attr & VA_DIM) fg = BlendRGB(fg, bg, 5);
                bool bold = (k.attr & VA_BOLD) != 0;
                if (cp < 0x80) {
                    int s = col, rb = 0;
                    while (col < cols && rb < VT_MAXC) {
                        const VtCell& q = row[col];
                        uint32_t f2 = q.fg, b2 = q.bg;
                        if (q.attr & VA_INVERSE) { uint32_t t = f2; f2 = b2; b2 = t; }
                        if (q.attr & VA_DIM) f2 = BlendRGB(f2, b2, 5);
                        if (q.cp == 0 || q.cp >= 0x80 || q.cp == ' ') break;
                        if (f2 != fg || ((q.attr & VA_BOLD) != 0) != bold) break;
                        run[rb++] = (char)q.cp; col++;
                    }
                    run[rb] = 0;
                    if (rb > 0) TermDrawRun(c, ox + s * CELL_W, sy, run, Readable(fg, bg), bold);
                    continue;
                }
                int x = ox + col * CELL_W;
                if (!DrawBlockGlyph(c, x, sy, cp, fg, bg)) {
                    char u[64];
                    Vt::CellUtf8(cp, u);
                    TermDrawRun(c, x, sy, u, Readable(fg, bg), bold);
                }
                col++;
            }
            for (int cc = 0; cc < cols; cc++) {
                uint8_t at = row[cc].attr;
                if (!(at & (VA_UNDER | VA_STRIKE))) continue;
                uint32_t fg = (at & VA_INVERSE) ? row[cc].bg : row[cc].fg;
                if (at & VA_UNDER) c.FillRect(ox + cc * CELL_W, sy + CELL_H - 3, CELL_W, 1, fg);
                if (at & VA_STRIKE) c.FillRect(ox + cc * CELL_W, sy + CELL_H / 2, CELL_W, 1, fg);
            }
        }
        shown_cr_ = vt->CurRow(); shown_cc_ = vt->CurCol(); shown_cur_ = vt->CursorVisible() && pty_off == 0;
        if (vt->CursorVisible() && pty_off == 0) {
            int r = vt->CurRow(), col = vt->CurCol();
            if (r >= 0 && r < rows && col >= 0 && col < cols) {
                int x = ox + col * CELL_W, y = oy + r * CELL_H;
                if (w.Focused()) {
                    const bool wide = col + 1 < vt->Cols() && vt->Cell(r, col + 1).cp == 0xFFFFFFFFu;
                    c.FillRect(x, y, wide ? 2 * CELL_W : CELL_W, CELL_H, T_CURSOR);
                    const VtCell& k = vt->Cell(r, col);
                    if (k.cp > ' ' && k.cp != 0xFFFFFFFFu) {
                        if (k.cp < 0x80) { char s[2] = { (char)k.cp, 0 }; TermDrawRun(c, x, y, s, T_BG, (k.attr & VA_BOLD) != 0); }
                        else if (!DrawBlockGlyph(c, x, y, k.cp, T_BG, T_CURSOR)) { char u[64]; Vt::CellUtf8(k.cp, u); TermDrawRun(c, x, y, u, T_BG, false); }
                    }
                } else {
                    c.FillRect(x, y, CELL_W, 1, T_CURSOR);
                    c.FillRect(x, y + CELL_H - 1, CELL_W, 1, T_CURSOR);
                    c.FillRect(x, y, 1, CELL_H, T_CURSOR);
                    c.FillRect(x + CELL_W - 1, y, 1, CELL_H, T_CURSOR);
                }
            }
        }
    }

    // write bytes to the pty, whole or not at all
    void SendBytes(const uint8_t* o, int n) {
        if (n > 0 && master >= 0) { ssize_t wr = write(master, o, (size_t)n); (void)wr; }
    }

    void CellOf(int x, int y, int* col, int* row) {
        int c = (x - PAD_X) / CELL_W, r = (y - PAD_Y) / CELL_H;
        if (x < PAD_X) c = 0;
        if (y < PAD_Y) r = 0;
        if (vt) {
            if (c > vt->Cols() - 1) c = vt->Cols() - 1;
            if (r > vt->Rows() - 1) r = vt->Rows() - 1;
        }
        if (c < 0) c = 0;
        if (r < 0) r = 0;
        *col = c; *row = r;
    }

    static int MouseBtn(kui::Button b) {
        return b == kui::Button::Left ? 0 : (b == kui::Button::Middle ? 1 : (b == kui::Button::Right ? 2 : 3));
    }

    // selection lines count every line that ever scrolled off, so they stay with their text
    static int SelRow(void* ctx, int64_t line, uint32_t* cp, int max, bool* wrapped) {
        Vt* v = ((TermR3*)ctx)->vt;
        *wrapped = false;
        if (!v) return -1;
        const int hn = v->HistCount();
        const int64_t i = line - ((int64_t)v->Pushed() - hn);
        if (i < 0 || i >= hn + v->Rows()) return -1;
        const VtCell* row = i < hn ? v->HistLine(hn - 1 - (int)i) : &v->Cell((int)i - hn, 0);
        if (!row) return -1;
        const int n = v->Cols() < max ? v->Cols() : max;
        for (int c = 0; c < n; c++) cp[c] = row[c].cp;
        *wrapped = (row[n - 1].attr & VA_WRAP) != 0;
        return n;
    }

    void CopySel(bool primary) {
        char* t = TermSel::Text(sel, this, SelRow);
        if (!t) return;
        if (primary) kui::Clipboard::SetPrimaryText(t); else kui::Clipboard::SetText(t);
        KernelHeap::Free(t);
    }

    // fed as the program reads, so a megabyte arrives whole and the window stays live
    void PumpPaste(kui::Window& w) {
        for (int k = 0; k < 64 && paste.Busy() && master >= 0; k++) {
            uint32_t n = paste.Left();
            if (n > 1024) n = 1024;
            const ssize_t wr = write(master, paste.Next(), n);
            if (wr <= 0) break;
            paste.Took((uint32_t)wr);
        }
        if (paste.Busy()) w.RequestFrameAt(kui::NowMs() + 2);
    }
    void Paste(kui::Window& w, const char* s) {
        if (!vt || master < 0 || !s) return;
        paste.Set(s, (uint32_t)strlen(s), vt->BracketedPaste());
        pty_off = 0;
        PumpPaste(w);
    }

    static const int MENU_W = 180, MENU_ROW = 28, MENU_N = 3;
    void OpenMenu(kui::Window& w, int x, int y) {
        kui::Size cs = w.ContentSize();
        menu_x = x + MENU_W > cs.w ? cs.w - MENU_W : x;
        menu_y = y + MENU_N * MENU_ROW + 8 > cs.h ? cs.h - MENU_N * MENU_ROW - 8 : y;
        if (menu_x < 0) menu_x = 0;
        if (menu_y < 0) menu_y = 0;
        menu_on = true; menu_hover = -1; menu_t0 = kui::NowMs();
        w.Invalidate();
    }
    int MenuRow(int x, int y) const {
        if (x < menu_x || x >= menu_x + MENU_W || y < menu_y + 4) return -1;
        const int i = (y - menu_y - 4) / MENU_ROW;
        return i < MENU_N ? i : -1;
    }
    void MenuPick(kui::Window& w, int i) {
        if (i == 0) CopySel(false);
        else if (i == 1) Paste(w, kui::Clipboard::GetText());
        else if (i == 2 && vt) {
            TermSel::SelectAll(sel, this, SelRow, (int64_t)vt->Pushed() - vt->HistCount(), (int64_t)vt->Pushed() + vt->Rows() - 1);
            CopySel(true);
        }
    }

    // the menu and the selection take the pointer first; true when the event is used up
    bool Pointer(kui::Window& w, const kui::Event& e) {
        using kui::EventType;
        if (menu_on) {
            if (e.type == EventType::PointerMove) {
                const int h = MenuRow(e.x, e.y);
                if (h != menu_hover) { menu_hover = h; w.Invalidate(); }
                return true;
            }
            if (e.type == EventType::PointerDown) {
                const int i = MenuRow(e.x, e.y);
                menu_on = false;
                if (i >= 0 && e.button != kui::Button::Middle) MenuPick(w, i);
                w.Invalidate();
                return true;
            }
            if (e.type == EventType::PointerUp || e.type == EventType::Click) return true;
        }
        if (!vt) return false;
        const bool shift = (e.mods & kui::M_SHIFT) != 0;
        if (vt->MouseMode() && !shift && !sel.dragging) return false;    // the program has the mouse
        int col, row;
        CellOf(e.x, e.y, &col, &row);
        const int64_t line = (int64_t)vt->Pushed() - pty_off + row;
        if (e.type == EventType::PointerDown) {
            if (e.button == kui::Button::Left) {
                TermSel::Press(sel, this, SelRow, line, col, kui::NowMs(), shift);
                w.Invalidate();
                return true;
            }
            if (e.button == kui::Button::Middle) { Paste(w, kui::Clipboard::GetPrimaryText()); w.Invalidate(); return true; }
            if (e.button == kui::Button::Right) { OpenMenu(w, e.x, e.y); return true; }
            return false;
        }
        if (e.type == EventType::PointerMove && sel.dragging) {
            // past the top or bottom edge the view follows
            if (e.y < PAD_Y && pty_off < vt->HistCount()) pty_off++;
            else if (e.y >= PAD_Y + vt->Rows() * CELL_H && pty_off > 0) pty_off--;
            if (TermSel::Drag(sel, this, SelRow, (int64_t)vt->Pushed() - pty_off + row, col)) w.Invalidate();
            return true;
        }
        if (e.type == EventType::PointerUp && sel.dragging && e.button == kui::Button::Left) {
            // the release is where the drag ends, whatever motion was folded into it
            if (TermSel::Drag(sel, this, SelRow, line, col)) w.Invalidate();
            if (sel.on) CopySel(true);
            sel.dragging = false;
            return true;
        }
        return false;
    }

    bool OnEvent(kui::Window& w, const kui::Event& e) override {
        using kui::EventType;
        if (e.type == EventType::Resize) {
            int cols = (e.w - 2 * PAD_X) / CELL_W;
            int rows = (e.h - 2 * PAD_Y) / CELL_H;
            if (cols < 20) cols = 20; if (cols > VT_MAXC) cols = VT_MAXC;
            if (rows < 4) rows = 4;   if (rows > VT_MAXR) rows = VT_MAXR;
            if (vt && (cols != vt->Cols() || rows != vt->Rows())) {
                vt->Resize(cols, rows);
                if (master >= 0) {
                    struct winsize ws;
                    memset(&ws, 0, sizeof(ws));
                    ws.ws_row = (unsigned short)rows;
                    ws.ws_col = (unsigned short)cols;
                    ioctl(master, TIOCSWINSZ, &ws);
                }
            }
            pty_off = 0;
            return true;
        }
        if ((e.type == EventType::PointerDown || e.type == EventType::PointerUp || e.type == EventType::PointerMove ||
             e.type == EventType::Click) && Pointer(w, e)) return false;
        // mouse reporting: an app that turned a mouse mode on gets the pointer, shift keeps it local
        if (e.type == EventType::PointerDown || e.type == EventType::PointerUp || e.type == EventType::PointerMove) {
            if (!vt || master < 0 || !vt->MouseMode()) { mouse_btn = 3; return false; }
            bool local = (e.mods & kui::M_SHIFT) != 0;
            int col, row;
            CellOf(e.x, e.y, &col, &row);
            uint8_t o[32];
            int n = 0;
            if (e.type == EventType::PointerDown) {
                int b = MouseBtn(e.button);
                if (local || b > 2) return false;
                mouse_btn = b; mouse_col = col; mouse_row = row;
                n = vt->EncodeMouse(o, sizeof(o), VMK_PRESS, b, e.mods, col, row);
            } else if (e.type == EventType::PointerUp) {
                int b = MouseBtn(e.button);
                if (mouse_btn > 2 || b != mouse_btn) return false;
                mouse_btn = 3;
                n = vt->EncodeMouse(o, sizeof(o), VMK_RELEASE, b, e.mods, col, row);
            } else {
                if (local || (col == mouse_col && row == mouse_row)) return false;
                mouse_col = col; mouse_row = row;
                n = vt->EncodeMouse(o, sizeof(o), VMK_MOVE, mouse_btn, e.mods, col, row);
            }
            SendBytes(o, n);
            return false;
        }
        if (e.type == EventType::Focus || e.type == EventType::Blur) {
            if (vt && master >= 0) {
                uint8_t o[8];
                SendBytes(o, vt->EncodeFocus(o, e.type == EventType::Focus));
            }
            if (e.type == EventType::Blur) mouse_btn = 3;
            return true;                                   // the cursor changes between solid and hollow
        }
        if (e.type == EventType::Scroll) {
            int d = e.scroll_steps;
            if (d == 0 && e.finger) return false;          // the pad: a notch is not full yet
            if (d == 0) d = e.dy > 0 ? 1 : (e.dy < 0 ? -1 : 0);
            if (!vt) return false;
            if (vt->MouseMode() && master >= 0 && !(e.mods & kui::M_SHIFT)) {
                // the wheel goes to the app: one report per notch, up = 64, down = 65
                int col, row;
                CellOf(e.x, e.y, &col, &row);
                int cnt = d < 0 ? -d : d;
                if (cnt > 8) cnt = 8;
                for (int i = 0; i < cnt; i++) {
                    uint8_t o[32];
                    // d > 0 is wheel up (the kui Scroll sign), so button 0 = 64
                    SendBytes(o, vt->EncodeMouse(o, sizeof(o), VMK_WHEEL, d > 0 ? 0 : 1, e.mods, col, row));
                }
                return false;
            }
            if (d > 0) pty_off += d * 3; else if (d < 0) pty_off += d * 3;
            if (pty_off < 0) pty_off = 0;
            if (pty_off > vt->HistCount()) pty_off = vt->HistCount();
            return true;
        }
        if (e.type != EventType::KeyDown) return false;
        bool shift = (e.mods & kui::M_SHIFT) != 0;
        bool ctrl  = (e.mods & kui::M_CTRL) != 0;
        bool alt   = (e.mods & kui::M_ALT) != 0;
        int key = e.key;
        if (key == kui::K_SHIFT || key == kui::K_CTRL || key == kui::K_ALT || key == kui::K_SUPER) return false;
        if (ctrl && alt && key == 'm') { w.SetMaximized(!w.Maximized()); return true; }
        if (shift && !ctrl && !alt && (key == kui::K_PGUP || key == kui::K_PGDN)) {
            if (!vt) return false;
            pty_off += key == kui::K_PGUP ? 10 : -10;
            if (pty_off < 0) pty_off = 0;
            if (pty_off > vt->HistCount()) pty_off = vt->HistCount();
            return true;
        }
        if (menu_on) { menu_on = false; w.Invalidate(); if (key == kui::K_ESC) return true; }
        if ((ctrl && shift && (key == 'V' || key == 'v')) || (shift && !ctrl && !alt && key == kui::K_INS)) {
            Paste(w, kui::Clipboard::GetText());
            return true;
        }
        // ctrl+c copies a selection; with none it is still the interrupt
        const bool ckey = key == 'c' || key == 'C' || key == 3;
        if (ctrl && !alt && (ckey || (!shift && key == kui::K_INS))) {
            if (sel.on) { CopySel(false); if (!shift) TermSel::Clear(sel); w.Invalidate(); return true; }
            if (shift || key == kui::K_INS) return true;
            paste.Drop();                      // an interrupt ends a paste in flight
        }
        if (sel.on) { TermSel::Clear(sel); w.Invalidate(); }
        // another terminal window: a new process with its own pty and shell (the desktop starts it)
        if (ctrl && shift && !alt && (key == 'N' || key == 'n')) {
            if (!kui::Launch::AppNew("terminal")) kui::Log("terminal", "the desktop refused a new window");
            return false;
        }
        if (stats_ && ctrl && (key == 'c' || key == 'C')) fprintf(stderr, "[termstat] ctrlc\n");
        if (master < 0 || !vt) return false;
        bool was_scrolled = pty_off != 0;
        pty_off = 0;
        uint8_t o[64];
        int n = 0;
        int vm = (shift ? VM_SHIFT : 0) | (alt ? VM_ALT : 0) | (ctrl ? VM_CTRL : 0);
        int vk = 0;
        switch (key) {
        case kui::K_UP:    vk = VK_UP; break;
        case kui::K_DOWN:  vk = VK_DOWN; break;
        case kui::K_RIGHT: vk = VK_RIGHT; break;
        case kui::K_LEFT:  vk = VK_LEFT; break;
        case kui::K_HOME:  vk = VK_HOME; break;
        case kui::K_END:   vk = VK_END; break;
        case kui::K_INS:   vk = VK_INS; break;
        case kui::K_DEL:   vk = VK_DEL; break;
        case kui::K_PGUP:  vk = VK_PGUP; break;
        case kui::K_PGDN:  vk = VK_PGDN; break;
        case kui::K_ENTER: vk = VK_ENTER; break;
        case kui::K_BS: case kui::K_DEL_ASCII: vk = VK_BS; break;
        case kui::K_TAB:   vk = VK_TAB; break;
        case kui::K_BTAB:  vk = VK_BTAB; break;
        case kui::K_ESC:   vk = VK_ESC; break;
        default:
            if (key >= kui::K_F1 && key < kui::K_F1 + 12) vk = VK_F1 + (key - kui::K_F1);
            break;
        }
        if (vk) {
            n = vt->EncodeKey(o, vk, vm);
        } else {
            // a printable: the whole utf-8 text when there is one, else the key code
            if (!ctrl && e.text[0] && (unsigned char)e.text[0] >= 0x80) {
                if (alt) o[n++] = 0x1B;
                for (int i = 0; i < 7 && e.text[i] && n < 60; i++) o[n++] = (uint8_t)e.text[i];
            } else {
                char ch = e.text[0] ? e.text[0] : ((key >= 32 && key < 127) ? (char)key : 0);
                if (!ch) return was_scrolled;
                n = vt->EncodeChar(o, (unsigned char)ch, vm);
                if (n == 0) return was_scrolled;
            }
        }
        if (n > 0) {
            if (stats_ && !st_.key_us) { st_.key_us = kui_us(); st_.echo_us = 0; st_.stale = 0; }
            ssize_t wr = write(master, o, (size_t)n);
            (void)wr;
        }
        // nothing on screen changes until the program answers: a frame now would show the old text and
        // hold the echo back until the next present. only a jump back from the scrollback paints.
        return was_scrolled || (kui_flags() & KF_KEYFRAME);
    }
};

kui::AppHandler* MakeTerm() {
    kui::FontsReady();                     // registers how to read the emoji pack
    Vt::SetClusters(Emoji::Present());   // one cell per code point when there are no pictures
    return new TermR3;
}

const kui::WindowSpec kTermSpec = {
    "Terminal", "terminal", 660, 432, 420, 240, -1, -1, true, true, 0, -1
};

}  // namespace

#if defined(KUI_BACKEND_WAYLAND)
int main(int argc, char** argv) {
    if (argc > 1 && argv[1] && !strcmp(argv[1], "--ksh")) return ksh_run();
    if (argc > 2 && argv[1] && !strcmp(argv[1], "-e") && argv[2] && argv[2][0]) g_first_cmd = argv[2];
    return kui::Run(kTermSpec, MakeTerm);
}
#else
int kui_launch_terminal() { return kui::Run(kTermSpec, MakeTerm); }
#endif

// end of file.
