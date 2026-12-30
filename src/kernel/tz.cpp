#include "tz.h"

const uint8_t* TzDb::data_ = nullptr;
size_t TzDb::size_ = 0;
const uint8_t* TzDb::pool_ = nullptr;
uint32_t TzDb::pool_len_ = 0;
const uint8_t* TzDb::offs_ = nullptr;
uint32_t TzDb::zone_n_ = 0;

// the table is little endian, so the x86 builds (the kernel and the host test)
// read it directly.
static inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// civil calendar helpers, no libc (Howard Hinnant's algorithms)
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3u : 9u)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
static void civil_from_days(int64_t z, int64_t* y, unsigned* m, unsigned* d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t yy = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp + (mp < 10 ? 3u : (unsigned)-9);
    *y = yy + (*m <= 2);
}
static int64_t floor_div(int64_t a, int64_t b) {
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}

// the unix second the rule names in `year`, `base` being the offset its wall
// time is expressed in (a start rule names standard time, an end rule the
// daylight one).
static int64_t rule_instant(int year, int k, int mm, int ww, int dd, int tod, int32_t base) {
    int64_t day;
    if (k == 0) {                       // Jn: 1..365, Feb 29 never counted
        int64_t d = days_from_civil(year, 1, 1) + (mm - 1);
        const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
        if (leap && mm >= 60) d++;
        day = d * 86400;
    } else if (k == 1) {                // n: 0..365, counting Feb 29
        day = (days_from_civil(year, 1, 1) + mm) * 86400;
    } else {                            // Mm.w.d: the d-th weekday w of month m
        const int64_t first = days_from_civil(year, (unsigned)mm, 1);
        int64_t wd = (first + 4) % 7;   // 1970-01-01 was a Thursday (4)
        if (wd < 0) wd += 7;
        int64_t dom = 1 + (dd - wd + 7) % 7 + 7 * (ww - 1);
        const int64_t next = (mm == 12) ? days_from_civil(year + 1, 1, 1)
                                        : days_from_civil(year, (unsigned)mm + 1, 1);
        const int64_t dim = next - first;
        while (dom > dim) dom -= 7;
        day = (first + dom - 1) * 86400;
    }
    return day + tod - base;
}

static void rule_state(const TzRule& r, int64_t utc_s, TzResult* out) {
    const int64_t days = floor_div(utc_s, 86400);
    int64_t y; unsigned m, d;
    civil_from_days(days, &y, &m, &d);
    const int64_t a = rule_instant((int)y, r.k1, r.m1, r.w1, r.d1, r.t1, r.std_off);
    const int64_t b = rule_instant((int)y, r.k2, r.m2, r.w2, r.d2, r.t2, r.dst_off);
    const bool dst = (a < b) ? (utc_s >= a && utc_s < b)
                             : !(utc_s >= b && utc_s < a);
    if (dst) { out->offset = r.dst_off; out->dst = true;  out->abbr = r.dst_abbr; }
    else     { out->offset = r.std_off; out->dst = false; out->abbr = r.std_abbr; }
}

// header
bool TzDb::Init(const uint8_t* data, size_t size) {
    data_ = nullptr; size_ = 0; pool_ = nullptr; pool_len_ = 0; offs_ = nullptr; zone_n_ = 0;
    if (!data || size < 20) return false;
    if (data[0] != 'K' || data[1] != 'T' || data[2] != 'Z' || data[3] != '1') return false;
    if (rd16(data + 4) != 1) return false;
    const uint32_t zone_n = rd16(data + 6);
    const uint32_t pool_len = rd32(data + 8);
    const uint32_t offs_pos = rd32(data + 12);
    const uint32_t recs_pos = rd32(data + 16);
    if (zone_n == 0 || offs_pos != 20) return false;
    const uint64_t pool_at = (uint64_t)offs_pos + 4ull * zone_n;
    if (pool_at + pool_len > size) return false;
    if (recs_pos < pool_at + pool_len || (size_t)recs_pos > size) return false;
    const uint8_t* offs = data + offs_pos;
    uint32_t prev = recs_pos ? recs_pos - 1 : 0;
    for (uint32_t i = 0; i < zone_n; i++) {
        const uint32_t o = rd32(offs + 4 * i);
        if (o < prev || (size_t)o >= size) return false;
        prev = o;
    }
    data_ = data; size_ = size; zone_n_ = zone_n;
    pool_ = data + pool_at;
    pool_len_ = pool_len;
    offs_ = offs;
    return true;
}

