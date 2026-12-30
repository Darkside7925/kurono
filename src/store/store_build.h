// store_build.h: turns AppStream components (Alpine XML, Debian DEP-11 YAML) and kpkg items into the catalog image
// ("KSC1", see store_catalog_fmt.h). Pure code (no kernel calls): the kernel service and the host test use it.
//
// one record per AppStream component id (lowercase, ".desktop" stripped), sources merged by that id, then by
// launchable desktop-id, then (kpkg) by package name. Text of the first source that has a field wins, later sources
// fill the blanks and add their own package name (pkg[SRC_ALPINE] stays known even when the VM runs Debian: the native
// trial needs it). Only desktop-application and console-application components are kept. Every size is capped:
// internet data cannot make a record bigger than the fixed buffers below, and the pool is capped at 48 MiB.
#pragma once
#include "store_env.h"
#include "store_catalog_fmt.h"
#include "store_xml.h"
#include "store_yaml.h"

namespace StoreP {

// plain text accumulator for AppStream descriptions (<p>, <li>, html fragments)
struct TextAcc {
    char* buf; uint32_t len, cap; int nl; bool bullet, space, full;
    void Init(char* b, uint32_t c) { buf = b; cap = c; len = 0; nl = 0; bullet = false; space = false; full = false; if (c) b[0] = 0; }
    void put(char c) { if (len + 1 < cap) { buf[len++] = c; buf[len] = 0; } else full = true; }
    void Text(const char* s, uint32_t n) {
        for (uint32_t i = 0; i < n && !full; i++) {
            char c = s[i];
            if (c == ' ' || c == '\n' || c == '\t' || c == '\r') { space = true; continue; }
            if (len > 0) {
                if (nl) { while (nl) { put('\n'); nl--; } }
                else if (space) put(' ');
            }
            nl = 0; space = false;
            if (bullet) { put('-'); put(' '); bullet = false; }
            put(c);
        }
    }
    void Para() { if (len > 0) nl = 2; bullet = false; }
    void Item() { if (len > 0) nl = 1; bullet = true; }
    void Line() { if (len > 0 && nl < 1) nl = 1; }
    void Finish() {
        if (full) {                                           // drop a cut utf-8 sequence
            while (len > 0 && ((unsigned char)buf[len - 1] & 0xC0) == 0x80) len--;
            if (len > 0 && ((unsigned char)buf[len - 1] & 0x80)) len--;
            buf[len] = 0;
        }
        while (len > 0 && (buf[len - 1] == ' ' || buf[len - 1] == '\n')) buf[--len] = 0;
    }
    // an html fragment (DEP-11 descriptions are html text): tags become paragraph/list structure, entities decode
    void Html(const char* h) {
        for (uint32_t i = 0; h[i] && !full;) {
            if (h[i] == '<') {
                uint32_t j = i + 1; char nm[8]; uint32_t k = 0;
                bool close = false;
                if (h[j] == '/') { close = true; j++; }
                while (h[j] && h[j] != '>' && h[j] != ' ' && h[j] != '/' && k < 7) nm[k++] = lc(h[j++]);
                nm[k] = 0;
                while (h[j] && h[j] != '>') j++;
                if (seq(nm, "p")) Para();
                else if (seq(nm, "li")) { if (!close) Item(); }
                else if (seq(nm, "ul") || seq(nm, "ol")) Line();
                else if (seq(nm, "br")) Line();
                i = h[j] ? j + 1 : j;
                continue;
            }
            if (h[i] == '&') {
                uint32_t j = i + 1; while (h[j] && h[j] != ';' && j - i < 12) j++;
                char o[5];
                int w = h[j] == ';' ? entity_decode(h + i + 1, j - i - 1, o) : 0;
                if (w) { Text(o, (uint32_t)w); i = j + 1; continue; }
            }
            Text(h + i, 1); i++;
        }
    }
};

struct Builder {
    enum { NONE = 0xFFFFFFFFu, POOL_CAP = 48u << 20, MAX_RECS = 20000 };
    enum HK { K_ID = 0, K_DESKTOP, K_ICON, K_PKG0, K_PKG1, K_PKG2 };    // hash entry kinds (K_PKG0 + source)
    enum { PKG_BASE = K_PKG0 };

    struct HE { uint32_t hash, key, rec, kind; };
    struct Shot { char url[240]; char cap[112]; char src[240]; int thumb_w; };
    struct Cur {
        bool active, skip, have_type; int kind;
        char id[128], name[110], summary[220], developer[90], licence[48], homepage[200], desktop[128], pkg[72];
        char icon_cached[100], icon_remote[240], rver[40], relnotes[420], keywords[320], cats[200], desc[2100];
        int icon_remote_w; uint32_t rel_ts;
        Shot shot[StoreCat::MAX_SHOTS]; int nshots;
        int oars;                  // 0 no rating, else 1 + highest severity (0 none .. 3 intense) -> age
        int oars_sev;
    };

    // pool + records
    char* pool; uint32_t pool_len, pool_cap; bool failed;
    StoreCat::Rec* recs; uint32_t nrec, cap_rec;
    HE* ht; uint32_t ht_cap, ht_n;
    uint8_t* icon_found;                                      // per record, set by IconWanted
    Cur* cur;
    int src; char media[200];
    uint32_t prefer_src_mask;
    // parse state
    char leaf[640]; uint32_t leaflen; char path[XmlReader::MAX_DEPTH + 1][24]; int skip_depth; bool in_desc, in_rel_desc, rel_current;
    char attr_type[24]; int attr_w; char attr_lang_dummy;
    int shot_open, shot_img_w; char shot_img_type[16];
    TextAcc acc; TextAcc relacc;
    char desc_tmp[2100]; char relnotes_tmp[420];
    // yaml state
    int y_rel_idx, y_shot_idx; char y_tmp_url[240]; int y_tmp_thumb_idx; bool y_rel_have; char y_rel_ver[40]; uint32_t y_rel_ts; char y_rel_notes[420];
    char y_remote_tmp[240]; char y_oars_id[40];
    // stats
    uint32_t st_components, st_skipped_type, st_bad, st_added, st_merged;
    uint64_t st_pool_wasted;

    Builder() : pool(0), recs(0), ht(0), icon_found(0), cur(0) {}

