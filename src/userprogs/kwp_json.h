// kwp_json.h - small bounded json dom parser for untrusted wallpaper engine files
// header-only, static functions, c99, no globals. nodes live in an arena owned by the
// kwj_doc, so every pointer stays valid until kwj_free. input may carry a utf-8 bom,
// trailing commas and bare nan-free numbers like -0.00000 (all seen in real scene.json).
#ifndef KWP_JSON_H
#define KWP_JSON_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum { KWJ_NULL = 0, KWJ_BOOL, KWJ_NUM, KWJ_STR, KWJ_ARR, KWJ_OBJ };

#define KWJ_MAX_DEPTH 48
#define KWJ_MAX_INPUT (64u << 20)
#define KWJ_MAX_NODES (4u << 20)
#define KWJ_MAX_STR (8u << 20)

typedef struct kwj {
    uint8_t type;
    uint8_t b;            // bool value
    int32_t count;        // children (arr/obj)
    double num;
    const char* key;      // member name when this node is an object member
    const char* str;      // string value (utf-8, nul terminated) and strlen in slen
    uint32_t slen;
    struct kwj* child;    // first child
    struct kwj* next;     // next sibling
} kwj;

typedef struct kwj_chunk { struct kwj_chunk* next; size_t used, cap; } kwj_chunk;

typedef struct {
    kwj* root;
    kwj_chunk* chunks;
    uint32_t nodes;
    int err;              // nonzero when parsing failed
} kwj_doc;

// parser state
typedef struct {
    const unsigned char* p;
    const unsigned char* e;
    kwj_doc* d;
    int depth;
    int bad;
} kwj_ps;

static void* kwj_alloc(kwj_doc* d, size_t n) {
    n = (n + 15) & ~(size_t)15;
    kwj_chunk* c = d->chunks;
    if (!c || c->cap - c->used < n) {
        size_t cap = n > (60u << 10) ? n : (64u << 10);
        kwj_chunk* nc = (kwj_chunk*)malloc(sizeof(kwj_chunk) + cap);
        if (!nc) return NULL;
        nc->next = d->chunks; nc->used = 0; nc->cap = cap;
        d->chunks = nc;
        c = nc;
    }
    void* r = (char*)(c + 1) + c->used;
    c->used += n;
    return r;
}

static kwj* kwj_node(kwj_ps* s, int type) {
    if (s->d->nodes >= KWJ_MAX_NODES) { s->bad = 1; return NULL; }
    kwj* n = (kwj*)kwj_alloc(s->d, sizeof(kwj));
    if (!n) { s->bad = 1; return NULL; }
    memset(n, 0, sizeof *n);
    n->type = (uint8_t)type;
    s->d->nodes++;
    return n;
}

static void kwj_ws(kwj_ps* s) {
    for (;;) {
        while (s->p < s->e && (*s->p == ' ' || *s->p == '\t' || *s->p == '\r' || *s->p == '\n')) s->p++;
        // tolerate // and /* */ comments (some hand edited files)
        if (s->p + 1 < s->e && s->p[0] == '/' && s->p[1] == '/') {
            while (s->p < s->e && *s->p != '\n') s->p++;
            continue;
        }
        if (s->p + 1 < s->e && s->p[0] == '/' && s->p[1] == '*') {
            s->p += 2;
            while (s->p + 1 < s->e && !(s->p[0] == '*' && s->p[1] == '/')) s->p++;
            s->p = (s->p + 1 < s->e) ? s->p + 2 : s->e;
            continue;
        }
        break;
    }
}

static int kwj_hex4(const unsigned char* p) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        int c = p[i], h;
        if (c >= '0' && c <= '9') h = c - '0';
        else if (c >= 'a' && c <= 'f') h = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') h = c - 'A' + 10;
        else return -1;
        v = v * 16 + h;
    }
    return v;
}

static int kwj_put_utf8(char* o, uint32_t cp) {
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 63)); o[2] = (char)(0x80 | (cp & 63));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 63));
    o[2] = (char)(0x80 | ((cp >> 6) & 63)); o[3] = (char)(0x80 | (cp & 63));
    return 4;
}