bool TzDb::Ready() { return data_ != nullptr; }
int TzDb::ZoneCount() { return (int)zone_n_; }

const char* TzDb::str(uint32_t off) {
    if (!pool_ || off >= pool_len_) return "";
    const char* s = (const char*)(pool_ + off);
    for (uint32_t i = off; i < pool_len_; i++) if (pool_[i] == 0) return s;
    return "";
}

bool TzDb::read_var(Cursor& c, uint64_t* v) {
    uint64_t r = 0; int shift = 0;
    while (c.p < c.end) {
        const uint8_t b = *c.p++;
        r |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) { *v = r; return true; }
        shift += 7;
        if (shift > 63) return false;
    }
    return false;
}

bool TzDb::read_svar(Cursor& c, int64_t* v) {
    uint64_t u;
    if (!read_var(c, &u)) return false;
    *v = (int64_t)(u >> 1) ^ -(int64_t)(u & 1);
    return true;
}

// read a record's header and rule; the caller walks the lists it wants.
// returns false on any malformation, leaving nothing half-read.
bool TzDb::head(Cursor& c, uint64_t* abbr_off, uint32_t max_types, uint64_t* ntrans,
                uint64_t* ntypes, uint64_t* init, bool* has_rule, TzRule* rule) {
    uint64_t v;
    if (!read_var(c, &v)) return false;          // name
    if (!read_var(c, ntrans)) return false;
    if (!read_var(c, ntypes)) return false;
    if (*ntypes == 0 || *ntypes > max_types || *ntrans > 100000) return false;
    for (uint64_t i = 0; i < *ntypes; i++) {
        if (!read_var(c, &v) || v > 0xFFFFFFFFull) return false;
        abbr_off[i] = v;
    }
    if (!read_var(c, init) || *init >= *ntypes) return false;
    if (c.p >= c.end) return false;
    *has_rule = (*c.p++ == 1);
    if (*has_rule && rule) {
        uint64_t sa, da, txt; int64_t s;
        if (!read_var(c, &txt) || txt > 0xFFFFFFFFull) return false;
        rule->text = str((uint32_t)txt);
        if (!read_svar(c, &s)) return false;
        rule->std_off = (int32_t)s;
        if (!read_var(c, &sa) || sa > 0xFFFFFFFFull) return false;
        if (!read_svar(c, &s)) return false;
        rule->dst_off = (int32_t)s;
        if (!read_var(c, &da) || da > 0xFFFFFFFFull) return false;
        rule->std_abbr = str((uint32_t)sa);
        rule->dst_abbr = str((uint32_t)da);
        int* f[10] = { &rule->k1, &rule->m1, &rule->w1, &rule->d1, &rule->t1,
                       &rule->k2, &rule->m2, &rule->w2, &rule->d2, &rule->t2 };
        for (int i = 0; i < 10; i++) { if (!read_svar(c, &s)) return false; *f[i] = (int)s; }
    }
    return true;
}

bool TzDb::evaluate(const uint8_t* rec, int64_t want_utc, bool want,
                     TzResult* out, int64_t* last_trans, TzRule* rule_out) {
    Cursor c = { rec, data_ + size_ };
    uint64_t abbr_off[256], ntrans, ntypes, init;
    TzRule r{};
    bool has_rule = false;
    if (!head(c, abbr_off, 256, &ntrans, &ntypes, &init, &has_rule, &r)) return false;
    if (rule_out) *rule_out = r;
    int64_t acc = 0;
    uint64_t ti = init;
    int64_t last = 0;
    for (uint64_t i = 0; i < ntrans; i++) {
        int64_t d;
        if (!read_svar(c, &d)) return false;
        acc += d;
        if (c.p >= c.end) return false;
        const uint8_t nt = *c.p++;
        if (nt >= ntypes) return false;
        last = acc;
        if (want && acc <= want_utc) ti = nt;
    }
    int64_t utoff = 0;
    bool isdst = false;
    for (uint64_t i = 0; i < ntypes; i++) {
        int64_t u;
        if (!read_svar(c, &u)) return false;
        if (c.p >= c.end) return false;
        const uint8_t d = *c.p++;
        if (i == ti) { utoff = u; isdst = d != 0; }
    }
    if (last_trans) *last_trans = last;
    if (out) {
        out->offset = (int32_t)utoff;
        out->dst = isdst;
        out->abbr = str(abbr_off[ti]);
        // past the last listed transition the zone follows its POSIX rule: this
        // is how glibc keeps a zone whose TZif stops in 2037 right in 2100.
        if (want && has_rule && ntrans > 0 && want_utc >= last)
            rule_state(r, want_utc, out);
    }
    return true;
}

