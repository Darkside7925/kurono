// vt_test.cpp: host test of the terminal's screen emulator (row ring, scrollback). run: tools/terminal/vt_test.sh
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <string>
#include "vt.h"
#include "../../src/kernel/heap.h"

// the kernel heap, with a switch to run out
static bool oom;
void* KernelHeap::Alloc(size_t n) { return oom ? nullptr : malloc(n); }
void KernelHeap::Free(void* q) { free(q); }

static int fails, checks;
#define CHECK(x) do { checks++; if (!(x)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

static void feed(Vt& v, const char* s) { v.Feed((const uint8_t*)s, (int)strlen(s)); }
static std::string text(const VtCell* row, int cols) {
    std::string s;
    for (int c = 0; c < cols; c++) { uint32_t cp = row[c].cp; s += cp == 0xFFFFFFFFu ? '~' : cp == 0 ? ' ' : cp < 128 ? (char)cp : '?'; }
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}
static std::string line(const Vt& v, int r) { return text(&v.Cell(r, 0), v.Cols()); }
static std::string hist(const Vt& v, int i) { const VtCell* h = v.HistLine(i); return h ? text(h, v.Cols()) : "<none>"; }
static std::string screen(const Vt& v) { std::string s; for (int r = 0; r < v.Rows(); r++) s += line(v, r) + "|"; return s; }
static void num(Vt& v, int a, int b) { char t[32]; for (int i = a; i <= b; i++) { snprintf(t, sizeof t, "%sL%d", i == a ? "" : "\r\n", i); feed(v, t); } }
static Vt* fresh(int cols, int rows) { Vt* v = new Vt; v->Init(cols, rows, 0xFFEEEEEE, 0xFF101010); return v; }