    bool Init() {
        pool_cap = 1u << 20; pool = (char*)ST_ALLOC(pool_cap); pool_len = 1; failed = false;
        cap_rec = 1024; recs = (StoreCat::Rec*)ST_ALLOC(sizeof(StoreCat::Rec) * cap_rec); nrec = 0;
        ht_cap = 4096; ht = (HE*)ST_ALLOC(sizeof(HE) * ht_cap); ht_n = 0;
        cur = (Cur*)ST_ALLOC(sizeof(Cur));
        if (!pool || !recs || !ht || !cur) { Free(); return false; }
        pool[0] = 0;
        for (uint32_t i = 0; i < ht_cap; i++) ht[i].rec = NONE;
        mzero(cur, sizeof(Cur));
        src = 1; media[0] = 0; prefer_src_mask = 0;
        st_components = st_skipped_type = st_bad = st_added = st_merged = 0; st_pool_wasted = 0;
        skip_depth = 0; in_desc = in_rel_desc = rel_current = false; shot_open = -1;
        y_rel_idx = -1; y_shot_idx = -1; y_tmp_thumb_idx = -1; y_rel_have = false;
        return true;
    }
    void Free() {
        if (pool) ST_FREE(pool);
        if (recs) ST_FREE(recs);
        if (ht) ST_FREE(ht);
        if (cur) ST_FREE(cur);
        if (icon_found) ST_FREE(icon_found);
        pool = 0; recs = 0; ht = 0; cur = 0; icon_found = 0;
    }

    // pool
    uint32_t add(const char* s) {
        if (!s || !*s || failed) return 0;
        uint32_t n = slen(s) + 1;
        if (pool_len + n > pool_cap) {
            uint32_t nc = pool_cap * 2;
            while (nc < pool_len + n) nc *= 2;
            if (nc > POOL_CAP) nc = POOL_CAP;
            if (pool_len + n > nc) { failed = true; return 0; }
            char* np = (char*)ST_ALLOC(nc);
            if (!np) { failed = true; return 0; }
            mcopy(np, pool, pool_len);
            ST_FREE(pool); pool = np; pool_cap = nc;
        }
        uint32_t off = pool_len;
        mcopy(pool + off, s, n);
        pool_len += n;
        return off;
    }
    static uint32_t hash_of(const char* s) { uint32_t h = 2166136261u; while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; } return h; }
    // lowercase key, ".desktop" stripped when asked
    static void norm_key(const char* in, char* out, uint32_t max, bool strip_desktop) {
        uint32_t n = 0;
        while (in[n] && n + 1 < max) { out[n] = lc(in[n]); n++; }
        out[n] = 0;
        if (strip_desktop && n > 8 && seq(out + n - 8, ".desktop")) out[n - 8] = 0;
    }
    void ht_grow() {
        uint32_t nc = ht_cap * 2;
        HE* nt = (HE*)ST_ALLOC(sizeof(HE) * nc);
        if (!nt) { failed = true; return; }
        for (uint32_t i = 0; i < nc; i++) nt[i].rec = NONE;
        for (uint32_t i = 0; i < ht_cap; i++) if (ht[i].rec != NONE) {
            uint32_t p = ht[i].hash & (nc - 1);
            while (nt[p].rec != NONE) p = (p + 1) & (nc - 1);
            nt[p] = ht[i];
        }
        ST_FREE(ht); ht = nt; ht_cap = nc;
    }
    void ht_put(int kind, const char* key, uint32_t rec) {
        if (!*key || failed) return;
        if ((ht_n + 1) * 2 > ht_cap) ht_grow();
        if (failed) return;
        uint32_t h = hash_of(key) ^ ((uint32_t)kind * 0x9E3779B1u);
        uint32_t p = h & (ht_cap - 1);
        while (ht[p].rec != NONE) p = (p + 1) & (ht_cap - 1);
        ht[p].hash = h; ht[p].kind = (uint32_t)kind; ht[p].rec = rec; ht[p].key = add(key); ht_n++;
    }
    // first record with this key (cont: continue after *pos, for duplicate keys)
    uint32_t ht_get(int kind, const char* key, uint32_t* pos = 0) const {
        uint32_t h = hash_of(key) ^ ((uint32_t)kind * 0x9E3779B1u);
        uint32_t p = pos && *pos != NONE ? ((*pos + 1) & (ht_cap - 1)) : (h & (ht_cap - 1));
        while (ht[p].rec != NONE) {
            if (ht[p].hash == h && ht[p].kind == (uint32_t)kind && seq(pool + ht[p].key, key)) { if (pos) *pos = p; return ht[p].rec; }
            p = (p + 1) & (ht_cap - 1);
        }
        return NONE;
    }

    // categories
    static bool word_in(const char* w, const char* list) {            // list: space separated lowercase words
        uint32_t wl = slen(w);
        for (const char* p = list; *p;) {
            while (*p == ' ') p++;
            const char* s = p; while (*p && *p != ' ') p++;
            if ((uint32_t)(p - s) == wl) { bool eq = true; for (uint32_t i = 0; i < wl; i++) if (s[i] != w[i]) { eq = false; break; } if (eq) return true; }
        }
        return false;
    }
    static int map_one(const char* w) {                              // lowercase freedesktop category -> store category or -1
        if (word_in(w, "game actiongame adventuregame arcadegame boardgame blocksgame cardgame emulator kidsgame logicgame roleplaying shooter simulation sportsgame strategygame")) return StoreCat::CAT_GAMES;
        if (word_in(w, "network webbrowser email chat instantmessaging ircclient feed filetransfer p2p remoteaccess news videoconference dialup telephony")) return StoreCat::CAT_INTERNET;
        if (word_in(w, "graphics 2dgraphics 3dgraphics rastergraphics vectorgraphics photography scanning ocr viewer")) return StoreCat::CAT_GRAPHICS;
        if (word_in(w, "audiovideo audio video player recorder midi mixer sequencer tuner tv music discburning audiovideoediting")) return StoreCat::CAT_SOUNDVIDEO;
        if (word_in(w, "office wordprocessor spreadsheet presentation calendar contactmanagement projectmanagement finance publishing flowchart")) return StoreCat::CAT_OFFICE;
        if (word_in(w, "development ide debugger building guidesigner profiling revisioncontrol translation webdevelopment database")) return StoreCat::CAT_DEVELOPMENT;
        if (word_in(w, "utility system settings accessibility archiving compression filemanager terminalemulator texteditor monitor filesystem packagemanager core security education science math")) return StoreCat::CAT_UTILITIES;
        return -1;
    }
    static void map_cats(const char* cats, uint32_t* mask, uint8_t* primary) {
        uint32_t m = 0; int prim = -1;
        char w[40];
        for (const char* p = cats; *p;) {
            while (*p == ' ' || *p == ';') p++;
            uint32_t n = 0;
            while (*p && *p != ' ' && *p != ';' && n < 39) w[n++] = lc(*p++);
            while (*p && *p != ' ' && *p != ';') p++;
            w[n] = 0;
            int c = map_one(w);
            if (c >= 0) { m |= 1u << c; if (prim < 0) prim = c; }
        }
        if (prim < 0) { prim = StoreCat::CAT_UTILITIES; m |= 1u << prim; }
        *mask = m; *primary = (uint8_t)prim;
    }

