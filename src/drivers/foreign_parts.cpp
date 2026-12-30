// the other systems' partitions on one disk, never written (see foreign_parts.h)
#include "foreign_parts.h"
#include "serial.h"
#include "../kernel/pmm.h"
#include "../proc/scheduler.h"
#include "../drivers/timer.h"
#include "../system/gpt_repair.h"   // one strict gpt check for every disk user
#include "../ui/notification.h"   // the spare copy notification

namespace {
    volatile bool     g_off = false;
    volatile bool     g_notify_repair = false;
    volatile bool     g_repair_notified = false;
    volatile uint64_t g_refused = 0;
    const uint32_t BUF = 8192;

    inline uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
    inline uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

    void log_who(const char* a, const char* who, const char* b) {
        SerialLogger::Log("[diskguard] ");
        SerialLogger::Log(who ? who : "disk");
        SerialLogger::Log(a);
        if (b) SerialLogger::Log(b);
        SerialLogger::Log("\r\n");
    }

    // a fat32 volume labelled KURONO at this lba: a KURONO partition made by
    // windows (no gpt name). one read.
    bool fat_label_kurono(ForeignParts::ReadFn rd, void* ctx, uint32_t ss, uint64_t lba, uint8_t* b) {
        if (!rd(ctx, lba, 1, b)) return false;
        static const char lab[11] = { 'K','U','R','O','N','O',' ',' ',' ',' ',' ' };
        static const char f32[8] = { 'F','A','T','3','2',' ',' ',' ' };
        (void)ss;
        for (int i = 0; i < 8; i++) if (b[82 + i] != (uint8_t)f32[i]) return false;
        for (int i = 0; i < 11; i++) if (b[71 + i] != (uint8_t)lab[i]) return false;
        return true;
    }

    struct FpGptCtx { ForeignParts::ReadFn rd; void* ctx; };
    bool fp_gpt_read(void* c, uint64_t lba, uint32_t count, void* buf) {
        FpGptCtx* p = (FpGptCtx*)c;
        return p->rd(p->ctx, lba, count, buf);
    }
    void fp_gpt_wait(void*) {
        if (Scheduler::GetCurrentProcess()) Scheduler::SleepMs(1);
        else for (int i = 0; i < 200; i++) __asm__ __volatile__("pause");
    }
    uint64_t fp_gpt_now_ms(void*) { return Timer::GetRealMs64(); }