bool TzDb::LocalFromUtc(int zone, int64_t utc_s, TzResult* out) {
    if (!data_ || zone < 0 || zone >= (int)zone_n_ || !out) return false;
    const uint8_t* rec = data_ + rd32(offs_ + 4 * (uint32_t)zone);
    return evaluate(rec, utc_s, true, out, nullptr, nullptr);
}

bool TzDb::IsDst(int zone, int64_t utc_s) {
    TzResult r;
    return LocalFromUtc(zone, utc_s, &r) && r.dst;
}

// every offset a zone can use is a candidate: the local wall time is the first
// candidate that maps back onto itself (glibc's rule in an autumn overlap).
// in a spring-forward gap none does; then the instant the clock jumped to is
// reported and false returned.
bool TzDb::UtcFromLocal(int zone, int64_t local_s, int64_t* out_utc) {
    if (!data_ || zone < 0 || zone >= (int)zone_n_ || !out_utc) return false;
    const uint8_t* rec = data_ + rd32(offs_ + 4 * (uint32_t)zone);
    int32_t cand[256];
    int nc = 0;
    {
        Cursor c = { rec, data_ + size_ };
        uint64_t abbr_off[256], ntrans, ntypes, init;
        TzRule r{};
        bool has_rule = false;
        if (!head(c, abbr_off, 256, &ntrans, &ntypes, &init, &has_rule, &r)) return false;
        for (uint64_t i = 0; i < ntrans; i++) {
            int64_t d;
            if (!read_svar(c, &d)) return false;
            if (c.p >= c.end) return false;
            c.p++;
        }
        for (uint64_t i = 0; i < ntypes; i++) {
            int64_t u;
            if (!read_svar(c, &u)) return false;
            if (c.p >= c.end) return false;
            c.p++;
            bool dup = false;
            for (int k = 0; k < nc; k++) if (cand[k] == (int32_t)u) dup = true;
            if (!dup && nc < 255) cand[nc++] = (int32_t)u;
        }
        if (has_rule) {
            const int32_t extra[2] = { r.std_off, r.dst_off };
            for (int32_t u : extra) {
                bool dup = false;
                for (int k = 0; k < nc; k++) if (cand[k] == u) dup = true;
                if (!dup && nc < 255) cand[nc++] = u;
            }
        }
    }
    int64_t best = 0;
    bool have = false;
    for (int i = 0; i < nc; i++) {
        const int64_t t = local_s - cand[i];
        TzResult r;
        if (!evaluate(rec, t, true, &r, nullptr, nullptr)) continue;
        if (r.offset == cand[i] && (!have || t < best)) { best = t; have = true; }
    }
    if (have) { *out_utc = best; return true; }
    // a gap: the wall time never happened. find the transition that jumped over
    // it by scanning the hours around, then bisecting on the offset change.
    int64_t a = local_s - 26 * 3600;
    TzResult ra;
    if (!evaluate(rec, a, true, &ra, nullptr, nullptr)) return false;
    for (int64_t t = a + 1800; t <= local_s + 26 * 3600; t += 1800) {
        TzResult rb;
        if (!evaluate(rec, t, true, &rb, nullptr, nullptr)) return false;
        if (rb.offset != ra.offset) {
            int64_t lo = a, hi = t;
            while (hi - lo > 1) {
                const int64_t mid = lo + (hi - lo) / 2;
                TzResult rm;
                if (!evaluate(rec, mid, true, &rm, nullptr, nullptr)) return false;
                if (rm.offset == ra.offset) lo = mid; else hi = mid;
            }
            *out_utc = hi;
            return false;
        }
        a = t; ra = rb;
    }
    return false;
}

