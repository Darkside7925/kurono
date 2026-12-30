// Settings > Printers, and the print dialog of kurono's own apps: an app leaves the
// document in /run/kprint/request and opens Settings
#include "settings_kit.h"
#include "system_settings.h"
#include "../system/print_service.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"

namespace {
using namespace SettingsUI;

char st[6000];
char req_path[256], req_title[96], out_path[256], ranges[32], addr[160];
int  p_sel, copies = 1, paper, colour, sides, quality = 1;
bool req;

void cpy(char* d, const char* s, int cap) { int i = 0; while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; } d[i] = 0; }
void app(char* d, const char* s, int cap) { int n = 0; while (d[n]) n++; cpy(d + n, s, cap - n); }
bool eq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

// split the status into lines and tab separated fields, in place
struct Line { char* f[11]; int n; };
Line lines[64];
int  nlines;
void parse() {
    PrintService::ReadStatus(st, sizeof(st));
    nlines = 0;
    char* p = st;
    while (*p && nlines < 64) {
        Line& l = lines[nlines++];
        l.n = 0;
        l.f[l.n++] = p;
        while (*p && *p != '\n') {
            if (*p == '\t' && l.n < 11) { *p = 0; l.f[l.n++] = p + 1; }
            p++;
        }
        if (*p) *p++ = 0;
    }
}
const char* fld(const Line& l, int i) { return i < l.n ? l.f[i] : ""; }

void command(const char* a, const char* b = nullptr, const char* c = nullptr) {
    char line[600];
    cpy(line, a, sizeof(line));
    if (b) { app(line, "\t", sizeof(line)); app(line, b, sizeof(line)); }
    if (c) { app(line, "\t", sizeof(line)); app(line, c, sizeof(line)); }
    PrintService::Command(line);
    Graphics::MarkUIDirty();
}

const char* const k_paper[]     = { "Printer default", "A4", "Letter", "Legal", "A5", "4 x 6 photo" };
const char* const k_paper_kw[]  = { "", "iso_a4_210x297mm", "na_letter_8.5x11in", "na_legal_8.5x14in",
                                    "iso_a5_148x210mm", "na_index-4x6_4x6in" };
const char* const k_colour[]    = { "Colour", "Black and white" };
const char* const k_sides[]     = { "One side", "Long edge", "Short edge" };
const char* const k_quality[]   = { "Draft", "Normal", "High" };

void print_now(const char* printer) {
    static char line[900];
    char n[8];
    bool pdf = eq(printer, "PDF");
    cpy(line, "print\t", sizeof(line));
    app(line, printer, sizeof(line)); app(line, "\t", sizeof(line));
    app(line, req_path, sizeof(line)); app(line, "\t", sizeof(line));
    app(line, req_title, sizeof(line)); app(line, "\t", sizeof(line));
    n[0] = (char)('0' + copies / 10); n[1] = (char)('0' + copies % 10); n[2] = 0;
    app(line, "copies=", sizeof(line)); app(line, n, sizeof(line));
    if (paper > 0) { app(line, " media=", sizeof(line)); app(line, k_paper_kw[paper], sizeof(line)); }
    if (!pdf) {
        app(line, colour ? " color=0" : " color=1", sizeof(line));
        app(line, sides == 0 ? " sides=one-sided" : sides == 1 ? " sides=long" : " sides=short", sizeof(line));
        app(line, quality == 0 ? " quality=3" : quality == 2 ? " quality=5" : " quality=4", sizeof(line));
    }
    if (ranges[0]) { app(line, " pages=", sizeof(line)); app(line, ranges, sizeof(line)); }
    if (pdf) { app(line, " out=", sizeof(line)); app(line, out_path, sizeof(line)); }
    PrintService::Command(line);
}

void on_show() {
    PrintService::Command("refresh");
    PrintService::Command("discover");
}

void dialog() {
    static const char* names[20];
    static int which[20];
    int n = 0, def = 0;
    for (int i = 0; i < nlines && n < 16; i++) {
        if (!eq(lines[i].f[0], "printer") && !eq(lines[i].f[0], "found")) continue;
        if (eq(lines[i].f[0], "printer") && fld(lines[i], 3)[0] == '1') def = n;
        which[n] = i;
        names[n++] = fld(lines[i], 1);
    }
    names[n++] = "Save as PDF";
    static bool picked;
    if (!picked && n > 1) { p_sel = def; picked = true; }
    if (p_sel >= n) p_sel = n - 1;
    bool pdf = p_sel == n - 1;

    Group("Print");
    Info("Document", req_title, req_path);
    Dropdown("Printer", names, n, &p_sel, nullptr);
    Dropdown("Paper", k_paper, 6, &paper, nullptr);
    if (pdf) {
        TextField("Save to", out_path, sizeof(out_path), "/home/user/document.pdf", 0);
    } else {
        Slider("Copies", &copies, 1, 20, 1, nullptr, nullptr);
        Segmented("Colour", k_colour, 2, &colour, nullptr);
        Segmented("Two sided", k_sides, 3, &sides, nullptr);
        Segmented("Quality", k_quality, 3, &quality, nullptr);
    }
    TextField("Pages", ranges, sizeof(ranges), "all, or 1-3,5", 0);
    const char* bt[2] = { "Cancel", pdf ? "Save" : "Print" }; static const int bk[2] = { BTN_SECONDARY, BTN_PRIMARY };
    const int hit = Buttons(bt, bk, 2);
    const bool go = hit == 1, no = hit == 0;
    EndGroup();
    if (go) print_now(pdf ? "PDF" : names[p_sel]);
    if (go || no) { PrintService::ClearRequest(); req = false; picked = false; ranges[0] = 0; copies = 1; Graphics::MarkUIDirty(); }
}

