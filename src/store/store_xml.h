// store_xml.h: streaming (push) XML reader for AppStream Components files.
// byte at a time state machine, constant memory, no recursion: nesting is capped (24), names and attribute values
// are truncated to fixed buffers, text is delivered in pieces of at most 1 KiB. Entities in text and attribute
// values are decoded; comments, processing instructions, doctype and CDATA are handled. Namespaces are not
// interpreted: "xml:lang" arrives as an attribute called "xml:lang".
#pragma once
#include "store_env.h"

namespace StoreP {

struct XmlAttr { const char* name; const char* value; };

struct XmlReader {
    typedef void (*StartFn)(void* ctx, const char* name, const XmlAttr* attrs, int nattrs, int depth);   // depth: 1 = root
    typedef void (*EndFn)(void* ctx, const char* name, int depth);
    typedef void (*TextFn)(void* ctx, const char* text, int n, int depth);

    enum { MAX_DEPTH = 24, NAME_MAX = 48, TAG_MAX = 1536, TEXT_MAX = 1024, MAX_ATTRS = 12 };
    enum St { S_TEXT, S_LT, S_TAG, S_BANG, S_COMMENT, S_CDATA, S_PI, S_DECL };

    StartFn on_start; EndFn on_end; TextFn on_text; void* ctx;
    int st; int depth;
    char names[MAX_DEPTH][NAME_MAX];
    char tag[TAG_MAX]; uint32_t taglen; char quote;       // tag being collected
    char text[TEXT_MAX]; uint32_t textlen;
    char ent[16]; int entlen; bool in_ent;                 // entity being collected in text
    char bang[8]; int banglen;
    uint8_t dash;                                          // comment / cdata / pi / doctype progress
    int ovf;                                               // open elements nested deeper than MAX_DEPTH (ignored, not an error)
    bool failed; uint64_t bytes;

    XmlReader() { Reset(0, 0, 0, 0); }
    void Reset(StartFn s, EndFn e, TextFn t, void* c) {
        on_start = s; on_end = e; on_text = t; ctx = c;
        st = S_TEXT; depth = 0; taglen = 0; quote = 0; textlen = 0; entlen = 0; in_ent = false; banglen = 0; dash = 0; ovf = 0;
        failed = false; bytes = 0;
    }

    void flush_text() {
        if (textlen && on_text && depth > 0) on_text(ctx, text, (int)textlen, depth);
        textlen = 0;
    }
    void addc(char c) {
        if (textlen >= TEXT_MAX - 4) flush_text();       // room for one utf-8 sequence
        text[textlen++] = c;
    }
    void adds(const char* s, int n) { for (int i = 0; i < n; i++) addc(s[i]); }

    // decode entities inside a buffer in place (attribute values)
    static void unescape(char* s) {
        char* o = s; char* p = s;
        while (*p) {
            if (*p == '&') {
                char* q = p + 1; int n = 0;
                while (q[n] && q[n] != ';' && n < 12) n++;
                if (q[n] == ';') {
                    char out[5];
                    int w = entity_decode(q, (uint32_t)n, out);
                    if (w) { for (int i = 0; i < w; i++) *o++ = out[i]; p = q + n + 1; continue; }
                }
            }
            *o++ = *p++;
        }
        *o = 0;
    }

    static bool isws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

    void handle_tag() {
        uint32_t n = taglen;
        if (n == 0) return;
        char* t = tag;
        t[n] = 0;
        if (t[0] == '/') {                                   // end tag
            uint32_t e = n; while (e > 1 && isws(t[e - 1])) t[--e] = 0;
            const char* nm = t + 1;
            if (ovf > 0 && !(depth > 0 && seq(names[depth - 1], nm))) { ovf--; return; }
            int k = depth;                                   // pop to the matching element; an unmatched end tag is ignored
            while (k > 0 && !seq(names[k - 1], nm)) k--;
            if (k == 0) return;
            while (depth >= k) {
                flush_text();
                if (on_end) on_end(ctx, names[depth - 1], depth);
                depth--;
            }
            return;
        }
        bool selfclose = (t[n - 1] == '/');
        if (selfclose) t[--n] = 0;
        uint32_t i = 0;
        while (i < n && !isws(t[i])) i++;
        char nmbuf[NAME_MAX];
        uint32_t nl = i < NAME_MAX - 1 ? i : NAME_MAX - 1;
        for (uint32_t k = 0; k < nl; k++) nmbuf[k] = t[k];
        nmbuf[nl] = 0;
        XmlAttr attrs[MAX_ATTRS]; int na = 0;
        while (i < n && na < MAX_ATTRS) {
            while (i < n && isws(t[i])) i++;
            if (i >= n) break;
            char* an = t + i;
            while (i < n && t[i] != '=' && !isws(t[i])) i++;
            uint32_t ae = i;
            while (i < n && isws(t[i])) i++;
            if (i >= n || t[i] != '=') { t[ae] = 0; if (i >= n) break; continue; }   // attribute without a value: skip
            t[ae] = 0;
            i++;
            while (i < n && isws(t[i])) i++;
            if (i >= n) break;
            char q = t[i];
            char* av;
            if (q == '"' || q == '\'') {
                i++; av = t + i;
                while (i < n && t[i] != q) i++;
                t[i] = 0;
                if (i < n) i++;
            } else {
                av = t + i;
                while (i < n && !isws(t[i])) i++;
                t[i] = 0;
                if (i < n) i++;
            }
            unescape(av);
            attrs[na].name = an; attrs[na].value = av; na++;
        }
        if (depth >= MAX_DEPTH) { if (!selfclose) ovf++; return; }
        flush_text();
        scpy(names[depth], nmbuf, NAME_MAX);
        depth++;
        if (on_start) on_start(ctx, names[depth - 1], attrs, na, depth);
        if (selfclose) {
            if (on_end) on_end(ctx, names[depth - 1], depth);
            depth--;
        }
    }

