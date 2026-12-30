#pragma once
// mouse selection and pasting for kurono's terminal grids: the kernel terminal (both its line
// buffer and its pty screen), the ring-3 terminal and the alpine / debian window. a terminal
// numbers its lines so that a number stays with its line while output scrolls, and hands
// them over through one row function. header only, the same code in the kernel and in ring 3.

#include "../kernel/types.h"
#include "../kernel/heap.h"
#include "vt.h"

namespace TermSel {

enum { MAXC = 1024, WIDE_TAIL = 0xFFFFFFFFu };

// fill cp[0..max) with the line's code points (0 = blank), return how many cells it has,
// -1 when there is no such line. wrapped: the next line continues this one.
typedef int (*RowFn)(void* ctx, int64_t line, uint32_t* cp, int max, bool* wrapped);

struct Sel {
    bool     on = false;          // something is selected
    bool     dragging = false;
    int      unit = 0;            // 0 cells, 1 words, 2 lines
    int64_t  al = 0, hl = 0;      // anchor and head lines
    int      ac = 0, hc = 0;      // anchor and head columns
    int64_t  sl = 0, el = 0;      // the selection, ordered, both ends included
    int      sc = 0, ec = -1;
    uint32_t press_ms = 0;
    int64_t  press_line = -1;
    int      press_col = -1;
    int      presses = 0;
};

inline bool Word(uint32_t c) {
    return c > ' ' && c != '"' && c != '\'' && c != '(' && c != ')' && c != '<' && c != '>' && c != '[' && c != ']' &&
           c != '{' && c != '}' && c != '|' && c != ';' && c != ',' && c != 0x2502;
}

// the ends of the word (or line) under one cell
inline void Unit(void* ctx, RowFn row, int unit, int64_t line, int col, int* c0, int* c1) {
    *c0 = col; *c1 = col;
    if (unit == 2) { *c0 = 0; *c1 = MAXC - 1; return; }
    if (unit != 1) return;
    uint32_t cp[MAXC];
    bool w = false;
    const int n = row(ctx, line, cp, MAXC, &w);
    if (col >= n || !(Word(cp[col]) || cp[col] == WIDE_TAIL)) return;
    while (*c0 > 0 && (Word(cp[*c0 - 1]) || cp[*c0 - 1] == WIDE_TAIL)) (*c0)--;
    while (*c1 + 1 < n && (Word(cp[*c1 + 1]) || cp[*c1 + 1] == WIDE_TAIL)) (*c1)++;
}

inline void Order(Sel& s, void* ctx, RowFn row) {
    int a0, a1, h0, h1;
    Unit(ctx, row, s.unit, s.al, s.ac, &a0, &a1);
    Unit(ctx, row, s.unit, s.hl, s.hc, &h0, &h1);
    const bool fwd = s.hl > s.al || (s.hl == s.al && s.hc >= s.ac);
    if (fwd) { s.sl = s.al; s.sc = a0; s.el = s.hl; s.ec = h1; }
    else     { s.sl = s.hl; s.sc = h0; s.el = s.al; s.ec = a1; }
}

inline void Clear(Sel& s) { s.on = false; s.dragging = false; }

// left button down: one press starts a drag, two take the word, three the line, shift
// stretches what is there.
inline void Press(Sel& s, void* ctx, RowFn row, int64_t line, int col, uint32_t now_ms, bool shift) {
    const bool again = now_ms - s.press_ms < 450u && line == s.press_line && col >= s.press_col - 1 && col <= s.press_col + 1;
    s.presses = again ? (s.presses % 3) + 1 : 1;
    s.press_ms = now_ms; s.press_line = line; s.press_col = col;
    s.dragging = true;
    if (shift && s.presses == 1 && s.on) { s.hl = line; s.hc = col; Order(s, ctx, row); return; }
    s.unit = s.presses - 1;
    s.al = s.hl = line; s.ac = s.hc = col;
    s.on = s.unit != 0;
    Order(s, ctx, row);
}

// true when the selection changed
inline bool Drag(Sel& s, void* ctx, RowFn row, int64_t line, int col) {
    if (!s.dragging || (line == s.hl && col == s.hc)) return false;
    s.hl = line; s.hc = col;
    s.on = true;
    Order(s, ctx, row);
    return true;
}

inline void SelectAll(Sel& s, void* ctx, RowFn row, int64_t first, int64_t last) {
    s.unit = 2; s.al = first; s.ac = 0; s.hl = last; s.hc = 0; s.on = true; s.dragging = false;
    Order(s, ctx, row);
}

// the columns of `line` inside the selection, [*c0, *c1]. false when none.
inline bool Span(const Sel& s, int64_t line, int* c0, int* c1) {
    if (!s.on || line < s.sl || line > s.el) return false;
    *c0 = line == s.sl ? s.sc : 0;
    *c1 = line == s.el ? s.ec : MAXC - 1;
    return *c1 >= *c0;
}

inline int Utf8(uint32_t cp, char* o) {
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) { o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 63)); o[2] = (char)(0x80 | (cp & 63)); return 3; }
    o[0] = (char)(0xF0 | ((cp >> 18) & 7)); o[1] = (char)(0x80 | ((cp >> 12) & 63)); o[2] = (char)(0x80 | ((cp >> 6) & 63)); o[3] = (char)(0x80 | (cp & 63));
    return 4;
}