    // the scan proper; fills lo/end, returns n or -1
    int scan_into(uint64_t* lo, uint64_t* en, ForeignParts::ReadFn rd, void* ctx, uint32_t ss, uint64_t cap,
                  uint64_t klo, uint64_t kend, const char* who, uint8_t* b, const char** what) {
        int n = 0;
        bool full = false;
        auto add = [&](uint64_t a, uint64_t z) {
            if (z <= a) return;
            if (z > cap) z = cap;
            if (a >= z) return;
            if (kend > klo && a < kend && klo < z) return;   // the caller's own partition (KURONO)
            for (int i = 0; i < n; i++) if (lo[i] == a && en[i] == z) return;   // same range from both copies
            if (n >= ForeignParts::MAXP) { full = true; return; }
            lo[n] = a; en[n] = z; n++;
        };
        if (ss < 512 || ss > 4096 || cap < 3) { *what = "bad geometry"; return -1; }
        // gpt header at lba 1
        if (!rd(ctx, 1, 1, b)) { *what = "gpt header read failed"; return -1; }
        static const char sig[8] = { 'E','F','I',' ','P','A','R','T' };
        bool gpt = true;
        for (int i = 0; i < 8; i++) if (b[i] != (uint8_t)sig[i]) { gpt = false; break; }
        if (gpt) {
            GptRepair::Info* gi = (GptRepair::Info*)PMM::AllocBytes(sizeof(GptRepair::Info));
            if (!gi) { *what = "no memory for the gpt check"; return -1; }
            memset(gi, 0, sizeof(*gi));
            FpGptCtx bc = { rd, ctx };
            GptRepair::Dev gd;
            memset(&gd, 0, sizeof(gd));
            gd.ctx = &bc;
            gd.sector_size = ss;
            gd.total_lba = cap;
            gd.read = fp_gpt_read;
            gd.wait = fp_gpt_wait;
            gd.now_ms = fp_gpt_now_ms;
            GptRepair::Inspect(&gd, gi);
            if (g_notify_repair && gi->repairable && !__atomic_exchange_n(&g_repair_notified, true, __ATOMIC_ACQ_REL)) {
                SerialLogger::Log("[gptrepair] ");
                SerialLogger::Log(who ? who : "disk");
                SerialLogger::Log(": the partition table's spare copy is damaged. Recovery > Disks can repair it.\r\n");
                NotificationManager::PostFrom("Kurono", "The partition table's spare copy is damaged.",
                                              "Recovery > Disks can repair it.", NotificationManager::ICON_WARNING, 20000);
            }
            auto eq = [](const char* a, const char* w) { int j = 0; for (; w[j]; j++) if (a[j] != w[j]) return false; return a[j] == 0; };
            auto is_own = [&](const GptRepair::Part& pt) -> bool {
                if (eq(pt.name, "KURONO") || eq(pt.name, "KURONO-LINUX") ||
                    eq(pt.name, "KURONO-DATA") || eq(pt.name, "KRECOVERY")) return true;
                if (pt.first_lba < cap && fat_label_kurono(rd, ctx, ss, pt.first_lba, b)) return true;
                return false;
            };
            bool fail = false;
            const char* why = "gpt";
            uint32_t st = gi->state;
            uint32_t up = gi->used_parts, ua = gi->used_alt;
            bool primary_ok = gi->primary_valid;
            bool backup_ok = gi->backup_valid;
            bool copies_differ_std = st == GptRepair::COPIES_DIFFER && primary_ok && backup_ok &&
                                     gi->backup_lba == cap - 1;
            if (st == GptRepair::HEALTHY || (st == GptRepair::BACKUP_DAMAGED && primary_ok)) {
                if (up > ForeignParts::MAXP) fail = true;
                else {
                    for (uint32_t i = 0; i < gi->parts_n && !fail; i++) {
                        const GptRepair::Part& pt = gi->parts[i];
                        if (is_own(pt)) continue;
                        uint64_t a = pt.first_lba, z = pt.last_lba + 1;
                        if (z <= a) continue;
                        add(a, z);
                        if (full) fail = true;
                    }
                    why = "gpt";
                }
            } else if (st == GptRepair::PRIMARY_DAMAGED && backup_ok) {
                if (up > ForeignParts::MAXP) fail = true;
                else {
                    for (uint32_t i = 0; i < gi->parts_n && !fail; i++) {
                        const GptRepair::Part& pt = gi->parts[i];
                        if (is_own(pt)) continue;
                        uint64_t a = pt.first_lba, z = pt.last_lba + 1;
                        if (z <= a) continue;
                        add(a, z);
                        if (full) fail = true;
                    }
                    why = "gpt (primary copy damaged)";
                }
            } else if (copies_differ_std) {
                if (up > ForeignParts::MAXP || ua > ForeignParts::MAXP) fail = true;
                else {
                    auto has_own = [&](const GptRepair::Part* arr, uint32_t cnt, uint64_t a, uint64_t z) -> bool {
                        for (uint32_t j = 0; j < cnt; j++)
                            if (arr[j].first_lba == a && arr[j].last_lba + 1 == z && is_own(arr[j])) return true;
                        return false;
                    };
                    for (uint32_t i = 0; i < gi->parts_n && !fail; i++) {
                        const GptRepair::Part& pt = gi->parts[i];
                        uint64_t a = pt.first_lba, z = pt.last_lba + 1;
                        if (z <= a) continue;
                        if (is_own(pt) && has_own(gi->parts_alt, gi->parts_alt_n, a, z)) continue;
                        add(a, z);
                        if (full) fail = true;
                    }
                    for (uint32_t i = 0; i < gi->parts_alt_n && !fail; i++) {
                        const GptRepair::Part& pt = gi->parts_alt[i];
                        uint64_t a = pt.first_lba, z = pt.last_lba + 1;
                        if (z <= a) continue;
                        if (is_own(pt) && has_own(gi->parts, gi->parts_n, a, z)) continue;
                        add(a, z);
                        if (full) fail = true;
                    }
                    why = "gpt (copies differ)";
                }
            } else {
                fail = true;
            }
            PMM::FreeBytes(gi, sizeof(GptRepair::Info));
            if (fail || full) {
                *what = full ? "more partitions than the table holds" : "damaged gpt partition table";
                return -1;
            }
            *what = why;
        } else {
            if (!rd(ctx, 0, 1, b)) { *what = "mbr read failed"; return -1; }
            *what = "mbr";
            // no 55 aa: a blank disk, or one Kurono cannot tell from blank
            if (b[510] != 0x55 || b[511] != 0xAA) { *what = "no table"; return 0; }
            // 55 aa but not a valid mbr (a whole-disk filesystem's boot sector), or
            // a protective 0xee entry without the gpt it protects (a damaged primary
            // header): somebody's data we cannot map, so the disk is read-only
            for (int i = 0; i < 4; i++) {
                const uint8_t* pe = b + 446 + i * 16;
                if (pe[0] != 0x00 && pe[0] != 0x80) { *what = "a boot sector that is not a partition table (whole-disk filesystem?)"; return -1; }
                if (pe[4] == 0xEE) { *what = "a protective mbr without a readable gpt"; return -1; }
            }
            uint64_t st[4], cn[4]; uint8_t ty[4];
            for (int i = 0; i < 4; i++) {
                const uint8_t* pe = b + 446 + i * 16;
                ty[i] = pe[4]; st[i] = rd32(pe + 8); cn[i] = rd32(pe + 12);
            }
            for (int i = 0; i < 4; i++) {
                if (ty[i] == 0 || cn[i] == 0) continue;
                // mbr lbas are in the disk's own sectors; an extended container
                // covers its logical partitions; an entry past the end is clamped
                // (add), one from lba 0 (a hybrid iso) covers the mbr too
                if (st[i] < cap && fat_label_kurono(rd, ctx, ss, st[i], b)) continue;
                add(st[i], st[i] + cn[i]);
            }
        }
        if (full) { *what = "more partitions than the table holds"; return -1; }
        return n;
    }
}

