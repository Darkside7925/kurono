#pragma once
#include "../kernel/types.h"

// the look of text commands: a bold title, quiet grey labels, values lined up
// next to them, and one coloured dot for a state. no frames and no rules, the
// spacing does that job. each call appends at p and returns the new end, like
// the per-file append helpers.
namespace Cli {

enum Tone { PLAIN, GOOD, WARN, BAD, OFF };
enum { LABEL_W = 12 };

inline int Put(char* o, int p, int mx, const char* s) {
    while (s && *s && p < mx - 1) o[p++] = *s++;
    o[p] = 0;
    return p;
}
// a colour code goes in whole or not at all: half of one would print as text
// and swallow what follows.
inline int Code(char* o, int p, int mx, const char* s) {
    int n = 0; while (s[n]) n++;
    return p + n < mx ? Put(o, p, mx, s) : p;
}
inline int Num(char* o, int p, int mx, long long v) {
    char t[24]; int n = 0;
    unsigned long long u = v < 0 ? 0ull - (unsigned long long)v : (unsigned long long)v;
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) t[n++] = '-';
    while (n && p < mx - 1) o[p++] = t[--n];
    o[p] = 0;
    return p;
}
// a size given in kb, in mb once that is the shorter way to say it.
inline int SizeKb(char* o, int p, int mx, long long kb) {
    p = Num(o, p, mx, kb >= 10240 ? kb / 1024 : kb);
    return Put(o, p, mx, kb >= 10240 ? " MB" : " KB");
}
// columns a string takes: utf-8 continuation bytes and colour codes take none.
inline int Width(const char* s) {
    int w = 0;
    for (; s && *s; s++) {
        if (*s == '\033') { while (*s && *s != 'm') s++; if (!*s) break; continue; }
        if (((uint8_t)*s & 0xC0) != 0x80) w++;
    }
    return w;
}
// s, then spaces up to w columns; always at least one, so columns never touch.
inline int Col(char* o, int p, int mx, const char* s, int w) {
    p = Put(o, p, mx, s);
    int n = w - Width(s);
    if (n < 1) n = 1;
    while (n--) p = Put(o, p, mx, " ");
    return p;
}
inline int Dim(char* o, int p, int mx, const char* s) {
    p = Code(o, p, mx, "\033[90m");
    p = Put(o, p, mx, s);
    return Code(o, p, mx, "\033[0m");
}
inline int Bold(char* o, int p, int mx, const char* s) {
    p = Code(o, p, mx, "\033[1m");
    p = Put(o, p, mx, s);
    return Code(o, p, mx, "\033[0m");
}
inline int Dot(char* o, int p, int mx, Tone t) {
    if (t == PLAIN) return Put(o, p, mx, " ");
    p = Code(o, p, mx, t == GOOD ? "\033[32m" : t == WARN ? "\033[33m" : t == BAD ? "\033[31m" : "\033[90m");
    p = Put(o, p, mx, t == OFF ? "\xE2\x97\x8B" : "\xE2\x97\x8F");   // hollow when off, so it reads without colour too
    return Code(o, p, mx, "\033[0m");
}
// a dot and its word.
inline int State(char* o, int p, int mx, Tone t, const char* word) {
    if (t != PLAIN) { p = Dot(o, p, mx, t); p = Put(o, p, mx, " "); }
    return Put(o, p, mx, word);
}

// blank line, title, an aside, blank line.
inline int Title(char* o, int p, int mx, const char* name, const char* aside = nullptr) {
    p = Put(o, p, mx, "\n  ");
    p = Bold(o, p, mx, name);
    if (aside && aside[0]) { p = Put(o, p, mx, "  "); p = Dim(o, p, mx, aside); }
    return Put(o, p, mx, "\n\n");
}
inline int TitleState(char* o, int p, int mx, const char* name, Tone t, const char* word) {
    p = Put(o, p, mx, "\n  ");
    p = Bold(o, p, mx, name);
    p = Put(o, p, mx, "  ");
    p = State(o, p, mx, t, word);
    return Put(o, p, mx, "\n\n");
}
// a label with nothing after it yet; the caller adds the value and the newline.
inline int Key(char* o, int p, int mx, const char* label, int w = LABEL_W) {
    p = Put(o, p, mx, "  ");
    p = Code(o, p, mx, "\033[90m");
    p = Put(o, p, mx, label);
    p = Code(o, p, mx, "\033[0m");
    int n = w - Width(label);
    if (n < 2) n = 2;
    while (n--) p = Put(o, p, mx, " ");
    return p;
}
inline int Row(char* o, int p, int mx, const char* label, const char* value) {
    p = Key(o, p, mx, label);
    p = Put(o, p, mx, value && value[0] ? value : "-");
    return Put(o, p, mx, "\n");
}
inline int RowNum(char* o, int p, int mx, const char* label, long long v, const char* unit = nullptr) {
    p = Key(o, p, mx, label);
    p = Num(o, p, mx, v);
    if (unit) p = Put(o, p, mx, unit);
    return Put(o, p, mx, "\n");
}
inline int RowState(char* o, int p, int mx, const char* label, Tone t, const char* word) {
    p = Key(o, p, mx, label);
    p = State(o, p, mx, t, word);
    return Put(o, p, mx, "\n");
}
// a heading inside an output.
inline int Group(char* o, int p, int mx, const char* name) {
    p = Put(o, p, mx, "\n  ");
    p = Bold(o, p, mx, name);
    return Put(o, p, mx, "\n");
}
inline int Note(char* o, int p, int mx, const char* s) {
    p = Put(o, p, mx, "  ");
    p = Dim(o, p, mx, s);
    return Put(o, p, mx, "\n");
}

// take the colour codes out in place, for a pipe, a file or a screen that shows
// them as text. returns the new length.
inline int Plain(char* s) {
    int w = 0;
    for (int r = 0; s[r]; r++) {
        if (s[r] == '\033' && s[r + 1] == '[') {
            int e = r + 2;
            while ((s[e] >= '0' && s[e] <= '9') || s[e] == ';') e++;
            if (s[e] == 'm') { r = e; continue; }
        }
        s[w++] = s[r];
    }
    s[w] = 0;
    return w;
}

}  // namespace Cli
