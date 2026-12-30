#pragma once
// broker tables that grow on demand: the container, grant and alias tables. A table is a fixed list of
// chunk pointers. A chunk is allocated once, zeroed, never moved and never freed, so a pointer into it
// stays valid and a reader on another cpu (or the isr) never sees the table move under it.

#include "types.h"
#include "pmm.h"
#include "../proc/spinlock.h"

namespace KldBroker {

template <typename T, int CHUNK, int MAX_CHUNKS>
struct GrowTab {
    static constexpr int kChunk = CHUNK;
    static constexpr int kMax   = CHUNK * MAX_CHUNKS;

    T*           ch[MAX_CHUNKS];
    volatile int n;          // slots whose chunk exists
    Spinlock     lock;       // serialises grow() and claim-a-free-slot

    int count() const { return __atomic_load_n(&n, __ATOMIC_ACQUIRE); }
    int capacity() const { return kMax; }

    T& operator[](int i) { return ch[i / CHUNK][i % CHUNK]; }

    // allocate and publish one more chunk. false = at the ceiling or out of
    // memory. the caller holds `lock`.
    bool grow_locked() {
        int cur = n;
        if (cur >= kMax) return false;
        size_t bytes = ((sizeof(T) * CHUNK) + 4095u) & ~(size_t)4095u;
        void* mem = PMM::AllocBytes(bytes);
        if (!mem) return false;
        uint8_t* b = (uint8_t*)mem;
        for (size_t i = 0; i < bytes; i++) b[i] = 0;   // all-zero == every slot unused
        ch[cur / CHUNK] = (T*)mem;
        __atomic_store_n(&n, cur + CHUNK, __ATOMIC_RELEASE);
        return true;
    }
};

}  // namespace KldBroker
