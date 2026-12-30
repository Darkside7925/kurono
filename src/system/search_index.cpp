
#include "search_index.h"
#include "ui_config.h"
#include "kos.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"   // mount-aware tree removal for /home
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/cpu_detect.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../packages/pkgmgr.h"
#include "../kernel/heap.h"

namespace SearchIndex {
namespace {

const int kMaxPages      = 32;
const int kMaxItems      = 128;
const int kMaxApps       = 64;
const int kMaxRecents    = 12;
const int kMaxCand       = 12;      // candidates per group before the caller's cap
const int kMaxFileDepth  = 8;
const int kListBatch     = 4;   // recursive: entries are 272 bytes on the stack

const char* const kRecentPath = "/etc/kurono/search_recents";

struct PageRec {
    bool used;
    char id[24];
    char title[48];
    char kw[120];
};

struct ItemRec {
    bool used;
    char page[24];
    char label[48];
    char kw[96];
};

struct AppRec {
    bool used;
    char title[48];
    char cmd[40];
    char kw[96];
};

struct FileRec {
    char name[64];
    char path[160];
};

struct RecentRec {
    uint8_t  cat;
    uint8_t  act;
    uint32_t key;
    char     title[64];
    char     sub[96];
    char     payload[160];
};

struct BuiltinApp { const char* title; const char* cmd; const char* kw; };

// the launchers the dock and start menu offer. keep this list in sync with
// desktop.cpp. browser is Firefox, started through LaunchBrowser.
const BuiltinApp kBuiltinApps[] = {
    { "Terminal",      "terminal",    "shell console command prompt bash" },
    { "Files",         "files",       "file manager browser explorer folders documents" },
    { "Calculator",    "calculator",  "math numbers arithmetic calc" },
    { "Text Editor",   "texteditor",  "editor notepad text write code" },
    { "Settings",      "settings",    "preferences control panel configuration system" },
    { "Firefox",       "browser",     "web internet browser www http firefox" },
    { "Media Player",  "mediaplayer", "music video audio play songs movies media" },
    { "Camera",        "camera",      "photo picture video record webcam selfie" },
    { "Debug Mode",    "debugmode",   "test tests debug results check log run" },
    { "Task Manager",  "taskmgr",     "processes tasks cpu memory kill monitor" },
    { "Alpine",        "alpine",      "linux virtual machine vm guest alpine terminal" },
};
const int kBuiltinAppN = (int)(sizeof(kBuiltinApps) / sizeof(kBuiltinApps[0]));

Spinlock g_lock;

PageRec  g_pages[kMaxPages];   static int g_page_n;
ItemRec  g_items[kMaxItems];   static int g_item_n;
AppRec   g_apps[kMaxApps];     static int g_app_n;
// extra apps the ui registered (RegisterApp): kept apart so a worker rescan
// rebuilds g_apps from builtins + installed + these without losing them.
AppRec   g_reg_apps[kMaxApps]; static int g_reg_app_n;
RecentRec g_recents[kMaxRecents]; static volatile int g_recent_n;

FileRec* g_files[2];           static int g_files_n[2]; static int g_files_cap; static int g_live;
static bool g_ready;
static int  g_bytes;
static bool g_enabled = true;

static volatile bool g_rescan_req;
static volatile bool g_recents_dirty;

static bool g_test_pending;
static char g_test_mode[8];

// small string/value helpers (freestanding: no libc)

int slen(const char* s) { int n = 0; if (s) while (s[n]) n++; return n; }

void scpy(char* d, const char* s, int cap) {
    int i = 0;
    if (cap <= 0) return;
    if (s) while (s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

void scat(char* d, const char* s, int cap) {
    int i = slen(d);
    if (i >= cap - 1) return;
    scpy(d + i, s, cap - i);
}

bool seq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

char lower_c(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

void lower_copy(char* d, const char* s, int cap) {
    int i = 0;
    if (cap <= 0) return;
    if (s) while (s[i] && i < cap - 1) { d[i] = lower_c(s[i]); i++; }
    d[i] = 0;
}

bool starts_with(const char* s, const char* p) {
    while (*p) { if (lower_c(*s) != lower_c(*p)) return false; s++; p++; }
    return true;
}

bool contains_word(const char* hay, const char* word) {
    if (!hay || !word || !*word) return false;
    int wl = slen(word);
    for (int i = 0; hay[i]; i++) {
        int j = 0;
        while (j < wl && hay[i + j] && lower_c(hay[i + j]) == lower_c(word[j])) j++;
        if (j == wl) return true;
    }
    return false;
}

uint32_t hash_text(uint32_t seed, const char* s) {
    uint32_t h = 2166136261u ^ seed;
    while (s && *s) { h ^= (uint8_t)lower_c(*s++); h *= 16777619u; }
    return h;
}

uint32_t key_for(uint8_t cat, const char* payload) {
    // 31 bits: the recents file stores the key as a signed decimal, so it must
    // survive the round trip.
    return hash_text(0x9E3779B9u ^ (uint32_t)cat, payload ? payload : "") & 0x7FFFFFFFu;
}

void num_to_str(char* out, int cap, int v) {
    char rev[12]; int n = 0;
    long long x = v;
    if (x < 0) { if (cap > 1) out[0] = '-'; num_to_str(out + (cap > 1 ? 1 : 0), cap - (cap > 1 ? 1 : 0), (int)(-x)); return; }
    if (x == 0) { scpy(out, "0", cap); return; }
    while (x > 0 && n < 11) { rev[n++] = (char)('0' + (int)(x % 10)); x /= 10; }
    int p = 0;
    while (n > 0 && p < cap - 1) out[p++] = rev[--n];
    out[p] = 0;
}

void log_line(const char* tag, const char* s) {
    SerialLogger::Log(tag); SerialLogger::Log(s ? s : ""); SerialLogger::Log("\r\n");
}

int atoi_simple(const char* s) {
    int v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

// number formatting

int fmt_double(double v, char* out, int cap) {
    if (cap <= 0) return 0;
    out[0] = 0;
    if (!(v == v)) return 0;                 // NaN
    if (v > 1e15 || v < -1e15) return 0;     // too large to be useful
    int p = 0;
    if (v < 0) { if (p < cap - 1) out[p++] = '-'; v = -v; }
    unsigned long long ip = (unsigned long long)v;
    double frac = v - (double)ip;
    char rev[24]; int n = 0;
    if (ip == 0) rev[n++] = '0';
    while (ip > 0 && n < 23) { rev[n++] = (char)('0' + (int)(ip % 10)); ip /= 10; }
    while (n > 0 && p < cap - 1) out[p++] = rev[--n];
    // six decimals, trimmed
    char fr[8];
    int fi = 0;
    for (int i = 0; i < 6; i++) { frac *= 10.0; int d = (int)frac; fr[fi++] = (char)('0' + d); frac -= d; }
    int last = fi - 1;
    while (last >= 0 && fr[last] == '0') last--;
    if (last >= 0) {
        if (p < cap - 1) out[p++] = '.';
        for (int i = 0; i <= last && p < cap - 1; i++) out[p++] = fr[i];
    }
    out[p] = 0;
    return p;
}

// calculator: recursive descent over the query text. it handles + - * / ^,
// parentheses, unary -, and postfix % ("15%" = 0.15). "15% of 80" and
// "<n> <unit> to <unit>" are handled in calc_answer. there is no libm, so ^ is an
// integer power (for example 2*(3+4)^2).

struct Expr { const char* s; int i; int depth; bool ok; };

void skip_ws(Expr& e) { while (e.s[e.i] == ' ' || e.s[e.i] == '\t') e.i++; }

double parse_expr(Expr& e);

double parse_primary(Expr& e) {
    skip_ws(e);
    if (e.depth > 20) { e.ok = false; return 0; }
    if (e.s[e.i] == '(') {
        e.i++; e.depth++;
        double v = parse_expr(e);
        e.depth--;
        skip_ws(e);
        if (e.s[e.i] != ')') { e.ok = false; return 0; }
        e.i++;
        return v;
    }
    const char* s = e.s + e.i;
    if (!((*s >= '0' && *s <= '9') || *s == '.')) { e.ok = false; return 0; }
    double v = 0; bool any = false;
    while (*s >= '0' && *s <= '9') { v = v * 10.0 + (double)(*s - '0'); s++; any = true; }
    if (*s == '.') {
        s++; double scale = 0.1;
        while (*s >= '0' && *s <= '9') { v += (double)(*s - '0') * scale; scale *= 0.1; s++; any = true; }
    }
    if (!any) { e.ok = false; return 0; }
    e.i = (int)(s - e.s);
    return v;
}

double parse_power(Expr& e) {
    double base = parse_primary(e);
    skip_ws(e);
    if (e.s[e.i] != '^') return base;
    e.i++;
    e.depth++;
    double ex = parse_power(e);
    e.depth--;
    // integer power only, bounded so a typo cannot spin
    double r = 1.0;
    if (ex > 64.0 || ex < -64.0) { e.ok = false; return 0; }
    int k = (int)ex;
    if ((double)k != ex) { e.ok = false; return 0; }
    int ak = k < 0 ? -k : k;
    for (int i = 0; i < ak; i++) r *= base;
    if (k < 0) { if (r == 0.0) { e.ok = false; return 0; } r = 1.0 / r; }
    return r;
}

double parse_unary(Expr& e) {
    skip_ws(e);
    if (e.s[e.i] == '-') { e.i++; return -parse_unary(e); }
    if (e.s[e.i] == '+') { e.i++; return parse_unary(e); }
    double v = parse_power(e);
    skip_ws(e);
    while (e.s[e.i] == '%') { v /= 100.0; e.i++; skip_ws(e); }
    return v;
}

double parse_term(Expr& e) {
    double v = parse_unary(e);
    for (;;) {
        skip_ws(e);
        char c = e.s[e.i];
        if (c != '*' && c != '/') return v;
        e.i++;
        double r = parse_unary(e);
        if (c == '*') v *= r;
        else { if (r == 0.0) { e.ok = false; return 0; } v /= r; }
        if (!e.ok) return 0;
    }
}

double parse_expr(Expr& e) {
    double v = parse_term(e);
    for (;;) {
        skip_ws(e);
        char c = e.s[e.i];
        if (c != '+' && c != '-') return v;
        e.i++;
        double r = parse_term(e);
        v = (c == '+') ? v + r : v - r;
        if (!e.ok) return 0;
    }
}

bool eval_full(const char* text, double* out) {
    Expr e; e.s = text; e.i = 0; e.depth = 0; e.ok = true;
    double v = parse_expr(e);
    skip_ws(e);
    if (!e.ok || e.s[e.i] != 0) return false;
    if (!(v == v) || v > 1e15 || v < -1e15) return false;
    *out = v;
    return true;
}

// units (cheap table: length, mass, volume, temperature)
enum UnitDim { U_NONE = 0, U_LEN, U_MASS, U_VOL, U_TEMP };

struct UnitDef { const char* name; int dim; double factor; };

const UnitDef kUnits[] = {
    { "m",    U_LEN,  1.0 },       { "km",  U_LEN, 1000.0 },   { "cm", U_LEN, 0.01 },
    { "mm",   U_LEN,  0.001 },     { "mi",  U_LEN, 1609.344 }, { "mile", U_LEN, 1609.344 },
    { "ft",   U_LEN,  0.3048 },    { "foot", U_LEN, 0.3048 },  { "in",  U_LEN, 0.0254 },
    { "inch", U_LEN,  0.0254 },    { "yd",  U_LEN, 0.9144 },
    { "kg",   U_MASS, 1.0 },       { "g",   U_MASS, 0.001 },   { "lb", U_MASS, 0.45359237 },
    { "lbs",  U_MASS, 0.45359237 },{ "oz",  U_MASS, 0.028349523125 },
    { "l",    U_VOL,  1.0 },       { "liter", U_VOL, 1.0 },    { "litre", U_VOL, 1.0 },
    { "ml",   U_VOL,  0.001 },     { "gal", U_VOL, 3.785411784 }, { "gallon", U_VOL, 3.785411784 },
    { "qt",   U_VOL,  0.946352946 }, { "cup", U_VOL, 0.2365882365 },
    { "c",    U_TEMP, 0 },         { "f",   U_TEMP, 0 },       { "k", U_TEMP, 0 },
};
const int kUnitN = (int)(sizeof(kUnits) / sizeof(kUnits[0]));

// unit name at *p (letters only), lowercased into out; returns length
int read_word(const char* p, char* out, int cap) {
    int n = 0;
    while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')) {
        if (n < cap - 1) out[n++] = lower_c(*p);
        p++;
    }
    out[n] = 0;
    return n;
}

const UnitDef* find_unit(const char* name) {
    for (int i = 0; i < kUnitN; i++) if (seq(kUnits[i].name, name)) return &kUnits[i];
    // tolerate a trailing plural s ("kms", "lbs" handled above)
    int n = slen(name);
    if (n > 1 && name[n - 1] == 's') {
        char t[16]; scpy(t, name, n); t[n - 1] = 0;
        for (int i = 0; i < kUnitN; i++) if (seq(kUnits[i].name, t)) return &kUnits[i];
    }
    return nullptr;
}

bool try_unit(const char* text, char* out, int cap) {
    const char* p = text;
    while (*p == ' ') p++;
    int sign = 1;
    if (*p == '-') { sign = -1; p++; }
    else if (*p == '+') p++;
    if (!((*p >= '0' && *p <= '9') || *p == '.')) return false;
    double v = 0; bool any = false;
    while (*p >= '0' && *p <= '9') { v = v * 10.0 + (*p - '0'); p++; any = true; }
    if (*p == '.') { p++; double sc = 0.1; while (*p >= '0' && *p <= '9') { v += (*p - '0') * sc; sc *= 0.1; p++; any = true; } }
    if (!any) return false;
    v *= sign;
    while (*p == ' ') p++;
    char u1[16]; if (!read_word(p, u1, sizeof(u1))) return false;
    p += slen(u1);
    while (*p == ' ') p++;
    // optional word "to" / "in" / "as"
    if (*p) {
        char w[8]; int wn = read_word(p, w, sizeof(w));
        if (wn == 2 && (seq(w, "to") || seq(w, "in"))) p += wn;
        else if (wn == 2 && seq(w, "as")) p += wn;
        else return false;
        while (*p == ' ') p++;
    } else {
        return false;
    }
    char u2[16]; if (!read_word(p, u2, sizeof(u2))) return false;
    p += slen(u2);
    while (*p == ' ') p++;
    if (*p) return false;
    const UnitDef* a = find_unit(u1);
    const UnitDef* b = find_unit(u2);
    if (!a || !b || a->dim != b->dim) return false;
    double r = 0;
    if (a->dim == U_TEMP) {
        double kelvin;
        if (seq(u1, "c")) kelvin = v + 273.15;
        else if (seq(u1, "f")) kelvin = (v - 32.0) * 5.0 / 9.0 + 273.15;
        else kelvin = v;
        if (seq(u2, "c")) r = kelvin - 273.15;
        else if (seq(u2, "f")) r = (kelvin - 273.15) * 9.0 / 5.0 + 32.0;
        else r = kelvin;
    } else {
        r = v * a->factor / b->factor;
    }
    int n = fmt_double(r, out, cap);
    if (n <= 0) return false;
    scat(out, " ", cap);
    scat(out, u2, cap);
    return true;
}

bool calc_answer(const char* text, char* out, int cap) {
    char buf[120];
    const char* p = text;
    while (*p == ' ') p++;
    if (*p == '=') { p++; while (*p == ' ') p++; }
    scpy(buf, p, sizeof(buf));
    // strip trailing spaces
    int n = slen(buf);
    while (n > 0 && (buf[n - 1] == ' ' || buf[n - 1] == '\t')) buf[--n] = 0;
    if (!buf[0]) return false;
    if (try_unit(buf, out, cap)) return true;
    // "<expr> of <expr>" (e.g. "15% of 80")
    char low[120]; lower_copy(low, buf, sizeof(low));
    for (int i = 0; low[i]; i++) {
        if (low[i] == ' ' && starts_with(low + i + 1, "of ")) {
            char left[120];
            scpy(left, buf, i + 1);
            double a = 0, b = 0;
            if (!eval_full(left, &a)) return false;
            if (!eval_full(buf + i + 4, &b)) return false;
            double r = a * b;
            if (!(r == r) || r > 1e15 || r < -1e15) return false;
            return fmt_double(r, out, cap) > 0;
        }
    }
    double v = 0;
    if (!eval_full(buf, &v)) return false;
    return fmt_double(v, out, cap) > 0;
}

// match scoring
// exact 1000, prefix 800, word-start 650, substring 450, fuzzy 200. multi-word
// queries need every token to match. case-insensitive.

bool boundary_char(char c) { return c == ' ' || c == '.' || c == '_' || c == '-' || c == '/' || c == ':' || c == ','; }

int match_token(const char* hay, const char* q, bool allow_fuzzy) {
    if (!hay || !q || !q[0]) return 0;
    char h[128], t[96];
    lower_copy(h, hay, sizeof(h));
    lower_copy(t, q, sizeof(t));
    int ql = slen(t);
    if (!ql) return 0;
    int hl = slen(h);
    if (seq(h, t)) return 1000;
    if (hl >= ql) {
        bool pre = true;
        for (int i = 0; i < ql; i++) if (h[i] != t[i]) { pre = false; break; }
        if (pre) return 800;
        bool mid = false;
        for (int i = 0; i + ql <= hl; i++) {
            bool ok = true;
            for (int j = 0; j < ql; j++) if (h[i + j] != t[j]) { ok = false; break; }
            if (!ok) continue;
            if (i == 0 || boundary_char(h[i - 1])) return 650;
            mid = true;
        }
        if (mid) return 450;
    }
    if (!allow_fuzzy || ql < 3) return 0;
    // subsequence, but compact: a fuzzy match spread over a whole keyword blob
    // ("sett" inside a long description) is noise, not a result.
    int hi = 0, gaps = 0, first_at = -1, best_run = 0, run = 0;
    for (int qi = 0; qi < ql; qi++) {
        while (hi < hl && h[hi] != t[qi]) { hi++; gaps++; }
        if (hi >= hl) return 0;
        if (first_at < 0) first_at = hi;
        if (run > 0 && hi > 0 && h[hi - 1] == t[qi - 1]) { run++; } else run = 1;
        if (run > best_run) best_run = run;
        hi++;
    }
    if (gaps > ql * 2 + 4) return 0;
    if (first_at > 0 && !boundary_char(h[first_at - 1]) && best_run < 2) return 0;
    int s = 230 - gaps * 4;
    return s < 180 ? 0 : s;
}

int match_text(const char* hay, const char* q, bool allow_fuzzy) {
    int s = match_token(hay, q, allow_fuzzy);
    if (s) return s;
    // token-wise (all tokens must match), score = weakest token
    char t[96];
    int i = 0, min_s = 1000, any = 0;
    while (q[i]) {
        while (q[i] == ' ') i++;
        int b = i;
        while (q[i] && q[i] != ' ') i++;
        if (i == b) continue;
        int n = i - b;
        if (n > (int)sizeof(t) - 1) n = (int)sizeof(t) - 1;
        for (int k = 0; k < n; k++) t[k] = q[b + k];
        t[n] = 0;
        int ts = match_token(hay, t, allow_fuzzy);
        if (!ts) return 0;
        if (ts < min_s) min_s = ts;
        any = 1;
    }
    return any ? (min_s > 60 ? min_s - 60 : min_s) : 0;
}

// installed kpkg packages are only useful here if something can launch them;
// libraries and data packages (stb-truetype) are not apps.
bool app_launchable(const char* name) {
    static const char* const dirs[] = { "/system/apps/", "/system/bin/", "/usr/bin/", "/opt/" };
    char path[120];
    for (unsigned d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
        scpy(path, dirs[d], sizeof(path));
        scat(path, name, sizeof(path));
        if (KVFS::Exists(path)) return true;
    }
    // a kui app with an argument launcher: /system/apps/<name> checked above
    return false;
}

// recents

void sanitize_field(char* s) {
    for (int i = 0; s[i]; i++) if (s[i] == '|' || s[i] == '\n' || s[i] == '\r') s[i] = '/';
}

int recent_pos_locked(uint32_t key) {
    for (int i = 0; i < g_recent_n; i++) if (g_recents[i].key == key) return i;
    return -1;
}

int recent_boost_locked(uint32_t key) {
    int p = recent_pos_locked(key);
    if (p < 0) return 0;
    return 150 - p * 5;   // more recent -> a little more
}

void recents_save_locked(char* buf, int cap) {
    buf[0] = 0;
    for (int i = 0; i < g_recent_n; i++) {
        char line[420];
        char n1[8]; num_to_str(n1, sizeof(n1), g_recents[i].cat);
        char n2[8]; num_to_str(n2, sizeof(n2), (int)g_recents[i].act);
        char n3[16]; num_to_str(n3, sizeof(n3), (int)(g_recents[i].key & 0x7FFFFFFF));
        char t1[64], t2[96], t3[160];
        scpy(t1, g_recents[i].title, sizeof(t1));
        scpy(t2, g_recents[i].sub, sizeof(t2));
        scpy(t3, g_recents[i].payload, sizeof(t3));
        sanitize_field(t1); sanitize_field(t2); sanitize_field(t3);
        line[0] = 0;
        scat(line, n1, sizeof(line)); scat(line, "|", sizeof(line));
        scat(line, n2, sizeof(line)); scat(line, "|", sizeof(line));
        scat(line, n3, sizeof(line)); scat(line, "|", sizeof(line));
        scat(line, t1, sizeof(line)); scat(line, "|", sizeof(line));
        scat(line, t2, sizeof(line)); scat(line, "|", sizeof(line));
        scat(line, t3, sizeof(line)); scat(line, "\n", sizeof(line));
        scat(buf, line, cap);
        if (slen(buf) >= cap - 2) break;
    }
}

void recents_load() {
    char buf[4096];
    int n = KVFS::ReadString(kRecentPath, buf, (int)sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1] = 0;
    int count = 0;
    char* line = buf;
    while (*line && count < kMaxRecents) {
        char* eol = line; while (*eol && *eol != '\n') eol++;
        char save = *eol; *eol = 0;
        // cat|act|key|title|sub|payload
        char* f[6]; int fn = 0; char* p = line;
        while (fn < 6) { f[fn++] = p; char* bar = p; while (*bar && *bar != '|') bar++; if (!*bar) break; *bar = 0; p = bar + 1; }
        if (fn >= 4) {
            RecentRec& r = g_recents[count];
            r.cat = (uint8_t)(f[0][0] >= '0' && f[0][0] <= '9' ? f[0][0] - '0' : 0);
            r.act = (uint8_t)(f[1][0] >= '0' && f[1][0] <= '9' ? f[1][0] - '0' : 0);
            r.key = (uint32_t)atoi_simple(f[2]);
            scpy(r.title, f[3], sizeof(r.title));
            scpy(r.sub, f[4], sizeof(r.sub));
            scpy(r.payload, f[5], sizeof(r.payload));
            count++;
        }
        *eol = save;
        line = save ? eol + 1 : eol;
    }
    g_recent_n = count;
}

// file index

void file_add(FileRec* buf, int& n, int cap, const char* path, const char* name) {
    if (n >= cap) return;
    if (!name || !name[0] || name[0] == '.') return;
    FileRec& r = buf[n];
    scpy(r.name, name, sizeof(r.name));
    scpy(r.path, path, sizeof(r.path));
    n++;
}

bool dir_excluded(const char* name, const char* list) {
    if (!name || !name[0]) return true;
    if (name[0] == '.') return true;
    // comma/space separated names
    const char* p = list;
    while (p && *p) {
        while (*p == ',' || *p == ' ') p++;
        const char* b = p;
        while (*p && *p != ',' && *p != ' ') p++;
        int n = (int)(p - b);
        if (n > 0 && (int)slen(name) == n) {
            int ok = 1;
            for (int i = 0; i < n; i++) if (lower_c(name[i]) != lower_c(b[i])) { ok = 0; break; }
            if (ok) return true;
        }
    }
    return false;
}

struct ScanCtx {
    FileRec* buf;
    int cap;
    int n;
    const char* exclude;
};

void scan_dir(ScanCtx& c, const char* path, int depth) {
    if (depth > kMaxFileDepth || c.n >= c.cap) return;
    int start = 0;
    for (;;) {
        KVFSEntry ent[kListBatch];
        int next = 0;
        int got = KVFS::ListNode(path, start, ent, kListBatch, &next, nullptr, nullptr);
        if (got <= 0) break;
        for (int i = 0; i < got; i++) {
            if (c.n >= c.cap) return;
            const char* nm = ent[i].name;
            if (!nm[0] || nm[0] == '.') continue;
            uint32_t t = ent[i].type;
            char child[160];
            int pl = slen(path);
            if (pl + 1 + slen(nm) >= (int)sizeof(child)) continue;
            scpy(child, path, sizeof(child));
            if (pl == 0 || path[pl - 1] != '/') scat(child, "/", sizeof(child));
            scat(child, nm, sizeof(child));
            if (t == KVFS_DIR || t == KVFS_MOUNTPOINT) {
                if (dir_excluded(nm, c.exclude)) continue;
                file_add(c.buf, c.n, c.cap, child, nm);
                scan_dir(c, child, depth + 1);
            } else if (t == KVFS_FILE) {
                file_add(c.buf, c.n, c.cap, child, nm);
            }
        }
        if (next <= start) break;
        start = next;
    }
}

void apps_refresh_snapshot() {
    // builtins + installed kpkg packages, rebuilt by the worker. installed apps
    // get title = repo name (first letter up), cmd = name, keywords = desc/cat.
    static AppRec tmp[kMaxApps];
    int n = 0;
    for (int i = 0; i < kBuiltinAppN && n < kMaxApps; i++) {
        AppRec& a = tmp[n++];
        a.used = true;
        scpy(a.title, kBuiltinApps[i].title, sizeof(a.title));
        scpy(a.cmd, kBuiltinApps[i].cmd, sizeof(a.cmd));
        scpy(a.kw, kBuiltinApps[i].kw, sizeof(a.kw));
    }
    // ui-registered extras first (they may override a builtin token)
    for (int i = 0; i < g_reg_app_n && n < kMaxApps; i++) tmp[n++] = g_reg_apps[i];
    Package* pk[32];
    int pn = PackageManager::ListInstalled(pk, 32);
    for (int i = 0; i < pn && n < kMaxApps; i++) {
        if (!pk[i] || !pk[i]->name[0]) continue;
        // a library or data package has no launcher; only list something that
        // actually starts (a kui app in /system/apps or a program in the bin
        // dirs). keeps entries like stb-truetype out of Apps.
        if (!app_launchable(pk[i]->name)) continue;
        // skip packages that duplicate one of the launchers
        bool dup = false;
        for (int j = 0; j < n; j++) if (seq(tmp[j].cmd, pk[i]->name)) { dup = true; break; }
        if (dup) continue;
        AppRec& a = tmp[n++];
        a.used = true;
        scpy(a.title, pk[i]->name, sizeof(a.title));
        if (a.title[0] >= 'a' && a.title[0] <= 'z') a.title[0] = (char)(a.title[0] - 32);
        scpy(a.cmd, pk[i]->name, sizeof(a.cmd));
        a.kw[0] = 0;
        scat(a.kw, pk[i]->category, sizeof(a.kw));
        scat(a.kw, " ", sizeof(a.kw));
        scat(a.kw, pk[i]->description, sizeof(a.kw));
    }
    SpinLockGuard g(g_lock);
    for (int i = 0; i < n; i++) g_apps[i] = tmp[i];
    g_app_n = n;
}

void file_scan() {
    int cap = UIConfig::Int("search.max_files", 12000);
    if (cap < 1000) cap = 1000;
    if (cap > 50000) cap = 50000;
    bool index_files = UIConfig::Bool("search.index_files", true);
    char exclude[160];
    scpy(exclude, UIConfig::Str("search.exclude", ".cache,.git,node_modules,vmshare"), sizeof(exclude));

    uint32_t t0 = Timer::GetRealMs();

    if (!index_files) {
        // file search off: drop the buffers so the page's memory number is real
        FileRec* f0; FileRec* f1;
        {
            SpinLockGuard g(g_lock);
            f0 = g_files[0]; f1 = g_files[1];
            g_files[0] = g_files[1] = nullptr;
            g_files_n[0] = g_files_n[1] = 0;
            g_bytes = 0;
            g_ready = true;
        }
        if (f0) KernelHeap::Free(f0);
        if (f1) KernelHeap::Free(f1);
        log_line("[searchidx] ", "file indexing off");
        return;
    }

    int spare = g_live ^ 1;
    if (g_files[spare] && g_files_cap != cap) { KernelHeap::Free(g_files[spare]); g_files[spare] = nullptr; }
    if (!g_files[spare]) {
        g_files[spare] = (FileRec*)KernelHeap::Alloc((size_t)cap * sizeof(FileRec));
        if (!g_files[spare]) {
            log_line("[searchidx] ", "file buffer allocation FAILED");
            return;
        }
    }
    g_files_cap = cap;
    ScanCtx c;
    c.buf = g_files[spare]; c.cap = cap; c.n = 0; c.exclude = exclude;
    if (index_files && g_enabled) {
        scan_dir(c, "/home/user", 0);
        if (KVFS::IsDir("/system/share/docs")) scan_dir(c, "/system/share/docs", 0);
    }

    int old;
    {
        SpinLockGuard g(g_lock);
        old = g_live;
        g_live = spare;
        g_files_n[spare] = c.n;
        g_bytes = cap * (int)sizeof(FileRec);
        g_ready = true;
    }
    if (g_files[old] && old != g_live) { KernelHeap::Free(g_files[old]); g_files[old] = nullptr; }

    char line[96]; line[0] = 0;
    scat(line, "indexed ", sizeof(line));
    char nb[16]; num_to_str(nb, sizeof(nb), c.n); scat(line, nb, sizeof(line));
    scat(line, " files in ", sizeof(line));
    num_to_str(nb, sizeof(nb), (int)(Timer::GetRealMs() - t0)); scat(line, nb, sizeof(line));
    scat(line, " ms", sizeof(line));
    log_line("[searchidx] ", line);
}

void worker_entry() {
    Scheduler::SleepMs(500);
    bool first = true;
    uint32_t last_scan = 0;
    uint32_t last_flush = 0;
    for (;;) {
        uint32_t now = Scheduler::NowMs();
        bool want = first || g_rescan_req || (uint32_t)(now - last_scan) >= 45000u;
        if (want) {
            g_rescan_req = false;
            file_scan();
            apps_refresh_snapshot();
            last_scan = now;
            first = false;
        }
        if (g_recents_dirty && (uint32_t)(now - last_flush) >= 500u) {
            g_recents_dirty = false;
            static char buf[4096];
            { SpinLockGuard g(g_lock); recents_save_locked(buf, sizeof(buf)); }
            KVFS::WriteString(kRecentPath, buf);
            last_flush = now;
        }
        Scheduler::SleepMs(250);
    }
}

// result helpers

void set_result(Result& r, uint8_t cat, uint8_t act, int score, uint32_t key,
                const char* title, const char* sub, const char* payload, const char* hint) {
    r.cat = cat; r.act = act;
    r.score = (int16_t)(score > 32000 ? 32000 : (score < -32000 ? -32000 : score));
    r.key = key;
    scpy(r.title, title ? title : "", sizeof(r.title));
    scpy(r.sub, sub ? sub : "", sizeof(r.sub));
    scpy(r.payload, payload ? payload : "", sizeof(r.payload));
    scpy(r.hint, hint ? hint : "", sizeof(r.hint));
}

void page_title_locked(const char* id, char* out, int cap) {
    out[0] = 0;
    for (int i = 0; i < g_page_n; i++)
        if (g_pages[i].used && seq(g_pages[i].id, id)) { scpy(out, g_pages[i].title, cap); return; }
}

// insertion sort of candidates by score descending (stable)
void sort_cand(Result* a, int n) {
    for (int i = 1; i < n; i++) {
        Result v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j].score < v.score) { a[j + 1] = a[j]; j--; }
        a[j + 1] = v;
    }
}

}  // namespace

// public API

void Init() {
    g_ready = false;
    g_rescan_req = true;
    g_enabled = true;
    {
        const char* cl = Kos::Cmdline();
        if (cl && contains_word(cl, "kurono.search=0")) g_enabled = false;
    }
    // builtin apps are available immediately (before the worker's first scan)
    {
        SpinLockGuard g(g_lock);
        g_app_n = 0;
        for (int i = 0; i < kBuiltinAppN && g_app_n < kMaxApps; i++) {
            AppRec& a = g_apps[g_app_n++];
            a.used = true;
            scpy(a.title, kBuiltinApps[i].title, sizeof(a.title));
            scpy(a.cmd, kBuiltinApps[i].cmd, sizeof(a.cmd));
            scpy(a.kw, kBuiltinApps[i].kw, sizeof(a.kw));
        }
        g_page_n = 0;
        g_item_n = 0;
        g_recent_n = 0;
        g_live = 0;
        g_files_n[0] = g_files_n[1] = 0;
        g_files[0] = g_files[1] = nullptr;
        g_files_cap = 0;
        g_bytes = 0;
    }
    recents_load();
    if (!g_enabled) {
        log_line("[search] ", "disabled by kurono.search=0");
        return;
    }
    Scheduler::SpawnKernelProcess("searchidx", worker_entry, PRIO_LOW, 64, 64 * 1024);
    log_line("[search] ", "engine online (searchidx)");
}

int Query(const char* text, Result* out, int max) {
    if (!out || max <= 0 || !text) return 0;
    if (!g_enabled) return 0;
    const char* q = text;
    while (*q == ' ') q++;
    if (!*q) return 0;

    // command mode: everything after '>'
    if (*q == '>') {
        const char* cmd = q + 1;
        while (*cmd == ' ') cmd++;
        if (!*cmd) return 0;
        set_result(out[0], CAT_COMMAND, ACT_RUN_COMMAND, 3000,
                   key_for(CAT_COMMAND, cmd), cmd, "Shell command", cmd, "");
        return 1;
    }

    int outn = 0;
    // answer row (calculator / units)
    {
        char ans[96];
        if (calc_answer(q, ans, sizeof(ans))) {
            set_result(out[outn], CAT_ANSWER, ACT_COPY_ANSWER, 2500,
                       key_for(CAT_ANSWER, ans), ans, "Calculator", ans, "");
            outn++;
        }
    }
    if (outn >= max) return outn;

    Result apps[kMaxCand]; int app_n = 0;
    Result sets[kMaxCand]; int set_n = 0;
    Result files[kMaxCand]; int fil_n = 0;

    {
        SpinLockGuard g(g_lock);
        // apps
        for (int i = 0; i < g_app_n; i++) {
            if (!g_apps[i].used) continue;
            int ts = match_text(g_apps[i].title, q, true);
            int ks = match_text(g_apps[i].kw, q, false);
            if (!ts && !ks) continue;
            int s = (ts > ks) ? ts + 40 : ks + 10;
            uint32_t k = key_for(CAT_APP, g_apps[i].cmd);
            s += recent_boost_locked(k);
            if (app_n < kMaxCand) set_result(apps[app_n++], CAT_APP, ACT_LAUNCH_APP, s, k,
                                              g_apps[i].title, "Application", g_apps[i].cmd, "");
        }
        // settings pages
        for (int i = 0; i < g_page_n; i++) {
            if (!g_pages[i].used) continue;
            int ts = match_text(g_pages[i].title, q, true);
            int ks = match_text(g_pages[i].kw, q, false);
            if (!ts && !ks) continue;
            int s = (ts > ks) ? ts + 30 : ks + 10;
            uint32_t k = key_for(CAT_SETTING, g_pages[i].id);
            s += recent_boost_locked(k);
            if (set_n < kMaxCand) set_result(sets[set_n++], CAT_SETTING, ACT_OPEN_SETTING, s, k,
                                             g_pages[i].title, "Settings", g_pages[i].id, "");
        }
        // settings switches (open their page; hint = the control label)
        for (int i = 0; i < g_item_n; i++) {
            if (!g_items[i].used) continue;
            int ts = match_text(g_items[i].label, q, true);
            int ks = match_text(g_items[i].kw, q, false);
            if (!ts && !ks) continue;
            int s = (ts > ks) ? ts + 20 : ks + 10;
            char sub[80];
            sub[0] = 0;
            scat(sub, "Settings", sizeof(sub));
            char pt[48]; page_title_locked(g_items[i].page, pt, sizeof(pt));
            if (pt[0]) { scat(sub, " > ", sizeof(sub)); scat(sub, pt, sizeof(sub)); }
            uint32_t k = key_for(CAT_SETTING, g_items[i].label);
            s += recent_boost_locked(k);
            if (set_n < kMaxCand) set_result(sets[set_n++], CAT_SETTING, ACT_OPEN_SETTING, s, k,
                                             g_items[i].label, sub, g_items[i].page, g_items[i].label);
        }
        // files (basename only)
        if (g_ready && g_files[g_live]) {
            int fn = g_files_n[g_live];
            const FileRec* fb = g_files[g_live];
            for (int i = 0; i < fn; i++) {
                int s = match_text(fb[i].name, q, true);
                if (!s) continue;
                if (fil_n >= kMaxCand) break;
                // sub = the containing directory
                char sub[96];
                scpy(sub, fb[i].path, sizeof(sub));
                int sl = slen(sub);
                while (sl > 0 && sub[sl - 1] != '/') sl--;
                if (sl > 0) sub[sl - 1] = 0;
                if (!sub[0]) scpy(sub, "/", sizeof(sub));
                uint32_t k = key_for(CAT_FILE, fb[i].path);
                s += recent_boost_locked(k);
                set_result(files[fil_n++], CAT_FILE, ACT_OPEN_FILE, s, k,
                           fb[i].name, sub, fb[i].path, "");
            }
        }
    }

    sort_cand(apps, app_n);
    sort_cand(sets, set_n);
    sort_cand(files, fil_n);

    for (int i = 0; i < app_n && outn < max; i++) out[outn++] = apps[i];
    for (int i = 0; i < set_n && outn < max; i++) out[outn++] = sets[i];
    for (int i = 0; i < fil_n && outn < max; i++) out[outn++] = files[i];
    return outn;
}

int Recents(Result* out, int max) {
    SpinLockGuard g(g_lock);
    int n = g_recent_n;
    if (!out || max <= 0) return n;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) {
        set_result(out[i], g_recents[i].cat, g_recents[i].act, 0, g_recents[i].key,
                   g_recents[i].title, g_recents[i].sub, g_recents[i].payload, "");
    }
    return n;
}

void NoteUsed(const Result& in) {
    Result r = in;
    if (!r.key) r.key = key_for(r.cat, r.payload);
    SpinLockGuard g(g_lock);
    int p = recent_pos_locked(r.key);
    if (p >= 0) {
        for (int i = p; i > 0; i--) g_recents[i] = g_recents[i - 1];
        g_recents[0].cat = r.cat; g_recents[0].act = r.act; g_recents[0].key = r.key;
        scpy(g_recents[0].title, r.title, sizeof(g_recents[0].title));
        scpy(g_recents[0].sub, r.sub, sizeof(g_recents[0].sub));
        scpy(g_recents[0].payload, r.payload, sizeof(g_recents[0].payload));
    } else {
        int n = g_recent_n;
        if (n < kMaxRecents) g_recent_n = n + 1;
        int top = n < kMaxRecents ? n : kMaxRecents - 1;
        for (int i = top; i > 0; i--) g_recents[i] = g_recents[i - 1];
        g_recents[0].cat = r.cat; g_recents[0].act = r.act; g_recents[0].key = r.key;
        scpy(g_recents[0].title, r.title, sizeof(g_recents[0].title));
        scpy(g_recents[0].sub, r.sub, sizeof(g_recents[0].sub));
        scpy(g_recents[0].payload, r.payload, sizeof(g_recents[0].payload));
    }
    g_recents_dirty = true;
}

void ClearRecents() {
    {
        SpinLockGuard g(g_lock);
        g_recent_n = 0;
        g_recents_dirty = false;
    }
    KVFS::WriteString(kRecentPath, "");
    log_line("[search] ", "recents cleared");
}

void RequestRescan() { g_rescan_req = true; }

int IndexedFileCount() {
    SpinLockGuard g(g_lock);
    return (g_ready && g_files[g_live]) ? g_files_n[g_live] : 0;
}

int IndexBytes() { SpinLockGuard g(g_lock); return g_bytes; }

int SettingsCount() { SpinLockGuard g(g_lock); return g_page_n; }

bool Ready() { SpinLockGuard g(g_lock); return g_ready; }

bool Enabled() { return g_enabled; }

void RegisterSettingsPage(const char* id, const char* title, const char* keywords) {
    if (!id || !id[0] || !title || !title[0]) return;
    SpinLockGuard g(g_lock);
    for (int i = 0; i < g_page_n; i++)
        if (g_pages[i].used && seq(g_pages[i].id, id)) {
            scpy(g_pages[i].title, title, sizeof(g_pages[i].title));
            scpy(g_pages[i].kw, keywords ? keywords : "", sizeof(g_pages[i].kw));
            return;
        }
    if (g_page_n >= kMaxPages) return;
    PageRec& p = g_pages[g_page_n++];
    p.used = true;
    scpy(p.id, id, sizeof(p.id));
    scpy(p.title, title, sizeof(p.title));
    scpy(p.kw, keywords ? keywords : "", sizeof(p.kw));
}

void RegisterSettingsItem(const char* page_id, const char* label, const char* keywords) {
    if (!page_id || !page_id[0] || !label || !label[0]) return;
    SpinLockGuard g(g_lock);
    for (int i = 0; i < g_item_n; i++)
        if (g_items[i].used && seq(g_items[i].page, page_id) && seq(g_items[i].label, label)) {
            scpy(g_items[i].kw, keywords ? keywords : "", sizeof(g_items[i].kw));
            return;
        }
    if (g_item_n >= kMaxItems) return;
    ItemRec& it = g_items[g_item_n++];
    it.used = true;
    scpy(it.page, page_id, sizeof(it.page));
    scpy(it.label, label, sizeof(it.label));
    scpy(it.kw, keywords ? keywords : "", sizeof(it.kw));
}

void RegisterApp(const char* title, const char* cmd, const char* keywords) {
    if (!title || !title[0] || !cmd || !cmd[0]) return;
    SpinLockGuard g(g_lock);
    // remember it for every future worker rebuild
    int ri = -1;
    for (int i = 0; i < g_reg_app_n; i++) if (seq(g_reg_apps[i].cmd, cmd)) { ri = i; break; }
    if (ri < 0 && g_reg_app_n < kMaxApps) { ri = g_reg_app_n++; g_reg_apps[ri].used = true; }
    if (ri >= 0) {
        scpy(g_reg_apps[ri].title, title, sizeof(g_reg_apps[ri].title));
        scpy(g_reg_apps[ri].cmd, cmd, sizeof(g_reg_apps[ri].cmd));
        scpy(g_reg_apps[ri].kw, keywords ? keywords : "", sizeof(g_reg_apps[ri].kw));
    }
    for (int i = 0; i < g_app_n; i++)
        if (g_apps[i].used && seq(g_apps[i].cmd, cmd)) {
            scpy(g_apps[i].title, title, sizeof(g_apps[i].title));
            scpy(g_apps[i].kw, keywords ? keywords : "", sizeof(g_apps[i].kw));
            return;
        }
    if (g_app_n >= kMaxApps) return;
    AppRec& a = g_apps[g_app_n++];
    a.used = true;
    scpy(a.title, title, sizeof(a.title));
    scpy(a.cmd, cmd, sizeof(a.cmd));
    scpy(a.kw, keywords ? keywords : "", sizeof(a.kw));
}

// boot self-test / screenshot seed

namespace {
int g_test_fails;

void tlog(const char* s) { SerialLogger::Log("[searchtest] "); SerialLogger::Log(s ? s : ""); SerialLogger::Log("\r\n"); }
void tlog_kv(const char* k, const char* v) {
    SerialLogger::Log("[searchtest] "); SerialLogger::Log(k); SerialLogger::Log(" ");
    SerialLogger::Log(v ? v : ""); SerialLogger::Log("\r\n");
}
void tlog_ki(const char* k, int v) {
    SerialLogger::Log("[searchtest] "); SerialLogger::Log(k); SerialLogger::Log(" ");
    SerialLogger::LogDec(v); SerialLogger::Log("\r\n");
}
void check(bool ok, const char* what) {
    if (!ok) { tlog_kv("FAIL:", what); g_test_fails++; }
    else tlog_kv("ok:", what);
}

int q_cat_payload(const char* q, uint8_t cat, const char* payload, bool contains, int within) {
    Result r[16];
    int n = Query(q, r, 16);
    if (n > within) n = within;
    for (int i = 0; i < n; i++) {
        if (r[i].cat != cat) continue;
        // contains: for files the payload is the full path, for apps/settings the
        // token/id is exact in practice; exact is still the common case.
        if (contains ? contains_word(r[i].payload, payload) : seq(r[i].payload, payload)) return i;
    }
    return -1;
}

bool cmdline_has(const char* tok) {
    const char* cl = Kos::Cmdline();
    return cl && contains_word(cl, tok);
}

void seed_files() {
    KVFS::Mkdirs("/home/user/Documents/searchdemo");
    static const char* names[] = {
        "Quarterly report.txt", "Budget 2026.csv", "Vacation photo.jpg",
        "Meeting notes.md", "Project plan.pdf", "Shopping list.txt",
        "Recipe - pasta.md", "Invoices.xlsx",
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char path[160];
        scpy(path, "/home/user/Documents/searchdemo/", sizeof(path));
        scat(path, names[i], sizeof(path));
        KVFS::WriteString(path, "search demo file\n");
    }
}

void seed_recents() {
    Result r;
    set_result(r, CAT_APP, ACT_LAUNCH_APP, 0, key_for(CAT_APP, "terminal"),
               "Terminal", "Application", "terminal", "");
    NoteUsed(r);
    set_result(r, CAT_APP, ACT_LAUNCH_APP, 0, key_for(CAT_APP, "files"),
               "Files", "Application", "files", "");
    NoteUsed(r);
    set_result(r, CAT_APP, ACT_LAUNCH_APP, 0, key_for(CAT_APP, "browser"),
               "Firefox", "Application", "browser", "");
    NoteUsed(r);
    if (SettingsCount() > 0) {
        // the network page always exists; guard anyway
        set_result(r, CAT_SETTING, ACT_OPEN_SETTING, 0, key_for(CAT_SETTING, "network"),
                   "Network", "Settings", "network", "");
        NoteUsed(r);
    }
}

void run_seed() {
    seed_files();
    seed_recents();
    RequestRescan();
    uint32_t t0 = Timer::GetRealMs();
    while (!Ready() && Timer::GetRealMs() - t0 < 15000u) Scheduler::SleepMs(200);
    // wait for the scan that includes the demo files
    for (;;) {
        Result r[16];
        int n = Query("quarterly", r, 16);
        bool found = false;
        for (int i = 0; i < n; i++) if (r[i].cat == CAT_FILE) found = true;
        if (found || Timer::GetRealMs() - t0 > 20000u) break;
        Scheduler::SleepMs(200);
    }
    tlog("seed ready");
    tlog_ki("files", IndexedFileCount());
    tlog_ki("recents", Recents(nullptr, 0));
}

void gen_files(int count) {
    KVFS::Mkdirs("/home/user/searchtest");
    char path[80];
    for (int i = 0; i < count; i++) {
        scpy(path, "/home/user/searchtest/gen", sizeof(path));
        char nb[8];
        // 5-digit zero padded
        nb[0] = (char)('0' + (i / 10000) % 10);
        nb[1] = (char)('0' + (i / 1000) % 10);
        nb[2] = (char)('0' + (i / 100) % 10);
        nb[3] = (char)('0' + (i / 10) % 10);
        nb[4] = (char)('0' + i % 10);
        nb[5] = 0;
        scat(path, nb, sizeof(path));
        scat(path, ".txt", sizeof(path));
        KVFS::CreateFile(path);
    }
}

uint64_t rdtsc_now() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void run_test() {
    g_test_fails = 0;
    tlog("self-test start");

    // wait for the first scan (worker starts after the scheduler, this proc
    // starts at the same moment)
    uint32_t t0 = Timer::GetRealMs();
    while (!Ready() && Timer::GetRealMs() - t0 < 20000u) Scheduler::SleepMs(200);
    check(Ready(), "file index ready");

    // apps
    check(q_cat_payload("termin", CAT_APP, "terminal", false, 3) >= 0, "app: termin -> terminal");
    check(q_cat_payload("files", CAT_APP, "files", false, 3) >= 0, "app: files -> files");
    check(q_cat_payload("firefox", CAT_APP, "browser", false, 3) >= 0, "app: firefox -> browser");
    // regression test: no fuzzy noise out of keyword blobs. "sett" must rank Settings
    // first and must not pull in Firefox or Task Manager. "report" must not match an
    // app or a settings page at all.
    {
        Result r[16];
        int n = Query("sett", r, 16);
        bool first_app = false, noise = false;
        for (int i = 0; i < n; i++) {
            if (r[i].cat != CAT_APP) continue;
            if (!first_app) first_app = seq(r[i].payload, "settings");
            if (seq(r[i].payload, "browser") || seq(r[i].payload, "taskmgr")) noise = true;
        }
        check(first_app, "app: sett -> settings first");
        check(!noise, "app: sett has no Firefox/Task Manager noise");
        n = Query("report", r, 16);
        bool any_other = false;
        for (int i = 0; i < n; i++) if (r[i].cat != CAT_FILE) any_other = true;
        check(!any_other, "app/settings: report matches nothing unrelated");
    }

    // settings pages (registered by the ui side; a DS-only tree can skip)
    bool noui = cmdline_has("kurono.searchtest.noui=1");
    if (SettingsCount() > 0) {
        check(q_cat_payload("wifi", CAT_SETTING, "network", false, 5) >= 0, "setting: wifi -> network");
        check(q_cat_payload("dark", CAT_SETTING, "personalize", false, 5) >= 0, "setting: dark -> personalize");
    } else if (noui) {
        tlog("settings: skipped (kurono.searchtest.noui=1)");
    } else {
        check(false, "settings pages registered (ui must call RegisterSettingsPage)");
    }

    // calculator
    {
        Result r[8];
        int n = Query("2*(3+4)^2", r, 8);
        bool ok = n > 0 && r[0].cat == CAT_ANSWER && seq(r[0].payload, "98");
        check(ok, "calculator: 2*(3+4)^2 = 98");
        n = Query("15% of 80", r, 8);
        ok = n > 0 && r[0].cat == CAT_ANSWER && seq(r[0].payload, "12");
        check(ok, "calculator: 15% of 80 = 12");
        n = Query("10 km to mi", r, 8);
        ok = n > 0 && r[0].cat == CAT_ANSWER;
        check(ok, "units: 10 km to mi");
    }

    // a known file, found by name
    {
        KVFS::Mkdirs("/home/user/Documents");
        KVFS::WriteString("/home/user/Documents/searchtest-needle.txt", "needle\n");
        RequestRescan();
        uint32_t ts = Timer::GetRealMs();
        bool found = false;
        while (Timer::GetRealMs() - ts < 15000u) {
            if (q_cat_payload("needle", CAT_FILE, "searchtest-needle", true, 6) >= 0) { found = true; break; }
            Scheduler::SleepMs(200);
        }
        check(found, "file: needle -> searchtest-needle.txt");
    }

    // 10 000 generated files
    uint32_t g0 = Timer::GetRealMs();
    gen_files(10000);
    RequestRescan();
    uint32_t ts = Timer::GetRealMs();
    int indexed = 0;
    while (Timer::GetRealMs() - ts < 30000u) {
        indexed = IndexedFileCount();
        if (indexed >= 10000) break;
        Scheduler::SleepMs(200);
    }
    tlog_ki("generated files indexed", indexed);
    check(indexed >= 10000, "10000 generated files indexed");
    check(q_cat_payload("gen09999", CAT_FILE, "gen09999", true, 6) >= 0, "generated file found by name");
    tlog_ki("scan ms", (int)(Timer::GetRealMs() - g0));

    // one query must stay under 2 ms (rdtsc)
    {
        uint64_t tsc_hz = CPUDetect::GetInfo().frequency.tsc_frequency;
        static const char* qs[] = { "gen00001", "term", "report", "settings", "2+2", "photo", "gen09999", "files" };
        uint64_t worst = 0;
        if (tsc_hz >= 1000000ull) {
            for (int i = 0; i < 8; i++) {
                Result r[16];
                uint64_t a = rdtsc_now();
                Query(qs[i], r, 16);
                uint64_t b = rdtsc_now();
                uint64_t us = (b - a) * 1000000ull / tsc_hz;
                if (us > worst) worst = us;
            }
            char nb[16]; num_to_str(nb, sizeof(nb), (int)worst);
            tlog_kv("worst query us", nb);
            check(worst <= 2000ull, "single query under 2 ms");
        } else {
            uint32_t ms0 = Timer::GetRealMs();
            for (int i = 0; i < 20; i++) { Result r[16]; Query(qs[i & 7], r, 16); }
            uint32_t ms = Timer::GetRealMs() - ms0;
            tlog_ki("20 queries ms", (int)ms);
            check(ms <= 40u, "query average under 2 ms (ms clock)");
        }
    }

    // memory bound
    {
        int bytes = IndexBytes();
        int count = IndexedFileCount();
        tlog_ki("index bytes", bytes);
        tlog_ki("index count", count);
        check(bytes <= 12000 * (int)sizeof(FileRec) + 65536, "index memory bound");
        check(count <= 12000, "index entry cap");
    }

    // give the disk back
    VfsWalk::RmTree("/home/user/searchtest");
    KVFS::Unlink("/home/user/Documents/searchtest-needle.txt");

    if (g_test_fails == 0) tlog("PASS");
    else { tlog_ki("FAIL checks", g_test_fails); tlog("FAIL"); }
}

}  // namespace

void ArmBootTest(const char* mode) {
    scpy(g_test_mode, mode ? mode : "1", sizeof(g_test_mode));
    g_test_pending = true;
}

bool BootTestPending() { return g_test_pending; }

void BootTestEntry() {
    Scheduler::SleepMs(2500);
    if (seq(g_test_mode, "seed")) run_seed();
    else run_test();
    for (;;) Scheduler::SleepMs(10000);
}

}  // namespace SearchIndex
