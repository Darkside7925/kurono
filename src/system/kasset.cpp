#include "kasset.h"
#include "kos.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../kernel/pmm.h"
#include "../fs/kvfs.h"
#include "../fs/mount_table.h"   // a mounted path cannot be a kvfs lazy node
#include "../drivers/disklog.h"

// see kasset.h. a small fixed table of named assets; each is looked up on the
// KURONO partition at most once and loaded at most once. state transitions use
// atomics so two kernel processes asking at the same time can't both load it:
// the loser just sees "not ready" and gets nullptr for that call.

namespace {
    enum : int { ST_UNKNOWN = 0, ST_MISSING = 1, ST_PRESENT = 2, ST_LOADING = 3, ST_READY = 4 };

    struct Entry {
        char     name[11];
        volatile int state;
        uint64_t size;
        uint8_t* data;
    };

    // 87 names are asked for at the moment, and a laptop with devices looks up most
    // of them, so the table needs room for them. kurono.kasset.fill=N takes N slots
    // on first use, for testing.
    const int MAX_ASSETS = 512;
    Entry g_assets[MAX_ASSETS];
    volatile int g_count = 0;

    bool same83(const char* a, const char* b) {
        for (int i = 0; i < 11; i++) if (a[i] != b[i]) return false;
        return true;
    }

    bool embedded(const uint8_t* s, const uint8_t* e) {
        return s != nullptr && e != nullptr && e > s;
    }

    Entry* find_or_add(const char* name83) {
        int n = __atomic_load_n(&g_count, __ATOMIC_ACQUIRE);
        if (n > MAX_ASSETS) n = MAX_ASSETS;
        for (int i = 0; i < n; i++) if (same83(g_assets[i].name, name83)) return &g_assets[i];
        // claim a new slot (a duplicate slot for the same name is harmless: it
        // only costs a second directory lookup)
        static int filled = 0;
        if (!__atomic_exchange_n(&filled, 1, __ATOMIC_ACQ_REL)) {
            const char* c = Kos::Cmdline(); const char* k = "kurono.kasset.fill="; int v = 0;
            for (; c && *c; c++) {
                int i = 0; while (k[i] && c[i] == k[i]) i++;
                if (!k[i]) { for (c += i; *c >= '0' && *c <= '9'; c++) v = v * 10 + (*c - '0'); break; }
            }
            if (v > MAX_ASSETS) v = MAX_ASSETS;
            if (v > 0) {
                __atomic_fetch_add(&g_count, v, __ATOMIC_ACQ_REL);   // empty names, never matched
                SerialLogger::Log("[kasset] test: slots taken "); SerialLogger::LogDec(v); SerialLogger::Log("\r\n");
            }
        }
        int slot = __atomic_fetch_add(&g_count, 1, __ATOMIC_ACQ_REL);
        if (slot >= MAX_ASSETS) {
            __atomic_store_n(&g_count, MAX_ASSETS, __ATOMIC_RELEASE);
            char nm[12]; for (int i = 0; i < 11; i++) nm[i] = name83[i]; nm[11] = 0;
            SerialLogger::Log("[kasset] TABLE FULL, not looked up: "); SerialLogger::Log(nm); SerialLogger::Log("\r\n");
            return nullptr;
        }
        Entry* en = &g_assets[slot];
        for (int i = 0; i < 11; i++) en->name[i] = name83[i];
        en->size = 0; en->data = nullptr;
        {   // at most one line per name, 87 of them: says which names a machine asks for
            char nm[12]; for (int i = 0; i < 11; i++) nm[i] = name83[i]; nm[11] = 0;
            SerialLogger::Log("[kasset] slot "); SerialLogger::LogDec(slot + 1); SerialLogger::Log(" "); SerialLogger::Log(nm); SerialLogger::Log("\r\n");
        }
        __atomic_store_n(&en->state, ST_UNKNOWN, __ATOMIC_RELEASE);
        return en;
    }