bool TzDb::HasRule(int zone) {
    if (!data_ || zone < 0 || zone >= (int)zone_n_) return false;
    const uint8_t* rec = data_ + rd32(offs_ + 4 * (uint32_t)zone);
    Cursor c = { rec, data_ + size_ };
    uint64_t abbr_off[256], ntrans, ntypes, init;
    bool has_rule = false;
    if (!head(c, abbr_off, 256, &ntrans, &ntypes, &init, &has_rule, nullptr)) return false;
    return has_rule;
}

int TzDb::FindZone(const char* name) {
    if (!data_ || !name) return -1;
    const char* b = name;
    while (*b) b++;
    const size_t n = (size_t)(b - name);
    for (uint32_t i = 0; i < zone_n_; i++) {
        const char* a = ZoneName((int)i);
        if (!a) continue;
        size_t k = 0;
        while (k < n && a[k] == name[k]) k++;
        if (k == n && a[k] == 0) return (int)i;
    }
    return -1;
}

const char* TzDb::ZoneName(int i) {
    if (!data_ || i < 0 || i >= (int)zone_n_) return nullptr;
    const uint8_t* rec = data_ + rd32(offs_ + 4 * (uint32_t)i);
    Cursor c = { rec, data_ + size_ };
    uint64_t off;
    if (!read_var(c, &off) || off > 0xFFFFFFFFull) return nullptr;
    return str((uint32_t)off);
}

const char* TzDb::RuleText(int zone) {
    if (!data_ || zone < 0 || zone >= (int)zone_n_) return "";
    const uint8_t* rec = data_ + rd32(offs_ + 4 * (uint32_t)zone);
    Cursor c = { rec, data_ + size_ };
    uint64_t abbr_off[256], ntrans, ntypes, init;
    TzRule r{};
    bool has_rule = false;
    if (!head(c, abbr_off, 256, &ntrans, &ntypes, &init, &has_rule, &r)) return "";
    return (has_rule && r.text) ? r.text : "";
}

// this writes a version 2 TZif file with a 32-bit block for old readers and the
// real transitions in the 64-bit block. there are no leap seconds, and zones are plain wall time.
static void wr_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
// "<ABBR>offset" as a POSIX TZ field, for a rule-less zone: the abbreviation in
// <>, then hours west of UTC (the sign POSIX wants, so UTC+05:45 -> -5:45).
// "<+0545>-5:45" is what musl and glibc both read as the fixed offset. the
// abbreviation may carry "+0545" already (a zone's own name), so it is used as
// is. returns the length, without a terminator; `cap` bounds it.
static int posix_field(char* out, const char* abbr, int32_t offset_east, int cap) {
    if (!out || cap < 8) return 0;
    int p = 0;
    out[p++] = '<';
    for (int k = 0; abbr && abbr[k] && p < cap - 6; k++) out[p++] = abbr[k];
    out[p++] = '>';
    const int32_t west = -offset_east;
    const int32_t a = west < 0 ? -west : west;
    if (west < 0) out[p++] = '-';
    const int hh = a / 3600, mm = (a % 3600) / 60, ss = a % 60;
    if (hh >= 10) out[p++] = (char)('0' + hh / 10);
    out[p++] = (char)('0' + hh % 10);
    if (mm || ss) {
        out[p++] = ':';
        out[p++] = (char)('0' + mm / 10);
        out[p++] = (char)('0' + mm % 10);
        if (ss) {
            out[p++] = ':';
            out[p++] = (char)('0' + ss / 10);
            out[p++] = (char)('0' + ss % 10);
        }
    }
    return p;
}
// "+0545" (or "UTC" at zero): the abbreviation a fixed-offset zone carries.
static int fixed_abbr(char* out, int32_t offset) {
    int p = 0;
    if (offset == 0) { out[p++] = 'U'; out[p++] = 'T'; out[p++] = 'C'; return p; }
    const int32_t a = offset < 0 ? -offset : offset;
    out[p++] = offset < 0 ? '-' : '+';
    out[p++] = (char)('0' + (a / 3600) / 10);
    out[p++] = (char)('0' + (a / 3600) % 10);
    if ((a % 3600) / 60) {
        out[p++] = (char)('0' + ((a % 3600) / 60) / 10);
        out[p++] = (char)('0' + ((a % 3600) / 60) % 10);
    }
    return p;
}