void build() {
    if (Drawing()) Graphics::RequestFrameAt(Timer::GetRealMs() + 1000);
    if (!PrintService::Enabled()) {
        Group("Printing");
        Info("Printing", "Off, by the boot option kurono.print=0");
        EndGroup();
        return;
    }
    static uint32_t last, ping;
    // the service stops when idle: keep it while this page is shown
    if (Drawing() && Timer::GetRealMs() - ping > 60000) { ping = Timer::GetRealMs(); PrintService::Command("refresh"); }
    char path[256], title[96];
    if (PrintService::ReadRequest(path, sizeof(path), title, sizeof(title))) {
        if (!req || !eq(path, req_path)) {
            cpy(req_path, path, sizeof(req_path));
            cpy(req_title, title, sizeof(req_title));
            cpy(out_path, "/home/user/", sizeof(out_path));
            app(out_path, title, sizeof(out_path));
            app(out_path, ".pdf", sizeof(out_path));
            req = true;
        }
    } else req = false;
    // one read per frame: every pass of a frame has to see the same rows
    if (Drawing() || Timer::GetRealMs() - last > 500 || !nlines) { last = Timer::GetRealMs(); parse(); }
    if (req) dialog();

    for (int i = 0; i < nlines; i++)
        if (eq(lines[i].f[0], "error")) {
            Group("Last problem");
            Info("", fld(lines[i], 1), nullptr, T().danger);
            EndGroup();
        }

    int shown = 0;
    for (int i = 0; i < nlines; i++) {
        const Line& l = lines[i];
        if (!eq(l.f[0], "printer")) continue;
        shown++;
        PushId(100 + i);
        char value[200], sub[300];
        cpy(value, fld(l, 4), sizeof(value));
        if (fld(l, 5)[0]) { app(value, ", ", sizeof(value)); app(value, fld(l, 5), sizeof(value)); }
        if (fld(l, 3)[0] == '1') app(value, ", default", sizeof(value));
        cpy(sub, fld(l, 6), sizeof(sub));
        app(sub, "  ", sizeof(sub));
        app(sub, fld(l, 2), sizeof(sub));
        if (shown == 1) Group("Your printers");
        Info(fld(l, 1), value, sub, fld(l, 5)[0] ? T().warn : eq(fld(l, 4), "unreachable") ? T().danger : T().success);
        {
            static const char* const bt[3] = { "Remove", "Print a test page", "Use by default" }; static const int bk[3] = { BTN_DESTRUCTIVE, BTN_SECONDARY, BTN_SECONDARY };
            const int hit = Buttons(bt, bk, fld(l, 3)[0] == '1' ? 2 : 3);
            if (hit == 0) command("remove", fld(l, 1));
            if (hit == 1) command("test", fld(l, 1));
            if (hit == 2) command("default", fld(l, 1));
        }
        PopId();
    }
    if (shown) EndGroup();
    else {
        Group("Your printers", "Saving as PDF works without one.");
        Info("Your printers", "None yet");
        EndGroup();
    }

    Group("On your network");
    int found = 0;
    for (int i = 0; i < nlines; i++) {
        const Line& l = lines[i];
        if (!eq(l.f[0], "found")) continue;
        found++;
        PushId(200 + i);
        if (Button(fld(l, 1), "Add", BTN_SECONDARY, fld(l, 3))) command("add", fld(l, 1), fld(l, 2));
        PopId();
    }
    bool searching = nlines && eq(fld(lines[0], 2), "searching");
    if (Button(searching ? "Looking" : found ? "Not in the list" : "Nothing new was found", "Look again", BTN_SECONDARY, nullptr)) command("discover");
    TextField("Address", addr, sizeof(addr), "192.168.1.20", 0);
    static const char* const ab[1] = { "Add it" }; static const int ak[1] = { BTN_PRIMARY };
    if (addr[0] && Buttons(ab, ak, 1) == 0) { command("add", "", addr); addr[0] = 0; }
    EndGroup();

    int jobs = 0;
    for (int i = 0; i < nlines; i++) {
        const Line& l = lines[i];
        if (!eq(l.f[0], "job")) continue;
        if (!jobs++) Group("Queue");
        PushId(300 + i);
        char sub[300];
        cpy(sub, fld(l, 2), sizeof(sub));
        app(sub, ": ", sizeof(sub));
        app(sub, fld(l, 6), sizeof(sub));
        bool active = eq(fld(l, 3), "waiting") || eq(fld(l, 3), "printing") || eq(fld(l, 3), "held");
        Info(fld(l, 4), fld(l, 3), sub, eq(fld(l, 3), "failed") ? T().danger : 0);
        static const char* const cb[1] = { "Cancel it" }; static const int ck[1] = { BTN_DESTRUCTIVE };
        if (active && Buttons(cb, ck, 1) == 0) command("cancel", fld(l, 1));
        PopId();
    }
    if (jobs) EndGroup();
}
}  // namespace

extern const SettingsModule g_printers_module = {
    "printers", "Printers", "", on_show, nullptr, nullptr, nullptr, build
};