    void log_name(const char* tag, const Entry* en) {
        char nm[13]; int k = 0;
        for (int i = 0; i < 8 && en->name[i] != ' '; i++) nm[k++] = en->name[i];
        nm[k++] = '.';
        for (int i = 8; i < 11 && en->name[i] != ' '; i++) nm[k++] = en->name[i];
        nm[k] = 0;
        SerialLogger::Log("[kasset] "); SerialLogger::LogDec((int)(en - g_assets) + 1); SerialLogger::Log(" "); SerialLogger::Log(tag); SerialLogger::Log(" "); SerialLogger::Log(nm);
    }

    // directory lookup only
    void probe(Entry* en) {
        if (__atomic_load_n(&en->state, __ATOMIC_ACQUIRE) != ST_UNKNOWN) return;
        uint64_t sz = 0;
        int rc = DiskLog::StatRootFile(en->name, &sz);
        if (rc == 0 && sz > 0 && sz < (1ull << 31)) {
            en->size = sz;
            int exp = ST_UNKNOWN;
            __atomic_compare_exchange_n(&en->state, &exp, ST_PRESENT, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        } else {
            // not cached as missing for good: the partition may simply not be
            // mounted yet this early in boot, so leave it unknown
            log_name("probe failed", en); SerialLogger::Log(" rc "); SerialLogger::LogDec(rc);
            SerialLogger::Log(" size "); SerialLogger::LogDec((int)sz); SerialLogger::Log("\r\n");
        }
    }
}

namespace KAsset {

bool Has(const char* name83, const uint8_t* s, const uint8_t* e) {
    if (embedded(s, e)) return true;
    Entry* en = find_or_add(name83);
    if (!en) return false;
    probe(en);
    int st = __atomic_load_n(&en->state, __ATOMIC_ACQUIRE);
    return st == ST_PRESENT || st == ST_LOADING || st == ST_READY;
}

const uint8_t* Data(const char* name83, const uint8_t* s, const uint8_t* e) {
    if (embedded(s, e)) return s;
    Entry* en = find_or_add(name83);
    if (!en) return nullptr;
    probe(en);
    if (__atomic_load_n(&en->state, __ATOMIC_ACQUIRE) == ST_UNKNOWN) {   // asked for and not there: never silent
        uint64_t sz = 0; int rc = DiskLog::StatRootFile(en->name, &sz);
        log_name("NOT READABLE", en); SerialLogger::Log(" rc "); SerialLogger::LogDec(rc);
        SerialLogger::Log(" size "); SerialLogger::LogDec((int)sz); SerialLogger::Log("\r\n");
    }
    int exp = ST_PRESENT;
    if (__atomic_compare_exchange_n(&en->state, &exp, ST_LOADING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        uint64_t alloc = (en->size + 4095) & ~4095ull;
        uint8_t* buf = (uint8_t*)PMM::AllocBytes((size_t)alloc);
        int rc = buf ? DiskLog::ReadRootFile(en->name, buf, alloc, nullptr) : -1;
        if (rc == 0) {
            en->data = buf;
            __atomic_store_n(&en->state, ST_READY, __ATOMIC_RELEASE);
            log_name("loaded", en); SerialLogger::Log(" kb "); SerialLogger::LogDec((int)(en->size >> 10)); SerialLogger::Log("\r\n");
        } else {
            if (buf) PMM::FreeBytes(buf, (size_t)alloc);
            __atomic_store_n(&en->state, ST_PRESENT, __ATOMIC_RELEASE);   // allow a retry later
            log_name("load failed", en); SerialLogger::Log(" rc "); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
            return nullptr;
        }
    }
    return __atomic_load_n(&en->state, __ATOMIC_ACQUIRE) == ST_READY ? en->data : nullptr;
}

uint32_t Size(const char* name83, const uint8_t* s, const uint8_t* e) {
    if (embedded(s, e)) return (uint32_t)(e - s);
    Entry* en = find_or_add(name83);
    if (!en) return 0;
    probe(en);
    int st = __atomic_load_n(&en->state, __ATOMIC_ACQUIRE);
    return (st == ST_PRESENT || st == ST_LOADING || st == ST_READY) ? (uint32_t)en->size : 0;
}

void Release(const char* name83) {
    int n = __atomic_load_n(&g_count, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n && i < MAX_ASSETS; i++) {
        Entry* en = &g_assets[i];
        if (!same83(en->name, name83)) continue;
        int exp = ST_READY;
        if (__atomic_compare_exchange_n(&en->state, &exp, ST_LOADING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            uint64_t alloc = (en->size + 4095) & ~4095ull;
            if (en->data) PMM::FreeBytes(en->data, (size_t)alloc);
            en->data = nullptr;
            __atomic_store_n(&en->state, ST_PRESENT, __ATOMIC_RELEASE);
            log_name("released", en); SerialLogger::Log("\r\n");
        }
    }
}

void Forget(const char* name83) {
    int n = __atomic_load_n(&g_count, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n && i < MAX_ASSETS; i++) {
        Entry* en = &g_assets[i];
        if (!same83(en->name, name83)) continue;
        // the same gate as Release: only the caller that takes the entry out of
        // READY / PRESENT frees or resets it; a load in flight keeps it
        int exp = ST_READY;
        if (__atomic_compare_exchange_n(&en->state, &exp, ST_LOADING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            uint64_t alloc = (en->size + 4095) & ~4095ull;
            if (en->data) PMM::FreeBytes(en->data, (size_t)alloc);
        } else {
            exp = ST_PRESENT;
            if (!__atomic_compare_exchange_n(&en->state, &exp, ST_LOADING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        }
        en->data = nullptr;
        en->size = 0;
        __atomic_store_n(&en->state, ST_UNKNOWN, __ATOMIC_RELEASE);
        log_name("forgotten", en); SerialLogger::Log("\r\n");
    }
}

static bool g_lazy = true;   // kurono.kasset.lazy=0 loads the whole pack file at registration.
void SetLazy(bool on) { g_lazy = on; }
bool LazyOn() { return g_lazy; }

bool EnsureVfsFile(const char* path, const char* name83, const uint8_t* s, const uint8_t* e) {
    if (KVFS::Exists(path)) return true;
    char dir[128]; int last = -1;
    for (int i = 0; path[i] && i < 127; i++) { dir[i] = path[i]; if (path[i] == '/') last = i; }
    if (last > 0) { dir[last] = 0; KVFS::Mkdirs(dir); }
    // not linked: the node reads the KURONO root file on demand (exec, read, mmap),
    // so a program nobody runs costs no ram at all.
    if (g_lazy && !embedded(s, e)) {
        uint32_t sz = Size(name83, s, e);
        if (!sz) return false;
        // a mounted path (/apps ...) belongs to the volume: a kvfs lazy node there is
        // invisible (the path API forwards to the volume), so materialize the asset into
        // the volume instead.
        if (MountTable::Any() && MountTable::NeedsSlow(path)) {
            const uint8_t* data = Data(name83, s, e);
            if (!data) return false;
            if (KVFS::WriteFileStatic(path, data, sz) != KVFS_OK) return false;
            Entry* en = find_or_add(name83);
            if (en) { log_name("materialized", en); SerialLogger::Log(" kb "); SerialLogger::LogDec((int)(sz >> 10)); SerialLogger::Log(" "); SerialLogger::Log(path); SerialLogger::Log("\r\n"); }
            return true;
        }
        if (KVFS::WriteRootLazyFile(path, name83, sz) != 0) return false;
        Entry* en = find_or_add(name83);
        if (en) { log_name("lazy", en); SerialLogger::Log(" kb "); SerialLogger::LogDec((int)(sz >> 10)); SerialLogger::Log(" "); SerialLogger::Log(path); SerialLogger::Log("\r\n"); }
        return true;
    }
    const uint8_t* data = Data(name83, s, e);
    uint32_t sz = Size(name83, s, e);
    if (!data || !sz) return false;
    KVFS::WriteFileStatic(path, data, sz);
    return true;
}

bool Deliver(const char* name83, const uint8_t* s, const uint8_t* e) {
    if (!Linked(s, e)) return false;
    uint64_t have = 0;
    if (DiskLog::StatRootFile(name83, &have) == 0) return true;
    uint32_t len = (uint32_t)(e - s);
    int rc = DiskLog::WriteRootFile(name83, s, len);
    SerialLogger::Log("[kasset] deliver ");
    for (int i = 0; i < 11 && name83[i] != ' '; i++) { char c[2] = { name83[i], 0 }; SerialLogger::Log(c); }
    SerialLogger::Log(" rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
    return rc == 0;
}

}  // namespace KAsset

// end of file.