    static void addword(char* dst, uint32_t cap, const char* w) {
        uint32_t n = slen(dst), wl = slen(w);
        if (!wl || n + wl + 2 > cap) return;
        if (n) dst[n++] = ' ';
        mcopy(dst + n, w, wl); dst[n + wl] = 0;
    }

    // oars level -> severity
    void oars_note(const char* id, const char* lvl) {
        cur->oars = 1;
        if (sstarts(id, "money") || sstarts(id, "social")) return;
        int s = seq(lvl, "mild") ? 1 : seq(lvl, "moderate") ? 2 : seq(lvl, "intense") ? 3 : 0;
        if (s > cur->oars_sev) cur->oars_sev = s;
    }
    static uint8_t age_of(int oars, int sev) {
        if (!oars) return 0;
        return sev >= 3 ? 18 : sev == 2 ? 12 : sev == 1 ? 7 : 3;
    }

    // component lifecycle
    void BeginSource(int s, const char* media_base) {
        src = s; media[0] = 0; if (media_base) scpy(media, media_base, sizeof(media));
        skip_depth = 0; in_desc = in_rel_desc = false; cur->active = false;
    }
    void begin_component() {
        mzero(cur, sizeof(Cur));
        cur->active = true; cur->kind = -1;
        leaflen = 0; in_desc = in_rel_desc = false; shot_open = -1;
        y_rel_idx = -1; y_shot_idx = -1; y_tmp_thumb_idx = -1; y_rel_have = false; y_rel_notes[0] = 0; y_rel_ver[0] = 0; y_rel_ts = 0;
        acc.Init(cur->desc, sizeof(cur->desc));
        relacc.Init(relnotes_tmp, sizeof(relnotes_tmp));
    }
    void join_media(const char* rel, char* out, uint32_t max) {
        if (!rel || !*rel) { out[0] = 0; return; }
        bool abs = false;
        for (const char* p = rel; *p && *p != '/'; p++) if (p[0] == ':' && p[1] == '/' && p[2] == '/') { abs = true; break; }
        if (abs || !media[0]) { scpy(out, rel, max); return; }
        uint32_t n = scpy(out, media, max);
        if (n && out[n - 1] != '/' && n + 1 < max) out[n++] = '/', out[n] = 0;
        scpy(out + n, rel[0] == '/' ? rel + 1 : rel, max - n);
    }

    void finish_shot_choice(int i) {                                    // pick the url once a screenshot is complete
        if (i < 0 || i >= StoreCat::MAX_SHOTS) return;
        Shot& s = cur->shot[i];
        if (!s.url[0] && s.src[0]) scpy(s.url, s.src, sizeof(s.url));
    }

    void commit() {
        if (!cur->active) return;
        cur->active = false;
        if (cur->skip) { st_skipped_type++; return; }
        st_components++;
        if (!cur->id[0] || !cur->name[0] || cur->kind < 0) { st_bad++; return; }
        for (int i = 0; i < cur->nshots; i++) finish_shot_choice(i);
        char key[132], dkey[132];
        norm_key(cur->id, key, sizeof(key), true);
        norm_key(cur->desktop, dkey, sizeof(dkey), true);
        uint32_t idx = ht_get(K_ID, key);
        if (idx == NONE && dkey[0]) idx = ht_get(K_DESKTOP, dkey);
        if (idx == NONE && dkey[0]) idx = ht_get(K_ID, dkey);
        bool fresh = false;
        if (idx == NONE) {
            if (nrec >= MAX_RECS) { st_bad++; return; }
            if (nrec == cap_rec) {
                StoreCat::Rec* nr = (StoreCat::Rec*)ST_ALLOC(sizeof(StoreCat::Rec) * cap_rec * 2);
                if (!nr) { failed = true; return; }
                mcopy(nr, recs, sizeof(StoreCat::Rec) * nrec);
                ST_FREE(recs); recs = nr; cap_rec *= 2;
            }
            idx = nrec++;
            mzero(&recs[idx], sizeof(StoreCat::Rec));
            fresh = true; st_added++;
        } else st_merged++;
        StoreCat::Rec& r = recs[idx];
        using namespace StoreCat;
        auto setstr = [&](int field, const char* v) { if (!r.str[field] && v && *v) r.str[field] = add(v); };
        setstr(S_ID, cur->id); setstr(S_NAME, cur->name); setstr(S_SUMMARY, cur->summary); setstr(S_DEVELOPER, cur->developer);
        setstr(S_LICENCE, cur->licence); setstr(S_HOMEPAGE, cur->homepage); setstr(S_DESC, cur->desc);
        setstr(S_VERSION, cur->rver); setstr(S_RELNOTES, cur->relnotes); setstr(S_DESKTOP, cur->desktop);
        setstr(S_KEYWORDS, cur->keywords); setstr(S_CATS, cur->cats);
        if (!r.str[S_ICONFILE] && safe_file_name(cur->icon_cached)) setstr(S_ICONFILE, cur->icon_cached);
        if (!r.str[S_ICONURL] && cur->icon_remote[0]) { char u[260]; join_media(cur->icon_remote, u, sizeof(u)); setstr(S_ICONURL, u); }
        setstr(S_PKG0 + src, cur->pkg);
        if (r.nshots == 0) {
            for (int i = 0; i < cur->nshots; i++) {
                if (!cur->shot[i].url[0]) continue;
                char u[260]; join_media(cur->shot[i].url, u, sizeof(u));
                r.str[S_SHOT0 + r.nshots] = add(u);
                r.str[S_CAP0 + r.nshots] = add(cur->shot[i].cap);
                r.nshots++;
            }
        }
        if (cur->rel_ts > r.release_unix || (!r.release_unix && cur->rel_ts)) {
            if (cur->rel_ts > r.release_unix) { r.release_unix = cur->rel_ts; }
        }
        if (fresh) {
            r.kind = (uint8_t)cur->kind;
            uint32_t mask; uint8_t prim; map_cats(cur->cats, &mask, &prim);
            r.cat_mask = mask; r.primary_cat = prim;
            r.age = age_of(cur->oars, cur->oars_sev);
        } else if (!r.age) r.age = age_of(cur->oars, cur->oars_sev);
        r.avail |= (uint8_t)(src == SRC_ALPINE ? AV_ALPINE : src == SRC_DEBIAN ? AV_DEBIAN : AV_KPKG);
        // keys
        if (fresh || !ht_get(K_ID, key)) ht_put(K_ID, key, idx);
        if (dkey[0]) { uint32_t e = ht_get(K_DESKTOP, dkey); if (e == NONE) ht_put(K_DESKTOP, dkey, idx); }
        if (cur->pkg[0]) { char pk[80]; norm_key(cur->pkg, pk, sizeof(pk), false); if (ht_get(K_PKG0 + src, pk) == NONE) ht_put(K_PKG0 + src, pk, idx); }
        if (cur->icon_cached[0] && fresh && safe_file_name(cur->icon_cached)) ht_put(K_ICON, cur->icon_cached, idx);
    }

