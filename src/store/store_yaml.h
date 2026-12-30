#pragma once
#include "store_env.h"

namespace StoreP {

struct YamlReader {
    enum { MAX_DEPTH = 14, KEY_MAX = 40, LINE_MAX = 4096, VAL_MAX = 6144 };
    typedef bool (*WantFn)(void* ctx, const char* const* keys, int depth);
    typedef void (*ScalarFn)(void* ctx, const char* const* keys, const int* items, int depth, const char* value);
    typedef void (*DocFn)(void* ctx, bool start);

    struct Frame { int indent; bool item; char key[KEY_MAX]; int next_item; int item_no; };

    WantFn want; ScalarFn scalar; DocFn doc; void* ctx;
    Frame stack[MAX_DEPTH]; int sp;
    int root_next_item;
    char line[LINE_MAX]; uint32_t linelen; bool line_cut;
    char* val; uint32_t vallen;                // pending value (heap)
    bool pending; bool want_pending; bool block; bool block_fold; int block_indent; int pend_indent;
    int pend_depth;                            // stack depth the pending value belongs to
    bool in_doc; uint64_t lines; uint64_t errors;

    // path snapshot for the callbacks
    const char* kp[MAX_DEPTH + 2]; int ip[MAX_DEPTH + 2];

    YamlReader() : val(0) {}
    bool Init(WantFn w, ScalarFn s, DocFn d, void* c) {
        want = w; scalar = s; doc = d; ctx = c;
        if (!val) val = (char*)ST_ALLOC(VAL_MAX + 8);
        if (!val) return false;
        Reset();
        return true;
    }
    void Free() { if (val) ST_FREE(val); val = 0; }
    void Reset() {
        sp = 0; root_next_item = 0; linelen = 0; line_cut = false; vallen = 0; pending = false; want_pending = false;
        block = false; block_fold = false; block_indent = 0; pend_indent = 0; pend_depth = 0; in_doc = false; lines = 0; errors = 0;
    }

    int build_path(int extra_n, const char* const* extra_keys) {          // fills kp/ip from the stack (+ extras)
        int d = 0;
        for (int i = 0; i < sp; i++) { kp[d] = stack[i].item ? "-" : stack[i].key; ip[d] = stack[i].item ? stack[i].item_no : 0; d++; }
        for (int i = 0; i < extra_n && d < MAX_DEPTH + 1; i++) { kp[d] = extra_keys[i]; ip[d] = 0; d++; }
        return d;
    }

    // value unquoting / emission
    void emit_value(char* v) {
        int d = build_path(0, 0);
        scalar(ctx, kp, ip, d, v);
    }

    static void unquote(char* v) {
        uint32_t n = slen(v);
        if (n >= 2 && v[0] == '\'' && v[n - 1] == '\'') {
            char* o = v; uint32_t i = 1;
            while (i < n - 1) { if (v[i] == '\'' && i + 1 < n - 1 && v[i + 1] == '\'') i++; *o++ = v[i++]; }
            *o = 0;
        } else if (n >= 2 && v[0] == '"' && v[n - 1] == '"') {
            char* o = v; uint32_t i = 1;
            while (i < n - 1) {
                char c = v[i++];
                if (c != '\\' || i >= n - 1) { *o++ = c; continue; }
                char e = v[i++];
                switch (e) {
                case 'n': *o++ = '\n'; break; case 't': *o++ = '\t'; break; case 'r': break;
                case '0': break;
                case 'x': case 'u': case 'U': {
                    int cnt = e == 'x' ? 2 : e == 'u' ? 4 : 8; uint32_t cp = 0; int k = 0;
                    for (; k < cnt && i < n - 1; k++, i++) {
                        char h = v[i]; uint32_t dd;
                        if (h >= '0' && h <= '9') dd = (uint32_t)(h - '0'); else if (h >= 'a' && h <= 'f') dd = (uint32_t)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') dd = (uint32_t)(h - 'A' + 10); else break;
                        cp = cp * 16 + dd;
                    }
                    char tmp[5]; int w = utf8_put(cp, tmp); for (int j = 0; j < w; j++) *o++ = tmp[j];
                    break;
                }
                default: *o++ = e; break;
                }
            }
            *o = 0;
        }
    }

