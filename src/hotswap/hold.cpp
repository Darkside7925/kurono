#include "hold.h"
#include "hotswap.h"
#include "../kernel/pmm.h"
#include "../proc/spinlock.h"
#include "../drivers/nvme.h"
#include "../drivers/serial.h"

namespace HotHold {
namespace {
struct Ent { uint64_t lba; uint32_t count, bytes; uint8_t* data; Ent* next; };   // count 0: a flush
struct Cell { uint64_t key; uint8_t* data; };                                     // key = lba + 1
constexpr uint32_t ARENA = 1u << 20, PIECE = 512u << 10;

volatile bool g_on = false;
Spinlock g_lock;
Ent *g_head = nullptr, *g_tail = nullptr;
uint8_t* g_arena = nullptr; uint32_t g_left = 0;
Cell* g_cell = nullptr; uint64_t g_cells = 0;
uint64_t g_cap = 0, g_used = 0;
uint32_t g_n = 0;
struct Arena { uint8_t* p; Arena* next; };
Arena* g_all = nullptr;
volatile uint32_t g_busy = 0;                              // writers that copy right now
bool g_dead = false;                                     // no memory for it at all

uint8_t* take(uint32_t n) {                              // lock held
    n = (n + 63) & ~63u;
    if (n > g_left) {
        g_arena = (uint8_t*)PMM::AllocBytes(ARENA);
        if (!g_arena) { g_left = 0; return nullptr; }
        Arena* a = (Arena*)g_arena;
        a->p = g_arena; a->next = g_all; g_all = a;
        g_left = ARENA - 64;
    }
    uint8_t* p = g_arena + (ARENA - g_left);
    g_left -= n;
    return p;
}
bool ready(uint32_t lbasz) {                             // lock held
    if (g_cell) return true;
    if (g_dead) return false;
    uint64_t room = PMM::GetFreeMemory() / 6;
    g_cap = room > (256ull << 20) ? 256ull << 20 : room;
    uint64_t want = 2 * g_cap / lbasz;
    for (g_cells = 1024; g_cells < want; g_cells <<= 1) {}
    g_cell = (Cell*)PMM::AllocBytes(g_cells * sizeof(Cell));
    if (!g_cell) { g_dead = true; return false; }
    for (uint64_t i = 0; i < g_cells; i++) g_cell[i].key = 0;
    return true;
}
Cell* find(uint64_t lba, bool make) {                    // lock held. never full: twice the cells for what fits
    uint64_t i = (lba * 0x9E3779B97F4A7C15ull) >> 20 & (g_cells - 1);
    for (;; i = (i + 1) & (g_cells - 1)) {
        if (g_cell[i].key == lba + 1) return &g_cell[i];
        if (!g_cell[i].key) { if (!make) return nullptr; g_cell[i].key = lba + 1; return &g_cell[i]; }
    }
}
void append(Ent* e) { e->next = nullptr; if (g_tail) g_tail->next = e; else g_head = e; g_tail = e; g_n++; }
struct Busy { Busy() { __atomic_add_fetch(&g_busy, 1, __ATOMIC_SEQ_CST); } ~Busy() { __atomic_sub_fetch(&g_busy, 1, __ATOMIC_SEQ_CST); } };
struct Hold { uint64_t f; Hold() { g_lock.LockIrqSave(&f); } ~Hold() { g_lock.UnlockIrqRestore(f); } };
}

void Begin() { g_on = true; }
bool On() { return __atomic_load_n(&g_on, __ATOMIC_ACQUIRE); }
uint64_t Bytes() { return g_used; }
uint32_t Writes() { return g_n; }

int Write(uint64_t lba, uint32_t count, uint32_t lbasz, const void* buf) {
    Busy b;
    const uint32_t per = PIECE / lbasz;
    const uint8_t* s = (const uint8_t*)buf;
    while (count) {
        const uint32_t n = count < per ? count : per, bytes = n * lbasz;
        Ent* e = nullptr;
        {
            Hold h;
            if (!g_on) return -1;                        // what was taken so far is on the disk by now
            if (ready(lbasz) && g_used + bytes <= g_cap && (e = (Ent*)take(sizeof(Ent)))) {
                e->data = take(bytes);
                if (!e->data) e = nullptr; else g_used += bytes;
            }
        }
        if (!e) { HotSwap::Fail(HOT_C_DEADLINE, "it wrote more to the disk than fits into memory before it had proved itself"); return 0; }
        e->lba = lba; e->count = n; e->bytes = bytes;
        __builtin_memcpy(e->data, s, bytes);
        {
            Hold h;
            if (!g_on) return -1;
            append(e);
            for (uint32_t i = 0; i < n; i++) find(lba + i, true)->data = e->data + (uint64_t)i * lbasz;
        }
        lba += n; count -= n; s += bytes;
    }
    return 1;
}
int Flush() {
    Hold h;
    if (!g_on) return -1;
    if (!g_tail || !g_tail->count) return 1;             // nothing since the last one
    Ent* e = (Ent*)take(sizeof(Ent));
    if (!e) return 0;
    e->lba = 0; e->count = 0; e->bytes = 0; e->data = nullptr;
    append(e);
    return 1;
}
bool Patch(uint64_t lba, uint32_t count, uint32_t lbasz, void* buf) {
    Hold h;
    if (!g_on) return false;
    if (!g_n) return true;
    for (uint32_t i = 0; i < count; i++)
        if (Cell* c = find(lba + i, false)) __builtin_memcpy((uint8_t*)buf + (uint64_t)i * lbasz, c->data, lbasz);
    return true;
}
bool Commit() {
    for (;;) {
        Ent* e;
        {
            Hold h;
            if (!g_on) return true;
            e = g_head;
            if (!e) { __atomic_store_n(&g_on, false, __ATOMIC_RELEASE); break; }
        }
        const bool ok = e->count ? NVMe::WriteHeld(e->lba, e->count, e->data) : NVMe::FlushHeld();
        if (!ok) return false;
        Hold h;
        g_head = e->next;
        if (!g_head) g_tail = nullptr;
    }
    while (__atomic_load_n(&g_busy, __ATOMIC_SEQ_CST)) __asm__ volatile("pause");
    if (g_cell) PMM::FreeBytes(g_cell, g_cells * sizeof(Cell));
    g_cell = nullptr; g_cells = 0;
    while (g_all) { Arena* a = g_all; g_all = a->next; PMM::FreeBytes(a->p, ARENA); }
    g_arena = nullptr; g_left = 0;
    return NVMe::Flush();
}
bool RefuseOther(const char* disk) {
    if (!On()) return false;
    static volatile uint32_t s_said = 0;
    if (__atomic_add_fetch(&s_said, 1, __ATOMIC_RELAXED) <= 4) {
        SerialLogger::Log("[hot] refused a write until this kernel has proved itself: "); SerialLogger::Log(disk); SerialLogger::Log("\r\n");
    }
    return true;
}
}
