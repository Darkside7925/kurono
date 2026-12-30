// openwith.h: which program opens which kind of file, one table for Files, the desktop and the shell.
// the kind comes from the content first, then from the name. pure code, no kernel calls, so it
// also builds as a host test. choices made with "always open with" live in ~/.config/mimeapps.list.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace OpenWith {

static inline int len(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
static inline bool eq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static inline bool starts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
static inline char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
static inline void put(char* d, int& p, int cap, const char* s) { while (*s && p + 1 < cap) d[p++] = *s++; d[p] = 0; }
static inline bool mem(const uint8_t* h, uint32_t n, uint32_t at, const char* m) {
    for (uint32_t i = 0; m[i]; i++) if (at + i >= n || h[at + i] != (uint8_t)m[i]) return false;
    return true;
}

// extension of the last path component, lower case, "" when there is none
static inline void ext_of(const char* path, char* out, int cap) {
    const char* base = path;
    for (const char* p = path; *p; p++) if (*p == '/') base = p + 1;
    const char* dot = nullptr;
    for (const char* p = base; *p; p++) if (*p == '.' && p != base) dot = p;
    int n = 0;
    if (dot) for (const char* p = dot + 1; *p && n + 1 < cap; p++) out[n++] = lower(*p);
    out[n] = 0;
}

struct ByExt { const char* ext; const char* mime; };
static inline const char* mime_by_name(const char* path) {
    static const ByExt t[] = {
        {"pdf","application/pdf"},{"png","image/png"},{"jpg","image/jpeg"},{"jpeg","image/jpeg"},{"gif","image/gif"},
        {"bmp","image/bmp"},{"webp","image/webp"},{"ppm","image/x-portable-pixmap"},{"tga","image/x-tga"},{"ico","image/vnd.microsoft.icon"},
        {"svg","image/svg+xml"},{"mp3","audio/mpeg"},{"wav","audio/x-wav"},{"ogg","audio/ogg"},{"flac","audio/flac"},{"m4a","audio/mp4"},
        {"opus","audio/ogg"},{"mp4","video/mp4"},{"m4v","video/mp4"},{"mkv","video/x-matroska"},{"webm","video/webm"},{"avi","video/x-msvideo"},
        {"mov","video/quicktime"},{"kvid","video/x-kvid"},{"kvd","video/x-kvid"},{"zip","application/zip"},
        {"docx","application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {"xlsx","application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {"pptx","application/vnd.openxmlformats-officedocument.presentationml.presentation"},
        {"odt","application/vnd.oasis.opendocument.text"},{"ods","application/vnd.oasis.opendocument.spreadsheet"},
        {"odp","application/vnd.oasis.opendocument.presentation"},{"doc","application/msword"},{"xls","application/vnd.ms-excel"},
        {"ppt","application/vnd.ms-powerpoint"},{"html","text/html"},{"htm","text/html"},{"kcl","text/x-kcl"},
        {"gz","application/gzip"},{"7z","application/x-7z-compressed"},{"tar","application/x-tar"},{"xz","application/x-xz"},
        {"txt","text/plain"},{"md","text/markdown"},{"c","text/x-csrc"},{"h","text/x-chdr"},{"cpp","text/x-c++src"},{"cc","text/x-c++src"},
        {"hpp","text/x-c++hdr"},{"py","text/x-python"},{"sh","application/x-shellscript"},{"json","application/json"},
        {"xml","application/xml"},{"css","text/css"},{"js","text/javascript"},{"rs","text/rust"},{"toml","application/toml"},
        {"yml","application/yaml"},{"yaml","application/yaml"},{"ini","text/plain"},{"cfg","text/plain"},{"conf","text/plain"},
        {"log","text/plain"},{"desktop","application/x-desktop"},
    };
    char e[12]; ext_of(path, e, sizeof(e));
    if (!e[0]) return nullptr;
    for (const ByExt& r : t) if (eq(e, r.ext)) return r.mime;
    return nullptr;
}

// no nul and hardly any control bytes: a text a person can read
static inline bool looks_text(const uint8_t* h, uint32_t n) {
    uint32_t odd = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t c = h[i];
        if (!c) return false;
        if (c < 0x20 && c != '\n' && c != '\r' && c != '\t' && c != '\f' && c != 0x1b) odd++;
    }
    return odd * 20 <= n;
}

// what the first bytes say, nullptr when they say nothing
static inline const char* mime_by_content(const uint8_t* h, uint32_t n, const char* path) {
    const char* named = mime_by_name(path);
    if (mem(h, n, 0, "%PDF-")) return "application/pdf";
    if (n >= 8 && h[0] == 0x89 && mem(h, n, 1, "PNG\r\n")) return "image/png";
    if (n >= 3 && h[0] == 0xFF && h[1] == 0xD8 && h[2] == 0xFF) return "image/jpeg";
    if (mem(h, n, 0, "GIF87a") || mem(h, n, 0, "GIF89a")) return "image/gif";
    if (n >= 10 && h[0] == 'B' && h[1] == 'M' && !h[6] && !h[7] && !h[8] && !h[9]) return "image/bmp";
    if (mem(h, n, 0, "RIFF") && n >= 12) {
        if (mem(h, n, 8, "WEBP")) return "image/webp";
        if (mem(h, n, 8, "WAVE")) return "audio/x-wav";
        if (mem(h, n, 8, "AVI ")) return "video/x-msvideo";
    }
    if (mem(h, n, 0, "ID3") || (n >= 2 && h[0] == 0xFF && (h[1] == 0xFB || h[1] == 0xF3 || h[1] == 0xF2))) return "audio/mpeg";
    if (mem(h, n, 0, "OggS")) return "audio/ogg";
    if (mem(h, n, 0, "fLaC")) return "audio/flac";
    if (mem(h, n, 4, "ftyp")) {
        if (mem(h, n, 8, "M4A ")) return "audio/mp4";
        if (mem(h, n, 8, "qt  ")) return "video/quicktime";
        if (mem(h, n, 8, "avif")) return "image/avif";
        return "video/mp4";
    }
    if (n >= 4 && h[0] == 0x1A && h[1] == 0x45 && h[2] == 0xDF && h[3] == 0xA3)
        return (named && eq(named, "video/webm")) ? "video/webm" : "video/x-matroska";
    if (mem(h, n, 0, "KVID")) return "video/x-kvid";
    if (n >= 4 && h[0] == 'P' && h[1] == 'K' && h[2] == 3 && h[3] == 4) {
        // office files are zips too: the first entry, or the name, tells them apart
        if (mem(h, n, 30, "mimetypeapplication/vnd.oasis.opendocument.")) {
            if (mem(h, n, 30 + 8 + 35, "text")) return "application/vnd.oasis.opendocument.text";
            if (mem(h, n, 30 + 8 + 35, "spreadsheet")) return "application/vnd.oasis.opendocument.spreadsheet";
            return "application/vnd.oasis.opendocument.presentation";
        }
        if (named && (starts(named, "application/vnd.openxmlformats") || starts(named, "application/vnd.oasis"))) return named;
        return "application/zip";
    }
    if (n >= 2 && h[0] == 0x1F && h[1] == 0x8B) return "application/gzip";
    if (mem(h, n, 0, "7z\xBC\xAF")) return "application/x-7z-compressed";
    if (mem(h, n, 0, "\x7F" "ELF")) return "application/x-executable";
    if (n >= 8 && h[0] == 0xD0 && h[1] == 0xCF && h[2] == 0x11 && h[3] == 0xE0)
        return (named && (starts(named, "application/vnd.ms") || eq(named, "application/msword"))) ? named : "application/msword";
    return nullptr;
}

// content first, then the name, then "is it text at all"
static inline const char* mime_of(const uint8_t* h, uint32_t n, const char* path) {
    const char* c = mime_by_content(h, n, path);
    if (c) return c;
    const char* named = mime_by_name(path);
    bool text = looks_text(h, n);
    if (text) {
        uint32_t i = 0;
        while (i < n && (h[i] == ' ' || h[i] == '\n' || h[i] == '\r' || h[i] == '\t')) i++;
        if (mem(h, n, i, "<!DOCTYPE html") || mem(h, n, i, "<!doctype html") || mem(h, n, i, "<html")) return "text/html";
        // a name that claims a binary format on a readable file is wrong: show the text
        if (named && (starts(named, "text/") || eq(named, "application/json") || eq(named, "application/xml") ||
                      eq(named, "application/toml") || eq(named, "application/yaml") || eq(named, "image/svg+xml") ||
                      eq(named, "application/x-shellscript") || eq(named, "application/x-desktop"))) return named;
        if (!n && named) return named;
        return "text/plain";
    }
    return named && !starts(named, "text/") ? named : "application/octet-stream";
}

static inline const char* mime_url(const char* url) {
    if (starts(url, "http://")) return "x-scheme-handler/http";
    if (starts(url, "https://")) return "x-scheme-handler/https";
    return nullptr;
}

// handler ids are .desktop file names, so mimeapps.list means the same to linux programs
#define OW_EDITOR  "kurono-editor.desktop"
#define OW_MEDIA   "kurono-media.desktop"
#define OW_VIDEO   "kurono-video.desktop"
#define OW_FILES   "kurono-files.desktop"
#define OW_BROWSER "firefox.desktop"

static inline bool is_textual(const char* m) {
    return starts(m, "text/") || eq(m, "application/json") || eq(m, "application/xml") || eq(m, "application/toml") ||
           eq(m, "application/yaml") || eq(m, "application/x-shellscript") || eq(m, "application/x-desktop");
}
static inline bool is_office(const char* m) {
    return starts(m, "application/vnd.openxmlformats") || starts(m, "application/vnd.oasis") ||
           starts(m, "application/vnd.ms-") || eq(m, "application/msword");
}

// the built in programs that can show this kind, best first. returns the count
static inline int builtins(const char* m, const char** out, int max) {
    int n = 0;
    auto add = [&](const char* id) { if (n < max) out[n++] = id; };
    if (eq(m, "application/pdf")) add(OW_BROWSER);
    else if (starts(m, "x-scheme-handler/")) add(OW_BROWSER);
    else if (eq(m, "image/svg+xml")) { add(OW_BROWSER); add(OW_EDITOR); }
    else if (starts(m, "image/")) {
        if (eq(m, "image/webp") || eq(m, "image/avif")) { add(OW_BROWSER); add(OW_MEDIA); }
        else { add(OW_MEDIA); add(OW_BROWSER); }
    }
    else if (eq(m, "video/x-kvid")) add(OW_VIDEO);
    else if (starts(m, "video/")) { add(OW_MEDIA); add(OW_BROWSER); }
    else if (starts(m, "audio/")) { add(OW_MEDIA); add(OW_BROWSER); }
    else if (eq(m, "application/zip")) add(OW_FILES);
    else if (eq(m, "text/html")) { add(OW_BROWSER); add(OW_EDITOR); }
    else if (is_textual(m)) { add(OW_EDITOR); add(OW_BROWSER); }
    return n;
}

static inline const char* builtin_label(const char* id) {
    if (eq(id, OW_EDITOR)) return "Text Editor";
    if (eq(id, OW_MEDIA)) return "Media Player";
    if (eq(id, OW_VIDEO)) return "Video Player";
    if (eq(id, OW_FILES)) return "Files (open as folder)";
    if (eq(id, OW_BROWSER) || eq(id, "firefox-esr.desktop")) return "Firefox";
    return nullptr;
}

// ---- mimeapps.list

// next line of t as [b,e), returns the start of the following line
static inline const char* next_line(const char* t, const char** b, const char** e) {
    *b = t;
    while (*t && *t != '\n') t++;
    *e = t;
    while (*e > *b && ((*e)[-1] == '\r' || (*e)[-1] == ' ')) (*e)--;
    return *t ? t + 1 : t;
}
static inline bool key_is(const char* b, const char* e, const char* key, const char** val) {
    while (*key && b < e && *b == *key) { b++; key++; }
    if (*key) return false;
    while (b < e && *b == ' ') b++;
    if (b >= e || *b != '=') return false;
    b++;
    while (b < e && *b == ' ') b++;
    *val = b;
    return true;
}

// first handler named for mime in [Default Applications]
static inline bool mimeapps_get(const char* text, const char* mime, char* out, int cap) {
    bool in = false;
    while (text && *text) {
        const char* b; const char* e; const char* v;
        text = next_line(text, &b, &e);
        if (b < e && *b == '[') { in = starts(b, "[Default Applications]"); continue; }
        if (!in || !key_is(b, e, mime, &v)) continue;
        int n = 0;
        while (v < e && *v != ';' && n + 1 < cap) out[n++] = *v++;
        out[n] = 0;
        return n > 0;
    }
    return false;
}

// the file with mime=id in [Default Applications] and everything else kept. id "" removes the choice.
// returns the length, or -1 when it does not fit.
static inline int mimeapps_set(const char* text, const char* mime, const char* id, char* out, int cap) {
    int p = 0;
    bool in = false, done = false, full = false;
    auto add = [&](const char* b, int n) { if (p + n + 1 >= cap) { full = true; return; } for (int i = 0; i < n; i++) out[p++] = b[i]; };
    auto line = [&]() {
        if (done || !id[0]) { done = true; return; }
        add(mime, len(mime)); add("=", 1); add(id, len(id)); add("\n", 1);
        done = true;
    };
    while (text && *text) {
        const char* b; const char* e; const char* v;
        const char* nx = next_line(text, &b, &e);
        if (b < e && *b == '[') {
            if (in) line();
            in = starts(b, "[Default Applications]");
        } else if (in && key_is(b, e, mime, &v)) {
            line();
            text = nx;
            continue;
        }
        add(text, (int)(nx - text));
        if (nx > text && nx[-1] != '\n') add("\n", 1);
        text = nx;
    }
    if (!done && id[0]) {
        if (!in) add("[Default Applications]\n", 23);
        line();
    }
    out[p < cap ? p : cap - 1] = 0;
    return full ? -1 : p;
}

// ---- .desktop files

// value of key in [Desktop Entry]
static inline bool desktop_get(const char* text, const char* key, char* out, int cap) {
    bool in = false;
    while (text && *text) {
        const char* b; const char* e; const char* v;
        text = next_line(text, &b, &e);
        if (b < e && *b == '[') { in = starts(b, "[Desktop Entry]"); continue; }
        if (!in || !key_is(b, e, key, &v)) continue;
        int n = 0;
        while (v < e && n + 1 < cap) out[n++] = *v++;
        out[n] = 0;
        return true;
    }
    return false;
}
static inline bool list_has(const char* list, const char* item) {
    int n = len(item);
    while (*list) {
        int i = 0;
        while (i < n && list[i] == item[i]) i++;
        if (i == n && (!list[n] || list[n] == ';')) return true;
        while (*list && *list != ';') list++;
        if (*list) list++;
    }
    return false;
}

// nothing a shell could read as more than a word. a path that fails this is not handed to a command
static inline bool shell_safe(const char* s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7f || c == '"' || c == '\'' || c == '\\' || c == '$' || c == '`') return false;
    }
    return true;
}