    // a file name we may use below /system/store/icons: no path, no dots-only, plain characters
    static bool safe_file_name(const char* n) {
        uint32_t l = slen(n);
        if (l == 0 || l > 90 || n[0] == '.') return false;
        for (uint32_t i = 0; i < l; i++) {
            char c = n[i];
            bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == '-' || c == '+' || c == '@';
            if (!ok) return false;
        }
        return true;
    }

    // XML (Alpine)
    static const char* attr(const XmlAttr* a, int n, const char* name) {
        for (int i = 0; i < n; i++) if (seq(a[i].name, name)) return a[i].value;
        return 0;
    }
    static uint32_t parse_date(const char* d) {                           // "YYYY-MM-DD" -> unix (UTC midnight)
        if (!d || slen(d) < 10 || d[4] != '-' || d[7] != '-') return 0;
        int y = 0, m = 0, dd = 0;
        for (int i = 0; i < 4; i++) { if (d[i] < '0' || d[i] > '9') return 0; y = y * 10 + (d[i] - '0'); }
        for (int i = 5; i < 7; i++) { if (d[i] < '0' || d[i] > '9') return 0; m = m * 10 + (d[i] - '0'); }
        for (int i = 8; i < 10; i++) { if (d[i] < '0' || d[i] > '9') return 0; dd = dd * 10 + (d[i] - '0'); }
        if (y < 1970 || y > 2100 || m < 1 || m > 12 || dd < 1 || dd > 31) return 0;
        static const int cum[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
        int64_t days = (int64_t)(y - 1970) * 365 + (y - 1969) / 4 - (y - 1901) / 100 + (y - 1601) / 400 + cum[m - 1] + dd - 1;
        if (m > 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) days++;
        return (uint32_t)(days * 86400);
    }
    static uint32_t parse_u32(const char* s) {
        uint64_t v = 0;
        for (; s && *s >= '0' && *s <= '9'; s++) { v = v * 10 + (uint32_t)(*s - '0'); if (v > 0xFFFFFFFFull) return 0; }
        return (uint32_t)v;
    }

    static void x_start(void* c, const char* name, const XmlAttr* a, int na, int depth) { ((Builder*)c)->xs(name, a, na, depth); }
    static void x_end(void* c, const char* name, int depth) { ((Builder*)c)->xe(name, depth); }
    static void x_text(void* c, const char* t, int n, int depth) { ((Builder*)c)->xt(t, n, depth); }

    void xs(const char* name, const XmlAttr* a, int na, int depth) {
        if (depth <= XmlReader::MAX_DEPTH) scpy(path[depth], name, 24);
        if (depth == 1) {
            const char* mb = attr(a, na, "media_baseurl");
            if (mb) scpy(media, mb, sizeof(media));
            return;
        }
        if (skip_depth) return;
        const char* lang = attr(a, na, "xml:lang");
        if (lang && *lang) { skip_depth = depth; return; }
        if (depth == 2 && seq(name, "component")) {
            begin_component();
            const char* t = attr(a, na, "type");
            if (!t || seq(t, "desktop-application") || seq(t, "desktop")) cur->kind = StoreCat::KIND_DESKTOP;
            else if (seq(t, "console-application")) cur->kind = StoreCat::KIND_CONSOLE;
            else cur->skip = true;
            return;
        }
        if (!cur->active || cur->skip) return;
        leaflen = 0;
        if (depth == 3) {
            if (seq(name, "description")) { in_desc = true; acc.Init(cur->desc, sizeof(cur->desc)); }
            else if (seq(name, "icon")) { const char* t = attr(a, na, "type"); const char* w = attr(a, na, "width"); strcpy_attr(t, w); }
            else if (seq(name, "url")) { const char* t = attr(a, na, "type"); scpy(attr_type, t ? t : "", sizeof(attr_type)); }
            else if (seq(name, "launchable")) { const char* t = attr(a, na, "type"); scpy(attr_type, t ? t : "", sizeof(attr_type)); }
            else if (seq(name, "content_rating")) cur->oars = 1;
        } else if (depth == 4) {
            if (seq(name, "screenshot")) {
                shot_open = cur->nshots < StoreCat::MAX_SHOTS ? cur->nshots : -1;
                if (shot_open >= 0) { cur->nshots++; cur->shot[shot_open].thumb_w = 0; }
            } else if (seq(name, "release")) {
                const char* v = attr(a, na, "version"); const char* ts = attr(a, na, "timestamp"); const char* dt = attr(a, na, "date");
                uint32_t t = ts ? parse_u32(ts) : dt ? parse_date(dt) : 0;
                rel_current = false;
                if (v && (t >= cur->rel_ts)) {
                    rel_current = true; cur->rel_ts = t; scpy(cur->rver, v, sizeof(cur->rver)); cur->relnotes[0] = 0;
                }
            } else if (seq(name, "content_attribute")) { const char* i = attr(a, na, "id"); scpy(y_oars_id, i ? i : "", sizeof(y_oars_id)); }
        } else if (depth == 5) {
            if (seq(name, "image") && shot_open >= 0) {
                const char* t = attr(a, na, "type"); const char* w = attr(a, na, "width");
                scpy(shot_img_type, t ? t : "source", sizeof(shot_img_type)); shot_img_w = w ? (int)parse_u32(w) : 0;
            } else if (seq(name, "description") && rel_current) { in_rel_desc = true; relacc.Init(relnotes_tmp, sizeof(relnotes_tmp)); }
        } else if (depth > 5 && in_rel_desc) {
            if (seq(name, "p")) relacc.Para(); else if (seq(name, "li")) relacc.Item();
        }
        if (in_desc && depth >= 4) { if (seq(name, "p")) acc.Para(); else if (seq(name, "li")) acc.Item(); else if (seq(name, "ul") || seq(name, "ol")) acc.Line(); }
        if (in_rel_desc && depth == 6) { if (seq(name, "p")) relacc.Para(); else if (seq(name, "li")) relacc.Item(); }
    }
    void strcpy_attr(const char* t, const char* w) {
        scpy(attr_type, t ? t : "", sizeof(attr_type)); attr_w = w ? (int)parse_u32(w) : 0;
    }
    void xt(const char* t, int n, int depth) {
        if (skip_depth || !cur->active || cur->skip) return;
        if (in_desc && depth >= 3) { acc.Text(t, (uint32_t)n); return; }
        if (in_rel_desc && depth >= 5) { relacc.Text(t, (uint32_t)n); return; }
        for (int i = 0; i < n && leaflen + 1 < sizeof(leaf); i++) leaf[leaflen++] = t[i];
    }
    void leaf_trim(char* out, uint32_t max) {
        uint32_t s = 0, e = leaflen;
        while (s < e && (leaf[s] == ' ' || leaf[s] == '\n' || leaf[s] == '\t' || leaf[s] == '\r')) s++;
        while (e > s && (leaf[e - 1] == ' ' || leaf[e - 1] == '\n' || leaf[e - 1] == '\t' || leaf[e - 1] == '\r')) e--;
        uint32_t n = e - s; if (n >= max) n = max - 1;
        for (uint32_t i = 0; i < n; i++) out[i] = leaf[s + i];
        out[n] = 0;
    }
    void xe(const char* name, int depth) {
        if (skip_depth) { if (depth == skip_depth) skip_depth = 0; return; }
        if (depth == 2 && seq(name, "component")) { commit(); return; }
        if (!cur->active || cur->skip) return;
        char v[260];
        if (depth == 3) {
            if (seq(name, "description")) { in_desc = false; acc.Finish(); return; }
            leaf_trim(v, sizeof(v));
            if (seq(name, "id")) scpy(cur->id, v, sizeof(cur->id));
            else if (seq(name, "name")) scpy(cur->name, v, sizeof(cur->name));
            else if (seq(name, "summary")) scpy(cur->summary, v, sizeof(cur->summary));
            else if (seq(name, "project_license")) scpy(cur->licence, v, sizeof(cur->licence));
            else if (seq(name, "developer_name")) scpy(cur->developer, v, sizeof(cur->developer));
            else if (seq(name, "pkgname")) { if (!cur->pkg[0]) scpy(cur->pkg, v, sizeof(cur->pkg)); }
            else if (seq(name, "launchable")) { if (seq(attr_type, "desktop-id") && !cur->desktop[0]) scpy(cur->desktop, v, sizeof(cur->desktop)); }
            else if (seq(name, "url")) { if (seq(attr_type, "homepage")) scpy(cur->homepage, v, sizeof(cur->homepage)); }
            else if (seq(name, "icon")) {
                if (seq(attr_type, "cached")) { if (!cur->icon_cached[0] || attr_w == 64) scpy(cur->icon_cached, v, sizeof(cur->icon_cached)); }
                else if (seq(attr_type, "remote")) {
                    if (attr_w <= 128 && attr_w >= cur->icon_remote_w) { cur->icon_remote_w = attr_w; scpy(cur->icon_remote, v, sizeof(cur->icon_remote)); }
                }
            }
            return;
        }
        if (depth == 4 && !in_desc) {
            leaf_trim(v, sizeof(v));
            if (seq(name, "category")) addword(cur->cats, sizeof(cur->cats), v);
            else if (seq(name, "keyword")) addword(cur->keywords, sizeof(cur->keywords), v);
            else if (seq(name, "name") && seq(path[3], "developer")) scpy(cur->developer, v, sizeof(cur->developer));
            else if (seq(name, "content_attribute")) oars_note(y_oars_id, v);
            else if (seq(name, "screenshot")) { finish_shot_choice(shot_open); shot_open = -1; }
            return;
        }
        if (depth == 5) {
            if (seq(name, "description") && in_rel_desc) {
                in_rel_desc = false; relacc.Finish(); scpy(cur->relnotes, relnotes_tmp, sizeof(cur->relnotes)); return;
            }
            if (shot_open >= 0 && seq(name, "image")) {
                leaf_trim(v, sizeof(v));
                Shot& s = cur->shot[shot_open];
                if (seq(shot_img_type, "source")) scpy(s.src, v, sizeof(s.src));
                else if (seq(shot_img_type, "thumbnail")) {
                    // largest thumbnail not wider than 900 wins (small download, still sharp in the window)
                    if (shot_img_w <= 900 && shot_img_w >= s.thumb_w) { s.thumb_w = shot_img_w; scpy(s.url, v, sizeof(s.url)); }
                }
            } else if (shot_open >= 0 && seq(name, "caption")) {
                leaf_trim(v, sizeof(v)); scpy(cur->shot[shot_open].cap, v, sizeof(cur->shot[shot_open].cap));
            }
        }
    }

    // YAML (Debian DEP-11)
    static bool y_want(void*, const char* const* k, int d) {
        if (d < 1) return false;
        const char* t = k[0];
        if (seq(t, "Type") || seq(t, "ID") || seq(t, "Package") || seq(t, "ProjectLicense") || seq(t, "MediaBaseUrl")) return d == 1;
        if (seq(t, "Name") || seq(t, "Summary") || seq(t, "Description") || seq(t, "DeveloperName")) return d == 2 && seq(k[1], "C");
        if (seq(t, "Developer")) return d >= 2 && seq(k[1], "name") && (d == 2 || seq(k[2], "C"));
        if (seq(t, "Url")) return d == 2 && seq(k[1], "homepage");
        if (seq(t, "Categories")) return d == 2;
        if (seq(t, "Keywords")) return d == 3 && seq(k[1], "C");
        if (seq(t, "Launchable")) return d == 3 && seq(k[1], "desktop-id");
        if (seq(t, "Icon")) return d >= 4 && (seq(k[1], "cached") || seq(k[1], "remote"));
        if (seq(t, "Screenshots")) {
            if (d < 3) return false;
            if (seq(k[2], "source-image")) return d == 4;
            if (seq(k[2], "thumbnails")) return d == 5;
            if (seq(k[2], "caption")) return d == 4 && seq(k[3], "C");
            return false;
        }
        if (seq(t, "Releases")) {
            if (d < 3) return false;
            if (seq(k[2], "version") || seq(k[2], "unix-timestamp")) return d == 3;
            if (seq(k[2], "description")) return d == 4 && seq(k[3], "C");
            return false;
        }
        if (seq(t, "ContentRating")) return d == 3;
        return false;
    }
    static void y_scalar(void* c, const char* const* k, const int* it, int d, const char* v) { ((Builder*)c)->ys(k, it, d, v); }
    static void y_doc(void* c, bool start) { ((Builder*)c)->yd(start); }

    void y_finish_release() {
        if (y_rel_idx < 0 || !y_rel_have) { y_rel_idx = -1; return; }
        if (y_rel_ts >= cur->rel_ts && y_rel_ver[0]) {
            cur->rel_ts = y_rel_ts; scpy(cur->rver, y_rel_ver, sizeof(cur->rver)); scpy(cur->relnotes, y_rel_notes, sizeof(cur->relnotes));
        }
        y_rel_idx = -1; y_rel_have = false;
    }
    void y_finish_shot() {
        if (y_shot_idx < 0) return;
        if (y_shot_idx < StoreCat::MAX_SHOTS) finish_shot_choice(y_shot_idx);
        y_shot_idx = -1;
    }
    void yd(bool start) {
        if (start) { begin_component(); return; }
        y_finish_release(); y_finish_shot();
        if (cur->active && cur->kind >= 0 && !cur->skip) { in_desc = false; acc.Finish(); commit(); }
        else if (cur->active && cur->have_type && cur->skip) { cur->active = false; st_skipped_type++; }
        else cur->active = false;
    }
    void ys(const char* const* k, const int* it, int d, const char* v) {
        const char* t = k[0];
        if (seq(t, "MediaBaseUrl")) { scpy(media, v, sizeof(media)); return; }
        if (!cur->active) return;
        if (seq(t, "Type")) {
            cur->have_type = true;
            if (seq(v, "desktop-application")) cur->kind = StoreCat::KIND_DESKTOP;
            else if (seq(v, "console-application")) cur->kind = StoreCat::KIND_CONSOLE;
            else cur->skip = true;
            return;
        }
        if (cur->skip) return;
        if (seq(t, "ID")) scpy(cur->id, v, sizeof(cur->id));
        else if (seq(t, "Package")) scpy(cur->pkg, v, sizeof(cur->pkg));
        else if (seq(t, "ProjectLicense")) scpy(cur->licence, v, sizeof(cur->licence));
        else if (seq(t, "Name")) scpy(cur->name, v, sizeof(cur->name));
        else if (seq(t, "Summary")) scpy(cur->summary, v, sizeof(cur->summary));
        else if (seq(t, "DeveloperName") || seq(t, "Developer")) scpy(cur->developer, v, sizeof(cur->developer));
        else if (seq(t, "Url")) scpy(cur->homepage, v, sizeof(cur->homepage));
        else if (seq(t, "Categories")) addword(cur->cats, sizeof(cur->cats), v);
        else if (seq(t, "Keywords")) addword(cur->keywords, sizeof(cur->keywords), v);
        else if (seq(t, "Launchable")) { if (!cur->desktop[0]) scpy(cur->desktop, v, sizeof(cur->desktop)); }
        else if (seq(t, "Description")) { acc.Init(cur->desc, sizeof(cur->desc)); acc.Html(v); acc.Finish(); }
        else if (seq(t, "Icon")) {
            const char* leafk = k[d - 1];
            if (seq(k[1], "cached")) {
                if (seq(leafk, "name")) { if (!cur->icon_cached[0]) scpy(cur->icon_cached, v, sizeof(cur->icon_cached)); }
            } else if (seq(k[1], "remote")) {
                if (seq(leafk, "url")) scpy(y_remote_tmp, v, sizeof(y_remote_tmp));
                else if (seq(leafk, "width")) {
                    int w = (int)parse_u32(v);
                    if (y_remote_tmp[0] && w <= 128 && w >= cur->icon_remote_w) { cur->icon_remote_w = w; scpy(cur->icon_remote, y_remote_tmp, sizeof(cur->icon_remote)); }
                    y_remote_tmp[0] = 0;
                }
            }
        } else if (seq(t, "Screenshots")) {
            int si = it[1];
            if (si != y_shot_idx) { y_finish_shot(); y_shot_idx = si; if (si < StoreCat::MAX_SHOTS && si >= cur->nshots) cur->nshots = si + 1; }
            if (si >= StoreCat::MAX_SHOTS) return;
            Shot& s = cur->shot[si];
            if (seq(k[2], "source-image")) scpy(s.src, v, sizeof(s.src));
            else if (seq(k[2], "caption")) scpy(s.cap, v, sizeof(s.cap));
            else if (seq(k[2], "thumbnails")) {
                const char* leafk = k[4];
                if (seq(leafk, "url")) scpy(y_tmp_url, v, sizeof(y_tmp_url));
                else if (seq(leafk, "width")) {
                    int w = (int)parse_u32(v);
                    if (y_tmp_url[0] && w <= 900 && w >= s.thumb_w) { s.thumb_w = w; scpy(s.url, y_tmp_url, sizeof(s.url)); }
                    y_tmp_url[0] = 0;
                }
            }
        } else if (seq(t, "Releases")) {
            int ri = it[1];
            if (ri != y_rel_idx) { y_finish_release(); y_rel_idx = ri; y_rel_have = true; y_rel_ver[0] = 0; y_rel_ts = 0; y_rel_notes[0] = 0; }
            if (seq(k[2], "version")) scpy(y_rel_ver, v, sizeof(y_rel_ver));
            else if (seq(k[2], "unix-timestamp")) y_rel_ts = parse_u32(v);
            else if (seq(k[2], "description")) { TextAcc a; a.Init(y_rel_notes, sizeof(y_rel_notes)); a.Html(v); a.Finish(); }
        } else if (seq(t, "ContentRating")) oars_note(k[2], v);
    }

    // kpkg
    void AddKpkg(const char* name, const char* version, const char* desc, const char* category, const char* licence,
                 uint64_t size, uint64_t unpacked, bool console) {
        if (!name || !*name) return;
        using namespace StoreCat;
        char pk[80]; norm_key(name, pk, sizeof(pk), false);
        uint32_t idx = ht_get(K_PKG0 + SRC_ALPINE, pk);
        if (idx == NONE) idx = ht_get(K_PKG0 + SRC_DEBIAN, pk);
        bool fresh = false;
        if (idx == NONE) {
            if (nrec >= MAX_RECS) return;
            if (nrec == cap_rec) {
                StoreCat::Rec* nr = (StoreCat::Rec*)ST_ALLOC(sizeof(StoreCat::Rec) * cap_rec * 2);
                if (!nr) { failed = true; return; }
                mcopy(nr, recs, sizeof(StoreCat::Rec) * nrec); ST_FREE(recs); recs = nr; cap_rec *= 2;
            }
            idx = nrec++; mzero(&recs[idx], sizeof(Rec)); fresh = true;
        }
        Rec& r = recs[idx];
        char id[100]; uint32_t n = scpy(id, "kurono.", sizeof(id)); scpy(id + n, name, sizeof(id) - n);
        if (fresh) {
            r.str[S_ID] = add(id); r.str[S_NAME] = add(name); r.str[S_SUMMARY] = add(desc);
            r.str[S_LICENCE] = add(licence); r.str[S_VERSION] = add(version); r.str[S_CATS] = add(category);
            r.kind = console ? KIND_CONSOLE : KIND_DESKTOP;
            uint32_t m; uint8_t p; map_cats(category, &m, &p); r.cat_mask = m; r.primary_cat = p;
            ht_put(K_ID, id, idx);
        } else if (!r.str[S_VERSION]) r.str[S_VERSION] = add(version);
        r.str[S_PKG0 + SRC_KPKG] = add(name);
        r.avail |= AV_KPKG;
        r.dl_kb[SRC_KPKG] = (uint32_t)((size + 1023) / 1024); r.inst_kb[SRC_KPKG] = (uint32_t)((unpacked + 1023) / 1024);
        ht_put(K_PKG0 + SRC_KPKG, pk, idx);
    }

    // package sizes: Alpine APKINDEX ("S:" download size, "I:" installed size) and Debian Packages ("Size", "Installed-Size")
    void SetSize(int s, const char* pkg, uint64_t dl, uint64_t inst) {
        char pk[80]; norm_key(pkg, pk, sizeof(pk), false);
        uint32_t idx = ht_get(K_PKG0 + s, pk);
        if (idx == NONE) return;
        recs[idx].dl_kb[s] = (uint32_t)((dl + 1023) / 1024); recs[idx].inst_kb[s] = (uint32_t)((inst + 1023) / 1024);
    }
    bool WantsPkg(int s, const char* pkg) const {
        char pk[80]; norm_key(pkg, pk, sizeof(pk), false);
        return ht_get(K_PKG0 + s, pk) != NONE;
    }

    // icons: the tarball reader asks about each file name; found ones are kept
    bool IconWanted(const char* base) {
        if (!icon_found) { icon_found = (uint8_t*)ST_ALLOC(nrec ? nrec : 1); if (!icon_found) return false; mzero(icon_found, nrec ? nrec : 1); }
        uint32_t pos = NONE; bool any = false;
        uint32_t r = ht_get(K_ICON, base, &pos);
        while (r != NONE) { any = true; if (r < nrec) icon_found[r] = 1; r = ht_get(K_ICON, base, &pos); }
        return any;
    }
    // records whose cached icon was in no tarball lose the file name (their remote url, if any, stays)
    uint32_t DropMissingIcons() {
        uint32_t dropped = 0;
        for (uint32_t i = 0; i < nrec; i++)
            if (recs[i].str[StoreCat::S_ICONFILE] && !(icon_found && icon_found[i])) { recs[i].str[StoreCat::S_ICONFILE] = 0; dropped++; }
        return dropped;
    }

    // popularity
    static const char* const* wellknown(int* n) {
        static const char* const l[] = {
            "firefox", "chromium", "vlc", "gimp", "libreoffice", "thunderbird", "inkscape", "blender", "krita", "obs-studio",
            "audacity", "kdenlive", "mpv", "handbrake", "telegram-desktop", "signal-desktop", "discord", "steam", "lutris", "wine",
            "transmission", "qbittorrent", "keepassxc", "bitwarden", "syncthing", "filezilla", "remmina", "wireshark", "neovim", "vim",
            "emacs", "geany", "gedit", "mousepad", "evince", "okular", "calibre", "darktable", "rawtherapee", "shotwell",
            "kicad", "freecad", "openscad", "scribus", "gnucash", "kdenlive", "shotcut", "openshot", "pitivi", "ardour",
            "lmms", "musescore", "rhythmbox", "lollypop", "spotify", "clementine", "strawberry", "deadbeef", "fooyin", "cheese",
            "gnome-calculator", "gnome-terminal", "konsole", "alacritty", "kitty", "foot", "xterm", "thunar", "pcmanfm", "nautilus",
            "dolphin", "nemo", "ranger", "htop", "btop", "gparted", "baobab", "gnome-disk-utility", "file-roller", "ark",
            "gwenview", "eog", "feh", "viewnior", "ristretto", "flameshot", "peek", "simplescreenrecorder", "vokoscreen", "kazam",
            "pidgin", "hexchat", "element-desktop", "nextcloud-client", "dropbox", "zoom", "teams", "slack", "code", "vscodium",
            "sublime-text", "atom", "kate", "kdevelop", "qtcreator", "codeblocks", "eclipse", "intellij", "android-studio", "godot",
            "supertuxkart", "0ad", "minetest", "luanti", "xonotic", "openttd", "wesnoth", "supertux", "frozen-bubble", "gnome-chess",
            "ppsspp", "dolphin-emu", "pcsx2", "retroarch", "mame", "scummvm", "dosbox", "openra", "warzone2100", "freeciv" };
        *n = (int)(sizeof(l) / sizeof(l[0]));
        return l;
    }
    uint16_t popularity_of(const StoreCat::Rec& r, uint32_t now) const {
        using namespace StoreCat;
        int p = r.kind == KIND_DESKTOP ? 100 : 40;
        int n; const char* const* wk = wellknown(&n);
        const char* name = pool + r.str[S_NAME];
        for (int i = 0; i < n; i++) {
            bool hit = ci_equal(name, wk[i]);
            for (int s = 0; s < SRC_COUNT && !hit; s++) if (r.str[S_PKG0 + s] && seq(pool + r.str[S_PKG0 + s], wk[i])) hit = true;
            if (hit) { int b = 600 - i * 2; p += b < 250 ? 250 : b; break; }
        }
        if (r.avail & AV_KPKG) p += 150;
        if (r.str[S_ICONFILE] || r.str[S_ICONURL]) p += 80;
        p += 30 * (r.nshots > 3 ? 3 : r.nshots);
        if (r.str[S_DESC] && slen(pool + r.str[S_DESC]) > 200) p += 40;
        if (r.release_unix && now) {
            uint32_t age = now > r.release_unix ? now - r.release_unix : 0;
            if (age < 365u * 86400u) p += 50; else if (age < 3u * 365u * 86400u) p += 25;
        }
        if ((r.avail & AV_ALPINE) && (r.avail & AV_DEBIAN)) p += 40;
        if (r.str[S_DEVELOPER]) p += 10;
        return (uint16_t)(p > 1000 ? 1000 : p);
    }

    // finalize: compact the pool, order tables, header. returns a heap block (free with ST_FREE), 0 on failure
    static void sort_idx(uint32_t* a, uint32_t n, int (*cmp)(const Builder*, uint32_t, uint32_t), const Builder* b) {
        uint32_t gap = 1; while (gap < n / 3) gap = gap * 3 + 1;
        for (; gap > 0; gap = (gap - 1) / 3) {
            for (uint32_t i = gap; i < n; i++) {
                uint32_t t = a[i]; uint32_t j = i;
                while (j >= gap && cmp(b, a[j - gap], t) > 0) { a[j] = a[j - gap]; j -= gap; }
                a[j] = t;
            }
            if (gap == 1) break;
        }
    }
    static int cmp_pop(const Builder* b, uint32_t x, uint32_t y) {
        if (b->recs[x].popularity != b->recs[y].popularity) return b->recs[x].popularity > b->recs[y].popularity ? -1 : 1;
        return cmp_name(b, x, y);
    }
    static int cmp_name(const Builder* b, uint32_t x, uint32_t y) {
        const char* p = b->pool + b->recs[x].str[StoreCat::S_NAME]; const char* q = b->pool + b->recs[y].str[StoreCat::S_NAME];
        while (*p && lc(*p) == lc(*q)) { p++; q++; }
        int d = (int)(unsigned char)lc(*p) - (int)(unsigned char)lc(*q);
        if (d) return d;
        return x < y ? -1 : x > y ? 1 : 0;
    }

    uint8_t* Finalize(uint32_t built_unix, uint32_t* out_len) {
        using namespace StoreCat;
        if (failed || nrec == 0) return 0;
        for (uint32_t i = 0; i < nrec; i++) recs[i].popularity = popularity_of(recs[i], built_unix);
        uint32_t* pop = (uint32_t*)ST_ALLOC(4 * nrec); uint32_t* nam = (uint32_t*)ST_ALLOC(4 * nrec);
        if (!pop || !nam) { if (pop) ST_FREE(pop); if (nam) ST_FREE(nam); return 0; }
        for (uint32_t i = 0; i < nrec; i++) pop[i] = nam[i] = i;
        sort_idx(pop, nrec, cmp_pop, this); sort_idx(nam, nrec, cmp_name, this);
        uint64_t pl = 1;
        for (uint32_t i = 0; i < nrec; i++) for (int s = 0; s < S_COUNT; s++) if (recs[i].str[s]) pl += slen(pool + recs[i].str[s]) + 1;
        uint64_t total = sizeof(Hdr) + (uint64_t)nrec * sizeof(Rec) + 8ull * nrec + pl;
        if (total > 0x7FFFFFFFull) { ST_FREE(pop); ST_FREE(nam); return 0; }
        uint8_t* blob = (uint8_t*)ST_ALLOC((size_t)total);
        if (!blob) { ST_FREE(pop); ST_FREE(nam); return 0; }
        mzero(blob, (uint32_t)total);
        Hdr* h = (Hdr*)blob;
        h->magic = MAGIC; h->version = VERSION; h->count = nrec; h->rec_size = sizeof(Rec);
        h->recs_off = sizeof(Hdr); h->pop_off = h->recs_off + nrec * (uint32_t)sizeof(Rec); h->name_off = h->pop_off + 4 * nrec;
        h->pool_off = h->name_off + 4 * nrec; h->pool_size = (uint32_t)pl; h->total_size = (uint32_t)total; h->built_unix = built_unix;
        Rec* orecs = (Rec*)(blob + h->recs_off);
        char* opool = (char*)(blob + h->pool_off);
        uint32_t w = 1; uint32_t srcs = 0;
        for (uint32_t i = 0; i < nrec; i++) {
            orecs[i] = recs[i];
            for (int s = 0; s < S_COUNT; s++) {
                if (!recs[i].str[s]) { orecs[i].str[s] = 0; continue; }
                uint32_t n = slen(pool + recs[i].str[s]) + 1;
                mcopy(opool + w, pool + recs[i].str[s], n);
                orecs[i].str[s] = w; w += n;
            }
            srcs |= recs[i].avail;
        }
        h->sources = srcs;
        uint32_t* op = (uint32_t*)(blob + h->pop_off); uint32_t* on = (uint32_t*)(blob + h->name_off);
        for (uint32_t i = 0; i < nrec; i++) { op[i] = pop[i]; on[i] = nam[i]; }
        ST_FREE(pop); ST_FREE(nam);
        *out_len = (uint32_t)total;
        return blob;
    }
};

}  // namespace StoreP