// parse a string literal (opening quote already at s->p); returns arena copy or NULL
static char* kwj_string(kwj_ps* s, uint32_t* outlen) {
    s->p++;                                   // opening quote
    const unsigned char* q = s->p;
    size_t raw = 0;
    while (q < s->e && *q != '"') { if (*q == '\\' && q + 1 < s->e) q++; q++; raw++; if (raw > KWJ_MAX_STR) { s->bad = 1; return NULL; } }
    if (q >= s->e) { s->bad = 1; return NULL; }
    // decoded text is never longer than the raw text (\uXXXX = 6 raw -> at most 3 bytes)
    size_t span = (size_t)(q - s->p);
    char* o = (char*)kwj_alloc(s->d, span + 1);
    if (!o) { s->bad = 1; return NULL; }
    size_t n = 0;
    const unsigned char* p = s->p;
    while (p < q) {
        unsigned c = *p++;
        if (c != '\\') { o[n++] = (char)c; continue; }
        if (p >= q) break;
        c = *p++;
        switch (c) {
        case 'n': o[n++] = '\n'; break;
        case 't': o[n++] = '\t'; break;
        case 'r': o[n++] = '\r'; break;
        case 'b': o[n++] = '\b'; break;
        case 'f': o[n++] = '\f'; break;
        case 'u': {
            if (q - p < 4) { s->bad = 1; return NULL; }
            int h = kwj_hex4(p);
            if (h < 0) { s->bad = 1; return NULL; }
            p += 4;
            uint32_t cp = (uint32_t)h;
            if (cp >= 0xD800 && cp < 0xDC00 && q - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                int l = kwj_hex4(p + 2);
                if (l >= 0xDC00 && l < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (uint32_t)(l - 0xDC00); p += 6; }
            }
            if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD;
            n += (size_t)kwj_put_utf8(o + n, cp);
            break;
        }
        default: o[n++] = (char)c; break;     // \" \\ \/ and unknown escapes keep the char
        }
    }
    o[n] = 0;
    s->p = q + 1;
    if (outlen) *outlen = (uint32_t)n;
    return o;
}

static kwj* kwj_value(kwj_ps* s);

static int kwj_lit(kwj_ps* s, const char* w) {
    size_t n = strlen(w);
    if ((size_t)(s->e - s->p) >= n && memcmp(s->p, w, n) == 0) { s->p += n; return 1; }
    return 0;
}

