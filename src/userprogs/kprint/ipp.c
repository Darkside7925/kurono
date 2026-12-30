// ipp encode/decode (rfc 8010) for the client and the cups-compatible server
#include "kp.h"

void buf_put(buf_t *b, const void *d, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 1024;
        while (c < b->n + n + 1) c *= 2;
        uint8_t *p = realloc(b->p, c);
        if (!p) { kp_log("out of memory"); exit(1); }
        b->p = p; b->cap = c;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
    b->p[b->n] = 0;
}
void buf_free(buf_t *b) { free(b->p); memset(b, 0, sizeof *b); }

void ipp_init(ipp_t *m, uint16_t code, uint32_t id) {
    memset(m, 0, sizeof *m);
    m->major = 2; m->minor = 0; m->code = code; m->id = id;
}
void ipp_free(ipp_t *m) {
    for (int i = 0; i < m->na; i++) {
        free(m->a[i].name);
        for (int k = 0; k < m->a[i].nv; k++) free(m->a[i].v[k].d);
        free(m->a[i].v);
    }
    free(m->a);
    memset(m, 0, sizeof *m);
}
void ipp_group(ipp_t *m, int group) { m->curgroup = group; m->gidx++; }

void ipp_addv(ipp_attr_t *a, const void *val, int len) {
    a->v = realloc(a->v, (a->nv + 1) * sizeof *a->v);
    ipp_val_t *v = &a->v[a->nv++];
    v->len = (uint16_t)len;
    v->d = malloc(len + 1);
    if (len) memcpy(v->d, val, len);
    v->d[len] = 0;
}
ipp_attr_t *ipp_add(ipp_t *m, int tag, const char *name, const void *val, int len) {
    if (m->na == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 64;
        m->a = realloc(m->a, m->cap * sizeof *m->a);
    }
    ipp_attr_t *a = &m->a[m->na++];
    memset(a, 0, sizeof *a);
    a->group = (uint8_t)m->curgroup; a->gidx = m->gidx; a->tag = (uint8_t)tag;
    a->name = strdup(name);
    ipp_addv(a, val, len);
    return a;
}
void ipp_str(ipp_t *m, int tag, const char *name, const char *s) {
    size_t n = strlen(s);
    if (n > 1023) n = 1023;
    ipp_add(m, tag, name, s, (int)n);
}
void ipp_strs(ipp_t *m, int tag, const char *name, const char *const *s, int n) {
    if (n <= 0) return;
    ipp_attr_t *a = ipp_add(m, tag, name, s[0], (int)strlen(s[0]));
    for (int i = 1; i < n; i++) ipp_addv(a, s[i], (int)strlen(s[i]));
}
static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
void ipp_int(ipp_t *m, int tag, const char *name, int v) { uint8_t b[4]; be32(b, v); ipp_add(m, tag, name, b, 4); }
void ipp_ints(ipp_t *m, int tag, const char *name, const int *v, int n) {
    if (n <= 0) return;
    uint8_t b[4]; be32(b, v[0]);
    ipp_attr_t *a = ipp_add(m, tag, name, b, 4);
    for (int i = 1; i < n; i++) { be32(b, v[i]); ipp_addv(a, b, 4); }
}
void ipp_bool(ipp_t *m, const char *name, int v) { uint8_t b = v != 0; ipp_add(m, V_BOOL, name, &b, 1); }
void ipp_range(ipp_t *m, const char *name, int lo, int hi) {
    uint8_t b[8]; be32(b, lo); be32(b + 4, hi); ipp_add(m, V_RANGE, name, b, 8);
}
void ipp_res(ipp_t *m, const char *name, int dpi) {
    uint8_t b[9]; be32(b, dpi); be32(b + 4, dpi); b[8] = 3; ipp_add(m, V_RESOLUTION, name, b, 9);
}

static void put8(buf_t *b, int v) { uint8_t c = v; buf_put(b, &c, 1); }
static void put16(buf_t *b, int v) { uint8_t c[2] = { v >> 8, v }; buf_put(b, c, 2); }