// the selected text in utf-8: rows lose their trailing blanks, a wrapped row joins the next.
// heap, the caller frees it with KernelHeap::Free. nullptr when there is nothing.
inline char* Text(const Sel& s, void* ctx, RowFn row, uint32_t* out_len = nullptr) {
    if (out_len) *out_len = 0;
    if (!s.on || s.el < s.sl || s.el - s.sl > 100000) return nullptr;
    uint32_t cap = 4096, n = 0;
    char* out = (char*)KernelHeap::Alloc(cap);
    if (!out) return nullptr;
    uint32_t cp[MAXC];
    for (int64_t l = s.sl; l <= s.el; l++) {
        bool wrapped = false;
        const int cells = row(ctx, l, cp, MAXC, &wrapped);
        if (cells < 0) continue;
        int c0, c1;
        if (!Span(s, l, &c0, &c1)) continue;
        int end = c1 < cells - 1 ? c1 + 1 : cells;
        const bool to_edge = c1 >= cells - 1;
        if (!wrapped || !to_edge) while (end > c0 && (cp[end - 1] == 0 || cp[end - 1] == ' ')) end--;
        if (n + (uint32_t)(end > c0 ? end - c0 : 0) * 48 + 2 > cap) {
            uint32_t ncap = cap;
            while (n + (uint32_t)(end - c0) * 48 + 2 > ncap) ncap *= 2;
            char* bigger = (char*)KernelHeap::Alloc(ncap);
            if (!bigger) break;
            for (uint32_t i = 0; i < n; i++) bigger[i] = out[i];
            KernelHeap::Free(out);
            out = bigger; cap = ncap;
        }
        for (int c = c0; c < end; c++) {
            if (cp[c] == WIDE_TAIL) continue;
            if (cp[c] & Vt::CLUSTER) {          // an emoji sequence held in one cell
                char u[64];
                const int m = Vt::CellUtf8(cp[c], u);
                for (int k = 0; k < m; k++) out[n++] = u[k];
                continue;
            }
            n += (uint32_t)Utf8(cp[c] ? cp[c] : ' ', out + n);
        }
        if (l < s.el && !wrapped) out[n++] = '\n';
    }
    out[n] = 0;
    if (!n) { KernelHeap::Free(out); return nullptr; }
    if (out_len) *out_len = n;
    return out;
}

// a paste on its way to a program: the whole text at once, fed out as fast as the other end
// takes it, so a megabyte arrives whole.
struct Paste {
    char*    buf = nullptr;
    uint32_t len = 0, off = 0;

    void Drop() { if (buf) KernelHeap::Free(buf); buf = nullptr; len = off = 0; }
    bool Busy() const { return buf != nullptr; }
    uint32_t Left() const { return len - off; }
    const char* Next() const { return buf + off; }
    void Took(uint32_t n) { off += n; if (off >= len) Drop(); }

    // newlines become enter, other control bytes are left out (a paste cannot end its own
    // bracket or run a key binding).
    void Set(const char* text, uint32_t n, bool bracketed) {
        Drop();
        if (!text || !n) return;
        buf = (char*)KernelHeap::Alloc(n + 12);
        if (!buf) return;
        uint32_t o = 0;
        if (bracketed) { const char* h = "\x1b[200~"; while (*h) buf[o++] = *h++; }
        for (uint32_t i = 0; i < n; i++) {
            uint8_t c = (uint8_t)text[i];
            if (c == '\r' && i + 1 < n && text[i + 1] == '\n') continue;
            if (c == '\n') c = '\r';
            else if (c == 0xC2 && i + 1 < n && (uint8_t)text[i + 1] >= 0x80 && (uint8_t)text[i + 1] < 0xA0) { i++; continue; }
            else if ((c < 0x20 && c != '\t' && c != '\r') || c == 0x7F) continue;
            buf[o++] = (char)c;
        }
        if (bracketed) { const char* t = "\x1b[201~"; while (*t) buf[o++] = *t++; }
        len = o; off = 0;
        if (!len) Drop();
    }
};

}   // namespace TermSel
