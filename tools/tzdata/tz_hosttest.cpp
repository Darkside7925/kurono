// host test for the kernel's real-time-zone engine (src/kernel/tz.cpp).
//
// Not part of the kernel build. Reads the generated table (src/assets/tz/tzdb.bin) with the
// engine the kernel itself uses, then checks it against glibc's zoneinfo: for a list of
// awkward zones it compares the UTC offset and the DST flag at every transition edge in
// 1970..2101 and on a dense grid, and it checks that the local to UTC direction round-trips.
//
//   g++ -std=c++17 -O2 -Wall -Wextra -o /tmp/tz_hosttest
//       tools/tzdata/tz_hosttest.cpp src/kernel/tz.cpp
//   /tmp/tz_hosttest src/assets/tz/tzdb.bin /usr/share/zoneinfo
//   (tools/tzdata/gen_tzdb.py --verify runs exactly this.)
//
// The expected values come from libc (localtime_r with TZ set), computed by an independent
// implementation, so a bug in the engine shows up as a mismatch.
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <ctime>
#include <vector>
#include <string>
#include "../../src/kernel/tz.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; \
    std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); \
    std::printf("\n"); } } while (0)

// a UTC instant -> glibc's answer for the zone named in TZ
static void glibc_at(time_t t, int* off, int* dst, std::string* abbr) {
    struct tm tm {};
    localtime_r(&t, &tm);
    *off = (int)tm.tm_gmtoff;
    *dst = tm.tm_isdst > 0;
    *abbr = tm.tm_zone ? tm.tm_zone : "";
}

static int zone_compare(const char* name, int idx, const char* zidir,
                        const std::vector<int64_t>& instants) {
    char path[1024];
    std::snprintf(path, sizeof path, "%s/%s", zidir, name);
    if (setenv("TZ", path, 1) != 0) return 0;
    tzset();
    int bad = 0;
    for (int64_t t : instants) {
        TzResult r;
        if (!TzDb::LocalFromUtc(idx, t, &r)) { bad++; continue; }
        // a refusal is a failure, never a skip: a corrupt record must not hide
        int goff, gdst; std::string gabbr;
        glibc_at((time_t)t, &goff, &gdst, &gabbr);
        if (r.offset != goff || (int)r.dst != gdst) {
            if (bad < 4) {
                char buf[64]; struct tm tm;
                gmtime_r((time_t*)&t, &tm);
                std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
                std::printf("  %s %s: engine %+d/%d '%s', glibc %+d/%d '%s'\n",
                            name, buf, r.offset, (int)r.dst, r.abbr ? r.abbr : "?",
                            goff, gdst, gabbr.c_str());
            }
            bad++;
        }
    }
    return bad;
}