namespace ForeignParts {

static volatile int      g_gl_kind = -1, g_gl_id = -1;
static volatile uint64_t g_gl_lo[2], g_gl_end[2];
void SetGptLift(int kind, int id, uint64_t lo1, uint64_t end1, uint64_t lo2, uint64_t end2) {
    __atomic_store_n(&g_gl_end[0], 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_gl_end[1], 0ull, __ATOMIC_RELEASE);
    if (kind < 0 || id < 0 || end1 <= lo1) return;
    g_gl_kind = kind; g_gl_id = id;
    g_gl_lo[0] = lo1; __atomic_store_n(&g_gl_end[0], end1, __ATOMIC_RELEASE);
    if (end2 > lo2) { g_gl_lo[1] = lo2; __atomic_store_n(&g_gl_end[1], end2, __ATOMIC_RELEASE); }
}
bool GptLiftAllows(int kind, int id, uint64_t lba, uint64_t count) {
    uint64_t e = lba + count;
    if (count == 0 || e < lba) return false;
    if (g_gl_kind != kind || g_gl_id != id) return false;
    for (int i = 0; i < 2; i++) {
        uint64_t z = __atomic_load_n(&g_gl_end[i], __ATOMIC_ACQUIRE);
        if (z && lba >= g_gl_lo[i] && e <= z) return true;
    }
    return false;
}

void SetNotifyRepair(bool on) { g_notify_repair = on; }
void SetOff(bool off) { g_off = off; }
bool Off() { return g_off; }
uint64_t Refused() { return g_refused; }
void Reset(Table* t) { if (t) __atomic_store_n(&t->state, (int)ST_NONE, __ATOMIC_RELEASE); }
int Count(const Table* t) {
    if (!t) return 0;
    int s = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (s == ST_FAILED) return -1;
    return s == ST_READY ? t->n : 0;
}

int Scan(Table* t, ReadFn rd, void* ctx, uint32_t ss, uint64_t cap,
         uint64_t keep_lo, uint64_t keep_end, const char* who) {
    if (!t || !rd) return -1;
    int exp = ST_NONE;
    // one scan per table: a ready list never changes under a writer; Reset (a new
    // medium, before it is ready) is the only way back
    if (!__atomic_compare_exchange_n(&t->state, &exp, (int)ST_SCANNING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return exp == ST_READY ? t->n : -1;
    uint8_t* b = (uint8_t*)PMM::AllocBytes(BUF + 4096);
    const char* what = "";
    int n = -1;
    if (b) n = scan_into(t->lo, t->end, rd, ctx, ss, cap, keep_lo, keep_end, who, b, &what);
    else what = "no memory";
    if (b) PMM::FreeBytes(b, BUF + 4096);
    if (n < 0) {
        t->n = 0;
        __atomic_store_n(&t->state, (int)ST_FAILED, __ATOMIC_RELEASE);
        log_who(": partition table not readable, the disk is read-only: ", who, what);
        return -1;
    }
    t->n = n;
    __atomic_store_n(&t->state, (int)ST_READY, __ATOMIC_RELEASE);
    SerialLogger::Log("[diskguard] ");
    SerialLogger::Log(who ? who : "disk");
    SerialLogger::Log(": ");
    SerialLogger::LogDec(n);
    SerialLogger::Log(" ");
    SerialLogger::Log(what);
    SerialLogger::Log(g_off ? " partitions of other systems, NOT protected (kurono.foreignwrite=1)\r\n"
                            : " partitions of other systems, never written\r\n");
    return n;
}

bool Refuse(Table* t, uint64_t lba, uint64_t count,
            ReadFn rd, void* ctx, uint32_t ss, uint64_t cap, const char* who) {
    if (g_off || !t) return false;
    uint64_t e = lba + count;
    bool deny = false;
    if (e < lba) deny = true;
    int s = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (!deny && s == ST_NONE) { Scan(t, rd, ctx, ss, cap, 0, 0, who); s = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE); }
    for (uint32_t spin = 0; !deny && s == ST_SCANNING && spin < 50000000u; spin++) {
        __asm__ __volatile__("pause" ::: "memory");
        s = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    }
    if (!deny) {
        if (s != ST_READY) deny = true;          // failed, or a scan that never ended: fail closed
        else {
            for (int i = 0; i < t->n; i++)
                if (lba < t->end[i] && t->lo[i] < e) { deny = true; break; }
        }
    }
    if (deny) {
        uint64_t k = __atomic_add_fetch(&g_refused, 1, __ATOMIC_RELAXED);
        if (k <= 8) {
            SerialLogger::Log("[diskguard] REFUSED ");
            SerialLogger::Log(who ? who : "disk");
            SerialLogger::Log(s == ST_READY ? " write into another system's partition lba=" : " write (partition table not readable) lba=");
            SerialLogger::LogHex64(lba);
            SerialLogger::Log(" count=");
            SerialLogger::LogDec((int)count);
            SerialLogger::Log("\r\n");
        }
    }
    return deny;
}

}  // namespace ForeignParts
// end of file.