// Exec= with its field code replaced by the quoted path
static inline bool desktop_command(const char* exec, const char* path, char* out, int cap) {
    if (!shell_safe(path)) return false;
    int p = 0;
    bool placed = false;
    for (const char* s = exec; *s; s++) {
        if (*s == '%' && s[1]) {
            char c = *++s;
            if ((c == 'f' || c == 'F' || c == 'u' || c == 'U') && !placed) {
                put(out, p, cap, "\""); put(out, p, cap, path); put(out, p, cap, "\"");
                placed = true;
            } else if (c == '%') put(out, p, cap, "%");
            continue;
        }
        char one[2] = { *s, 0 };
        put(out, p, cap, one);
    }
    if (!placed) { put(out, p, cap, " \""); put(out, p, cap, path); put(out, p, cap, "\""); }
    return p + 1 < cap;
}

// file:// with every byte outside a plain set percent encoded
static inline bool file_url(const char* path, char* out, int cap) {
    static const char hex[] = "0123456789ABCDEF";
    int p = 0;
    put(out, p, cap, "file://");
    for (const char* s = path; *s; s++) {
        unsigned char c = (unsigned char)*s;
        bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                     c == '/' || c == '.' || c == '_' || c == '-';
        if (p + 4 >= cap) return false;
        if (plain) out[p++] = (char)c;
        else { out[p++] = '%'; out[p++] = hex[c >> 4]; out[p++] = hex[c & 15]; }
    }
    out[p] = 0;
    return true;
}

// a web address that can go on a command line as one quoted word
static inline bool url_ok(const char* s) {
    if (!mime_url(s)) return false;
    int n = 0;
    for (; s[n]; n++) {
        unsigned char c = (unsigned char)s[n];
        if (c <= 0x20 || c >= 0x7f || c == '"' || c == '\'' || c == '\\' || c == '`' || c == '$') return false;
    }
    return n < 250;
}

}  // namespace OpenWith