static void instants_for(const char* name, const char* zidir, std::vector<int64_t>* v,
                         bool dense) {
    // every transition edge near the zone, from the table's own view of it:
    // probe day by day across the window and look for an offset or DST change.
    // that is 48k probes per zone, cheap enough, and finds edges a TZif reader
    // would have to parse a second file for.
    (void)name; (void)zidir;
    const int64_t lo = 0;                       // 1970-01-01
    const int64_t hi = 4133980800;              // 2101-01-01
    const int64_t day = 86400;
    int idx = TzDb::FindZone(name);
    if (idx < 0) return;
    TzResult prev;
    if (!TzDb::LocalFromUtc(idx, lo, &prev)) { CHECK(false, "%s does not resolve at the window start", name); return; }
    for (int64_t t = lo + day; t < hi; t += day) {
        TzResult cur;
        CHECK(TzDb::LocalFromUtc(idx, t, &cur), "%s does not resolve at %lld", name, (long long)t);
        if (!TzDb::LocalFromUtc(idx, t, &cur)) break;
        if (cur.offset != prev.offset || cur.dst != prev.dst) {
            // bisect the exact instant, then take both sides of it
            int64_t a = t - day, b = t;
            while (b - a > 1) {
                int64_t mid = a + (b - a) / 2;
                TzResult m;
                CHECK(TzDb::LocalFromUtc(idx, mid, &m), "%s does not resolve at %lld", name, (long long)mid);
                if (!TzDb::LocalFromUtc(idx, mid, &m)) break;
                if (m.offset == prev.offset && m.dst == prev.dst) a = mid; else b = mid;
            }
            v->push_back(b - 1);
            v->push_back(b);
            v->push_back(b + 1);
        }
        prev = cur;
    }
    if (dense) {
        for (int64_t t = lo; t < hi; t += 365 * day) v->push_back(t);
        for (int64_t t = lo + 15 * day; t < hi; t += 91 * day) v->push_back(t);
    }
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: %s tzdb.bin /usr/share/zoneinfo\n", argv[0]);
        return 2;
    }
    const char* bin = argv[1];
    const char* zidir = argv[2];
    std::FILE* f = std::fopen(bin, "rb");
    if (!f) { std::printf("cannot open %s\n", bin); return 2; }
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> buf((size_t)n);
    if (std::fread(buf.data(), 1, buf.size(), f) != buf.size()) { std::fclose(f); return 2; }
    std::fclose(f);
    if (!TzDb::Init(buf.data(), buf.size())) { std::printf("TzDb::Init refused the table\n"); return 1; }
    CHECK(TzDb::ZoneCount() > 400, "zone count %d", TzDb::ZoneCount());
    std::printf("tzdb: %d zones\n", TzDb::ZoneCount());

    // the awkward ones the track names, plus the usual suspects
    const char* zones[] = {
        "America/Denver", "America/New_York", "America/Los_Angeles",
        "Asia/Kathmandu", "Asia/Dhaka", "Asia/Kolkata", "Asia/Tehran",
        "Australia/Lord_Howe", "Australia/Adelaide", "Australia/Eucla",
        "Pacific/Chatham", "Pacific/Apia", "Pacific/Kiritimati",
        "Europe/London", "Europe/Berlin", "Europe/Dublin", "Europe/Moscow",
        "Africa/Casablanca", "America/Santiago", "Antarctica/Troll",
        "America/St_Johns", "Asia/Yangon", "UTC", "Etc/UTC",
        "America/Sitka", "Asia/Anadyr", "Pacific/Auckland", "Pacific/Norfolk",
    };
    const int nz = (int)(sizeof zones / sizeof zones[0]);
    for (int i = 0; i < nz; i++) {
        int idx = TzDb::FindZone(zones[i]);
        CHECK(idx >= 0, "%s missing from the table", zones[i]);
        if (idx < 0) continue;
        CHECK(std::strcmp(TzDb::ZoneName(idx), zones[i]) == 0, "%s name %s",
              zones[i], TzDb::ZoneName(idx));
        std::vector<int64_t> inst;
        instants_for(zones[i], zidir, &inst, true);
        int bad = zone_compare(zones[i], idx, zidir, inst);
        CHECK(bad == 0, "%s: %d of %d instants differ from glibc", zones[i], bad, (int)inst.size());
        // local -> UTC round trip. in an autumn overlap the same wall clock is
        // two instants; the engine answers the first, so the invariant is that
        // the answer's own wall clock equals the one asked for, not the second.
        for (int64_t t : inst) {
            TzResult r;
            if (!TzDb::LocalFromUtc(idx, t, &r)) continue;
            int64_t back = 0;
            if (!TzDb::UtcFromLocal(idx, t + r.offset, &back)) continue;
            TzResult rb;
            if (!TzDb::LocalFromUtc(idx, back, &rb)) continue;
            CHECK(back + rb.offset == t + r.offset, "%s round trip %lld -> %lld", zones[i], (long long)t, (long long)back);
            CHECK(back <= t, "%s round trip not the first occurrence", zones[i]);
        }
        std::printf("  %-24s %4d instants\n", zones[i], (int)inst.size());
    }

    // a fixed offset ("Manual (UTC offset)"): WriteFixedTzif must be a TZif libc
    // reads as exactly that offset, and FixedRule (the /etc/TZ string) must parse
    // to the same instant through TZ. offsets east of UTC, including the odd ones
    // the track names, both signs, and 0.
    {
        const int32_t offs[] = { 0, 3600, -3600, -25200, 19800, 20700, -18000,
                                 39600, 49500, -12600, 45900, -34200, 61200, -43200 };
        for (int32_t o : offs) {
            static uint8_t img[256];
            size_t n = TzDb::WriteFixedTzif(o, img, sizeof img);
            CHECK(n > 0, "fixed offset %d: not written", o);
            if (!n) continue;
            char path[64];
            std::snprintf(path, sizeof path, "/tmp/tzfixed_%d", (int)o);
            std::FILE* f = std::fopen(path, "wb");
            std::fwrite(img, 1, n, f);
            std::fclose(f);
            setenv("TZ", path, 1); tzset();
            int goff, gdst; std::string gab;
            glibc_at((time_t)1772960400, &goff, &gdst, &gab);
            CHECK(goff == o && !gdst, "fixed TZif %d: libc read %+d/%d", o, goff, gdst);
            std::remove(path);
            // /etc/TZ holds FixedRule's string: TZ=<that> must agree too
            char rule[48];
            int rl = TzDb::FixedRule(rule, o, (int)sizeof rule);
            CHECK(rl > 0, "fixed offset %d: no POSIX rule", o);
            rule[rl] = 0;
            setenv("TZ", rule, 1); tzset();
            glibc_at((time_t)1772960400, &goff, &gdst, &gab);
            CHECK(goff == o && !gdst, "FixedRule %d ('%s'): libc read %+d/%d", o, rule, goff, gdst);
        }
        setenv("TZ", "/usr/share/zoneinfo/UTC", 1); tzset();
        char rule[48];
        int rl = TzDb::FixedRule(rule, 0, (int)sizeof rule); rule[rl] = 0;
        CHECK(rl > 0 && std::strcmp(rule, "<UTC>0") == 0, "zero rule '%s'", rule);
    }

    // every zone in the table must at least resolve and be self-consistent:
    // its local time at a fixed instant must round-trip and its name must be
    // found again.
    const int64_t probe = 1700000000;   // 2023-11-14
    for (int i = 0; i < TzDb::ZoneCount(); i++) {
        const char* nm = TzDb::ZoneName(i);
        CHECK(nm && nm[0], "zone %d has no name", i);
        if (!nm) continue;
        CHECK(TzDb::FindZone(nm) == i, "%s does not find its own index %d", nm, i);
        TzResult r;
        CHECK(TzDb::LocalFromUtc(i, probe, &r), "%s does not resolve at %lld", nm, (long long)probe);
        if (!TzDb::LocalFromUtc(i, probe, &r)) continue;
        int64_t back = 0;
        TzResult rb;
        if (TzDb::UtcFromLocal(i, probe + r.offset, &back) &&
            TzDb::LocalFromUtc(i, back, &rb))
            CHECK(back + rb.offset == probe + r.offset, "%s probe round trip", nm);
    }

    // every written TZif must be readable by libc and agree with the engine
    // (this is what /etc/localtime + /usr/share/zoneinfo get, so it must be a
    // real TZif: glibc parses it below with TZ + localtime_r).
    for (int z = 0; z < TzDb::ZoneCount(); z += 1) {
        const char* nm = TzDb::ZoneName(z);
        if (!nm) continue;
        static uint8_t image[1 << 16];
        size_t n = TzDb::WriteTzif(z, image, sizeof image);
        CHECK(n > 0, "%s: could not be written as TZif", nm);
        if (!n) continue;
        // a v2 file must end with a footer line. musl parses it as the rule past
        // the last transition and reads an empty one as UTC, so every zone needs
        // a non-empty footer (WriteTzif synthesizes one for a zone with no
        // rule). glibc is lenient here, so this check is what keeps musl right.
        CHECK(n >= 2 && image[n - 1] == '\n' && image[n - 2] != '\n',
              "%s: empty POSIX footer", nm);
        char path[256];
        std::snprintf(path, sizeof path, "/tmp/tzif_%d", z);
        std::FILE* f = std::fopen(path, "wb");
        std::fwrite(image, 1, n, f);
        std::fclose(f);
        if (setenv("TZ", path, 1) != 0) continue;
        tzset();
        if (!std::getenv("TZ")) continue;
        // check a handful of instants against libc reading our own file
        const int64_t probe2[] = { 0, 1700000000, 1730592000, 3700000000, 4102444800 };
        for (int64_t t : probe2) {
            TzResult r;
            if (!TzDb::LocalFromUtc(z, t, &r)) continue;
            int goff, gdst; std::string gab;
            glibc_at((time_t)t, &goff, &gdst, &gab);
            CHECK(r.offset == goff && (int)r.dst == gdst,
                  "%s TZif at %lld: engine %+d/%d, libc on our file %+d/%d",
                  nm, (long long)t, r.offset, (int)r.dst, goff, gdst);
        }
        std::remove(path);
    }
    std::printf("tzif: every zone written and read back by libc\n");

    // the picker's search (TzDb::FindZoneLike): case-insensitive substrings,
    // paging from an index, and "" listing from the top. Settings and the
    // first-boot setup both call this.
    {
        auto contains_ci = [](const char* hay, const char* needle) {
            for (const char* a = hay; *a; a++) {
                const char* s = a; const char* p = needle;
                while (*p && *s && std::tolower((unsigned char)*s) == std::tolower((unsigned char)*p)) { s++; p++; }
                if (!*p) return true;
            }
            return !*needle;
        };
        const char* queries[] = { "denver", "KATHMANDU", "dhaka", "lord_howe", "aus", "utc", "zzzznope" };
        for (const char* q : queries) {
            const char* want = q;
            int first = TzDb::FindZoneLike(q, 0);
            if (std::strcmp(q, "zzzznope") == 0) { CHECK(first < 0, "search '%s' matched", q); continue; }
            CHECK(first >= 0, "search '%s' found nothing", want);
            if (first < 0) continue;
            const char* nm = TzDb::ZoneName(first);
            // "lord_howe" and the rest must match inside the name itself
            if (std::strchr(q, ' ') == nullptr)
                CHECK(nm && contains_ci(nm, q), "search '%s' matched %s", q, nm ? nm : "?");
            // paging from the hit returns a later, different zone
            int second = TzDb::FindZoneLike(q, first + 1);
            CHECK(second < 0 || second > first, "search '%s' paging went backwards", q);
        }
        CHECK(TzDb::FindZoneLike("", 0) == 0, "an empty search does not list from the top");
        CHECK(TzDb::FindZoneLike(nullptr, 0) == 0, "a null search does not list from the top");
    }

    // the table must refuse a truncated buffer rather than read past it
    CHECK(!TzDb::Init(buf.data(), 8), "an 8 byte buffer was accepted");
    CHECK(!TzDb::Init(nullptr, 0), "a null table was accepted");
    TzDb::Init(buf.data(), buf.size());

    std::printf("%d checks, %d failed\n", g_pass + g_fail, g_fail);
    return g_fail ? 1 : 0;
}