    // parse a flow collection text (value starts with [ or {); emits each scalar with the path extended. depth guard.
    struct FlowCtx { YamlReader* y; const char* s; uint32_t i; uint32_t n; int ext; const char* ekeys[4]; int eitems[4]; };

    void flow_skip_ws(FlowCtx* f) { while (f->i < f->n && (f->s[f->i] == ' ' || f->s[f->i] == '\t' || f->s[f->i] == '\n')) f->i++; }

    // reads one scalar token (up to , ] } or : in key position); writes into out
    uint32_t flow_token(FlowCtx* f, char* out, uint32_t max, bool is_key) {
        uint32_t o = 0;
        flow_skip_ws(f);
        char q = (f->i < f->n && (f->s[f->i] == '\'' || f->s[f->i] == '"')) ? f->s[f->i] : 0;
        if (q) {
            f->i++;
            while (f->i < f->n) {
                char c = f->s[f->i];
                if (c == q) {
                    if (q == '\'' && f->i + 1 < f->n && f->s[f->i + 1] == '\'') { if (o + 1 < max) out[o++] = '\''; f->i += 2; continue; }
                    f->i++; break;
                }
                if (q == '"' && c == '\\' && f->i + 1 < f->n) { f->i++; c = f->s[f->i]; if (c == 'n') c = ' '; }
                if (o + 1 < max) out[o++] = c;
                f->i++;
            }
        } else {
            while (f->i < f->n) {
                char c = f->s[f->i];
                if (c == ',' || c == ']' || c == '}') break;
                if (is_key && c == ':' && (f->i + 1 >= f->n || f->s[f->i + 1] == ' ')) break;
                if (o + 1 < max) out[o++] = c;
                f->i++;
            }
            while (o && (out[o - 1] == ' ' || out[o - 1] == '\t')) o--;
        }
        out[o] = 0;
        return o;
    }

    void flow_parse(FlowCtx* f, int level) {
        // at f->i: '[' or '{'
        if (level > 3 || f->ext >= 3) { f->i = f->n; return; }
        char open = f->s[f->i++];
        if (open == '[') {
            int idx = 0;
            for (;;) {
                flow_skip_ws(f);
                if (f->i >= f->n) return;
                if (f->s[f->i] == ']') { f->i++; return; }
                if (f->s[f->i] == ',') { f->i++; continue; }
                f->ekeys[f->ext] = "-"; f->eitems[f->ext] = idx++;
                f->ext++;
                if (f->s[f->i] == '[' || f->s[f->i] == '{') flow_parse(f, level + 1);
                else {
                    char tok[256]; flow_token(f, tok, sizeof(tok), false);
                    flow_emit(f, tok);
                }
                f->ext--;
            }
        } else {
            for (;;) {
                flow_skip_ws(f);
                if (f->i >= f->n) return;
                if (f->s[f->i] == '}') { f->i++; return; }
                if (f->s[f->i] == ',') { f->i++; continue; }
                char key[KEY_MAX]; flow_token(f, key, sizeof(key), true);
                flow_skip_ws(f);
                if (f->i < f->n && f->s[f->i] == ':') f->i++;
                flow_skip_ws(f);
                f->ekeys[f->ext] = key; f->eitems[f->ext] = 0;
                f->ext++;
                if (f->i < f->n && (f->s[f->i] == '[' || f->s[f->i] == '{')) flow_parse(f, level + 1);
                else {
                    char tok[256]; flow_token(f, tok, sizeof(tok), false);
                    flow_emit(f, tok);
                }
                f->ext--;
            }
        }
    }
    void flow_emit(FlowCtx* f, char* tok) {
        // base path + extension keys; the key buffers of map entries live in flow_parse frames, still valid here
        int d = 0;
        for (int i = 0; i < sp; i++) { kp[d] = stack[i].item ? "-" : stack[i].key; ip[d] = stack[i].item ? stack[i].item_no : 0; d++; }
        for (int i = 0; i < f->ext && d < MAX_DEPTH + 1; i++) { kp[d] = f->ekeys[i]; ip[d] = f->eitems[i]; d++; }
        if (want && !want(ctx, kp, d)) return;
        scalar(ctx, kp, ip, d, tok);
    }