int main() {
    Vt* p = fresh(20, 4); Vt& v = *p;
    // scroll and scrollback
    num(v, 1, 6);
    CHECK(screen(v) == "L3|L4|L5|L6|"); CHECK(v.HistCount() == 2); CHECK(hist(v, 0) == "L2"); CHECK(hist(v, 1) == "L1");
    CHECK(v.Pushed() == 2);
    // many times round the ring: the newest VT_SCROLLBACK lines in order
    feed(v, "\x1b[2J\x1b[3J\x1b[H"); CHECK(v.HistCount() == 0);
    num(v, 1, 3 * VT_SCROLLBACK + 7);
    CHECK(v.HistCount() == VT_SCROLLBACK);
    for (int i = 0; i < VT_SCROLLBACK; i++) { char t[16]; snprintf(t, sizeof t, "L%d", 3 * VT_SCROLLBACK + 7 - 4 - i); if (hist(v, i) != t) { CHECK(hist(v, i) == t); break; } }
    CHECK(v.Pushed() >= 3 * VT_SCROLLBACK);
    // a scroll region keeps the rest and feeds no history unless it starts at the top
    Vt* q = fresh(20, 5); Vt& w = *q;
    num(w, 1, 5); feed(w, "\x1b[2;4r\x1b[4;1H\n");
    CHECK(screen(w) == "L1|L3|L4||L5|"); CHECK(w.HistCount() == 0);
    feed(w, "\x1b[2;1H\x1bM"); CHECK(screen(w) == "L1||L3|L4|L5|");
    feed(w, "\x1b[1;3r\x1b[3;1H\n"); CHECK(screen(w) == "|L3||L4|L5|"); CHECK(w.HistCount() == 1); CHECK(hist(w, 0) == "L1");
    // insert and delete lines, scroll up/down commands
    feed(w, "\x1b[r\x1b[2J\x1b[3J\x1b[H"); num(w, 1, 5);
    feed(w, "\x1b[2;1H\x1b[2L"); CHECK(screen(w) == "L1|||L2|L3|");
    feed(w, "\x1b[2M"); CHECK(screen(w) == "L1|L2|L3|||"); CHECK(w.HistCount() == 0);
    feed(w, "\x1b[H\x1b[M"); CHECK(screen(w) == "L2|L3||||"); CHECK(w.HistCount() == 0);
    feed(w, "\x1b[T"); CHECK(screen(w) == "|L2|L3|||");
    feed(w, "\x1b[S"); CHECK(screen(w) == "L2|L3||||"); CHECK(w.HistCount() == 0);
    feed(w, "\x1b[99S"); CHECK(screen(w) == "|||||"); feed(w, "\x1b[99T"); CHECK(screen(w) == "|||||");
    // insert and delete characters, erase
    feed(w, "\x1b[Habcdef\x1b[1;3H\x1b[2@"); CHECK(line(w, 0) == "ab  cdef");
    feed(w, "\x1b[3P"); CHECK(line(w, 0) == "abdef"); feed(w, "\x1b[1K"); CHECK(line(w, 0) == "   ef");
    // alternate screen: its own rows, no history, the main screen comes back
    feed(w, "\x1b[2J\x1b[3J\x1b[H"); num(w, 1, 6); std::string main_scr = screen(w); int hn = w.HistCount();
    feed(w, "\x1b[?1049h"); CHECK(screen(w) == "|||||"); CHECK(w.AltScreen());
    num(w, 10, 30); CHECK(screen(w) == "L26|L27|L28|L29|L30|"); CHECK(w.HistCount() == hn);
    feed(w, "\x1b[?1049l"); CHECK(screen(w) == main_scr); CHECK(!w.AltScreen());
    // resize: fewer rows push the top into history, more rows come back blank
    w.Resize(20, 3); CHECK(screen(w) == "L4|L5|L6|"); CHECK(hist(w, 0) == "L3"); CHECK(hist(w, 1) == "L2");
    w.Resize(40, 6); CHECK(screen(w) == "L4|L5|L6||||"); CHECK(line(w, 5).empty());
    feed(w, "\x1b[6;1Hx\n"); CHECK(line(w, 4) == "x"); CHECK(hist(w, 0) == "L4");
    // wrap, wide characters, synchronized output shows the old frame until the end
    Vt* s = fresh(10, 3); Vt& x = *s; x.SetNow(0);
    feed(x, "123456789\xe4\xb8\xad" "ab"); CHECK(line(x, 0) == "123456789"); CHECK(line(x, 1) == "?~ab");
    feed(x, "\x1b[?2026h\x1b[2J\x1b[Hnew"); CHECK(line(x, 0) == "123456789"); feed(x, "\x1b[?2026l"); CHECK(line(x, 0) == "new");
    // a bare backspace or return must mark the screen dirty (the cursor moved)
    x.ClearDirty(); feed(x, "\b"); CHECK(x.Dirty()); x.ClearDirty(); feed(x, "\r"); CHECK(x.Dirty()); x.ClearDirty(); feed(x, "\a"); CHECK(!x.Dirty());
    // a theme change recolours what carried the old defaults, rows stay where they are
    x.SetDefaults(0xFF000000, 0xFFFFFFFF); CHECK(line(x, 0) == "new"); CHECK(x.Cell(0, 0).bg == 0xFFFFFFFF);
    // the grid follows the window: far past the old 200x80, and narrow -> wide keeps the hidden text
    Vt* b = fresh(80, 24); Vt& y = *b; size_t small = y.Bytes();
    CHECK(small < 1024 * 1024);
    y.Resize(640, 240); CHECK(y.Cols() == 640 && y.Rows() == 240);
    feed(y, "\x1b[1;630Hright-end\x1b[240;1Hbottom"); CHECK(line(y, 0).substr(629) == "right-end"); CHECK(line(y, 239) == "bottom");
    num(y, 1, 300); CHECK(hist(y, 0) == "L60"); CHECK(y.Cell(239, 0).cp == 'L');
    feed(y, "\x1b[2J\x1b[3J\x1b[H"); for (int i = 0; i < 300; i++) feed(y, "\x1b[500Gfar\r\n");
    y.Resize(100, 30); CHECK(hist(y, 0).empty()); y.Resize(640, 240);
    CHECK(hist(y, 0).size() == 502 && hist(y, 0).substr(499) == "far");
    y.Resize(1000, 300); CHECK(y.Cols() == 1000); CHECK(hist(y, 0).substr(499) == "far");
    y.Resize(5000, 5000); CHECK(y.Cols() == VT_MAXC && y.Rows() == VT_MAXR);
    // a line blanked with a colour (a scroll under it) stays coloured when the window grows past what was allocated
    Vt* g = fresh(40, 5); feed(*g, "\x1b[44m\x1b[5;1H\n\x1b[0m"); uint32_t blue = g->Cell(4, 39).bg;
    CHECK(blue != 0xFF101010); g->Resize(600, 5); CHECK(g->Cell(4, 39).bg == blue); CHECK(g->Cell(4, 199).bg == blue); CHECK(g->Cell(4, 599).bg == blue);
    CHECK(g->Cell(0, 599).bg == 0xFF101010);
    // no memory: the old size and text stay
    Vt* m = fresh(20, 4); num(*m, 1, 6); oom = true; m->Resize(500, 100);
    CHECK(m->Cols() == 20 && m->Rows() == 4); CHECK(screen(*m) == "L3|L4|L5|L6|"); feed(*m, "x"); CHECK(line(*m, 3) == "L6x");
    Vt* n = new Vt; CHECK(!n->Init(80, 24, 1, 2)); feed(*n, "abc"); CHECK(n->Cols() == 0); oom = false;
    CHECK(n->Init(80, 24, 1, 2));
    delete p; delete q; delete s; delete b; delete g; delete m; delete n;
    printf("vt_test: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
// end of file.