void ipp_encode(const ipp_t *m, buf_t *out) {
    put8(out, m->major); put8(out, m->minor); put16(out, m->code);
    uint8_t id[4]; be32(id, m->id); buf_put(out, id, 4);
    int group = -1, gidx = -1;
    for (int i = 0; i < m->na; i++) {
        const ipp_attr_t *a = &m->a[i];
        if (a->group != group || a->gidx != gidx) { put8(out, a->group); group = a->group; gidx = a->gidx; }
        for (int k = 0; k < a->nv; k++) {
            put8(out, a->tag);
            int nl = k ? 0 : (int)strlen(a->name);
            put16(out, nl); buf_put(out, a->name, nl);
            put16(out, a->v[k].len); buf_put(out, a->v[k].d, a->v[k].len);
        }
    }
    put8(out, IPP_TAG_END);
}

long ipp_decode(ipp_t *m, const uint8_t *d, size_t n) {
    memset(m, 0, sizeof *m);
    if (n < 8) return 0;
    m->major = d[0]; m->minor = d[1]; m->code = d[2] << 8 | d[3]; m->id = rd32(d + 4);
    size_t p = 8;
    int depth = 0;           // collections are skipped whole
    ipp_attr_t *last = NULL;
    for (;;) {
        if (p >= n) { ipp_free(m); return 0; }
        int tag = d[p++];
        if (tag == IPP_TAG_END) return (long)p;
        if (tag < 0x10) { ipp_group(m, tag); last = NULL; continue; }
        if (p + 2 > n) { ipp_free(m); return 0; }
        size_t nl = d[p] << 8 | d[p + 1]; p += 2;
        if (p + nl + 2 > n) { ipp_free(m); return 0; }
        const uint8_t *name = d + p; p += nl;
        size_t vl = d[p] << 8 | d[p + 1]; p += 2;
        if (p + vl > n) { ipp_free(m); return 0; }
        const uint8_t *val = d + p; p += vl;
        if (depth) {
            if (tag == V_BEGCOL) depth++;
            else if (tag == V_ENDCOL) depth--;
            continue;
        }
        if (m->na > 4000) { ipp_free(m); return -1; }
        if (nl) {
            char nm[256];
            size_t k = nl < sizeof nm - 1 ? nl : sizeof nm - 1;
            memcpy(nm, name, k); nm[k] = 0;
            last = ipp_add(m, tag, nm, val, (int)vl);
        } else if (last) {
            if (last->nv > 2000) { ipp_free(m); return -1; }
            ipp_addv(last, val, (int)vl);
        }
        if (tag == V_BEGCOL) depth = 1;
    }
}

ipp_attr_t *ipp_find(const ipp_t *m, const char *name) {
    for (int i = 0; i < m->na; i++) if (!strcmp(m->a[i].name, name)) return &m->a[i];
    return NULL;
}
ipp_attr_t *ipp_find_g(const ipp_t *m, int group, const char *name) {
    for (int i = 0; i < m->na; i++)
        if (m->a[i].group == group && !strcmp(m->a[i].name, name)) return &m->a[i];
    return NULL;
}
int ipp_vint(const ipp_attr_t *a, int i) {
    if (!a || i >= a->nv) return 0;
    if (a->v[i].len == 1) return a->v[i].d[0];
    if (a->v[i].len < 4) return 0;
    return (int)rd32(a->v[i].d);
}
void ipp_vstr(const ipp_attr_t *a, int i, char *out, size_t n) {
    out[0] = 0;
    if (!a || i >= a->nv || !n) return;
    const uint8_t *d = a->v[i].d;
    size_t len = a->v[i].len;
    if (a->tag == 0x35 || a->tag == 0x36) {      // with language: lang, then text
        if (len < 4) return;
        size_t ll = d[0] << 8 | d[1];
        if (ll + 4 > len) return;
        d += 2 + ll;
        len = d[0] << 8 | d[1];
        d += 2;
        if (d + len > a->v[i].d + a->v[i].len) return;
    }
    if (len > n - 1) len = n - 1;
    memcpy(out, d, len);
    out[len] = 0;
    for (size_t k = 0; k < len; k++) if ((uint8_t)out[k] < 32) out[k] = ' ';
}
int ipp_has(const ipp_attr_t *a, const char *kw) {
    char s[128];
    for (int i = 0; a && i < a->nv; i++) { ipp_vstr(a, i, s, sizeof s); if (!strcasecmp(s, kw)) return 1; }
    return 0;
}
int ipp_has_int(const ipp_attr_t *a, int v) {
    for (int i = 0; a && i < a->nv; i++) if (ipp_vint(a, i) == v) return 1;
    return 0;
}