    void flush_pending() {
        if (!pending) return;
        pending = false;
        if (!want_pending) { vallen = 0; block = false; return; }
        val[vallen] = 0;
        // trim
        uint32_t s = 0; while (s < vallen && (val[s] == ' ' || val[s] == '\n')) s++;
        while (vallen > s && (val[vallen - 1] == ' ' || val[vallen - 1] == '\n')) val[--vallen] = 0;
        char* v = val + s;
        if (v[0] == '[' || v[0] == '{') {
            FlowCtx f; f.y = this; f.s = v; f.i = 0; f.n = slen(v); f.ext = 0;
            flow_parse(&f, 0);
        } else {
            if (!block) unquote(v);
            emit_value(v);
        }
        vallen = 0; block = false;
    }

    void append_val(const char* s, uint32_t n, bool sep) {
        if (vallen && sep && vallen + 1 < VAL_MAX) val[vallen++] = ' ';
        for (uint32_t i = 0; i < n && vallen < VAL_MAX; i++) val[vallen++] = s[i];
    }

    // one logical line
    void process_line(char* ln, uint32_t n) {
        lines++;
        // strip trailing cr / spaces
        while (n && (ln[n - 1] == '\r' || ln[n - 1] == ' ' || ln[n - 1] == '\t')) n--;
        ln[n] = 0;
        uint32_t ind = 0;
        while (ind < n && ln[ind] == ' ') ind++;
        char* c = ln + ind;
        uint32_t cn = n - ind;

        // block scalar body
        if (pending && block) {
            if (cn == 0) { if (want_pending && vallen && val[vallen - 1] != ' ') append_val(" ", 1, false); return; }
            if ((int)ind > block_indent) {
                if (want_pending) append_val(c, cn, vallen && val[vallen - 1] != ' ');
                return;
            }
            flush_pending();                                     // dedent: the block is over
        } else if (cn == 0) {
            return;
        }
        if (c[0] == '#') return;

        // document markers
        if (ind == 0 && cn >= 3 && c[0] == '-' && c[1] == '-' && c[2] == '-' && (cn == 3 || c[3] == ' ')) {
            flush_pending();
            if (in_doc && doc) doc(ctx, false);
            sp = 0; root_next_item = 0; in_doc = true;
            if (doc) doc(ctx, true);
            return;
        }
        if (ind == 0 && cn >= 3 && c[0] == '.' && c[1] == '.' && c[2] == '.') { flush_pending(); return; }

        // continuation of a pending scalar / flow value
        if (pending && (int)ind > pend_indent) {
            if (want_pending) append_val(c, cn, true);
            return;
        }
        flush_pending();

        if (!in_doc) { in_doc = true; if (doc) doc(ctx, true); }

        uint32_t pos = 0;                                       // position in c
        int col = (int)ind;
        // sequence markers: "- " repeated
        while (c[pos] == '-' && (c[pos + 1] == ' ' || c[pos + 1] == 0)) {
            // pop for an item at this column
            while (sp > 0 && (stack[sp - 1].indent > col || (stack[sp - 1].indent == col && stack[sp - 1].item))) sp--;
            if (sp >= MAX_DEPTH) { errors++; return; }
            int* counter = sp > 0 ? &stack[sp - 1].next_item : &root_next_item;
            Frame* f = &stack[sp++];
            f->indent = col; f->item = true; f->key[0] = 0; f->next_item = 0; f->item_no = (*counter)++;
            pos++;
            while (c[pos] == ' ') { pos++; col++; }
            col++;                                              // the '-' itself
            if (c[pos] == 0) return;                            // "-" alone: children on the following lines
        }
        // now a key or a plain scalar
        char* rest = c + pos;
        // find "key:" (a colon followed by space or end), honouring a quoted key
        int colon = -1; uint32_t kend = 0;
        {
            uint32_t i = 0; char q = 0;
            if (rest[0] == '\'' || rest[0] == '"') { q = rest[0]; i = 1; while (rest[i] && rest[i] != q) i++; if (rest[i]) i++; }
            for (; rest[i]; i++) {
                if (!q && rest[i] == ':' && (rest[i + 1] == ' ' || rest[i + 1] == 0)) { colon = (int)i; break; }
                if (q && rest[i] == ':' && (rest[i + 1] == ' ' || rest[i + 1] == 0)) { colon = (int)i; break; }
                if (!q && (rest[i] == '[' || rest[i] == '{') && i == 0) break;                // a flow scalar item
            }
            kend = (uint32_t)colon;
        }
        if (colon < 0 || rest[0] == '[' || rest[0] == '{') {
            // a scalar sequence item or stray scalar: attach to the item frame
            if (sp == 0 || !stack[sp - 1].item) { errors++; return; }
            pending = true; block = false; vallen = 0; pend_indent = stack[sp - 1].indent;
            int d = build_path(0, 0);
            want_pending = !want || want(ctx, kp, d);
            if (want_pending) append_val(rest, slen(rest), false);
            return;
        }
        // mapping key
        while (sp > 0 && stack[sp - 1].indent >= col) sp--;      // a key closes every frame at its column or deeper
        if (sp >= MAX_DEPTH) { errors++; return; }
        Frame* f = &stack[sp++];
        f->indent = col; f->item = false; f->next_item = 0; f->item_no = 0;
        {
            char tmp[KEY_MAX]; uint32_t k = 0;
            for (uint32_t i = 0; i < kend && k < KEY_MAX - 1; i++) tmp[k++] = rest[i];
            tmp[k] = 0;
            while (k && tmp[k - 1] == ' ') tmp[--k] = 0;
            if (k >= 2 && (tmp[0] == '\'' || tmp[0] == '"') && tmp[k - 1] == tmp[0]) { for (uint32_t i = 1; i + 1 < k; i++) tmp[i - 1] = tmp[i]; tmp[k - 2] = 0; }
            scpy(f->key, tmp, KEY_MAX);
        }
        char* after = rest + kend + 1;
        while (*after == ' ') after++;
        if (!*after) return;                                    // children follow
        pend_indent = col;
        int d = build_path(0, 0);
        want_pending = !want || want(ctx, kp, d);
        if (*after == '[' || *after == '{') want_pending = true;      // flow collections are filtered per element when parsed
        if (*after == '>' || *after == '|') {
            // block scalar header: > >- >+ | |- |+ (optionally an indent digit)
            pending = true; block = true; vallen = 0; block_indent = col; block_fold = (*after == '>');
            return;
        }
        pending = true; block = false; vallen = 0;
        if (want_pending) append_val(after, slen(after), false);
    }

    // byte feed
    void Feed(const uint8_t* d, uint32_t n) {
        for (uint32_t i = 0; i < n; i++) {
            char c = (char)d[i];
            if (c == '\n') {
                process_line(line, linelen);
                linelen = 0; line_cut = false;
            } else if (linelen < LINE_MAX - 1) line[linelen++] = c;
            else line_cut = true;                                // over long line: the rest is dropped
        }
    }
    void Finish() {
        if (linelen) { process_line(line, linelen); linelen = 0; }
        flush_pending();
        if (in_doc && doc) doc(ctx, false);
        in_doc = false;
    }
};

}  // namespace StoreP
