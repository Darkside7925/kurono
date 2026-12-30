//  kurono os - real time zones: the engine
//
//  a UTC unix time -> local time (offset, abbreviation, is-DST) for a zone from
//  the generated table, and back.  The table is the one
//  tools/tzdata/gen_tzdb.py writes from the pinned IANA tzdb
//  (src/assets/tz/tzdb.bin); this file only reads it and needs nothing from
//  libc, so the kernel and the host test (tools/tzdata/tz_hosttest.cpp) build
//  the very same code and the test proves the table, not a copy of it.
#pragma once
#include <stdint.h>
#include <stddef.h>

// one resolved local-time answer.
struct TzResult {
    int32_t     offset;   // seconds east of UTC
    bool        dst;      // daylight saving time in force
    const char* abbr;     // "MDT", "+0545", ...: points into the table
};

// the footer rule as the generator stores it (see tools/tzdata/gen_tzdb.py)
struct TzRule {
    const char* text;            // the POSIX TZ string, for a TZif footer
    int32_t     std_off, dst_off;
    const char* std_abbr;
    const char* dst_abbr;
    int k1, m1, w1, d1, t1;
    int k2, m2, w2, d2, t2;
};

class TzDb {
public:
    // load the table. false on a bad header, a short buffer or a bad record
    // area; the offsets table is walked once here, so lookups are O(log n).
    static bool Init(const uint8_t* data, size_t size);
    static bool Ready();

    static int ZoneCount();
    static const char* ZoneName(int i);      // nullptr for a bad index
    static int FindZone(const char* name);   // -1 when not in the table
    // a case-insensitive substring search over the names, from index `from`:
    // the next match, or -1. "" matches everything, so a picker can page.
    static int FindZoneLike(const char* text, int from);

    // UTC unix seconds -> local time for zone i. false for a bad index.
    static bool LocalFromUtc(int zone, int64_t utc_s, TzResult* out);
    // local unix seconds (the wall clock read as if it were UTC) -> UTC.
    // false when the wall time is missing (a spring-forward gap): *out_utc
    // then holds the instant the clock jumped to, which is what the caller
    // must use. a repeated wall time (autumn) resolves to its first occurrence.
    static bool UtcFromLocal(int zone, int64_t local_s, int64_t* out_utc);
    static bool IsDst(int zone, int64_t utc_s);
    static bool HasRule(int zone);           // a POSIX rule past the last transition
    static const char* RuleText(int zone);
    // write the zone as a TZif (RFC 8536) file image into buf. returns the
    // bytes written, 0 when the zone or buf cannot hold it. this is the same
    // format /usr/share/zoneinfo holds, so Linux in KLS reads it with libc.
    static size_t WriteTzif(int zone, uint8_t* buf, size_t cap);
    // write a fixed-offset zone ("Manual (UTC offset)") as a TZif v2: one type,
    // no transitions, a "+0545"-style abbreviation and footer. `offset` is
    // seconds east of UTC. bytes written, 0 when buf cannot hold it.
    static size_t WriteFixedTzif(int32_t offset, uint8_t* buf, size_t cap);
    // the POSIX TZ field for a fixed-offset zone, exactly what WriteFixedTzif
    // writes as its footer: seconds east of UTC, the sign POSIX wants
    // (UTC+05:45 -> "<+0545>-5:45"; 0 -> "<UTC>0"). /etc/TZ holds the same
    // string, so a manual offset reads the same through libc and through
    // /etc/TZ. returns the length without a terminator (0 for a small buffer).
    static int FixedRule(char* out, int32_t offset_east, int cap);

private:
    struct Cursor {
        const uint8_t* p;
        const uint8_t* end;
    };
    static bool read_var(Cursor& c, uint64_t* v);
    static bool read_svar(Cursor& c, int64_t* v);
    static bool head(Cursor& c, uint64_t* abbr_off, uint32_t max_types, uint64_t* ntrans,
                     uint64_t* ntypes, uint64_t* init, bool* has_rule, TzRule* rule);
    static bool evaluate(const uint8_t* rec, int64_t want_utc, bool want,
                         TzResult* out, int64_t* last_trans, TzRule* rule);
    static const char* str(uint32_t off);

    static const uint8_t* data_;
    static size_t size_;
    static const uint8_t* pool_;
    static uint32_t pool_len_;
    static const uint8_t* offs_;
    static uint32_t zone_n_;
};