static kwj* kwj_value(kwj_ps* s) {
    kwj_ws(s);
    if (s->bad || s->p >= s->e) { s->bad = 1; return NULL; }
    int c = *s->p;
    if (c == '{' || c == '[') {
        if (++s->depth > KWJ_MAX_DEPTH) { s->bad = 1; return NULL; }
        int obj = (c == '{');
        char close = obj ? '}' : ']';
        kwj* n = kwj_node(s, obj ? KWJ_OBJ : KWJ_ARR);
        if (!n) return NULL;
        s->p++;
        kwj* last = NULL;
        for (;;) {
            kwj_ws(s);
            if (s->p >= s->e) { s->bad = 1; return NULL; }
            if (*s->p == close) { s->p++; break; }
            if (*s->p == ',') { s->p++; continue; }   // also forgives doubled / trailing commas
            const char* key = NULL;
            if (obj) {
                if (*s->p != '"') { s->bad = 1; return NULL; }
                key = kwj_string(s, NULL);
                if (!key) return NULL;
                kwj_ws(s);
                if (s->p >= s->e || *s->p != ':') { s->bad = 1; return NULL; }
                s->p++;
            }
            kwj* v = kwj_value(s);
            if (!v) return NULL;
            v->key = key;
            if (last) last->next = v; else n->child = v;
            last = v;
            n->count++;
        }
        s->depth--;
        return n;
    }
    if (c == '"') {
        kwj* n = kwj_node(s, KWJ_STR);
        if (!n) return NULL;
        n->str = kwj_string(s, &n->slen);
        if (!n->str) return NULL;
        return n;
    }
    if (kwj_lit(s, "true")) { kwj* n = kwj_node(s, KWJ_BOOL); if (n) n->b = 1; return n; }
    if (kwj_lit(s, "false")) { kwj* n = kwj_node(s, KWJ_BOOL); return n; }
    if (kwj_lit(s, "null")) return kwj_node(s, KWJ_NULL);
    if (c == '-' || c == '+' || c == '.' || (c >= '0' && c <= '9')) {
        char buf[64];
        size_t n = 0;
        while (s->p < s->e && n < sizeof buf - 1) {
            int ch = *s->p;
            if ((ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.' || ch == 'e' || ch == 'E') { buf[n++] = (char)ch; s->p++; }
            else break;
        }
        buf[n] = 0;
        kwj* v = kwj_node(s, KWJ_NUM);
        if (!v) return NULL;
        char* end = NULL;
        v->num = strtod(buf, &end);
        if (end == buf) { s->bad = 1; return NULL; }
        if (!(v->num == v->num) || v->num > 1e300 || v->num < -1e300) v->num = 0;
        return v;
    }
    s->bad = 1;
    return NULL;
}

// parse a buffer; returns 0 and fills d on success, -1 on error (d is freed then)
static void kwj_free(kwj_doc* d) {
    kwj_chunk* c = d->chunks;
    while (c) { kwj_chunk* n = c->next; free(c); c = n; }
    d->chunks = NULL; d->root = NULL; d->nodes = 0;
}

static int kwj_parse(kwj_doc* d, const unsigned char* data, size_t len) {
    memset(d, 0, sizeof *d);
    if (!data || len == 0 || len > KWJ_MAX_INPUT) { d->err = 1; return -1; }
    kwj_ps s;
    s.p = data; s.e = data + len; s.d = d; s.depth = 0; s.bad = 0;
    if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) s.p += 3;
    d->root = kwj_value(&s);
    if (!d->root || s.bad) { kwj_free(d); d->err = 1; return -1; }
    return 0;
}

// accessors (all null safe)
static const kwj* kwj_get(const kwj* o, const char* key) {
    if (!o || o->type != KWJ_OBJ) return NULL;
    for (const kwj* c = o->child; c; c = c->next) if (c->key && strcmp(c->key, key) == 0) return c;
    return NULL;
}

static const kwj* kwj_at(const kwj* a, int i) {
    if (!a || (a->type != KWJ_ARR && a->type != KWJ_OBJ) || i < 0) return NULL;
    const kwj* c = a->child;
    while (c && i-- > 0) c = c->next;
    return c;
}

static int kwj_len(const kwj* a) { return (a && (a->type == KWJ_ARR || a->type == KWJ_OBJ)) ? a->count : 0; }

static const char* kwj_cstr(const kwj* n) { return (n && n->type == KWJ_STR) ? n->str : NULL; }

static double kwj_num(const kwj* n, double def) {
    if (!n) return def;
    if (n->type == KWJ_NUM) return n->num;
    if (n->type == KWJ_BOOL) return n->b ? 1.0 : 0.0;
    if (n->type == KWJ_STR && n->str) {
        char* end = NULL;
        double v = strtod(n->str, &end);
        if (end != n->str && v == v) return v;
    }
    return def;
}

static int kwj_bool(const kwj* n, int def) {
    if (!n) return def;
    if (n->type == KWJ_BOOL) return n->b;
    if (n->type == KWJ_NUM) return n->num != 0.0;
    if (n->type == KWJ_STR && n->str) {
        if (strcmp(n->str, "true") == 0) return 1;
        if (strcmp(n->str, "false") == 0) return 0;
        return strtod(n->str, NULL) != 0.0;
    }
    return def;
}

// "x y z" string (also array of numbers, or a single number) -> up to n floats; returns how many were read
static int kwj_vec(const kwj* v, float* out, int n) {
    int k = 0;
    if (!v) return 0;
    if (v->type == KWJ_NUM || v->type == KWJ_BOOL) { out[0] = (float)kwj_num(v, 0); return 1; }
    if (v->type == KWJ_ARR) {
        for (const kwj* c = v->child; c && k < n; c = c->next) out[k++] = (float)kwj_num(c, 0);
        return k;
    }
    if (v->type == KWJ_STR && v->str) {
        const char* p = v->str;
        while (*p && k < n) {
            while (*p == ' ' || *p == '\t' || *p == ',') p++;
            if (!*p) break;
            char* end = NULL;
            double d = strtod(p, &end);
            if (end == p) break;
            if (!(d == d)) d = 0;
            out[k++] = (float)d;
            p = end;
        }
    }
    return k;
}

// like kwj_vec but a lone value is splatted and missing entries come from def[]
static void kwj_vecd(const kwj* v, float* out, int n, const float* def) {
    float t[8] = {0};
    int k = kwj_vec(v, t, n > 8 ? 8 : n);
    if (k == 1 && n > 1) for (int i = 1; i < n; i++) t[i] = t[0];
    for (int i = 0; i < n; i++) out[i] = (v && i < k) || (k == 1 && v) ? t[i] : def[i];
}

// user bindings
// a bound value is {"user": "name" | {"name":..,"condition":..}, "value": inline}.
// props is project.json general.properties (object name -> {value:..}); the property value
// wins when defined, else the inline value. plain values pass through unchanged.
static const kwj* kwj_resolve(const kwj* n, const kwj* props) {
    if (!n || n->type != KWJ_OBJ) return n;
    const kwj* val = kwj_get(n, "value");
    const kwj* u = kwj_get(n, "user");
    if (!val && !u) return n;
    if (u && props) {
        const char* name = NULL;
        if (u->type == KWJ_STR) name = u->str;
        else if (u->type == KWJ_OBJ) name = kwj_cstr(kwj_get(u, "name"));
        if (name) {
            const kwj* p = kwj_get(props, name);
            const kwj* pv = kwj_get(p, "value");
            if (pv) return pv;
        }
    }
    return val ? val : n;
}

static double kwj_rnum(const kwj* n, const kwj* props, double def) { return kwj_num(kwj_resolve(n, props), def); }
static int kwj_rbool(const kwj* n, const kwj* props, int def) { return kwj_bool(kwj_resolve(n, props), def); }
__attribute__((unused)) static const char* kwj_rstr(const kwj* n, const kwj* props) { return kwj_cstr(kwj_resolve(n, props)); }
static void kwj_rvec(const kwj* n, const kwj* props, float* out, int cnt, const float* def) {
    kwj_vecd(kwj_resolve(n, props), out, cnt, def);
}

#endif
// end of file.
