// debug_tests.cpp: see debug_tests.h
#include "debug_tests.h"
#include "../drivers/serial.h"
#include "../drivers/rtc.h"
#include "../ui/fluid_bench.h"
#include "../kernel/kcrash.h"
#include "../drivers/disklog.h"
#include "../fs/kvfs.h"
#include "../kui/kui.h"
#include "../proc/scheduler.h"
#include "../security/admin.h"
#include "../shell/shell.h"

namespace DebugTests {
namespace {

int  sl(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void sc(char* d, const char* s, int cap) { int i = 0; if (s) for (; s[i] && i < cap - 1; i++) d[i] = s[i]; d[i] = 0; }
bool seq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
char up(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }
bool has(const char* s, int n, const char* w) {
    int k = sl(w);
    if (!k) return false;
    for (int i = 0; i + k <= n; i++) { int j = 0; while (j < k && s[i + j] == w[j]) j++; if (j == k) return true; }
    return false;
}

Test* g_tests = nullptr;       // MAX_TESTS of them, made once
volatile int g_n = 0;
volatile bool g_loading = false;

enum Job { J_NONE, J_LOAD, J_RUN, J_SAVE };
volatile int g_job = J_NONE;   // set by the gui, cleared by the worker
bool g_up = false;

// the text of the running result. only the side that owns the job touches it.
const uint32_t OUT_CAP = 512u * 1024u;
char* g_out = nullptr; uint32_t g_on = 0;
int g_cur = -1, g_step = -1;
bool g_stopped = false;
uint64_t g_from = 0;
uint32_t g_t0 = 0, g_step_t0 = 0;
Result g_last;

void put(const char* s) { while (*s && g_on < OUT_CAP - 1) g_out[g_on++] = *s++; g_out[g_on] = 0; }
void putn(const char* s, int n) { for (int i = 0; i < n && g_on < OUT_CAP - 1; i++) g_out[g_on++] = s[i]; g_out[g_on] = 0; }
void dec(char* d, uint64_t v) { char t[24]; int k = 0; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); int j = 0; while (k) d[j++] = t[--k]; d[j] = 0; }
void num(uint64_t v) { char t[24]; dec(t, v); put(t); }
void slog(const char* a, const char* b = "", const char* c = "") { SerialLogger::Log("[dbg] "); SerialLogger::Log(a); SerialLogger::Log(b); SerialLogger::Log(c); SerialLogger::Log("\r\n"); }

// parsing
int take_secs(char* s) {       // "... | 10s" at the end: the seconds, cut off the text
    int n = sl(s), b = n;
    while (b > 0 && s[b - 1] != '|') b--;
    if (!b) return 0;
    int i = b, v = 0; bool any = false;
    while (s[i] == ' ') i++;
    while (s[i] >= '0' && s[i] <= '9' && v < 100000) { v = v * 10 + s[i++] - '0'; any = true; }
    if (!any) return 0;
    if (s[i] == 'm') v *= 60;
    b--;
    while (b > 0 && s[b - 1] == ' ') b--;
    s[b] = 0;
    return v > 1800 ? 1800 : v;
}
int plain_secs(const char* s) { char t[40]; t[0] = '|'; sc(t + 1, s, 38); return take_secs(t); }

bool word(const char*& p, const char* w) {
    int i = 0;
    while (w[i]) { char c = p[i]; if (c >= 'A' && c <= 'Z') c += 32; if (c != w[i]) return false; i++; }
    if (p[i] && p[i] != ' ' && p[i] != '\t' && p[i] != ':') return false;
    p += i;
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    return true;
}

void parse(Test& t, const char* s, int n) {
    int sum = 0, line_no = 0;
    char ln[320];
    auto bad = [&](const char* why) {
        if (t.problem[0]) return;
        char d[12]; dec(d, (uint64_t)line_no);
        sc(t.problem, "line ", sizeof(t.problem)); int k = sl(t.problem);
        sc(t.problem + k, d, (int)sizeof(t.problem) - k); k = sl(t.problem);
        sc(t.problem + k, ": ", (int)sizeof(t.problem) - k); k = sl(t.problem);
        sc(t.problem + k, why, (int)sizeof(t.problem) - k);
    };
    int i = 0;
    if (n >= 3 && (uint8_t)s[0] == 0xEF && (uint8_t)s[1] == 0xBB) i = 3;   // notepad's bom
    while (i < n) {
        int k = 0;
        while (i < n && s[i] != '\n') { if (s[i] != '\r' && k < (int)sizeof(ln) - 1) ln[k++] = s[i] == '\t' ? ' ' : s[i]; i++; }
        i++; line_no++;
        while (k > 0 && ln[k - 1] == ' ') k--;
        ln[k] = 0;
        const char* p = ln;
        while (*p == ' ') p++;
        if (!*p || *p == '#') continue;
        if (word(p, "title")) { sc(t.title, p, sizeof(t.title)); continue; }
        if (word(p, "by"))    { sc(t.by, p, sizeof(t.by)); continue; }
        if (word(p, "why"))   { sc(t.why, p, sizeof(t.why)); continue; }
        if (word(p, "group")) { sc(t.group, p, sizeof(t.group)); continue; }
        if (word(p, "time"))  { t.secs = plain_secs(p); continue; }
        if (word(p, "watch")) { if (t.nwatch < MAX_RULES) sc(t.watch[t.nwatch++], p, 32); else bad("more than 6 watch lines"); continue; }
        if (word(p, "need"))  { if (t.nneed < MAX_RULES) sc(t.need[t.nneed++], p, 72); else bad("more than 6 need lines"); continue; }
        if (word(p, "bad"))   { if (t.nbad < MAX_RULES) sc(t.bad[t.nbad++], p, 72); else bad("more than 6 bad lines"); continue; }
        if (t.nsteps >= MAX_STEPS) { bad("more than 24 steps"); continue; }
        Step& st = t.steps[t.nsteps];
        st = Step{};
        if (word(p, "do"))         { st.kind = K_DO; sc(st.text, p, sizeof(st.text)); st.secs = take_secs(st.text); sum += st.secs ? st.secs + 3 : 15; }
        else if (word(p, "say"))   { st.kind = K_SAY; sc(st.text, p, sizeof(st.text)); sum += 5; }
        else if (word(p, "wait"))  { st.kind = K_WAIT; st.secs = plain_secs(p); if (!st.secs) bad("wait needs seconds"); sc(st.text, "One moment", sizeof(st.text)); sum += st.secs; }
        else if (word(p, "open"))  { st.kind = K_OPEN; sc(st.text, p, sizeof(st.text)); sum += 3; }
        else if (word(p, "run"))   { st.kind = K_RUN; sc(st.text, p, sizeof(st.text)); sum += 5; }
        else if (word(p, "scene")) { st.kind = K_SCENE; sc(st.text, p, sizeof(st.text)); st.secs = take_secs(st.text); if (!st.secs) st.secs = 8; sum += st.secs + 5; }
        else if (word(p, "rate"))  { st.kind = K_RATE; sc(st.text, p, sizeof(st.text)); sum += 5; }
        else if (word(p, "write")) { st.kind = K_WRITE; sc(st.text, p, sizeof(st.text)); sum += 15; }
        else if (word(p, "ask")) {
            st.kind = K_ASK;
            int a = 0; while (p[a] && p[a] != '|') a++;
            int e = a; while (e > 0 && p[e - 1] == ' ') e--;
            sc(st.text, p, e + 1 < (int)sizeof(st.text) ? e + 1 : (int)sizeof(st.text));
            const char* q = p[a] ? p + a + 1 : "Yes, No";
            while (*q && st.nopts < 5) {
                while (*q == ' ' || *q == ',') q++;
                int m = 0; while (q[m] && q[m] != ',') m++;
                int z = m; while (z > 0 && q[z - 1] == ' ') z--;
                if (z > 0) { sc(st.opts[st.nopts], q, z + 1 < 28 ? z + 1 : 28); st.nopts++; }
                q += m;
            }
            sum += 5;
        }
        else { bad("this word is not known"); continue; }
        if (!st.text[0]) { bad("the text is missing"); continue; }
        t.nsteps++;
    }
    if (!t.title[0]) sc(t.title, t.file, sizeof(t.title));
    if (!t.group[0]) sc(t.group, "Other", sizeof(t.group));
    if (!t.by[0]) sc(t.by, "unknown", sizeof(t.by));
    if (!t.secs) t.secs = sum;
    if (!t.nsteps && !t.problem[0]) sc(t.problem, "the file has no steps", sizeof(t.problem));
}

bool is_test(const char* n) {
    int k = sl(n);
    if (k < 5 || n[0] == '.' || n[0] == '~') return false;
    if (n[k - 4] != '.' || up(n[k - 3]) != 'T' || up(n[k - 2]) != 'X' || up(n[k - 1]) != 'T') return false;
    const char* skip = "README";
    int i = 0; while (skip[i] && up(n[i]) == skip[i]) i++;
    if (!skip[i]) return false;
    if (up(n[0]) == 'R' && k == 9) { bool d = true; for (int j = 1; j < 5; j++) if (n[j] < '0' || n[j] > '9') d = false; if (d) return false; }   // R0001.TXT is a result
    return true;
}

const uint32_t FILE_CAP = 16384;

void add(const char* file, bool home, const char* data, int n) {
    if (g_n >= MAX_TESTS) return;
    Test* t = &g_tests[g_n];
    Verdict keep = V_NONE; char kf[16] = { 0 };
    // a reload keeps what already ran in this session
    if (seq(t->file, file)) { keep = t->last; sc(kf, t->last_file, sizeof(kf)); }
    *t = Test{};
    sc(t->file, file, sizeof(t->file)); t->home = home; t->last = keep; sc(t->last_file, kf, sizeof(t->last_file));
    parse(*t, data, n);
    if (t->problem[0]) slog("cannot use ", file, t->problem);
    __atomic_store_n(&g_n, g_n + 1, __ATOMIC_RELEASE);
}

void do_load() {
    g_n = 0;
    char* buf = (char*)kui::Alloc(FILE_CAP + 1);
    if (!buf) return;
    if (DiskLog::Ready()) {
        const int MAXE = 256;
        DiskLog::DirEnt* e = (DiskLog::DirEnt*)kui::Alloc(sizeof(DiskLog::DirEnt) * MAXE);
        int n = e ? DiskLog::ListDirEntries("DEBUG", e, MAXE) : -1;
        for (int i = 0; i < n; i++) {
            if ((e[i].attr & 0x10) || !e[i].size || e[i].size > FILE_CAP) continue;
            char nm[16]; int k = 0;            // "NAME    TXT" to NAME.TXT
            for (int j = 0; j < 8 && e[i].name83[j] != ' '; j++) nm[k++] = e[i].name83[j];
            nm[k++] = '.';
            for (int j = 8; j < 11 && e[i].name83[j] != ' '; j++) nm[k++] = e[i].name83[j];
            nm[k] = 0;
            if (!is_test(nm)) continue;
            char path[32]; sc(path, "DEBUG/", sizeof(path)); sc(path + 6, nm, sizeof(path) - 6);
            uint32_t got = 0;
            if (DiskLog::ReadPathFile(path, buf, FILE_CAP, &got) == 0) add(nm, false, buf, (int)got);
        }
        if (e) kui::Free(e);
    }
    kui::DirEntry* d = (kui::DirEntry*)kui::Alloc(sizeof(kui::DirEntry) * 64);
    int n = d ? kui::Fs::ListDir("/home/user/Debug", d, 64) : 0;
    for (int i = 0; i < n; i++) {
        if (d[i].dir || !is_test(d[i].name) || sl(d[i].name) > 22) continue;
        char path[96]; sc(path, "/home/user/Debug/", sizeof(path)); sc(path + 17, d[i].name, sizeof(path) - 17);
        int got = kui::Fs::ReadFile(path, buf, (int)FILE_CAP);
        if (got > 0) add(d[i].name, true, buf, got);
    }
    if (d) kui::Free(d);
    kui::Free(buf);
    char c[12]; dec(c, (uint64_t)g_n); slog("tests found: ", c);
}

void do_run() {
    const Step& st = g_tests[g_cur].steps[g_step];
    static char out[16384];
    out[0] = 0;
    bool ok = true;
    // the file can come from anybody who can write the folder: the same question the terminal asks
    if (AdminGate::ShellCommandNeedsElevation(st.text)) ok = AdminGate::AuthorizeUser("Debug Mode runs a command", st.text);
    if (ok) KuronoShell::Execute(st.text, out, (int)sizeof(out));
    put(ok ? "  output:\n" : "  not run: the approval was denied\n");
    for (int i = 0; out[i];) { int k = 0; while (out[i + k] && out[i + k] != '\n') k++; put("  | "); putn(out + i, k); put("\n"); i += k; if (out[i]) i++; }
}

void do_save() {
    Test& t = g_tests[g_cur];
    static const int LCAP = 1000;
    static char chunk[8192], ln[LCAP + 1];
    bool need[MAX_RULES] = { false }; int badi = -1, kept = 0;
    char bad_line[100] = { 0 };
    put("log:\n");
    uint64_t end = SerialLogger::StreamTotal(), pos = g_from;
    uint32_t ring = SerialLogger::StreamRingSize();
    if (ring && end > ring && pos < end - ring + 4096) { pos = end - ring + 4096; put("  (the start of the log was overwritten)\n"); }
    int k = 0;
    while (pos < end) {
        uint32_t want = end - pos < sizeof(chunk) ? (uint32_t)(end - pos) : (uint32_t)sizeof(chunk);
        uint32_t got = SerialLogger::StreamRead(pos, chunk, want);
        if (!got) break;
        pos += got;
        for (uint32_t i = 0; i < got; i++) {
            char c = chunk[i];
            if (c != '\n' && k < LCAP) { if (c != '\r') ln[k++] = c; continue; }
            if (c != '\n') continue;
            ln[k] = 0;
            if (!has(ln, k, "[dbg]")) {
                for (int r = 0; r < t.nneed; r++) if (has(ln, k, t.need[r])) need[r] = true;
                for (int r = 0; r < t.nbad; r++) if (badi < 0 && has(ln, k, t.bad[r])) { badi = r; sc(bad_line, ln, sizeof(bad_line)); }
                for (int r = 0; r < t.nwatch; r++) if (has(ln, k, t.watch[r])) { put("  | "); putn(ln, k); put("\n"); kept++; break; }
            }
            k = 0;
        }
    }
    Result res = Result{};
    res.lines = kept;
    res.secs = (int)((kui::NowMs() - g_t0) / 1000);
    int miss = -1;
    for (int r = 0; r < t.nneed; r++) if (!need[r]) { miss = r; break; }
    if (g_stopped) { res.v = V_STOPPED; sc(res.why, "Stopped before the end", sizeof(res.why)); }
    else if (badi >= 0) { res.v = V_FAIL; sc(res.why, "The log has: ", sizeof(res.why)); int n = sl(res.why); sc(res.why + n, bad_line, (int)sizeof(res.why) - n); }
    else if (miss >= 0) { res.v = V_FAIL; sc(res.why, "The log does not have: ", sizeof(res.why)); int n = sl(res.why); sc(res.why + n, t.need[miss], (int)sizeof(res.why) - n); }
    else if (t.nneed || t.nbad) { res.v = V_PASS; sc(res.why, "The log has everything the test asked for", sizeof(res.why)); }
    else { res.v = V_DONE; sc(res.why, "Your answers and the log are saved", sizeof(res.why)); }
    static const char* vn[] = { "NONE", "PASS", "FAIL", "DONE", "STOPPED" };
    put("verdict: "); put(vn[res.v]); put("\nreason: "); put(res.why); put("\nseconds: "); num((uint64_t)res.secs); put("\nend\n");

    // the next free number
    int no = 1;
    if (DiskLog::Ready()) {
        const int MAXE = 256;
        DiskLog::DirEnt* e = (DiskLog::DirEnt*)kui::Alloc(sizeof(DiskLog::DirEnt) * MAXE);
        int n = e ? DiskLog::ListDirEntries("DEBUG", e, MAXE) : 0;
        for (int i = 0; i < n; i++) {
            const char* m = e[i].name83; int v = 0; bool d = m[0] == 'R' && m[5] == ' ';
            for (int j = 1; j < 5 && d; j++) { if (m[j] < '0' || m[j] > '9') d = false; else v = v * 10 + m[j] - '0'; }
            if (d && v >= no) no = v + 1;
        }
        if (e) kui::Free(e);
    }
    char nm[16] = "R0000.TXT";
    for (int i = 4, v = no; i > 0; i--) { nm[i] = (char)('0' + v % 10); v /= 10; }
    char path[40]; sc(path, "DEBUG/", sizeof(path)); sc(path + 6, nm, sizeof(path) - 6);
    if (DiskLog::Ready() && no < 10000) res.saved = DiskLog::WritePathFile(path, g_out, g_on) == 0;
    if (!res.saved) {
        kui::Fs::Mkdirs("/home/user/Debug");
        char hp[64]; sc(hp, "/home/user/Debug/", sizeof(hp)); sc(hp + 17, nm, sizeof(hp) - 17);
        res.saved = kui::Fs::WriteFile(hp, g_out, (int)g_on);
    }
    sc(res.file, nm, sizeof(res.file));
    slog("result ", vn[res.v], " "); slog(t.title, " -> ", nm);
    t.last = res.v; sc(t.last_file, nm, sizeof(t.last_file));
    g_last = res;
    DiskLog::Flush();
}

void worker() {
    for (;;) {
        int j = __atomic_load_n(&g_job, __ATOMIC_ACQUIRE);
        if (j == J_NONE) { Scheduler::SleepMs(30); continue; }
        if (j == J_LOAD) { do_load(); g_loading = false; }
        else if (j == J_RUN) do_run();
        else if (j == J_SAVE) do_save();
        __atomic_store_n(&g_job, (int)J_NONE, __ATOMIC_RELEASE);
    }
}

bool post(int j) {
    if (!g_up) {
        if (!g_tests) { g_tests = (Test*)kui::Alloc(sizeof(Test) * MAX_TESTS); if (g_tests) for (int i = 0; i < MAX_TESTS; i++) g_tests[i] = Test{}; }
        if (!g_out) { g_out = (char*)kui::Alloc(OUT_CAP); if (g_out) g_out[0] = 0; }
        if (!g_tests || !g_out) return false;
        if (!Scheduler::SpawnKernelProcess("debugmode", worker, PRIO_NORMAL, 512, 8192)) return false;
        g_up = true;
    }
    int none = J_NONE;
    return __atomic_compare_exchange_n(&g_job, &none, j, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

}  // namespace

void Load() { if (g_loading) return; g_loading = true; if (!post(J_LOAD)) g_loading = false; }
bool Loading() { return g_loading; }
int  Count() { return g_loading ? 0 : __atomic_load_n(&g_n, __ATOMIC_ACQUIRE); }
const Test* Get(int i) { return g_tests && i >= 0 && i < g_n ? &g_tests[i] : nullptr; }
bool Busy() { return __atomic_load_n(&g_job, __ATOMIC_ACQUIRE) != J_NONE; }
const Result& Last() { return g_last; }

bool Start(int i) {
    const Test* t = Get(i);
    if (!t || t->problem[0] || Busy()) return false;
    g_cur = i; g_step = -1; g_stopped = false; g_on = 0; g_t0 = kui::NowMs();
    RTC::Date rd = RTC::Date(); RTC::Time rt = RTC::Time();
    char when[24] = "unknown";
    if (RTC::ReadDateTime(rd, rt)) {
        auto two = [&](int at, int v) { when[at] = (char)('0' + v / 10 % 10); when[at + 1] = (char)('0' + v % 10); };
        two(0, rd.year / 100); two(2, rd.year % 100); when[4] = '-'; two(5, rd.mon); when[7] = '-'; two(8, rd.dom); when[10] = ' ';
        two(11, rt.h); when[13] = ':'; two(14, rt.m); when[16] = ':'; two(17, rt.s); when[19] = 0;
    }
    put("KURONO DEBUG RESULT 1\ntest: "); put(t->file);
    put("\ntitle: "); put(t->title); put("\nby: "); put(t->by);
    put("\nwhen: "); put(when);
    put("\nbuild: "); { uint64_t b = KPanicLog::BuildId(); char h[17]; for (int k = 15; k >= 0; k--) { h[k] = "0123456789abcdef"[b & 15]; b >>= 4; } h[16] = 0; put(h); }
    put("\nuptime_ms: "); num(g_t0); put("\nsteps:\n");
    g_from = SerialLogger::StreamTotal();
    slog("start ", t->title);
    return true;
}

void StepBegin(int s) {
    const Test* t = Get(g_cur);
    if (!t || s < 0 || s >= t->nsteps) return;
    static const char* kn[] = { "do", "say", "wait", "open", "run", "scene", "ask", "rate", "write" };
    g_step = s; g_step_t0 = kui::NowMs();
    put("- "); num((uint64_t)(s + 1)); put(" at "); num(g_step_t0 - g_t0); put(" ms, "); put(kn[t->steps[s].kind]); put(": "); put(t->steps[s].text); put("\n");
    slog("step ", kn[t->steps[s].kind], " begins");
}

void Answer(int s, const char* text) {
    (void)s;
    put("  answer after "); num(kui::NowMs() - g_step_t0); put(" ms: "); put(text); put("\n");
}

// one of the scripted scenes of ui/fluid_bench: drag, resize, anim, scroll-files, alt-tab, ...
bool Scene(int s) {
    const Test* t = Get(g_cur);
    if (!t || s < 0 || s >= t->nsteps || FluidBench::Running()) return false;
    char c[160], n[12]; sc(c, "kurono.fluid=", sizeof(c)); int k = sl(c);
    for (const char* p = t->steps[s].text; *p && k < 60; p++) if ((*p >= 'a' && *p <= 'z') || *p == '-' || *p == ',') c[k++] = *p;
    c[k] = 0; dec(n, (uint64_t)t->steps[s].secs);
    sc(c + k, " kurono.fluid.delay=600 kurono.fluid.raw=0 kurono.fluid.secs=", (int)sizeof(c) - k); k = sl(c); sc(c + k, n, (int)sizeof(c) - k);
    FluidBench::Configure(c);
    return FluidBench::Running();
}
bool SceneRunning() { return FluidBench::Running(); }

bool RunCommand(int s) { g_step = s; return post(J_RUN); }
void Finish(bool stopped) { g_stopped = stopped; post(J_SAVE); }

}  // namespace DebugTests

// end of file.