int TzDb::FixedRule(char* out, int32_t offset_east, int cap) {
    char abbr[12];
    const int al = fixed_abbr(abbr, offset_east);
    abbr[al] = 0;
    return posix_field(out, abbr, offset_east, cap);
}
static void wr_be64(uint8_t* p, uint64_t v) {
    for (int i = 7; i >= 0; i--) { p[i] = (uint8_t)v; v >>= 8; }
}
// the 44 byte header; returns the byte after it.
static uint8_t* wr_tzif_header(uint8_t* b, uint8_t ver, uint32_t isutcnt, uint32_t isstdcnt,
                               uint32_t leapcnt, uint32_t timecnt, uint32_t typecnt, uint32_t charcnt) {
    b[0] = 'T'; b[1] = 'Z'; b[2] = 'i'; b[3] = 'f'; b[4] = ver;
    for (int i = 5; i < 20; i++) b[i] = 0;      // reserved
    wr_be32(b + 20, isutcnt);
    wr_be32(b + 24, isstdcnt);
    wr_be32(b + 28, leapcnt);
    wr_be32(b + 32, timecnt);
    wr_be32(b + 36, typecnt);
    wr_be32(b + 40, charcnt);
    return b + 44;
}

size_t TzDb::WriteTzif(int zone, uint8_t* buf, size_t cap) {
    if (!data_ || zone < 0 || zone >= (int)zone_n_ || !buf) return 0;
    const uint8_t* rec = data_ + rd32(offs_ + 4 * (uint32_t)zone);
    Cursor c = { rec, data_ + size_ };
    uint64_t abbr_off[256], ntrans, ntypes, init;
    TzRule r{};
    bool has_rule = false;
    if (!head(c, abbr_off, 256, &ntrans, &ntypes, &init, &has_rule, &r)) return 0;
    if (ntrans >= 100000 || ntypes > 256) return 0;
    // transition list: the window start first, so libc picks `init` there and
    // every edge after it comes straight from the table.
    // the caller's 64 KB file holds about 7000 edges, real zones have a few hundred.
    const uint32_t MAX_EDGES = 8192;
    static int64_t times[MAX_EDGES];
    static uint8_t tidx[MAX_EDGES];
    uint32_t n = 0;
    times[n] = 0; tidx[n] = (uint8_t)init; n++;
    int64_t acc = 0;
    for (uint64_t i = 0; i < ntrans; i++) {
        int64_t d;
        if (!read_svar(c, &d)) return 0;
        acc += d;
        if (c.p >= c.end) return 0;
        const uint8_t nt = *c.p++;
        if (nt >= ntypes) return 0;
        if (acc <= 0) continue;      // already covered by the window-start entry
        while (n > 1 && times[n - 1] == acc) n--;
        if (n >= MAX_EDGES) return 0;
        times[n] = acc; tidx[n] = nt; n++;
    }
    int32_t utoff[256]; uint8_t isdst[256];
    for (uint64_t i = 0; i < ntypes; i++) {
        int64_t u;
        if (!read_svar(c, &u)) return 0;
        if (c.p >= c.end) return 0;
        utoff[i] = (int32_t)u; isdst[i] = *c.p++;
    }
    uint8_t ab[1024]; uint32_t ab_len = 0; uint32_t ab_pos[256];
    for (uint64_t i = 0; i < ntypes; i++) {
        const char* s = str((uint32_t)abbr_off[i]);
        ab_pos[i] = ab_len;
        int k = 0;
        for (; s[k] && ab_len < sizeof(ab) - 1; k++) ab[ab_len++] = (uint8_t)s[k];
        ab[ab_len++] = 0;
    }
    char footbuf[80];
    const char* foot = (has_rule && r.text) ? r.text : "";
    if (!foot[0]) {
        // musl parses the footer as the rule for times past the last transition;
        // an empty one leaves it at UTC (glibc is lenient, musl is not). a zone
        // with no rule is a fixed offset after its last transition, so write
        // that offset as a POSIX string: "<+0545>-5:45".
        const uint8_t lt = n ? tidx[n - 1] : (uint8_t)init;
        int p = posix_field(footbuf, str((uint32_t)abbr_off[lt]), utoff[lt], (int)sizeof(footbuf) - 1);
        footbuf[p] = 0;
        foot = footbuf;
    }
    uint32_t foot_len = 0;
    while (foot[foot_len] && foot_len < 128) foot_len++;
    // the v1 block: no transitions, one type (the window start).
    const char* ia = str((uint32_t)abbr_off[init]);
    uint32_t ia_len = 0;
    while (ia[ia_len]) ia_len++;
    const uint32_t v1_chars = ia_len + 1;
    const size_t v1_len = 6 + v1_chars;              // one ttinfo + its chars
    const size_t v2_len = (size_t)n * 9 + (size_t)ntypes * 6 + ab_len;
    const size_t need = 44 + v1_len + 44 + v2_len + 2 + foot_len;
    if (need > cap) return 0;
    uint8_t* p = wr_tzif_header(buf, '2', 0, 0, 0, 0, 1, v1_chars);
    wr_be32(p, (uint32_t)utoff[init]); p += 4;
    *p++ = isdst[init];
    *p++ = 0;
    for (uint32_t i = 0; i < ia_len; i++) *p++ = (uint8_t)ia[i];
    *p++ = 0;
    // the second header and the 64-bit block.
    p = wr_tzif_header(p, '2', 0, 0, 0, n, (uint32_t)ntypes, ab_len);
    for (uint32_t i = 0; i < n; i++) { wr_be64(p, (uint64_t)times[i]); p += 8; }
    for (uint32_t i = 0; i < n; i++) *p++ = tidx[i];
    for (uint32_t i = 0; i < (uint32_t)ntypes; i++) {
        wr_be32(p, (uint32_t)utoff[i]); p += 4;
        *p++ = isdst[i];
        *p++ = (uint8_t)ab_pos[i];
    }
    for (uint32_t i = 0; i < ab_len; i++) *p++ = ab[i];
    *p++ = '\n';
    for (uint32_t i = 0; i < foot_len; i++) *p++ = (uint8_t)foot[i];
    *p++ = '\n';
    return (size_t)(p - buf);
}