    // returns false when the document nests deeper than MAX_DEPTH (the caller should give up on it)
    bool Feed(const uint8_t* d, uint32_t n) {
        for (uint32_t i = 0; i < n; i++) {
            char c = (char)d[i];
            bytes++;
            switch (st) {
            case S_TEXT:
                if (in_ent) {
                    if (c == ';') {
                        char out[5]; int w = entity_decode(ent, (uint32_t)entlen, out);
                        if (w) adds(out, w); else { addc('&'); adds(ent, entlen); addc(';'); }
                        in_ent = false; entlen = 0;
                        break;
                    }
                    if (entlen < 12 && c != '<' && c != '&' && !isws(c)) { ent[entlen++] = c; break; }
                    addc('&'); adds(ent, entlen); in_ent = false; entlen = 0;      // not an entity: fall through with c
                }
                if (c == '<') st = S_LT;
                else if (c == '&') { in_ent = true; entlen = 0; }
                else addc(c);
                break;
            case S_LT:
                if (c == '!') { st = S_BANG; banglen = 0; }
                else if (c == '?') { st = S_PI; dash = 0; }
                else if (c == '>') { st = S_TEXT; }                                 // "<>": nothing
                else { st = S_TAG; taglen = 0; quote = 0; tag[taglen++] = c; }
                break;
            case S_TAG:
                if (quote) { if (c == quote) quote = 0; }
                else if (c == '"' || c == '\'') { quote = c; }
                else if (c == '>') { handle_tag(); st = S_TEXT; taglen = 0; break; }
                if (taglen < TAG_MAX - 1) tag[taglen++] = c;
                break;
            case S_BANG: {
                bang[banglen++] = c;
                static const char* const pc = "--"; static const char* const pd = "[CDATA[";
                bool mc = banglen <= 2, md = banglen <= 7;
                for (int k = 0; k < banglen; k++) { if (k >= 2 || bang[k] != pc[k]) mc = false; if (bang[k] != pd[k]) md = false; }
                if (mc && banglen == 2) { st = S_COMMENT; dash = 0; }
                else if (md && banglen == 7) { st = S_CDATA; dash = 0; }
                else if (!mc && !md) { st = c == '>' ? S_TEXT : S_DECL; quote = 0; dash = 0; }
                break;
            }
            case S_COMMENT:
                if (c == '-') { if (dash < 2) dash++; }
                else if (c == '>' && dash >= 2) { st = S_TEXT; dash = 0; }
                else dash = 0;
                break;
            case S_CDATA:
                if (c == ']') { if (dash < 2) dash++; else addc(']'); }
                else if (c == '>' && dash >= 2) { st = S_TEXT; dash = 0; }
                else { while (dash) { addc(']'); dash--; } addc(c); }
                break;
            case S_PI:
                if (c == '?') dash = 1;
                else if (c == '>' && dash == 1) { st = S_TEXT; dash = 0; }
                else dash = 0;
                break;
            case S_DECL:                                       // <!DOCTYPE ...> possibly with an internal [subset]
                if (quote) { if (c == quote) quote = 0; }
                else if (c == '"' || c == '\'') quote = c;
                else if (c == '[') dash++;
                else if (c == ']') { if (dash) dash--; }
                else if (c == '>' && dash == 0) st = S_TEXT;
                break;
            }
            if (failed) return false;
        }
        return true;
    }

    void Finish() { flush_text(); }
};

}  // namespace StoreP