size_t TzDb::WriteFixedTzif(int32_t offset, uint8_t* buf, size_t cap) {
    if (!buf) return 0;
    char abbr[12];
    const int al = fixed_abbr(abbr, offset);
    abbr[al] = 0;
    char foot[40];
    int fp = posix_field(foot, abbr, offset, (int)sizeof(foot));
    const uint32_t chars = (uint32_t)al + 1;
    const size_t block = 6 + chars;      // one ttinfo + chars, no times or indices
    const size_t need = 44 + block + 44 + block + 2 + (size_t)fp;
    if (need > cap) return 0;
    uint8_t* p = wr_tzif_header(buf, '2', 0, 0, 0, 0, 1, chars);
    wr_be32(p, (uint32_t)offset); p += 4; *p++ = 0; *p++ = 0;
    for (int i = 0; i < al; i++) *p++ = (uint8_t)abbr[i];
    *p++ = 0;
    p = wr_tzif_header(p, '2', 0, 0, 0, 0, 1, chars);
    wr_be32(p, (uint32_t)offset); p += 4; *p++ = 0; *p++ = 0;
    for (int i = 0; i < al; i++) *p++ = (uint8_t)abbr[i];
    *p++ = 0;
    *p++ = '\n';
    for (int i = 0; i < fp; i++) *p++ = (uint8_t)foot[i];
    *p++ = '\n';
    return (size_t)(p - buf);
}

// case-insensitive substring search over the zone names. "" matches every
// zone, which is how the picker lists from the top.
static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

int TzDb::FindZoneLike(const char* text, int from) {
    if (!data_ || from < 0) return -1;
    if (!text) text = "";
    for (int i = from; i < (int)zone_n_; i++) {
        const char* nm = ZoneName(i);
        if (!nm) continue;
        const char* a = nm;
        while (*a) {
            const char* s = a; const char* p = text;
            while (*p && *s && lower((unsigned char)*s) == lower((unsigned char)*p)) { s++; p++; }
            if (!*p) return i;
            a++;
        }
        if (!text[0]) return i;
    }
    return -1;
}
